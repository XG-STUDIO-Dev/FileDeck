#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace filedeck {

struct ShellIconImage {
    int width = 0;
    int height = 0;
    size_t pixelHash = 0;
    std::vector<uint8_t> bgra;   // 预乘 BGRA，AddImagePixels 直接用
};

// 后台 STA 线程通过 IShellItemImageFactory 取图标，带 LRU 和失败缓存。UI 线程只 Get，绝不阻塞。
class ShellIcons {
public:
    explicit ShellIcons(std::function<void()> notify, size_t capacity = 512);
    ~ShellIcons();
    ShellIcons(const ShellIcons&) = delete;
    ShellIcons& operator=(const ShellIcons&) = delete;

    // 命中返回图标；失败缓存返回空且不重复请求；未命中入队并返回空。
    std::shared_ptr<const ShellIconImage> Get(const std::wstring& path);

private:
    struct Entry {
        std::shared_ptr<const ShellIconImage> image;   // 空表示取图标失败
        std::list<std::wstring>::iterator order;
    };

    void Run();
    void StoreLocked(const std::wstring& key, std::shared_ptr<const ShellIconImage> image);

    std::function<void()> notify_;
    size_t capacity_;
    std::mutex mutex_;
    std::condition_variable wake_;
    bool stopping_ = false;
    std::unordered_map<std::wstring, Entry> cache_;
    std::list<std::wstring> order_;
    std::unordered_set<std::wstring> pending_;
    std::deque<std::wstring> queue_;
    std::thread worker_;
};

}
