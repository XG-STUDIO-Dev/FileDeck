#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace filedeck {

struct Entry {
    std::wstring name;
    uint64_t size;
    bool directory;
    uint64_t modified = 0;   // FILETIME
    uint32_t attributes = 0;
};
using Row = std::shared_ptr<const Entry>;

struct Listing {
    std::wstring path;
    std::vector<Row> rows;
    uint32_t error = 0;
    std::wstring detail;   // 错误说明或远程只读提示
    bool complete = false;
    bool watching = false;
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
