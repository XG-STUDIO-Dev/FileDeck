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

#define STRICT_TYPED_ITEMIDS
#include "main/ShellMenu.h"

#include <shellapi.h>
#include <shlobj.h>
#include <wrl/client.h>
#include <xgshell/xgshell.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <string_view>
#include <utility>

namespace filedeck {
namespace {

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

constexpr UINT first = 1, last = 0x6fff;
enum : UINT { code = last + 1, sevenOpen, sevenAdd, sevenExtract, sevenMenu };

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

HRESULT Launch(HWND owner, const fs::path& program, const std::wstring& params) {
    if (program.empty() || program.native().size() + params.size() > 32760) return E_INVALIDARG;
    SHELLEXECUTEINFOW info{sizeof(info)};
    info.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    info.hwnd = owner;
    info.lpFile = program.c_str();
    info.lpParameters = params.c_str();
    info.nShow = SW_SHOWNORMAL;
    return ShellExecuteExW(&info) ? S_OK : HRESULT_FROM_WIN32(GetLastError());
}

bool PseudoMenuBitmap(HBITMAP bitmap) {
    const auto raw = reinterpret_cast<INT_PTR>(bitmap);
    return raw == -1 || (raw > 0 && raw <= 12);
}

void TrimWorkingSet() {
    SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
}

std::vector<uint32_t> PackPixels(std::vector<uint32_t> raw, int width, int height) {
    if (width <= 0 || height <= 0 || raw.size() < static_cast<size_t>(width) * height) return {};
    bool alpha = false;
    for (const auto p : raw) if (p >> 24) { alpha = true; break; }
    const int side = std::min(width, height);
    const int offsetX = (width - side) / 2, offsetY = (height - side) / 2;
    std::vector<uint32_t> pixels(static_cast<size_t>(side) * side);
    bool visible = false;
    for (int y = 0; y < side; ++y) {
        for (int x = 0; x < side; ++x) {
            auto p = raw[static_cast<size_t>(y + offsetY) * width + x + offsetX];
            // 菜单位图可能不写 alpha 通道，以黑色作透明色处理。
            if (!alpha) p = (p & 0xffffffu) ? (p | 0xff000000u) : 0;
            pixels[static_cast<size_t>(y) * side + x] = p;
            visible |= p >> 24;
        }
    }
    return visible ? pixels : std::vector<uint32_t>{};
}

std::vector<uint32_t> Pixels(HBITMAP bitmap) {
    BITMAP bm{};
    if (PseudoMenuBitmap(bitmap) || !GetObjectW(bitmap, sizeof(bm), &bm) ||
        bm.bmWidth <= 0 || bm.bmHeight <= 0 || bm.bmWidth > 256 || bm.bmHeight > 256) return {};
    BITMAPINFO info{};
    info.bmiHeader = {sizeof(BITMAPINFOHEADER), bm.bmWidth, -bm.bmHeight, 1, 32, BI_RGB};
    std::vector<uint32_t> pixels(static_cast<size_t>(bm.bmWidth) * bm.bmHeight);
    auto dc = CreateCompatibleDC(nullptr);
    if (!dc) return {};
    const auto lines = GetDIBits(dc, bitmap, 0, bm.bmHeight, pixels.data(), &info, DIB_RGB_COLORS);
    DeleteDC(dc);
    if (lines != bm.bmHeight) return {};
    return PackPixels(std::move(pixels), bm.bmWidth, bm.bmHeight);
}

std::vector<uint32_t> DrawnPixels(HICON icon, int side = 32) {
    if (!icon || side <= 0) return {};
    BITMAPINFO info{};
    info.bmiHeader = {sizeof(BITMAPINFOHEADER), side, -side, 1, 32, BI_RGB};
    void* bits = nullptr;
    auto dc = CreateCompatibleDC(nullptr);
    if (!dc) return {};
    auto bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bitmap || !bits) {
        if (bitmap) DeleteObject(bitmap);
        DeleteDC(dc);
        return {};
    }
    auto old = SelectObject(dc, bitmap);
    std::memset(bits, 0, static_cast<size_t>(side) * side * 4);
    DrawIconEx(dc, 0, 0, icon, side, side, 0, nullptr, DI_NORMAL);
    GdiFlush();
    std::vector<uint32_t> pixels(static_cast<size_t>(side) * side);
    std::memcpy(pixels.data(), bits, pixels.size() * 4);
    SelectObject(dc, old);
    DeleteObject(bitmap);
    DeleteDC(dc);
    return PackPixels(std::move(pixels), side, side);
}

std::vector<uint32_t> ProgramIcon(const fs::path& program) {
    HICON icon{};
    ExtractIconExW(program.c_str(), 0, nullptr, &icon, 1);
    if (!icon) return {};
    auto pixels = DrawnPixels(icon);
    DestroyIcon(icon);
    return pixels;
}

std::wstring Caption(std::wstring_view raw) {
    std::wstring text;
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == L'(' && i + 3 < raw.size() && raw[i + 1] == L'&' && raw[i + 3] == L')') {
            i += 3;
        } else if (raw[i] != L'&') {
            text += raw[i];
        } else if (i + 1 < raw.size() && raw[i + 1] == L'&') {
            text += raw[++i];
        }
    }
    while (!text.empty() && text.back() == L' ') text.pop_back();
    return text;
}

