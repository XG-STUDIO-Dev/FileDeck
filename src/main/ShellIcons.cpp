#include "main/ShellIcons.h"

#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include <string_view>
#include <utility>

namespace filedeck {
namespace {

using Microsoft::WRL::ComPtr;

constexpr size_t kMaxQueue = 512;

std::wstring LowerKey(const std::wstring& path) {
    std::wstring key = path;
    for (auto& ch : key) ch = static_cast<wchar_t>(towlower(ch));
    return key;
}

std::vector<uint8_t> ToPremultipliedBgra(HBITMAP colorBitmap, int& width, int& height) {
    BITMAP bitmap{};
    if (!GetObjectW(colorBitmap, sizeof(bitmap), &bitmap) || bitmap.bmWidth <= 0 || bitmap.bmHeight <= 0) return {};
    width = bitmap.bmWidth;
    height = bitmap.bmHeight;
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    std::vector<uint8_t> pixels(static_cast<size_t>(width) * height * 4, 0);
    HDC dc = GetDC(nullptr);
    const int lines = dc ? GetDIBits(dc, colorBitmap, 0, static_cast<UINT>(height), pixels.data(), &info, DIB_RGB_COLORS) : 0;
    if (dc) ReleaseDC(nullptr, dc);
    if (lines != height) return {};
    bool hasAlpha = false;
    for (size_t i = 3; i < pixels.size(); i += 4) {
        if (pixels[i] != 0) {
            hasAlpha = true;
            break;
        }
    }
    if (!hasAlpha) {
        for (size_t i = 3; i < pixels.size(); i += 4) pixels[i] = 255;
        return pixels;
    }
    for (size_t i = 0; i < pixels.size(); i += 4) {
        const uint32_t alpha = pixels[i + 3];
        if (alpha == 255 || alpha == 0) continue;
        pixels[i] = static_cast<uint8_t>((pixels[i] * alpha + 127) / 255);
        pixels[i + 1] = static_cast<uint8_t>((pixels[i + 1] * alpha + 127) / 255);
        pixels[i + 2] = static_cast<uint8_t>((pixels[i + 2] * alpha + 127) / 255);
    }
    return pixels;
}

std::shared_ptr<const ShellIconImage> LoadShellIcon(const std::wstring& path) {
    ComPtr<IShellItemImageFactory> factory;
    if (FAILED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&factory)))) return nullptr;
    HBITMAP bitmap = nullptr;
    if (FAILED(factory->GetImage({64, 64}, SIIGBF_ICONONLY, &bitmap)) || !bitmap) return nullptr;
    int width = 0, height = 0;
    auto pixels = ToPremultipliedBgra(bitmap, width, height);
    DeleteObject(bitmap);
    if (pixels.empty() || width <= 0 || height <= 0) return nullptr;
    auto image = std::make_shared<ShellIconImage>();
    image->width = width;
    image->height = height;
    image->pixelHash = std::hash<std::string_view>{}({reinterpret_cast<const char*>(pixels.data()), pixels.size()});
    image->bgra = std::move(pixels);
    return image;
}

}

ShellIcons::ShellIcons(std::function<void()> notify, size_t capacity)
    : notify_(std::move(notify)), capacity_(capacity ? capacity : 1), worker_([this] { Run(); }) {}

ShellIcons::~ShellIcons() {
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    wake_.notify_all();
    if (worker_.joinable()) worker_.join();
}

std::shared_ptr<const ShellIconImage> ShellIcons::Get(const std::wstring& path) {
    if (path.empty()) return nullptr;
    const std::wstring key = LowerKey(path);
    std::lock_guard lock(mutex_);
    if (const auto it = cache_.find(key); it != cache_.end()) {
        order_.erase(it->second.order);
        order_.push_front(key);
        it->second.order = order_.begin();
        return it->second.image;
    }
    if (pending_.contains(key)) return nullptr;
    if (queue_.size() >= kMaxQueue) {
        for (const auto& queued : queue_) pending_.erase(queued);
        queue_.clear();
    }
    pending_.insert(key);
    queue_.push_back(key);
    wake_.notify_one();
    return nullptr;
}

void ShellIcons::StoreLocked(const std::wstring& key, std::shared_ptr<const ShellIconImage> image) {
    order_.push_front(key);
    cache_[key] = Entry{std::move(image), order_.begin()};
    while (cache_.size() > capacity_) {
        const std::wstring oldest = order_.back();
        order_.pop_back();
        cache_.erase(oldest);
    }
}

void ShellIcons::Run() {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    for (;;) {
        std::wstring key;
        {
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
            if (stopping_) break;
            key = std::move(queue_.front());
            queue_.pop_front();
        }
        auto image = LoadShellIcon(key);
        {
            std::lock_guard lock(mutex_);
            pending_.erase(key);
            if (stopping_) break;
            StoreLocked(key, std::move(image));
        }
        if (notify_) notify_();
    }
    if (SUCCEEDED(com)) CoUninitialize();
}

}
