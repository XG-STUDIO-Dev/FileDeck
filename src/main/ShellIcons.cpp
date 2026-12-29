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

#include "main/ShellIcons.h"

#include <windows.h>
#include <commctrl.h>
#include <commoncontrols.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <cwctype>
#include <string_view>
#include <utility>

namespace filedeck {
namespace {

using Microsoft::WRL::ComPtr;

constexpr size_t kMaxQueue = 512;

bool HasOwnIcon(std::wstring_view ext) {
    return ext == L".exe" || ext == L".lnk" || ext == L".url" || ext == L".ico" ||
           ext == L".cur" || ext == L".ani" || ext == L".scr" || ext == L".cpl" ||
           ext == L".pif" || ext == L".appref-ms";
}

ComPtr<IWICBitmap> ItemIcon(IWICImagingFactory& wic, const std::wstring& path) {
    ComPtr<IShellItemImageFactory> factory;
    if (FAILED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&factory)))) return {};
    HBITMAP bitmap = nullptr;
    if (FAILED(factory->GetImage({64, 64}, SIIGBF_ICONONLY, &bitmap)) || !bitmap) return {};
    ComPtr<IWICBitmap> source;
    wic.CreateBitmapFromHBITMAP(bitmap, nullptr, WICBitmapUsePremultipliedAlpha, &source);
    DeleteObject(bitmap);
    return source;
}

ComPtr<IWICBitmap> TypeIcon(IWICImagingFactory& wic, const ShellIconKey& key) {
    const auto attributes = key.source == ShellIconKey::Source::FolderType ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
    const auto sample = L"file" + key.name;
    SHFILEINFOW info{};
    const UINT flags = SHGFI_USEFILEATTRIBUTES | SHGFI_ICON | (key.smallIcon ? SHGFI_SMALLICON : SHGFI_LARGEICON);
    if (!SHGetFileInfoW(sample.c_str(), attributes, &info, sizeof(info), flags) || !info.hIcon) return {};
    if (!key.smallIcon) {
        ComPtr<IImageList> list;
        HICON larger = nullptr;
        if (SUCCEEDED(SHGetImageList(SHIL_EXTRALARGE, IID_PPV_ARGS(&list))) &&
            SUCCEEDED(list->GetIcon(info.iIcon, ILD_TRANSPARENT, &larger)) && larger) {
            DestroyIcon(info.hIcon);
            info.hIcon = larger;
        }
    }
    ComPtr<IWICBitmap> source;
    wic.CreateBitmapFromHICON(info.hIcon, &source);
    DestroyIcon(info.hIcon);
    return source;
}

std::shared_ptr<const ShellIconImage> LoadShellIcon(IWICImagingFactory& wic, const ShellIconKey& key) {
    const auto bitmap = key.source == ShellIconKey::Source::Item ? ItemIcon(wic, key.name) : TypeIcon(wic, key);
    ComPtr<IWICBitmapSource> source;
    if (!bitmap || FAILED(WICConvertBitmapSource(GUID_WICPixelFormat32bppPBGRA, bitmap.Get(), &source))) return {};
    UINT width = 0, height = 0;
    if (FAILED(source->GetSize(&width, &height)) || !width || !height) return {};
    // 高 DPI 下系统图标可能大于文件视图的图集槽位。
    if (width > 64 || height > 64) {
        ComPtr<IWICBitmapScaler> scaler;
        if (FAILED(wic.CreateBitmapScaler(&scaler)) ||
            FAILED(scaler->Initialize(source.Get(), 64, 64, WICBitmapInterpolationModeFant))) return {};
        source = scaler;
        width = height = 64;
    }
    std::vector<uint8_t> pixels(width * height * 4);
    if (FAILED(source->CopyPixels(nullptr, width * 4, static_cast<UINT>(pixels.size()), pixels.data()))) return {};
    auto image = std::make_shared<ShellIconImage>();
    image->width = width;
    image->height = height;
    image->pixelHash = std::hash<std::string_view>{}({reinterpret_cast<const char*>(pixels.data()), pixels.size()});
    image->bgra = std::move(pixels);
    return image;
}

}

ShellIconKey ShellIconKey::ForEntry(std::wstring_view parent, std::wstring_view name, bool directory, bool smallIcon) {
    std::wstring ext;
    if (!directory) {
        const auto dot = name.rfind(L'.');
        if (dot != name.npos && dot + 1 < name.size() && name.find_first_of(L"\\/:*?\"<>|", dot) == name.npos) {
            ext = name.substr(dot);
            for (auto& ch : ext) ch = static_cast<wchar_t>(towlower(ch));
        }
    }
    if (!parent.empty() && (directory || HasOwnIcon(ext))) {
        std::wstring path(parent);
        if (path.back() != L'\\' && path.back() != L'/') path += L'\\';
        path += name;
        return {Source::Item, std::move(path), false};
    }
    return {directory ? Source::FolderType : Source::FileType, std::move(ext), smallIcon};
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

std::shared_ptr<const ShellIconImage> ShellIcons::Get(const ShellIconKey& key) {
    std::lock_guard lock(mutex_);
    if (const auto it = cache_.find(key); it != cache_.end()) {
        order_.splice(order_.begin(), order_, it->second.order);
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

void ShellIcons::StoreLocked(const ShellIconKey& key, std::shared_ptr<const ShellIconImage> image) {
    order_.push_front(key);
    cache_[key] = Entry{std::move(image), order_.begin()};
    while (cache_.size() > capacity_) {
        cache_.erase(order_.back());
        order_.pop_back();
    }
}

void ShellIcons::Run() {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    ComPtr<IWICImagingFactory> wic;
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
    for (;;) {
        ShellIconKey key;
        {
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
            if (stopping_) break;
            key = std::move(queue_.front());
            queue_.pop_front();
        }
        auto image = wic ? LoadShellIcon(*wic.Get(), key) : nullptr;
        {
            std::lock_guard lock(mutex_);
            pending_.erase(key);
            if (stopping_) break;
            StoreLocked(key, std::move(image));
        }
        if (notify_) notify_();
    }
    wic.Reset();
    if (SUCCEEDED(com)) CoUninitialize();
}

}
