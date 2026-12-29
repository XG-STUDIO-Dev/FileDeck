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

#include "main/FileOperations.h"
#include "main/LocalDirectory.h"

#include <shlobj.h>
#include <propkey.h>
#include <propvarutil.h>
#include <wrl/client.h>

#include <chrono>
#include <unordered_set>

namespace filedeck {
namespace {

using Microsoft::WRL::ComPtr;
const PROPERTYKEY originalFolder{FMTID_Displaced, PID_DISPLACED_FROM};
const PROPERTYKEY dateDeleted{FMTID_Displaced, PID_DISPLACED_DATE};
// 回收站的 System.ItemName 是内部存储名，System.FileName 才是带扩展名的原名。
constexpr PROPERTYKEY fileName = INIT_PKEY_FileName;
constexpr PROPERTYKEY parsingPath = INIT_PKEY_ParsingPath;
constexpr PROPERTYKEY fileSize = INIT_PKEY_Size;
constexpr PROPERTYKEY attributes = INIT_PKEY_FileAttributes;

std::wstring ReadString(IShellFolder2* folder, PCUITEMID_CHILD child, const PROPERTYKEY& key) {
    VARIANT value{};
    std::wstring text;
    if (SUCCEEDED(folder->GetDetailsEx(child, &key, &value)) && value.vt == VT_BSTR && value.bstrVal)
        text = value.bstrVal;
    VariantClear(&value);
    return text;
}

std::string_view ItemId(PCUITEMID_CHILD child) {
    return {reinterpret_cast<const char*>(child), ILGetSize(child)};
}

HRESULT OpenBin(ComPtr<IShellFolder2>& folder) {
    PIDLIST_ABSOLUTE root = nullptr;
    auto hr = SHGetKnownFolderIDList(FOLDERID_RecycleBinFolder, KF_FLAG_DEFAULT, nullptr, &root);
    if (FAILED(hr)) return hr;
    hr = SHBindToObject(nullptr, root, nullptr, IID_PPV_ARGS(&folder));
    ILFree(root);
    return hr;
}

template<class Visitor>
HRESULT EnumerateBin(Visitor visit) {
    ComPtr<IShellFolder2> folder;
    auto hr = OpenBin(folder);
    if (FAILED(hr)) return hr;
    ComPtr<IEnumIDList> items;
    hr = folder->EnumObjects(nullptr, SHCONTF_FOLDERS | SHCONTF_NONFOLDERS | SHCONTF_INCLUDEHIDDEN, &items);
    if (FAILED(hr) || !items) return hr;
    for (;;) {
        PITEMID_CHILD child = nullptr;
        hr = items->Next(1, &child, nullptr);
        if (hr != S_OK) return hr == S_FALSE ? S_OK : hr;
        std::unique_ptr<ITEMID_CHILD, decltype(&CoTaskMemFree)> hold(child, CoTaskMemFree);
        hr = visit(folder.Get(), child);
        if (hr != S_OK) return hr;
    }
}

}

void LocalDirectory::BrowseRecycleBin(uint64_t generation) {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    Listing list;
    list.path = kRecycleBinPath;
    size_t sorted = 0;
    const auto com = OleInitialize(nullptr);
    auto next = Clock::now() + 16ms;
    const auto hr = FAILED(com) ? com : EnumerateBin([&](IShellFolder2* folder, PCUITEMID_CHILD child) -> HRESULT {
        if (generation != generation_) return S_FALSE;
        auto name = ReadString(folder, child, fileName);
        auto from = ReadString(folder, child, originalFolder);
        auto parsingName = ReadString(folder, child, parsingPath);
        VARIANT value{};
        FILETIME deleted{};
        if (SUCCEEDED(folder->GetDetailsEx(child, &dateDeleted, &value))) VariantToFileTime(value, PSTF_UTC, &deleted);
        VariantClear(&value);
        ULONGLONG size = 0;
        if (SUCCEEDED(folder->GetDetailsEx(child, &fileSize, &value))) VariantToUInt64(value, &size);
        VariantClear(&value);
        DWORD flags = 0;
        if (FAILED(folder->GetDetailsEx(child, &attributes, &value)) || FAILED(VariantToUInt32(value, &flags))) {
            SFGAOF type = SFGAO_FOLDER;
            if (SUCCEEDED(folder->GetAttributesOf(1, &child, &type)) && (type & SFGAO_FOLDER))
                flags |= FILE_ATTRIBUTE_DIRECTORY;
        }
        VariantClear(&value);
        const auto index = static_cast<uint32_t>(list.recycled.size());
        list.recycled.push_back(std::make_shared<RecycleInfo>(std::string(ItemId(child)), std::move(from),
                                                             std::move(parsingName)));
        if (name.empty()) name = L"未知名称";
        list.rows.push_back(std::make_shared<Entry>(std::move(name), size, (flags & FILE_ATTRIBUTE_DIRECTORY) != 0,
            (uint64_t{deleted.dwHighDateTime} << 32) | deleted.dwLowDateTime, flags, index));
        if (Clock::now() >= next) {
            PublishBatch(list, sorted, generation);
            // Shell 逐项返回较慢，大列表降低快照频率，避免反复复制全部行索引。
            next = Clock::now() + (sorted < 128 ? 16ms : sorted < 4096 ? 64ms : 250ms);
        }
        return S_OK;
    });
    if (SUCCEEDED(com)) OleUninitialize();
    if (generation != generation_) return;
    if (FAILED(hr)) {
        list.error = static_cast<uint32_t>(hr);
        list.detail = L"无法读取 Windows 回收站，请刷新重试。";
    }
    list.SortBatch(sorted);
    list.complete = true;
    Publish(std::make_shared<Listing>(std::move(list)), generation);
}

HRESULT PrepareRecycledItems(IFileOperation* operation, FileOperationResult& result,
                             const std::function<IFileOperationProgressSink*()>& addSink) {
    const auto& request = result.request;
    const bool restore = request.kind == FileOperationKind::Restore;
    if ((!restore && request.kind != FileOperationKind::Purge) || request.directory != kRecycleBinPath ||
        request.recycled.empty()) return E_INVALIDARG;
    ComPtr<IShellFolder2> folder;
    auto hr = OpenBin(folder);
    if (FAILED(hr)) return hr;
    std::unordered_set<std::string_view> seen;
    std::unordered_set<std::wstring> parents;

    // 只让回收站重新解析所选项，核对完整子项标识；整批验证通过后队列才会执行。
    for (const auto& entry : request.recycled) {
        if (!entry || entry->id.empty() || entry->parsingName.empty() || !seen.insert(entry->id).second)
            return E_INVALIDARG;
        auto path = entry->parsingName;
        PIDLIST_RELATIVE parsed = nullptr;
        hr = folder->ParseDisplayName(nullptr, nullptr, path.data(), nullptr, &parsed, nullptr);
        std::unique_ptr<ITEMIDLIST, decltype(&CoTaskMemFree)> hold(parsed, CoTaskMemFree);
        const auto child = reinterpret_cast<PCUITEMID_CHILD>(parsed);
        if (FAILED(hr) || !child || ItemId(child) != entry->id) {
            result.error = L"回收站内容已变化，请重新选择";
            return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
        }
        ComPtr<IShellItem> item;
        hr = SHCreateItemWithParent(nullptr, folder.Get(), child, IID_PPV_ARGS(&item));
        if (FAILED(hr)) return hr;
        auto* sink = addSink();
        if (!sink) return E_OUTOFMEMORY;
        if (restore) {
            const auto from = ReadString(folder.Get(), child, originalFolder);
            const auto name = ReadString(folder.Get(), child, fileName);
            if (from.empty() || !IsValidFileName(name)) return HRESULT_FROM_WIN32(ERROR_INVALID_NAME);
            ComPtr<IShellItem> target;
            hr = SHCreateItemFromParsingName(from.c_str(), nullptr, IID_PPV_ARGS(&target));
            if (FAILED(hr)) {
                result.error = L"无法访问原位置：" + from;
                return hr;
            }
            if (parents.insert(from).second) result.affectedDirectories.push_back(from);
            hr = operation->MoveItem(item.Get(), target.Get(), name.c_str(), sink);
        } else {
            hr = operation->DeleteItem(item.Get(), sink);
        }
        if (FAILED(hr)) return hr;
    }
    return S_OK;
}

} // namespace filedeck