struct Context {
    ShellTarget target;
    ComPtr<IContextMenu> shell;
    ComPtr<IContextMenu2> menu2;
    ComPtr<IContextMenu3> menu3;
    HMENU menu = CreatePopupMenu();
    struct Submenu { HMENU handle; UINT index; };
    std::vector<Submenu> submenus;
    std::vector<HMENU> initialized;
    fs::path editor, seven;
    std::wstring args, archive;

    ~Context() {
        for (auto it = initialized.rbegin(); it != initialized.rend(); ++it)
            Message(WM_UNINITMENUPOPUP, *it, 0);
        if (menu) DestroyMenu(menu);
    }

    void Message(UINT msg, HMENU handle, LPARAM param) const {
        LRESULT result = 0;
        const auto wp = reinterpret_cast<WPARAM>(handle);
        if (menu3) menu3->HandleMenuMsg2(msg, wp, param, &result);
        else if (menu2) menu2->HandleMenuMsg(msg, wp, param);
    }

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

    std::vector<uint32_t> OwnerIcon(HMENU handle, UINT id) const {
        if (!menu2 && !menu3) return {};
        constexpr int side = 32;
        BITMAPINFO info{};
        info.bmiHeader = {sizeof(BITMAPINFOHEADER), side, -side, 1, 32, BI_RGB};
        void* bits = nullptr;
        auto dc = CreateCompatibleDC(nullptr);
        if (!dc) return {};
        auto bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!bitmap || !bits) {
            if (bitmap) DeleteObject(bitmap);
            DeleteDC(dc);
            return {};
        }
        auto old = SelectObject(dc, bitmap);
        std::memset(bits, 0, static_cast<size_t>(side) * side * 4);
        DRAWITEMSTRUCT dis{};
        dis.CtlType = ODT_MENU;
        dis.itemID = id;
        dis.itemAction = ODA_DRAWENTIRE;
        dis.hwndItem = reinterpret_cast<HWND>(handle);
        dis.hDC = dc;
        dis.rcItem = {0, 0, side, side};
        const auto wp = reinterpret_cast<WPARAM>(handle);
        const auto lp = reinterpret_cast<LPARAM>(&dis);
        LRESULT result = 0;
        if (menu3) menu3->HandleMenuMsg2(WM_DRAWITEM, wp, lp, &result);
        else menu2->HandleMenuMsg(WM_DRAWITEM, wp, lp);
        GdiFlush();
        std::vector<uint32_t> pixels(static_cast<size_t>(side) * side);
        std::memcpy(pixels.data(), bits, pixels.size() * 4);
        SelectObject(dc, old);
        DeleteObject(bitmap);
        DeleteDC(dc);
        return PackPixels(std::move(pixels), side, side);
    }

    bool BindFolder(ComPtr<IShellFolder>& folder) {
        ComPtr<IShellItem> item;
        return menu && SUCCEEDED(SHCreateItemFromParsingName(target.directory.c_str(), nullptr, IID_PPV_ARGS(&item))) &&
               SUCCEEDED(item->BindToHandler(nullptr, BHID_SFObject, IID_PPV_ARGS(&folder)));
    }

    bool Build(HWND owner, bool extended, const std::atomic<uint64_t>& loading, uint64_t session) {
        ComPtr<IShellFolder> folder;
        if (!BindFolder(folder)) return false;
        if (target.rows.empty()) {
            if (FAILED(folder->CreateViewObject(owner, IID_PPV_ARGS(&shell)))) return false;
        } else {
            // 一次传入同一父目录下的全部子项，扩展才能根据混合类型和数量决定可用命令。
            std::vector<std::unique_ptr<ITEMIDLIST_RELATIVE, decltype(&CoTaskMemFree)>> ids;
            std::vector<PCUITEMID_CHILD> children;
            ids.reserve(target.rows.size());
            children.reserve(target.rows.size());
            for (const auto& row : target.rows) {
                if (loading != session) return false;
                PIDLIST_RELATIVE pidl{};
                auto name = row->name;
                if (FAILED(folder->ParseDisplayName(owner, nullptr, name.data(), nullptr, &pidl, nullptr))) return false;
                ids.emplace_back(pidl, CoTaskMemFree);
                children.push_back(ILFindLastID(pidl));
            }
            if (FAILED(folder->GetUIObjectOf(owner, static_cast<UINT>(children.size()), children.data(),
                                            IID_IContextMenu, nullptr, reinterpret_cast<void**>(shell.GetAddressOf()))))
                return false;
        }
        if (FAILED(shell.As(&menu3))) shell.As(&menu2);
        // 后台 STA 在 WM_INITMENUPOPUP 返回后立即读取菜单，不能等原生菜单后续异步填充。
        UINT flags = CMF_SYNCCASCADEMENU;
        if (target.rows.size() == 1) flags |= CMF_CANRENAME;
        if (extended) flags |= CMF_EXTENDEDVERBS;
        return SUCCEEDED(shell->QueryContextMenu(menu, 0, first, last, flags));
    }

    void AddPrograms(std::vector<ShellEntry>& items) {
        bool hasCode = false, hasSeven = false;
        for (const auto& entry : items) {
            auto label = entry.title;
            CharLowerBuffW(label.data(), static_cast<DWORD>(label.size()));
            auto contains = [&](const wchar_t* s) { return label.find(s) != label.npos; };
            hasSeven |= contains(L"7-zip") || contains(L"7zip");
            hasCode |= contains(L"visual studio code") || contains(L"vs code") || contains(L"with code") ||
                       (contains(L"code") && !_wcsicmp(Verb(entry.command).c_str(), L"VSCode"));
        }
        const fs::path dir(target.directory);
        if (target.rows.empty()) args = xgshell::QuoteArg(target.directory);
        for (const auto& row : target.rows) {
            if (!args.empty()) args += L' ';
            args += xgshell::QuoteArg((dir / row->name).native());
            if (args.size() > 32000) return;
        }
        if (!target.rows.empty() && !hasSeven && !(seven = SevenZip()).empty()) {
            const auto base = target.rows.size() == 1 ? target.rows.front()->name : dir.filename().native();
            archive = xgshell::QuoteArg((dir / ((base.empty() ? L"Archive" : base) + L".7z")).native());
            if (target.rows.size() == 1 || IsProgram(seven.parent_path() / L"7zG.exe")) {
                ShellEntry entry{L"7-Zip", 0, sevenMenu};
                entry.icon = ProgramIcon(seven);
                items.insert(items.begin(), std::move(entry));
            }
        }
        if (!hasCode && !(editor = AppPath(L"Code.exe")).empty()) {
            ShellEntry entry{L"用 Visual Studio Code 打开", code};
            entry.icon = ProgramIcon(editor);
            items.insert(items.begin(), std::move(entry));
        }
    }

    std::vector<ShellEntry> Read(UINT parent) {
        std::vector<ShellEntry> items;
        if (parent == sevenMenu) {
            const bool single = target.rows.size() == 1;
            if (single) items.push_back({L"用 7-Zip 打开", sevenOpen});
            if (IsProgram(seven.parent_path() / L"7zG.exe")) {
                items.push_back({L"添加到压缩包…", sevenAdd});
                if (single && !target.rows.front()->directory) items.push_back({L"解压文件…", sevenExtract});
            }
            return items;
        }
        if (parent > submenus.size()) return {};
        const auto [handle, position] = parent ? submenus[parent - 1] : Submenu{menu, 0};
        if (!IsMenu(handle)) return {};
        Message(WM_INITMENUPOPUP, handle, MAKELPARAM(position, 0));
        initialized.push_back(handle);
        std::vector<ShellEntry> clipboard;
        std::wstring newFolder;
        const int count = GetMenuItemCount(handle);
        for (int i = 0; i < count; ++i) {
            wchar_t text[1024]{};
            MENUITEMINFOW mi{sizeof(mi)};
            mi.fMask = MIIM_ID | MIIM_SUBMENU | MIIM_FTYPE | MIIM_STRING | MIIM_STATE | MIIM_BITMAP;
            mi.dwTypeData = text;
            mi.cch = 1023;
            if (!GetMenuItemInfoW(handle, i, TRUE, &mi)) continue;
            if (mi.fType & MFT_SEPARATOR) {
                items.emplace_back();
                continue;
            }
            const std::wstring_view raw(text);
            const auto tab = raw.find(L'\t');
            ShellEntry entry{Caption(raw.substr(0, tab))};
            if (entry.title.empty()) continue;
            if (tab != raw.npos) entry.shortcut = raw.substr(tab + 1);
            bool common = false;
            if (mi.hSubMenu) {
                submenus.push_back({mi.hSubMenu, static_cast<UINT>(i)});
                entry.submenu = static_cast<UINT>(submenus.size());
            } else {
                if (mi.wID < first || mi.wID > last) continue;
                if (!parent) {
                    const auto verb = Verb(mi.wID);
                    auto is = [&](const wchar_t* v) { return !_wcsicmp(verb.c_str(), v); };
                    common = is(L"cut") || is(L"copy") || is(L"paste") || is(L"copyaspath");
                    if (target.rows.empty()) {
                        if (is(CMDSTR_NEWFOLDERW) ||
                            is(L"{0001DEAD-9BF7-4CFA-8A5C-DE8679340002}")) newFolder = entry.title;
                        if (is(L"refresh") || is(L"undo") || is(L"paste")) continue;
                    } else if (is(L"delete") || is(L"rename") || (is(L"open") && target.rows.size() == 1)) {
                        continue;
                    }
                }
                entry.command = mi.wID;
            }
            entry.checked = (mi.fState & MFS_CHECKED) != 0;
            entry.enabled = !(mi.fState & MFS_DISABLED);
            entry.icon = Pixels(mi.hbmpItem);
            const bool callbackIcon = PseudoMenuBitmap(mi.hbmpItem);
            if (entry.icon.empty() && (mi.fType & MFT_OWNERDRAW || callbackIcon) && mi.wID >= first && mi.wID <= last)
                entry.icon = OwnerIcon(handle, mi.wID);
            (common ? clipboard : items).push_back(std::move(entry));
        }
        if (!parent) {
            if (!newFolder.empty()) std::erase_if(items, [&](const auto& e) { return e.title == newFolder && !e.submenu; });
            AddPrograms(items);
            if (!clipboard.empty()) {
                clipboard.emplace_back();
                items.insert(items.begin(), std::make_move_iterator(clipboard.begin()), std::make_move_iterator(clipboard.end()));
            }
        }
        return items;
    }

    HRESULT Invoke(HWND owner, const ShellRequest& request) const {
        const UINT id = request.id;
        if (id == code) return Launch(owner, editor, args);
        if (id == sevenOpen) return Launch(owner, seven, args);
        if (id == sevenAdd) return Launch(owner, seven.parent_path() / L"7zG.exe", L"a -ad " + archive + L" " + args);
        if (id == sevenExtract) return Launch(owner, seven.parent_path() / L"7zG.exe",
            L"x -ad -o" + xgshell::QuoteArg(target.directory) + L" " + args);
        if (id < first || id > last) return E_INVALIDARG;
        CMINVOKECOMMANDINFOEX info{};
        info.cbSize = sizeof(info);
        info.hwnd = owner;
        info.fMask = CMIC_MASK_UNICODE | CMIC_MASK_PTINVOKE | CMIC_MASK_NOASYNC;
        if (request.shift) info.fMask |= CMIC_MASK_SHIFT_DOWN;
        if (request.ctrl) info.fMask |= CMIC_MASK_CONTROL_DOWN;
        info.lpVerb = MAKEINTRESOURCEA(id - first);
        info.lpVerbW = MAKEINTRESOURCEW(id - first);
        info.lpDirectoryW = target.directory.c_str();
        info.ptInvoke = request.screen;
        info.nShow = SW_SHOWNORMAL;
        return shell->InvokeCommand(reinterpret_cast<CMINVOKECOMMANDINFO*>(&info));
    }
};

}

