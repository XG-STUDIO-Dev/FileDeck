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

#include <windows.h>
#include <shlobj.h>
#include <propkey.h>
#include <propvarutil.h>
#include <sddl.h>
#include <wrl/client.h>
#include <xgfs/xgfs.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <chrono>
#include <cwctype>
#include <deque>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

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

struct RecycleMetadata {
    uint64_t size = 0;
    uint64_t deleted = 0;
    std::wstring originalPath;
};

struct PhysicalWork {
    std::wstring metadataPath;
    std::wstring parsingName;
    DWORD metadataSize = 0;
    DWORD attributes = 0;
};

struct PhysicalResult {
    std::wstring parsingName;
    RecycleMetadata metadata;
    DWORD attributes = 0;
};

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

std::string PhysicalId(std::wstring_view path) {
    return {reinterpret_cast<const char*>(path.data()), path.size() * sizeof(wchar_t)};
}

uint64_t ReadUInt64(const uint8_t* data) {
    uint64_t value = 0;
    std::memcpy(&value, data, sizeof(value));
    return value;
}

uint32_t ReadUInt32(const uint8_t* data) {
    uint32_t value = 0;
    std::memcpy(&value, data, sizeof(value));
    return value;
}

bool ReadRecycleMetadata(const std::wstring& path, DWORD sizeHint, RecycleMetadata& out) {
    if (!sizeHint || sizeHint > 1u << 20) return false;
    const auto full = path.size() < MAX_PATH ? path : xgfs::LongPath(path);
    const HANDLE file = CreateFileW(full.c_str(), GENERIC_READ,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    std::vector<uint8_t> bytes(sizeHint);
    DWORD got = 0;
    const bool read = ReadFile(file, bytes.data(), sizeHint, &got, nullptr) != FALSE;
    CloseHandle(file);
    if (!read || got < 24) return false;
    bytes.resize(got);

    const uint64_t version = ReadUInt64(bytes.data());
    out.size = ReadUInt64(bytes.data() + 8);
    out.deleted = ReadUInt64(bytes.data() + 16);
    size_t chars = 0;
    size_t offset = 0;
    if (version == 2) {
        if (bytes.size() < 28) return false;
        chars = ReadUInt32(bytes.data() + 24);
        offset = 28;
        if (chars > (bytes.size() - offset) / sizeof(wchar_t)) return false;
    } else if (version == 1) {
        offset = 24;
        if (bytes.size() < offset + 260 * sizeof(wchar_t)) return false;
        chars = 260;
    } else {
        return false;
    }
    const auto* text = reinterpret_cast<const wchar_t*>(bytes.data() + offset);
    out.originalPath.assign(text, chars);
    if (const auto nul = out.originalPath.find(L'\0'); nul != std::wstring::npos)
        out.originalPath.resize(nul);
    return !out.originalPath.empty();
}

bool CurrentUserSid(std::wstring& sid) {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    DWORD bytes = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &bytes);
    if (!bytes) {
        CloseHandle(token);
        return false;
    }
    std::vector<uint8_t> buffer(bytes);
    const bool read = GetTokenInformation(token, TokenUser, buffer.data(), bytes, &bytes) != FALSE;
    CloseHandle(token);
    if (!read) return false;
    LPWSTR text = nullptr;
    const auto* user = reinterpret_cast<const TOKEN_USER*>(buffer.data());
    if (!ConvertSidToStringSidW(user->User.Sid, &text) || !text) return false;
    sid = text;
    LocalFree(text);
    return !sid.empty();
}

