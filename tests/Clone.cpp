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
#include <xgfs/xgfs.h>

#include <cstdio>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace {
namespace fs = std::filesystem;
using namespace filedeck;

void Check(bool ok, const char* what) {
    if (!ok) throw std::runtime_error(what);
}

std::string Utf8(const fs::path& path) {
    const auto text = path.generic_u8string();
    return {text.begin(), text.end()};
}

void Seed(const std::string& path, const char* message = "initial") {
    git_repository* repo = nullptr;
    Check(!git_repository_init(&repo, path.c_str(), 1), "init fixture");
    git_oid blob{}, treeId{}, commit{};
    git_treebuilder* builder = nullptr;
    git_tree* tree = nullptr;
    git_signature* signature = nullptr;
    Check(!git_blob_create_from_buffer(&blob, repo, "hello", 5) &&
          !git_treebuilder_new(&builder, repo, nullptr) &&
          !git_treebuilder_insert(nullptr, builder, "README", &blob, GIT_FILEMODE_BLOB) &&
          !git_treebuilder_write(&treeId, builder) && !git_tree_lookup(&tree, repo, &treeId) &&
          !git_signature_now(&signature, "FileDeck", "test@example.invalid") &&
          !git_commit_create(&commit, repo, "HEAD", signature, signature, nullptr, message, tree, 0, nullptr),
          "seed repository");
    git_signature_free(signature);
    git_tree_free(tree);
    git_treebuilder_free(builder);
    git_repository_free(repo);
}

