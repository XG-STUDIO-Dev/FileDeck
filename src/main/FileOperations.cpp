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
#include "main/FileDrag.h"
#include "main/LocalDirectory.h"
#include "main/ShellMenu.h"

#include <shellapi.h>
#include <shlobj.h>
#include <sherrors.h>
#include <wrl/implements.h>
#include <xgfs/xgfs.h>
#include <xgshell/xgshell.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <unordered_set>
#include <utility>

namespace filedeck {
namespace {

using namespace Microsoft::WRL;

bool EqualInsensitive(std::wstring_view a, std::wstring_view b) {
    return a.size() == b.size() &&
           CompareStringOrdinal(a.data(), static_cast<int>(a.size()),
                                b.data(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}

bool Completed(HRESULT hr) {
    return hr == S_OK || hr == COPYENGINE_S_DONT_PROCESS_CHILDREN || hr == COPYENGINE_S_MERGE ||
           hr == COPYENGINE_S_KEEP_BOTH || hr == COPYENGINE_S_ALREADY_DONE;
}

class OperationSink final : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IFileOperationProgressSink> {
public:
    explicit OperationSink(bool recycle) : recycleOnly(recycle) {}

    const bool recycleOnly;
    HRESULT result = E_PENDING;

    void Record(HRESULT hr) {
        if (hr == COPYENGINE_S_PENDING || hr == COPYENGINE_S_PENDING_BATCH_COPY || hr == COPYENGINE_S_PENDING_DELETE)
            return;
        if (result == E_PENDING || Completed(result) || (SUCCEEDED(result) && FAILED(hr))) result = hr;
    }

    IFACEMETHODIMP PreDeleteItem(DWORD flags, IShellItem*) override {
        // Shell 可能因卷类型、大小或回收站策略改用永久删除。只接受可回收的操作。
        if (!recycleOnly || (flags & TSF_DELETE_RECYCLE_IF_POSSIBLE)) return S_OK;
        return result = COPYENGINE_E_RECYCLE_FORCE_NUKE;
    }
    IFACEMETHODIMP PostDeleteItem(DWORD, IShellItem*, HRESULT hr, IShellItem*) override {
        Record(hr);
        return S_OK;
    }
    IFACEMETHODIMP PostRenameItem(DWORD, IShellItem*, LPCWSTR, HRESULT hr, IShellItem*) override {
        Record(hr);
        return S_OK;
    }
    IFACEMETHODIMP StartOperations() override { return S_OK; }
    IFACEMETHODIMP FinishOperations(HRESULT) override { return S_OK; }
    IFACEMETHODIMP PreRenameItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }
    IFACEMETHODIMP PreMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return S_OK; }
    IFACEMETHODIMP PostMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT hr, IShellItem*) override {
        Record(hr);
        return S_OK;
    }
    IFACEMETHODIMP PreCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return S_OK; }
    IFACEMETHODIMP PostCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT hr, IShellItem*) override {
        Record(hr);
        return S_OK;
    }
    IFACEMETHODIMP PreNewItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }
    IFACEMETHODIMP PostNewItem(DWORD, IShellItem*, LPCWSTR, LPCWSTR, DWORD, HRESULT, IShellItem*) override { return S_OK; }
    IFACEMETHODIMP UpdateProgress(UINT, UINT) override { return S_OK; }
    IFACEMETHODIMP ResetTimer() override { return S_OK; }
    IFACEMETHODIMP PauseTimer() override { return S_OK; }
    IFACEMETHODIMP ResumeTimer() override { return S_OK; }
};