template<class Visitor>
HRESULT ProcessPhysicalBin(const std::vector<PhysicalWork>& work, Visitor visit) {
    if (work.empty()) return S_OK;
    const auto hardware = std::max(1u, std::thread::hardware_concurrency());
    const auto workerCount = std::min<size_t>(work.size(), std::min<size_t>(16, hardware * 4u));
    std::atomic<size_t> next = 0;
    std::atomic_bool stopping = false;
    std::mutex mutex;
    std::condition_variable readyChanged;
    std::condition_variable spaceChanged;
    std::deque<PhysicalResult> ready;
    size_t active = workerCount;
    constexpr size_t maxReady = 256;
    std::vector<std::thread> workers;
    workers.reserve(workerCount);
    for (size_t n = 0; n < workerCount; ++n) {
        workers.emplace_back([&] {
            for (;;) {
                if (stopping.load(std::memory_order_relaxed)) break;
                const auto index = next.fetch_add(1, std::memory_order_relaxed);
                if (index >= work.size()) break;
                RecycleMetadata metadata;
                if (!ReadRecycleMetadata(work[index].metadataPath, work[index].metadataSize, metadata)) continue;
                std::unique_lock lock(mutex);
                spaceChanged.wait(lock, [&] { return stopping.load(std::memory_order_relaxed) ||
                                                     ready.size() < maxReady; });
                if (stopping.load(std::memory_order_relaxed)) break;
                ready.push_back(PhysicalResult{work[index].parsingName, std::move(metadata), work[index].attributes});
                lock.unlock();
                readyChanged.notify_one();
            }
            {
                std::lock_guard lock(mutex);
                --active;
            }
            readyChanged.notify_all();
            spaceChanged.notify_all();
        });
    }

    HRESULT result = S_OK;
    for (;;) {
        PhysicalResult item;
        {
            std::unique_lock lock(mutex);
            readyChanged.wait(lock, [&] { return !ready.empty() || active == 0; });
            if (ready.empty()) {
                if (active == 0) break;
                continue;
            }
            item = std::move(ready.front());
            ready.pop_front();
        }
        spaceChanged.notify_one();
        result = visit(item.parsingName, std::move(item.metadata), item.attributes);
        if (result != S_OK) {
            stopping.store(true, std::memory_order_relaxed);
            readyChanged.notify_all();
            spaceChanged.notify_all();
            break;
        }
    }
    stopping.store(true, std::memory_order_relaxed);
    readyChanged.notify_all();
    spaceChanged.notify_all();
    for (auto& worker : workers) worker.join();
    return result;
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
HRESULT EnumeratePhysicalBin(Visitor visit) {
    std::wstring sid;
    if (!CurrentUserSid(sid)) return S_FALSE;
    const DWORD drives = GetLogicalDrives();
    if (!drives) return HRESULT_FROM_WIN32(GetLastError());
    bool foundBin = false;
    std::vector<PhysicalWork> work;
    for (int index = 0; index < 26; ++index) {
        if (!(drives & (1u << index))) continue;
        const std::wstring root{static_cast<wchar_t>(L'A' + index), L':', L'\\'};
        const auto type = GetDriveTypeW(root.c_str());
        if (type != DRIVE_FIXED && type != DRIVE_REMOVABLE && type != DRIVE_RAMDISK) continue;
        const auto bin = root + L"$Recycle.Bin\\" + sid;
        const auto binAttributes = GetFileAttributesW(xgfs::LongPath(bin).c_str());
        if (binAttributes == INVALID_FILE_ATTRIBUTES) {
            const auto error = GetLastError();
            if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND &&
                error != ERROR_NOT_READY && error != ERROR_NO_MEDIA_IN_DRIVE) {
                return HRESULT_FROM_WIN32(error);
            }
            continue;
        }
        if (!(binAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        foundBin = true;

        std::unordered_map<std::wstring, DWORD> recycledAttributes;
        WIN32_FIND_DATAW entry{};
        const auto allPattern = xgfs::LongPath(bin + L"\\*");
        const HANDLE all = FindFirstFileExW(allPattern.c_str(), FindExInfoBasic, &entry, FindExSearchNameMatch,
                                            nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (all != INVALID_HANDLE_VALUE) {
            do {
                if (entry.cFileName[0] == L'$' && towupper(entry.cFileName[1]) == L'R')
                    recycledAttributes.emplace(entry.cFileName, entry.dwFileAttributes);
            } while (FindNextFileW(all, &entry));
            const auto allError = GetLastError();
            FindClose(all);
            if (allError != ERROR_NO_MORE_FILES) return HRESULT_FROM_WIN32(allError);
        } else {
            const auto error = GetLastError();
            if (error != ERROR_FILE_NOT_FOUND && error != ERROR_NOT_READY && error != ERROR_NO_MEDIA_IN_DRIVE)
                return HRESULT_FROM_WIN32(error);
        }

        WIN32_FIND_DATAW data{};
        const auto pattern = xgfs::LongPath(bin + L"\\$I*");
        const HANDLE find = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &data, FindExSearchNameMatch,
                                             nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (find == INVALID_HANDLE_VALUE) {
            const auto error = GetLastError();
            if (error == ERROR_FILE_NOT_FOUND || error == ERROR_NOT_READY || error == ERROR_NO_MEDIA_IN_DRIVE)
                continue;
            return HRESULT_FROM_WIN32(error);
        }
        do {
            if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            if (data.cFileName[0] != L'$' || towupper(data.cFileName[1]) != L'I') continue;
            const auto metadataName = std::wstring(data.cFileName);
            const auto metadataPath = bin + L'\\' + metadataName;
            if (data.nFileSizeHigh) continue;
            const auto name = metadataName.size() > 1 ? L"$R" + metadataName.substr(2) : L"";
            if (name.empty()) continue;
            const auto recycled = recycledAttributes.find(name);
            if (recycled == recycledAttributes.end()) continue;
            work.push_back({metadataPath, bin + L'\\' + name, data.nFileSizeLow, recycled->second});
        } while (FindNextFileW(find, &data));
        const auto error = GetLastError();
        FindClose(find);
        if (error != ERROR_NO_MORE_FILES) return HRESULT_FROM_WIN32(error);
    }
    return foundBin ? ProcessPhysicalBin(work, visit) : S_FALSE;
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
    const auto append = [&](std::string id, std::wstring name, std::wstring from, std::wstring parsingName,
                            uint64_t size, uint64_t deleted, DWORD flags, bool shellIdentity) -> HRESULT {
        const auto index = static_cast<uint32_t>(list.recycled.size());
        list.recycled.push_back(std::make_shared<RecycleInfo>(
            std::move(id), std::move(from), std::move(parsingName), shellIdentity));
        if (name.empty()) name = L"未知名称";
        list.rows.push_back(std::make_shared<Entry>(std::move(name), size,
            (flags & FILE_ATTRIBUTE_DIRECTORY) != 0, deleted, flags, index));
        if (Clock::now() >= next) {
            PublishBatch(list, sorted, generation);
            next = Clock::now() + (sorted < 128 ? 16ms : sorted < 4096 ? 64ms : 250ms);
        }
        return S_OK;
    };
    const auto physical = FAILED(com) ? com : EnumeratePhysicalBin(
        [&](const std::wstring& parsingName, RecycleMetadata metadata, DWORD flags) -> HRESULT {
            if (generation != generation_) return S_FALSE;
            const auto name = xgfs::FileName(metadata.originalPath);
            const auto from = xgfs::Parent(metadata.originalPath);
            return append(PhysicalId(parsingName), name, from, parsingName, metadata.size, metadata.deleted, flags,
                          false);
        });
    const auto hr = physical == S_FALSE && generation == generation_ ? EnumerateBin(
        [&](IShellFolder2* folder, PCUITEMID_CHILD child) -> HRESULT {
            if (generation != generation_) return S_FALSE;
            auto name = ReadString(folder, child, fileName);
            auto from = ReadString(folder, child, originalFolder);
            auto parsingName = ReadString(folder, child, parsingPath);
            VARIANT value{};
            FILETIME deleted{};
            if (SUCCEEDED(folder->GetDetailsEx(child, &dateDeleted, &value)))
                VariantToFileTime(value, PSTF_UTC, &deleted);
            VariantClear(&value);
            ULONGLONG size = 0;
            if (SUCCEEDED(folder->GetDetailsEx(child, &fileSize, &value))) VariantToUInt64(value, &size);
            VariantClear(&value);
            DWORD flags = 0;
            if (FAILED(folder->GetDetailsEx(child, &attributes, &value)) ||
                FAILED(VariantToUInt32(value, &flags))) {
                SFGAOF type = SFGAO_FOLDER;
                if (SUCCEEDED(folder->GetAttributesOf(1, &child, &type)) && (type & SFGAO_FOLDER))
                    flags |= FILE_ATTRIBUTE_DIRECTORY;
            }
            VariantClear(&value);
            return append(std::string(ItemId(child)), std::move(name), std::move(from), std::move(parsingName),
                          size, (uint64_t{deleted.dwHighDateTime} << 32) | deleted.dwLowDateTime, flags, true);
        }) : physical;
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
    struct Prepared {
        ComPtr<IShellItem> item;
        ComPtr<IShellItem> target;
        std::wstring name;
        std::wstring from;
    };
    std::vector<Prepared> prepared;
    prepared.reserve(request.recycled.size());

    // 只让回收站重新解析所选项，核对完整子项标识；整批验证通过后队列才会执行。
    for (const auto& entry : request.recycled) {
        if (!entry || entry->id.empty() || entry->parsingName.empty() || !seen.insert(entry->id).second)
            return E_INVALIDARG;
        if (!entry->shellIdentity &&
            GetFileAttributesW(xgfs::LongPath(entry->parsingName).c_str()) == INVALID_FILE_ATTRIBUTES) {
            result.error = L"回收站内容已变化，请重新选择";
            return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
        }
        auto path = entry->parsingName;
        PIDLIST_RELATIVE parsed = nullptr;
        hr = folder->ParseDisplayName(nullptr, nullptr, path.data(), nullptr, &parsed, nullptr);
        std::unique_ptr<ITEMIDLIST, decltype(&CoTaskMemFree)> hold(parsed, CoTaskMemFree);
        const auto child = reinterpret_cast<PCUITEMID_CHILD>(parsed);
        if (FAILED(hr) || !child || (entry->shellIdentity && ItemId(child) != entry->id)) {
            result.error = L"回收站内容已变化，请重新选择";
            return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
        }
        ComPtr<IShellItem> item;
        hr = SHCreateItemWithParent(nullptr, folder.Get(), child, IID_PPV_ARGS(&item));
        if (FAILED(hr)) return hr;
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
            prepared.push_back({std::move(item), std::move(target), name, from});
        } else {
            prepared.push_back({std::move(item), {}, {}, {}});
        }
    }
    for (auto& entry : prepared) {
        auto* sink = addSink();
        if (!sink) return E_OUTOFMEMORY;
        if (restore) {
            if (parents.insert(entry.from).second) result.affectedDirectories.push_back(entry.from);
            hr = operation->MoveItem(entry.item.Get(), entry.target.Get(), entry.name.c_str(), sink);
        } else {
            hr = operation->DeleteItem(entry.item.Get(), sink);
        }
        if (FAILED(hr)) return hr;
    }
    return S_OK;
}

} // namespace filedeck
