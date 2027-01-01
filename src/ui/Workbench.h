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

#pragma once

#include "main/RemoteClient.h"
#include "main/GitHubClone.h"
#include "ui/FileView.h"
#include "ui/Motion.h"
#include "ui/TerminalPanel.h"

#include <xgui/components/Button.h>
#include <xgui/components/Checkbox.h>
#include <xgui/components/Input.h>
#include <xgui/components/Menu.h>
#include <xgui/components/MenuBar.h>
#include <xgui/components/ScrollView.h>
#include <xgui/components/Switch.h>

#include <array>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace filedeck {

// IDE 样式工作台：顶栏 + 左右底面板 + 中央 FileView。面板显隐和尺寸写 JSON 持久化。
class Workbench {
public:
    enum class ThemePreference { System, Light, Dark };

    explicit Workbench(std::function<void(std::wstring)> open, std::function<void()> close = {},
                       std::function<void(FileOperationRequest)> operation = {}, std::wstring layoutPath = {},
                       ShellIcons* icons = nullptr, std::function<void()> requestTick = {},
                       std::function<void(std::wstring, int, std::wstring, std::wstring)> remoteConnect = {},
                       std::function<void(uint32_t)> remoteDisconnect = {},
                       FileView::GitHubDownload githubDownload = {});
    ~Workbench();

    void SetDark(bool dark);
    void SetSystemDark(bool dark);
    bool Dark() const { return dark_; }
    void SetThemeNotification(std::function<void(bool)> notify) { themeNotify_ = std::move(notify); }
    void SetThemePreference(ThemePreference preference);
    ThemePreference Theme() const { return settings_.theme; }
    bool GitDecorations() const { return settings_.gitDecorations; }
    bool AnimationsEnabled() const { return settings_.animations; }
    bool MarqueeSelection() const { return settings_.marqueeSelection; }
    void OpenFolders(std::wstring initial, std::function<void(std::wstring)> openRight);
    void ShowPane(Snapshot snapshot, bool right);
    void Show(Snapshot snapshot);
    void SetDrives(Snapshot snapshot);
    void SaveLayout() const;
    void ToggleSplit();
    bool Split() const { return otherFile_ != nullptr; }
    bool RightFocused() const { return focusRight_; }
    xgui::Rect PaneRect(bool right) const { return paneRects_[right]; }
    FileView::ViewMode CurrentViewMode() const { return ActiveView().View(); }
    const FileView::DisplaySettings& Display() const { return settings_.display; }
    void Draw(xgui::Renderer& renderer, xgui::Rect dirty);
    xgui::Rect Tick(float seconds);
    bool KeyDown(int key, int modifiers = 0);
    void Char(wchar_t ch);
    xgui::Input* FocusedInput();
    void Move(xgui::Point point);
    void Press(xgui::Point point, bool doubleClick, int modifiers = 0);
    void Release(xgui::Point point);
    void CancelPointer();
    std::vector<std::wstring> TakeFileDrag(xgui::Point point);
    void FileDragFinished();
    FileDropLocation DropAt(xgui::Point point) const;
    bool PreviewDrop(const FileDropLocation& location, size_t count, bool move);
    void DropFiles(std::wstring directory, std::vector<std::wstring> paths, bool move);
    bool ContextMenu(std::optional<xgui::Point> point = {});
    void SetShellMenu(std::function<void(ShellRequest)> send);
    xgui::Rect MenuAnchor() const { return ActiveView().MenuAnchor(); }
    void UpdateMenu(ShellUpdate update);
    void Blur();
    void OperationFinished(const FileOperationResult& result);
    bool Wheel(xgui::Point point, float steps);
    int Cursor() const;
    int OpenMenuIndex() const { return ActiveView().OpenMenuIndex(); }
    xgui::Control* HitTest(xgui::Point point);
    bool NeedsLayout() const;
    int LiveRows() const;
    int VisibleRows() const;
    int SelectedCount() const;
    Row VisibleRow(int index) const;
    const std::wstring& OperationStatus() const;

    bool PanelVisible(std::string_view id) const;
    void TogglePanel(std::string_view id);
    void OpenPalette();
    void ClosePalette();
    enum class SettingsPage { General, Files, GitHub, About };
    void OpenSettings(SettingsPage page = SettingsPage::General);
    void CloseSettings();
    bool SettingsOpen() const { return settingsOpen_; }
    TerminalPanel& Terminal() { return ActiveTerm(); }
    bool TerminalFocused() const { return termFocused_; }
    const xgui::Rect& TerminalRect() const { return terminalRect_; }