HRESULT ShellUndo(HWND owner, const std::wstring& directory, bool invoke, std::wstring& label) {
    if (invoke && (!IsWindow(owner) || label.empty())) return E_INVALIDARG;
    ComPtr<IShellFolder> folder;
    ComPtr<IShellView> view;
    Context context;
    context.target.directory = directory;
    // 撤销由系统文件夹视图提供，直接取文件夹的 IContextMenu 会缺少该命令。
    if (!context.BindFolder(folder) || FAILED(folder->CreateViewObject(owner, IID_PPV_ARGS(&view))) ||
        FAILED(view->GetItemObject(SVGIO_BACKGROUND, IID_PPV_ARGS(&context.shell))) ||
        FAILED(context.shell->QueryContextMenu(context.menu, 0, first, last, CMF_NORMAL))) return E_FAIL;
    if (FAILED(context.shell.As(&context.menu3))) context.shell.As(&context.menu2);
    context.Message(WM_INITMENUPOPUP, context.menu, 0);
    context.initialized.push_back(context.menu);
    const int count = GetMenuItemCount(context.menu);
    for (int i = 0; i < count; ++i) {
        wchar_t text[512]{};
        MENUITEMINFOW mi{sizeof(mi)};
        mi.fMask = MIIM_ID | MIIM_STATE | MIIM_STRING | MIIM_SUBMENU;
        mi.dwTypeData = text;
        mi.cch = 511;
        if (!GetMenuItemInfoW(context.menu, i, TRUE, &mi) || mi.hSubMenu || (mi.fState & MFS_DISABLED) ||
            _wcsicmp(context.Verb(mi.wID).c_str(), L"undo")) continue;
        const std::wstring_view raw(text);
        const auto caption = Caption(raw.substr(0, raw.find(L'\t')));
        if (caption.empty()) continue;
        if (!invoke) {
            label = caption;
            return S_OK;
        }
        // Windows 的撤销栈由整个会话共享，确认期间其他程序也可能改变栈顶。
        if (caption != label) return HRESULT_FROM_WIN32(ERROR_RETRY);
        return context.Invoke(owner, {ShellRequest::Choose, 0, mi.wID});
    }
    return S_FALSE;
}

