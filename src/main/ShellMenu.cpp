#include "main/ShellMenu.h"

#include <shellapi.h>
#include <shlobj.h>
#include <wrl/client.h>
#include <xgshell/xgshell.h>

#include <filesystem>
#include <memory>
#include <string_view>
#include <vector>

namespace filedeck {
namespace {

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

constexpr UINT first = 1, last = 0x6fff;
enum : UINT { code = last + 1, sevenOpen, sevenAdd, sevenExtract, newFolder, refresh };

bool IsProgram(const fs::path& path) {
    if (!path.is_absolute()) return false;
    const auto attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
}

fs::path AppPath(const wchar_t* name) {
    const std::wstring key = std::wstring(L"Software\\Microsoft\\Windows\\CurrentVersion\\App Paths\\") + name;
    for (auto root : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
        wchar_t value[4096]{};
        DWORD bytes = sizeof(value);
        if (RegGetValueW(root, key.c_str(), nullptr, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ,
                         nullptr, value, &bytes) != ERROR_SUCCESS) continue;
        fs::path path(value);
        if (!_wcsicmp(path.filename().c_str(), name) && IsProgram(path)) return path;
    }
    return {};
}

fs::path SevenZip() {
    auto path = AppPath(L"7zFM.exe");
    if (!path.empty()) return path;
    // 便携版可能只在 PATH 中。忽略空项、相对目录和网络路径，不搜索浏览目录。
    std::wstring env(GetEnvironmentVariableW(L"PATH", nullptr, 0), L'\0');
    const auto size = GetEnvironmentVariableW(L"PATH", env.data(), static_cast<DWORD>(env.size()));
    if (!size || size >= env.size()) return {};
    env.resize(size);
    std::wstring_view rest(env);
    while (!rest.empty()) {
        const auto split = rest.find(L';');
        auto part = rest.substr(0, split);
        if (part.size() > 2 && part.front() == L'"' && part.back() == L'"')
            part = part.substr(1, part.size() - 2);
        if (part.size() >= 3 && part[1] == L':') {
            path = fs::path(part) / L"7zFM.exe";
            if (IsProgram(path) && IsProgram(path.parent_path() / L"7z.dll")) return path;
        }
        if (split == rest.npos) break;
        rest.remove_prefix(split + 1);
    }
    return {};
}

MenuResult Launch(HWND owner, const fs::path& program, const std::wstring& params) {
    SHELLEXECUTEINFOW info{sizeof(info)};
    info.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    info.hwnd = owner;
    info.lpFile = program.c_str();
    info.lpParameters = params.c_str();
    info.nShow = SW_SHOWNORMAL;
    return ShellExecuteExW(&info) ? MenuResult::Invoked : MenuResult::Failed;
}

struct Context {
    ComPtr<IContextMenu> shell;
    ComPtr<IContextMenu2> menu2;
    ComPtr<IContextMenu3> menu3;
    HMENU menu = CreatePopupMenu();
    fs::path path, editor, seven;

    ~Context() { if (menu) DestroyMenu(menu); }

    std::wstring Verb(UINT id) const {
        if (id < first || id > last) return {};
        wchar_t verb[256]{};
        if (shell->GetCommandString(id - first, GCS_VERBW, nullptr,
                                    reinterpret_cast<char*>(verb), 255) == S_OK && verb[0]) return verb;
        char ansi[256]{};
        if (shell->GetCommandString(id - first, GCS_VERBA, nullptr, ansi, 255) == S_OK) {
            MultiByteToWideChar(CP_ACP, 0, ansi, -1, verb, 256);
            return verb;
        }
        return {};
    }

    bool Build(HWND owner, const ShellTarget& target, bool extended) {
        const bool background = target.name.empty();
        path = target.directory;
        if (!background) path /= target.name;
        ComPtr<IShellItem> item;
        if (!menu || FAILED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&item)))) return false;
        if (background) {
            ComPtr<IShellFolder> folder;
            if (FAILED(item->BindToHandler(nullptr, BHID_SFObject, IID_PPV_ARGS(&folder))) ||
                FAILED(folder->CreateViewObject(owner, IID_PPV_ARGS(&shell)))) return false;
        } else if (FAILED(item->BindToHandler(nullptr, BHID_SFUIObject, IID_PPV_ARGS(&shell)))) {
            return false;
        }
        if (FAILED(shell.As(&menu3))) shell.As(&menu2);
        UINT flags = background ? CMF_NORMAL : CMF_CANRENAME;
        if (extended) flags |= CMF_EXTENDEDVERBS;
        if (FAILED(shell->QueryContextMenu(menu, 0, first, last, flags))) return false;