HRESULT ShellOperation(HWND owner, FileOperationResult& result) {
    const auto& request = result.request;
    ComPtr<IFileOperation> op;
    HRESULT hr = CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&op));
    if (FAILED(hr)) return hr;
    if (owner && FAILED(hr = op->SetOwnerWindow(owner))) return hr;

    const bool recycle = request.kind == FileOperationKind::Recycle;
    const bool restore = request.kind == FileOperationKind::Restore;
    const bool purge = request.kind == FileOperationKind::Purge;
    const bool bin = restore || purge;
    const bool move = request.kind == FileOperationKind::Move;
    const bool transfer = move || request.kind == FileOperationKind::Copy;
    DWORD flags = FOF_NO_CONNECTED_ELEMENTS;
    if (!owner) flags |= FOF_SILENT;
    else if (!bin) flags |= FOFX_ADDUNDORECORD | FOFX_SHOWELEVATIONPROMPT;
    if (purge) flags |= FOF_NO_UI | FOFX_NOCOPYHOOKS;
    else if (!transfer || !owner) flags |= FOF_NOERRORUI | FOFX_EARLYFAILURE;
    if (recycle) flags |= FOFX_RECYCLEONDELETE | FOF_WANTNUKEWARNING | FOF_NOCONFIRMATION;
    if (bin) flags |= FOF_NOCONFIRMATION;
    if (restore) flags |= FOF_RENAMEONCOLLISION | FOFX_PRESERVEFILEEXTENSIONS;
    if (transfer) {
        // 正常跨目录传输由 Shell 询问冲突；同目录复制和无窗口操作始终保留两份。
        if (!owner || (!move && std::ranges::all_of(request.sources, [&](const auto& path) {
                return EqualInsensitive(xgfs::Parent(path), request.directory);
            }))) flags |= FOF_RENAMEONCOLLISION | FOFX_PRESERVEFILEEXTENSIONS;
    }
    hr = op->SetOperationFlags(flags);
    if (FAILED(hr)) return hr;
    ComPtr<IShellItem> destination;
    if (transfer) {
        hr = SHCreateItemFromParsingName(request.directory.c_str(), nullptr, IID_PPV_ARGS(&destination));
        if (FAILED(hr)) return hr;
    }
    const auto& items = transfer ? request.sources : request.names;
    const auto count = bin ? request.recycled.size() : items.size();
    // 每个顶层项目独立记账，但整批只执行一次，保留 Shell 的批量冲突选择和撤销记录。
    std::vector<ComPtr<OperationSink>> sinks;
    sinks.reserve(count);
    auto addSink = [&] { return sinks.emplace_back(Make<OperationSink>(recycle)).Get(); };
    std::unordered_set<std::wstring> parents;
    HRESULT failure = S_OK;
    if (bin) {
        hr = PrepareRecycledItems(op.Get(), result, addSink);
        if (FAILED(hr)) return hr;
    } else for (const auto& source : items) {
        if (move) {
            const auto parent = xgfs::Parent(source);
            if (EqualInsensitive(parent, request.directory)) {
                ++result.skipped;
                continue;
            }
            if (parents.insert(parent).second) result.affectedDirectories.push_back(parent);
        }
        ComPtr<IShellItem> item;
        const auto path = transfer ? source : xgfs::Join(request.directory, source);
        hr = SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&item));
        if (transfer && (hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) ||
                         hr == HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND))) {
            failure = hr;
            continue;
        }
        if (FAILED(hr)) return hr;
        auto* sink = addSink();
        if (!sink) return E_OUTOFMEMORY;
        if (transfer) {
            hr = request.kind == FileOperationKind::Copy ?
                op->CopyItem(item.Get(), destination.Get(), nullptr, sink) :
                op->MoveItem(item.Get(), destination.Get(), nullptr, sink);
        } else {
            hr = recycle ? op->DeleteItem(item.Get(), sink)
                         : op->RenameItem(item.Get(), request.newName.c_str(), sink);
        }
        if (FAILED(hr)) return hr;
    }
    if (sinks.empty()) return failure;
    hr = op->PerformOperations();
    BOOL aborted = FALSE;
    const HRESULT checked = op->GetAnyOperationsAborted(&aborted);
    for (const auto& sink : sinks) {
        const HRESULT item = sink->result;
        if (Completed(item)) ++result.completed;
        else if (transfer && item == COPYENGINE_S_USER_IGNORED) ++result.skipped;
        else if (item != E_PENDING && FAILED(item) && SUCCEEDED(failure)) failure = item;
    }
    if (FAILED(failure)) return failure;
    if (FAILED(hr)) return hr;
    if (FAILED(checked)) return checked;
    if (result.completed + result.skipped != count || (aborted && result.completed == sinks.size()))
        return HRESULT_FROM_WIN32(ERROR_CANCELLED);
    return S_OK;
}