    int FileTabCount() const { return static_cast<int>(fileTabs_.size()); }
    int ActiveFileTab() const { return static_cast<int>(activeFile_); }
    void NewFileTab(const std::wstring& path = {});
    void SelectFileTab(int index);
    void CloseFileTab(int index);

    int TerminalTabCount() const { return static_cast<int>(termTabs_.size()); }
    int ActiveTerminalTab() const { return static_cast<int>(activeTerm_); }
    void NewTerminalTab();
    void SelectTerminalTab(int index);
    void CloseTerminalTab(int index);
    const xgui::Rect& FileTabBarRect() const { return fileTabBarRect_; }
    const xgui::Rect& MoreButtonRect() const { return moreButton_.Bounds(); }
    const xgui::Rect& RestorePanelsRect() const { return restorePanelsButton_.Bounds(); }
    bool TooltipVisible() const { return tooltipVisible_; }
    const std::wstring& TooltipText() const { return tooltipText_; }
    bool TooltipPending() const {
        return !settingsOpen_ && ((!tooltipKey_.empty() && !tooltipVisible_) || ActiveView().TooltipPending() ||
                                  (otherFile_ && otherFile_->view->TooltipPending()));
    }
    const xgui::Rect& CaptionRect() const { return captionRect_; }
    xgui::Rect CaptionButtonRect(int id) const;
    void SetCaptionHot(int id);
    void SetWindowMaximized(bool maximized);
    std::wstring CurrentPath() const {
        const auto& cur = ActiveView().Current();
        return cur ? cur->path : std::wstring();
    }

    void SetRemoteConnections(std::vector<RemoteConnection> connections);
    void SetRemoteNotice(std::wstring text);
    void SetRemoteFailure(std::wstring target, std::wstring error);
    enum class RemoteProvider { Sftp, GitHub, Clone };
    void OpenRemoteDialog(std::wstring target = {}, RemoteProvider provider = RemoteProvider::Sftp);
    void CloseRemoteDialog();
    bool RemoteDialogOpen() const { return remoteOpen_; }
    const std::vector<RemoteConnection>& RemoteConnections() const { return remoteConns_; }
    const xgui::Rect& RemoteRetryRect() const { return remoteRetryRect_; }
    void SetGitHubDownloadResult(const GitHubDownloadResult& result);
    void SetCloneHooks(std::function<std::wstring()> pick, std::function<void(CloneRequest)> start,
                       std::function<void()> cancel);
    void SetCloneUpdate(CloneUpdate update);
    std::wstring CloneDirectory() const;

private:
    struct FileTab {
        uint64_t id = 0;
        std::wstring requested;
        bool refreshOnActivate = false;
        std::unique_ptr<FileView> view;
    };
    struct TermTab {
        uint64_t id = 0;
        std::wstring title;
        std::unique_ptr<TerminalPanel> term;
    };
    struct TabStrip;
    struct TabIndicator {
        uint64_t tabId = 0;
        xgui::Motion center;
    };
    struct TabHit {
        enum Part { None, Body, Close, Add, Previous, Next } part = None;
        int index = -1;
        bool terminal = false;
        bool operator==(const TabHit&) const = default;
        bool OnTab(bool term, int i) const {
            return terminal == term && index == i && (part == Body || part == Close);
        }
    };

    FileView& ActiveView() { return *fileTabs_[activeFile_]->view; }
    const FileView& ActiveView() const { return *fileTabs_[activeFile_]->view; }
    TerminalPanel& ActiveTerm() { return *termTabs_[activeTerm_]->term; }
    const TerminalPanel& ActiveTerm() const { return *termTabs_[activeTerm_]->term; }

    std::unique_ptr<FileTab> MakeFileTab(const std::wstring& path);
    std::unique_ptr<TermTab> MakeTermTab();
    void OnTabOpen(uint64_t id, std::wstring path);
    void RequestPane(FileTab& tab, bool right, std::wstring path);
    void ShowTab(FileTab& tab, Snapshot snapshot);
    void FocusOther();
    void CloseSplit();
    bool OtherAt(xgui::Point point) const { return otherFile_ && paneRects_[!focusRight_].Contains(point); }
    void ResumeFileTab();
    void RequestPathForActive(const std::wstring& path);
    TabStrip ComputeTabs(bool terminal) const;
    void HoverTabs(const TabStrip& strip, xgui::Point point);
    void PressTabs(const TabStrip& strip, xgui::Point point);
    void DragTab(xgui::Point point, float seconds = 0);
    void MoveTab(int index);
    void PaintTabs(xgui::Renderer& renderer, const TabStrip& strip);