ShellMenu::ShellMenu(HWND owner, UINT notify)
    : owner_(owner), notify_(notify), wake_(CreateEventW(nullptr, FALSE, FALSE, nullptr)) {}

ShellMenu::~ShellMenu() {
    if (worker_.joinable()) {
        loading_ = 0;
        worker_.request_stop();
        SetEvent(wake_);
        worker_.join();
    }
    if (warmWorker_.joinable()) {
        warmWorker_.request_stop();
        warmWorker_.join();
    }
    if (wake_) CloseHandle(wake_);
}

void ShellMenu::Post(ShellRequest request) {
    std::lock_guard lock(mutex_);
    if (!wake_) {
        updates_.push_back({ShellUpdate::Items, request.session, request.id});
        PostMessageW(owner_, notify_, 0, 0);
        return;
    }
    if (!worker_.joinable()) worker_ = std::jthread([this](std::stop_token stop) { Run(stop); });
    if (request.kind == ShellRequest::Load) loading_ = request.session;
    if (request.kind == ShellRequest::Cancel && loading_ == request.session) loading_ = 0;
    if (request.kind == ShellRequest::Cancel || request.kind == ShellRequest::Choose) {
        std::erase_if(requests_, [&](const auto& r) { return r.session == request.session; });
    }
    requests_.push_back(std::move(request));
    SetEvent(wake_);
}

