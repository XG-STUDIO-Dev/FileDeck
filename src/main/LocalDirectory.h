#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace filedeck {

inline constexpr wchar_t kComputerPath[] = L"filedeck://computer";

struct DriveInfo {
    enum class State { Default, NotReady, NoDisc, Network };
    std::wstring title;
    std::wstring type;
    uint64_t freeBytes = 0;
    State state = State::Default;
};

struct Entry {
    std::wstring name;
    uint64_t size;
    bool directory;
    uint64_t modified = 0;   // FILETIME
    uint32_t attributes = 0;
};
using Row = std::shared_ptr<const Entry>;

struct FilePreview {
    std::wstring text, notice;
    uint64_t size = 0;
    bool downloadable = false;
    bool truncated = false;
};

struct Listing {
    std::wstring path;
    std::vector<Row> rows;
    // 仅“此电脑”按盘符根路径附加卷信息，普通目录不增加每行开销。
    std::unordered_map<std::wstring, DriveInfo> drives;
    uint32_t error = 0;
    std::wstring detail;   // 错误说明或远程只读提示
    std::shared_ptr<const FilePreview> preview;
    bool complete = false;
    bool watching = false;
    bool sortedByName = false;   // 文件夹优先，再按名称升序；部分快照也遵守此约定。
};
using Snapshot = std::shared_ptr<const Listing>;

class LocalDirectory {
public:
    explicit LocalDirectory(std::function<void()> notify);
    ~LocalDirectory();
    void Open(std::wstring path);
    Snapshot Take();

private:
    void Run();
    void BrowseComputer(uint64_t generation);
    void Browse(const std::wstring& path, uint64_t generation);
    void Publish(const Listing& listing, uint64_t generation);

    std::function<void()> notify_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::atomic<uint64_t> generation_ = 0;
    bool closing_ = false;
    std::wstring request_;
    Snapshot pending_;
    std::thread worker_;
};

}
