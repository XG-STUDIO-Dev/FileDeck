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

#pragma once

#ifdef _WIN32
#include <windows.h>
#else
#include "linux/Compat.h"
#endif

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

struct IFileOperation;
struct IFileOperationProgressSink;

namespace filedeck {

struct RecycleInfo;

bool IsValidFileName(std::wstring_view name);

enum class FileOperationKind {
    Open,
    Restore,
    Purge,
    Rename,
    Recycle,
    NewFolder,
    Copy,
    Move,
    QueryUndo,
    Undo,
};

struct FileOperationRequest {
    FileOperationKind kind;
    std::wstring directory;
    std::vector<std::wstring> names;
    std::wstring newName;
    std::vector<std::wstring> sources;
    uint64_t origin = 0;  // 由请求方标识，队列随回执原样返回。
    std::wstring undoLabel;
    std::vector<std::shared_ptr<const RecycleInfo>> recycled;
    bool emptyRecycleBin = false;
};

struct FileOperationResult {
    FileOperationRequest request;
    std::wstring error;
    size_t completed = 0;
    size_t skipped = 0;
    std::vector<std::wstring> affectedDirectories;
};

#ifdef _WIN32
HRESULT PrepareRecycledItems(IFileOperation* operation, FileOperationResult& result,
                             const std::function<IFileOperationProgressSink*()>& addSink);
HRESULT PurgePhysicalItems(FileOperationResult& result);
#else
HRESULT PurgePhysicalItems(FileOperationResult& result);
#endif

class FileOperationQueue {
public:
    explicit FileOperationQueue(std::function<void()> notify, HWND owner = nullptr);
    ~FileOperationQueue();

    FileOperationQueue(const FileOperationQueue&) = delete;
    FileOperationQueue& operator=(const FileOperationQueue&) = delete;

    void Enqueue(FileOperationRequest request);
    std::deque<FileOperationResult> Take();

private:
    void Run();

    std::function<void()> notify_;
    HWND owner_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<FileOperationRequest> queue_;
    std::deque<FileOperationResult> results_;
    bool closing_ = false;
    std::thread worker_;
};

struct ClipboardFiles {
    std::vector<std::wstring> paths;
    bool move = false;
};

bool SetClipboardFiles(const std::vector<std::wstring>& paths, bool move);
bool ReadClipboardFiles(ClipboardFiles& files);
bool HasClipboardFiles();

} // namespace filedeck
