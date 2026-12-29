#pragma once

#include <windows.h>

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace filedeck {

bool IsValidFileName(std::wstring_view name);

enum class FileOperationKind {
    Open,
    OpenRecycleBin,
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
};

struct FileOperationResult {
    FileOperationRequest request;
    std::wstring error;
    size_t completed = 0;
    size_t skipped = 0;
    std::vector<std::wstring> moveSourceDirectories;
};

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
