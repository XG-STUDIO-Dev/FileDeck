// Copyright 2026 XGstudio
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//
// SPDX-License-Identifier: Apache-2.0

#include "main/GitHubClone.h"
#include "main/GitHubPath.h"

#include <git2.h>
#include "linux/Xgfs.h"
#include "linux/Platform.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

namespace filedeck {
namespace {

using namespace clone_detail;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

struct Runtime {
    bool ready = git_libgit2_init() > 0;
    Runtime() {
        if (ready) {
            git_libgit2_opts(GIT_OPT_SET_SERVER_CONNECT_TIMEOUT, 4500);
            git_libgit2_opts(GIT_OPT_SET_SERVER_TIMEOUT, 15000);
        }
    }
    ~Runtime() { if (ready) git_libgit2_shutdown(); }
};

std::wstring GitError() {
    const auto* error = git_error_last();
    if (!error || !error->message) return L"网络或文件系统错误";
    return platform::FromUtf8(error->message);
}

int CreateRemote(git_remote** out, git_repository* repo, const char* name, const char* url, void*) {
    git_remote_create_options opts = GIT_REMOTE_CREATE_OPTIONS_INIT;
    opts.repository = repo;
    opts.name = name;
    opts.flags = GIT_REMOTE_CREATE_SKIP_INSTEADOF;
    return git_remote_create_with_opts(out, url, &opts);
}

struct Probe {
    const Source* source;
    Clock::duration elapsed{};
    std::optional<git_oid> head;
    std::wstring error;

    bool Usable(const Probe& official) const {
        if (!error.empty()) return false;
        if (source == official.source) return true;
        return head && (!official.error.empty() || (official.head && git_oid_equal(&*head, &*official.head)));
    }
};

struct ProbeState {
    std::mutex mutex;
    std::condition_variable cv;
    bool done = false;
    Probe probe;
};

Probe Measure(const Source& source) {
    const auto start = Clock::now();
    Probe probe{&source};
    git_remote* raw = nullptr;
    if (CreateRemote(&raw, nullptr, nullptr, source.url.c_str(), nullptr) != 0) {
        probe.error = GitError();
        return probe;
    }
    std::unique_ptr<git_remote, decltype(&git_remote_free)> remote(raw, git_remote_free);
    git_remote_connect_options opts = GIT_REMOTE_CONNECT_OPTIONS_INIT;
    opts.follow_redirects = GIT_REMOTE_REDIRECT_NONE;
    const git_remote_head** refs = nullptr;
    size_t count = 0;
    // 测到真正收到 Git 引用列表为止，返回 HTML 的代理不会被选中。
    if (git_remote_connect_ext(raw, GIT_DIRECTION_FETCH, &opts) != 0 || git_remote_ls(&refs, &count, raw) != 0) {
        probe.error = GitError();
        return probe;
    }
    probe.elapsed = Clock::now() - start;
    for (size_t i = 0; i < count; ++i)
        if (std::string_view(refs[i]->name) == "HEAD") probe.head = refs[i]->oid;
    return probe;
}

struct Transfer {
    std::stop_token stop;
    const CloneReport& report;
    const Source& source;
    const std::wstring& measurements;
    bool unverified;
    int percent = -1;