HRESULT Execute(HWND owner, FileOperationResult& result) {
    auto& request = result.request;
    if (request.kind == FileOperationKind::Purge) {
        if (request.directory != kRecycleBinPath || request.recycled.empty() || !request.recycled.front())
            return E_INVALIDARG;
        return request.recycled.front()->shellIdentity ? ShellOperation(nullptr, result) : PurgePhysicalItems(result);
    }
    if (request.kind == FileOperationKind::Restore)
        return ShellOperation(owner, result);
    if (IsVirtualFolder(request.directory)) return E_INVALIDARG;
    if (request.directory.empty()) return HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND);
    if (request.kind == FileOperationKind::QueryUndo || request.kind == FileOperationKind::Undo) {
        const bool invoke = request.kind == FileOperationKind::Undo;
        const auto hr = ShellUndo(owner, request.directory, invoke, request.undoLabel);
        if (hr == S_FALSE) result.error = invoke ? L"系统未执行撤销" : L"没有可撤销的系统文件操作";
        if (hr == HRESULT_FROM_WIN32(ERROR_RETRY)) result.error = L"系统撤销记录已改变，请重新确认";
        return hr;
    }
    if (request.kind == FileOperationKind::NewFolder) {
        // 在磁盘上独占创建，连续新建时无需等待上一条监听通知。
        for (int i = 1; i <= 10000; ++i) {
            request.newName = L"新建文件夹";
            if (i > 1) request.newName += L" (" + std::to_wstring(i) + L")";
            const auto path = xgfs::LongPath(xgfs::Join(request.directory, request.newName));
            if (CreateDirectoryW(path.c_str(), nullptr)) return S_OK;
            const auto error = GetLastError();
            if (error != ERROR_ALREADY_EXISTS && error != ERROR_FILE_EXISTS) return HRESULT_FROM_WIN32(error);
        }
        return HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS);
    }
    if (request.kind == FileOperationKind::Copy || request.kind == FileOperationKind::Move) {
        if (request.sources.empty()) return E_INVALIDARG;
        request.directory = xgfs::Normalize(request.directory);
        for (auto& path : request.sources) {
            if (path.empty()) return E_INVALIDARG;
            path = xgfs::Normalize(path);
            const std::wstring_view target = request.directory;
            if (EqualInsensitive(target.substr(0, path.size()), path) &&
                (target.size() == path.size() || target[path.size()] == L'\\')) return COPYENGINE_E_DEST_SUBTREE;
        }
        return ShellOperation(owner, result);
    }
    if (request.names.empty() || (request.kind != FileOperationKind::Recycle && request.names.size() != 1) ||
        !std::all_of(request.names.begin(), request.names.end(), IsValidFileName))
        return HRESULT_FROM_WIN32(ERROR_INVALID_NAME);
    const auto& name = request.names.front();
    if (request.kind == FileOperationKind::Open)
        return xgshell::OpenFile(xgfs::Join(request.directory, name)) ? S_OK : E_FAIL;
    if (request.kind == FileOperationKind::Rename) {
        if (!IsValidFileName(request.newName)) return HRESULT_FROM_WIN32(ERROR_INVALID_NAME);
        if (name == request.newName) return S_OK;
        if (!EqualInsensitive(name, request.newName) &&
            xgfs::Exists(xgfs::Join(request.directory, request.newName)))
            return HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS);
    }
    return ShellOperation(owner, result);
}