    struct GitInfo {
        bool loading = false;
        std::wstring root;
        std::wstring branch;
        size_t changeCount = 0;
        std::vector<std::pair<std::wstring, std::wstring>> changes;
        std::vector<std::wstring> commits;
        std::shared_ptr<const GitStatusMap> statuses;
    };
    struct GitState {
        std::mutex mutex;
        uint64_t generation = 0;
        std::optional<GitInfo> ready;

        uint64_t Reset() {
            std::lock_guard lock(mutex);
            ready.reset();
            return ++generation;
        }
    };
    struct QuickFolder {
        std::wstring path;
        const wchar_t* name;
        unsigned glyph;
    };
    struct PanelRow {
        enum Type { Header, PageTitle, PageTab, Action, Path, Tagged, Drive, Favorite, Info, Close, RemoteNew, RemoteRetry, RemoteConn,
                    GitHubRepo, CloneStatus,
                    Branch, Change, Commit } type = Info;
        xgui::Rect rect;
        float used = -1;
        const xgui::ScrollView* scroll = nullptr;
        std::wstring text;
        std::wstring trailing;
        std::wstring detail;
        std::string id;
        std::wstring path;
        unsigned glyph = 0;
        int index = -1;
        bool enabled = true;
        bool strong = false;
        bool collapsed = false;
        GitStatus git = GitStatus::None;
        std::wstring Key() const;
        xgui::Rect Bounds() const;
        xgui::Rect VisibleRect() const;
        xgui::Rect CloseRect() const;
        bool Clickable() const { return enabled && type != Info && type != Change && type != Commit && type != Branch; }
    };

    void LoadQuickFolders();
    void Layout(xgui::Renderer& renderer);
    void BuildPanels();
    void Paint(xgui::Renderer& renderer, xgui::Rect dirty);
    void PaintRow(xgui::Renderer& renderer, const PanelRow& row);
    void PaintCaption(xgui::Renderer& renderer);
    void PaintTopBar(xgui::Renderer& renderer);
    void PaintTooltip(xgui::Renderer& renderer);
    void PaintSplitter(xgui::Renderer& renderer, int kind, const xgui::Rect& rect);
    void PaintPalette(xgui::Renderer& renderer);
    void PaintSettings(xgui::Renderer& renderer);
    void LayoutSettings(xgui::Renderer& renderer, float offset);
    void SelectSettingsPage(SettingsPage page);
    void PaintRemoteDialog(xgui::Renderer& renderer);
    void BeginTransition();
    void PaintTerminal(xgui::Renderer& renderer);
    void SubmitRemoteDialog();
    void StartClone();
    void PickCloneFolder(bool save);
    void ShowCloneStatus();
    void FocusGitHubControl(bool reverse);
    void FocusRemoteInput(int index);
    void PasteClipboardToTerminal();
    void FillOpMenu(xgui::Menu& menu);
    void RefreshPalette();
    int PaletteRowAt(xgui::Point point) const;
    void ExecutePaletteActive();
    void UpdatePath(bool refresh = false);
    void SyncGit();
    void QueryGit(const std::wstring& path, uint64_t generation);
    void ApplyGitToViews();
    GitStatus GitStatusForPath(const std::wstring& path) const;
    void ActivateRow(const PanelRow& row, bool close);
    void RemoveFavorite(int index);
    bool AddFavoriteCurrent();
    void EditTags(std::wstring path);
    void SaveTags();
    void RestorePanels();
    void FillMoreMenu(xgui::Menu& menu);
    void UpdateTooltip(std::wstring key, xgui::Rect anchor, std::wstring text, int placement);
    std::wstring TopTooltip(const xgui::Control* target) const;
    void ClearTooltip();
    void FocusNextTopControl(bool reverse);
    void ClearKeyboardFocus();
    xgui::Control* HitControl(xgui::Point point);
    const PanelRow* HitRow(xgui::Point point) const;
    void SetPanelHover(const PanelRow* row, int split = 0);
    int HitSplitter(xgui::Point point) const;
    void ClearControlHover();
    void LoadLayout();
    void LoadSettings();
    void SaveSettings() const;
    void UpdateSettingsControls();
    void ApplyDisplaySettings();
    void SetGitDecorations(bool enabled);
    void SetMarqueeSelection(bool enabled);
    void SetAnimations(bool enabled);
    void ApplyAnimations();
    void FocusNextSettingsControl(bool reverse);

