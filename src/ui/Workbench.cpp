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

#include "ui/Workbench.h"
#include "ui/DriveDisplay.h"
#include "ui/LogoBitmap.h"
#ifndef _WIN32
#include "ui/AppIconBitmap.h"
#endif
#include "ui/Typography.h"

#include <xgui/packs/Fluent2.h>
#include <xgui/Popup.h>
#include <xgfs/xgfs.h>
#include <git2/version.h>

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#include <knownfolders.h>
#include <shlobj.h>
#else
#include "linux/Compat.h"
#include "linux/Platform.h"
#endif

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <thread>
#include <utility>

namespace filedeck {
namespace {

using namespace xgui;

constexpr float kSideBand = 6.f;
constexpr float kRowH = 30.f;
constexpr float kPageTitleH = 36.f;
constexpr float kPageTabH = 34.f;
struct ToolPage { const char* id; const wchar_t* title; const wchar_t* compact; };
constexpr ToolPage kToolPages[] = {
    {"panel.toolbox", L"工具箱", L"工具"}, {"panel.remote", L"远程文件", L"远程"},
    {"panel.github", L"GitHub", L"GH"},
    {"panel.git", L"Git 更改", L"更改"}, {"panel.git.commits", L"Git 提交", L"提交"}
};
constexpr float kDrivePad = 4.f;
constexpr float kDriveLineH = 17.f;
constexpr float kDriveBarGap = 3.f;
constexpr float kDriveBarH = 3.f;
constexpr float kDriveRowH = 2 * kDrivePad + 2 * kDriveLineH + kDriveBarGap + kDriveBarH;
constexpr float kSectionH = 32.f;
constexpr float kSectionPadding = 4.f;
constexpr float kSectionGap = 8.f + 2 * kSectionPadding;
constexpr float kPanelInset = 10.f;
constexpr float kCaptionH = 30.f;
constexpr float kTabBarH = 36.f;
constexpr float kTabInset = 4.f;
constexpr float kTabGap = 4.f;
constexpr size_t kMaxTermTabs = 16;
constexpr float kPaletteRowH = 32.f;
constexpr int kPaletteRows = 7;
constexpr size_t kMaxFavorites = 12;
constexpr int kFontSizes[]{12, 14, 16, 18};
constexpr const char* kViewCommands[]{"view.details", "view.list", "view.medium", "view.large"};
constexpr const wchar_t* kSettingsPages[]{L"常规", L"文件浏览", L"GitHub", L"关于"};
#ifdef _WIN32
constexpr wchar_t kAppDisplayName[] = L"Anvil FileDeck";
constexpr wchar_t kAboutBrand[] = L"XG STUDIO   ·   ANVIL 系列";
constexpr wchar_t kAboutPrefix[] = L"XG STUDIO Anvil FileDeck 是一个";
constexpr wchar_t kAboutFooter[] = L"Copyright (C) 2026 XG STUDIO · Anvil FileDeck · Apache-2.0 license";
#else
// Linux 版的软件名与图标和 GitHub 仓库（XG-STUDIO-Dev/FileDeck）一致。
constexpr wchar_t kAppDisplayName[] = L"FileDeck";
constexpr wchar_t kAboutBrand[] = L"XG STUDIO";
constexpr wchar_t kAboutPrefix[] = L"XG STUDIO FileDeck 是一个";
constexpr wchar_t kAboutFooter[] = L"Copyright (C) 2026 XG STUDIO · FileDeck · Apache-2.0 license";
#endif

std::wstring LeafName(const std::wstring& path) {
#ifdef _WIN32
    const std::filesystem::path p(path);
    const auto leaf = p.filename().wstring();
#else
    const std::wstring leaf = platform::LeafPath(path);
#endif
    return leaf.empty() ? path : leaf;
}

std::wstring PathCompareKey(std::wstring p) {
    const bool remote = p.starts_with(L"sftp://") || IsGitHubPath(p);
#ifdef _WIN32
    while (p.size() > (remote ? 8u : 3u) && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
#else
    while (p.size() > (remote ? 8u : 1u) && p.back() == L'/') p.pop_back();
#endif
    if (!remote) {
        for (auto& ch : p) ch = static_cast<wchar_t>(towlower(ch));
    }
    return p;
}

std::wstring FolderTabTitle(const std::wstring& path) {
    if (path.empty() || path == L".") return L"文件夹";
    if (path == kComputerPath) return L"此电脑";
    if (path == kRecycleBinPath) return L"回收站";
    if (path.starts_with(L"sftp://")) {
        const size_t slash = path.find_last_of(L'/');
        return slash != std::wstring::npos && slash + 1 < path.size() ? path.substr(slash + 1) : path;
    }
    if (IsGitHubPath(path)) {
        GitHubLocation location;
        if (ParseGitHubPath(path, location)) {
            if (!location.path.empty()) return GitHubLeaf(path);
            return location.owner + L"/" + location.repo;
        }
    }
    std::wstring p = path;
#ifdef _WIN32
    while (p.size() > 3 && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
    const std::wstring leaf = std::filesystem::path(p).filename().wstring();
#else
    while (p.size() > 1 && p.back() == L'/') p.pop_back();
    const std::wstring leaf = platform::LeafPath(p);
#endif
    return leaf.empty() ? p : leaf;
}

uint32_t FitTitle(Renderer& renderer, const std::wstring& title, const TextSpec& spec, float width,
                  size_t suffixStart = std::wstring::npos) {
    const auto id = renderer.AddText(title, spec);
    if (renderer.TextBounds(id).w <= width) return id;
    // UI Pro 的字形渲染器跳过 DirectWrite 内联对象，省略号需作为普通文本绘制。
    std::wstring tail = L"…";
    if (suffixStart != std::wstring::npos) tail.append(title, suffixStart);
    const float limit = std::max(0.f, width - renderer.TextBounds(renderer.AddText(tail, spec)).w);
    int cut = renderer.TextIndexAt(id, limit);
    if (cut > 0 && renderer.TextCaretX(id, cut) > limit) --cut;
    if (cut > 0 && IS_HIGH_SURROGATE(title[cut - 1])) --cut;
    return renderer.AddText(title.substr(0, cut) + tail, spec, width);
}

std::string Utf8(const std::wstring& text) {
#ifdef _WIN32
    if (text.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), n, nullptr, nullptr);
    return out;
#else
    return platform::ToUtf8(text);
#endif
}

std::wstring Wide(const std::string& bytes) {
#ifdef _WIN32
    if (bytes.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, bytes.data(), static_cast<int>(bytes.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, bytes.data(), static_cast<int>(bytes.size()), out.data(), n);
    return out;
#else
    return platform::FromUtf8(bytes);
#endif
}

std::wstring QuoteArg(const std::wstring& value) {
    std::wstring out = L"\"";
    size_t slashes = 0;
    for (const wchar_t ch : value) {
        if (ch == L'\\') { ++slashes; continue; }
        if (ch == L'"') {
            out.append(slashes * 2 + 1, L'\\');
            out.push_back(L'"');
            slashes = 0;
            continue;
        }
        out.append(slashes, L'\\');
        slashes = 0;
        out.push_back(ch);
    }
    out.append(slashes * 2, L'\\');
    out.push_back(L'"');
    return out;
}

struct GitOutput {
    int code = -1;
    std::wstring text;
};

GitOutput RunGit(const std::wstring& directory, const std::wstring& args) {
    GitOutput output;
#ifdef _WIN32
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE readPipe = nullptr, writePipe = nullptr;
    if (!CreatePipe(&readPipe, &writePipe, &sa, 0)) return output;
    SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);
    HANDLE nulOut = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    HANDLE nulIn = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = nulIn != INVALID_HANDLE_VALUE ? nulIn : nullptr;
    si.hStdOutput = writePipe;
    si.hStdError = nulOut != INVALID_HANDLE_VALUE ? nulOut : writePipe;
    std::wstring command = L"git.exe -C " + QuoteArg(directory) + L" " + args;
    std::vector<wchar_t> buffer(command.begin(), command.end());
    buffer.push_back(L'\0');
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(nullptr, buffer.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(writePipe);
    if (nulOut != INVALID_HANDLE_VALUE) CloseHandle(nulOut);
    if (nulIn != INVALID_HANDLE_VALUE) CloseHandle(nulIn);
    if (!ok) {
        CloseHandle(readPipe);
        return output;
    }
    std::string bytes;
    char chunk[4096];
    DWORD read = 0;
    while (ReadFile(readPipe, chunk, sizeof(chunk), &read, nullptr) && read) bytes.append(chunk, read);
    CloseHandle(readPipe);
    WaitForSingleObject(pi.hProcess, 8000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    output.code = static_cast<int>(code);
    output.text = Wide(bytes);
#else
    (void)QuoteArg;
    std::vector<std::wstring> argv{L"git"};
    std::wstring current;
    bool inQuote = false;
    for (size_t i = 0; i < args.size(); ++i) {
        const wchar_t ch = args[i];
        if (ch == L'"') { inQuote = !inQuote; continue; }
        if (!inQuote && (ch == L' ' || ch == L'\t')) {
            if (!current.empty()) { argv.push_back(std::move(current)); current.clear(); }
            continue;
        }
        if (!inQuote && ch == L'\\' && i + 1 < args.size()) { current.push_back(args[++i]); continue; }
        current.push_back(ch);
    }
    if (!current.empty()) argv.push_back(std::move(current));
    const auto result = platform::RunCommand(directory, argv, 8000);
    output.code = result.code;
    output.text = result.output;
#endif
    return output;
}

std::vector<std::wstring> SplitLines(const std::wstring& text) {
    std::vector<std::wstring> lines;
    size_t start = 0;
    while (start <= text.size()) {
        const size_t end = text.find(L'\n', start);
        std::wstring line = text.substr(start, end == std::wstring::npos ? std::wstring::npos : end - start);
        if (!line.empty() && line.back() == L'\r') line.pop_back();
        if (!line.empty()) lines.push_back(std::move(line));
        if (end == std::wstring::npos) break;
        start = end + 1;
    }
    return lines;
}

void DrawFolder(DrawList& draw, float x, float cy, bool dark) {
    const auto back = Color::Hex(dark ? 0xFFE8A139 : 0xFFC17B12);
    draw.FillRect({x, cy - 6, 6, 3}, back);
    draw.FillRect({x, cy - 4, 14, 10}, back);
    draw.FillRect({x, cy - 2, 14, 8}, Color::Hex(dark ? 0xFFFFD36F : 0xFFF1AC2E));
}

std::wstring Trim(const std::wstring& text) {
    size_t a = 0, b = text.size();
    auto blank = [](wchar_t ch) { return ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n'; };
    while (a < b && blank(text[a])) ++a;
    while (b > a && blank(text[b - 1])) --b;
    return text.substr(a, b - a);
}

Color GitStatusColor(GitStatus status, bool dark, const Color& fallback) {
    switch (status) {
    case GitStatus::Untracked:
    case GitStatus::Added:
        return Color::Hex(dark ? 0xFF8AD88A : 0xFF107C10);
    case GitStatus::Modified:
        return Color::Hex(dark ? 0xFFFFD36A : 0xFF9B6B00);
    case GitStatus::Renamed:
        return Color::Hex(dark ? 0xFF7CC7FF : 0xFF166AC6);
    case GitStatus::Deleted:
    case GitStatus::Conflict:
        return Color::Hex(dark ? 0xFFFF8C86 : 0xFFC42B1C);
    default:
        return fallback;
    }
}

}

void Workbench::LoadQuickFolders() {
#ifdef _WIN32
    struct Known { KNOWNFOLDERID id; const wchar_t* name; unsigned glyph; };
    const Known known[] = {
        {FOLDERID_Desktop, L"桌面", 0xE7F4}, {FOLDERID_Downloads, L"下载", 0xE896},
        {FOLDERID_Documents, L"文档", 0xE8A5}, {FOLDERID_Pictures, L"图片", 0xEB9F},
        {FOLDERID_Music, L"音乐", 0xE8D6}, {FOLDERID_Videos, L"视频", 0xE714},
    };
    for (const auto& entry : known) {
        PWSTR path = nullptr;
        if (FAILED(SHGetKnownFolderPath(entry.id, KF_FLAG_DONT_VERIFY, nullptr, &path)) || !path) continue;
        std::wstring value = path;
        CoTaskMemFree(path);
        if (GetFileAttributesW(value.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
        quick_.push_back({std::move(value), entry.name, entry.glyph});
    }
#else
    const unsigned glyphs[] = {0xE7F4, 0xE896, 0xE8A5, 0xEB9F, 0xE8D6, 0xE714};
    const wchar_t* names[] = {L"桌面", L"下载", L"文档", L"图片", L"音乐", L"视频"};
    auto dirs = platform::XdgUserDirs();
    for (size_t i = 0; i < dirs.size() && i < 6; ++i)
        quick_.push_back({std::move(dirs[i].first), names[i], glyphs[i]});
#endif
}

struct Workbench::TabStrip {
    Rect bar, plus, previous, next;
    bool terminal = false;
    int count = 0, active = 0, first = 0, end = 0;
    float stride = 0;

    Rect Tab(int index) const {
        const Rect slot{bar.x + 8.f + (index - first) * stride, bar.y + kTabInset,
                        stride - kTabGap, bar.h - kTabInset};
        return index == active ? slot : slot.Deflate({0, 3, 0, 3});
    }

    Rect Close(int index) const {
        if (!terminal && count == 1) return {};
        const auto r = Tab(index);
        return {r.R() - 25.f, r.CY() - 10.f, 20.f, 20.f};
    }

    TabHit Hit(Point p) const {
        if (plus.Contains(p)) return {TabHit::Add, -1, terminal};
        if (previous.Contains(p) && active > 0) return {TabHit::Previous, active - 1, terminal};
        if (next.Contains(p) && active + 1 < count) return {TabHit::Next, active + 1, terminal};
        for (int i = first; i < end; ++i) {
            if (Tab(i).Contains(p)) return {Close(i).Contains(p) ? TabHit::Close : TabHit::Body, i, terminal};
        }
        return {};
    }
};

Workbench::TabStrip Workbench::ComputeTabs(bool terminal) const {
    TabStrip s;
    s.terminal = terminal;
    s.bar = terminal ? termTabBarRect_ : fileTabBarRect_;
    s.count = terminal ? TerminalTabCount() : FileTabCount();
    s.active = terminal ? ActiveTerminalTab() : ActiveFileTab();
    const bool add = (!terminal || termTabs_.size() < kMaxTermTabs) && s.bar.w >= 94.f;
    float available = s.bar.w - 10.f - (add ? 28.f : 0.f);
    if (available < 56.f) return s;
    const float minStride = terminal ? 88.f : 96.f;
    const bool overflow = s.count * minStride > available && s.count > 1 && available >= 100.f;
    if (overflow) available -= 44.f;
    const int visible = std::clamp(static_cast<int>(available / minStride), 1, s.count);
    // 只在选中项越界时平移，切换同一屏内的标签时保持鼠标下的位置不变。
    s.first = std::clamp(terminal ? firstTermTab_ : firstFileTab_,
                         std::max(0, s.active - visible + 1), std::min(s.active, s.count - visible));
    s.end = s.first + visible;
    s.stride = std::min(available / visible, 164.f);
    const Rect last = s.Tab(s.end - 1);
    float x = last.R() + 6.f;
    if (add) {
        s.plus = {x, last.CY() - 11.f, 24.f, 22.f};
        x += 28.f;
    }
    if (overflow) {
        s.previous = {x, last.CY() - 11.f, 20.f, 22.f};
        s.next = {x + 20.f, last.CY() - 11.f, 20.f, 22.f};
    }
    return s;
}

Workbench::Workbench(std::function<void(std::wstring)> open, std::function<void()> close,
                     std::function<void(FileOperationRequest)> operation, std::wstring layoutPath, ShellIcons* icons,
                     std::function<void()> requestTick,
                     std::function<void(std::wstring, int, std::wstring, std::wstring)> remoteConnect,
                     std::function<void(uint32_t)> remoteDisconnect,
                     FileView::GitHubDownload githubDownload)
    : open_(std::move(open)),
      remoteConnect_(std::move(remoteConnect)),
      remoteDisconnect_(std::move(remoteDisconnect)),
      githubDownload_(std::move(githubDownload)),
      requestTick_(std::move(requestTick)),
      closeCallback_(std::move(close)),
      operationCallback_(std::move(operation)),
      shellIcons_(icons) {
    for (const char* id : {"panel.toolbox", "panel.remote", "panel.github", "panel.git", "panel.git.commits", "panel.tabs", "panel.quick",
                           "panel.favorites", "panel.pc", "panel.network", "panel.terminal"})
        panels_[id] = true;
    layoutPath_ = std::move(layoutPath);
    if (layoutPath_.empty()) {
#ifdef _WIN32
        PWSTR base = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &base)) && base) {
            layoutPath_ = std::wstring(base) + L"\\XGStudio\\FileDeck\\layout.json";
            CoTaskMemFree(base);
        }
#else
        layoutPath_ = platform::JoinPath(platform::ConfigDir(), L"layout.json");
#endif
    }
    if (!layoutPath_.empty()) {
#ifdef _WIN32
        settingsPath_ = (std::filesystem::path(layoutPath_).parent_path() / L"settings.json").wstring();
#else
        settingsPath_ = platform::JoinPath(platform::ParentPath(layoutPath_), L"settings.json");
#endif
    }
    LoadSettings();
    fileTabs_.push_back(MakeFileTab({}));
    termTabs_.push_back(MakeTermTab());
    controls_ = {&paletteButton_, &moreButton_, &restorePanelsButton_, &btnNew_, &btnRefresh_, &btnRename_,
                 &btnDelete_, &btnSplit_, &paletteInput_, &remoteTarget_, &remotePassword_};
    controls_.insert(controls_.end(), settingsControls_.begin(), settingsControls_.end());
    controls_.insert(controls_.end(), githubButtons_.begin(), githubButtons_.end());
    topButtons_ = {&paletteButton_, &moreButton_, &btnNew_, &btnRefresh_, &btnRename_, &btnDelete_, &btnSplit_};
    for (auto* control : controls_) control->AttachTheme(&theme_);
    for (auto* scroll : {&leftScroll_, &rightScroll_}) {
        scroll->AttachTheme(&theme_);
        scroll->SetCard(false);
    }
    paletteButton_.SetVariant("secondary");
    paletteButton_.SetOnPress([this] { OpenPalette(); });
    moreButton_.SetText(L"更多操作");
    moreButton_.SetGlyph(0xE712);
    moreButton_.SetVariant("secondary");
    moreButton_.SetOnPress([this] {
        if (moreMenu_ && moreMenu_->IsOpen()) return;
        moreMenu_ = std::make_unique<Menu>();
        FillMoreMenu(*moreMenu_);
        moreMenu_->SetOwner(&moreButton_);
        moreMenu_->SetAnchor(moreButton_.ScreenBounds());
        moreMenu_->SetPlacement(1);
        moreMenu_->SetGap(2.f);
        moreMenu_->SetOnClosed([this] {
            if (moreMenu_) moreMenu_.reset();
            layoutDirty_ = true;
        });
        moreMenu_->Open();
    });
    restorePanelsButton_.SetText(L"恢复所有面板");
    restorePanelsButton_.SetVariant("secondary");
    restorePanelsButton_.SetOnPress([this] { RestorePanels(); });
    auto bind = [this](Button& button, const char* id) {
        button.SetText(ActiveView().Command(id).title);
        button.SetVariant("subtle");
        const std::string command = id;
        button.SetOnPress([this, command] {
            if (const auto* action = ActiveView().MenuAction(command)) ActiveView().Invoke(action->id);
        });
    };
    bind(btnNew_, "folder.new");
    bind(btnRefresh_, "folder.refresh");
    bind(btnRename_, "file.rename");
    bind(btnDelete_, "file.delete");
    bind(btnSplit_, "view.split");
    paletteInput_.SetPlaceholder(L"输入命令名称…");
    paletteInput_.SetOnChange([this](const std::wstring& text) {
        if (!tagTarget_.empty()) {
            tagError_.clear();
            layoutDirty_ = true;
            return;
        }
        paletteQuery_ = text;
        RefreshPalette();
    });
    remoteTarget_.SetPlaceholder(L"user@host[:port]");
    remotePassword_.SetPlaceholder(L"密码");
    remotePassword_.SetPassword(true);
    remoteTarget_.SetOnChange([this](const std::wstring&) { remoteError_.clear(); });
    githubBrowse_.SetText(L"浏览仓库");
    githubBrowse_.SetOnPress([this] { SubmitRemoteDialog(); });
    githubPick_.SetText(L"选择目录…");
    githubPick_.SetOnPress([this] { PickCloneFolder(false); });
    githubClone_.SetOnPress([this] { StartClone(); });
    githubClose_.SetVariant("subtle");
    githubClose_.SetOnPress([this] { CloseRemoteDialog(); });
    remotePassword_.SetOnChange([this](const std::wstring&) { remoteError_.clear(); });
    settingsClose_.SetText(L"←  返回工作台");
    for (size_t i = 0; i < settingsNav_.size(); ++i) {
        auto& button = settingsNav_[i];
        button.SetVariant("transparent");
        button.SetOnPress([this, i] { SelectSettingsPage(static_cast<SettingsPage>(i)); });
    }
    constexpr const wchar_t* aboutUrls[] = {
        L"https://github.com/XG-STUDIO-Dev/XGStudio-cpp-UI-Pro",
        L"https://github.com/XG-STUDIO-Dev/XGStudio-cpp-Core",
        L"https://github.com/libgit2/libgit2",
        L"https://github.com/neovim/libvterm",
        L"https://github.com/golang/go",
        L"https://github.com/XG-STUDIO-Dev/FileDeck"};
    for (size_t i = 0; i < 5; ++i) {
        auto& link = aboutLinks_[i];
        link.SetText(L"GitHub ↗");
        link.SetVariant("subtle");
        link.SetOnPress([url = std::wstring(aboutUrls[i])] {
            #ifdef _WIN32
            ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#else
            platform::OpenExternal(url);
#endif
        });
    }
    aboutLinks_[5].SetVariant("transparent");
    aboutLinks_[5].SetOnPress([url = std::wstring(aboutUrls[5])] {
        #ifdef _WIN32
        ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#else
        platform::OpenExternal(url);
#endif
    });
    settingsPick_.SetText(L"更改目录…");
    settingsPick_.SetOnPress([this] { PickCloneFolder(true); });
    settingsReset_.SetText(L"恢复默认");
    settingsReset_.SetOnPress([this] {
        settings_.cloneDirectory.clear();
        SaveSettings();
        layoutDirty_ = true;
    });
    settingsMirrors_.SetOnChange([this](bool on) {
        settings_.mirrors = on;
        if (!settings_.animations) settingsMirrors_.Tick(kFinishMotionSeconds);
        SaveSettings();
        layoutDirty_ = true;
    });
    settingsHidden_.SetOnChange([this](bool enabled) {
        settings_.display.showHidden = enabled;
        ApplyDisplaySettings();
    });
    settingsExtensions_.SetOnChange([this](bool enabled) {
        settings_.display.showExtensions = enabled;
        ApplyDisplaySettings();
    });
    for (int i = 0; i < 4; ++i) {
        settingsSizes_[i].SetText(std::to_wstring(kFontSizes[i]));
        settingsSizes_[i].SetOnPress([this, i] {
            settings_.display.fontSize = kFontSizes[i];
            ApplyDisplaySettings();
        });
        settingsViews_[i].SetText(ActiveView().Command(kViewCommands[i]).title);
        settingsViews_[i].SetOnPress([this, i] {
            settings_.defaultView = static_cast<FileView::ViewMode>(i);
            UpdateSettingsControls();
            SaveSettings();
            layoutDirty_ = true;
        });
    }
    for (auto* button : {&settingsSystem_, &settingsLight_, &settingsDark_, &settingsClose_})
        button->SetVariant("secondary");
    settingsSystem_.SetOnPress([this] { SetThemePreference(ThemePreference::System); });
    settingsLight_.SetOnPress([this] { SetThemePreference(ThemePreference::Light); });
    settingsDark_.SetOnPress([this] { SetThemePreference(ThemePreference::Dark); });
    settingsClose_.SetOnPress([this] { CloseSettings(); });
    settingsAnimations_.SetOnChange([this](bool enabled) { SetAnimations(enabled); });
    settingsGit_.SetOnChange([this](bool enabled) { SetGitDecorations(enabled); });
    settingsMarquee_.SetOnChange([this](bool enabled) { SetMarqueeSelection(enabled); });
    UpdateSettingsControls();
    ApplyAnimations();
    LoadQuickFolders();
    LoadLayout();
    if (!layoutPath_.empty()) {
#ifdef _WIN32
        tagsFile_ = (std::filesystem::path(layoutPath_).parent_path() / L"tags.tsv").wstring();
#else
        tagsFile_ = platform::JoinPath(platform::ParentPath(layoutPath_), L"tags.tsv");
#endif
        std::string bytes;
        if (xgfs::ReadFile(tagsFile_, bytes)) {
            for (const auto& line : SplitLines(Wide(bytes))) {
                const auto sep = line.find(L'\t');
                if (sep != std::wstring::npos && sep && sep + 1 < line.size())
                    tagged_.push_back({line.substr(0, sep), line.substr(sep + 1)});
            }
        }
    }
    SetDark(settings_.theme == ThemePreference::Dark);
}

Workbench::~Workbench() {
    if (moreMenu_) {
        moreMenu_->SetOnClosed({});
        moreMenu_->Close();
        moreMenu_.reset();
    }
    gitState_->Reset();
}

void Workbench::SetDark(bool dark) {
    if (dark) ApplyFluent2Dark(theme_);
    else ApplyFluent2(theme_);
    ApplyUiFonts(theme_);
    theme_.SetDark(dark);
    dark_ = dark;
    for (auto& tab : fileTabs_) tab->view->SetDark(dark);
    for (auto& tab : termTabs_) tab->term->SetDark(dark);
    for (auto* control : controls_) control->InvalidateStyle();
    for (auto* scroll : {&leftScroll_, &rightScroll_}) scroll->InvalidateStyle();
    if (themeNotify_) themeNotify_(dark_);
    layoutDirty_ = true;
}

void Workbench::SetSystemDark(bool dark) {
    systemDark_ = dark;
    if (settings_.theme == ThemePreference::System) SetDark(dark);
}

void Workbench::SetThemePreference(ThemePreference preference) {
    settings_.theme = preference;
    SaveSettings();
    SetDark(preference == ThemePreference::Dark ||
            (preference == ThemePreference::System && systemDark_));
    UpdateSettingsControls();
}

void Workbench::SetGitDecorations(bool enabled) {
    if (settings_.gitDecorations == enabled) return;
    settings_.gitDecorations = enabled;
    settingsGit_.SetOn(enabled);
    if (!settings_.animations) settingsGit_.Tick(kFinishMotionSeconds);
    SaveSettings();
    for (auto& tab : fileTabs_) tab->view->SetGitDecorations(enabled);
    layoutDirty_ = true;
}

void Workbench::SetMarqueeSelection(bool enabled) {
    if (settings_.marqueeSelection == enabled) return;
    settings_.marqueeSelection = enabled;
    settingsMarquee_.SetOn(enabled);
    if (!settings_.animations) settingsMarquee_.Tick(kFinishMotionSeconds);
    for (auto& tab : fileTabs_) tab->view->SetMarqueeSelection(enabled);
    SaveSettings();
    layoutDirty_ = true;
}

void Workbench::SetAnimations(bool enabled) {
    if (settings_.animations == enabled) return;
    settings_.animations = enabled;
    ApplyAnimations();
    for (auto& tab : fileTabs_) tab->view->SetAnimations(enabled);
    for (auto& tab : termTabs_) tab->term->SetAnimations(enabled);
    SaveSettings();
    layoutDirty_ = true;
}

void Workbench::ApplyAnimations() {
    for (auto* control : controls_) ConfigureControlMotion(*control, settings_.animations);
    for (auto* input : {&paletteInput_, &remoteTarget_, &remotePassword_})
        input->SetAnimations(settings_.animations);
    if (!settings_.animations) {
        enter_.Jump(1.f);
        panelHover_.Finish();
        for (auto* indicator : {&fileIndicator_, &termIndicator_})
            indicator->center.Jump(indicator->center.Target());
        for (auto* box : {&settingsAnimations_, &settingsGit_, &settingsMarquee_, &settingsHidden_, &settingsExtensions_, &settingsMirrors_})
            box->Tick(kFinishMotionSeconds);
    }
}

void Workbench::UpdateSettingsControls() {
    for (auto* button : {&settingsSystem_, &settingsLight_, &settingsDark_}) button->SetVariant("transparent");
    settingsAnimations_.SetOn(settings_.animations);
    settingsGit_.SetOn(settings_.gitDecorations);
    settingsMarquee_.SetOn(settings_.marqueeSelection);
    settingsHidden_.SetOn(settings_.display.showHidden);
    settingsExtensions_.SetOn(settings_.display.showExtensions);
    settingsMirrors_.SetOn(settings_.mirrors);
    for (int i = 0; i < 4; ++i) {
        settingsSizes_[i].SetVariant(settings_.display.fontSize == kFontSizes[i] ? "primary" : "secondary");
        settingsViews_[i].SetVariant(static_cast<int>(settings_.defaultView) == i ? "primary" : "secondary");
    }
}

void Workbench::ApplyDisplaySettings() {
    for (auto& tab : fileTabs_) tab->view->SetDisplaySettings(settings_.display);
    UpdateSettingsControls();
    if (!settings_.animations) ApplyAnimations();
    SaveSettings();
    layoutDirty_ = true;
}

std::unique_ptr<Workbench::FileTab> Workbench::MakeFileTab(const std::wstring& path) {
    auto tab = std::make_unique<FileTab>();
    tab->id = nextFileTabId_++;
    tab->requested = path;
    const uint64_t id = tab->id;
    std::function<void(FileOperationRequest)> operation;
    if (operationCallback_) {
        operation = [this, id](FileOperationRequest request) {
            request.origin = id;
            operationCallback_(std::move(request));
        };
    }
    tab->view = std::make_unique<FileView>([this, id](std::wstring p) { OnTabOpen(id, std::move(p)); },
                                           closeCallback_, std::move(operation), shellIcons_, iconCache_);
    tab->view->SetDark(dark_);
    tab->view->SetWorkbenchActions([this](Menu& menu) { FillOpMenu(menu); },
                                   [this](bool dark) { SetThemePreference(dark ? ThemePreference::Dark : ThemePreference::Light); },
                                   [this] { OpenSettings(); });
    tab->view->SetGitDecorations(settings_.gitDecorations);
    tab->view->SetGitStatus(git_.statuses);
    tab->view->SetAnimations(settings_.animations);
    tab->view->SetMarqueeSelection(settings_.marqueeSelection);
    tab->view->SetDisplaySettings(settings_.display);
    tab->view->SetViewMode(settings_.defaultView);
    tab->view->SetPaneActions({[this] { ToggleSplit(); }, [this] { FocusOther(); },
                               [this] { return otherFile_ ? otherFile_->view.get() : nullptr; }});
    tab->view->SetPanelHooks([this](std::string_view key) { return PanelVisible(key); },
                             [this](std::string_view key) { TogglePanel(key); });
    tab->view->SetPanelRestoreHook([this] { RestorePanels(); });
    tab->view->SetFavoriteHook([this] { return AddFavoriteCurrent(); });
    tab->view->SetTagHook([this](std::wstring path) { EditTags(std::move(path)); });
    tab->view->SetAboutHook([this] { OpenSettings(SettingsPage::About); });
    tab->view->SetCloneHook([this] {
        if (cloning_) ShowCloneStatus();
        else OpenRemoteDialog(IsGitHubPath(lastPath_) ? CloneRepositoryName(lastPath_) : L"", RemoteProvider::Clone);
    });
    tab->view->SetGitHubHooks([this] { OpenRemoteDialog({}, RemoteProvider::GitHub); }, githubDownload_);
    if (shellMenuSend_) tab->view->SetShellMenu(shellMenuSend_);
    if (!viewFrame_.Empty()) tab->view->SetFrame(viewFrame_, topRect_);
    return tab;
}

std::unique_ptr<Workbench::TermTab> Workbench::MakeTermTab() {
    auto tab = std::make_unique<TermTab>();
    tab->id = nextTermTabId_++;
#ifdef _WIN32
    tab->title = L"PowerShell " + std::to_wstring(tab->id);
#else
    tab->title = L"终端 " + std::to_wstring(tab->id);
#endif
    tab->term = std::make_unique<TerminalPanel>(requestTick_);
    tab->term->SetDark(dark_);
    tab->term->SetAnimations(settings_.animations);
    const auto& cur = ActiveView().Current();
    if (cur && !cur->error && !IsVirtualFolder(cur->path) && !cur->path.starts_with(L"sftp://") &&
        !IsGitHubPath(cur->path))
        tab->term->SetCwd(cur->path);
    if (!terminalRect_.Empty()) tab->term->SetRect(terminalRect_);
    return tab;
}

void Workbench::OpenFolders(std::wstring initial, std::function<void(std::wstring)> openRight) {
    openRight_ = std::move(openRight);
    auto& active = *fileTabs_[activeFile_];
    if (initial.empty()) initial = active.requested;
    if (initial.empty() || initial.starts_with(L"sftp://")) initial = L".";
    RequestPane(active, focusRight_, std::move(initial));
    if (otherFile_) RequestPane(*otherFile_, !focusRight_, otherFile_->requested);
}

void Workbench::RequestPane(FileTab& tab, bool right, std::wstring path) {
    if (path.empty()) return;
    tab.requested = path;
    tab.refreshOnActivate = false;
    providerTab_[right] = tab.id;
    auto& open = right && openRight_ ? openRight_ : open_;
    if (open) open(std::move(path));
}

void Workbench::OnTabOpen(uint64_t id, std::wstring path) {
    for (auto& tab : fileTabs_) {
        if (tab->id != id) continue;
        if (tab == fileTabs_[activeFile_]) RequestPane(*tab, focusRight_, std::move(path));
        else if (tab.get() == otherFile_) RequestPane(*tab, !focusRight_, std::move(path));
        else {
            tab->requested = std::move(path);
            tab->refreshOnActivate = true;
        }
        return;
    }
}

void Workbench::ResumeFileTab() {
    auto& tab = fileTabs_[activeFile_];
    UpdatePath();
    if (tab->refreshOnActivate || providerTab_[focusRight_] != tab->id)
        RequestPathForActive(tab->requested);
}

void Workbench::RequestPathForActive(const std::wstring& path) {
    RequestPane(*fileTabs_[activeFile_], focusRight_, path);
}

void Workbench::FocusOther() {
    if (!otherFile_) return;
    const auto it = std::find_if(fileTabs_.begin(), fileTabs_.end(),
                                 [this](const auto& tab) { return tab.get() == otherFile_; });
    ActiveView().Blur();
    ActiveView().Move({-1, -1});
    ActiveView().SetToolbarVisible(false);
    otherFile_ = fileTabs_[activeFile_].get();
    activeFile_ = it - fileTabs_.begin();
    focusRight_ = !focusRight_;
    ActiveView().SetToolbarVisible(true);
    termFocused_ = false;
    ActiveTerm().SetFocused(false);
    UpdatePath();
    layoutDirty_ = true;
}

void Workbench::CloseSplit() {
    otherFile_->view->Move({-1, -1});
    otherFile_ = nullptr;
    focusRight_ = false;
    providerTab_[1] = 0;
    if (openRight_) openRight_({});
    ResumeFileTab();
    layoutDirty_ = true;
}

void Workbench::ToggleSplit() {
    CancelPointer();
    if (otherFile_) CloseSplit();
    else {
        if (fileTabs_.size() == 1) {
            auto path = fileTabs_[activeFile_]->requested;
            fileTabs_.push_back(MakeFileTab(path.empty() ? L"." : path));
        }
        otherFile_ = fileTabs_[activeFile_ ? activeFile_ - 1 : 1].get();
        otherFile_->view->SetToolbarVisible(false);
        RequestPane(*otherFile_, true, otherFile_->requested);
        layoutDirty_ = true;
    }
    SaveLayout();
}

void Workbench::NewFileTab(const std::wstring& path) {
    std::wstring target = path;
    if (target.empty()) {
        const auto& cur = ActiveView().Current();
        target = cur ? cur->path : (lastPath_.empty() ? L"." : lastPath_);
    }
    ActiveView().Blur();
    fileTabs_.push_back(MakeFileTab(target));
    activeFile_ = fileTabs_.size() - 1;
    termFocused_ = false;
    ActiveTerm().SetFocused(false);
    RequestPathForActive(target);
    layoutDirty_ = true;
}

void Workbench::SelectFileTab(int index) {
    if (index < 0 || static_cast<size_t>(index) >= fileTabs_.size()) return;
    if (fileTabs_[index].get() == otherFile_) return FocusOther();
    ActiveView().Blur();
    ActiveView().Move({-1, -1});
    activeFile_ = static_cast<size_t>(index);
    ActiveView().SetToolbarVisible(true);
    termFocused_ = false;
    ActiveTerm().SetFocused(false);
    ResumeFileTab();
    layoutDirty_ = true;
}

void Workbench::CloseFileTab(int index) {
    if (index < 0 || static_cast<size_t>(index) >= fileTabs_.size() || fileTabs_.size() <= 1) return;
    const size_t idx = static_cast<size_t>(index);
    if (Split() && fileTabs_.size() == 2 && idx == activeFile_) FocusOther();
    if (fileTabs_[idx].get() == otherFile_) CloseSplit();
    const bool closingActive = idx == activeFile_;
    fileTabs_.erase(fileTabs_.begin() + idx);
    if (idx < activeFile_) --activeFile_;
    if (activeFile_ >= fileTabs_.size()) activeFile_ = fileTabs_.size() - 1;
    if (closingActive) {
        if (fileTabs_[activeFile_].get() == otherFile_) activeFile_ = activeFile_ ? activeFile_ - 1 : 1;
        ActiveView().SetToolbarVisible(true);
        ResumeFileTab();
    }
    layoutDirty_ = true;
}

void Workbench::NewTerminalTab() {
    if (termTabs_.size() >= kMaxTermTabs) return;
    if (!PanelVisible("panel.terminal")) panels_["panel.terminal"] = true;
    ActiveTerm().SetFocused(false);
    ActiveTerm().CancelPointer();
    termTabs_.push_back(MakeTermTab());
    activeTerm_ = termTabs_.size() - 1;
    termMouse_ = false;
    termFocused_ = true;
    ActiveTerm().SetFocused(true);
    layoutDirty_ = true;
}

void Workbench::SelectTerminalTab(int index) {
    if (index < 0 || static_cast<size_t>(index) >= termTabs_.size()) return;
    ActiveTerm().SetFocused(false);
    ActiveTerm().CancelPointer();
    activeTerm_ = static_cast<size_t>(index);
    termMouse_ = false;
    ActiveTerm().SetFocused(termFocused_);
    layoutDirty_ = true;
}

void Workbench::CloseTerminalTab(int index) {
    if (index < 0 || static_cast<size_t>(index) >= termTabs_.size()) return;
    termMouse_ = false;
    if (termTabs_.size() == 1) {
        termTabs_[0] = MakeTermTab();
        activeTerm_ = 0;
    } else {
        const size_t idx = static_cast<size_t>(index);
        termTabs_.erase(termTabs_.begin() + idx);
        if (idx < activeTerm_) --activeTerm_;
        if (activeTerm_ >= termTabs_.size()) activeTerm_ = termTabs_.size() - 1;
    }
    ActiveTerm().SetFocused(termFocused_);
    layoutDirty_ = true;
}

void Workbench::SetShellMenu(std::function<void(ShellRequest)> send) {
    shellMenuSend_ = std::move(send);
    for (auto& tab : fileTabs_) if (shellMenuSend_) tab->view->SetShellMenu(shellMenuSend_);
}

void Workbench::UpdateMenu(ShellUpdate update) {
    for (auto& tab : fileTabs_) tab->view->UpdateMenu(update);
}

void Workbench::OperationFinished(const FileOperationResult& result) {
    for (auto& tab : fileTabs_) {
        if (tab->id != result.request.origin) continue;
        const auto kind = result.request.kind;
        const bool foreground = tab == fileTabs_[activeFile_] && !settingsOpen_ && !remoteOpen_ &&
                                !paletteOpen_ && !termFocused_;
        tab->view->OperationFinished(result, foreground);
        if (tab != fileTabs_[activeFile_] && tab.get() != otherFile_ && kind != FileOperationKind::Open &&
            kind != FileOperationKind::QueryUndo && (tab->requested == result.request.directory || kind == FileOperationKind::Move))
            tab->refreshOnActivate = true;
        const bool undo = kind == FileOperationKind::Undo && result.error.empty();
        const bool binChanged = kind == FileOperationKind::Recycle || kind == FileOperationKind::Restore ||
                                kind == FileOperationKind::Purge || undo;
        if (binChanged || kind == FileOperationKind::Copy || kind == FileOperationKind::Move) {
            const auto target = PathCompareKey(result.request.directory);
            for (const auto& dest : fileTabs_) {
                if (dest->requested == kRecycleBinPath && binChanged) {
                    if (dest != tab || result.request.directory != kRecycleBinPath)
                        OnTabOpen(dest->id, kRecycleBinPath);
                    continue;
                }
                if (dest == tab || IsVirtualFolder(dest->requested) || dest->requested.starts_with(L"sftp://") ||
                    IsGitHubPath(dest->requested)) continue;
                const auto path = PathCompareKey(dest->requested);
                if (!undo && path != target && !std::ranges::any_of(result.affectedDirectories,
                    [&](const auto& directory) { return PathCompareKey(directory) == path; })) continue;
                if (dest != fileTabs_[activeFile_] && dest.get() != otherFile_) dest->refreshOnActivate = true;
                else if (dest->view->AcceptsFiles() && !dest->view->Current()->watching &&
                         dest->view->Current()->path == dest->requested)
                    dest->view->Invoke("folder.refresh");
            }
        }
        layoutDirty_ = true;
        return;
    }
}

int Workbench::LiveRows() const { return ActiveView().LiveRows(); }
int Workbench::VisibleRows() const { return ActiveView().VisibleRows(); }
int Workbench::SelectedCount() const { return ActiveView().SelectedCount(); }
Row Workbench::VisibleRow(int index) const { return ActiveView().VisibleRow(index); }
const std::wstring& Workbench::OperationStatus() const { return ActiveView().OperationStatus(); }

void Workbench::Show(Snapshot snapshot) {
    if (!snapshot || fileTabs_.empty()) return;
    const std::wstring key = PathCompareKey(snapshot->path);
    size_t target = activeFile_;
    bool matched = !fileTabs_[activeFile_]->requested.empty() &&
                   PathCompareKey(fileTabs_[activeFile_]->requested) == key;
    if (!matched) {
        for (size_t i = 0; i < fileTabs_.size(); ++i) {
            if (!fileTabs_[i]->requested.empty() && PathCompareKey(fileTabs_[i]->requested) == key) {
                target = i;
                matched = true;
                break;
            }
        }
    }
    ShowTab(*fileTabs_[target], std::move(snapshot));
}

void Workbench::ShowPane(Snapshot snapshot, bool right) {
    auto* tab = right == focusRight_ ? fileTabs_[activeFile_].get() : otherFile_;
    if (snapshot && tab && providerTab_[right] == tab->id) ShowTab(*tab, std::move(snapshot));
}

void Workbench::SetDrives(Snapshot snapshot) {
    if (!snapshot || snapshot->path != kComputerPath || !snapshot->complete) return;
    drives_ = std::move(snapshot);
    layoutDirty_ = true;
}

void Workbench::ShowTab(FileTab& tab, Snapshot snapshot) {
    if (snapshot->path == kComputerPath) SetDrives(snapshot);
    if (snapshot->complete && !snapshot->error && IsGitHubPath(snapshot->path)) {
        GitHubLocation location;
        if (ParseGitHubPath(snapshot->path, location)) {
            const auto root = MakeGitHubPath(location.owner, location.repo, location.ref);
            githubRecent_.erase(std::remove(githubRecent_.begin(), githubRecent_.end(), root), githubRecent_.end());
            githubRecent_.insert(githubRecent_.begin(), root);
            if (githubRecent_.size() > 8) githubRecent_.pop_back();
        }
    }
    tab.view->Show(snapshot);
    tab.requested = snapshot->path;
    tab.refreshOnActivate = false;
    if (&tab == fileTabs_[activeFile_].get()) {
        providerTab_[focusRight_] = tab.id;
        UpdatePath(snapshot->complete);
    } else if (&tab == otherFile_) providerTab_[!focusRight_] = tab.id;
    layoutDirty_ = true;
}

bool Workbench::PanelVisible(std::string_view id) const {
    const auto it = panels_.find(std::string(id));
    return it == panels_.end() || it->second;
}

void Workbench::TogglePanel(std::string_view id) {
    const std::string key(id);
    panels_[key] = !PanelVisible(id);
    for (const auto& page : kToolPages)
        if (key == page.id && panels_[key]) leftPage_ = key;
    if (key == "panel.terminal" && !panels_[key]) {
        termFocused_ = false;
        ActiveTerm().SetFocused(false);
    }
    SaveLayout();
    layoutDirty_ = true;
}

void Workbench::RestorePanels() {
    for (const char* id : {"panel.toolbox", "panel.remote", "panel.github", "panel.git", "panel.git.commits", "panel.tabs", "panel.quick",
                           "panel.favorites", "panel.pc", "panel.network", "panel.terminal"})
        panels_[id] = true;
    collapsed_.clear();
    leftPage_ = "panel.toolbox";
    displayedPage_.clear();
    pageOffsets_.clear();
    leftScroll_.ScrollTo(0);
    rightScroll_.ScrollTo(0);
    termFocused_ = false;
    ActiveTerm().SetFocused(false);
    SaveLayout();
    layoutDirty_ = true;
}

void Workbench::UpdatePath(bool refresh) {
    const auto& current = ActiveView().Current();
    if (!current) return;
    const std::wstring& path = current->path;
    const bool changed = path != lastPath_;
    if (!changed && !refresh) return;
    lastPath_ = path;
    const bool remote = path.starts_with(L"sftp://") || IsGitHubPath(path);
    const bool local = !path.empty() && !remote && !IsVirtualFolder(path) && !current->error;
    const auto generation = gitState_->Reset();
    if (changed || !local) {
        git_ = {};
        git_.loading = local;
        ApplyGitToViews();
    }
    if (remote) remoteNotice_.clear();
    if (local && current->complete) {
        ActiveTerm().SetCwd(path);
        QueryGit(path, generation);
    }
    layoutDirty_ = true;
}

void Workbench::QueryGit(const std::wstring& path, uint64_t generation) {
    std::thread([state = gitState_, notify = requestTick_, path, generation] {
        GitInfo info;
        const auto rev = RunGit(path, L"rev-parse --show-toplevel --is-inside-work-tree");
        const auto revLines = SplitLines(rev.text);
        if (rev.code == 0 && revLines.size() >= 2 && Trim(revLines[1]) == L"true") {
            info.root = Trim(revLines[0]);
            auto statuses = std::make_shared<GitStatusMap>();
            const auto rootKey = NormalizeGitPath(info.root);
            // 默认 status 会创建 .git/index.lock，根目录监听可能因此反复触发下一轮查询。
            const auto status = RunGit(path, L"--no-optional-locks -c core.quotepath=false status --porcelain=v1 -b --untracked-files=all");
            for (const auto& line : SplitLines(status.text)) {
                if (line.starts_with(L"## ")) {
                    std::wstring branch = line.substr(3);
                    if (const auto dots = branch.find(L"..."); dots != std::wstring::npos) branch = branch.substr(0, dots);
                    if (const auto space = branch.find(L' '); space != std::wstring::npos) branch = branch.substr(0, space);
                    info.branch = branch;
                    continue;
                }
                if (line.size() < 4) continue;
                std::wstring code = line.substr(0, 2);
                code.erase(std::remove(code.begin(), code.end(), L' '), code.end());
                if (code.empty()) code = L"?";
                std::wstring displayPath = line.substr(3);
                std::wstring targetPath = displayPath;
                if (const auto arrow = targetPath.find(L" -> "); arrow != std::wstring::npos)
                    targetPath = targetPath.substr(arrow + 4);
#ifdef _WIN32
                const auto fullPath = (std::filesystem::path(info.root) / targetPath).lexically_normal();
                auto parent = fullPath;
                const auto parentWide = [](const std::filesystem::path& p) { return p.wstring(); };
#else
                const auto fullPath = (std::filesystem::path(platform::PathBytes(info.root)) /
                                       std::filesystem::path(platform::PathBytes(targetPath))).lexically_normal();
                auto parent = fullPath;
                const auto parentWide = [](const std::filesystem::path& p) { return platform::PathFromBytes(p.string()); };
#endif
                const GitStatus statusKind = GitStatusFromCode(line.substr(0, 2));
                for (;;) {
                    const auto key = NormalizeGitPath(parentWide(parent));
                    if (key.empty()) break;
                    auto& value = (*statuses)[key];
                    value = MergeGitStatus(value, statusKind);
                    if (key == rootKey) break;
                    const auto next = parent.parent_path();
                    if (next == parent || next.empty()) break;
                    parent = next;
                }
                ++info.changeCount;
                if (info.changes.size() < 8)
                    info.changes.emplace_back(std::move(code), std::move(displayPath));
            }
            info.statuses = std::move(statuses);
            const auto log = RunGit(path, L"log -5 --pretty=format:\"%h %s\"");
            info.commits = SplitLines(log.text);
        }
        {
            std::lock_guard lock(state->mutex);
            if (state->generation != generation) return;
            state->ready = std::move(info);
        }
        if (notify) notify();
    }).detach();
}

void Workbench::SyncGit() {
    {
        std::lock_guard lock(gitState_->mutex);
        if (!gitState_->ready) return;
        git_ = std::move(*gitState_->ready);
        gitState_->ready.reset();
    }
    ApplyGitToViews();
    layoutDirty_ = true;
}

void Workbench::ApplyGitToViews() {
    for (auto& tab : fileTabs_)
        tab->view->SetGitStatus(git_.statuses);
}

GitStatus Workbench::GitStatusForPath(const std::wstring& path) const {
    if (!settings_.gitDecorations || !git_.statuses || git_.statuses->empty()) return GitStatus::None;
    return GitStatusAt(*git_.statuses, path);
}

void Workbench::LoadSettings() {
    if (settingsPath_.empty()) return;
#ifdef _WIN32
    std::ifstream file(std::filesystem::path(settingsPath_), std::ios::binary);
#else
    std::ifstream file(platform::PathBytes(settingsPath_), std::ios::binary);
#endif
    if (!file) return;
    const std::string bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    const std::wstring text = Wide(bytes);
    if (text.find(L"\"theme\": \"light\"") != std::wstring::npos)
        settings_.theme = ThemePreference::Light;
    else if (text.find(L"\"theme\": \"dark\"") != std::wstring::npos)
        settings_.theme = ThemePreference::Dark;
    else if (text.find(L"\"theme\": \"system\"") != std::wstring::npos)
        settings_.theme = ThemePreference::System;
    const auto readBool = [&](const wchar_t* key, bool fallback) {
        const auto name = text.find(key);
        if (name == std::wstring::npos) return fallback;
        const auto colon = text.find(L':', name);
        if (colon == std::wstring::npos) return fallback;
        const auto value = text.find_first_not_of(L" \t\r\n", colon + 1);
        if (value == std::wstring::npos) return fallback;
        if (text.compare(value, 4, L"true") == 0) return true;
        if (text.compare(value, 5, L"false") == 0) return false;
        return fallback;
    };
    settings_.gitDecorations = readBool(L"\"gitDecorations\"", settings_.gitDecorations);
    settings_.animations = readBool(L"\"animations\"", settings_.animations);
    settings_.mirrors = readBool(L"\"cloneMirrors\"", true);
    if (const auto pos = text.find(L"\"cloneDirectory\""); pos != text.npos) {
        const auto first = text.find(L'"', text.find(L':', pos));
        const auto last = text.find(L'"', first == text.npos ? first : first + 1);
        if (last != text.npos) {
            auto path = std::filesystem::path(text.substr(first + 1, last - first - 1));
            if (path.is_absolute()) {
#ifdef _WIN32
                settings_.cloneDirectory = path.make_preferred().wstring();
#else
                settings_.cloneDirectory = platform::FromUtf8(path.string());
#endif
            }
        }
    }
    settings_.marqueeSelection = readBool(L"\"marqueeSelection\"", settings_.marqueeSelection);
    settings_.display.showHidden = readBool(L"\"showHidden\"", settings_.display.showHidden);
    settings_.display.showExtensions = readBool(L"\"showExtensions\"", settings_.display.showExtensions);
    const auto readNumber = [&](const wchar_t* key) {
        const auto colon = text.find(L':', text.find(key));
        if (colon == text.npos) return -1L;
        wchar_t* end = nullptr;
        const long value = std::wcstol(text.c_str() + colon + 1, &end, 10);
        return end == text.c_str() + colon + 1 ? -1L : value;
    };
    const auto size = readNumber(L"\"fontSize\"");
    for (int value : kFontSizes) if (size == value) settings_.display.fontSize = value;
    const auto mode = readNumber(L"\"defaultView\"");
    if (mode >= 0 && mode < 4) settings_.defaultView = static_cast<FileView::ViewMode>(mode);
}

void Workbench::SaveSettings() const {
    if (settingsPath_.empty()) return;
    std::error_code error;
#ifdef _WIN32
    std::filesystem::create_directories(std::filesystem::path(settingsPath_).parent_path(), error);
#else
    std::filesystem::create_directories(std::filesystem::path(platform::PathBytes(platform::ParentPath(settingsPath_))), error);
#endif
    const wchar_t* theme = settings_.theme == ThemePreference::Light ? L"light" :
                           settings_.theme == ThemePreference::Dark ? L"dark" : L"system";
    auto directory = settings_.cloneDirectory;
    std::replace(directory.begin(), directory.end(), L'\\', L'/');
    const std::wstring text = L"{\n  \"theme\": \"" + std::wstring(theme) +
                              L"\",\n  \"animations\": " + (settings_.animations ? L"true" : L"false") +
                              L",\n  \"marqueeSelection\": " + (settings_.marqueeSelection ? L"true" : L"false") +
                              L",\n  \"showHidden\": " + (settings_.display.showHidden ? L"true" : L"false") +
                              L",\n  \"showExtensions\": " + (settings_.display.showExtensions ? L"true" : L"false") +
                              L",\n  \"fontSize\": " + std::to_wstring(settings_.display.fontSize) +
                              L",\n  \"cloneDirectory\": \"" + directory + L"\"" +
                              L",\n  \"cloneMirrors\": " + (settings_.mirrors ? L"true" : L"false") +
                              L",\n  \"defaultView\": " + std::to_wstring(static_cast<int>(settings_.defaultView)) +
                              L",\n  \"gitDecorations\": " +
                              (settings_.gitDecorations ? L"true" : L"false") + L"\n}\n";
    const std::string bytes = Utf8(text);
#ifdef _WIN32
    std::ofstream file(std::filesystem::path(settingsPath_), std::ios::binary | std::ios::trunc);
#else
    std::ofstream file(platform::PathBytes(settingsPath_), std::ios::binary | std::ios::trunc);
#endif
    if (file) file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

void Workbench::LoadLayout() {
    if (layoutPath_.empty()) return;
#ifdef _WIN32
    std::ifstream file(std::filesystem::path(layoutPath_), std::ios::binary);
#else
    std::ifstream file(platform::PathBytes(layoutPath_), std::ios::binary);
#endif
    if (!file) return;
    std::string bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    const std::wstring text = Wide(bytes);
    auto number = [&](const wchar_t* key) -> std::optional<float> {
        const auto pos = text.find(std::wstring(L"\"") + key + L"\"");
        if (pos == std::wstring::npos) return std::nullopt;
        const auto colon = text.find(L':', pos);
        if (colon == std::wstring::npos) return std::nullopt;
        wchar_t* end = nullptr;
        const float value = std::wcstof(text.c_str() + colon + 1, &end);
        if (end == text.c_str() + colon + 1 || !std::isfinite(value)) return std::nullopt;
        return value;
    };
    if (const auto value = number(L"left")) leftW_ = std::clamp(*value, 150.f, 420.f);
    if (const auto value = number(L"right")) rightW_ = std::clamp(*value, 170.f, 460.f);
    if (const auto value = number(L"bottom")) bottomH_ = std::clamp(*value, 90.f, 400.f);
    if (const auto value = number(L"splitRatio")) splitRatio_ = std::clamp(*value, .2f, .8f);
    auto readFlags = [&](const wchar_t* key, auto& flags) {
        const auto panels = text.find(key);
        if (panels == std::wstring::npos) return;
        const auto open = text.find(L'{', panels);
        const auto close = text.find(L'}', open == std::wstring::npos ? panels : open);
        if (open != std::wstring::npos && close != std::wstring::npos) {
            const std::wstring body = text.substr(open + 1, close - open - 1);
            size_t pos = 0;
            while ((pos = body.find(L"\"panel.", pos)) != std::wstring::npos) {
                const auto end = body.find(L'"', pos + 1);
                if (end == std::wstring::npos) break;
                const std::string id = Utf8(body.substr(pos + 1, end - pos - 1));
                const auto colon = body.find(L':', end);
                if (colon == std::wstring::npos) break;
                size_t value = colon + 1;
                while (value < body.size() && (body[value] == L' ' || body[value] == L'\t')) ++value;
                if (body.compare(value, 4, L"true") == 0) flags[id] = true;
                else if (body.compare(value, 5, L"false") == 0) flags[id] = false;
                pos = value;
            }
        }
    };
    // 旧布局的 Git 开关同时控制更改和提交。
    panels_.erase("panel.git.commits");
    readFlags(L"\"panels\"", panels_);
    panels_.try_emplace("panel.git.commits", PanelVisible("panel.git"));
    readFlags(L"\"collapsed\"", collapsed_);
    for (const auto& page : kToolPages) collapsed_.erase(page.id);
    if (const auto pos = text.find(L"\"leftPage\""); pos != std::wstring::npos) {
        const auto start = text.find(L'"', pos + 10);
        if (start != std::wstring::npos) {
            const auto id = Utf8(text.substr(start + 1, text.find(L'"', start + 1) - start - 1));
            for (const auto& page : kToolPages) if (id == page.id) leftPage_ = id;
        }
    }
    const auto favorites = text.find(L"\"favorites\"");
    if (favorites != std::wstring::npos) {
        const auto open = text.find(L'[', favorites);
        const auto close = text.find(L']', open == std::wstring::npos ? favorites : open);
        if (open != std::wstring::npos && close != std::wstring::npos) {
            favorites_.clear();
            const std::wstring body = text.substr(open + 1, close - open - 1);
            size_t i = 0;
            while (i < body.size()) {
                const auto q = body.find(L'"', i);
                if (q == std::wstring::npos) break;
                std::wstring value;
                size_t j = q + 1;
                for (; j < body.size(); ++j) {
                    if (body[j] == L'\\' && j + 1 < body.size()) {
                        const wchar_t next = body[j + 1];
                        if (next == L'\\' || next == L'"') { value.push_back(next); ++j; continue; }
                        if (next == L'n') { value.push_back(L'\n'); ++j; continue; }
                    }
                    if (body[j] == L'"') break;
                    value.push_back(body[j]);
                }
                if (!value.empty()) favorites_.push_back(value);
                i = j + 1;
                if (favorites_.size() >= kMaxFavorites) break;
            }
        }
    }
    const auto ftPos = text.find(L"\"fileTabs\"");
    if (ftPos != std::wstring::npos) {
        const auto open = text.find(L'[', ftPos);
        // 文件夹名称可以包含方括号，只有字符串外的 ] 才结束数组。
        auto close = open;
        bool quoted = false;
        while (close < text.size()) {
            if (quoted && text[close] == L'\\') ++close;
            else if (text[close] == L'"') quoted = !quoted;
            else if (!quoted && text[close] == L']') break;
            ++close;
        }
        if (close < text.size()) {
            std::vector<std::wstring> paths;
            const std::wstring body = text.substr(open + 1, close - open - 1);
            size_t i = 0;
            while (i < body.size() && paths.size() < 128) {
                const auto q = body.find(L'"', i);
                if (q == std::wstring::npos) break;
                std::wstring value;
                size_t j = q + 1;
                for (; j < body.size(); ++j) {
                    if (body[j] == L'\\' && j + 1 < body.size()) {
                        const wchar_t next = body[j + 1];
                        if (next == L'\\' || next == L'"') { value.push_back(next); ++j; continue; }
                    }
                    if (body[j] == L'"') break;
                    value.push_back(body[j]);
                }
                if (value.starts_with(L"sftp://")) value = L".";
                if (!value.empty()) paths.push_back(value);
                i = j + 1;
            }
            if (!paths.empty()) {
                fileTabs_.clear();
                for (const auto& p : paths) fileTabs_.push_back(MakeFileTab(p));
                const auto ap = text.find(L"\"activeFileTab\"");
                size_t idx = 0;
                if (ap != std::wstring::npos) {
                    const auto colon = text.find(L':', ap);
                    if (colon != std::wstring::npos) idx = static_cast<size_t>(std::wcstoul(text.c_str() + colon + 1, nullptr, 10));
                }
                activeFile_ = std::min(idx, fileTabs_.size() - 1);
                if (const auto other = number(L"otherFileTab"); other && *other >= 0 && *other < fileTabs_.size() &&
                    static_cast<size_t>(*other) != activeFile_) {
                    otherFile_ = fileTabs_[static_cast<size_t>(*other)].get();
                    focusRight_ = number(L"focusRight").value_or(0) == 1;
                    otherFile_->view->SetToolbarVisible(false);
                }
            }
        }
    }
}

void Workbench::SaveLayout() const {
    if (layoutPath_.empty()) return;
    std::error_code error;
#ifdef _WIN32
    std::filesystem::create_directories(std::filesystem::path(layoutPath_).parent_path(), error);
#else
    std::filesystem::create_directories(std::filesystem::path(platform::PathBytes(platform::ParentPath(layoutPath_))), error);
#endif
    std::wstring text = L"{\n";
    text += L"  \"left\": " + std::to_wstring(leftW_) + L",\n";
    text += L"  \"leftPage\": \"" + Wide(leftPage_) + L"\",\n";
    text += L"  \"right\": " + std::to_wstring(rightW_) + L",\n";
    text += L"  \"bottom\": " + std::to_wstring(bottomH_) + L",\n";
    auto writeFlags = [&](const wchar_t* key, const auto& flags) {
        text += L"  \"" + std::wstring(key) + L"\": {\n";
        size_t index = 0;
        for (const auto& [id, value] : flags) {
            text += L"    \"" + Wide(id) + L"\": " + (value ? L"true" : L"false");
            text += ++index < flags.size() ? L",\n" : L"\n";
        }
        text += L"  },\n";
    };
    writeFlags(L"panels", panels_);
    writeFlags(L"collapsed", collapsed_);
    text += L"  \"favorites\": [";
    for (size_t i = 0; i < favorites_.size(); ++i) {
        std::wstring escaped;
        for (const wchar_t ch : favorites_[i]) {
            if (ch == L'\\' || ch == L'"') escaped.push_back(L'\\');
            escaped.push_back(ch);
        }
        text += (i ? L", \"" : L"\"") + escaped + L"\"";
    }
    text += L"],\n  \"fileTabs\": [";
    int other = -1;
    for (size_t i = 0; i < fileTabs_.size(); ++i) {
        const auto& tab = *fileTabs_[i];
        if (&tab == otherFile_) other = static_cast<int>(i);
        const auto& raw = tab.requested;
        std::wstring escaped;
        // 连接 ID 只在当前 sidecar 会话内有效。
        if (raw.empty() || raw.starts_with(L"sftp://")) escaped = L".";
        else for (const wchar_t ch : raw) {
            if (ch == L'\\' || ch == L'"') escaped.push_back(L'\\');
            escaped.push_back(ch);
        }
        text += (i ? L", \"" : L"\"") + escaped + L"\"";
    }
    text += L"],\n  \"activeFileTab\": " + std::to_wstring(activeFile_) +
            L",\n  \"otherFileTab\": " + std::to_wstring(other) +
            L",\n  \"focusRight\": " + std::to_wstring(int(focusRight_)) +
            L",\n  \"splitRatio\": " + std::to_wstring(splitRatio_) + L"\n}\n";
    const std::string bytes = Utf8(text);
#ifdef _WIN32
    std::ofstream file(std::filesystem::path(layoutPath_), std::ios::binary | std::ios::trunc);
#else
    std::ofstream file(platform::PathBytes(layoutPath_), std::ios::binary | std::ios::trunc);
#endif
    if (file) file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

void Workbench::FillOpMenu(Menu& menu) {
    if (!settings_.animations) menu.SetTiming(0, 0);
    static const char* const ids[] = {"file.open", "file.copy", "file.cut", "file.paste", "file.undo", "", "file.rename",
                                      "file.delete", "recycle.empty", "", "folder.new", "folder.refresh", "folder.up", "folder.address",
                                      "folder.filter", "favorite.add", "recycle.open", "", "app.settings", "app.about", "file.selectAll",
                                      "", "view.split", "pane.focus", "pane.copy", "pane.move"};
    menu.SetCheckGlyph(iconFamily_.empty() ? 0 : 0xE73E);
    std::vector<std::string> picks;
    for (const char* id : ids) {
        if (!*id) {
            if (picks.empty() || picks.back().empty()) continue;
            menu.AddSeparator();
            picks.emplace_back();
            continue;
        }
        const auto* shown = ActiveView().MenuAction(id);
        if (!shown) continue;
        const auto& action = *shown;
        const size_t index = menu.AddItem(action.title, ShortcutLabel(action.key), iconFamily_.empty() ? 0 : action.glyph);
        menu.SetEnabledItem(index, action.enabled());
        if (action.danger) menu.SetDanger(index, true);
        picks.emplace_back(action.id);
    }
    menu.AddSeparator();
    picks.emplace_back();
    menu.AddToggle(ActiveView().Command("view.dark").title, dark_);
    picks.emplace_back("view.dark");
    menu.AddSeparator();
    picks.emplace_back();
    menu.AddItem(L"新建文件标签页", ShortcutLabel(shortcut::Ctrl | 'T'));
    picks.emplace_back("app.newFileTab");
    menu.AddItem(L"新建终端标签页", ShortcutLabel(shortcut::Ctrl | shortcut::Shift | 'T'));
    picks.emplace_back("app.newTermTab");
    menu.AddSeparator();
    picks.emplace_back();
    menu.AddItem(L"退出", ShortcutLabel(shortcut::Alt | VK_F4));
    picks.emplace_back("app.close");
    menu.SetOnPick([this, picks = std::move(picks)](size_t i) {
        if (i >= picks.size() || picks[i].empty()) return;
        if (picks[i] == "app.newFileTab") { NewFileTab(); return; }
        if (picks[i] == "app.newTermTab") { NewTerminalTab(); return; }
        ActiveView().Invoke(picks[i]);
    });
}

void Workbench::FillMoreMenu(Menu& menu) {
    if (!settings_.animations) menu.SetTiming(0, 0);
    menu.SetCheckGlyph(iconFamily_.empty() ? 0 : 0xE73E);
    std::vector<std::function<void()>> picks;
    auto addAction = [&](const char* id) {
        const auto* shown = ActiveView().MenuAction(id);
        if (!shown) return;
        const auto& action = *shown;
        const size_t index = menu.AddItem(action.title, ShortcutLabel(action.key), iconFamily_.empty() ? 0 : action.glyph);
        menu.SetEnabledItem(index, action.enabled());
        if (action.danger) menu.SetDanger(index, true);
        picks.push_back([this, id = action.id] { ActiveView().Invoke(id); });
    };
    auto addView = [&](const char* id, bool checked) {
        const auto& action = ActiveView().Command(id);
        const size_t index = menu.AddToggle(action.title, checked, iconFamily_.empty() ? 0 : action.glyph);
        menu.SetEnabledItem(index, action.enabled());
        picks.push_back([this, id = std::string(id)] { ActiveView().Invoke(id); });
    };

    addAction("folder.address");
    addAction("folder.filter");
    if (ActiveView().AtRecycleBin()) {
        addAction("recycle.restore");
        addAction("recycle.purge");
        addAction("recycle.empty");
    }
    menu.AddSeparator();
    picks.emplace_back();
    addView("view.details", ActiveView().View() == FileView::ViewMode::Details);
    addView("view.list", ActiveView().View() == FileView::ViewMode::List);
    addView("view.medium", ActiveView().View() == FileView::ViewMode::MediumIcons);
    addView("view.large", ActiveView().View() == FileView::ViewMode::LargeIcons);
    addView("view.split", Split());
    if (Split()) {
        addAction("pane.focus");
        addAction("pane.copy");
        addAction("pane.move");
    }
    menu.AddSeparator();
    picks.emplace_back();
    for (const char* id : {"sort.name", "sort.type", "sort.time", "sort.size"}) addAction(id);
    menu.AddSeparator();
    picks.emplace_back();
    addAction("favorite.add");
    addAction("recycle.open");
    addAction("github.clone");
    menu.AddItem(L"恢复所有面板");
    picks.push_back([this] { RestorePanels(); });
    menu.AddSeparator();
    picks.emplace_back();
    const auto panel = [&](const char* id, const wchar_t* title) {
        menu.AddToggle(title, PanelVisible(id));
        picks.push_back([this, id = std::string(id)] { TogglePanel(id); });
    };
    for (const auto& page : kToolPages) panel(page.id, page.title);
    panel("panel.tabs", L"标签");
    panel("panel.quick", L"快速访问");
    panel("panel.favorites", L"收藏夹");
    panel("panel.pc", L"此电脑");
    panel("panel.network", L"网络位置");
    panel("panel.terminal", L"终端");
    menu.AddSeparator();
    picks.emplace_back();
    const size_t palette = menu.AddItem(L"命令面板", ShortcutLabel(shortcut::Ctrl | shortcut::Shift | 'P'));
    picks.push_back([this] { OpenPalette(); });
    const size_t newFile = menu.AddItem(L"新建文件标签页", ShortcutLabel(shortcut::Ctrl | 'T'));
    picks.push_back([this] { NewFileTab(); });
    const size_t newTerm = menu.AddItem(L"新建终端标签页", ShortcutLabel(shortcut::Ctrl | shortcut::Shift | 'T'));
    picks.push_back([this] { NewTerminalTab(); });
    addAction("app.settings");
    addAction("app.about");
    (void)palette;
    (void)newFile;
    (void)newTerm;
    menu.SetOnPick([picks = std::move(picks)](size_t i) {
        if (i < picks.size() && picks[i]) picks[i]();
    });
}

void Workbench::UpdateTooltip(std::wstring key, Rect anchor, std::wstring text, int placement) {
    if (key.empty() || text.empty() || anchor.Empty()) {
        ClearTooltip();
        return;
    }
    if (key != tooltipKey_) {
        tooltipKey_ = std::move(key);
        tooltipText_ = std::move(text);
        tooltipWait_ = 0.f;
        tooltipVisible_ = false;
        layoutDirty_ = true;
    }
    tooltipAnchor_ = anchor;
    tooltipPlacement_ = placement;
}

void Workbench::ClearTooltip() {
    const bool changed = !tooltipKey_.empty() || tooltipVisible_;
    tooltipKey_.clear();
    tooltipText_.clear();
    tooltipAnchor_ = {};
    tooltipRect_ = {};
    tooltipWait_ = 0.f;
    tooltipVisible_ = false;
    if (changed) layoutDirty_ = true;
}

void Workbench::ClearKeyboardFocus() {
    if (keyboardFocus_) keyboardFocus_->SetStateBit(ControlState::Focused, false);
    keyboardFocus_ = nullptr;
}

void Workbench::FocusNextTopControl(bool reverse) {
    std::vector<Control*> candidates;
    for (auto* control : topButtons_)
        if (!control->Bounds().Empty() && control->AcceptsPointer()) candidates.push_back(control);
    if (allPanelsClosed_ && !restorePanelsButton_.Bounds().Empty() && restorePanelsButton_.AcceptsPointer())
        candidates.push_back(&restorePanelsButton_);
    if (candidates.empty()) return;
    int current = -1;
    for (int i = 0; i < static_cast<int>(candidates.size()); ++i)
        if (candidates[i] == keyboardFocus_) { current = i; break; }
    const int step = reverse ? -1 : 1;
    const int index = (current + step + static_cast<int>(candidates.size()) * 2) %
                      static_cast<int>(candidates.size());
    ClearKeyboardFocus();
    keyboardFocus_ = candidates[index];
    keyboardFocus_->SetStateBit(ControlState::Focused, true);
    auto text = TopTooltip(keyboardFocus_);
    UpdateTooltip(L"keyboard-control-" +
                      std::to_wstring(reinterpret_cast<uintptr_t>(keyboardFocus_)) + L"|" + text,
                  keyboardFocus_->Bounds(), std::move(text), 1);
    layoutDirty_ = true;
}

std::wstring Workbench::TopTooltip(const Control* target) const {
    if (target == &paletteButton_) return L"命令面板　" + ShortcutLabel(shortcut::Ctrl | shortcut::Shift | 'P');
    if (target == &moreButton_) return L"更多操作";
    if (target == &restorePanelsButton_) return L"恢复所有面板";
    const Action* action = nullptr;
    if (target == &btnSplit_) action = ActiveView().MenuAction("view.split");
    else if (target == &btnNew_) action = ActiveView().MenuAction("folder.new");
    else if (target == &btnRefresh_) action = ActiveView().MenuAction("folder.refresh");
    else if (target == &btnRename_) action = ActiveView().MenuAction("file.rename");
    else if (target == &btnDelete_) action = ActiveView().MenuAction("file.delete");
    return action ? std::wstring(action->title) + L"　" + ShortcutLabel(action->key) : L"";
}

void Workbench::Layout(Renderer& renderer) {
    const Rect client = renderer.ClientRect();
    if (!NeedsLayout() && !settingsOpen_ && !remoteOpen_ && !paletteOpen_ &&
        client.w == bounds_.w && client.h == bounds_.h && layoutScale_ == renderer.Scale()) return;
    layoutScale_ = renderer.Scale();
    SyncButtonWeight(theme_, renderer);
    if (iconFamily_.empty()) {
        if (renderer.HasFontFamily(L"Segoe Fluent Icons")) iconFamily_ = L"Segoe Fluent Icons";
        else if (renderer.HasFontFamily(L"Segoe MDL2 Assets")) iconFamily_ = L"Segoe MDL2 Assets";
    }
    bounds_ = client;
    layoutDirty_ = true;
    const float w = client.w, h = client.h;
    captionRect_ = {client.x, client.y, w, kCaptionH};
    auto arrange = [&](Control& control, Rect box) {
        control.Style();
        control.Measure({box.w, box.h}, &renderer);
        control.Arrange(box);
    };
    // 位移参与布局，让动画中的绘制、命中和输入法光标使用相同坐标。
    const float offset = std::round((1.f - enter_.Value()) * 10.f * renderer.Scale()) / renderer.Scale();
    if (settingsOpen_) {
        LayoutSettings(renderer, offset);
        layoutDirty_ = false;
        return;
    }
    const float topH = 40.f;
    const float maxSide = std::max(160.f, w * .42f);
    leftW_ = std::clamp(leftW_, 150.f, maxSide);
    rightW_ = std::clamp(rightW_, 170.f, maxSide);
    bottomH_ = std::clamp(bottomH_, 90.f, std::max(90.f, h - kCaptionH - topH - kTabBarH - kSideBand - 152.f));

    leftShown_ = false;
    for (const auto& page : kToolPages) leftShown_ |= PanelVisible(page.id);
    rightShown_ = PanelVisible("panel.tabs") || PanelVisible("panel.quick") || PanelVisible("panel.favorites") ||
                  PanelVisible("panel.pc") || PanelVisible("panel.network");
    bottomShown_ = PanelVisible("panel.terminal");
    if (Split()) {
        // 暂时收起侧栏以保留两个可操作的地址栏，不更改用户的面板偏好。
        const float available = w - 2 * 244.f - kSideBand;
        if (available < (leftShown_ ? leftW_ + kSideBand : 0) + rightW_ + kSideBand) rightShown_ = false;
        if (available < leftW_ + kSideBand) leftShown_ = false;
    }
    allPanelsClosed_ = !Split() && !leftShown_ && !rightShown_ && !bottomShown_;
    if (leftShown_ && rightShown_) {
        const float budget = std::max(320.f, w - 2 * kSideBand - 252.f);
        if (leftW_ + rightW_ > budget) {
            if (dragKind_ == 2) rightW_ = std::max(170.f, budget - leftW_);
            leftW_ = std::max(150.f, budget - rightW_);
            rightW_ = budget - leftW_;
        }
    }

    const float midBottom = client.y + h - (bottomShown_ ? bottomH_ + kSideBand : 0.f);
    topRect_ = {client.x, client.y + kCaptionH, w, topH};
    const float bodyTop = topRect_.B();
    const float bodyH = std::max(1.f, client.B() - bodyTop);
    const float frameX = client.x + (leftShown_ ? leftW_ + kSideBand : 0.f);
    const float rightEdge = client.x + w - (rightShown_ ? rightW_ + kSideBand : 0.f);
    const float centerW = std::max(1.f, rightEdge - frameX);
    leftRect_ = leftShown_ ? Rect{client.x, bodyTop, leftW_, bodyH} : Rect{};
    rightRect_ = rightShown_ ? Rect{client.x + w - rightW_, bodyTop, rightW_, bodyH} : Rect{};
    fileTabBarRect_ = {frameX, bodyTop, centerW, kTabBarH};
    viewFrame_ = {frameX, bodyTop + kTabBarH, centerW, std::max(1.f, midBottom - (bodyTop + kTabBarH))};
    paneRects_[0] = viewFrame_;
    paneRects_[1] = paneSplit_ = {};
    if (Split()) {
        const float space = std::max(2.f, centerW - kSideBand);
        const float minimum = std::min(244.f, space * .5f);
        const float left = std::clamp(std::round(space * splitRatio_), minimum, space - minimum);
        paneRects_[0].w = left;
        paneSplit_ = {frameX + left, viewFrame_.y, kSideBand, viewFrame_.h};
        paneRects_[1] = {paneSplit_.R(), viewFrame_.y, space - left, viewFrame_.h};
    }
    leftSplit_ = leftShown_ ? Rect{client.x + leftW_, bodyTop, kSideBand, bodyH} : Rect{};
    rightSplit_ = rightShown_ ? Rect{rightEdge, bodyTop, kSideBand, bodyH} : Rect{};
    bottomSplit_ = bottomShown_ ? Rect{frameX, viewFrame_.B(), centerW, kSideBand} : Rect{};
    bottomRect_ = bottomShown_ ? Rect{frameX, viewFrame_.B() + kSideBand, centerW, bottomH_} : Rect{};
    if (bottomShown_) {
        termTabBarRect_ = {frameX, bottomRect_.y, std::max(0.f, centerW - 36.f), kTabBarH};
        terminalRect_ = {frameX + 4, termTabBarRect_.B(), std::max(0.f, centerW - 8.f),
                         std::max(0.f, bottomRect_.h - kTabBarH - 4.f)};
        ActiveTerm().SetRect(terminalRect_);
    } else {
        termTabBarRect_ = {};
        terminalRect_ = {};
        termIndicator_ = {};
        ActiveTerm().SetRect({});
    }
    if (hotTab_.part != TabHit::None && ComputeTabs(hotTab_.terminal).Hit(mouse_) != hotTab_) {
        hotTab_ = {};
        ClearTooltip();
    }

    float x = client.x + 276;
    const bool showActions = w >= 1040;
    const bool showIcons = w >= 1140 && !iconFamily_.empty();
    auto quick = [&](Button& button, const char* id, float width) {
        const auto* command = ActiveView().MenuAction(id);
        if (!command) {
            arrange(button, {});
            return;
        }
        button.SetText(command->title);
        button.SetStateBit(ControlState::Disabled, !command->enabled());
        button.SetGlyph(showIcons ? command->glyph : 0);
        if (showIcons) width += 24;
        arrange(button, showActions ? Rect{x, topRect_.y + 5, width, 30} : Rect{});
        if (showActions) x += width + 2;
    };
    quick(btnNew_, "folder.new", 94);
    quick(btnRefresh_, "folder.refresh", 56);
    quick(btnRename_, "file.rename", 68);
    quick(btnDelete_, "file.delete", ActiveView().AtRecycleBin() ? 86.f : 56.f);
    const bool showMore = w < 1040;
    const float right = client.R() - 8.f;
    const float moreWidth = showMore ? (w < 620.f ? 92.f : 104.f) : 0.f;
    const float moreX = right - moreWidth;
    const float splitX = moreX - (showMore ? 100.f : 248.f);
    btnSplit_.SetVariant(Split() ? "primary" : "secondary");
    btnSplit_.SetGlyph(iconFamily_.empty() ? 0 : ActiveView().Command("view.split").glyph);
    arrange(btnSplit_, {splitX, topRect_.y + 5, 92, 30});
    const float paletteRight = splitX - 8;
    const float paletteAvailable = paletteRight - x;
    const bool showPalette = paletteAvailable >= 160.f;
    const float paletteWidth = showPalette ? std::min(300.f, paletteAvailable - 8.f) : 0.f;
    paletteButton_.SetGlyph(iconFamily_.empty() ? 0 : 0xE721);
    paletteButton_.SetText(paletteWidth >= 218 ? L"命令面板      Ctrl+Shift+P" : L"命令面板");
    arrange(paletteButton_, showPalette ? Rect{x + (paletteAvailable - paletteWidth) / 2, topRect_.y + 5,
                                               paletteWidth, 30} : Rect{});
    arrange(moreButton_, showMore ? Rect{moreX, topRect_.y + 5, moreWidth, 30} : Rect{});
    arrange(restorePanelsButton_, allPanelsClosed_ ?
        Rect{viewFrame_.CX() - 70.f, viewFrame_.CY() - 18.f, 140.f, 36.f} : Rect{});

    if (paletteOpen_) {
        const float pw = std::min(520.f, std::max(240.f, w - 80.f));
        const int shown = std::clamp(static_cast<int>(paletteItems_.size()), 1, kPaletteRows);
        const float ph = 54.f + shown * kPaletteRowH + 28.f;
        paletteRect_ = {client.x + (w - pw) * .5f, client.y + 84.f - offset, pw, ph};
        paletteInputRect_ = {paletteRect_.x + 10, paletteRect_.y + 10, pw - 20, 36};
        arrange(paletteInput_, paletteInputRect_);
    }
    if (remoteOpen_) {
        const float pw = std::min(githubDialog_ ? 536.f : 420.f, std::max(240.f, w - 80.f));
        const float height = githubDialog_ ? 274.f : 178.f;
        remoteDialogRect_ = {client.x + (w - pw) * .5f, client.y +
            (githubDialog_ ? (h - height) * .42f : 110.f) + offset, pw, height};
        remoteTargetRect_ = {remoteDialogRect_.x + 16, remoteDialogRect_.y + 46, pw - 32, 34};
        remotePasswordRect_ = {remoteDialogRect_.x + 16, remoteDialogRect_.y + 92, pw - 32, 34};
        if (githubDialog_) {
            const auto r = remoteDialogRect_;
            remoteTargetRect_ = showingClone_ ? Rect{} : Rect{r.x + 22, r.y + 56, pw - 44, 36};
            githubPick_.SetStateBit(ControlState::Disabled, !pickDirectory_);
            githubBrowse_.SetVariant(cloneDialog_ ? "secondary" : "primary");
            githubClone_.SetVariant(cloneDialog_ || showingClone_ ? "primary" : "secondary");
            githubClone_.SetText(!showingClone_ ? L"一键克隆" : cloning_ ? L"取消克隆" :
                                 cloneUpdate_.path.empty() ? L"重试" : L"打开文件夹");
            githubClone_.SetStateBit(ControlState::Disabled, !startClone_ || (cloning_ && !showingClone_));
            githubClose_.SetText(showingClone_ && cloning_ ? L"后台运行" : L"关闭");
            const float by = r.B() - 54;
            arrange(githubPick_, showingClone_ ? Rect{} : Rect{r.R() - 122, r.y + 110, 100, 32});
            arrange(githubBrowse_, showingClone_ ? Rect{} : Rect{r.R() - (cloneDialog_ ? 238 : 124), by, 102, 34});
            arrange(githubClone_, {r.R() - (cloneDialog_ || showingClone_ ? 124 : 238), by, 102, 34});
            arrange(githubClose_, {r.x + 22, by, 88, 34});
        }
        arrange(remoteTarget_, remoteTargetRect_);
        arrange(remotePassword_, githubDialog_ ? Rect{} : remotePasswordRect_);
    }
    const auto toolbar = showMore ? topRect_.WithWidth(268) : topRect_;
    ActiveView().SetFrame(paneRects_[focusRight_], toolbar);
    if (otherFile_) otherFile_->view->SetFrame(paneRects_[!focusRight_], toolbar);
    BuildPanels();
    layoutDirty_ = false;
}

void Workbench::BuildPanels() {
    rows_.clear();
    remoteRetryRect_ = {};
    leftScroll_.Arrange(leftShown_ ? leftRect_.Deflate({0, kPageTitleH, 0, kPageTabH}) : Rect{});
    rightScroll_.Arrange(rightRect_);
    ScrollView* side = &leftScroll_;
    float y = leftScroll_.Bounds().y + 6;
    auto add = [&](PanelRow::Type type, std::wstring text, unsigned glyph = 0, float height = kRowH) -> PanelRow& {
        auto& row = rows_.emplace_back();
        const auto box = side->Bounds();
        row.scroll = side;
        row.type = type;
        row.text = std::move(text);
        row.glyph = glyph;
        row.rect = {box.x + kPanelInset, y, box.w - 2 * kPanelInset, height};
        y += row.rect.h;
        return row;
    };
    auto section = [&](const char* id, const wchar_t* title, size_t count = 0) {
        if (y > side->Bounds().y + kPanelInset) y += kSectionGap;
        auto& row = add(PanelRow::Header, title, 0, kSectionH);
        row.id = id;
        if (count) row.trailing = std::to_wstring(count);
        row.collapsed = collapsed_.contains(id) && collapsed_.at(id);
        return !row.collapsed;
    };
    auto command = [&](const char* id) {
        const auto* action = ActiveView().MenuAction(id);
        if (!action) return;
        auto& row = add(PanelRow::Action, action->title, action->glyph);
        row.id = action->id;
        row.trailing = ShortcutLabel(action->key);
        row.enabled = action->enabled();
        row.strong = action->id == "recycle.open" && ActiveView().AtRecycleBin();
    };
    auto connections = [&](bool network) {
        auto& create = add(PanelRow::RemoteNew, network ? L"添加网络位置" : L"新建 SFTP 连接", 0xE710);
        create.enabled = static_cast<bool>(remoteConnect_);
        for (const auto& conn : remoteConns_) {
            auto& row = add(PanelRow::RemoteConn, conn.host.empty() ? conn.target : conn.host,
                            0xE968, conn.host.empty() ? kRowH : 44.f);
            row.index = static_cast<int>(conn.id);
            row.path = L"sftp://" + std::to_wstring(conn.id) + L"/";
            row.strong = lastPath_.starts_with(row.path);
            if (!conn.host.empty()) {
                row.trailing = conn.user + L"  ·  " + std::to_wstring(conn.port);
                row.detail = conn.target.empty() ? conn.user + L"@" + conn.host + L":" + std::to_wstring(conn.port) : conn.target;
            }
        }
    };

    if (leftShown_) {
        std::array<const ToolPage*, std::size(kToolPages)> pages{};
        size_t pageCount = 0;
        for (const auto& page : kToolPages)
            if (PanelVisible(page.id)) pages[pageCount++] = &page;
        const auto* active = pages.front();
        for (size_t i = 0; i < pageCount; ++i) if (pages[i]->id == leftPage_) active = pages[i];
        const bool switched = displayedPage_ != active->id;
        if (switched) {
            if (!displayedPage_.empty()) pageOffsets_[displayedPage_] = leftScroll_.Offset();
            displayedPage_ = active->id;
        }
        auto& title = rows_.emplace_back();
        title.type = PanelRow::PageTitle;
        title.id = active->id;
        title.text = active->title;
        title.rect = leftRect_.WithHeight(kPageTitleH);
        const auto count = displayedPage_ == "panel.remote" ? remoteConns_.size() :
                           displayedPage_ == "panel.github" ? githubRecent_.size() :
                           displayedPage_ == "panel.git" ? git_.changeCount :
                           displayedPage_ == "panel.git.commits" ? git_.commits.size() : 0;
        if (count) title.text += L"  (" + std::to_wstring(count) + L")";
        const float width = leftRect_.w / pageCount;
        for (size_t i = 0; i < pageCount; ++i) {
            auto& tab = rows_.emplace_back();
            tab.type = PanelRow::PageTab;
            tab.id = pages[i]->id;
            tab.text = pages[i]->title;
            tab.trailing = pages[i]->compact;
            tab.strong = pages[i] == active;
            tab.rect = {leftRect_.x + width * i, leftRect_.B() - kPageTabH, width, kPageTabH};
        }
        if (displayedPage_ == "panel.toolbox") {
            static const char* const ids[] = {"folder.new", "folder.refresh", "file.rename", "file.delete",
                                              "file.selectAll", "folder.filter", "folder.address", "pane.copy", "pane.move"};
            for (const char* id : ids) {
                if (!Split() && std::string_view(id).starts_with("pane.")) continue;
                command(id);
            }
        }
        if (displayedPage_ == "panel.remote") {
            connections(false);
            if (!remotePending_.empty()) add(PanelRow::Info, L"正在连接 " + remotePending_ + L"…", 0xE823);
            if (!remoteNotice_.empty()) add(PanelRow::Info, remoteNotice_, 0xE946);
            if (!remoteFailureTarget_.empty()) {
                auto& row = add(PanelRow::RemoteRetry, remoteFailureTarget_, 0xE7BA, 44.f);
                row.trailing = remoteFailureReason_.empty() ? L"连接失败" : remoteFailureReason_;
                row.detail = row.text + L"  连接失败：" + row.trailing;
            }
        }
        if (displayedPage_ == "panel.github") {
            command("github.open");
            command("github.clone");
            if (!cloneUpdate_.message.empty()) {
                auto& row = add(PanelRow::CloneStatus, cloning_ ? L"查看克隆进度" :
                    cloneUpdate_.path.empty() || cloneUpdate_.unverified ? L"查看克隆结果" : L"打开本地仓库", 0xE896, 44.f);
                row.trailing = cloneUpdate_.unverified && !cloning_ ? L"未与 GitHub 核对提交" : cloneUpdate_.message;
                row.detail = cloneTarget_ + L"\n" + cloneUpdate_.message;
                if (!cloneUpdate_.measurements.empty()) row.detail += L"\n" + cloneUpdate_.measurements;
                if (!cloneUpdate_.path.empty()) row.detail += L"\n" + cloneUpdate_.path;
            }
            if (Split() && ActiveView().ActionEnabled("pane.copy") && IsGitHubPath(lastPath_)) command("pane.copy");
            if (githubRecent_.empty()) {
                add(PanelRow::Info, L"输入 owner/repo 或粘贴 GitHub 链接", 0xE946);
            } else {
                for (const auto& path : githubRecent_) {
                    GitHubLocation location;
                    if (!ParseGitHubPath(path, location)) continue;
                    auto& row = add(PanelRow::GitHubRepo, location.owner + L"/" + location.repo, 0xE8B5, 44.f);
                    row.path = path;
                    row.trailing = location.ref.empty() ? L"默认分支" : location.ref.substr(0, 8);
                    row.detail = row.text + L"  " + location.ref;
                    row.strong = lastPath_ == path || lastPath_.starts_with(path + L"/");
                }
            }
        }
        if (displayedPage_ == "panel.git" || displayedPage_ == "panel.git.commits") {
            if (git_.root.empty()) {
                add(PanelRow::Info, git_.loading ? L"正在检查 Git…" : L"此目录非Git目录");
            } else if (displayedPage_ == "panel.git") {
                add(PanelRow::Branch, git_.branch.empty() ? L"(detached)" : git_.branch);
                for (const auto& [code, change] : git_.changes) {
                    auto path = change;
                    if (const auto arrow = path.find(L" -> "); arrow != std::wstring::npos)
                        path.erase(0, arrow + 4);
                    auto& row = add(PanelRow::Change, LeafName(path), 0, 26);
                    row.detail = change;
                    row.trailing = code;
                    if (settings_.gitDecorations) row.git = GitStatusFromCode(code);
                }
                if (git_.changeCount > git_.changes.size())
                    add(PanelRow::Info, L"另有 " + std::to_wstring(git_.changeCount - git_.changes.size()) + L" 项更改", 0xE712);
                if (git_.changes.empty()) add(PanelRow::Info, L"工作区干净", 0xE73E);
            } else {
                for (size_t i = 0; i < git_.commits.size(); ++i) {
                    const auto& commit = git_.commits[i];
                    const auto space = commit.find(L' ');
                    auto& row = add(PanelRow::Commit, space == std::wstring::npos ? commit : commit.substr(space + 1), 0, 42);
                    row.index = static_cast<int>(i);
                    if (space != std::wstring::npos) row.trailing = commit.substr(0, space);
                    row.detail = commit;
                }
                if (git_.commits.empty()) add(PanelRow::Info, L"暂无提交");
            }
        }
        leftScroll_.SetContentHeight(y - leftScroll_.Bounds().y + 6);
        if (switched) leftScroll_.ScrollTo(pageOffsets_[displayedPage_]);
        for (const auto& row : rows_)
            if (row.type == PanelRow::RemoteRetry) remoteRetryRect_ = row.VisibleRect();
    }

    if (rightShown_) {
        side = &rightScroll_;
        y = rightRect_.y + kPanelInset;
        auto place = [&](const std::wstring& path, const std::wstring& name, unsigned glyph) -> PanelRow& {
            auto& row = add(PanelRow::Path, name, glyph);
            row.path = path;
            row.git = GitStatusForPath(path);
            return row;
        };
        if (PanelVisible("panel.tabs") && section("panel.tabs", L"标签", tagged_.size())) {
            if (tagged_.empty()) add(PanelRow::Info, L"右键文件夹添加标签", 0xE8EC);
            const auto current = PathCompareKey(lastPath_);
            for (const auto& folder : tagged_) {
                auto& row = add(PanelRow::Tagged, FolderTabTitle(folder.path), 0xE8EC, 40.f);
                row.path = folder.path;
                row.trailing = folder.labels;
                row.strong = PathCompareKey(row.path) == current;
            }
        }
        if (PanelVisible("panel.quick") && section("panel.quick", L"快速访问")) {
            for (const auto& folder : quick_) place(folder.path, folder.name, folder.glyph);
            command("recycle.open");
        }
        if (PanelVisible("panel.favorites") && section("panel.favorites", L"收藏夹", favorites_.size())) {
            const auto key = PathCompareKey(lastPath_);
            if (std::none_of(favorites_.begin(), favorites_.end(), [&](const auto& path) { return PathCompareKey(path) == key; }))
                command("favorite.add");
            for (int i = 0; i < static_cast<int>(favorites_.size()); ++i) {
                auto& row = place(favorites_[i], FolderTabTitle(favorites_[i]), 0xE735);
                row.type = PanelRow::Favorite;
                row.index = i;
                if (ActiveView().Current() && ActiveView().Current()->error && PathCompareKey(row.path) == key)
                    row.text += L"（路径不可用）";
            }
        }
        if (PanelVisible("panel.pc") && section("panel.pc", L"此电脑", drives_ ? drives_->rows.size() : 0)) {
            if (!drives_) add(PanelRow::Info, L"正在读取磁盘…", 0xE823);
            else if (drives_->rows.empty()) add(PanelRow::Info, drives_->error ? L"无法读取磁盘" : L"暂无驱动器", 0xE946);
            else for (const auto& entry : drives_->rows) {
                const auto& drive = drives_->drives.at(entry->name);
                auto& row = add(PanelRow::Drive, drive.title, drive.state == DriveInfo::State::Network ? 0xE968 : 0xEDA2,
                                entry->size ? kDriveRowH : kRowH);
                row.path = entry->name;
                row.used = DriveUsage(drive, entry->size);
                row.detail = DriveSpace(drive, entry->size);
                if (entry->size) row.trailing = SizeLabel(drive.freeBytes) + L" 可用";
            }
        }
        if (PanelVisible("panel.network") && section("panel.network", L"网络位置", remoteConns_.size())) connections(true);
        rightScroll_.SetContentHeight(y - rightRect_.y + kPanelInset);
    }

    if (bottomShown_) {
        auto& row = rows_.emplace_back();
        row.type = PanelRow::Close;
        row.id = "panel.terminal";
        row.rect = {bottomRect_.R() - 32, termTabBarRect_.CY() + kTabInset * .5f - 11, 22, 22};
    }
}

xgui::Control* Workbench::HitControl(xgui::Point point) {
    if (settingsOpen_) {
        for (auto* control : settingsControls_)
            if (control->Bounds().Contains(point) && control->AcceptsPointer()) return control;
        return nullptr;
    }
    if (remoteOpen_) {
        if (githubDialog_) {
            for (auto* button : githubButtons_)
                if (!button->Bounds().Empty() && button->Bounds().Contains(point) && button->AcceptsPointer())
                    return button;
        }
        if (remoteTargetRect_.Contains(point)) return &remoteTarget_;
        if (!githubDialog_ && remotePasswordRect_.Contains(point)) return &remotePassword_;
        return nullptr;
    }
    if (paletteOpen_) return paletteInputRect_.Contains(point) ? &paletteInput_ : nullptr;
    for (auto* control : topButtons_)
        if (control->Bounds().Contains(point) && control->AcceptsPointer()) return control;
    if (allPanelsClosed_ && restorePanelsButton_.Bounds().Contains(point) &&
        restorePanelsButton_.AcceptsPointer())
        return &restorePanelsButton_;
    if (leftScroll_.Bounds().Contains(point)) return &leftScroll_;
    if (rightRect_.Contains(point)) return &rightScroll_;
    if (OtherAt(point)) return otherFile_->view->HitTest(point);
    if (viewFrame_.Contains(point) || topRect_.Contains(point)) return ActiveView().HitTest(point);
    return nullptr;
}

std::wstring Workbench::PanelRow::Key() const {
    return std::to_wstring(type) + L"|" + Wide(id) + L"|" + path + L"|" +
           std::to_wstring(index) + L"|" + std::to_wstring(static_cast<int>(rect.x)) + L"|" +
           std::to_wstring(static_cast<int>(rect.y));
}

void Workbench::ClearControlHover() {
    if (!hoverCtl_) return;
    hoverCtl_->SetStateBit(ControlState::Hovered, false);
    hoverCtl_->OnPointerLeave();
    hoverCtl_ = nullptr;
    layoutDirty_ = true;
}

Rect Workbench::PanelRow::Bounds() const {
    Rect r = rect;
    if (scroll) {
        r.y -= std::round(scroll->Offset());
        if (scroll->MaxOffset() > 0) r.w -= 6;
    }
    return r;
}

Rect Workbench::PanelRow::VisibleRect() const {
    return scroll ? Bounds().Intersect(scroll->Bounds()) : rect;
}

Rect Workbench::PanelRow::CloseRect() const {
    if (type == Close) return rect;
    if (type == PageTitle) return {rect.R() - 32, rect.CY() - 12, 24, 24};
    if (type != Header && type != Favorite && type != RemoteConn) return {};
    const auto r = Bounds();
    return {r.R() - 26, r.CY() - 12, 24, 24};
}

void Workbench::SetPanelHover(const PanelRow* row, int split) {
    auto key = row ? row->Key() : std::wstring{};
    if (key != hotKey_) {
        panelHover_.Change(hotKey_, key, settings_.animations);
        hotKey_ = std::move(key);
        const auto next = row ? row->VisibleRect() : Rect{};
        panelHoverDamage_ = hotRowRect_.Union(next);
        hotRowRect_ = next;
        layoutDirty_ = true;
    }
    if (split != hotSplit_) {
        hotSplit_ = split;
        layoutDirty_ = true;
    }
}

const Workbench::PanelRow* Workbench::HitRow(xgui::Point point) const {
    for (const auto& row : rows_)
        if (row.VisibleRect().Contains(point)) return &row;
    return nullptr;
}

int Workbench::HitSplitter(xgui::Point point) const {
    if (leftSplit_.Contains(point)) return 1;
    if (rightSplit_.Contains(point)) return 2;
    if (bottomSplit_.Contains(point)) return 3;
    if (paneSplit_.Contains(point)) return 4;
    return 0;
}

void Workbench::ActivateRow(const PanelRow& row, bool close) {
    switch (row.type) {
    case PanelRow::PageTab:
        if (leftPage_ != row.id) {
            leftPage_ = row.id;
            SaveLayout();
        }
        break;
    case PanelRow::PageTitle:
        if (close) TogglePanel(row.id);
        break;
    case PanelRow::Header:
        if (close) TogglePanel(row.id);
        else {
            collapsed_[row.id] = !row.collapsed;
            SaveLayout();
        }
        break;
    case PanelRow::Action:
        ActiveView().Invoke(row.id);
        layoutDirty_ = true;
        break;
    case PanelRow::Path:
    case PanelRow::Tagged:
    case PanelRow::Drive:
        ActiveView().OpenFolder(row.path);
        break;
    case PanelRow::Favorite:
        if (close) RemoveFavorite(row.index);
        else ActiveView().OpenFolder(row.path);
        break;
    case PanelRow::RemoteNew:
        OpenRemoteDialog();
        break;
    case PanelRow::RemoteRetry:
        OpenRemoteDialog(remoteFailureTarget_);
        break;
    case PanelRow::RemoteConn:
        if (close) {
            if (remoteDisconnect_) remoteDisconnect_(static_cast<uint32_t>(row.index));
        } else {
            ActiveView().OpenFolder(row.path);
        }
        break;
    case PanelRow::GitHubRepo:
        ActiveView().OpenFolder(row.path);
        break;
    case PanelRow::CloneStatus:
        if (cloneUpdate_.path.empty() || cloneUpdate_.unverified) ShowCloneStatus();
        else NewFileTab(cloneUpdate_.path);
        break;
    case PanelRow::Close:
        TogglePanel(row.id);
        break;
    default:
        break;
    }
}

bool Workbench::AddFavoriteCurrent() {
    if (lastPath_.empty() || IsVirtualFolder(lastPath_)) return false;
    const std::wstring key = PathCompareKey(lastPath_);
    if (std::any_of(favorites_.begin(), favorites_.end(),
                    [&](const std::wstring& path) { return PathCompareKey(path) == key; }))
        return false;
    favorites_.push_back(lastPath_);
    if (favorites_.size() > kMaxFavorites) favorites_.erase(favorites_.begin());
    SaveLayout();
    layoutDirty_ = true;
    return true;
}

void Workbench::RemoveFavorite(int index) {
    if (index < 0 || index >= static_cast<int>(favorites_.size())) return;
    favorites_.erase(favorites_.begin() + index);
    SaveLayout();
    layoutDirty_ = true;
}

void Workbench::SetRemoteConnections(std::vector<RemoteConnection> connections) {
    remoteConns_ = std::move(connections);
    if (!remotePending_.empty()) {
        const bool arrived = std::any_of(remoteConns_.begin(), remoteConns_.end(),
                                         [this](const RemoteConnection& c) { return c.target == remotePending_; });
        if (arrived) remotePending_.clear();
    }
    if (!remoteFailureTarget_.empty()) {
        const bool arrived = std::any_of(remoteConns_.begin(), remoteConns_.end(),
                                         [this](const RemoteConnection& c) { return c.target == remoteFailureTarget_; });
        if (arrived) {
            remoteFailureTarget_.clear();
            remoteFailureReason_.clear();
        }
    }
    layoutDirty_ = true;
}

void Workbench::SetRemoteNotice(std::wstring text) {
    remoteNotice_ = std::move(text);
    remotePending_.clear();
    remoteFailureTarget_.clear();
    remoteFailureReason_.clear();
    layoutDirty_ = true;
}

void Workbench::SetRemoteFailure(std::wstring target, std::wstring error) {
    remoteFailureTarget_ = std::move(target);
    remoteFailureReason_ = std::move(error);
    remoteNotice_.clear();
    remotePending_.clear();
    layoutDirty_ = true;
}

void Workbench::SetGitHubDownloadResult(const GitHubDownloadResult& result) {
    const auto status = result.complete ? L"已下载到 " + result.destination : result.error;
#ifdef _WIN32
    const auto target = PathCompareKey(std::filesystem::path(result.destination).parent_path().wstring());
#else
    const auto target = PathCompareKey(platform::ParentPath(result.destination));
#endif
    for (const auto& tab : fileTabs_) {
        if (tab->view->FinishGitHubDownload(result.ticket, status)) layoutDirty_ = true;
        if (result.complete && PathCompareKey(tab->requested) == target) {
            if (tab.get() != otherFile_ && tab != fileTabs_[activeFile_]) tab->refreshOnActivate = true;
            else if (const auto& cur = tab->view->Current(); cur && !cur->watching && cur->path == tab->requested)
                tab->view->Invoke("folder.refresh");
        }
    }
}

void Workbench::BeginTransition() {
    ClearTooltip();
    SetPanelHover(nullptr);
    hotTab_ = {};
    enter_.Jump(0.f);
    enter_.Set(1.f, settings_.animations ? .18f : 0.f, curves::decelerateMin);
    layoutDirty_ = true;
}

void Workbench::SetCloneHooks(std::function<std::wstring()> pick, std::function<void(CloneRequest)> start,
                              std::function<void()> cancel) {
    pickDirectory_ = std::move(pick);
    startClone_ = std::move(start);
    cancelClone_ = std::move(cancel);
}

std::wstring Workbench::CloneDirectory() const {
    return settings_.cloneDirectory.empty() ? DefaultCloneDirectory() : settings_.cloneDirectory;
}

void Workbench::PickCloneFolder(bool save) {
    if (!pickDirectory_ || pickingFolder_) return;
    pickingFolder_ = true;
    auto path = pickDirectory_();
    pickingFolder_ = false;
    if (!path.empty()) {
        if (save) {
            settings_.cloneDirectory = std::move(path);
            SaveSettings();
        } else {
            cloneDirectory_ = std::move(path);
            remoteError_.clear();
        }
    }
    layoutDirty_ = true;
}

void Workbench::ShowCloneStatus() {
    OpenRemoteDialog(cloneTarget_, RemoteProvider::Clone);
    cloneDirectory_ = cloneParent_;
    showingClone_ = cloning_ || !cloneUpdate_.path.empty();
    if (showingClone_) remoteTarget_.SetStateBit(ControlState::Focused, false);
    else remoteError_ = cloneUpdate_.message;
}

void Workbench::StartClone() {
    if (!startClone_) return;
    if (cloning_) {
        if (showingClone_ && cancelClone_) {
            cancelClone_();
            cloneUpdate_.message = L"正在取消克隆…";
        }
    } else if (showingClone_ && !cloneUpdate_.path.empty()) {
        CloseRemoteDialog();
        NewFileTab(cloneUpdate_.path);
    } else {
        const auto repo = CloneRepositoryName(remoteTarget_.Text());
        if (repo.empty()) remoteError_ = L"请输入 owner/repo 或有效的 GitHub 公开仓库链接";
        else if (cloneDirectory_.empty()) remoteError_ = L"请选择克隆目录";
        else {
            cloneTarget_ = repo;
            cloneParent_ = cloneDirectory_;
            cloneUpdate_ = {L"正在准备克隆…"};
            cloning_ = showingClone_ = cloneDialog_ = true;
            ClearKeyboardFocus();
            remoteTarget_.SetStateBit(ControlState::Focused, false);
            if (PanelVisible("panel.github")) leftPage_ = "panel.github";
            startClone_({repo, cloneDirectory_, settings_.mirrors});
        }
    }
    layoutDirty_ = true;
}

void Workbench::SetCloneUpdate(CloneUpdate update) {
    if (!cloning_) return;
    cloneUpdate_ = std::move(update);
    cloning_ = !cloneUpdate_.finished;
    if (!cloning_ && showingClone_) {
        ClearKeyboardFocus();
        if (cloneUpdate_.path.empty()) {
            showingClone_ = false;
            remoteError_ = cloneUpdate_.message;
            FocusRemoteInput(0);
        }
    }
    layoutDirty_ = true;
}

void Workbench::OpenRemoteDialog(std::wstring target, RemoteProvider provider) {
    if (remoteOpen_) return;
    if (paletteOpen_) ClosePalette();
    if (settingsOpen_) CloseSettings();
    remoteOpen_ = true;
    ClearKeyboardFocus();
    ClearControlHover();
    githubDialog_ = provider != RemoteProvider::Sftp;
    cloneDialog_ = provider == RemoteProvider::Clone;
    if (githubDialog_) cloneDirectory_ = CloneDirectory();
    BeginTransition();
    remoteError_.clear();
    remoteTarget_.SetPlaceholder(githubDialog_ ? L"owner/repo 或 GitHub 链接" : L"user@host[:port]");
    remoteTarget_.SetText(std::move(target));
    remotePassword_.SetText(L"");
    FocusRemoteInput(0);
}

void Workbench::CloseRemoteDialog() {
    if (!remoteOpen_) return;
    ClearKeyboardFocus();
    ClearControlHover();
    remoteOpen_ = false;
    remoteTarget_.SetStateBit(ControlState::Focused, false);
    remotePassword_.SetStateBit(ControlState::Focused, false);
    remoteTarget_.SetText(L"");
    remotePassword_.SetText(L"");
    githubDialog_ = cloneDialog_ = showingClone_ = false;
    for (auto* button : githubButtons_) button->Arrange({});
    remoteTarget_.SetPlaceholder(L"user@host[:port]");
    remoteError_.clear();
    layoutDirty_ = true;
}

void Workbench::FocusRemoteInput(int index) {
    ClearKeyboardFocus();
    remoteFocus_ = index ? 1 : 0;
    remoteTarget_.SetStateBit(ControlState::Focused, remoteFocus_ == 0);
    remotePassword_.SetStateBit(ControlState::Focused, remoteFocus_ == 1);
    remoteTarget_.Invalidate();
    remotePassword_.Invalidate();
    layoutDirty_ = true;
}

void Workbench::SubmitRemoteDialog() {
    const std::wstring target = Trim(remoteTarget_.Text());
    if (githubDialog_) {
        const auto parsed = ParseGitHubInput(target);
        if (!parsed) {
            remoteError_ = L"格式应为 owner/repo 或 https://github.com/owner/repo";
            layoutDirty_ = true;
            return;
        }
        if (PanelVisible("panel.github")) leftPage_ = "panel.github";
        CloseRemoteDialog();
        termFocused_ = false;
        ActiveTerm().SetFocused(false);
        ActiveView().OpenFolder(*parsed);
        return;
    }
    const auto at = target.rfind(L'@');
    if (at == std::wstring::npos || at == 0 || at + 1 >= target.size()) {
        remoteError_ = L"格式应为 user@host[:port]";
        layoutDirty_ = true;
        return;
    }
    const std::wstring user = target.substr(0, at);
    std::wstring hostPort = target.substr(at + 1);
    int port = 22;
    const auto colon = hostPort.rfind(L':');
    if (colon != std::wstring::npos) {
        const std::wstring portText = hostPort.substr(colon + 1);
        wchar_t* end = nullptr;
        const long value = std::wcstol(portText.c_str(), &end, 10);
        if (portText.empty() || !end || *end != L'\0' || value <= 0 || value > 65535) {
            remoteError_ = L"端口应为 1–65535";
            layoutDirty_ = true;
            return;
        }
        port = static_cast<int>(value);
        hostPort = hostPort.substr(0, colon);
    }
    if (hostPort.empty()) {
        remoteError_ = L"格式应为 user@host[:port]";
        layoutDirty_ = true;
        return;
    }
    if (!remoteConnect_) {
        remoteError_ = L"远程连接尚未配置";
        layoutDirty_ = true;
        return;
    }
    const std::wstring password = remotePassword_.Text();
    remotePending_ = target;
    if (PanelVisible("panel.remote")) leftPage_ = "panel.remote";
    remoteNotice_.clear();
    remoteFailureTarget_.clear();
    remoteFailureReason_.clear();
    CloseRemoteDialog();
    remoteConnect_(hostPort, port, user, password);
}

void Workbench::EditTags(std::wstring path) {
    ClearTooltip();
    ActiveView().Blur();
    OpenPalette();
    tagTarget_ = std::move(path);
    paletteItems_.clear();
    paletteInput_.SetPlaceholder(L"输入标签，例如 review, done");
    const auto key = PathCompareKey(tagTarget_);
    for (const auto& folder : tagged_) {
        if (PathCompareKey(folder.path) == key) {
            paletteInput_.SetText(folder.labels);
            break;
        }
    }
}

void Workbench::FocusGitHubControl(bool reverse) {
    std::vector<Control*> controls;
    if (!showingClone_) controls.push_back(&remoteTarget_);
    for (auto* button : githubButtons_)
        if (!button->Bounds().Empty() && button->AcceptsPointer()) controls.push_back(button);
    if (controls.empty()) return;
    auto it = std::find(controls.begin(), controls.end(), keyboardFocus_ ? keyboardFocus_ : &remoteTarget_);
    if (it == controls.end()) it = reverse ? controls.begin() : controls.end() - 1;
    const auto next = (it - controls.begin() + (reverse ? controls.size() - 1 : 1)) % controls.size();
    ClearKeyboardFocus();
    if (controls[next] == &remoteTarget_) FocusRemoteInput(0);
    else {
        remoteTarget_.SetStateBit(ControlState::Focused, false);
        keyboardFocus_ = controls[next];
        keyboardFocus_->SetFocusVisible(true);
        keyboardFocus_->SetStateBit(ControlState::Focused, true);
    }
    layoutDirty_ = true;
}

void Workbench::SaveTags() {
    if (tagSave_.valid()) return;
    const auto& input = paletteInput_.Text();
    std::vector<std::wstring> seen;
    std::wstring labels;
    for (size_t start = 0; start < input.size();) {
        const auto end = input.find_first_of(L",，\t\r\n", start);
        const auto label = Trim(input.substr(start, end - start));
        if (!label.empty() && std::find(seen.begin(), seen.end(), label) == seen.end()) {
            seen.push_back(label);
            if (!labels.empty()) labels += L", ";
            labels += label;
        }
        if (end == std::wstring::npos) break;
        start = end + 1;
    }
    auto folders = tagged_;
    const auto key = PathCompareKey(tagTarget_);
    std::erase_if(folders, [&](const auto& folder) { return PathCompareKey(folder.path) == key; });
    if (!labels.empty()) folders.insert(folders.begin(), {tagTarget_, labels});
    tagSave_ = std::async(std::launch::async, [file = tagsFile_, folders = std::move(folders)]() mutable
            -> std::optional<std::vector<TaggedFolder>> {
        std::string data;
        for (const auto& folder : folders) data += Utf8(folder.path + L"\t" + folder.labels + L"\n");
#ifdef _WIN32
        if (file.empty() || !xgfs::EnsureDir(std::filesystem::path(file).parent_path().wstring()) ||
            !xgfs::WriteFileAtomic(file, data)) return std::nullopt;
#else
        if (file.empty() || !xgfs::EnsureDir(platform::ParentPath(file)) ||
            !xgfs::WriteFileAtomic(file, data)) return std::nullopt;
#endif
        return std::move(folders);
    });
    layoutDirty_ = true;
}

void Workbench::OpenPalette() {
    if (paletteOpen_) return;
    if (settingsOpen_) CloseSettings();
    if (remoteOpen_) CloseRemoteDialog();
    paletteOpen_ = true;
    BeginTransition();
    paletteQuery_.clear();
    paletteActive_ = 0;
    paletteInput_.SetText(L"");
    paletteInput_.SetStateBit(ControlState::Focused, true);
    paletteItems_.clear();
    RefreshPalette();
}

void Workbench::ClosePalette() {
    if (!paletteOpen_ || tagSave_.valid()) return;
    paletteOpen_ = false;
    tagTarget_.clear();
    tagError_.clear();
    paletteInput_.SetPlaceholder(L"输入命令名称…");
    paletteInput_.SetStateBit(ControlState::Focused, false);
    paletteInput_.SetText(L"");
    paletteQuery_.clear();
    paletteItems_.clear();
    layoutDirty_ = true;
}

void Workbench::OpenSettings(SettingsPage page) {
    if (settingsOpen_) {
        SelectSettingsPage(page);
        return;
    }
    CancelPointer();
    Blur();
    Move({-1, -1});
    xgui::PopupHost::Instance().CloseAllAnimated();
    settingsOpen_ = true;
    SelectSettingsPage(page);
    UpdateSettingsControls();
}

void Workbench::SelectSettingsPage(SettingsPage page) {
    ClearKeyboardFocus();
    ClearControlHover();
    if (settingsPage_ != page) aboutScroll_ = 0.f;
    settingsPage_ = page;
    BeginTransition();
}

void Workbench::CloseSettings() {
    if (!settingsOpen_) return;
    CancelPointer();
    Move({-1, -1});
    settingsOpen_ = false;
    ClearKeyboardFocus();
    for (auto* control : settingsControls_) control->Arrange({});
    settingsRect_ = {};
    layoutDirty_ = true;
}

void Workbench::FocusNextSettingsControl(bool reverse) {
    const auto count = settingsControls_.size();
    size_t current = reverse ? 0 : count - 1;
    for (size_t i = 0; i < count; ++i)
        if (settingsControls_[i] == keyboardFocus_) { current = i; break; }
    ClearKeyboardFocus();
    for (size_t i = 0; i < count; ++i) {
        current = (current + (reverse ? count - 1 : 1)) % count;
        auto* candidate = settingsControls_[current];
        if (!candidate->Bounds().Empty() && candidate->AcceptsPointer()) {
            keyboardFocus_ = candidate;
            break;
        }
    }
    if (!keyboardFocus_) return;
    keyboardFocus_->SetFocusVisible(true);
    keyboardFocus_->SetStateBit(ControlState::Focused, true);
    layoutDirty_ = true;
}

void Workbench::RefreshPalette() {
    paletteItems_.clear();
    std::wstring query = paletteQuery_;
    for (auto& ch : query) ch = static_cast<wchar_t>(towlower(ch));
    for (const auto& action : ActiveView().AllActions()) {
        if (std::string_view(action.id).starts_with("menu.")) continue;
        if (ActiveView().MenuAction(action.id) != &action) continue;
        if (!query.empty()) {
            std::wstring title = action.title;
            for (auto& ch : title) ch = static_cast<wchar_t>(towlower(ch));
            if (title.find(query) == std::wstring::npos) continue;
        }
        paletteItems_.push_back(&action);
    }
    paletteActive_ = std::clamp(paletteActive_, 0, std::max(0, static_cast<int>(paletteItems_.size()) - 1));
    layoutDirty_ = true;
}

int Workbench::PaletteRowAt(xgui::Point point) const {
    const float listY = paletteRect_.y + 54.f;
    if (point.y < listY) return -1;
    const int shown = std::clamp(static_cast<int>(paletteItems_.size()), 1, kPaletteRows);
    const int row = static_cast<int>((point.y - listY) / kPaletteRowH);
    if (row < 0 || row >= shown) return -1;
    const int scroll = std::max(0, paletteActive_ - (shown - 1));
    const int index = scroll + row;
    return index < static_cast<int>(paletteItems_.size()) ? index : -1;
}

void Workbench::ExecutePaletteActive() {
    if (paletteActive_ < 0 || paletteActive_ >= static_cast<int>(paletteItems_.size())) return;
    const Action* action = paletteItems_[paletteActive_];
    ClosePalette();
    ActionRegistry::Invoke(*action);
}

xgui::Control* Workbench::HitTest(xgui::Point point) {
    return HitControl(point);
}

bool Workbench::NeedsLayout() const {
    return layoutDirty_ || (!settingsOpen_ && (ActiveView().NeedsLayout() ||
                           (otherFile_ && otherFile_->view->NeedsLayout())));
}

void Workbench::HoverTabs(const TabStrip& strip, Point point) {
    const auto hit = strip.Hit(point);
    if (hit != hotTab_) {
        hotTab_ = hit;
        layoutDirty_ = true;
    }
    const std::wstring prefix = hit.terminal ? L"term-tab-" : L"file-tab-";
    const std::wstring kind = hit.terminal ? L"终端标签页" : L"文件夹标签页";
    switch (hit.part) {
    case TabHit::Body: {
        std::wstring title;
        if (hit.terminal) title = termTabs_[hit.index]->title;
        else {
            const auto& tab = *fileTabs_[hit.index];
            const auto& cur = tab.view->Current();
            const auto& path = cur ? cur->path : tab.requested;
            title = path.empty() || IsVirtualFolder(path) ? FolderTabTitle(path) : path;
        }
        UpdateTooltip(prefix + std::to_wstring(hit.index) + L"|" + title, strip.Tab(hit.index),
                      kind + L"　" + title, 1);
        break;
    }
    case TabHit::Close:
        UpdateTooltip(prefix + L"close-" + std::to_wstring(hit.index), strip.Close(hit.index), L"关闭" + kind, 1);
        break;
    case TabHit::Add:
        UpdateTooltip(prefix + L"plus", strip.plus, L"新建" + kind + L"　" +
                      ShortcutLabel(shortcut::Ctrl | (hit.terminal ? shortcut::Shift : 0) | 'T'), 1);
        break;
    case TabHit::Previous:
        UpdateTooltip(prefix + L"prev", strip.previous, L"上一个" + kind, 1);
        break;
    case TabHit::Next:
        UpdateTooltip(prefix + L"next", strip.next, L"下一个" + kind, 1);
        break;
    default:
        ClearTooltip();
    }
}

void Workbench::PressTabs(const TabStrip& strip, Point point) {
    const auto hit = strip.Hit(point);
    const bool close = hit.part == TabHit::Close &&
                       (hit.index == strip.active || hotTab_.OnTab(hit.terminal, hit.index));
    hotTab_ = {};
    if (hit.part == TabHit::Add) {
        if (hit.terminal) NewTerminalTab();
        else NewFileTab();
    } else if (hit.index >= 0) {
        if (hit.terminal) {
            if (close) CloseTerminalTab(hit.index);
            else SelectTerminalTab(hit.index);
            termFocused_ = true;
            ActiveTerm().SetFocused(true);
        } else if (close) CloseFileTab(hit.index);
        else SelectFileTab(hit.index);
        if (hit.part == TabHit::Body && strip.count > 1)
            tabDrag_ = TabDrag{hit.terminal, hit.index, point};
    }
    layoutDirty_ = true;
}

void Workbench::MoveTab(int index) {
    const auto move = [index](auto& tabs, size_t& active) {
        if (index < 0 || static_cast<size_t>(index) >= tabs.size() || index == active) return;
        auto from = tabs.begin() + active, to = tabs.begin() + index;
        if (from < to) std::rotate(from, from + 1, to + 1);
        else std::rotate(to, from, from + 1);
        active = index;
    };
    if (tabDrag_->terminal) move(termTabs_, activeTerm_);
    else move(fileTabs_, activeFile_);
    layoutDirty_ = true;
}

void Workbench::DragTab(Point point, float seconds) {
    auto& drag = *tabDrag_;
    if (!drag.moved && std::abs(point.x - drag.start.x) < 5) return;
    drag.moved = true;
    const auto strip = ComputeTabs(drag.terminal);
    if (strip.stride <= 0) return;
    const float left = strip.Tab(strip.first).x;
    const int slot = strip.first + static_cast<int>(std::floor((point.x - left) / strip.stride));
    const int target = std::clamp(slot, strip.first, strip.end - 1);
    if (target != strip.active) {
        MoveTab(target);
        drag.edgeWait = 0;
        return;
    }
    const bool prev = strip.first && point.x < left + 10;
    const bool next = strip.end < strip.count && point.x > strip.Tab(strip.end - 1).R() - 10;
    if (!prev && !next) {
        drag.edgeWait = 0;
        return;
    }
    drag.edgeWait += seconds;
    if (drag.edgeWait >= .32f) {
        MoveTab(strip.active + (prev ? -1 : 1));
        drag.edgeWait = 0;
    }
}

void Workbench::Move(xgui::Point point) {
    mouse_ = point;
    if (tabDrag_) {
        DragTab(point);
        return;
    }
    if (dragKind_) {
        ClearTooltip();
        if (dragKind_ == 1) leftW_ = std::clamp(dragStartSize_ + (point.x - dragStartX_), 150.f, std::max(160.f, bounds_.w * .42f));
        else if (dragKind_ == 2) rightW_ = std::clamp(dragStartSize_ - (point.x - dragStartX_), 170.f, std::max(170.f, bounds_.w * .42f));
        else if (dragKind_ == 4) {
            const float space = std::max(1.f, viewFrame_.w - kSideBand);
            const float limit = std::clamp(244.f / space, .2f, .5f);
            splitRatio_ = std::clamp((dragStartSize_ + point.x - dragStartX_) / space, limit, 1.f - limit);
        } else bottomH_ = std::clamp(dragStartSize_ - (point.y - dragStartY_), 90.f, std::max(90.f, bounds_.h - 40.f - 160.f));
        layoutDirty_ = true;
        return;
    }
    if (termMouse_) {
        ClearTooltip();
        ActiveTerm().PointerMove(point);
        return;
    }
    if (pressedCtl_) {
        ClearTooltip();
        pressedCtl_->OnPointerMove(point);
        return;
    }
    if (viewPressed_) {
        ClearTooltip();
        ActiveView().Move(point);
        return;
    }
    if (settingsOpen_ || (remoteOpen_ && githubDialog_)) {
        ClearTooltip();
        if (pressedCtl_ == &remoteTarget_) { pressedCtl_->OnPointerMove(point); return; }
        Control* target = HitControl(point);
        if (hoverCtl_ != target) {
            if (hoverCtl_) {
                hoverCtl_->SetStateBit(ControlState::Hovered, false);
                hoverCtl_->OnPointerLeave();
            }
            hoverCtl_ = target;
            if (hoverCtl_) hoverCtl_->SetStateBit(ControlState::Hovered, true);
            layoutDirty_ = true;
        }
        if (target) target->OnPointerMove(point);
        return;
    }
    if (remoteOpen_) {
        ClearTooltip();
        if (pressedCtl_ == &remoteTarget_ || pressedCtl_ == &remotePassword_) { pressedCtl_->OnPointerMove(point); return; }
        if (remoteTargetRect_.Contains(point)) remoteTarget_.OnPointerMove(point);
        else if (!githubDialog_ && remotePasswordRect_.Contains(point)) remotePassword_.OnPointerMove(point);
        return;
    }
    if (paletteOpen_) {
        ClearTooltip();
        if (paletteInputRect_.Contains(point)) paletteInput_.OnPointerMove(point);
        return;
    }
    for (auto* scroll : {&leftScroll_, &rightScroll_}) {
        if (scroll->Bounds().Contains(point)) scroll->OnPointerMove(point);
        else scroll->OnPointerLeave();
    }
    if (otherFile_) otherFile_->view->Move(OtherAt(point) ? point : Point{-1, -1});
    if (fileTabBarRect_.Contains(point) || termTabBarRect_.Contains(point)) {
        ActiveView().Move({-1, -1});
        HoverTabs(ComputeTabs(termTabBarRect_.Contains(point)), point);
        ClearControlHover();
        SetPanelHover(nullptr);
        return;
    } else if (hotTab_.part != TabHit::None) {
        hotTab_ = {};
        ClearTooltip();
        layoutDirty_ = true;
    }
    Control* target = nullptr;
    for (auto* control : topButtons_)
        if (control->Bounds().Contains(point) && control->AcceptsPointer()) { target = control; break; }
    if (!target && allPanelsClosed_ && restorePanelsButton_.Bounds().Contains(point) &&
        restorePanelsButton_.AcceptsPointer())
        target = &restorePanelsButton_;
    if (hoverCtl_ != target) {
        if (hoverCtl_) {
            hoverCtl_->SetStateBit(ControlState::Hovered, false);
            hoverCtl_->OnPointerLeave();
        }
        hoverCtl_ = target;
        if (hoverCtl_) hoverCtl_->SetStateBit(ControlState::Hovered, true);
        layoutDirty_ = true;
    }
    if (target) {
        SetPanelHover(nullptr);
        auto text = TopTooltip(target);
        UpdateTooltip(L"top-control-" + std::to_wstring(reinterpret_cast<uintptr_t>(target)) + L"|" + text,
                      target->Bounds(), std::move(text), 1);
        target->OnPointerMove(point);
        ActiveView().Move({-1, -1});
        return;
    }
    if (paneRects_[focusRight_].Contains(point) || topRect_.Contains(point)) {
        ClearTooltip();
        ActiveView().Move(point);
    } else {
        ActiveView().Move({-1, -1});
    }
    if (bottomShown_ && terminalRect_.Contains(point)) ActiveTerm().PointerMove(point);
    const auto* row = HitRow(point);
    const int split = HitSplitter(point);
    SetPanelHover(row, split);
    if (row) {
        const bool close = row->CloseRect().Contains(point);
        std::wstring text = row->detail.empty() ? row->text : row->detail;
        if (row->type == PanelRow::Close) text = L"关闭终端";
        else if (row->type == PanelRow::Header) {
            if (close) text = L"关闭" + row->text;
            else text = (row->collapsed ? L"展开" : L"折叠") + row->text;
        } else if (row->type == PanelRow::PageTitle && close) text = L"关闭" + row->text;
        else if (row->type == PanelRow::Action && !row->trailing.empty()) text += L"　" + row->trailing;
        else if (row->type == PanelRow::Favorite && close) text = L"取消收藏";
        else if (row->type == PanelRow::RemoteConn && close) text = L"断开连接";
        else if (row->type == PanelRow::Drive) text = row->text + L"\n" + row->path + L"　" + row->detail;
        else if (row->type == PanelRow::Tagged)
            text = row->trailing + L"\n" + row->path + L"\n右键编辑标签";
        else if (row->type == PanelRow::Path || row->type == PanelRow::Favorite) text = row->path;
        else if (row->type == PanelRow::RemoteNew) text = L"新建 SFTP 连接";
        else if (row->type == PanelRow::RemoteRetry) text += L"；点击重新连接";
        UpdateTooltip(L"panel-row-" + hotKey_ + (close ? L"-close" : L""), row->VisibleRect(),
                      std::move(text), row->rect.x < bounds_.w * .5f ? 2 : 3);
    } else {
        ClearTooltip();
    }
}

void Workbench::Press(xgui::Point point, bool doubleClick, int modifiers) {
    mouse_ = point;
    ClearTooltip();
    ClearKeyboardFocus();
    if (settingsOpen_) {
        if (auto* control = HitControl(point)) {
            pressedCtl_ = control;
            control->SetStateBit(ControlState::Pressed, true);
            control->OnPointerDown(point);
        }
        return;
    }
    if (remoteOpen_) {
        if (!remoteDialogRect_.Contains(point)) {
            CloseRemoteDialog();
            return;
        }
        if (githubDialog_ && !remoteTargetRect_.Contains(point)) {
            if (auto* control = HitControl(point)) {
                pressedCtl_ = control;
                control->SetStateBit(ControlState::Pressed, true);
                control->OnPointerDown(point);
            }
        } else if (remoteTargetRect_.Contains(point)) {
            FocusRemoteInput(0);
            pressedCtl_ = &remoteTarget_;
            remoteTarget_.SetStateBit(ControlState::Pressed, true);
            remoteTarget_.OnPointerDown(point);
        } else if (!githubDialog_ && remotePasswordRect_.Contains(point)) {
            FocusRemoteInput(1);
            pressedCtl_ = &remotePassword_;
            remotePassword_.SetStateBit(ControlState::Pressed, true);
            remotePassword_.OnPointerDown(point);
        }
        layoutDirty_ = true;
        return;
    }
    if (paletteOpen_) {
        if (paletteRect_.Contains(point)) {
            if (tagSave_.valid()) return;
            if (paletteInputRect_.Contains(point)) {
                paletteInput_.OnPointerDown(point);
                return;
            }
            if (!tagTarget_.empty()) {
                if (point.y >= paletteRect_.y + 54 && point.y < paletteRect_.y + 84) SaveTags();
                return;
            }
            const int index = PaletteRowAt(point);
            if (index >= 0) {
                paletteActive_ = index;
                ExecutePaletteActive();
            }
            return;
        }
        ClosePalette();
        return;
    }
    if (termFocused_ && !terminalRect_.Contains(point)) {
        termFocused_ = false;
        ActiveTerm().SetFocused(false);
    }
    if (fileTabBarRect_.Contains(point) || termTabBarRect_.Contains(point)) {
        PressTabs(ComputeTabs(termTabBarRect_.Contains(point)), point);
        return;
    }
    if (const int kind = HitSplitter(point)) {
        dragKind_ = kind;
        dragStartX_ = point.x;
        dragStartY_ = point.y;
        dragStartSize_ = kind == 1 ? leftW_ : kind == 2 ? rightW_ : kind == 4 ? paneRects_[0].w : bottomH_;
        layoutDirty_ = true;
        return;
    }
    if (const auto* row = HitRow(point)) {
        if (!row->Clickable()) return;
        pressedRowClose_ = row->CloseRect().Contains(point);
        if (pressedRowClose_ && row->type != PanelRow::Close && row->type != PanelRow::PageTitle && row->Key() != hotKey_) return;
        pressedRow_ = true;
        pressedRowData_ = *row;
        layoutDirty_ = true;
        return;
    }
    if (bottomShown_ && terminalRect_.Contains(point)) {
        if (ActiveTerm().Started() && !ActiveTerm().Running()) ActiveTerm().Restart();
        termFocused_ = true;
        ActiveTerm().SetFocused(true);
        ActiveTerm().PointerDown(point, doubleClick);
        termMouse_ = true;
        layoutDirty_ = true;
        return;
    }
    if (allPanelsClosed_ && restorePanelsButton_.Bounds().Contains(point)) {
        pressedCtl_ = &restorePanelsButton_;
        restorePanelsButton_.SetStateBit(ControlState::Pressed, true);
        restorePanelsButton_.OnPointerDown(point);
        layoutDirty_ = true;
        return;
    }
    if (viewFrame_.Contains(point) || (topRect_.Contains(point) && ActiveView().HitTest(point))) {
        if (OtherAt(point)) FocusOther();
        viewPressed_ = true;
        ActiveView().Press(point, doubleClick, modifiers);
        return;
    }
    if (auto* control = HitControl(point)) {
        pressedCtl_ = control;
        control->SetStateBit(ControlState::Pressed, true);
        control->OnPointerDown(point);
        layoutDirty_ = true;
    }
}

void Workbench::Release(xgui::Point point) {
    if (tabDrag_) {
        DragTab(point);
        const bool save = tabDrag_->moved && !tabDrag_->terminal;
        tabDrag_.reset();
        if (save) SaveLayout();
        Move(point);
        layoutDirty_ = true;
        return;
    }
    if (termMouse_) {
        termMouse_ = false;
        ActiveTerm().PointerUp(point);
        return;
    }
    if (dragKind_) {
        dragKind_ = 0;
        SaveLayout();
        layoutDirty_ = true;
        return;
    }
    if (pressedCtl_) {
        auto* control = pressedCtl_;
        pressedCtl_ = nullptr;
        control->SetStateBit(ControlState::Pressed, false);
        control->OnPointerUp(point);
        if (control == &remoteTarget_ || control == &remotePassword_) {
            layoutDirty_ = true;
            return;
        }
        if (control == HitControl(point) && control != &paletteInput_)
            control->OnActivate();
        layoutDirty_ = true;
        return;
    }
    if (pressedRow_) {
        pressedRow_ = false;
        const auto* hit = HitRow(point);
        if (hit && hit->Clickable() && hit->Key() == pressedRowData_.Key() &&
            hit->CloseRect().Contains(point) == pressedRowClose_) {
            ActivateRow(pressedRowData_, pressedRowClose_);
            SetPanelHover(nullptr);
            ClearTooltip();
        }
        layoutDirty_ = true;
        return;
    }
    if (viewPressed_) {
        viewPressed_ = false;
        ActiveView().Release(point);
    }
}

void Workbench::CancelPointer() {
    if (tabDrag_) {
        if (tabDrag_->moved) MoveTab(tabDrag_->original);
        tabDrag_.reset();
    }
    if (termMouse_) {
        termMouse_ = false;
        ActiveTerm().CancelPointer();
    }
    if (dragKind_) {
        dragKind_ = 0;
        layoutDirty_ = true;
    }
    if (pressedCtl_) {
        if (pressedCtl_ == &leftScroll_ || pressedCtl_ == &rightScroll_) pressedCtl_->OnPointerUp(mouse_);
        pressedCtl_->SetStateBit(ControlState::Pressed, false);
        pressedCtl_ = nullptr;
    }
    pressedRow_ = false;
    if (viewPressed_) {
        viewPressed_ = false;
        ActiveView().CancelPointer();
        return;
    }
    ActiveView().CancelPointer();
}

std::vector<std::wstring> Workbench::TakeFileDrag(Point point) {
    if (!viewPressed_) return {};
    auto paths = ActiveView().TakeFileDrag(point);
    if (!paths.empty()) viewPressed_ = false;
    return paths;
}

void Workbench::FileDragFinished() {
    if (ActiveView().AcceptsFiles() && !ActiveView().Current()->watching)
        ActiveView().Invoke("folder.refresh");
}

FileDropLocation Workbench::DropAt(Point point) const {
    if (settingsOpen_ || remoteOpen_ || paletteOpen_ || !PopupHost::Instance().Empty() ||
        tabDrag_ || dragKind_) return {};
    if (OtherAt(point)) return otherFile_->view->DropAt(point);
    if (!ActiveView().AcceptsFiles()) return {};
    if (fileTabBarRect_.Contains(point)) {
        const auto strip = ComputeTabs(false);
        const auto hit = strip.Hit(point);
        if (hit.part != TabHit::Body && hit.part != TabHit::Close) return {};
        const auto& tab = fileTabs_[hit.index];
        if (IsVirtualFolder(tab->requested) || tab->requested.starts_with(L"sftp://") || IsGitHubPath(tab->requested)) return {};
        if (const auto& cur = tab->view->Current(); cur && (!tab->view->AcceptsFiles() || cur->path != tab->requested))
            return {};
        return {tab->requested, strip.Tab(hit.index)};
    }
    if (const auto* row = HitRow(point); row && row->enabled && !IsGitHubPath(row->path) &&
        (row->type == PanelRow::Path || row->type == PanelRow::Tagged || row->type == PanelRow::Drive ||
         (row->type == PanelRow::Favorite && !row->CloseRect().Contains(point))))
        return {row->path, row->VisibleRect()};
    return ActiveView().DropAt(point);
}

bool Workbench::PreviewDrop(const FileDropLocation& location, size_t count, bool move) {
    const auto& box = location.highlight;
    std::wstring hint;
    if (!box.Empty()) hint = (move ? L"移动 " : L"复制 ") + std::to_wstring(count) + L" 项到  ";
    if (hint == dropHint_ && location.directory == dropDirectory_ && box.x == dropHighlight_.x && box.y == dropHighlight_.y &&
        box.w == dropHighlight_.w && box.h == dropHighlight_.h) return false;
    dropHighlight_ = box;
    dropDirectory_ = location.directory;
    dropHint_ = std::move(hint);
    return true;
}

void Workbench::DropFiles(std::wstring directory, std::vector<std::wstring> paths, bool move) {
    auto& owner = !ActiveView().AcceptsFiles() && otherFile_ ? *otherFile_->view : ActiveView();
    owner.TransferFiles(std::move(directory), std::move(paths), move);
    layoutDirty_ = true;
}

bool Workbench::ContextMenu(std::optional<xgui::Point> point) {
    if (settingsOpen_ || paletteOpen_ || remoteOpen_) return true;
    if (point && bottomShown_ && terminalRect_.Contains(*point)) {
        termFocused_ = true;
        ActiveTerm().SetFocused(true);
        if (ActiveTerm().HasSelection()) {
            if (ActiveTerm().CopySelection()) ActiveTerm().ClearSelection();
        } else {
            PasteClipboardToTerminal();
        }
        layoutDirty_ = true;
        return true;
    }
    if (!point) return ActiveView().ContextMenu();
    if (const auto* row = HitRow(*point); row && row->type == PanelRow::Tagged) {
        EditTags(row->path);
        return true;
    }
    if (!viewFrame_.Contains(*point)) return true;
    if (OtherAt(*point)) FocusOther();
    return ActiveView().ContextMenu(point);
}

void Workbench::Blur() {
    if (tabDrag_) CancelPointer();
    if (otherFile_) otherFile_->view->Move({-1, -1});
    hotTab_ = {};
    SetPanelHover(nullptr);
    ClearTooltip();
    ClearKeyboardFocus();
    if (termMouse_) {
        termMouse_ = false;
        ActiveTerm().CancelPointer();
    }
    if (paletteOpen_) ClosePalette();
    if (remoteOpen_ && !pickingFolder_) CloseRemoteDialog();
    termFocused_ = false;
    ActiveTerm().SetFocused(false);
    ActiveView().Blur();
}

bool Workbench::Wheel(xgui::Point point, float steps) {
    if (settingsOpen_) {
        if (settingsPage_ == SettingsPage::About && aboutMaxScroll_ > 0.f && aboutViewport_.Contains(point)) {
            aboutScroll_ = std::clamp(aboutScroll_ - steps * 64.f, 0.f, aboutMaxScroll_);
            layoutDirty_ = true;
        }
        return true;
    }
    if (remoteOpen_ || paletteOpen_) return true;
    if (bottomShown_ && terminalRect_.Contains(point)) return ActiveTerm().Wheel(steps);
    for (auto* scroll : {&leftScroll_, &rightScroll_}) {
        if (!scroll->Bounds().Contains(point)) continue;
        if (scroll->OnWheel(point, steps)) {
            ClearTooltip();
            SetPanelHover(nullptr);
            if (!settings_.animations) scroll->Tick(kFinishMotionSeconds);
        }
        return true;
    }
    if (bottomRect_.Contains(point)) return true;
    if (OtherAt(point) && !viewPressed_) return otherFile_->view->Wheel(point, steps);
    return ActiveView().Wheel(point, steps);
}

int Workbench::Cursor() const {
    if (dragKind_ || hotSplit_) return (dragKind_ ? dragKind_ : hotSplit_) == 3 ? 4 : 3;
    if (tabDrag_) return 1;
    if (remoteOpen_ && githubDialog_ && hoverCtl_) return hoverCtl_->CursorKind();
    if (remoteOpen_) return (remoteTargetRect_.Contains(mouse_) ||
                             (!githubDialog_ && remotePasswordRect_.Contains(mouse_))) ? 2 : 0;
    if (paletteOpen_) return paletteInputRect_.Contains(mouse_) ? 2 : 0;
    if (settingsOpen_) {
        for (const auto* control : settingsControls_)
            if (control->Bounds().Contains(mouse_) && control->AcceptsPointer()) return 1;
        return 0;
    }
    if (hoverCtl_) return hoverCtl_->CursorKind();
    if (OtherAt(mouse_)) return otherFile_->view->Cursor();
    if (viewFrame_.Contains(mouse_) || topRect_.Contains(mouse_)) return ActiveView().Cursor();
    if (bottomShown_ && terminalRect_.Contains(mouse_)) return 2;
    if (auto* row = HitRow(mouse_)) return row->Clickable() ? 1 : 0;
    return leftScroll_.CursorKind() || rightScroll_.CursorKind() ? 1 : 0;
}

bool Workbench::KeyDown(int key, int modifiers) {
    if (tabDrag_) {
        if (key == VK_ESCAPE) CancelPointer();
        return true;
    }
    if (settingsOpen_) {
        if (key == VK_ESCAPE || (key == VK_LEFT && modifiers == shortcut::Alt)) {
            CloseSettings();
            return true;
        }
        if (key == VK_TAB) {
            FocusNextSettingsControl((modifiers & shortcut::Shift) != 0);
            return true;
        }
        if (keyboardFocus_ && (key == VK_RETURN || key == VK_SPACE)) {
            keyboardFocus_->OnActivate();
            return true;
        }
        return true;
    }
    if (!remoteOpen_ && !paletteOpen_ && (key | modifiers) == ActiveView().Command("app.settings").key)
        return ActiveView().Invoke("app.settings");
    if (remoteOpen_) {
        if (key == VK_ESCAPE) {
            CloseRemoteDialog();
            return true;
        }
        if (githubDialog_) {
            if (key == VK_TAB) FocusGitHubControl((modifiers & shortcut::Shift) != 0);
            else if (keyboardFocus_) {
                if (key == VK_SPACE || key == VK_RETURN) keyboardFocus_->OnActivate();
            } else if (key == VK_RETURN) {
                if (showingClone_ && cloning_) return true;
                if (cloneDialog_) StartClone();
                else SubmitRemoteDialog();
            } else if (!showingClone_) remoteTarget_.OnKeyDown(key);
            layoutDirty_ = true;
            return true;
        }
        if (key == VK_RETURN) {
            SubmitRemoteDialog();
            return true;
        }
        if (key == VK_TAB) {
            FocusRemoteInput(remoteFocus_ == 0 ? 1 : 0);
            return true;
        }
        (remoteFocus_ == 0 ? remoteTarget_ : remotePassword_).OnKeyDown(key);
        layoutDirty_ = true;
        return true;
    }
    if (paletteOpen_) {
        if (tagSave_.valid()) return true;
        if (key == VK_ESCAPE) {
            ClosePalette();
            return true;
        }
        if (key == VK_RETURN) {
            if (!tagTarget_.empty()) SaveTags();
            else ExecutePaletteActive();
            return true;
        }
        if (key == VK_UP || key == VK_DOWN) {
            if (!paletteItems_.empty()) {
                paletteActive_ = std::clamp(paletteActive_ + (key == VK_DOWN ? 1 : -1), 0, static_cast<int>(paletteItems_.size()) - 1);
                layoutDirty_ = true;
            }
            return true;
        }
        paletteInput_.OnKeyDown(key);
        layoutDirty_ = true;
        return true;
    }
    const int combo = shortcut::Ctrl | shortcut::Shift;
    if (key == 'P' && (modifiers & (shortcut::Ctrl | shortcut::Shift | shortcut::Alt)) == combo) {
        OpenPalette();
        return true;
    }
    const int kmGlobal = modifiers & (shortcut::Ctrl | shortcut::Shift | shortcut::Alt);
    if ((key | kmGlobal) == ActiveView().Command("view.split").key)
        return ActiveView().Invoke("view.split");
    if (key == 'T' && kmGlobal == shortcut::Ctrl) {
        NewFileTab();
        return true;
    }
    if (key == 'T' && kmGlobal == (shortcut::Ctrl | shortcut::Shift)) {
        NewTerminalTab();
        return true;
    }
    if (termFocused_ && bottomShown_) {
        const int km = modifiers & (shortcut::Ctrl | shortcut::Shift | shortcut::Alt);
        if (key == 'C' && (km == shortcut::Ctrl || km == (shortcut::Ctrl | shortcut::Shift)) && ActiveTerm().HasSelection()) {
            ActiveTerm().CopySelection();
            ActiveTerm().ClearSelection();
            return true;
        }
        if ((key == 'V' && (km == shortcut::Ctrl || km == (shortcut::Ctrl | shortcut::Shift))) ||
            (key == VK_INSERT && km == shortcut::Shift)) {
            PasteClipboardToTerminal();
            return true;
        }
        if (key == VK_ESCAPE && ActiveTerm().HasSelection()) {
            ActiveTerm().ClearSelection();
            return true;
        }
        ActiveTerm().KeyDown(key, modifiers);
        return true;
    }
    if (key == VK_TAB && !(modifiers & (shortcut::Ctrl | shortcut::Alt)) &&
        (keyboardFocus_ || !ActiveView().FocusedInput())) {
        FocusNextTopControl((modifiers & shortcut::Shift) != 0);
        return true;
    }
    if (keyboardFocus_ && (key == VK_RETURN || key == VK_SPACE)) {
        keyboardFocus_->OnActivate();
        return true;
    }
    if (keyboardFocus_ && key == VK_ESCAPE) {
        ClearKeyboardFocus();
        ClearTooltip();
        return true;
    }
    if (keyboardFocus_) {
        ClearKeyboardFocus();
        ClearTooltip();
    }
    return ActiveView().KeyDown(key, modifiers);
}

void Workbench::Char(wchar_t ch) {
    if (settingsOpen_) return;
    if (remoteOpen_) {
        if (githubDialog_ && (showingClone_ || keyboardFocus_)) return;
        (remoteFocus_ == 0 ? remoteTarget_ : remotePassword_).OnChar(ch);
        layoutDirty_ = true;
        return;
    }
    if (paletteOpen_) {
        if (!tagSave_.valid()) paletteInput_.OnChar(ch);
        layoutDirty_ = true;
        return;
    }
    if (termFocused_ && bottomShown_) {
        ActiveTerm().Char(ch);
        return;
    }
    ActiveView().Char(ch);
}

void Workbench::PasteClipboardToTerminal() {
    std::wstring text;
#ifdef _WIN32
    if (OpenClipboard(nullptr)) {
        if (HANDLE data = GetClipboardData(CF_UNICODETEXT); data) {
            if (const auto* ptr = static_cast<const wchar_t*>(GlobalLock(data))) {
                text = ptr;
                GlobalUnlock(data);
            }
        }
        CloseClipboard();
    }
#else
    text = xgui::ClipboardText();
#endif
    if (!text.empty()) ActiveTerm().Paste(text);
}

xgui::Input* Workbench::FocusedInput() {
    if (settingsOpen_) return nullptr;
    if (remoteOpen_ && githubDialog_ && (showingClone_ || keyboardFocus_)) return nullptr;
    if (remoteOpen_) return githubDialog_ || remoteFocus_ == 0 ? &remoteTarget_ : &remotePassword_;
    if (paletteOpen_) return &paletteInput_;
    return ActiveView().FocusedInput();
}

xgui::Rect Workbench::Tick(float seconds) {
    xgui::Rect dirty = settingsOpen_ ? Rect{} : ActiveView().Tick(seconds);
    if (tagSave_.valid() && tagSave_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        if (auto folders = tagSave_.get()) {
            tagged_ = std::move(*folders);
            ClosePalette();
        } else {
            tagError_ = L"标签保存失败，请检查配置目录的写入权限";
        }
        layoutDirty_ = true;
    }
    if (!settingsOpen_ && otherFile_) dirty = dirty.Union(otherFile_->view->Tick(seconds));
    if (tabDrag_ && tabDrag_->moved) {
        DragTab(mouse_, seconds);
        if (tabDrag_->edgeWait > 0) dirty = dirty.Union(tabDrag_->terminal ? termTabBarRect_ : fileTabBarRect_);
    }
    if ((settingsOpen_ || paletteOpen_ || remoteOpen_) && enter_.Tick(seconds)) dirty = bounds_;
    if (fileIndicator_.center.Tick(seconds)) dirty = dirty.Union(fileTabBarRect_);
    if (termIndicator_.center.Tick(seconds)) dirty = dirty.Union(termTabBarRect_);
    if (panelHover_.Tick(seconds)) dirty = dirty.Union(panelHoverDamage_);
    if (!settingsOpen_) {
        for (auto* scroll : {&leftScroll_, &rightScroll_}) {
            if (scroll->Bounds().Empty()) continue;
            const float offset = scroll->Offset();
            if (scroll->Tick(settings_.animations ? seconds : kFinishMotionSeconds))
                dirty = dirty.Union(scroll->Bounds());
            if (offset != scroll->Offset() && scroll->Bounds().Contains(mouse_) &&
                !pressedCtl_ && !dragKind_ && !viewPressed_ && !paletteOpen_ && !remoteOpen_) {
                ClearTooltip();
                SetPanelHover(HitRow(mouse_));
            }
        }
    }
    if (!tooltipKey_.empty() && !tooltipVisible_) {
        tooltipWait_ += seconds;
        if (tooltipWait_ >= .7f) {
            tooltipVisible_ = true;
            dirty = dirty.Union(bounds_);
        }
    }
    for (auto* control : controls_) {
        const bool animated = control->TickAnimation(settings_.animations ? seconds : kFinishMotionSeconds);
        if (control->Tick(seconds) || animated) dirty = dirty.Union(control->Bounds().Inflate(3));
    }
    SyncGit();
    for (auto& tab : termTabs_) tab->term->Poll();
    const bool termAnim = ActiveTerm().Tick(seconds);
    const bool termDirty = ActiveTerm().ConsumeDirty();
    if ((termAnim || termDirty) && bottomShown_ && !settingsOpen_) dirty = dirty.Union(bottomRect_);
    if (layoutDirty_) dirty = bounds_;
    return dirty;
}

void Workbench::Draw(Renderer& renderer, xgui::Rect dirty) {
    // 局部 WM_PAINT 若先消费 layoutDirty_，只按 rcPaint 重绘会把已消失的面板留在场景纹理上
    if (NeedsLayout()) dirty = dirty.Union(bounds_);
    Layout(renderer);
    draw_.Reset();
    Paint(renderer, dirty);
    if (!settingsOpen_) xgui::PopupHost::Instance().Paint(renderer, draw_);
    renderer.Draw(draw_, dirty);
}

void Workbench::Paint(Renderer& renderer, Rect dirty) {
    const auto base = theme_.ColorOf("surface.base", Color{});
    const auto card = theme_.ColorOf("surface.card", Color{});
    draw_.FillRect(bounds_, base);
    PaintCaption(renderer);
    if (settingsOpen_) {
        PaintSettings(renderer);
        return;
    }
    PaintTopBar(renderer);
    if (bottomShown_) draw_.FillRect(bottomRect_, card);
    if (otherFile_) otherFile_->view->Paint(renderer, draw_, dirty);
    ActiveView().Paint(renderer, draw_, dirty);
    if (otherFile_) {
        draw_.FillRect(paneSplit_, base);
        PaintSplitter(renderer, 4, paneSplit_);
        draw_.FillRect(paneRects_[focusRight_].WithHeight(2), theme_.ColorOf("surface.accent", Color{}));
    }
    if (allPanelsClosed_) restorePanelsButton_.Paint(renderer, draw_, restorePanelsButton_.Style());
    if (!fileTabBarRect_.Empty()) PaintTabs(renderer, ComputeTabs(false));
    if (bottomShown_ && bottomRect_.Inflate(2).Intersects(dirty)) PaintTerminal(renderer);
    if (leftShown_) {
        draw_.FillRect(leftSplit_, base);
        for (const auto& row : rows_)
            if (row.type == PanelRow::PageTitle || row.type == PanelRow::PageTab) PaintRow(renderer, row);
    }
    if (rightShown_) draw_.FillRect(rightSplit_, base);
    for (auto* scroll : {&leftScroll_, &rightScroll_}) {
        const auto box = scroll->Bounds();
        const auto clip = box.Intersect(dirty);
        if (clip.Empty()) continue;
        draw_.FillRect(box, Color::Hex(dark_ ? 0xFF202124 : 0xFFF7F8FA));
        draw_.PushClip(clip);
        for (const auto& row : rows_)
            if (row.scroll == scroll && row.Bounds().Inflate(kSectionGap).Intersects(clip)) PaintRow(renderer, row);
        draw_.PopClip();
        scroll->Paint(renderer, draw_, scroll->Style());
    }
    if (bottomShown_) {
        for (const auto& row : rows_)
            if (row.type == PanelRow::Close) PaintRow(renderer, row);
        const float y = bottomSplit_.y + kSideBand * .5f;
        draw_.FillRect({bottomSplit_.x, y, bottomSplit_.w, 1}, base);
    }
    PaintSplitter(renderer, 1, leftSplit_);
    PaintSplitter(renderer, 2, rightSplit_);
    PaintSplitter(renderer, 3, bottomSplit_);
    if (!dropHighlight_.Empty()) {
        const auto accent = theme_.ColorOf("surface.accent", Color{});
        draw_.FillRound(dropHighlight_, 4, accent.WithAlpha(.12f));
        draw_.StrokeRound(dropHighlight_, 4, 2, accent);
        const Rect status{viewFrame_.x, viewFrame_.B() - 30, viewFrame_.w, 30};
        draw_.FillRect(status, base);
        draw_.FillRect(status, accent.WithAlpha(.12f));
        const auto label = UiText(theme_, renderer);
        const auto box = status.Deflate({14, 5, 14, 5});
        auto id = renderer.AddText(dropHint_ + dropDirectory_, label);
        if (renderer.TextBounds(id).w > box.w)
            id = renderer.AddText(dropHint_ + L"…\\" + LeafName(dropDirectory_), label);
        draw_.PushClip(box);
        draw_.Text(id, box, theme_.ColorOf("text.primary", Color{}));
        draw_.PopClip();
    }
    if (paletteOpen_ || remoteOpen_) {
        const float t = enter_.Value();
        draw_.FillRect(bounds_, Color::Black(.28f * t));
        if (t < 1.f) draw_.PushLayer(std::min(1.f, t * 1.6f));
        if (paletteOpen_) PaintPalette(renderer);
        else PaintRemoteDialog(renderer);
        if (t < 1.f) draw_.PopLayer();
    }
    PaintTooltip(renderer);
}

xgui::Rect Workbench::CaptionButtonRect(int id) const {
    if (captionRect_.Empty() || id < 1 || id > 3) return {};
    return {captionRect_.R() - 46.f * (4 - id), captionRect_.y, 46.f, kCaptionH};
}

void Workbench::SetCaptionHot(int id) {
    if (captionHot_ == id) return;
    captionHot_ = id;
    layoutDirty_ = true;
}

void Workbench::SetWindowMaximized(bool maximized) {
    if (windowMaximized_ == maximized) return;
    windowMaximized_ = maximized;
    layoutDirty_ = true;
}

void Workbench::PaintCaption(Renderer& renderer) {
    const auto bg = Color::Hex(dark_ ? 0xFF18191C : 0xFFE7EBF2);
    const auto hoverBg = theme_.ColorOf("item.hover", Color{});
    const auto fg = theme_.ColorOf("text.secondary", Color{});
    draw_.FillRect(captionRect_, bg);
    draw_.FillRect({captionRect_.x, captionRect_.B() - 1.f, captionRect_.w, 1.f},
                   theme_.ColorOf("stroke.subtle", Color{}));
    draw_.FillRect({captionRect_.R() - 138.f, captionRect_.y + 5.f, 1.f, captionRect_.h - 10.f},
                   theme_.ColorOf("stroke.subtle", Color{}).WithAlpha(.72f));

    if (logoBmpRenderer_ != &renderer) {
#ifdef _WIN32
        logoBmp_ = renderer.AddImagePixels(filedeck::kLogoBgra, 64, 64);
#else
        logoBmp_ = renderer.AddImagePixels(filedeck::kAppIconBgra, 64, 64);
#endif
        logoBmpRenderer_ = &renderer;
    }
    if (logoBmp_ != 0xFFFFFFFFu)
        draw_.Bitmap(logoBmp_, {captionRect_.x + 11.f, captionRect_.y + 6.f, 18.f, 18.f});

    auto titleSpec = UiText(theme_, renderer);
    titleSpec.ellipsis = true;
    const float titleW = std::max(40.f, captionRect_.w - 230.f);
    draw_.Text(renderer.AddText(kAppDisplayName, titleSpec, titleW),
               {captionRect_.x + 36.f, captionRect_.y + 6.f, titleW, 18},
               theme_.ColorOf("text.primary", Color{}));

    for (int id = 1; id <= 3; ++id) {
        const xgui::Rect r = CaptionButtonRect(id);
        const bool hot = captionHot_ == id;
        const Color fill = hot ? (id == 3 ? Color::Hex(0xFFC42B1C) : hoverBg) : bg;
        if (hot) draw_.FillRect(r, fill);
        const Color glyph = id == 3 && hot ? Color::Hex(0xFFFFFFFF) : fg;
        const float cx = r.CX(), cy = r.CY();
        if (id == 1) {
            draw_.FillRect({cx - 5.f, cy - .5f, 10.f, 1.f}, glyph);
        } else if (id == 2) {
            if (windowMaximized_) {
                draw_.StrokeRound({cx - 3.f, cy - 5.f, 8.f, 8.f}, 0.f, 1.f, glyph);
                draw_.FillRect({cx - 5.f, cy - 3.f, 8.f, 8.f}, fill);
                draw_.StrokeRound({cx - 5.f, cy - 3.f, 8.f, 8.f}, 0.f, 1.f, glyph);
            } else {
                draw_.StrokeRound({cx - 4.5f, cy - 4.5f, 9.f, 9.f}, 0.f, 1.f, glyph);
            }
        } else {
            draw_.Line({cx - 4.5f, cy - 4.5f}, {cx + 4.5f, cy + 4.5f}, 1.3f, glyph);
            draw_.Line({cx + 4.5f, cy - 4.5f}, {cx - 4.5f, cy + 4.5f}, 1.3f, glyph);
        }
    }
}

void Workbench::PaintTopBar(Renderer& renderer) {
    const auto card = theme_.ColorOf("surface.card", Color{});
    const auto base = theme_.ColorOf("surface.base", Color{});
    const auto line = theme_.ColorOf("stroke.subtle", Color{});
    draw_.FillRect(topRect_, card);
    draw_.FillRect({topRect_.x, topRect_.B() - 1, topRect_.w, 1}, line);
    draw_.FillRect({topRect_.x + 265, topRect_.y + 10, 1, 20}, line);
    if (!btnRefresh_.Bounds().Empty()) {
        const float left = btnNew_.Bounds().Empty() ? btnRefresh_.Bounds().x : btnNew_.Bounds().x;
        const Rect actions{left - 6.f, topRect_.y + 4.f, btnDelete_.Bounds().R() - left + 12.f, 32.f};
        draw_.FillRound(actions, 7.f, base);
        draw_.StrokeRound(actions, 7.f, 1.f, line.WithAlpha(.7f));
    }
    for (auto* control : topButtons_) control->Paint(renderer, draw_, control->Style());
}

void Workbench::PaintTabs(Renderer& renderer, const TabStrip& strip) {
    if (strip.terminal) firstTermTab_ = strip.first;
    else firstFileTab_ = strip.first;
    const auto bg = Color::Hex(dark_ ? 0xFF17191D : 0xFFE6EAF0);
    const auto normal = theme_.ColorOf("tabview.fg", Color{});
    const auto selected = theme_.ColorOf("tabview.fg.selected", Color{});
    const auto accent = theme_.ColorOf("surface.accent", Color{});
    const auto surface = strip.terminal ? ActiveTerm().Background() : theme_.ColorOf("surface.base", Color{});
    const auto line = bg.Mix(selected, dark_ ? .14f : .12f);
    const auto hover = theme_.ColorOf("tabview.bg.hover", Color{});
    const auto buttonHover = selected.WithAlpha(dark_ ? .14f : .09f);
    const float scale = renderer.Scale();
    const float px = 1.f / scale;
    const auto snap = [scale](float v) { return std::round(v * scale) / scale; };
    const auto bar = Rect::LTRB(strip.bar.x, strip.bar.y, strip.terminal ? bottomRect_.R() : strip.bar.R(),
                                snap(strip.bar.B()));
    draw_.FillRect(bar, bg);
    draw_.FillRect({bar.x, bar.B() - px, bar.w, px}, line);
    draw_.PushClip(bar);
    if (strip.first < strip.end) {
        const auto r = strip.Tab(strip.active);
        const auto face = Rect::LTRB(snap(r.x), snap(r.y), snap(r.R()), bar.B());
        // 在栏内补直下沿。向下延伸再裁剪会在导航按钮局部重绘时越界。
        const auto fillTab = [&](Rect box, float radius, Color color) {
            draw_.FillRound(box, radius, color);
            draw_.FillRect({box.x, bar.B() - radius, box.w, radius}, color);
        };
        const float radius = snap(8.f);
        fillTab(face, radius, line);
        fillTab(face.Deflate({px, px, px, 0}), radius - px, surface);

        // 两侧反向圆弧把竖边接到栏底的单像素分隔线。
        const float bend = snap(kTabGap);
        const float y = bar.B() - px - bend;
        draw_.FillRect({face.x - bend, y, face.w + 2 * bend, bend + px}, surface);
        const auto join = [&](float x, float angle) {
            draw_.Circle({x, y}, bend, bg);
            draw_.Arc({x, y}, bend + px * .5f, angle, 90.f, px, line);
        };
        join(face.x - bend, 0.f);
        join(face.R() + bend, 90.f);

        auto& indicator = strip.terminal ? termIndicator_ : fileIndicator_;
        const auto id = strip.terminal ? termTabs_[strip.active]->id : fileTabs_[strip.active]->id;
        // 标签主体和命中区域立即切换。仅选中项变化时移动强调线，窗口缩放直接对齐。
        if (settings_.animations && indicator.tabId && indicator.tabId != id)
            indicator.center.Set(face.CX(), .18f, curves::decelerateMin);
        else if (indicator.center.Target() != face.CX())
            indicator.center.Jump(face.CX());
        indicator.tabId = id;
        const float mark = snap(std::min(36.f, face.w * .45f));
        draw_.FillRound({snap(indicator.center.Value() - mark * .5f), face.y, mark, snap(2.f)}, 1.5f, accent);
    }
    const auto spec = UiText(theme_, renderer);
    for (int i = strip.first; i < strip.end; ++i) {
        const auto r = strip.Tab(i);
        const bool active = i == strip.active;
        const bool hot = hotTab_.OnTab(strip.terminal, i);
        const float x = snap(r.x), right = snap(r.R()), cy = snap(r.CY());
        if (!active) {
            if (i > strip.first && i - 1 != strip.active)
                draw_.FillRect({snap(r.x - kTabGap * .5f), cy - 7.f, px, 14.f}, line);
            if (!strip.terminal && fileTabs_[i].get() == otherFile_)
                draw_.FillRound(r, 6.f, accent.WithAlpha(.11f));
            if (hot) draw_.FillRound(r, 6.f, hover);
        }
        if (active && tabDrag_ && tabDrag_->moved && tabDrag_->terminal == strip.terminal)
            draw_.StrokeRound(r.Inflate(-2), 6, 1.5f, accent);

        const auto close = strip.Close(i);
        const bool showClose = !close.Empty() && (active || hot);
        const bool showIcon = r.w >= (strip.terminal ? 100.f : 88.f);
        const float iconX = x + 14.f;
        const float textX = showIcon ? iconX + 21.f : x + 13.f;
        const float textW = (close.Empty() ? right - 10.f : close.x - 3.f) - textX;
        const auto icon = active ? accent : normal;
        auto fg = active ? selected : normal;
        std::wstring title;
        if (strip.terminal) {
            title = termTabs_[i]->title;
            if (showIcon) {
                draw_.Line({iconX + 1, cy - 5}, {iconX + 6, cy}, 1.6f, icon);
                draw_.Line({iconX + 6, cy}, {iconX + 1, cy + 5}, 1.6f, icon);
                draw_.FillRect({iconX + 7, cy + 4, 7, 1.5f}, icon);
            }
        } else {
            const auto& tab = *fileTabs_[i];
            const auto& cur = tab.view->Current();
            const auto& path = cur ? cur->path : tab.requested;
            title = FolderTabTitle(path);
            const auto git = IsVirtualFolder(path) ? GitStatus::None : GitStatusForPath(path);
            fg = GitStatusColor(git, dark_, fg);
            if (showIcon) {
                if (path == kRecycleBinPath) {
                    draw_.StrokeRound({iconX + 2, cy - 4, 10, 10}, 1, 1, icon);
                    draw_.FillRect({iconX, cy - 5, 14, 1}, icon);
                    draw_.FillRect({iconX + 5, cy - 7, 4, 2}, icon);
                    for (float dx : {5.f, 8.f}) draw_.FillRect({iconX + dx, cy - 2, 1, 6}, icon);
                } else if (path == kComputerPath) {
                    draw_.StrokeRound({iconX + .5f, cy - 5.5f, 13.f, 9.f}, 1.f, 1.f, icon);
                    draw_.FillRect({iconX + 6, cy + 3, 2, 2}, icon);
                    draw_.FillRect({iconX + 3, cy + 5, 8, 1}, icon);
                } else {
                    const auto back = Color::Hex(dark_ ? 0xFFE8A139 : 0xFFC17B12);
                    draw_.FillRect({iconX, cy - 6, 6, 3}, back);
                    draw_.FillRect({iconX, cy - 4, 14, 10}, back);
                    draw_.FillRect({iconX, cy - 2, 14, 8}, Color::Hex(dark_ ? 0xFFFFD36F : 0xFFF1AC2E));
                }
                if (git != GitStatus::None) draw_.Circle({iconX + 16.f, cy + 4.f}, 2.f, fg);
            }
        }
        if (strip.terminal && renderer.TextBounds(renderer.AddText(title, spec)).w > textW)
            title = L"PS " + std::to_wstring(termTabs_[i]->id);
        const auto id = FitTitle(renderer, title, spec, textW);
        const float h = renderer.TextBounds(id).h;
        draw_.PushClip({textX, r.y, textW, r.h});
        draw_.Text(id, {textX, snap(cy - h * .5f), textW, h}, fg);
        draw_.PopClip();
        if (showClose) {
            const bool over = hot && hotTab_.part == TabHit::Close;
            if (over) draw_.FillRound(close, 4.f, buttonHover);
            const auto ink = over ? selected : normal;
            const float cx = snap(close.CX());
            draw_.Line({cx - 3.5f, cy - 3.5f}, {cx + 3.5f, cy + 3.5f}, 1.2f, ink);
            draw_.Line({cx + 3.5f, cy - 3.5f}, {cx - 3.5f, cy + 3.5f}, 1.2f, ink);
        }
    }
    const auto button = [&](Rect r, TabHit::Part part, bool enabled) {
        if (r.Empty()) return;
        const bool over = enabled && hotTab_.terminal == strip.terminal && hotTab_.part == part;
        if (over) draw_.FillRound(r, 5.f, buttonHover);
        const auto ink = !enabled ? normal.WithAlpha(.4f) : over ? selected : normal;
        const float x = snap(r.CX()), y = snap(r.CY());
        if (part == TabHit::Add) {
            draw_.Line({x - 5, y}, {x + 5, y}, 1.35f, ink);
            draw_.Line({x, y - 5}, {x, y + 5}, 1.35f, ink);
        } else {
            const float d = part == TabHit::Next ? 2.f : -2.f;
            draw_.Line({x - d, y - 4}, {x + d, y}, 1.3f, ink);
            draw_.Line({x + d, y}, {x - d, y + 4}, 1.3f, ink);
        }
    };
    button(strip.plus, TabHit::Add, true);
    button(strip.previous, TabHit::Previous, strip.active > 0);
    button(strip.next, TabHit::Next, strip.active + 1 < strip.count);
    draw_.PopClip();
}

void Workbench::PaintTerminal(Renderer& renderer) {
    if (terminalRect_.Empty()) return;
    const float px = 1.f / renderer.Scale();
    draw_.FillRound(terminalRect_.Inflate(px), 4.f + px, theme_.ColorOf("stroke.subtle", Color{}));
    draw_.FillRect(terminalRect_.WithHeight(4.f), ActiveTerm().Background());
    ActiveTerm().Paint(renderer, draw_);
    const auto strip = ComputeTabs(true);
    PaintTabs(renderer, strip);
    const std::wstring status = ActiveTerm().StatusText();
    const float leftBound = strip.plus.Empty() ? strip.bar.R() : strip.plus.R() + 12.f;
    const float rightBound = bottomRect_.R() - 48.f;
    if (!status.empty() && rightBound - leftBound > 110.f) {
        auto spec = UiText(theme_, renderer, 11);
        spec.align = 2;
        spec.ellipsis = true;
        const float maxW = rightBound - leftBound;
        const auto id = renderer.AddText(status, spec, maxW);
        const float h = renderer.TextBounds(id).h;
        draw_.Text(id, {leftBound, strip.plus.CY() - h * .5f, maxW, h}, theme_.ColorOf("text.tertiary", Color{}));
    }
}

void Workbench::PaintTooltip(Renderer& renderer) {
    if (!tooltipVisible_ || tooltipText_.empty() || tooltipAnchor_.Empty() || bounds_.Empty()) return;
    auto spec = UiText(theme_, renderer);
    spec.lineHeight = 16;
    spec.wrap = true;
    const float maxTextW = std::min(340.f, std::max(80.f, bounds_.w - 24.f));
    const auto handle = renderer.AddText(tooltipText_, spec, maxTextW);
    const auto textBounds = renderer.TextBounds(handle);
    const float width = std::min(maxTextW + 18.f, std::max(80.f, textBounds.w + 18.f));
    const float height = std::max(26.f, textBounds.h + 10.f);
    const float gap = 6.f;
    float x = tooltipAnchor_.x + (tooltipAnchor_.w - width) * .5f;
    float y = tooltipAnchor_.y - gap - height;
    if (tooltipPlacement_ == 0) y = tooltipAnchor_.B() + gap;
    else if (tooltipPlacement_ == 2) {
        x = tooltipAnchor_.R() + gap;
        y = tooltipAnchor_.y + (tooltipAnchor_.h - height) * .5f;
    } else if (tooltipPlacement_ == 3) {
        x = tooltipAnchor_.x - gap - width;
        y = tooltipAnchor_.y + (tooltipAnchor_.h - height) * .5f;
    }
    x = std::clamp(x, bounds_.x + 8.f, std::max(bounds_.x + 8.f, bounds_.R() - width - 8.f));
    y = std::clamp(y, bounds_.y + 8.f, std::max(bounds_.y + 8.f, bounds_.B() - height - 8.f));
    tooltipRect_ = {x, y, width, height};
    const auto bg = theme_.ColorOf("tooltip.bg", dark_ ? Color::Hex(0xFF2B2B2B) : Color::Hex(0xFFFFFFFF));
    const auto fg = theme_.ColorOf("tooltip.fg", dark_ ? Color::Hex(0xFFFFFFFF) : Color::Hex(0xFF1B1B1B));
    const auto stroke = theme_.ColorOf("tooltip.stroke", dark_ ? Color::Hex(0xFF3D3D3D) : Color::Hex(0xFFE0E0E0));
    draw_.FillRound(tooltipRect_.Inflate(5.f), 8.f, Color::Black(.12f));
    draw_.FillRound(tooltipRect_, 4.f, bg);
    draw_.StrokeRound(tooltipRect_, 4.f, 1.f, stroke);
    draw_.Text(handle, {tooltipRect_.x + 9.f, tooltipRect_.y + 5.f, width - 18.f, textBounds.h}, fg);
}

void Workbench::PaintRow(Renderer& renderer, const PanelRow& row) {
    const auto primary = theme_.ColorOf("text.primary", Color{});
    const auto secondary = theme_.ColorOf("text.secondary", Color{});
    const auto muted = Color::Hex(dark_ ? 0xFFAAAFB9 : 0xFF626B77);
    const auto disabled = primary.WithAlpha(dark_ ? .40f : .38f);
    const auto accent = theme_.ColorOf("surface.accent", Color{});
    const auto r = row.Bounds();
    const float scale = renderer.Scale();
    const auto snap = [scale](float v) { return std::round(v * scale) / scale; };
    const float cy = snap(r.CY());
    const bool header = row.type == PanelRow::Header;
    const bool closeOnly = row.type == PanelRow::Close;
    const auto key = row.Key();
    const bool hot = row.Clickable() && key == hotKey_ && r.Contains(mouse_);
    const auto close = row.CloseRect();
    const bool closeHot = hot && close.Contains(mouse_);
    const bool pressed = pressedRow_ && hot && pressedRowData_.Key() == key && pressedRowClose_ == closeHot;
    const float opacity = row.Clickable() ? panelHover_.Opacity(key, hot) : 0.f;
    const auto face = r.Deflate({0, 1, 0, 1});
    const bool pageTitle = row.type == PanelRow::PageTitle;
    const bool pageTab = row.type == PanelRow::PageTab;
    if (pageTitle || pageTab) {
        const float edge = pageTitle ? r.B() - 1.f / scale : r.y;
        draw_.FillRect(r, theme_.ColorOf(row.strong ? "surface.card" : "surface.base", Color{}));
        draw_.FillRect({r.x, snap(edge), r.w, 1.f / scale}, primary.WithAlpha(.14f));
    }
    if (!closeOnly && !pageTitle && (opacity > 0 || pressed)) {
        const float alpha = pressed && !closeHot ? .11f : (dark_ ? .075f : .052f) * opacity;
        draw_.FillRound(face, 5.f, primary.WithAlpha(alpha));
    }
    if (row.strong && !pageTab) {
        draw_.FillRound(face, 5.f, accent.WithAlpha(dark_ ? .14f : .10f));
        draw_.FillRound({r.x, cy - 8, 3, 16}, 1.5f, accent);
    }
    if (!close.Empty() && (hot || closeOnly || pageTitle)) {
        if (closeHot) draw_.FillRound(close.Inflate(-1), 4, primary.WithAlpha(pressed ? .15f : .08f));
        const auto ink = closeHot ? primary : secondary;
        const float x = snap(close.CX());
        draw_.Line({x - 4, cy - 4}, {x + 4, cy + 4}, 1.2f, ink);
        draw_.Line({x - 4, cy + 4}, {x + 4, cy - 4}, 1.2f, ink);
    }
    if (closeOnly) return;

    auto label = [&](uint32_t id, float x, Color ink, float top = -1.f) {
        const auto size = renderer.TextBounds(id);
        draw_.Text(id, {snap(x), snap(top >= 0 ? top : cy - size.h * .5f), size.w, size.h}, ink);
    };
    auto spec = UiText(theme_, renderer);
    if (pageTitle) {
        label(FitTitle(renderer, row.text, spec, close.x - r.x - 16), r.x + 12, primary);
        return;
    }
    if (pageTab) {
        auto id = renderer.AddText(row.text, spec);
        if (renderer.TextBounds(id).w > r.w - 4) {
            if (r.w <= 34) SetUiFont(spec, 11.f, renderer);
            id = FitTitle(renderer, row.trailing, spec, r.w - 3);
        }
        if (row.strong) draw_.FillRect({r.x, snap(r.y), r.w, 2}, accent);
        label(id, r.CX() - renderer.TextBounds(id).w * .5f, row.strong ? accent : hot ? primary : secondary);
        return;
    }
    if (header) {
        if (row.rect.y > row.scroll->Bounds().y + kPanelInset)
            draw_.FillRect({r.x + 7, snap(r.y - kSectionGap * .5f), r.w - 14, 1.f / scale},
                           primary.WithAlpha(dark_ ? .11f : .095f));
        const float x = snap(r.x + 9);
        const auto ink = hot ? primary : secondary;
        const auto marker = accent.WithAlpha(hot ? 1.f : .72f);
        draw_.FillRound({r.x, cy - 7, 3, 14}, 1.5f, marker);
        if (row.collapsed) {
            draw_.Line({x - 1, cy - 4}, {x + 3, cy}, 1.35f, ink);
            draw_.Line({x + 3, cy}, {x - 1, cy + 4}, 1.35f, ink);
        } else {
            draw_.Line({x - 3, cy - 1}, {x + 1, cy + 3}, 1.35f, ink);
            draw_.Line({x + 1, cy + 3}, {x + 5, cy - 1}, 1.35f, ink);
        }
        const auto badgeRight = close.Empty() ? r.R() - 8 : close.x - 4;
        const auto titleW = std::max(8.f, badgeRight - (r.x + 24) - (row.trailing.empty() ? 0.f : 30.f));
        label(FitTitle(renderer, row.text, spec, titleW), r.x + 24, primary);
        if (!row.trailing.empty()) {
            TextSpec count = spec;
            SetUiFont(count, 11, renderer);
            const auto id = renderer.AddText(row.trailing, count);
            const auto box = renderer.TextBounds(id);
            const Rect badge{badgeRight - box.w - 18, cy - 9, box.w + 18, 18};
            draw_.FillRound(badge, 9, accent.WithAlpha(dark_ ? .16f : .10f));
            label(id, badge.x + 9, secondary);
        }
        return;
    }

    const bool change = row.type == PanelRow::Change;
    const bool commit = row.type == PanelRow::Commit;
    const bool retry = row.type == PanelRow::RemoteRetry;
    const bool drive = row.type == PanelRow::Drive;
    const bool tall = r.h > kRowH + 1;
    Color fg = row.type == PanelRow::Info || commit ? secondary : primary;
    if (row.type == PanelRow::Branch) fg = accent;
    if (!change) fg = GitStatusColor(row.git, dark_, fg);
    if (retry) fg = Color::Hex(dark_ ? 0xFFFF9B94 : 0xFFC42B1C);
    if (!row.enabled) fg = disabled;
    const float cx = snap(r.x + 18);
    float textX = r.x + 36;
    if (change) {
        TextSpec code;
        code.family = L"Consolas";
        code.size = 12;
        const auto id = renderer.AddText(row.trailing, code);
        label(id, cx - renderer.TextBounds(id).w * .5f, GitStatusColor(row.git, dark_, muted));
    } else if (commit) {
        draw_.Circle({cx, cy}, 3.f, muted);
    } else if (row.type == PanelRow::Branch) {
        draw_.Line({cx - 4, cy - 5}, {cx - 4, cy + 5}, 1.4f, fg);
        draw_.Line({cx - 4, cy + 2}, {cx + 4, cy - 2}, 1.4f, fg);
        draw_.Circle({cx - 4, cy - 5}, 2.f, fg);
        draw_.Circle({cx - 4, cy + 5}, 2.f, fg);
        draw_.Circle({cx + 4, cy - 2}, 2.f, fg);
    } else if (row.glyph && !iconFamily_.empty()) {
        auto ink = muted;
        if (row.strong || row.type == PanelRow::RemoteNew || row.type == PanelRow::Path || row.type == PanelRow::Tagged) ink = accent;
        switch (row.glyph) {
        case 0xE896: case 0xEB9F: ink = Color::Hex(dark_ ? 0xFF68D4C1 : 0xFF067969); break;
        case 0xE8D6: case 0xE714: ink = Color::Hex(dark_ ? 0xFFC0ADFF : 0xFF7456AC); break;
        case 0xE734: case 0xE735: ink = Color::Hex(dark_ ? 0xFFFFD36F : 0xFFA46300); break;
        case 0xEDA2: ink = muted; break;
        }
        if (retry || !row.enabled) ink = fg;
        TextSpec icon;
        icon.family = iconFamily_;
        icon.size = 16;
        const auto id = renderer.AddText(std::wstring(1, wchar_t(row.glyph)), icon);
        label(id, cx - renderer.TextBounds(id).w * .5f, ink);
    } else {
        textX = r.x + 12;
    }
    float right = close.Empty() ? r.R() - 8 : close.x - 4;
    const float textWidth = std::max(8.f, right - textX);
    if (row.type == PanelRow::Tagged) {
        spec.lineHeight = 17;
        label(FitTitle(renderer, row.text, spec, textWidth), textX, fg, r.y + 3);
        label(FitTitle(renderer, row.trailing, spec, textWidth), textX, accent, r.y + 20);
        return;
    }
    if (drive) {
        spec.lineHeight = kDriveLineH;
        const auto title = FitTitle(renderer, row.text, spec, textWidth, row.text.rfind(L" ("));
        if (row.used < 0) {
            label(title, textX, fg);
            return;
        }
        label(title, textX, fg, r.y + kDrivePad);
        SetUiFont(spec, 11, renderer);
        auto space = renderer.AddText(row.detail, spec);
        if (renderer.TextBounds(space).w > textWidth) space = renderer.AddText(row.trailing, spec);
        label(space, textX, secondary, r.y + kDrivePad + kDriveLineH);
        DrawDriveUsage(draw_, {textX, snap(r.B() - kDrivePad - kDriveBarH), textWidth, kDriveBarH},
                       row.used, secondary, accent);
        return;
    }
    const float primaryY = tall ? r.y + 7 : cy - renderer.TextBounds(renderer.AddText(row.text, spec)).h * .5f;
    if (tall && (row.type == PanelRow::RemoteConn || row.type == PanelRow::GitHubRepo ||
                 row.type == PanelRow::CloneStatus || retry)) {
        label(FitTitle(renderer, row.text, spec, textWidth), textX, fg, primaryY);
        TextSpec detailSpec = spec;
        SetUiFont(detailSpec, 11, renderer);
        const auto& detail = row.trailing.empty() ? row.detail : row.trailing;
        label(FitTitle(renderer, detail, detailSpec, textWidth), textX, secondary, r.y + 24);
        return;
    }
    if (!row.trailing.empty() && !change) {
        TextSpec hint;
        hint.family = commit ? L"Consolas" : spec.family;
        SetUiFont(hint, retry || commit ? 12.f : 11.f, renderer);
        const auto id = renderer.AddText(row.trailing, hint);
        const float x = right - renderer.TextBounds(id).w;
        const float required = commit ? 80.f : renderer.TextBounds(renderer.AddText(row.text, spec)).w;
        if (retry || x - textX >= required + 8) {
            label(id, x, !row.enabled ? disabled : retry ? accent : muted);
            right = x - 8;
        }
    }
    label(FitTitle(renderer, row.text, spec, std::max(8.f, right - textX)), textX, fg,
          tall ? primaryY : cy - renderer.TextBounds(renderer.AddText(row.text, spec)).h * .5f);
}

void Workbench::PaintRemoteDialog(Renderer& renderer) {
    const auto accent = theme_.ColorOf("surface.accent", Color{});
    const auto overlay = theme_.ColorOf("surface.overlay", Color{});
    const auto line = theme_.ColorOf("stroke.subtle", Color{});
    const auto primary = theme_.ColorOf("text.primary", Color{});
    const auto tertiary = theme_.ColorOf("text.tertiary", Color{});
    draw_.FillRound({remoteDialogRect_.x, remoteDialogRect_.y + 2, remoteDialogRect_.w, remoteDialogRect_.h}, 8, Color::Black(.14f));
    draw_.FillRound(remoteDialogRect_, 8, overlay);
    draw_.StrokeRound(remoteDialogRect_, 8, 1, line);
    if (githubDialog_) {
        const auto r = remoteDialogRect_;
        const auto label = [&](const std::wstring& text, float dy, float size, Color ink, float reserve = 0) {
            const float width = r.w - 44 - reserve;
            const auto id = FitTitle(renderer, text, UiText(theme_, renderer, size), width);
            draw_.Text(id, {r.x + 22, r.y + dy, width, renderer.TextBounds(id).h}, ink);
        };
        label(cloneDialog_ ? L"克隆 GitHub 仓库" : L"打开 GitHub 仓库", 18, 18, primary);
        if (showingClone_) {
            label(cloneTarget_, 53, 16, primary);
            label(cloneUpdate_.message, 84, 13, primary);
            if (cloneUpdate_.percent >= 0) {
                const Rect track{r.x + 22, r.y + 111, r.w - 44, 4};
                draw_.FillRound(track, 2, tertiary.WithAlpha(.18f));
                if (cloneUpdate_.percent > 0)
                    draw_.FillRound(track.WithWidth(track.w * cloneUpdate_.percent / 100.f), 2,
                                    theme_.ColorOf("surface.accent", primary));
            }
            label(cloneUpdate_.path.empty() ? cloneDirectory_ : cloneUpdate_.path, 124, 12, primary);
            if (!cloneUpdate_.measurements.empty()) label(cloneUpdate_.measurements, 149, 12, tertiary);
            if (cloneUpdate_.unverified)
                label(L"GitHub 直连不可用，无法核对镜像的提交。运行仓库内的程序前请检查来源。",
                      178, 12, Color::Hex(dark_ ? 0xFFFFCE85 : 0xFF8A4B00));
            else label(cloning_ ? L"可在 GitHub 面板查看进度，关闭工作台会取消克隆。" :
                                  L"远程 origin 已设置为 GitHub 官方地址。", 178, 12, tertiary);
        } else {
            remoteTarget_.Paint(renderer, draw_, remoteTarget_.Style());
            label(L"克隆到", 102, 12, tertiary);
            label(cloneDirectory_, 123, 13, primary, 112);
            label(settings_.mirrors ? L"自动测速：github.com、gh-proxy.org、ghfast.top" : L"仅直连 github.com",
                  155, 12, tertiary);
            if (!remoteError_.empty()) label(remoteError_, 180, 12, Color::Hex(dark_ ? 0xFFFF9B94 : 0xFFC42B1C));
            else label(L"克隆整个公开仓库，在所选目录下新建同名文件夹并检出默认分支。", 180, 12, tertiary);
        }
        for (auto* button : githubButtons_)
            if (!button->Bounds().Empty()) button->Paint(renderer, draw_, button->Style());
        return;
    }
    const auto title = UiText(theme_, renderer, 14);
    const auto tid = renderer.AddText(L"新建 SFTP 连接", title, remoteDialogRect_.w - 32);
    draw_.Text(tid, {remoteDialogRect_.x + 16, remoteDialogRect_.y + 14, remoteDialogRect_.w - 32, 22}, primary);
    draw_.FillRect({remoteDialogRect_.x + 16, remoteDialogRect_.y + 40, remoteDialogRect_.w - 32, 1}, line);
    const auto label = UiText(theme_, renderer, 11);
    {
        const auto serverId = renderer.AddText(L"服务器", label, 80);
        draw_.Text(serverId, {remoteDialogRect_.x + 16, remoteDialogRect_.y + 32, 80, 14}, tertiary);
        const auto passId = renderer.AddText(L"密码", label, 80);
        draw_.Text(passId, {remoteDialogRect_.x + 16, remoteDialogRect_.y + 78, 80, 14}, tertiary);
    }
    remoteTarget_.Paint(renderer, draw_, remoteTarget_.Style());
    remotePassword_.Paint(renderer, draw_, remotePassword_.Style());
    auto foot = label;
    foot.ellipsis = true;
    const std::wstring tip = remoteError_.empty() ? L"Tab 切换字段   Enter 连接   Esc 取消" : remoteError_;
    const auto fid = renderer.AddText(tip, foot, remoteDialogRect_.w - 32);
    draw_.Text(fid, {remoteDialogRect_.x + 16, remoteDialogRect_.B() - 28, remoteDialogRect_.w - 32, 18},
               remoteError_.empty() ? tertiary : Color::Hex(dark_ ? 0xFFFF9B94 : 0xFFC42B1C));
}

void Workbench::PaintSplitter(Renderer&, int kind, const xgui::Rect& rect) {
    if (rect.Empty()) return;
    const bool active = dragKind_ == kind;
    const bool hot = hotSplit_ == kind;
    const auto accent = theme_.ColorOf("surface.accent", Color{});
    const auto line = theme_.ColorOf("stroke.subtle", Color{});
    if (active || hot) draw_.FillRect(rect, accent.WithAlpha(active ? .24f : .14f));
    const Color handle = (active || hot) ? accent : theme_.ColorOf("text.tertiary", Color{}).WithAlpha(.6f);
    if (kind == 3) {
        draw_.FillRound({rect.CX() - 22, rect.CY() - 1.5f, 44, 3}, 1.5f, handle);
        draw_.FillRect({rect.x, rect.y, rect.w, 1}, line);
    } else {
        draw_.FillRound({rect.CX() - 1.5f, rect.CY() - 22, 3, 44}, 1.5f, handle);
        if (kind == 1) draw_.FillRect({rect.x, rect.y, 1, rect.h}, line);
        else draw_.FillRect({rect.R() - 1, rect.y, 1, rect.h}, line);
    }
}

void Workbench::PaintPalette(Renderer& renderer) {
    const auto accent = theme_.ColorOf("surface.accent", Color{});
    const auto overlay = theme_.ColorOf("surface.overlay", Color{});
    const auto line = theme_.ColorOf("stroke.subtle", Color{});
    const auto primary = theme_.ColorOf("text.primary", Color{});
    const auto tertiary = theme_.ColorOf("text.tertiary", Color{});
    const auto disabled = theme_.ColorOf("text.disabled", Color{});
    draw_.FillRound({paletteRect_.x, paletteRect_.y + 2, paletteRect_.w, paletteRect_.h}, 8, Color::Black(.14f));
    draw_.FillRound(paletteRect_, 8, overlay);
    draw_.StrokeRound(paletteRect_, 8, 1, line);
    paletteInput_.Paint(renderer, draw_, paletteInput_.Style());
    const float listY = paletteRect_.y + 54.f;
    draw_.FillRect({paletteRect_.x + 12, paletteRect_.y + 49, paletteRect_.w - 24, 1}, line);
    const int shown = std::clamp(static_cast<int>(paletteItems_.size()), 1, kPaletteRows);
    const int scroll = std::max(0, paletteActive_ - (shown - 1));
    const auto body = UiText(theme_, renderer);
    if (!tagTarget_.empty()) {
        auto spec = body;
        const Rect row{paletteRect_.x + 6, listY, paletteRect_.w - 12, 30};
        draw_.FillRound(row, 4, accent.WithAlpha(.12f));
        const auto title = (tagSave_.valid() ? L"正在保存…  " : L"保存标签  ·  ") + FolderTabTitle(tagTarget_);
        draw_.Text(FitTitle(renderer, title, spec, row.w - 24), row.Deflate({12, 5, 12, 5}), primary);
        SetUiFont(spec, 11, renderer);
        const auto hint = tagError_.empty() ? L"逗号分隔多个标签，清空可移除   Enter 保存   Esc 取消" : tagError_;
        draw_.Text(FitTitle(renderer, hint, spec, row.w - 12), {row.x + 6, row.B() + 5, row.w - 12, 18}, tertiary);
        return;
    }
    draw_.PushClip({paletteRect_.x + 4, listY, paletteRect_.w - 8, shown * kPaletteRowH});
    for (int r = 0; r < shown; ++r) {
        const int index = scroll + r;
        if (index >= static_cast<int>(paletteItems_.size())) break;
        const auto& action = *paletteItems_[index];
        const Rect row{paletteRect_.x + 6, listY + r * kPaletteRowH, paletteRect_.w - 12, kPaletteRowH - 2};
        if (index == paletteActive_) {
            draw_.FillRound(row, 4, accent.WithAlpha(.12f));
            draw_.FillRound({row.x, row.y + 4, 3, row.h - 8}, 1.5f, accent);
        }
        const bool enabled = action.enabled && action.enabled();
        auto spec = body;
        spec.ellipsis = true;
        const auto id = renderer.AddText(action.title, spec, std::max(1.f, row.w - 130));
        draw_.Text(id, {row.x + 12, row.y + 5, std::max(1.f, row.w - 130), 20}, enabled ? primary : disabled);
        const std::wstring shortcut = ShortcutLabel(action.key);
        if (!shortcut.empty()) {
            SetUiFont(spec, 11, renderer);
            spec.align = 2;
            const auto sid = renderer.AddText(shortcut, spec, 104);
            draw_.Text(sid, {row.R() - 114, row.y + 6, 100, 18}, tertiary);
        }
    }
    draw_.PopClip();
    draw_.FillRect({paletteRect_.x + 12, paletteRect_.B() - 32, paletteRect_.w - 24, 1}, line);
    const auto foot = UiText(theme_, renderer, 11);
    const auto hint = renderer.AddText(L"↑↓ 选择   Enter 执行   Esc 关闭", foot, paletteRect_.w - 24);
    draw_.Text(hint, {paletteRect_.x + 12, paletteRect_.B() - 22, paletteRect_.w - 24, 16}, tertiary);
}

void Workbench::LayoutSettings(Renderer& renderer, float offset) {
    const auto arrange = [&](Control& control, Rect box) {
        control.Style();
        control.Measure({box.w, box.h}, &renderer);
        control.Arrange(box);
    };
    compactSettings_ = bounds_.h < 600 || bounds_.w < 900;
    const bool compact = compactSettings_;
    const float rail = compact ? 160.f : std::clamp(std::round(bounds_.w * .19f), 192.f, 248.f);
    const float gap = compact ? 20.f : 44.f;
    const float width = std::min(808.f, bounds_.w - rail - gap * 2);
    const float x = std::round(rail + (bounds_.w - rail - width) * .5f);
    const float y = captionRect_.B() + (compact ? 18 : 46) + offset;
    settingsRect_ = {x, y, width, bounds_.B() - y};
    for (auto* control : settingsControls_) control->Arrange({});
    arrange(settingsClose_, {16, captionRect_.B() + 8, 128, 32});
    for (int i = 0; i < 4; ++i)
        arrange(settingsNav_[i], {14, captionRect_.B() + (compact ? 102 : 124) + 44.f * i, rail - 28, 38});
    const float top = y + (compact ? 58 : 88);
    const float right = x + width - 20;
    settingRows_ = {};
    const auto row = [&](int i, float height) {
        const float ry = i == 0 ? top : settingRows_[i - 1].B() + (compact ? 6 : 10);
        return settingRows_[i] = {x, ry, width, height};
    };
    const auto toggle = [&](int i, Switch& control) {
        const auto r = row(i, compact ? 58.f : 78.f);
        arrange(control, {right - 40, r.CY() - 14, 40, 28});
    };
    if (settingsPage_ == SettingsPage::General) {
        const auto themes = row(0, compact ? 136.f : 188.f);
        const float tw = (width - 24) / 3;
        int i = 0;
        for (auto* button : {&settingsSystem_, &settingsLight_, &settingsDark_})
            arrange(*button, {x + (tw + 12) * i++, themes.y, tw, themes.h});
        toggle(1, settingsAnimations_);
        toggle(2, settingsGit_);
    } else if (settingsPage_ == SettingsPage::Files) {
        toggle(0, settingsMarquee_);
        toggle(1, settingsHidden_);
        toggle(2, settingsExtensions_);
        const auto sizes = row(3, compact ? 58.f : 78.f);
        const auto views = row(4, compact ? 58.f : 78.f);
        const float step = compact ? 78.f : 90.f;
        for (int i = 0; i < 4; ++i) {
            arrange(settingsSizes_[i], {right + 6 - (4 - i) * step, sizes.CY() - 16, step - 6, 32});
            arrange(settingsViews_[i], {right + 6 - (4 - i) * step, views.CY() - 16, step - 6, 32});
        }
    } else if (settingsPage_ == SettingsPage::GitHub) {
        const auto directory = row(0, compact ? 126.f : 148.f);
        arrange(settingsPick_, {x + 20, directory.B() - 50, 106, 32});
        arrange(settingsReset_, {x + 134, directory.B() - 50, 94, 32});
        toggle(1, settingsMirrors_);
        row(2, compact ? 78.f : 94.f);
    } else if (settingsPage_ == SettingsPage::About) {
        aboutViewport_ = {x, top, width, std::max(0.f, bounds_.B() - top - (compact ? 8.f : 16.f))};
        float cy = 0.f;
        aboutRects_[0] = {x, cy, width, compact ? 108.f : 148.f};
        cy += aboutRects_[0].h + (compact ? 8.f : 10.f);
        aboutRects_[1] = {x, cy, width, compact ? 60.f : 66.f};
        cy += aboutRects_[1].h + (compact ? 10.f : 12.f);
        aboutRects_[2] = {x, cy, width, 20.f};
        cy += 20.f + (compact ? 4.f : 6.f);
        for (int i = 0; i < 5; ++i) {
            aboutRects_[3 + i] = {x, cy, width, compact ? 44.f : 46.f};
            cy += aboutRects_[3 + i].h + 6.f;
        }
        cy += compact ? 2.f : 4.f;
        aboutRects_[8] = {x, cy, width, compact ? 44.f : 44.f};
        cy += aboutRects_[8].h + (compact ? 6.f : 8.f);
        aboutRects_[9] = {x, cy, width, compact ? 18.f : 20.f};
        cy += aboutRects_[9].h;
        aboutContentHeight_ = cy;
        aboutMaxScroll_ = std::max(0.f, aboutContentHeight_ - aboutViewport_.h);
        aboutScroll_ = std::clamp(aboutScroll_, 0.f, aboutMaxScroll_);
        if (aboutMaxScroll_ > .5f)
            for (auto& r : aboutRects_)
                if (!r.Empty()) r.w -= 14.f;
        const auto linkBox = [&](int index, Rect content, float bw) {
            const Rect screen{content.x, aboutViewport_.y + content.y - aboutScroll_, content.w, content.h};
            const Rect btn{screen.R() - 10.f - bw, screen.CY() - 14.f, bw, 28.f};
            arrange(aboutLinks_[index], btn.y >= aboutViewport_.y - .5f && btn.B() <= aboutViewport_.B() + .5f
                                             ? btn : Rect{});
        };
        for (int i = 0; i < 5; ++i) linkBox(i, aboutRects_[3 + i], compact ? 66.f : 78.f);
        const Rect card{aboutRects_[8].x, aboutViewport_.y + aboutRects_[8].y - aboutScroll_, aboutRects_[8].w,
                        aboutRects_[8].h};
        auto sentenceSpec = UiText(theme_, renderer, compact ? 12.f : 13.f);
        const float prefixW = renderer.TextBounds(renderer.AddText(kAboutPrefix, sentenceSpec)).w;
        sentenceSpec.weight = 600;
        const float linkW = renderer.TextBounds(renderer.AddText(L"开源项目", sentenceSpec)).w;
        const Rect linkBtn{card.x + 18.f + prefixW, card.CY() - 10.f, linkW, 20.f};
        arrange(aboutLinks_[5], linkBtn.y >= aboutViewport_.y - .5f && linkBtn.B() <= aboutViewport_.B() + .5f
                                     ? linkBtn : Rect{});
    }
}

void Workbench::PaintSettings(Renderer& renderer) {
    const auto card = theme_.ColorOf("surface.card", Color{});
    const auto line = theme_.ColorOf("stroke.subtle", Color{});
    const auto primary = theme_.ColorOf("text.primary", Color{});
    const auto secondary = theme_.ColorOf("text.secondary", Color{});
    const auto accent = theme_.ColorOf("surface.accent", Color{});
    const auto subtle = dark_ ? Color::Hex(0xFF23262C) : Color::Hex(0xFFF4F6FA);
    const bool compact = compactSettings_;
    const auto text = [&](const std::wstring& value, float x, float cy, float width, float size, Color ink,
                          bool strong = false) {
        auto spec = UiText(theme_, renderer, size);
        if (strong) spec.weight = 600;
        const auto id = FitTitle(renderer, value, spec, width);
        const float height = renderer.TextBounds(id).h;
        draw_.Text(id, {x, std::round(cy - height / 2), width, height}, ink);
    };
    const auto icon = [&](unsigned glyph, Rect r, Color ink, float size = 16.f) {
        if (iconFamily_.empty()) return;
        TextSpec spec{.family = iconFamily_, .size = size};
        const auto id = renderer.AddText(std::wstring(1, wchar_t(glyph)), spec);
        const float side = size + 4.f;
        draw_.Text(id, {std::round(r.CX() - side / 2), std::round(r.CY() - side / 2), side, side}, ink);
    };
    const auto badge = [&](Rect r, unsigned glyph, Color ink) {
        draw_.FillRound(r, 9, ink.WithAlpha(dark_ ? .16f : .10f));
        draw_.StrokeRound(r, 9, 1, ink.WithAlpha(.10f));
        icon(glyph, r, ink);
    };
    const auto box = [&](Rect r, float radius = 10.f) {
        draw_.FillRound(r, radius, card);
        draw_.StrokeRound(r, radius, 1, line);
    };
    const float rail = settingsNav_[0].Bounds().R() + 14;
    draw_.FillRect({0, captionRect_.B(), rail, bounds_.h - captionRect_.B()},
                   Color::Hex(dark_ ? 0xFF1F2125 : 0xFFF3F5F9));
    draw_.FillRect({rail, captionRect_.B(), 1, bounds_.h - captionRect_.B()}, line);
    const float headingY = settingsNav_[0].Bounds().y - 30;
    icon(0xE713, {24, headingY - 10, 20, 20}, accent, 18.f);
    text(L"设置", 52, headingY, rail - 68, 22, primary, true);
    constexpr unsigned glyphs[]{0xE713, 0xE8B7, 0xE8B5, 0xE946};
    const auto page = static_cast<size_t>(settingsPage_);
    for (size_t i = 0; i < settingsNav_.size(); ++i) {
        const auto r = settingsNav_[i].Bounds();
        if (page == i) {
            draw_.FillRound(r, 8, accent.WithAlpha(dark_ ? .20f : .11f));
            draw_.FillRound({r.x, r.CY() - 9, 3, 18}, 1.5f, accent);
        }
        if (!iconFamily_.empty()) {
            TextSpec glyphSpec{.family = iconFamily_, .size = 16};
            const auto id = renderer.AddText(std::wstring(1, wchar_t(glyphs[i])), glyphSpec);
            draw_.Text(id, {r.x + 14, r.CY() - renderer.TextBounds(id).h / 2, 20, 20}, page == i ? accent : secondary);
        }
        text(kSettingsPages[i], r.x + (iconFamily_.empty() ? 16 : 44), r.CY(), r.w - 48, 13,
             page == i ? primary : secondary, page == i);
    }
    const auto [x, y, w, h] = settingsRect_;
    constexpr const wchar_t* hints[]{L"选择工作台的外观和交互方式", L"设置文件列表的显示方式和选择行为",
                                     L"管理公开仓库的克隆位置和连接方式", L"应用信息与核心组件"};
    text(kSettingsPages[page], x, y + 14, w, compact ? 23.f : 29.f, primary, true);
    const float hintY = y + (compact ? 40 : 52);
    text(hints[page], x, hintY, w - 132, compact ? 12.f : 13.f, secondary);
    if (settingsPage_ != SettingsPage::About) {
        const float pillW = 98.f;
        const Rect pill{x + w - pillW, hintY - 13, pillW, 26};
        draw_.FillRound(pill, 13, subtle);
        draw_.StrokeRound(pill, 13, 1, line);
        icon(0xE73E, {pill.x + 7, pill.CY() - 7, 14, 14}, accent, 10.f);
        text(L"自动保存", pill.x + 23, pill.CY(), pillW - 28, 11, secondary);
    }
    const auto label = [&](int i, const wchar_t* title, const wchar_t* hint, unsigned glyph, bool choices = false) {
        const auto r = settingRows_[i];
        badge({r.x + 16, r.CY() - 17, 34, 34}, glyph, accent);
        const float textX = r.x + 64;
        const float width = (choices ? settingsSizes_[0].Bounds().x - textX - 14 : r.w - 64 - 92);
        const bool detail = width > 210;
        text(title, textX, r.CY() - (detail ? 9 : 0), width, compact ? 13.f : 14.f, primary, true);
        if (detail) text(hint, textX, r.CY() + 11, width, compact ? 11.f : 12.f, secondary);
    };
    if (settingsPage_ != SettingsPage::About) {
        for (size_t i = 0; i < settingRows_.size(); ++i) {
            if (settingRows_[i].Empty()) continue;
            if (settingsPage_ == SettingsPage::General && i == 0) continue;
            if (settingsPage_ == SettingsPage::GitHub && i == 2) continue;
            box(settingRows_[i]);
        }
    }
    if (settingsPage_ == SettingsPage::General) {
        constexpr const wchar_t* names[]{L"跟随系统", L"浅色", L"深色"};
        int i = 0;
        for (const auto* button : {&settingsSystem_, &settingsLight_, &settingsDark_}) {
            const auto r = button->Bounds();
            const bool selected = static_cast<int>(settings_.theme) == i;
            draw_.FillRound(r, 12, selected ? card.Mix(accent, dark_ ? .10f : .05f) : card);
            draw_.StrokeRound(r, 12, selected ? 2.f : 1.f, selected ? accent : line);
            const Rect preview = r.Deflate({14, 14, 14, 46});
            const auto sample = [&](bool dark) {
                const auto bg = Color::Hex(dark ? 0xFF22262F : 0xFFFCFDFF);
                const auto ink = Color::Hex(dark ? 0xFFA9B8D0 : 0xFF7587A1);
                draw_.FillRound(preview, 7, bg);
                draw_.PushClipRound(preview, 7);
                const float bar = 14.f;
                draw_.FillRect({preview.x, preview.y, preview.w, bar},
                               Color::Hex(dark ? 0xFF2B303B : 0xFFF1F4F9));
                for (int d = 0; d < 3; ++d)
                    draw_.Circle({preview.x + 8 + d * 6, preview.y + 7}, 1.8f,
                                 d == 0 ? accent : ink.WithAlpha(.35f));
                const float side = preview.w * .27f;
                draw_.FillRect({preview.x, preview.y + bar, side, preview.h - bar}, ink.WithAlpha(.09f));
                for (int n = 0; n < 3; ++n)
                    draw_.FillRound({preview.x + 6, preview.y + bar + 8 + n * 10, side - 12, 3.5f}, 2,
                                    ink.WithAlpha(n == 0 ? .8f : .32f));
                const float left = preview.x + side + 8;
                const float mw = preview.w - side - 16;
                const float rowStep = (preview.h - bar - 10) / 4;
                for (int n = 0; n < 4; ++n) {
                    const float cy = preview.y + bar + 7 + rowStep * n + 4;
                    if (n == 1) draw_.FillRound({left - 4, cy - 6, mw + 8, 12}, 4, accent.WithAlpha(.22f));
                    const Color tint = n == 0 ? accent : n == 2 ? Color::Hex(0xFFEDB540) : Color::Hex(0xFF39A57A);
                    draw_.FillRound({left, cy - 3, 6, 6}, 2, tint.WithAlpha(.9f));
                    draw_.FillRound({left + 10, cy - 2, mw * (n % 2 ? .44f : .68f), 4}, 2, ink.WithAlpha(.55f));
                }
                draw_.PopClip();
                draw_.StrokeRound(preview, 7, 1, ink.WithAlpha(.22f));
            };
            sample(i == 2);
            if (i == 0) {
                draw_.PushClip({preview.CX(), preview.y - 1, preview.w / 2 + 1, preview.h + 2});
                sample(true);
                draw_.PopClip();
                draw_.FillRect({preview.CX(), preview.y, 1, preview.h}, secondary.WithAlpha(.28f));
            }
            text(names[i], r.x + 16, r.B() - 23, r.w - 58, compact ? 13.f : 14.f, primary, selected);
            const Point dot{r.R() - 23, r.B() - 23};
            if (selected) {
                draw_.Circle(dot, 8.5f, accent);
                draw_.Line({dot.x - 3.5f, dot.y}, {dot.x - 1, dot.y + 2.8f}, 1.7f, Color::White());
                draw_.Line({dot.x - 1, dot.y + 2.8f}, {dot.x + 4, dot.y - 3.2f}, 1.7f, Color::White());
            } else {
                draw_.Circle(dot, 8.5f, secondary.WithAlpha(.45f));
                draw_.Circle(dot, 6.8f, card);
            }
            ++i;
        }
        label(1, L"界面动画", L"平滑滚动列表，并在切换标签和打开菜单时显示过渡动画", 0xE768);
        label(2, L"Git 状态颜色", L"用颜色区分新增、修改、删除和冲突的文件与文件夹", 0xE8B5);
    } else if (settingsPage_ == SettingsPage::Files) {
        label(0, L"拖动时优先框选", L"从未选中的文件开始拖动时，用矩形选择多个项目", 0xE8B7);
#ifdef _WIN32
        label(1, L"显示隐藏文件", L"包含 Windows 隐藏项和远程目录中以点开头的文件", 0xE890);
#else
        label(1, L"显示隐藏文件", L"包含以点开头的隐藏项以及远程目录中的隐藏文件", 0xE890);
#endif
        label(2, L"显示文件扩展名", L"隐藏后仍可按完整文件名筛选和重命名", 0xE8A5);
        label(3, L"文件列表字号", L"同时应用到已打开的文件夹标签", 0xE8D2, true);
        label(4, L"默认视图", L"用于新建和恢复的文件夹标签", 0xE7F4, true);
    } else if (settingsPage_ == SettingsPage::GitHub) {
        const auto r = settingRows_[0];
        badge({r.x + 18, r.y + 16, 38, 38}, 0xE8B7, accent);
        text(L"默认克隆目录", r.x + 68, r.y + 27, r.w - 88, compact ? 14.f : 15.f, primary, true);
        text(L"公开仓库将克隆到该目录，可随时更改", r.x + 68, r.y + 48, r.w - 88, 12, secondary);
        const Rect field{r.x + 244, r.B() - 52, r.w - 264, 34};
        draw_.FillRound(field, 8, subtle);
        draw_.StrokeRound(field, 8, 1, line);
        icon(0xE8B7, {field.x + 6, field.CY() - 8, 16, 16}, secondary, 12.f);
        text(CloneDirectory(), field.x + 26, field.CY(), field.w - 38, 12, primary);
        label(1, L"自动选择镜像", L"关闭后只连接 github.com", 0xE968);
        const auto note = settingRows_[2];
        draw_.FillRound(note, 10, accent.WithAlpha(dark_ ? .08f : .05f));
        draw_.StrokeRound(note, 10, 1, accent.WithAlpha(.18f));
        draw_.Circle({note.x + 30, note.CY()}, 11, accent.WithAlpha(dark_ ? .22f : .14f));
        icon(0xE946, {note.x + 22, note.CY() - 8, 16, 16}, accent, 13.f);
        text(L"测速会将公开仓库名发送至 gh-proxy.org 和 ghfast.top。", note.x + 52, note.CY() - 12, note.w - 72,
             12, primary, true);
        text(L"优先使用响应最快的来源。GitHub 直连不可用时，无法核对镜像的提交。", note.x + 52, note.CY() + 12,
             note.w - 72, 12, secondary);
    } else {
        draw_.PushClip(aboutViewport_);
        const auto sr = [&](Rect r) {
            return Rect{r.x, aboutViewport_.y + r.y - aboutScroll_, r.w, r.h};
        };
        const auto hero = sr(aboutRects_[0]);
        const float hr = compact ? 14.f : 16.f;
        draw_.FillRound(hero, hr, card);
        draw_.PushClipRound(hero, hr);
        draw_.Circle({hero.R() - 20, hero.y + 4}, compact ? 96 : 150, accent.WithAlpha(dark_ ? .13f : .09f));
        draw_.Circle({hero.R() - (compact ? 118 : 190), hero.B() + 24}, compact ? 82 : 136,
                     accent.WithAlpha(dark_ ? .07f : .045f));
        draw_.PopClip();
        draw_.StrokeRound(hero, hr, 1, line);
        const float tile = compact ? 76.f : 92.f;
        const Rect logoTile{hero.x + (compact ? 14.f : 26.f), hero.CY() - tile * .5f, tile, tile};
        draw_.FillRound(logoTile, compact ? 16.f : 20.f, dark_ ? Color::Hex(0xFF191B20) : Color::Hex(0xFFFFFFFF));
        draw_.StrokeRound(logoTile, compact ? 16.f : 20.f, 1, accent.WithAlpha(.22f));
        if (logoBmp_ != 0xFFFFFFFFu)
            draw_.Bitmap(logoBmp_, {logoTile.CX() - 32, logoTile.CY() - 32, 64, 64});
        const float tx = logoTile.R() + (compact ? 14.f : 24.f);
        const float tw = hero.R() - 14.f - tx;
        text(kAboutBrand, tx, compact ? hero.y + 21 : hero.y + 24, tw, compact ? 10.f : 12.f,
             accent, true);
        text(kAppDisplayName, tx, compact ? hero.y + 47 : hero.y + 49, tw, compact ? 22.f : 29.f, primary, true);
#ifdef _WIN32
        text(L"IDE 风格的 Windows 文件工作台", tx, compact ? hero.y + 70 : hero.y + 76, tw, compact ? 11.5f : 14.f,
             primary);
#else
        text(L"IDE 风格的 Linux 文件工作台", tx, compact ? hero.y + 70 : hero.y + 76, tw, compact ? 11.5f : 14.f,
             primary);
#endif
        if (!compact)
            text(L"本地文件、Git 状态、远程 SFTP 与终端，集中在一个窗口里完成。", tx, hero.y + 96, tw, 12, secondary);
        const auto pill = [&](float px, float cy, const wchar_t* value, Color bg, Color ink, bool hot = false) {
            auto spec = UiText(theme_, renderer, compact ? 10.f : 11.f);
            if (hot) spec.weight = 600;
            const auto id = renderer.AddText(value, spec);
            const auto b = renderer.TextBounds(id);
            const float ph = compact ? 20.f : 22.f;
            const float pw = std::ceil(b.w) + 18.f;
            const Rect pr{px, std::round(cy - ph / 2), pw, ph};
            draw_.FillRound(pr, ph / 2, bg);
            draw_.StrokeRound(pr, ph / 2, 1, hot && bg.a < .2f ? accent.WithAlpha(.28f) : ink.WithAlpha(.16f));
            draw_.Text(id, {pr.x + 9, std::round(pr.CY() - b.h / 2), b.w + 1, b.h}, ink);
            return px + pw;
        };
        float px = tx;
        const float badgeY = compact ? hero.y + 92 : hero.y + 118;
        px = pill(px, badgeY, L"V1 Preview", accent.WithAlpha(dark_ ? .20f : .12f), accent) + 6;
#ifdef _WIN32
        px = pill(px, badgeY, L"Windows x64", subtle, secondary) + 6;
#else
        px = pill(px, badgeY, L"Linux x64", subtle, secondary) + 6;
#endif
        pill(px, badgeY, L"Apache-2.0", subtle, secondary);

        const auto tech = sr(aboutRects_[1]);
        box(tech, 12);
        text(L"技术栈", tech.x + 16, tech.y + (compact ? 14 : 15), 120, compact ? 10.5f : 11.5f, secondary, true);
        float chipX = tech.x + 16;
        const float chipY = tech.y + (compact ? 39 : 42);
        const auto chip = [&](const wchar_t* label, bool hot) {
            auto spec = UiText(theme_, renderer, compact ? 10.f : 11.f);
            if (hot) spec.weight = 600;
            const auto id = renderer.AddText(label, spec);
            const auto b = renderer.TextBounds(id);
            const float cw = std::ceil(b.w) + 18.f;
            const float ch = compact ? 22.f : 24.f;
            const Rect cr{chipX, std::round(chipY - ch / 2), cw, ch};
            draw_.FillRound(cr, ch / 2, hot ? accent.WithAlpha(dark_ ? .20f : .11f) : subtle);
            draw_.StrokeRound(cr, ch / 2, 1, hot ? accent.WithAlpha(.28f) : line);
            draw_.Text(id, {cr.x + 9, std::round(cr.CY() - b.h / 2), b.w + 1, b.h}, hot ? accent : secondary);
            chipX += cw + 8.f;
        };
        chip(L"C++20", true);
        chip(L"Go", true);
#ifdef _WIN32
        chip(L"Win32 / COM", false);
        chip(L"D3D11", false);
        if (!compact) {
            chip(L"DirectWrite", false);
            chip(L"DirectComposition", false);
        }
        chip(L"ConPTY", false);
#else
        chip(L"Qt 6", false);
        chip(L"Wayland / X11", false);
        if (!compact) {
            chip(L"QPainter", false);
            chip(L"POSIX", false);
        }
        chip(L"PTY", false);
#endif
        chip(L"CMake", false);

        const auto head = sr(aboutRects_[2]);
        text(L"致谢与依赖", head.x, head.CY(), 120, compact ? 12.f : 13.f, primary, true);
        if (!compact)
            text(L"开源组件、许可证与项目仓库", head.x + 110, head.CY(), head.w - 110, 11, secondary);

        const Color teal = dark_ ? Color::Hex(0xFF68D4C1) : Color::Hex(0xFF067969);
        const Color amber = dark_ ? Color::Hex(0xFFFFD36F) : Color::Hex(0xFFA46300);
        const Color purple = dark_ ? Color::Hex(0xFFC0ADFF) : Color::Hex(0xFF7456AC);
        const struct { const wchar_t* name; const wchar_t* desc; const wchar_t* license; unsigned glyph; Color ink; }
            deps[] = {
#ifdef _WIN32
                {L"XG STUDIO C++ UI Pro", L"D3D11 / DirectWrite / DirectComposition 原生界面与 Fluent 2 控件",
                 L"Apache-2.0", 0xE713, accent},
                {L"XG STUDIO C++ Core", L"文件系统、目录监视、日志与安全等核心基础设施", L"Apache-2.0", 0xE8B7,
                 accent},
                {L"libgit2 1.9.7", L"进程内 Git 仓库读取、状态与克隆",
                 L"GPL-2.0 with libgit2 linking exception", 0xE8EC, amber},
                {L"libvterm", L"终端 VT 转义序列解析与屏幕模型", L"MIT", 0xE756, purple},
                {L"Go (Golang)", L"SFTP 与 GitHub 远程访问 sidecar · filedeck-sidecar.exe", L"BSD-3-Clause",
                 0xE968, teal},
#else
                {L"XG STUDIO C++ UI Pro", L"Qt 6 / QPainter 渲染后端与 Fluent 2 自绘控件",
                 L"Apache-2.0", 0xE713, accent},
                {L"Qt 6", L"窗口托管、Wayland / X11 输入法、剪贴板与桌面集成", L"LGPL-3.0", 0xE8B7,
                 accent},
                {L"libgit2", L"进程内 Git 仓库读取、状态与克隆",
                 L"GPL-2.0 with libgit2 linking exception", 0xE8EC, amber},
                {L"libvterm", L"终端 VT 转义序列解析与屏幕模型", L"MIT", 0xE756, purple},
                {L"Go (Golang)", L"SFTP 与 GitHub 远程访问 sidecar · filedeck-sidecar", L"BSD-3-Clause",
                 0xE968, teal},
#endif
            };
        const float linkW = compact ? 66.f : 78.f;
        for (int i = 0; i < 5; ++i) {
            const auto r = sr(aboutRects_[3 + i]);
            if (r.B() < aboutViewport_.y || r.y > aboutViewport_.B()) continue;
            box(r, 10);
            const float bs = compact ? 30.f : 32.f;
            badge({r.x + (compact ? 10.f : 14.f), r.CY() - bs / 2, bs, bs}, deps[i].glyph, deps[i].ink);
            const float dx = r.x + (compact ? 48.f : 58.f);
            if (compact) {
                const float dw = r.w - (dx - r.x) - linkW - 26.f;
                text(deps[i].name, dx, r.CY() - 8, dw, 12.5f, primary, true);
                text(deps[i].license, dx, r.CY() + 9, dw, 10.5f, secondary);
            } else {
                auto licSpec = UiText(theme_, renderer, 10.5f);
                const auto lid = renderer.AddText(deps[i].license, licSpec);
                const auto lb = renderer.TextBounds(lid);
                const float lw = std::ceil(lb.w) + 18.f;
                const Rect pillRect{r.R() - 10.f - linkW - 10.f - lw, r.CY() - 11.f, lw, 22.f};
                draw_.FillRound(pillRect, 11.f, subtle);
                draw_.StrokeRound(pillRect, 11.f, 1, line);
                draw_.Text(lid, {pillRect.x + 9.f, std::round(pillRect.CY() - lb.h / 2), lb.w + 1, lb.h},
                           secondary);
                const float dw = pillRect.x - dx - 12.f;
                text(deps[i].name, dx, r.CY() - 8, dw, 13, primary, true);
                text(deps[i].desc, dx, r.CY() + 10, dw, 11, secondary);
            }
        }

        const auto foot = sr(aboutRects_[8]);
        box(foot, 12);
        const float sentenceX = foot.x + 18.f;
        auto sentenceSpec = UiText(theme_, renderer, compact ? 12.f : 13.f);
        const auto prefixId = renderer.AddText(kAboutPrefix, sentenceSpec);
        const auto prefixBounds = renderer.TextBounds(prefixId);
        draw_.Text(prefixId, {sentenceX, std::round(foot.CY() - prefixBounds.h / 2), prefixBounds.w + 1,
                              prefixBounds.h}, primary);
        sentenceSpec.weight = 600;
        const auto linkId = renderer.AddText(L"开源项目", sentenceSpec);
        const auto linkBounds = renderer.TextBounds(linkId);
        const float linkX = sentenceX + prefixBounds.w;
        draw_.Text(linkId, {linkX, std::round(foot.CY() - linkBounds.h / 2), linkBounds.w + 1, linkBounds.h},
                   accent);
        draw_.FillRect({linkX, foot.CY() + linkBounds.h / 2 - 1, linkBounds.w, 1}, accent.WithAlpha(.55f));
        const auto footer = sr(aboutRects_[9]);
        auto footerSpec = UiText(theme_, renderer, compact ? 10.5f : 11.f);
        const auto footerId = renderer.AddText(kAboutFooter,
                                               footerSpec);
        const auto footerBounds = renderer.TextBounds(footerId);
        draw_.Text(footerId, {std::round(footer.x + (footer.w - footerBounds.w) / 2),
                              std::round(footer.CY() - footerBounds.h / 2), footerBounds.w + 1, footerBounds.h},
                   secondary.WithAlpha(.78f));
        for (auto& link : aboutLinks_)
            if (!link.Bounds().Empty()) link.Paint(renderer, draw_, link.Style());
        draw_.PopClip();
        if (aboutMaxScroll_ > .5f) {
            const float sx = aboutViewport_.R() - 6.f;
            const float sy = aboutViewport_.y + 2.f;
            const float sh = aboutViewport_.h - 4.f;
            draw_.FillRound({sx, sy, 4, sh}, 2, subtle);
            const float thumbH = std::max(36.f, sh * (aboutViewport_.h / aboutContentHeight_));
            const float topT = (sh - thumbH) * (aboutScroll_ / std::max(1.f, aboutMaxScroll_));
            draw_.FillRound({sx, sy + topT, 4, thumbH}, 2, secondary.WithAlpha(dark_ ? .55f : .42f));
        }
    }
    for (auto* control : settingsControls_) {
        if (control->Bounds().Empty()) continue;
        bool link = false;
        if (settingsPage_ == SettingsPage::About)
            for (auto& button : aboutLinks_)
                if (control == &button) { link = true; break; }
        if (!link) control->Paint(renderer, draw_, control->Style());
    }
}

}
