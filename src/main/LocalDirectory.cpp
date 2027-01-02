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

#include "main/LocalDirectory.h"

#include <windows.h>
#include <xgfs/xgfs.h>
#include <xgwatch/xgwatch.h>

#include <algorithm>
#include <chrono>
#include <string_view>
#include <unordered_set>
#include <utility>

namespace filedeck {
namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

int CompareName(std::wstring_view a, std::wstring_view b) {
    const size_t shared = std::min(a.size(), b.size());
    for (size_t i = 0; i < shared; ++i) {
        wchar_t ca = a[i], cb = b[i];
        if ((ca | cb) >= 128)
            return CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(), static_cast<int>(b.size()), TRUE);
        if (ca >= L'a' && ca <= L'z') ca -= 32;
        if (cb >= L'a' && cb <= L'z') cb -= 32;
        if (ca != cb) return ca < cb ? CSTR_LESS_THAN : CSTR_GREATER_THAN;
    }
    if (a.size() != b.size()) return a.size() < b.size() ? CSTR_LESS_THAN : CSTR_GREATER_THAN;
    if (a == b) return CSTR_EQUAL;
    return a < b ? CSTR_LESS_THAN : CSTR_GREATER_THAN;
}

bool Before(const Row& a, const Row& b) {
    if (a->directory != b->directory) return a->directory;
    const int order = CompareName(a->name, b->name);
    return order == CSTR_EQUAL ? a->name < b->name : order == CSTR_LESS_THAN;
}

Row MakeRow(const WIN32_FIND_DATAW& data) {
    return std::make_shared<Entry>(data.cFileName,
        (uint64_t{data.nFileSizeHigh} << 32) | data.nFileSizeLow,
        (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0,
        (uint64_t{data.ftLastWriteTime.dwHighDateTime} << 32) | data.ftLastWriteTime.dwLowDateTime,
        data.dwFileAttributes);
}

void ApplyChanges(Listing& list, std::unordered_set<std::wstring>& names) {
    // 合并保存、改名产生的一串通知，只查询受影响路径的最终状态。
    std::vector<Row> updates;
    std::unordered_set<std::wstring> found;
    for (const auto& name : names) {
        WIN32_FIND_DATAW data{};
        const auto path = xgfs::LongPath(xgfs::Join(list.path, name));
        const HANDLE h = FindFirstFileExW(path.c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr, 0);
        if (h == INVALID_HANDLE_VALUE) continue;
        FindClose(h);
        // 只改变大小写时，旧名和新名可能指向同一个文件。
        if (found.insert(data.cFileName).second) updates.push_back(MakeRow(data));
    }
    names.merge(found);
    std::erase_if(list.rows, [&](const Row& row) { return names.contains(row->name); });
    const auto kept = list.rows.size();
    list.rows.insert(list.rows.end(), updates.begin(), updates.end());
    list.SortBatch(kept);
}

}

LocalDirectory::LocalDirectory(std::function<void()> notify)
    : notify_(std::move(notify)), worker_(&LocalDirectory::Run, this) {}

LocalDirectory::~LocalDirectory() {
    {
        std::lock_guard lock(mutex_);
        closing_ = true;
        ++generation_;
    }
    wake_.notify_one();
    worker_.join();
}

void LocalDirectory::Open(std::wstring path) {
    {
        std::lock_guard lock(mutex_);
        request_ = std::move(path);
        ++generation_;
        pending_.reset();
    }
    wake_.notify_one();
}

Snapshot LocalDirectory::Take() {
    std::lock_guard lock(mutex_);
    return std::exchange(pending_, nullptr);
}

void LocalDirectory::Publish(Snapshot snapshot, uint64_t generation) {
    bool notify;
    {
        std::lock_guard lock(mutex_);
        if (generation != generation_) return;
        notify = !pending_;
        pending_.swap(snapshot);
    }
    if (notify) notify_();
}

void Listing::SortBatch(size_t sorted) {
    const auto middle = rows.begin() + sorted;
    if (!std::is_sorted(middle, rows.end(), Before)) std::sort(middle, rows.end(), Before);
    if (sorted && middle != rows.end() && Before(*middle, middle[-1]))
        std::inplace_merge(rows.begin(), middle, rows.end(), Before);
    sortedByName = true;
}

void LocalDirectory::PublishBatch(Listing& list, size_t& sorted, uint64_t generation) {
    {
        // 首批可能仅有一项，允许补足一屏；其后等 UI 取走再复制索引。
        std::lock_guard lock(mutex_);
        if (pending_ && pending_->rows.size() >= 64) return;
    }
    list.SortBatch(sorted);
    sorted = list.rows.size();
    Publish(std::make_shared<const Listing>(list), generation);
}

void LocalDirectory::Run() {
    SetThreadErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX, nullptr);
    uint64_t current = 0;
    for (;;) {
        std::unique_lock lock(mutex_);
        wake_.wait(lock, [&] { return closing_ || current != generation_; });
        if (closing_) return;
        current = generation_;
        auto path = request_;
        lock.unlock();
        if (path.empty()) continue; // 收起双栏或转到 SFTP 时停止原目录的监听。
        if (path == kComputerPath) BrowseComputer(current);
        else if (path == kRecycleBinPath) BrowseRecycleBin(current);
        else Browse(xgfs::Normalize(path), current);
    }
}