        bool hasCode = false, hasSeven = false, hasRefresh = false;
        std::vector<std::wstring> labels;
        std::wstring newLabel;
        int count = GetMenuItemCount(menu);
        for (int i = 0; i < count; ++i) {
            wchar_t text[512]{};
            GetMenuStringW(menu, i, text, 512, MF_BYPOSITION);
            auto& label = labels.emplace_back(text);
            if (label.empty()) continue;
            std::erase(label, L'&');
            CharLowerBuffW(label.data(), static_cast<DWORD>(label.size()));
            auto contains = [&](const wchar_t* s) { return label.find(s) != label.npos; };
            hasSeven |= contains(L"7-zip") || contains(L"7zip");
            if (background || contains(L"code")) {
                const auto verb = Verb(GetMenuItemID(menu, i));
                hasCode |= contains(L"visual studio code") || contains(L"vs code") ||
                           contains(L"with code") || !_wcsicmp(verb.c_str(), L"VSCode");
                hasRefresh |= !_wcsicmp(verb.c_str(), L"refresh");
                // Shell 的新旧处理程序可能同时插入相同的本地化条目，其中一个没有规范动词。
                if (!_wcsicmp(verb.c_str(), CMDSTR_NEWFOLDERW) ||
                    !_wcsicmp(verb.c_str(), L"{0001DEAD-9BF7-4CFA-8A5C-DE8679340002}")) newLabel = label;
            }
        }
        if (background && !newLabel.empty()) {
            for (int i = count - 1; i >= 0; --i) {
                if (labels[i] == newLabel && !GetSubMenu(menu, i)) RemoveMenu(menu, i, MF_BYPOSITION);
            }
            count = GetMenuItemCount(menu);
        }

        UINT pos = background ? 0 : (count > 0 ? 1 : 0);
        if (background) InsertMenuW(menu, pos++, MF_BYPOSITION, newFolder, L"新建文件夹");
        if (background && !hasRefresh) InsertMenuW(menu, pos++, MF_BYPOSITION, refresh, L"刷新");
        if (!hasCode && !(editor = AppPath(L"Code.exe")).empty())
            InsertMenuW(menu, pos++, MF_BYPOSITION, code, L"用 Visual Studio Code 打开");
        if (!background && !hasSeven && !(seven = SevenZip()).empty()) {
            if (const auto sub = CreatePopupMenu()) {
                AppendMenuW(sub, MF_STRING, sevenOpen, L"用 7-Zip 打开");
                if (IsProgram(seven.parent_path() / L"7zG.exe")) {
                    AppendMenuW(sub, MF_STRING, sevenAdd, L"添加到压缩包…");
                    if (!target.folder) AppendMenuW(sub, MF_STRING, sevenExtract, L"解压文件…");
                }
                if (!InsertMenuW(menu, pos++, MF_BYPOSITION | MF_POPUP, reinterpret_cast<UINT_PTR>(sub), L"7-Zip"))
                    DestroyMenu(sub);
            }
        }
        if (background && pos && count) InsertMenuW(menu, pos, MF_BYPOSITION | MF_SEPARATOR, 0, nullptr);
        return GetMenuItemCount(menu) > 0;
    }

    MenuResult Invoke(HWND owner, const ShellTarget& target, UINT id, POINT screen, bool shift, bool ctrl) const {
        if (!id) return MenuResult::Cancel;
        const auto arg = xgshell::QuoteArg(path.native());
        if (id == code) return Launch(owner, editor, arg);
        if (id == sevenOpen) return Launch(owner, seven, arg);
        if (id == sevenAdd) return Launch(owner, seven.parent_path() / L"7zG.exe",
            L"a -ad " + xgshell::QuoteArg(path.native() + L".7z") + L" " + arg);
        if (id == sevenExtract) return Launch(owner, seven.parent_path() / L"7zG.exe",
            L"x -ad -o" + xgshell::QuoteArg(target.directory) + L" " + arg);
        const auto verb = Verb(id);
        if (id == newFolder || !_wcsicmp(verb.c_str(), L"newfolder")) return MenuResult::NewFolder;
        if (id == refresh || !_wcsicmp(verb.c_str(), L"refresh")) return MenuResult::Refresh;
        if (id > last) return MenuResult::Failed;
        if (!target.name.empty()) {
            if (!_wcsicmp(verb.c_str(), L"open")) return MenuResult::Open;
            if (!_wcsicmp(verb.c_str(), L"rename")) return MenuResult::Rename;
            if (!_wcsicmp(verb.c_str(), L"delete")) return MenuResult::Recycle;
        }

        CMINVOKECOMMANDINFOEX info{};
        info.cbSize = sizeof(info);
        info.hwnd = owner;
        info.fMask = CMIC_MASK_UNICODE | CMIC_MASK_PTINVOKE | CMIC_MASK_NOASYNC;
        if (shift) info.fMask |= CMIC_MASK_SHIFT_DOWN;
        if (ctrl) info.fMask |= CMIC_MASK_CONTROL_DOWN;
        info.lpVerb = MAKEINTRESOURCEA(id - first);
        info.lpVerbW = MAKEINTRESOURCEW(id - first);
        info.lpDirectoryW = target.directory.c_str();
        info.ptInvoke = screen;
        info.nShow = SW_SHOWNORMAL;
        const HRESULT hr = shell->InvokeCommand(reinterpret_cast<CMINVOKECOMMANDINFO*>(&info));
        if (hr == HRESULT_FROM_WIN32(ERROR_CANCELLED)) return MenuResult::Cancel;
        return SUCCEEDED(hr) ? MenuResult::Invoked : MenuResult::Failed;
    }
};

