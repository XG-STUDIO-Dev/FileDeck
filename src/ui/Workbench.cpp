#include "ui/Workbench.h"
#include "ui/DriveDisplay.h"
#include "ui/LogoBitmap.h"
#include "ui/Typography.h"

#include <xgui/packs/Fluent2.h>
#include <xgui/Popup.h>
#include <xgfs/xgfs.h>

#include <windows.h>
#include <knownfolders.h>
#include <shlobj.h>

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

std::wstring LeafName(const std::wstring& path) {
    const std::filesystem::path p(path);
    const auto leaf = p.filename().wstring();
    return leaf.empty() ? path : leaf;
}

std::wstring PathCompareKey(std::wstring p) {
    const bool remote = p.starts_with(L"sftp://") || IsGitHubPath(p);
    while (p.size() > (remote ? 8u : 3u) && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
    if (!remote) {
        for (auto& ch : p) ch = static_cast<wchar_t>(towlower(ch));
    }
    return p;
}

std::wstring FolderTabTitle(const std::wstring& path) {
    if (path.empty() || path == L".") return L"文件夹";
    if (path == kComputerPath) return L"此电脑";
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
    while (p.size() > 3 && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
    const std::wstring leaf = std::filesystem::path(p).filename().wstring();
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
    if (text.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring Wide(const std::string& bytes) {
    if (bytes.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, bytes.data(), static_cast<int>(bytes.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, bytes.data(), static_cast<int>(bytes.size()), out.data(), n);
    return out;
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
        PWSTR base = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &base)) && base) {
            layoutPath_ = std::wstring(base) + L"\\XGStudio\\FileDeck\\layout.json";
            CoTaskMemFree(base);
        }
    }
    if (!layoutPath_.empty())
        settingsPath_ = (std::filesystem::path(layoutPath_).parent_path() / L"settings.json").wstring();
    LoadSettings();
    fileTabs_.push_back(MakeFileTab({}));
    termTabs_.push_back(MakeTermTab());
    controls_ = {&paletteButton_, &moreButton_, &restorePanelsButton_, &btnNew_, &btnRefresh_, &btnRename_,
                 &btnDelete_, &btnSplit_, &paletteInput_, &remoteTarget_, &remotePassword_};
    controls_.insert(controls_.end(), settingsControls_.begin(), settingsControls_.end());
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
        button.SetOnPress([this, command] { ActiveView().Invoke(command); });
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
    remotePassword_.SetOnChange([this](const std::wstring&) { remoteError_.clear(); });
    settingsSystem_.SetText(L"跟随系统");
    settingsLight_.SetText(L"浅色");
    settingsDark_.SetText(L"深色");
    settingsClose_.SetText(L"←  返回工作台");
    settingsAnimations_.SetLabel(L"启用界面动画");
    settingsGit_.SetLabel(L"在文件列表和导航中显示 Git 状态颜色");
    settingsMarquee_.SetLabel(L"拖动时优先框选");
    settingsHidden_.SetLabel(L"显示隐藏文件");
    settingsExtensions_.SetLabel(L"显示文件扩展名");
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
        tagsFile_ = (std::filesystem::path(layoutPath_).parent_path() / L"tags.tsv").wstring();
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
    settingsGit_.SetChecked(enabled);
    if (!settings_.animations) settingsGit_.Tick(kFinishMotionSeconds);
    SaveSettings();
    for (auto& tab : fileTabs_) tab->view->SetGitDecorations(enabled);
    layoutDirty_ = true;
}

void Workbench::SetMarqueeSelection(bool enabled) {
    if (settings_.marqueeSelection == enabled) return;
    settings_.marqueeSelection = enabled;
    settingsMarquee_.SetChecked(enabled);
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
        for (auto* box : {&settingsAnimations_, &settingsGit_, &settingsMarquee_, &settingsHidden_, &settingsExtensions_})
            box->Tick(kFinishMotionSeconds);
    }
}