void LocalDirectory::BrowseComputer(uint64_t generation) {
    Listing list;
    list.path = kComputerPath;
    const DWORD mask = GetLogicalDrives();
    if (!mask) list.error = GetLastError();
    for (int i = 0; i < 26; ++i) {
        if (!(mask & (1u << i))) continue;
        if (generation != generation_) return;
        const std::wstring root{static_cast<wchar_t>(L'A' + i), L':', L'\\'};
        const auto type = GetDriveTypeW(root.c_str());
        if (type == DRIVE_NO_ROOT_DIR) continue;
        DriveInfo info;
        switch (type) {
        case DRIVE_FIXED: info.type = L"本地磁盘"; break;
        case DRIVE_REMOVABLE: info.type = L"可移动磁盘"; break;
        case DRIVE_CDROM: info.type = L"光驱"; break;
        case DRIVE_REMOTE: info.type = L"网络驱动器"; break;
        case DRIVE_RAMDISK: info.type = L"内存磁盘"; break;
        default: info.type = L"驱动器"; break;
        }
        std::wstring label = info.type;
        uint64_t total = 0;
        // 列出映射盘时不主动连接共享；空读卡器和光驱也保留入口。
        if (type == DRIVE_REMOTE) {
            info.state = DriveInfo::State::Network;
        } else if (type != DRIVE_UNKNOWN) {
            wchar_t volume[MAX_PATH + 1]{}, fs[64]{};
            if (GetVolumeInformationW(root.c_str(), volume, MAX_PATH + 1, nullptr, nullptr, nullptr, fs, 64)) {
                if (*volume) label = volume;
                if (*fs) info.type += std::wstring(L" · ") + fs;
                xgfs::DiskSpace(root, info.freeBytes, total);
            } else {
                const DWORD error = GetLastError();
                if (error == ERROR_NOT_READY || error == ERROR_NO_MEDIA_IN_DRIVE)
                    info.state = type == DRIVE_CDROM ? DriveInfo::State::NoDisc : DriveInfo::State::NotReady;
            }
        }
        info.title = label + L" (" + root.substr(0, 2) + L")";
        list.drives.emplace(root, std::move(info));
        list.rows.push_back(std::make_shared<Entry>(root, total, true, 0, FILE_ATTRIBUTE_DIRECTORY));
    }
    list.complete = true;
    Publish(std::make_shared<Listing>(std::move(list)), generation);
}

void LocalDirectory::Browse(const std::wstring& path, uint64_t generation) {
    while (generation == generation_) {
        Listing list;
        list.path = path;
        list.rows.reserve(1024);
        xgwatch::Watcher watcher;
        // 先挂监听再枚举，避免漏掉扫描期间的变更。当前 Watch 用 2 * MAX_PATH 的缓冲。
        xgwatch::Options options;
        options.recursive = false;
        list.watching = path.size() < 2 * MAX_PATH && watcher.Start(path, options);
        if (generation != generation_) return;

        WIN32_FIND_DATAW data{};
        const auto pattern = xgfs::LongPath(xgfs::Join(path, L"*"));
        const HANDLE find = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &data,
                                             FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        size_t sorted = 0;
        if (find == INVALID_HANDLE_VALUE) {
            const DWORD error = GetLastError();
            if (error != ERROR_FILE_NOT_FOUND || !xgfs::IsDir(path)) list.error = error;
        } else {
            // Core 的 ListDir 只支持整批返回；这里需要逐项取消和分批展示。
            // 首批尽快出屏，之后按约 16ms 合并剩余批次。
            constexpr auto kFirstBatchWindow = 2ms;
            constexpr auto kBatchWindow = 16ms;
            constexpr size_t kFirstBatchRows = 512;
            Clock::time_point next;
            size_t firstBatchRows = kFirstBatchRows;
            do {
                if (generation != generation_) break;
                const std::wstring_view name = data.cFileName;
                if (name == L"." || name == L"..") continue;
                list.rows.push_back(MakeRow(data));
                // 系统读取前两个特殊目录项的时间不计入首批，避免只提交一个文件。
                if (list.rows.size() == 1) next = Clock::now() + kFirstBatchWindow;
                if (firstBatchRows && list.rows.size() < firstBatchRows) {
                    if (Clock::now() < next) continue;
                } else if (!firstBatchRows && Clock::now() < next) {
                    continue;
                }
                PublishBatch(list, sorted, generation);
                firstBatchRows = 0;
                next = Clock::now() + kBatchWindow;
            } while (FindNextFileW(find, &data));
            const DWORD error = GetLastError();
            FindClose(find);
            if (generation != generation_) return;
            if (error != ERROR_NO_MORE_FILES) list.error = error;
        }
        list.SortBatch(sorted);
        list.complete = true;
        if (list.error) list.watching = false;
        // 完整快照直接交给 UI，监听线程只在下次有变化时复制索引。
        Snapshot latest = std::make_shared<Listing>(std::move(list));
        Publish(latest, generation);
        if (!latest->watching) return;

        while (generation == generation_) {
            // 仅在队列或系统缓冲溢出时重新建立目录快照。
            if (watcher.Dropped() || watcher.Overflows()) break;
            if (!watcher.Running()) {
                auto stopped = std::make_shared<Listing>(*latest);
                stopped->watching = false;
                Publish(std::move(stopped), generation);
                return;
            }
            xgwatch::Event event;
            if (!watcher.Poll(event, 40)) continue;
            std::unordered_set<std::wstring> changed;
            const auto deadline = Clock::now() + 40ms;
            do {
                changed.insert(xgfs::FileName(event.path));
                if (!event.oldPath.empty()) changed.insert(xgfs::FileName(event.oldPath));
            } while (generation == generation_ && Clock::now() < deadline && watcher.Poll(event, 12));
            if (generation != generation_) return;
            auto updated = std::make_shared<Listing>(*latest);
            ApplyChanges(*updated, changed);
            latest = std::move(updated);
            Publish(latest, generation);
        }
    }
}

}
