#include "main/FileOperations.h"
#include "main/FileDrag.h"

#include <shellapi.h>
#include <shlobj.h>
#include <sherrors.h>
#include <wrl/implements.h>
#include <xgfs/xgfs.h>
#include <xgshell/xgshell.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <utility>

namespace filedeck {
namespace {

using namespace Microsoft::WRL;

bool EqualInsensitive(std::wstring_view a, std::wstring_view b) {
    return a.size() == b.size() &&
           CompareStringOrdinal(a.data(), static_cast<int>(a.size()),
                                b.data(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}

// Shell 可能因卷类型、大小或回收站策略改用永久删除。只接受可回收的操作。
class OperationSink final : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IFileOperationProgressSink> {
public:
    HRESULT result = E_PENDING;

    IFACEMETHODIMP PreDeleteItem(DWORD flags, IShellItem*) override {
        if (flags & TSF_DELETE_RECYCLE_IF_POSSIBLE) return S_OK;
        return result = COPYENGINE_E_RECYCLE_FORCE_NUKE;
    }
    IFACEMETHODIMP PostDeleteItem(DWORD, IShellItem*, HRESULT hr, IShellItem*) override {
        if (result == E_PENDING || result == S_OK || result == COPYENGINE_S_DONT_PROCESS_CHILDREN) result = hr;
        return S_OK;
    }
    IFACEMETHODIMP PostRenameItem(DWORD, IShellItem*, LPCWSTR, HRESULT hr, IShellItem*) override {
        result = hr;
        return S_OK;
    }
    IFACEMETHODIMP StartOperations() override { return S_OK; }
    IFACEMETHODIMP FinishOperations(HRESULT) override { return S_OK; }
    IFACEMETHODIMP PreRenameItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }
    IFACEMETHODIMP PreMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return S_OK; }
    IFACEMETHODIMP PostMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT hr, IShellItem*) override {
        result = hr;
        return S_OK;
    }
    IFACEMETHODIMP PreCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return S_OK; }
    IFACEMETHODIMP PostCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT hr, IShellItem*) override {
        result = hr;
        return S_OK;
    }
    IFACEMETHODIMP PreNewItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }
    IFACEMETHODIMP PostNewItem(DWORD, IShellItem*, LPCWSTR, LPCWSTR, DWORD, HRESULT, IShellItem*) override { return S_OK; }
    IFACEMETHODIMP UpdateProgress(UINT, UINT) override { return S_OK; }
    IFACEMETHODIMP ResetTimer() override { return S_OK; }
    IFACEMETHODIMP PauseTimer() override { return S_OK; }
    IFACEMETHODIMP ResumeTimer() override { return S_OK; }
};

HRESULT ShellOperation(HWND owner, const FileOperationRequest& request) {
    ComPtr<IFileOperation> op;
    HRESULT hr = CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&op));
    if (FAILED(hr)) return hr;
    if (owner && FAILED(hr = op->SetOwnerWindow(owner))) return hr;

    const bool recycle = request.kind == FileOperationKind::Recycle;
    DWORD flags = FOF_NO_CONNECTED_ELEMENTS | FOF_NOERRORUI | FOFX_EARLYFAILURE;
    flags |= owner ? (FOFX_ADDUNDORECORD | FOFX_SHOWELEVATIONPROMPT) : FOF_SILENT;
    if (recycle) flags |= FOFX_RECYCLEONDELETE | FOF_WANTNUKEWARNING | FOF_NOCONFIRMATION;
    hr = op->SetOperationFlags(flags);
    if (FAILED(hr)) return hr;
    auto sink = Make<OperationSink>();
    if (!sink) return E_OUTOFMEMORY;
    ComPtr<IShellItem> destination;
    const bool transfer = request.kind == FileOperationKind::Copy || request.kind == FileOperationKind::Move;
    if (transfer) {
        hr = SHCreateItemFromParsingName(request.directory.c_str(), nullptr, IID_PPV_ARGS(&destination));
        if (FAILED(hr)) return hr;
    }
    const auto& items = transfer ? request.sources : request.names;
    for (const auto& source : items) {
        ComPtr<IShellItem> item;
        const auto path = transfer ? source : xgfs::Join(request.directory, source);
        hr = SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&item));
        if (FAILED(hr)) return hr;
        if (transfer) {
            hr = request.kind == FileOperationKind::Copy ?
                op->CopyItem(item.Get(), destination.Get(), nullptr, sink.Get()) :
                op->MoveItem(item.Get(), destination.Get(), nullptr, sink.Get());
        } else {
            hr = recycle ? op->DeleteItem(item.Get(), sink.Get())
                         : op->RenameItem(item.Get(), request.newName.c_str(), sink.Get());
        }
        if (FAILED(hr)) return hr;
    }
    hr = op->PerformOperations();
    if (sink->result != E_PENDING && FAILED(sink->result)) return sink->result;
    if (FAILED(hr)) return hr;
    BOOL aborted = FALSE;
    hr = op->GetAnyOperationsAborted(&aborted);
    if (FAILED(hr)) return hr;
    // 整个目录改名成功时 Shell 返回 DONT_PROCESS_CHILDREN。
    if (aborted || (sink->result != S_OK && sink->result != COPYENGINE_S_DONT_PROCESS_CHILDREN))
        return HRESULT_FROM_WIN32(ERROR_CANCELLED);
    return S_OK;
}

HRESULT Execute(HWND owner, FileOperationRequest& request) {
    if (request.directory.empty()) return HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND);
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
        if (request.directory.empty() || request.sources.empty()) return HRESULT_FROM_WIN32(ERROR_INVALID_PARAMETER);
        if (std::any_of(request.sources.begin(), request.sources.end(),
                        [](const auto& path) { return path.empty(); }))
            return HRESULT_FROM_WIN32(ERROR_INVALID_PARAMETER);
        return ShellOperation(owner, request);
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
    return ShellOperation(owner, request);
}

std::wstring ErrorText(HRESULT hr) {
    switch (hr) {
    case S_OK: return {};
    case HRESULT_FROM_WIN32(ERROR_INVALID_NAME): return L"名称无效";
    case HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS): return L"已存在同名项目";
    case HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND):
    case HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND): return L"项目已不存在";
    case E_ACCESSDENIED: return L"没有操作权限";
    case HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION): return L"项目正被其他程序使用";
    case E_ABORT:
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
    const auto com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    for (;;) {
        FileOperationResult result;
        {
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [&] { return closing_ || !queue_.empty(); });
            if (closing_) break;
            result.request = std::move(queue_.front());
            queue_.pop_front();
        }
        const auto hr = FAILED(com) ? com : Execute(owner_, result.request);
        result.error = ErrorText(hr);
        bool notify;
        {
            std::lock_guard lock(mutex_);
            if (closing_) break;
            notify = results_.empty();
            results_.push_back(std::move(result));
        }
        if (notify) notify_();
    }
    if (SUCCEEDED(com)) CoUninitialize();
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
        if (const auto effect = static_cast<const DWORD*>(GetClipboardData(effectFormat)))
            files.move = (*effect & DROPEFFECT_MOVE) != 0;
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
    if (paths.empty() || !OpenClipboard(nullptr)) return false;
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