    std::function<void(std::wstring)> open_;
    std::function<void(std::wstring)> openRight_;
    std::function<void(std::wstring, int, std::wstring, std::wstring)> remoteConnect_;
    std::function<void(uint32_t)> remoteDisconnect_;
    FileView::GitHubDownload githubDownload_;
    std::vector<std::unique_ptr<FileTab>> fileTabs_;
    size_t activeFile_ = 0;
    uint64_t nextFileTabId_ = 1;
    uint64_t providerTab_[2]{};
    FileTab* otherFile_ = nullptr;
    bool focusRight_ = false;
    float splitRatio_ = .5f;
    xgui::Rect paneRects_[2], paneSplit_;
    std::vector<std::unique_ptr<TermTab>> termTabs_;
    size_t activeTerm_ = 0;
    uint64_t nextTermTabId_ = 1;
    std::function<void()> requestTick_;
    std::function<void()> closeCallback_;
    std::function<void(FileOperationRequest)> operationCallback_;
    ShellIcons* shellIcons_ = nullptr;
    std::shared_ptr<FileIconCache> iconCache_ = std::make_shared<FileIconCache>();
    std::function<void(ShellRequest)> shellMenuSend_;
    bool dark_ = false;
    std::function<void(bool)> themeNotify_;
    xgui::Theme theme_;
    xgui::DrawList draw_;
    std::wstring iconFamily_;
    xgui::Button paletteButton_, moreButton_, restorePanelsButton_, btnNew_, btnRefresh_, btnRename_, btnDelete_, btnSplit_;
    xgui::Button settingsSystem_, settingsLight_, settingsDark_, settingsClose_;
    xgui::Switch settingsAnimations_, settingsGit_, settingsMarquee_, settingsHidden_, settingsExtensions_, settingsMirrors_;
    xgui::Button settingsPick_, settingsReset_;
    std::array<xgui::Button, 4> settingsNav_;
    std::array<xgui::Button, 4> settingsSizes_, settingsViews_;
    std::array<xgui::Button, 6> aboutLinks_;
    std::array<xgui::Control*, 30> settingsControls_{
        &settingsSystem_, &settingsLight_, &settingsDark_, &settingsAnimations_, &settingsGit_, &settingsMarquee_,
        &settingsHidden_, &settingsExtensions_,
        &settingsSizes_[0], &settingsSizes_[1], &settingsSizes_[2], &settingsSizes_[3],
        &settingsViews_[0], &settingsViews_[1], &settingsViews_[2], &settingsViews_[3],
        &settingsPick_, &settingsReset_, &settingsMirrors_, &settingsClose_,
        &settingsNav_[0], &settingsNav_[1], &settingsNav_[2], &settingsNav_[3],
        &aboutLinks_[0], &aboutLinks_[1], &aboutLinks_[2], &aboutLinks_[3], &aboutLinks_[4], &aboutLinks_[5]};
    MotionInput paletteInput_, remoteTarget_, remotePassword_;
    std::unique_ptr<xgui::Menu> moreMenu_;
    std::vector<xgui::Control*> controls_;
    std::vector<xgui::Control*> topButtons_;

    xgui::Rect bounds_;
    float layoutScale_ = 0;
    xgui::Rect captionRect_, topRect_, leftRect_, rightRect_, bottomRect_, viewFrame_;
    int captionHot_ = 0;
    uint32_t logoBmp_ = 0xFFFFFFFFu;
    const xgui::Renderer* logoBmpRenderer_ = nullptr;
    bool windowMaximized_ = false;
    xgui::Rect leftSplit_, rightSplit_, bottomSplit_;
    xgui::Rect terminalRect_;
    xgui::Rect fileTabBarRect_, termTabBarRect_;
    int firstFileTab_ = 0, firstTermTab_ = 0;
    TabIndicator fileIndicator_, termIndicator_;
    TabHit hotTab_;
    struct TabDrag {
        bool terminal;
        int original;
        xgui::Point start;
        bool moved = false;
        float edgeWait = 0;
    };
    std::optional<TabDrag> tabDrag_;
    bool termFocused_ = false;
    bool termMouse_ = false;
    bool leftShown_ = true, rightShown_ = true, bottomShown_ = true;
    bool layoutDirty_ = true;
    float leftW_ = 208.f, rightW_ = 248.f, bottomH_ = 152.f;
    float dragStartX_ = 0.f, dragStartY_ = 0.f, dragStartSize_ = 0.f;
    int dragKind_ = 0;