std::wstring ErrorText(HRESULT hr, FileOperationKind kind) {
    if (kind == FileOperationKind::Purge) {
        if (hr == HRESULT_FROM_WIN32(ERROR_RETRY)) return L"回收站内容已变化，请刷新后重试";
        if (hr == HRESULT_FROM_WIN32(ERROR_INVALID_DATA)) return L"无法核对回收站记录，请刷新后重试";
    }
    switch (hr) {
    case S_OK: return {};
    case HRESULT_FROM_WIN32(ERROR_DIR_NOT_EMPTY): return L"文件夹仍有未删除的内容";
    case HRESULT_FROM_WIN32(ERROR_WRITE_PROTECT): return L"磁盘受写保护";
    case HRESULT_FROM_WIN32(ERROR_INVALID_NAME): return L"名称无效";
    case COPYENGINE_E_SAME_FILE:
    case COPYENGINE_E_DEST_SAME_TREE: return L"源和目标相同";
    case COPYENGINE_E_DEST_SUBTREE: return L"不能传送到项目本身或其子目录";
    case COPYENGINE_E_FLD_IS_FILE_DEST:
    case COPYENGINE_E_FILE_IS_FLD_DEST: return L"目标中有同名项目，文件和文件夹无法互相替换";
    case COPYENGINE_E_ALREADY_EXISTS_NORMAL:
    case COPYENGINE_E_ALREADY_EXISTS_FOLDER:
    case COPYENGINE_E_ALREADY_EXISTS_READONLY:
    case COPYENGINE_E_ALREADY_EXISTS_SYSTEM:
    case HRESULT_FROM_WIN32(ERROR_FILE_EXISTS):
    case HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS): return L"已存在同名项目";
    case COPYENGINE_E_PATH_NOT_FOUND_SRC:
    case COPYENGINE_E_PATH_NOT_FOUND_DEST:
    case HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND):
    case HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND): return L"项目已不存在";
    case COPYENGINE_E_DISK_FULL:
    case HRESULT_FROM_WIN32(ERROR_DISK_FULL): return L"目标磁盘空间不足";
    case COPYENGINE_E_ACCESS_DENIED_SRC:
    case COPYENGINE_E_ACCESS_DENIED_DEST:
    case E_ACCESSDENIED: return L"没有操作权限";
    case COPYENGINE_E_SHARING_VIOLATION_SRC:
    case COPYENGINE_E_SHARING_VIOLATION_DEST:
    case HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION): return L"项目正被其他程序使用";
    case E_ABORT:
    case COPYENGINE_E_CANCELLED:
    case HRESULT_FROM_WIN32(ERROR_CANCELLED):
    case COPYENGINE_E_USER_CANCELLED: return L"操作已取消";
    case COPYENGINE_E_RECYCLE_FORCE_NUKE:
    case COPYENGINE_E_RECYCLE_SIZE_TOO_BIG:
    case COPYENGINE_E_RECYCLE_PATH_TOO_LONG:
    case COPYENGINE_E_RECYCLE_BIN_NOT_FOUND: return L"无法移到回收站，已取消删除";
    case E_FAIL: return L"系统无法完成操作";
    default:
        wchar_t text[48];
        swprintf_s(text, L"操作失败 (0x%08X)", static_cast<unsigned>(hr));
        return text;
    }
}

}

bool IsValidFileName(std::wstring_view name) {
    if (name.empty() || name.size() > 255 || name.back() == L'.' || name.back() == L' ' ||
        name.find_first_of(L"<>:\"/\\|?*") != name.npos ||
        std::any_of(name.begin(), name.end(), [](wchar_t c) { return c < 32; })) return false;
    auto base = name.substr(0, name.find(L'.'));
    while (!base.empty() && base.back() == L' ') base.remove_suffix(1);
    for (auto reserved : {L"CON", L"PRN", L"AUX", L"NUL", L"CONIN$", L"CONOUT$"})
        if (EqualInsensitive(base, reserved)) return false;
    if (base.size() == 4 && std::wstring_view(L"123456789¹²³").find(base.back()) != name.npos &&
        (EqualInsensitive(base.substr(0, 3), L"COM") || EqualInsensitive(base.substr(0, 3), L"LPT")))
        return false;
    return true;
}

FileOperationQueue::FileOperationQueue(std::function<void()> notify, HWND owner)
    : notify_(std::move(notify)), owner_(owner), worker_(&FileOperationQueue::Run, this) {}

FileOperationQueue::~FileOperationQueue() {
    {
        std::lock_guard lock(mutex_);
        closing_ = true;
    }
    wake_.notify_one();
    worker_.join();
}

void FileOperationQueue::Enqueue(FileOperationRequest request) {
    {
        std::lock_guard lock(mutex_);
        if (closing_) return;
        queue_.push_back(std::move(request));
    }
    wake_.notify_one();
}

std::deque<FileOperationResult> FileOperationQueue::Take() {
    std::lock_guard lock(mutex_);
    return std::exchange(results_, {});
}

void FileOperationQueue::Run() {
    const auto com = OleInitialize(nullptr);
    for (;;) {
        FileOperationResult result;
        {
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [&] { return closing_ || !queue_.empty(); });
            if (closing_) break;
            result.request = std::move(queue_.front());
            queue_.pop_front();
        }
        const auto hr = FAILED(com) ? com : Execute(owner_, result);
        if (result.error.empty()) result.error = ErrorText(hr, result.request.kind);
        bool notify;
        {
            std::lock_guard lock(mutex_);
            if (closing_) break;
            notify = results_.empty();
            results_.push_back(std::move(result));
        }
        if (notify) notify_();
    }
    if (SUCCEEDED(com)) OleUninitialize();
}