void ShellMenu::Prewarm() {
    std::lock_guard lock(mutex_);
    if (!wake_ || warmWorker_.joinable()) return;
    warmWorker_ = std::jthread([this](std::stop_token stop) { WarmRun(stop); });
}

std::deque<ShellUpdate> ShellMenu::Take() {
    std::lock_guard lock(mutex_);
    return std::exchange(updates_, {});
}

void ShellMenu::WarmRun(std::stop_token stop) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    const HRESULT hr = OleInitialize(nullptr);
    if (FAILED(hr)) return;
    wchar_t temp[MAX_PATH + 1]{};
    if (GetTempPathW(MAX_PATH, temp)) {
        const fs::path dir = fs::path(temp) / (L"FileDeck-warm-" + std::to_wstring(GetCurrentProcessId()));
        std::error_code ec;
        fs::create_directories(dir, ec);
        const fs::path file = dir / L"warm.txt";
        HANDLE handle = CreateFileW(file.c_str(), GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, CREATE_ALWAYS,
            FILE_ATTRIBUTE_TEMPORARY, nullptr);
        if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
        fs::create_directories(dir / L"warm-folder", ec);
        const auto fileRow = std::make_shared<Entry>(L"warm.txt", 0, false);
        const auto folderRow = std::make_shared<Entry>(L"warm-folder", 0, true);
        const std::atomic<uint64_t> zero{0};
        const auto probe = [&](std::vector<Row> rows, bool extended) {
            if (stop.stop_requested()) return false;
            Context context;
            context.target.directory = dir.native();
            context.target.rows = std::move(rows);
            if (context.Build(owner_, extended, zero, 0)) context.Read(0);
            return !stop.stop_requested();
        };
        if (probe({fileRow}, false)) {
            if (probe({folderRow}, false)) {
                if (probe({}, false)) {
                    if (probe({folderRow}, true)) probe({folderRow, fileRow}, false);
                }
            }
        }
        fs::remove_all(dir, ec);
        // 预热会加载 shell 组件，把一次性页面移出常驻工作集。
        TrimWorkingSet();
    }
    OleUninitialize();
}

