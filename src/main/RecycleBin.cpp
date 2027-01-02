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
struct FreePidl {
    using pointer = PIDLIST_RELATIVE;
    void operator()(pointer pidl) const { ILFree(pidl); }
};
using RelativePidl = std::unique_ptr<ITEMIDLIST_RELATIVE, FreePidl>;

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

std::string PhysicalId(std::wstring_view path, const RecycleMetadata& metadata) {
    // 同一存储名可被再次使用，确认时的删除记录也属于项目标识。
    std::string id;
    id.reserve((path.size() + 1 + metadata.originalPath.size()) * sizeof(wchar_t) + 2 * sizeof(uint64_t));
    id.append(reinterpret_cast<const char*>(path.data()), path.size() * sizeof(wchar_t));
    id.append(sizeof(wchar_t), '\0');
    id.append(reinterpret_cast<const char*>(&metadata.deleted), sizeof(metadata.deleted));
    id.append(reinterpret_cast<const char*>(&metadata.size), sizeof(metadata.size));
    id.append(reinterpret_cast<const char*>(metadata.originalPath.data()), metadata.originalPath.size() * sizeof(wchar_t));
    return id;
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

HRESULT ReadRecycleMetadata(const std::wstring& path, DWORD sizeHint, RecycleMetadata& out,
                            std::vector<uint8_t>& bytes) {
    constexpr auto invalid = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    if (sizeHint < 24 || sizeHint > 1u << 20) return invalid;
    const auto full = path.size() < MAX_PATH ? path : xgfs::LongPath(path);
    const HANDLE file = CreateFileW(full.c_str(), GENERIC_READ,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                    FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(GetLastError());
    bytes.resize(sizeHint);
    DWORD got = 0;
    const auto hr = ReadFile(file, bytes.data(), sizeHint, &got, nullptr) ? S_OK : HRESULT_FROM_WIN32(GetLastError());
    CloseHandle(file);
    if (FAILED(hr)) return hr;
    if (got != sizeHint) return invalid;

    const uint64_t version = ReadUInt64(bytes.data());
    out.size = ReadUInt64(bytes.data() + 8);
    out.deleted = ReadUInt64(bytes.data() + 16);
    size_t chars = 0;
    size_t offset = 0;
    if (version == 2) {
        if (bytes.size() < 28) return invalid;
        chars = ReadUInt32(bytes.data() + 24);
        offset = 28;
        if (chars > (bytes.size() - offset) / sizeof(wchar_t)) return invalid;
    } else if (version == 1) {
        offset = 24;
        if (bytes.size() < offset + 260 * sizeof(wchar_t)) return invalid;
        chars = 260;
    } else {
        return invalid;
    }
    const auto* text = reinterpret_cast<const wchar_t*>(bytes.data() + offset);
    out.originalPath.assign(text, chars);
    if (const auto nul = out.originalPath.find(L'\0'); nul != std::wstring::npos)
        out.originalPath.resize(nul);
    return out.originalPath.empty() ? invalid : S_OK;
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
HRESULT ProcessPhysicalBin(const std::vector<PhysicalWork>& work, size_t& unreadable, Visitor visit) {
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
            std::vector<uint8_t> buffer;
            for (;;) {
                if (stopping.load(std::memory_order_relaxed)) break;
                const auto index = next.fetch_add(1, std::memory_order_relaxed);
                if (index >= work.size()) break;
                RecycleMetadata metadata;
                if (FAILED(ReadRecycleMetadata(work[index].metadataPath, work[index].metadataSize, metadata, buffer)))
                    continue;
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
    size_t received = 0;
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
        ++received;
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
    if (result == S_OK) unreadable += work.size() - received;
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
HRESULT EnumeratePhysicalBin(size_t& unreadable, Visitor visit) {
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

        struct Pair {
            DWORD content = INVALID_FILE_ATTRIBUTES;
            DWORD metadataSize = 0;
        };
        std::unordered_map<std::wstring, Pair> pairs;
        pairs.reserve(512);
        WIN32_FIND_DATAW data{};
        const auto pattern = xgfs::LongPath(bin + L"\\*");
        const HANDLE find = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &data, FindExSearchNameMatch,
                                             nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (find == INVALID_HANDLE_VALUE) {
            const auto error = GetLastError();
            if (error == ERROR_FILE_NOT_FOUND || error == ERROR_NOT_READY || error == ERROR_NO_MEDIA_IN_DRIVE)
                continue;
            return HRESULT_FROM_WIN32(error);
        }
        do {
            if (data.cFileName[0] != L'$' || !data.cFileName[1] || !data.cFileName[2]) continue;
            const auto kind = towupper(data.cFileName[1]);
            if (kind == L'R') pairs[data.cFileName + 2].content = data.dwFileAttributes;
            if (kind == L'I' && !(data.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))
                pairs[data.cFileName + 2].metadataSize = data.nFileSizeHigh ? 0 : data.nFileSizeLow;
        } while (FindNextFileW(find, &data));
        const auto error = GetLastError();
        FindClose(find);
        if (error != ERROR_NO_MORE_FILES) return HRESULT_FROM_WIN32(error);
        for (const auto& [suffix, pair] : pairs) {
            // Shell 还原或删除后可能保留孤立的 $I。只有仍存在的 $R 才是待处理项目。
            if (pair.content == INVALID_FILE_ATTRIBUTES) continue;
            if (!pair.metadataSize) {
                ++unreadable;
                continue;
            }
            work.push_back({bin + L"\\$I" + suffix, bin + L"\\$R" + suffix, pair.metadataSize, pair.content});
        }
    }
    return foundBin ? ProcessPhysicalBin(work, unreadable, visit) : S_FALSE;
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
        RelativePidl hold(child);
        hr = visit(folder.Get(), child);
        if (hr != S_OK) return hr;
    }
}

HRESULT CheckPair(const RecycleInfo& entry, const std::wstring& metadataPath) {
    const auto content = xgfs::LongPath(entry.parsingName);
    if (GetFileAttributesW(content.c_str()) == INVALID_FILE_ATTRIBUTES)
        return HRESULT_FROM_WIN32(GetLastError());
    WIN32_FILE_ATTRIBUTE_DATA data{};
    const auto record = xgfs::LongPath(metadataPath);
    if (!GetFileAttributesExW(record.c_str(), GetFileExInfoStandard, &data))
        return HRESULT_FROM_WIN32(GetLastError());
    if (data.nFileSizeHigh || (data.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    RecycleMetadata metadata;
    std::vector<uint8_t> buffer;
    const auto hr = ReadRecycleMetadata(metadataPath, data.nFileSizeLow, metadata, buffer);
    if (FAILED(hr)) return hr;
    return PhysicalId(entry.parsingName, metadata) == entry.id ? S_OK : HRESULT_FROM_WIN32(ERROR_RETRY);
}

HRESULT RemoveRecycledPath(const std::wstring& path, bool recursive) {
    if (!xgfs::RemoveWithRetry(path, recursive, 2, 40, nullptr)) {
        const DWORD error = GetLastError();
        return error ? HRESULT_FROM_WIN32(error) : E_FAIL;
    }
    // Core 将无法查询属性也视作不存在。只有确认内容消失后，才能删除对应的还原记录。
    const auto full = xgfs::LongPath(path);
    if (GetFileAttributesW(full.c_str()) != INVALID_FILE_ATTRIBUTES)
        return HRESULT_FROM_WIN32(ERROR_RETRY);
    const DWORD error = GetLastError();
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? S_OK : HRESULT_FROM_WIN32(error);
}

}

HRESULT PurgePhysicalItems(FileOperationResult& result) {
    const auto& request = result.request;
    const auto& items = request.recycled;
    if (request.kind != FileOperationKind::Purge || request.directory != kRecycleBinPath || items.empty())
        return E_INVALIDARG;
    std::wstring sid;
    if (!CurrentUserSid(sid)) return E_ACCESSDENIED;
    const auto parent = L":\\$Recycle.Bin\\" + sid + L"\\";
    std::unordered_set<std::wstring_view> seen;
    seen.reserve(items.size());
    std::unordered_set<wchar_t> drives;
    std::vector<std::wstring> metadata;
    metadata.reserve(items.size());
    for (const auto& item : items) {
        if (!item || item->id.empty() || item->shellIdentity) return E_INVALIDARG;
        const std::wstring_view path = item->parsingName;
        if (path.empty() || path.front() < L'A' || path.front() > L'Z' || !path.substr(1).starts_with(parent) ||
            !seen.insert(path).second) return E_INVALIDARG;
        const auto leaf = path.substr(1 + parent.size());
        if (!leaf.starts_with(L"$R") || leaf.size() <= 2 || !IsValidFileName(leaf)) return E_INVALIDARG;
        if (drives.insert(path.front()).second) {
            const auto root = item->parsingName.substr(0, 3);
            const auto type = GetDriveTypeW(root.c_str());
            if (type != DRIVE_FIXED && type != DRIVE_REMOVABLE && type != DRIVE_RAMDISK) return E_ACCESSDENIED;
            const auto bin = root + L"$Recycle.Bin";
            for (const auto& dir : {bin, bin + L"\\" + sid}) {
                const auto flags = GetFileAttributesW(dir.c_str());
                if (flags == INVALID_FILE_ATTRIBUTES) return HRESULT_FROM_WIN32(GetLastError());
                if (!(flags & FILE_ATTRIBUTE_DIRECTORY) || (flags & FILE_ATTRIBUTE_REPARSE_POINT)) return E_ACCESSDENIED;
            }
        }
        metadata.push_back(item->parsingName);
        metadata.back()[parent.size() + 2] = L'I';
    }

    const auto hardware = std::max(1u, std::thread::hardware_concurrency());
    const auto workers = std::min<size_t>(items.size(), std::min(8u, 2 * hardware));
    std::vector<HRESULT> outcomes(items.size());
    const auto run = [&](auto task) {
        std::atomic<size_t> next = 0;
        auto process = [&] {
            for (;;) {
                const auto index = next.fetch_add(1, std::memory_order_relaxed);
                if (index >= items.size()) return;
                outcomes[index] = task(*items[index], metadata[index]);
            }
        };
        std::vector<std::jthread> pool;
        for (size_t i = 1; i < workers; ++i) pool.emplace_back(process);
        process();
    };
    // 两轮之间等待所有校验结束，过期的批次不能先删掉其中一部分。
    run(CheckPair);
    for (const auto hr : outcomes) if (FAILED(hr)) return hr;
    run([](const RecycleInfo& entry, const std::wstring& path) {
        const auto hr = RemoveRecycledPath(entry.parsingName, true);
        return FAILED(hr) ? hr : RemoveRecycledPath(path, false);
    });
    HRESULT failure = S_OK;
    for (const auto hr : outcomes) {
        if (SUCCEEDED(hr)) ++result.completed;
        else if (SUCCEEDED(failure)) failure = hr;
    }
    return failure;
}

void LocalDirectory::BrowseRecycleBin(uint64_t generation) {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    Listing list;
    list.path = kRecycleBinPath;
    size_t sorted = 0;
    const auto com = OleInitialize(nullptr);
    auto next = Clock::now() + 2ms;
    size_t firstBatchLimit = 512;
    const auto append = [&](std::string id, std::wstring name, std::wstring from, std::wstring parsingName,
                            uint64_t size, uint64_t deleted, DWORD flags, bool shellIdentity) -> HRESULT {
        const auto index = static_cast<uint32_t>(list.recycled.size());
        list.recycled.push_back(std::make_shared<RecycleInfo>(
            std::move(id), std::move(from), std::move(parsingName), shellIdentity));
        if (name.empty()) name = L"未知名称";
        list.rows.push_back(std::make_shared<Entry>(std::move(name), size,
            (flags & FILE_ATTRIBUTE_DIRECTORY) != 0, deleted, flags, index));
        const auto now = Clock::now();
        if (now >= next || (firstBatchLimit && list.rows.size() >= firstBatchLimit)) {
            PublishBatch(list, sorted, generation);
            firstBatchLimit = 0;
            next = now + (sorted < 128 ? 16ms : sorted < 4096 ? 64ms : 250ms);
        }
        return S_OK;
    };
    const auto physical = FAILED(com) ? com : EnumeratePhysicalBin(list.unreadableRecycled,
        [&](const std::wstring& parsingName, RecycleMetadata metadata, DWORD flags) -> HRESULT {
            if (generation != generation_) return S_FALSE;
            const auto name = xgfs::FileName(metadata.originalPath);
            const auto from = xgfs::Parent(metadata.originalPath);
            return append(PhysicalId(parsingName, metadata), name, from, parsingName, metadata.size, metadata.deleted, flags,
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
    } else if (list.unreadableRecycled) {
        list.detail = std::to_wstring(list.unreadableRecycled) + L" 个回收站项目无法读取，暂不能清空，请按 F5 重试。";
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
    std::unordered_set<std::string_view> seen;
    for (const auto& entry : request.recycled) {
        if (!entry || entry->id.empty() || !seen.insert(entry->id).second) return E_INVALIDARG;
        if (!restore && !entry->shellIdentity) return E_INVALIDARG;
    }
    if (!restore) {
        // Shell 回退项可以没有物理路径。重新枚举并逐个匹配 PIDL，整批匹配后才 PerformOperations。
        const auto hr = EnumerateBin([&](IShellFolder2* parent, PCUITEMID_CHILD child) -> HRESULT {
            if (!seen.erase(ItemId(child))) return S_OK;
            ComPtr<IShellItem> item;
            auto status = SHCreateItemWithParent(nullptr, parent, child, IID_PPV_ARGS(&item));
            if (FAILED(status)) return status;
            auto* sink = addSink();
            if (!sink) return E_OUTOFMEMORY;
            status = operation->DeleteItem(item.Get(), sink);
            if (FAILED(status)) return status;
            return seen.empty() ? S_FALSE : S_OK;
        });
        if (FAILED(hr)) return hr;
        return seen.empty() ? S_OK : HRESULT_FROM_WIN32(ERROR_RETRY);
    }
    ComPtr<IShellFolder2> folder;
    auto hr = OpenBin(folder);
    if (FAILED(hr)) return hr;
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
        if (entry->parsingName.empty()) return E_INVALIDARG;
        if (!entry->shellIdentity &&
            GetFileAttributesW(xgfs::LongPath(entry->parsingName).c_str()) == INVALID_FILE_ATTRIBUTES) {
            result.error = L"回收站内容已变化，请重新选择";
            return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
        }
        auto path = entry->parsingName;
        PIDLIST_RELATIVE parsed = nullptr;
        hr = folder->ParseDisplayName(nullptr, nullptr, path.data(), nullptr, &parsed, nullptr);
        RelativePidl hold(parsed);
        const auto child = reinterpret_cast<PCUITEMID_CHILD>(parsed);
        if (FAILED(hr) || !child || (entry->shellIdentity && ItemId(child) != entry->id)) {
            result.error = L"回收站内容已变化，请重新选择";
            return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
        }
        ComPtr<IShellItem> item;
        hr = SHCreateItemWithParent(nullptr, folder.Get(), child, IID_PPV_ARGS(&item));
        if (FAILED(hr)) return hr;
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
    }
    for (auto& entry : prepared) {
        auto* sink = addSink();
        if (!sink) return E_OUTOFMEMORY;
        if (parents.insert(entry.from).second) result.affectedDirectories.push_back(entry.from);
        hr = operation->MoveItem(entry.item.Get(), entry.target.Get(), entry.name.c_str(), sink);
        if (FAILED(hr)) return hr;
    }
    return S_OK;
}

} // namespace filedeck