namespace {

constexpr wchar_t kPreferredDropEffect[] = L"Preferred DropEffect";

HGLOBAL MakeDropFiles(const std::vector<std::wstring>& paths) {
    size_t chars = 1;
    for (const auto& path : paths) chars += path.size() + 1;
    if (chars > (std::numeric_limits<SIZE_T>::max() - sizeof(DROPFILES)) / sizeof(wchar_t))
        return nullptr;
    const SIZE_T bytes = sizeof(DROPFILES) + chars * sizeof(wchar_t);
    HGLOBAL memory = GlobalAlloc(GHND, bytes);
    if (!memory) return nullptr;
    auto* drop = static_cast<DROPFILES*>(GlobalLock(memory));
    if (!drop) {
        GlobalFree(memory);
        return nullptr;
    }
    drop->pFiles = sizeof(DROPFILES);
    drop->fWide = TRUE;
    auto* text = reinterpret_cast<wchar_t*>(reinterpret_cast<BYTE*>(drop) + sizeof(DROPFILES));
    for (const auto& path : paths) {
        std::memcpy(text, path.c_str(), (path.size() + 1) * sizeof(wchar_t));
        text += path.size() + 1;
    }
    *text = L'\0';
    GlobalUnlock(memory);
    return memory;
}

bool ReadClipboardData(ClipboardFiles& files) {
    files = {};
    if (!OpenClipboard(nullptr)) return false;
    const auto drop = static_cast<HDROP>(GetClipboardData(CF_HDROP));
    if (!drop) {
        CloseClipboard();
        return false;
    }
    const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
    files.paths.reserve(count);
    for (UINT i = 0; i < count; ++i) {
        const UINT length = DragQueryFileW(drop, i, nullptr, 0);
        std::wstring path(length + 1, L'\0');
        if (DragQueryFileW(drop, i, path.data(), length + 1) != length) {
            files = {};
            CloseClipboard();
            return false;
        }
        path.resize(length);
        files.paths.push_back(std::move(path));
    }
    const UINT effectFormat = RegisterClipboardFormatW(kPreferredDropEffect);
    if (effectFormat) {
        const auto memory = GetClipboardData(effectFormat);
        if (memory && GlobalSize(memory) >= sizeof(DWORD)) {
            if (const auto effect = static_cast<const DWORD*>(GlobalLock(memory))) {
                files.move = (*effect & DROPEFFECT_MOVE) != 0;
                GlobalUnlock(memory);
            }
        }
    }
    CloseClipboard();
    return !files.paths.empty();
}

}

Microsoft::WRL::ComPtr<IDataObject> CreateFileDragData(const std::vector<std::wstring>& paths) {
    Microsoft::WRL::ComPtr<IDataObject> object;
    if (paths.empty() || FAILED(SHCreateDataObject(nullptr, 0, nullptr, nullptr, IID_PPV_ARGS(&object)))) return {};
    FORMATETC format{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    STGMEDIUM data{TYMED_HGLOBAL};
    data.hGlobal = MakeDropFiles(paths);
    if (!data.hGlobal) return {};
    if (FAILED(object->SetData(&format, &data, TRUE))) {
        ReleaseStgMedium(&data);
        return {};
    }
    return object;
}

bool SetClipboardFiles(const std::vector<std::wstring>& paths, bool move) {
    if (paths.empty() || !OpenClipboard(GetActiveWindow())) return false;
    if (!EmptyClipboard()) {
        CloseClipboard();
        return false;
    }
    HGLOBAL drop = MakeDropFiles(paths);
    if (!drop || !SetClipboardData(CF_HDROP, drop)) {
        if (drop) GlobalFree(drop);
        CloseClipboard();
        return false;
    }
    const UINT effectFormat = RegisterClipboardFormatW(kPreferredDropEffect);
    if (effectFormat) {
        HGLOBAL effect = GlobalAlloc(GHND, sizeof(DWORD));
        if (effect) {
            if (auto* value = static_cast<DWORD*>(GlobalLock(effect))) {
                *value = move ? DROPEFFECT_MOVE : DROPEFFECT_COPY;
                GlobalUnlock(effect);
                if (!SetClipboardData(effectFormat, effect)) GlobalFree(effect);
            } else {
                GlobalFree(effect);
            }
        }
    }
    CloseClipboard();
    return true;
}

bool ReadClipboardFiles(ClipboardFiles& files) {
    return ReadClipboardData(files);
}

bool HasClipboardFiles() {
    if (!OpenClipboard(nullptr)) return false;
    const bool available = IsClipboardFormatAvailable(CF_HDROP) != FALSE;
    CloseClipboard();
    return available;
}

} // namespace filedeck