void ShellMenu::Run(std::stop_token stop) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
    const HRESULT hr = OleInitialize(nullptr);
    std::unique_ptr<Context> context;
    uint64_t session = 0;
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
        ShellRequest request{};
        {
            std::lock_guard lock(mutex_);
            if (requests_.empty()) continue;
            request = std::move(requests_.front());
            requests_.pop_front();
            if (!requests_.empty()) SetEvent(wake_);
        }
        ShellUpdate update{ShellUpdate::Items, request.session, request.id};
        if (request.kind == ShellRequest::Load) {
            session = request.session;
            context = std::make_unique<Context>();
            context->target = std::move(request.target);
            if (FAILED(hr) || !context->Build(owner_, request.shift, loading_, session) || loading_ != session)
                context.reset();
            else update.items = context->Read(0);
        } else if (!context || session != request.session) continue;
        else if (request.kind == ShellRequest::Expand) {
            update.items = context->Read(request.id);
        } else if (request.kind == ShellRequest::Cancel) {
            const bool hadMenu = context != nullptr;
            context.reset();
            if (hadMenu) TrimWorkingSet();
            continue;
        } else {
            const auto result = context->Invoke(owner_, request);
            update.directory = std::move(context->target.directory);
            context.reset();
            TrimWorkingSet();
            if (result == HRESULT_FROM_WIN32(ERROR_CANCELLED)) continue;
            update.kind = SUCCEEDED(result) ? ShellUpdate::Invoked : ShellUpdate::Failed;
        }
        {
            std::lock_guard lock(mutex_);
            updates_.push_back(std::move(update));
        }
        PostMessageW(owner_, notify_, 0, 0);
    }
    context.reset();
    if (SUCCEEDED(hr)) OleUninitialize();
}

}