    CloneUpdate Status(const std::wstring& text, int progress = -1) const {
        return {source.label + L"  ·  " + text, {}, false, unverified, measurements, progress};
    }
};

int Progress(const git_indexer_progress* stats, void* data) {
    auto& transfer = *static_cast<Transfer*>(data);
    if (transfer.stop.stop_requested()) return GIT_EUSER;
    const int percent = stats->total_objects ? int(100ull * stats->received_objects / stats->total_objects) : 0;
    if (percent != transfer.percent) {
        transfer.percent = percent;
        transfer.report(transfer.Status(L"接收对象 " + std::to_wstring(percent) + L"%", percent));
    }
    return 0;
}

struct Staging {
    std::wstring path;
    ~Staging() { if (!path.empty()) xgfs::Remove(path, true); }
};

CloneUpdate Finish(std::wstring message) {
    return {std::move(message), {}, true};
}

} // namespace

CloneUpdate clone_detail::CloneFromSources(const CloneRequest& request, const std::vector<Source>& sources,
                                          std::stop_token stop, const CloneReport& report) {
    const auto repo = CloneRepositoryName(request.repository);
    if (repo.empty() || sources.empty()) return Finish(L"请输入 owner/repo 或 GitHub 仓库链接");
    const fs::path base(platform::PathBytes(request.directory));
    if (!base.is_absolute()) return Finish(L"请选择克隆目录");
    const auto target = base / platform::ToUtf8(repo.substr(repo.find(L'/') + 1));
    std::error_code ec;
    if (fs::exists(target, ec)) return Finish(L"同名文件或文件夹已存在，请更换目录");
    if (stop.stop_requested()) return Finish(L"已取消克隆");
    static Runtime runtime;
    if (!runtime.ready) return Finish(L"libgit2 初始化失败");
    std::vector<Probe> probes;
    std::wstring measurements;
    if (sources.size() == 1) {
        // 只直连时由 clone 本身读取引用，省去一次额外的连接。
        probes.push_back({&sources.front()});
    } else {
        report({L"正在并行测速 GitHub 和镜像…"});
        // DNS resolution inside libgit2 ignores the configured connect timeout:
        // an unresolvable mirror host can block the probe forever and prevent a
        // usable mirror from being picked. Probe on detached threads that own
        // their Source copy and bound the whole probe phase with a deadline.
        std::vector<std::shared_ptr<ProbeState>> pending;
        pending.reserve(sources.size());
        for (const auto& source : sources) {
            auto state = std::make_shared<ProbeState>();
            pending.push_back(state);
            std::thread([state, source] {
                Probe probe = Measure(source);
                {
                    std::lock_guard lock(state->mutex);
                    state->probe = std::move(probe);
                    state->done = true;
                }
                state->cv.notify_all();
            }).detach();
        }
        const auto probeDeadline = Clock::now() + std::chrono::seconds(20);
        for (size_t i = 0; i < pending.size(); ++i) {
            auto& state = pending[i];
            std::unique_lock lock(state->mutex);
            const bool finished = state->cv.wait_until(lock, probeDeadline, [&] { return state->done; });
            Probe probe = finished ? std::move(state->probe) : Probe{};
            if (!finished) probe.error = L"连接超时";
            probe.source = &sources[i];
            probes.push_back(std::move(probe));
        }
        for (const auto& probe : probes) {
            if (!measurements.empty()) measurements += L"    ";
            measurements += probe.source->label + L" ";
            if (!probe.error.empty()) measurements += L"不可用";
            else if (!probe.Usable(probes.front())) measurements += L"引用不符";
            else measurements += std::to_wstring(std::chrono::duration_cast<std::chrono::milliseconds>(probe.elapsed).count()) + L" ms";
        }
    }
    const auto official = probes.front();
    std::stable_sort(probes.begin(), probes.end(), [](const auto& a, const auto& b) { return a.elapsed < b.elapsed; });
    std::wstring error = official.error;
    for (const auto& probe : probes) {
        if (stop.stop_requested()) return Finish(L"已取消克隆");
        if (!probe.Usable(official)) continue;
        const bool mirror = probe.source != &sources.front();
        fs::create_directories(base, ec);
        Staging staging;
        if (ec || !xgfs::CreateTempDir(platform::PathFromBytes(base.string()), staging.path)) return Finish(L"无法在目标目录创建文件夹");
        Transfer transfer{stop, report, *probe.source, measurements, mirror && !official.head};
        report(transfer.Status(L"开始克隆…"));
        if (stop.stop_requested()) return Finish(L"已取消克隆");
        git_clone_options opts = GIT_CLONE_OPTIONS_INIT;
        opts.remote_cb = CreateRemote;
        opts.fetch_opts.follow_redirects = GIT_REMOTE_REDIRECT_NONE;
        opts.fetch_opts.callbacks.payload = &transfer;
        opts.fetch_opts.callbacks.transfer_progress = Progress;
        opts.checkout_opts.checkout_strategy = GIT_CHECKOUT_NONE;
        git_repository* raw = nullptr;
        const auto stage = platform::PathBytes(staging.path);
        const int rc = git_clone(&raw, probe.source->url.c_str(), stage.c_str(), &opts);
        std::unique_ptr<git_repository, decltype(&git_repository_free)> repository(raw, git_repository_free);
        if (rc != 0) {
            error = GitError();
            continue;
        }
        if (stop.stop_requested()) return Finish(L"已取消克隆");
        if (mirror) {
            git_oid head{};
            if (git_reference_name_to_id(&head, raw, "HEAD") || !git_oid_equal(&head, &*probe.head)) {
                error = L"镜像提交已改变，请重试";
                continue;
            }
        }
        if (git_remote_set_url(raw, "origin", sources.front().url.c_str()) != 0)
            return Finish(L"设置 origin 失败：" + GitError());
        report(transfer.Status(L"正在检出文件…", 100));
        git_checkout_options checkout = GIT_CHECKOUT_OPTIONS_INIT;
        checkout.notify_flags = GIT_CHECKOUT_NOTIFY_ALL;
        checkout.notify_payload = &transfer;
        checkout.notify_cb = [](git_checkout_notify_t, const char*, const git_diff_file*, const git_diff_file*,
                                const git_diff_file*, void* payload) -> int {
            return static_cast<Transfer*>(payload)->stop.stop_requested() ? GIT_EUSER : 0;
        };
        const auto unborn = git_repository_head_unborn(raw);
        if (unborn < 0 || (!unborn && git_checkout_head(raw, &checkout) != 0))
            return Finish(stop.stop_requested() ? L"已取消克隆" : L"检出失败：" + GitError());
        repository.reset();
        if (stop.stop_requested()) return Finish(L"已取消克隆");
        std::error_code moveError;
        fs::rename(fs::path(platform::PathBytes(staging.path)), target, moveError);
        if (moveError) return Finish(L"保存失败，请检查权限或同名文件夹");
        staging.path.clear();
        auto result = transfer.Status(L"克隆完成", 100);
        result.finished = true;
        result.path = platform::PathFromBytes(target.string());
        return result;
    }
    return Finish(stop.stop_requested() ? L"已取消克隆" : L"克隆失败：" + error);
}

void CloneGitHub(const CloneRequest& request, std::stop_token stop, const CloneReport& report) {
    const auto repo = CloneRepositoryName(request.repository);
    const auto url = "https://github.com/" + platform::ToUtf8(repo) + ".git";
    std::vector<Source> sources{{L"github.com", url}};
    if (request.mirrors) {
        sources.push_back({L"gh-proxy.org", "https://gh-proxy.org/" + url});
        sources.push_back({L"ghfast.top", "https://ghfast.top/" + url});
    }
    report(clone_detail::CloneFromSources(request, sources, stop, report));
}

void CloneTask::Start(CloneRequest request, std::function<void()> notify) {
    worker_ = std::jthread([this, request = std::move(request), notify = std::move(notify)](std::stop_token stop) {
        auto send = [&](CloneUpdate update) {
            bool wake;
            {
                std::lock_guard lock(mutex_);
                wake = !latest_;
                latest_ = std::move(update);
            }
            if (wake) notify();
        };
        try {
            CloneGitHub(request, stop, send);
        } catch (const std::exception&) {
            send(Finish(L"克隆失败，请检查网络连接和目录权限"));
        }
    });
}

std::optional<CloneUpdate> CloneTask::Take() {
    std::lock_guard lock(mutex_);
    return std::exchange(latest_, std::nullopt);
}

}