LRESULT CALLBACK RelayProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* context = reinterpret_cast<Context*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (context) {
        LRESULT result = 0;
        if (context->menu3 && context->menu3->HandleMenuMsg2(msg, wp, lp, &result) == S_OK) return result;
        if (context->menu2 && msg != WM_MENUCHAR && context->menu2->HandleMenuMsg(msg, wp, lp) == S_OK)
            return msg == WM_MEASUREITEM || msg == WM_DRAWITEM;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

}

ShellMenu::ShellMenu(HWND owner, UINT ready, UINT finished)
    : owner_(owner), ready_(ready), finished_(finished), wake_(CreateEventW(nullptr, FALSE, FALSE, nullptr)) {}

ShellMenu::~ShellMenu() {
    if (worker_.joinable()) {
        worker_.request_stop();
        SetEvent(wake_);
        worker_.join();
    }
    if (wake_) CloseHandle(wake_);
}

bool ShellMenu::Begin(ShellTarget target, bool extended) {
    if (!wake_ || stage_ != Stage::Idle) return false;
    if (!worker_.joinable()) worker_ = std::jthread([this](std::stop_token stop) { Run(stop); });
    target_ = std::move(target);
    extended_ = extended;
    stage_ = Stage::Loading;
    SetEvent(wake_);
    return true;
}

HMENU ShellMenu::Ready() const {
    return stage_ == Stage::Ready ? menu_ : nullptr;
}

std::optional<LRESULT> ShellMenu::Forward(UINT message, WPARAM wp, LPARAM lp) const {
    if (!Ready()) return {};
    switch (message) {
    case WM_DRAWITEM:
    case WM_MEASUREITEM:
        if (wp) return {};
        [[fallthrough]];
    case WM_INITMENUPOPUP:
    case WM_UNINITMENUPOPUP:
    case WM_MENUCHAR:
        return SendMessageW(relay_, message, wp, lp);
    default: return {};
    }
}

void ShellMenu::Choose(UINT id, POINT screen, bool shift, bool ctrl) {
    if (stage_ != Stage::Ready) return;
    command_ = id;
    screen_ = screen;
    shift_ = shift;
    ctrl_ = ctrl;
    stage_ = Stage::Chosen;
    SetEvent(wake_);
}

MenuResult ShellMenu::Finish() {
    if (stage_ != Stage::Finished) return MenuResult::Cancel;
    stage_ = Stage::Idle;
    return result_;
}

void ShellMenu::Run(std::stop_token stop) {
    const HRESULT hr = OleInitialize(nullptr);
    if (SUCCEEDED(hr)) {
        relay_ = CreateWindowExW(0, L"STATIC", nullptr, 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
        if (relay_) SetWindowLongPtrW(relay_, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(RelayProc));
    }
    std::unique_ptr<Context> context;
    while (!stop.stop_requested()) {
        const auto event = MsgWaitForMultipleObjectsEx(1, &wake_, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (stop.stop_requested() || event == WAIT_FAILED) break;
        if (event == WAIT_OBJECT_0 + 1) {
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            continue;
        }
        if (stage_ == Stage::Loading) {
            context = std::make_unique<Context>();
            if (relay_ && context->Build(owner_, target_, extended_)) {
                SetWindowLongPtrW(relay_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(context.get()));
                menu_ = context->menu;
                stage_ = Stage::Ready;
                PostMessageW(owner_, ready_, 0, 0);
                continue;
            }
            result_ = MenuResult::Fallback;
        } else if (stage_ == Stage::Chosen) {
            SetWindowLongPtrW(relay_, GWLP_USERDATA, 0);
            result_ = context->Invoke(owner_, target_, command_, screen_, shift_, ctrl_);
        } else continue;
        context.reset();
        stage_ = Stage::Finished;
        PostMessageW(owner_, finished_, 0, 0);
    }
    if (relay_) DestroyWindow(relay_);
    context.reset();
    if (SUCCEEDED(hr)) OleUninitialize();
}

}