void Test(const fs::path& root) {
    using namespace clone_detail;
    Check(fs::path(DefaultCloneDirectory()).is_absolute() &&
          DefaultCloneDirectory().ends_with(L"\\FileDeck\\GitHub\\Clone"), "default clone directory");
    Check(CloneRepositoryName(L" owner/repo ") == L"owner/repo" &&
          CloneRepositoryName(L"https://github.com/owner/repo.git") == L"owner/repo" &&
          CloneRepositoryName(L" git@github.com:owner/repo.git ") == L"owner/repo" &&
          CloneRepositoryName(L"ssh://git@github.com/owner/repo.git") == L"owner/repo" &&
          CloneRepositoryName(L"github.com/owner/repo/") == L"owner/repo" &&
          CloneRepositoryName(L"https://github.com/owner/repo/blob/main/README") == L"owner/repo" &&
          CloneRepositoryName(L"github://owner/repo@sha/path") == L"owner/repo", "parse clone input");
    for (auto bad : {L"http://example.com/a/b", L"bad", L"owner/..", L"../escape", L"owner/CON.git",
                     L"owner/.git", L"owner/%2e%2e.git", L"owner/..%2fother", L"user:pass@github.com/owner/repo",
                     L"git@other.com:owner/repo.git", L"owner/repo.git.git"})
        Check(CloneRepositoryName(bad).empty(), "reject invalid clone input");
    const std::string original = Utf8(root / L"origin");
    const std::string missing = Utf8(root / L"unavailable");
    Seed(original);
    CloneRequest request{L"owner/repo", (root / L"目标 目录").wstring()};
    std::stop_source stop;
    auto ignore = [](CloneUpdate) {};
    auto cancelled = CloneFromSources(request, {{L"direct", original}}, stop.get_token(),
        [&](CloneUpdate update) { if (update.message.find(L"检出") != std::wstring::npos) stop.request_stop(); });
    Check(cancelled.finished && cancelled.path.empty() && stop.stop_requested() && fs::is_empty(request.directory),
          "clean up cancellation");
    const auto cloned = CloneFromSources(request, {{L"direct", missing}, {L"mirror", original}}, {}, ignore);
    Check(cloned.finished && !cloned.path.empty() && cloned.message.starts_with(L"mirror") && cloned.unverified &&
          cloned.measurements.find(L"direct 不可用") != std::wstring::npos &&
          cloned.measurements.find(L"mirror ") != std::wstring::npos, "mirror clone and probe feedback");
    std::string readme;
    std::ifstream(fs::path(cloned.path) / "README") >> readme;
    Check(readme == "hello", "checked out work tree");
    git_repository* repo = nullptr;
    git_remote* remote = nullptr;
    Check(!git_repository_open(&repo, Utf8(cloned.path).c_str()) && !git_remote_lookup(&remote, repo, "origin") &&
          git_remote_url(remote) == missing, "restore original remote");
    git_remote_free(remote);
    git_repository_free(repo);
    Check(CloneFromSources(request, {{L"direct", original}}, {}, ignore).path.empty() &&
          fs::exists(fs::path(cloned.path) / "README"), "no overwrite");
    request.repository = L"owner/another";
    const auto direct = CloneFromSources(request, {{L"direct", original}}, {}, ignore);
    Check(!direct.path.empty() && !direct.unverified && direct.measurements.empty(), "direct clone");

    // 在测速完成后移走首选来源，验证传输阶段的回退和引用核对。
    for (const bool matching : {true, false}) {
        request.repository = matching ? L"owner/fallback" : L"owner/diverged";
        const auto one = root / (matching ? L"first" : L"official");
        const auto two = root / (matching ? L"second" : L"stale");
        fs::copy(root / L"origin", one, fs::copy_options::recursive);
        if (matching) fs::copy(root / L"origin", two, fs::copy_options::recursive);
        else Seed(Utf8(two), "unrelated");
        int attempts = 0;
        const auto result = CloneFromSources(request, {{L"direct", Utf8(one)}, {L"mirror", Utf8(two)}}, {},
            [&](CloneUpdate update) {
                if (update.message.find(L"开始克隆") == std::wstring::npos) return;
                if (++attempts == 1) fs::remove_all(update.message.starts_with(L"direct") ? one : two);
            });
        if (matching) Check(attempts == 2 && !result.path.empty() && !result.unverified, "retry verified source");
        else Check(attempts == 1 && result.path.empty(), "skip mirror with different HEAD");
    }
    request.repository = L"owner/late";
    const auto race = fs::path(request.directory) / L"late";
    const auto conflict = CloneFromSources(request, {{L"direct", original}}, {}, [&](CloneUpdate update) {
        if (update.message.find(L"检出") != std::wstring::npos) {
            fs::create_directory(race);
            std::ofstream(race / L"existing") << "keep";
        }
    });
    Check(conflict.path.empty() && fs::exists(race / L"existing") && !fs::exists(race / L".git"),
          "do not replace a destination created during transfer");

    std::mutex mutex;
    std::condition_variable ready;
    CloneTask task;
    std::optional<CloneUpdate> result;
    task.Start(request, [&] {
        std::lock_guard lock(mutex);
        ready.notify_one();
    });
    std::unique_lock lock(mutex);
    Check(ready.wait_for(lock, std::chrono::seconds(5), [&] {
        result = task.Take();
        return result && result->finished;
    }) && result->path.empty() && !task.Take(), "worker wakes UI once for an existing target");
}
}

int wmain(int argc, wchar_t** argv) {
    std::wstring root;
    int result = 0;
    git_libgit2_init();
    try {
        Check(xgfs::CreateTempDir({}, root), "create temp folder");
        if (argc == 2 && std::wstring_view(argv[1]) == L"live") {
            CloneUpdate last;
            CloneGitHub({L"octocat/Hello-World", root}, {}, [&](CloneUpdate update) {
                if (update.finished) {
                    std::wprintf(L"%ls\n", update.measurements.c_str());
                    std::wprintf(L"official HEAD unavailable: %d\n", static_cast<int>(update.unverified));
                }
                std::wprintf(L"%ls\n", update.message.c_str());
                last = std::move(update);
            });
            Check(last.finished && !last.path.empty() && fs::exists(fs::path(last.path) / "README"), "live clone");
        } else Test(root);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        result = 1;
    }
    git_libgit2_shutdown();
    if (!root.empty() && !xgfs::Remove(root, true)) return 2;
    return result;
}