    xgui::ScrollView leftScroll_, rightScroll_;
    std::string leftPage_ = "panel.toolbox", displayedPage_;
    std::map<std::string, float> pageOffsets_;
    std::vector<PanelRow> rows_;
    std::wstring hotKey_;
    HoverFade<std::wstring> panelHover_;
    xgui::Rect hotRowRect_, panelHoverDamage_;
    int hotSplit_ = 0;
    xgui::Control* hoverCtl_ = nullptr;
    xgui::Control* pressedCtl_ = nullptr;
    xgui::Control* keyboardFocus_ = nullptr;
    bool pressedRow_ = false;
    PanelRow pressedRowData_;
    bool pressedRowClose_ = false;
    bool viewPressed_ = false;
    xgui::Rect dropHighlight_;
    std::wstring dropHint_, dropDirectory_;
    xgui::Point mouse_{-1, -1};

    xgui::Motion enter_;
    bool paletteOpen_ = false;
    std::wstring paletteQuery_;
    std::vector<const Action*> paletteItems_;
    int paletteActive_ = 0;
    xgui::Rect paletteRect_, paletteInputRect_;
    xgui::Rect settingsRect_;
    SettingsPage settingsPage_ = SettingsPage::General;
    std::array<xgui::Rect, 5> settingRows_{};
    std::array<xgui::Rect, 10> aboutRects_{};
    xgui::Rect aboutViewport_;
    float aboutScroll_ = 0.f, aboutMaxScroll_ = 0.f, aboutContentHeight_ = 0.f;
    bool compactSettings_ = false;
    bool settingsOpen_ = false;

    bool remoteOpen_ = false;
    int remoteFocus_ = 0;
    std::wstring remoteError_, remotePending_, remoteNotice_;
    bool githubDialog_ = false;
    bool cloneDialog_ = false, pickingFolder_ = false, cloning_ = false, showingClone_ = false;
    std::function<std::wstring()> pickDirectory_;
    std::function<void(CloneRequest)> startClone_;
    std::function<void()> cancelClone_;
    CloneUpdate cloneUpdate_;
    std::wstring cloneTarget_, cloneDirectory_, cloneParent_;
    xgui::Button githubBrowse_, githubClone_, githubPick_, githubClose_;
    std::array<xgui::Button*, 4> githubButtons_{&githubPick_, &githubBrowse_, &githubClone_, &githubClose_};
    std::wstring remoteFailureTarget_, remoteFailureReason_;
    std::vector<RemoteConnection> remoteConns_;
    std::vector<std::wstring> githubRecent_;
    xgui::Rect remoteDialogRect_, remoteTargetRect_, remotePasswordRect_;
    xgui::Rect remoteRetryRect_;

    std::wstring layoutPath_;
    std::wstring settingsPath_;
    struct AppSettings {
        ThemePreference theme = ThemePreference::System;
        bool gitDecorations = true;
        bool animations = true;
        bool marqueeSelection = true;
        bool mirrors = true;
        std::wstring cloneDirectory;
        FileView::DisplaySettings display;
        FileView::ViewMode defaultView = FileView::ViewMode::Details;
    } settings_;
    bool systemDark_ = false;
    std::map<std::string, bool> panels_, collapsed_;
    std::vector<std::wstring> favorites_;
    struct TaggedFolder { std::wstring path, labels; };
    std::vector<TaggedFolder> tagged_;
    std::wstring tagsFile_, tagTarget_, tagError_;
    std::future<std::optional<std::vector<TaggedFolder>>> tagSave_;
    std::vector<QuickFolder> quick_;
    Snapshot drives_;
    std::wstring lastPath_;

    std::wstring tooltipKey_;
    std::wstring tooltipText_;
    xgui::Rect tooltipAnchor_;
    xgui::Rect tooltipRect_;
    int tooltipPlacement_ = 0;
    float tooltipWait_ = 0.f;
    bool tooltipVisible_ = false;
    bool allPanelsClosed_ = false;

    std::shared_ptr<GitState> gitState_ = std::make_shared<GitState>();
    GitInfo git_;
};

}