void Workbench::UpdateSettingsControls() {
    settingsSystem_.SetVariant(settings_.theme == ThemePreference::System ? "primary" : "secondary");
    settingsLight_.SetVariant(settings_.theme == ThemePreference::Light ? "primary" : "secondary");
    settingsDark_.SetVariant(settings_.theme == ThemePreference::Dark ? "primary" : "secondary");
    settingsAnimations_.SetChecked(settings_.animations);
    settingsGit_.SetChecked(settings_.gitDecorations);
    settingsMarquee_.SetChecked(settings_.marqueeSelection);
    settingsHidden_.SetChecked(settings_.display.showHidden);
    settingsExtensions_.SetChecked(settings_.display.showExtensions);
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
    tab->view->SetGitHubHooks([this] { OpenRemoteDialog({}, RemoteProvider::GitHub); }, githubDownload_);
    if (shellMenuSend_) tab->view->SetShellMenu(shellMenuSend_);
    if (!viewFrame_.Empty()) tab->view->SetFrame(viewFrame_, topRect_);
    return tab;
}

std::unique_ptr<Workbench::TermTab> Workbench::MakeTermTab() {
    auto tab = std::make_unique<TermTab>();
    tab->id = nextTermTabId_++;
    tab->title = L"PowerShell " + std::to_wstring(tab->id);
    tab->term = std::make_unique<TerminalPanel>(requestTick_);
    tab->term->SetDark(dark_);
    tab->term->SetAnimations(settings_.animations);
    const auto& cur = ActiveView().Current();
    if (cur && !cur->error && cur->path != kComputerPath && !cur->path.starts_with(L"sftp://") &&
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
        if (kind == FileOperationKind::Copy || kind == FileOperationKind::Move || undo) {
            const auto target = PathCompareKey(result.request.directory);
            for (const auto& dest : fileTabs_) {
                if (dest == tab || dest->requested == kComputerPath || dest->requested.starts_with(L"sftp://") ||
                    IsGitHubPath(dest->requested)) continue;
                const auto path = PathCompareKey(dest->requested);
                if (!undo && path != target && !std::ranges::any_of(result.moveSourceDirectories,
                    [&](const auto& source) { return PathCompareKey(source) == path; })) continue;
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
    const bool local = !path.empty() && !remote && path != kComputerPath && !current->error;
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
                const auto fullPath = (std::filesystem::path(info.root) / targetPath).lexically_normal();
                const GitStatus statusKind = GitStatusFromCode(line.substr(0, 2));
                auto parent = fullPath;
                for (;;) {
                    const auto key = NormalizeGitPath(parent.wstring());
                    if (key.empty()) break;
                    auto& value = info.statuses[key];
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
        tab->view->SetGitStatus(git_.root, git_.statuses);
}

GitStatus Workbench::GitStatusForPath(const std::wstring& path) const {
    if (!settings_.gitDecorations || git_.root.empty()) return GitStatus::None;
    const auto key = NormalizeGitPath(path);
    const auto root = NormalizeGitPath(git_.root);
    if (key != root && !key.starts_with(root + L"\\")) return GitStatus::None;
    return GitStatusAt(git_.statuses, path);
}

void Workbench::LoadSettings() {
    if (settingsPath_.empty()) return;
    std::ifstream file(std::filesystem::path(settingsPath_), std::ios::binary);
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
    std::filesystem::create_directories(std::filesystem::path(settingsPath_).parent_path(), error);
    const wchar_t* theme = settings_.theme == ThemePreference::Light ? L"light" :
                           settings_.theme == ThemePreference::Dark ? L"dark" : L"system";
    const std::wstring text = L"{\n  \"theme\": \"" + std::wstring(theme) +
                              L"\",\n  \"animations\": " + (settings_.animations ? L"true" : L"false") +
                              L",\n  \"marqueeSelection\": " + (settings_.marqueeSelection ? L"true" : L"false") +
                              L",\n  \"showHidden\": " + (settings_.display.showHidden ? L"true" : L"false") +
                              L",\n  \"showExtensions\": " + (settings_.display.showExtensions ? L"true" : L"false") +
                              L",\n  \"fontSize\": " + std::to_wstring(settings_.display.fontSize) +
                              L",\n  \"defaultView\": " + std::to_wstring(static_cast<int>(settings_.defaultView)) +
                              L",\n  \"gitDecorations\": " +
                              (settings_.gitDecorations ? L"true" : L"false") + L"\n}\n";
    const std::string bytes = Utf8(text);
    std::ofstream file(std::filesystem::path(settingsPath_), std::ios::binary | std::ios::trunc);
    if (file) file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

void Workbench::LoadLayout() {
    if (layoutPath_.empty()) return;
    std::ifstream file(std::filesystem::path(layoutPath_), std::ios::binary);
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
    std::filesystem::create_directories(std::filesystem::path(layoutPath_).parent_path(), error);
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
    std::ofstream file(std::filesystem::path(layoutPath_), std::ios::binary | std::ios::trunc);
    if (file) file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

void Workbench::FillOpMenu(Menu& menu) {
    if (!settings_.animations) menu.SetTiming(0, 0);
    static const char* const ids[] = {"file.open", "file.copy", "file.cut", "file.paste", "file.undo", "", "file.rename",
                                      "file.delete", "", "folder.new", "folder.refresh", "folder.up", "folder.address",
                                      "folder.filter", "favorite.add", "", "app.settings", "file.selectAll",
                                      "", "view.split", "pane.focus", "pane.copy", "pane.move"};
    menu.SetCheckGlyph(iconFamily_.empty() ? 0 : 0xE73E);
    std::vector<std::string> picks;
    for (const char* id : ids) {
        if (!*id) {
            menu.AddSeparator();
            picks.emplace_back();
            continue;
        }
        const auto& action = ActiveView().Command(id);
        const size_t index = menu.AddItem(action.title, ShortcutLabel(action.key), iconFamily_.empty() ? 0 : action.glyph);
        menu.SetEnabledItem(index, action.enabled());
        if (std::string_view(id) == "file.delete") menu.SetDanger(index, true);
        picks.emplace_back(id);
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
        const auto& action = ActiveView().Command(id);
        const size_t index = menu.AddItem(action.title, ShortcutLabel(action.key), iconFamily_.empty() ? 0 : action.glyph);
        menu.SetEnabledItem(index, action.enabled());
        picks.push_back([this, id = std::string(id)] { ActiveView().Invoke(id); });
    };
    auto addView = [&](const char* id, bool checked) {
        const auto& action = ActiveView().Command(id);
        const size_t index = menu.AddToggle(action.title, checked, iconFamily_.empty() ? 0 : action.glyph);
        menu.SetEnabledItem(index, action.enabled());
        picks.push_back([this, id = std::string(id)] { ActiveView().Invoke(id); });
    };

    addAction("folder.address");
    addAction("folder.filter");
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
    menu.AddItem(L"设置", ShortcutLabel(shortcut::Ctrl | VK_OEM_COMMA));
    picks.push_back([this] { OpenSettings(); });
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
    std::wstring text;
    if (keyboardFocus_ == &paletteButton_) text = L"命令面板　" + ShortcutLabel(shortcut::Ctrl | shortcut::Shift | 'P');
    else if (keyboardFocus_ == &moreButton_) text = L"更多操作";
    else if (keyboardFocus_ == &btnSplit_) text = std::wstring(ActiveView().Command("view.split").title) + L"　" +
                                                  ShortcutLabel(ActiveView().Command("view.split").key);
    else if (keyboardFocus_ == &restorePanelsButton_) text = L"恢复所有面板";
    else if (keyboardFocus_ == &btnNew_) text = std::wstring(ActiveView().Command("folder.new").title) + L"　" +
                                                   ShortcutLabel(ActiveView().Command("folder.new").key);
    else if (keyboardFocus_ == &btnRefresh_) text = std::wstring(ActiveView().Command("folder.refresh").title) + L"　" +
                                                       ShortcutLabel(ActiveView().Command("folder.refresh").key);
    else if (keyboardFocus_ == &btnRename_) text = std::wstring(ActiveView().Command("file.rename").title) + L"　" +
                                                      ShortcutLabel(ActiveView().Command("file.rename").key);
    else if (keyboardFocus_ == &btnDelete_) text = std::wstring(ActiveView().Command("file.delete").title) + L"　" +
                                                     ShortcutLabel(ActiveView().Command("file.delete").key);
    UpdateTooltip(L"keyboard-control-" +
                      std::to_wstring(reinterpret_cast<uintptr_t>(keyboardFocus_)) + L"|" + text,
                  keyboardFocus_->Bounds(), std::move(text), 1);
    layoutDirty_ = true;
}

void Workbench::Layout(Renderer& renderer) {
    SyncButtonWeight(theme_, renderer);
    const Rect client = renderer.ClientRect();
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
        const float width = std::min(880.f, w - 64.f);
        compactSettings_ = h < 600;
        const float y = client.y + (compactSettings_ ? 88.f : std::clamp(h * .16f, 88.f, 128.f)) + offset;
        settingsRect_ = {client.x + (w - width) * .5f, y, width, compactSettings_ ? 350.f : 462.f};
        const float sx = settingsRect_.x + 20.f, right = settingsRect_.R() - 20.f;
        const float themeY = y + (compactSettings_ ? 48 : 98);
        const float togglesY = y + (compactSettings_ ? 99 : 157);
        const float filesY = y + (compactSettings_ ? 198 : 267);
        const float half = width * .5f - 20;
        arrange(settingsClose_, {client.x + 16, captionRect_.B() + 8, 128, 32});
        arrange(settingsSystem_, {right - 288, themeY, 112, 34});
        arrange(settingsLight_, {right - 168, themeY, 80, 34});
        arrange(settingsDark_, {right - 80, themeY, 80, 34});
        arrange(settingsAnimations_, {sx, togglesY, half, 28});
        arrange(settingsGit_, {sx + half, togglesY, half, 28});
        arrange(settingsMarquee_, {sx, filesY + 40, half, 28});
        arrange(settingsHidden_, {sx, filesY + 12, half, 28});
        arrange(settingsExtensions_, {sx + half, filesY + 12, half, 28});
        for (int i = 0; i < 4; ++i) {
            arrange(settingsSizes_[i], {right - 288 + i * 74, filesY + 70, 66, 32});
            arrange(settingsViews_[i], {right - 360 + i * 92, filesY + 120, 84, 32});
        }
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

    if (iconFamily_.empty()) {
        if (renderer.HasFontFamily(L"Segoe Fluent Icons")) iconFamily_ = L"Segoe Fluent Icons";
        else if (renderer.HasFontFamily(L"Segoe MDL2 Assets")) iconFamily_ = L"Segoe MDL2 Assets";
    }
    float x = client.x + 276;
    const bool showActions = w >= 1040;
    const bool showIcons = w >= 1140 && !iconFamily_.empty();
    auto quick = [&](Button& button, const char* id, float width) {
        const auto& command = ActiveView().Command(id);
        button.SetStateBit(ControlState::Disabled, !command.enabled());
        button.SetGlyph(showIcons ? command.glyph : 0);
        if (showIcons) width += 24;
        arrange(button, showActions ? Rect{x, topRect_.y + 5, width, 30} : Rect{});
        if (showActions) x += width + 2;
    };
    quick(btnNew_, "folder.new", 94);
    quick(btnRefresh_, "folder.refresh", 56);
    quick(btnRename_, "file.rename", 68);
    quick(btnDelete_, "file.delete", 56);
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
        const float pw = std::min(420.f, std::max(240.f, w - 80.f));
        const float height = githubDialog_ ? 132.f : 178.f;
        remoteDialogRect_ = {client.x + (w - pw) * .5f, client.y + 110.f + offset, pw, height};
        remoteTargetRect_ = {remoteDialogRect_.x + 16, remoteDialogRect_.y + 46, pw - 32, 34};
        remotePasswordRect_ = {remoteDialogRect_.x + 16, remoteDialogRect_.y + 92, pw - 32, 34};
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
        const auto& action = ActiveView().Command(id);
        auto& row = add(PanelRow::Action, action.title, action.glyph);
        row.id = id;
        row.trailing = ShortcutLabel(action.key);
        row.enabled = action.enabled();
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
    case PanelRow::Close:
        TogglePanel(row.id);
        break;
    default:
        break;
    }
}

bool Workbench::AddFavoriteCurrent() {
    if (lastPath_.empty() || lastPath_ == kComputerPath) return false;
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
    const auto target = PathCompareKey(std::filesystem::path(result.destination).parent_path().wstring());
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

void Workbench::OpenRemoteDialog(std::wstring target, RemoteProvider provider) {
    if (remoteOpen_) return;
    if (paletteOpen_) ClosePalette();
    if (settingsOpen_) CloseSettings();
    remoteOpen_ = true;
    githubDialog_ = provider == RemoteProvider::GitHub;
    BeginTransition();
    remoteError_.clear();
    remoteTarget_.SetPlaceholder(githubDialog_ ? L"owner/repo 或 GitHub 链接" : L"user@host[:port]");
    remoteTarget_.SetText(std::move(target));
    remotePassword_.SetText(L"");
    FocusRemoteInput(0);
}

void Workbench::CloseRemoteDialog() {
    if (!remoteOpen_) return;
    remoteOpen_ = false;
    remoteTarget_.SetStateBit(ControlState::Focused, false);
    remotePassword_.SetStateBit(ControlState::Focused, false);
    remoteTarget_.SetText(L"");
    remotePassword_.SetText(L"");
    githubDialog_ = false;
    remoteTarget_.SetPlaceholder(L"user@host[:port]");
    remoteError_.clear();
    layoutDirty_ = true;
}

void Workbench::FocusRemoteInput(int index) {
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
        if (file.empty() || !xgfs::EnsureDir(std::filesystem::path(file).parent_path().wstring()) ||
            !xgfs::WriteFileAtomic(file, data)) return std::nullopt;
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

void Workbench::OpenSettings() {
    if (settingsOpen_) return;
    CancelPointer();
    Blur();
    Move({-1, -1});
    xgui::PopupHost::Instance().CloseAllAnimated();
    settingsOpen_ = true;
    BeginTransition();
    UpdateSettingsControls();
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
    keyboardFocus_ = settingsControls_[(current + (reverse ? count - 1 : 1)) % count];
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
            title = path.empty() || path == kComputerPath ? FolderTabTitle(path) : path;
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
    if (settingsOpen_) {
        ClearTooltip();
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
        if (hoverCtl_) {
            hoverCtl_->SetStateBit(ControlState::Hovered, false);
            hoverCtl_->OnPointerLeave();
            hoverCtl_ = nullptr;
            layoutDirty_ = true;
        }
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
        std::wstring text;
        if (target == &paletteButton_) text = L"命令面板　" + ShortcutLabel(shortcut::Ctrl | shortcut::Shift | 'P');
        else if (target == &moreButton_) text = L"更多操作";
        else if (target == &btnSplit_) text = std::wstring(ActiveView().Command("view.split").title) + L"　" +
                                               ShortcutLabel(ActiveView().Command("view.split").key);
        else if (target == &restorePanelsButton_) text = L"恢复所有面板";
        else if (target == &btnNew_) text = std::wstring(ActiveView().Command("folder.new").title) + L"　" +
                                                ShortcutLabel(ActiveView().Command("folder.new").key);
        else if (target == &btnRefresh_) text = std::wstring(ActiveView().Command("folder.refresh").title) + L"　" +
                                                    ShortcutLabel(ActiveView().Command("folder.refresh").key);
        else if (target == &btnRename_) text = std::wstring(ActiveView().Command("file.rename").title) + L"　" +
                                                   ShortcutLabel(ActiveView().Command("file.rename").key);
        else if (target == &btnDelete_) text = std::wstring(ActiveView().Command("file.delete").title) + L"　" +
                                                  ShortcutLabel(ActiveView().Command("file.delete").key);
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
        if (remoteTargetRect_.Contains(point)) {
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
        if (tab->requested == kComputerPath || tab->requested.starts_with(L"sftp://") || IsGitHubPath(tab->requested)) return {};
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
    if (remoteOpen_) CloseRemoteDialog();
    termFocused_ = false;
    ActiveTerm().SetFocused(false);
    ActiveView().Blur();
}

bool Workbench::Wheel(xgui::Point point, float steps) {
    if (settingsOpen_ || remoteOpen_ || paletteOpen_) return true;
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
        if (key == VK_RETURN) {
            SubmitRemoteDialog();
            return true;
        }
        if (key == VK_TAB) {
            if (!githubDialog_) FocusRemoteInput(remoteFocus_ == 0 ? 1 : 0);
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
    if (OpenClipboard(nullptr)) {
        if (HANDLE data = GetClipboardData(CF_UNICODETEXT); data) {
            if (const auto* ptr = static_cast<const wchar_t*>(GlobalLock(data))) {
                text = ptr;
                GlobalUnlock(data);
            }
        }
        CloseClipboard();
    }
    if (!text.empty()) ActiveTerm().Paste(text);
}

xgui::Input* Workbench::FocusedInput() {
    if (settingsOpen_) return nullptr;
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
    if (bottomShown_) PaintTerminal(renderer);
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
        logoBmp_ = renderer.AddImagePixels(filedeck::kLogoBgra, 64, 64);
        logoBmpRenderer_ = &renderer;
    }
    if (logoBmp_ != 0xFFFFFFFFu)
        draw_.Bitmap(logoBmp_, {captionRect_.x + 11.f, captionRect_.y + 6.f, 18.f, 18.f});

    auto titleSpec = UiText(theme_, renderer);
    titleSpec.ellipsis = true;
    const float titleW = std::max(40.f, captionRect_.w - 230.f);
    draw_.Text(renderer.AddText(L"Anvil FileDeck", titleSpec, titleW),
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
    if (!btnNew_.Bounds().Empty()) {
        const Rect actions{btnNew_.Bounds().x - 6.f, topRect_.y + 4.f,
                           btnDelete_.Bounds().R() - btnNew_.Bounds().x + 12.f, 32.f};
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
            const auto git = GitStatusForPath(path);
            fg = GitStatusColor(git, dark_, fg);
            if (showIcon) {
                if (path == kComputerPath) {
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
    if (tall && (row.type == PanelRow::RemoteConn || row.type == PanelRow::GitHubRepo || retry)) {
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
    const auto title = UiText(theme_, renderer, 14);
    const auto tid = renderer.AddText(githubDialog_ ? L"打开 GitHub 仓库" : L"新建 SFTP 连接",
                                      title, remoteDialogRect_.w - 32);
    draw_.Text(tid, {remoteDialogRect_.x + 16, remoteDialogRect_.y + 14, remoteDialogRect_.w - 32, 22}, primary);
    draw_.FillRect({remoteDialogRect_.x + 16, remoteDialogRect_.y + 40, remoteDialogRect_.w - 32, 1}, line);
    const auto label = UiText(theme_, renderer, 11);
    if (!githubDialog_) {
        const auto serverId = renderer.AddText(L"服务器", label, 80);
        draw_.Text(serverId, {remoteDialogRect_.x + 16, remoteDialogRect_.y + 32, 80, 14}, tertiary);
        const auto passId = renderer.AddText(L"密码", label, 80);
        draw_.Text(passId, {remoteDialogRect_.x + 16, remoteDialogRect_.y + 78, 80, 14}, tertiary);
    }
    remoteTarget_.Paint(renderer, draw_, remoteTarget_.Style());
    if (!githubDialog_) remotePassword_.Paint(renderer, draw_, remotePassword_.Style());
    auto foot = label;
    foot.ellipsis = true;
    const std::wstring tip = remoteError_.empty() ?
        (githubDialog_ ? L"公开仓库、目录或文件链接    Enter 打开   Esc 取消" : L"Tab 切换字段   Enter 连接   Esc 取消") : remoteError_;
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

void Workbench::PaintSettings(Renderer& renderer) {
    const auto card = theme_.ColorOf("surface.card", Color{});
    const auto line = theme_.ColorOf("stroke.subtle", Color{});
    const auto primary = theme_.ColorOf("text.primary", Color{});
    const auto secondary = theme_.ColorOf("text.secondary", Color{});
    auto spec = UiText(theme_, renderer);
    const auto text = [&](const wchar_t* value, Rect rect, float size, bool primaryText = false) {
        SetUiFont(spec, size, renderer);
        draw_.Text(renderer.AddText(value, spec, rect.w), rect, primaryText ? primary : secondary);
    };
    const Rect bar{bounds_.x, captionRect_.B(), bounds_.w, 48};
    draw_.FillRect(bar, card);
    draw_.FillRect({bar.x, bar.B() - 1, bar.w, 1}, line);
    text(L"更改立即生效并自动保存", {bar.R() - 166, bar.y + 15, 154, 20}, 12);
    const auto [x, y, w, h] = settingsRect_;
    const auto section = [&](float top, float height) {
        const Rect box{x, y + top, w, height};
        draw_.FillRound(box, 7, card);
        draw_.StrokeRound(box, 7, 1, line);
    };
    text(L"设置", {x, y, w, 36}, 26, true);
    if (!compactSettings_) text(L"外观", {x, y + 54, w, 22}, 15, true);
    section(compactSettings_ ? 40.f : 84.f, compactSettings_ ? 98.f : 134.f);
    text(L"应用主题", {x + 20, settingsSystem_.Bounds().y + 7, w - 350, 22}, kUiFontSize, true);
    draw_.FillRect({x + 20, settingsAnimations_.Bounds().y - 10, w - 40, 1}, line);
    if (!compactSettings_) {
        text(L"平滑切换标签和视图，启用滚动过渡。", {x + 48, y + 186, w / 2 - 56, 22}, 12);
        text(L"用颜色区分新增、修改、删除和冲突等状态。", {x + w / 2 + 28, y + 186, w / 2 - 48, 22}, 12);
    }
    const float files = compactSettings_ ? 198.f : 267.f;
    text(L"文件浏览", {x, y + files - 28, w, 22}, 15, true);
    section(files, h - files);
    for (float dy : {68.f, 112.f}) draw_.FillRect({x + 20, y + files + dy, w - 40, 1}, line);
    text(L"文件列表字体大小", {x + 20, y + files + 76, w - 350, 22}, kUiFontSize, true);
    text(L"新建和恢复标签的默认视图", {x + 20, y + files + 126, w - 410, 22}, kUiFontSize, true);
    if (!compactSettings_)
        text(L"当前已打开的标签保留各自的视图。", {x + 20, y + files + 154, w - 40, 22}, 12);
    for (auto* control : settingsControls_) control->Paint(renderer, draw_, control->Style());
}

}
