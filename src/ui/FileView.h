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

#include "main/LocalDirectory.h"
#include "main/FileOperations.h"
#include "main/GitHubPath.h"
#include "main/ShellIcons.h"
#include "ui/FileMenu.h"
#include "ui/GitStatus.h"
#include "ui/Motion.h"
#include "ui/Typography.h"

#include <xgui/components/BreadcrumbBar.h>
#include <xgui/components/Button.h>
#include <xgui/components/Checkbox.h>
#include <xgui/components/Dialog.h>
#include <xgui/components/Input.h>
#include <xgui/components/Menu.h>
#include <xgui/components/MenuBar.h>
#include <xgui/components/ScrollView.h>
#include <xgui/components/VirtualList.h>

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace filedeck {

struct FileDropLocation {
    std::wstring directory;
    xgui::Rect highlight;
};

// UI Pro 的位图图集按渲染器分配，已上传的槽位无法单独回收。
class FileIconCache {
public:
    uint32_t Upload(xgui::Renderer& renderer, const std::shared_ptr<const ShellIconImage>& image);

private:
    using Image = std::shared_ptr<const ShellIconImage>;
    struct Hash {
        size_t operator()(const Image& a) const { return a->pixelHash; }
    };
    struct Equal {
        bool operator()(const Image& a, const Image& b) const {
            return a == b || (a->width == b->width && a->height == b->height && a->bgra == b->bgra);
        }
    };
    std::unordered_map<Image, uint32_t, Hash, Equal> handles_;
};

class FileView {
public:
    enum class SortColumn {
        Name,
        Size,
        Modified,
        Type,
    };
    enum class ViewMode {
        Details,
        List,
        MediumIcons,
        LargeIcons,
    };
    struct DisplaySettings {
        bool showHidden = true;
        bool showExtensions = true;
        int fontSize = kUiFontSize;
    };
    struct PaneActions {
        std::function<void()> toggle;
        std::function<void()> focusOther;
        std::function<FileView*()> other;
    };

    explicit FileView(std::function<void(std::wstring)> open, std::function<void()> close = {},
                      std::function<void(FileOperationRequest)> operation = {}, ShellIcons* icons = nullptr,
                      std::shared_ptr<FileIconCache> cache = {});
    void SetDark(bool dark);
    void SetAnimations(bool enabled);
    void SetFrame(xgui::Rect frame, xgui::Rect toolbar = {});
    void SetWorkbenchActions(std::function<void(xgui::Menu&)> operations, std::function<void(bool)> changeTheme,
                             std::function<void()> openSettings = {});
    void SetGitStatus(std::shared_ptr<const GitStatusMap> statuses);
    void SetGitDecorations(bool enabled) { gitDecorations_ = enabled; layoutDirty_ = true; }
    GitStatus GitStatusForPath(const std::wstring& path) const;
    void Show(Snapshot snapshot);
    void OpenFolder(const std::wstring& path) { Navigate(path); }
    void SetFilter(std::wstring filter);
    void SetSort(SortColumn column);
    void SetViewMode(ViewMode mode);
    void SetDisplaySettings(DisplaySettings settings);
    void SetMarqueeSelection(bool enabled) { marqueeSelection_ = enabled; }
    std::wstring DisplayName(const Entry& row) const;
    void SetPaneActions(PaneActions actions) { panes_ = std::move(actions); }
    void SetToolbarVisible(bool visible);
    ViewMode View() const { return viewMode_; }
    const Action& Command(std::string_view id) const { return actions_.Get(id); }
    const Action* MenuAction(std::string_view id) const;
    void Draw(xgui::Renderer& renderer, xgui::Rect dirty);
    void Paint(xgui::Renderer& renderer, xgui::DrawList& out, xgui::Rect dirty);
    bool Invoke(std::string_view id);
    bool ActionEnabled(std::string_view id) const { return actions_.Enabled(id); }
    const std::vector<Action>& AllActions() const { return actions_.All(); }
    const Snapshot& Current() const { return current_; }
    bool AtRecycleBin() const { return current_ && current_->path == kRecycleBinPath; }
    void SetPanelHooks(std::function<bool(std::string_view)> visible, std::function<void(std::string_view)> toggle) {
        panelVisible_ = std::move(visible);
        panelToggle_ = std::move(toggle);
    }
    void SetPanelRestoreHook(std::function<void()> restore) { panelRestore_ = std::move(restore); }
    void SetFavoriteHook(std::function<bool()> add) { favoriteAdd_ = std::move(add); }
    void SetTagHook(std::function<void(std::wstring)> edit) { editTags_ = std::move(edit); }
    void SetAboutHook(std::function<void()> open) { aboutOpen_ = std::move(open); }
    void SetCloneHook(std::function<void()> clone) { githubClone_ = std::move(clone); }
    using GitHubDownload = std::function<uint64_t(std::wstring, std::wstring)>;
    void SetGitHubHooks(std::function<void()> open, GitHubDownload download) {
        githubOpen_ = std::move(open);
        githubDownload_ = std::move(download);
    }
    bool FinishGitHubDownload(uint64_t ticket, std::wstring status) {
        if (!ticket || ticket != githubTicket_) return false;
        githubTicket_ = 0;
        operationStatus_ = std::move(status);
        layoutDirty_ = true;
        return true;
    }
    struct ClipboardHooks {
        std::function<bool(const std::vector<std::wstring>&, bool)> set;
        std::function<bool(ClipboardFiles&)> read;
        std::function<bool()> has;
    };
    void SetClipboardHooks(ClipboardHooks hooks);
    xgui::Rect Tick(float seconds);
    bool KeyDown(int key, int modifiers = 0);
    void Char(wchar_t ch);
    xgui::Input* FocusedInput() { return focused_; }
    void Move(xgui::Point point);
    void Press(xgui::Point point, bool doubleClick, int modifiers = 0);
    void Release(xgui::Point point);
    void CancelPointer();
    std::vector<std::wstring> TakeFileDrag(xgui::Point point);
    bool AcceptsFiles() const;
    FileDropLocation DropAt(xgui::Point point) const;
    void TransferFiles(std::wstring directory, std::vector<std::wstring> paths, bool move);
    bool ContextMenu(std::optional<xgui::Point> point = {});
    void SetShellMenu(std::function<void(ShellRequest)> send) { sendMenu_ = std::move(send); }
    xgui::Rect MenuAnchor() const { return contextMenu_.Anchor(); }
    void UpdateMenu(ShellUpdate update);
    void Blur();
    void OperationFinished(const FileOperationResult& result, bool allowDialog = true);
    bool Wheel(xgui::Point point, float steps);
    int Cursor() const;
    int OpenMenuIndex() const { return menuBar_.OpenIndex(); }
    xgui::Control* HitTest(xgui::Point point) { return Hit(point); }
    bool NeedsLayout() const { return layoutDirty_; }
    int LiveRows() const { return list_->LiveRows(); }
    int VisibleRows() const { return static_cast<int>(Rows().size()); }
    int SelectedCount() const;
    Row VisibleRow(int index) const;
    const std::wstring& OperationStatus() const { return operationStatus_; }
    bool TooltipVisible() const { return tooltipVisible_; }
    bool TooltipPending() const { return !tooltipKey_.empty() && !tooltipVisible_; }
    const xgui::Rect& RetryRect() const { return retry_.Bounds(); }
    const xgui::Rect& ClearFilterRect() const { return clearFilter_.Bounds(); }
    const xgui::Rect& EmptyActionRect() const { return emptyAction_.Bounds(); }
    const xgui::Rect& ReadOnlyBadgeRect() const { return readOnlyBadge_; }

private:
    struct ColumnHeader final : xgui::Button {
        void Paint(xgui::Renderer&, xgui::DrawList&, const xgui::StyleSnapshot&) override;
        xgui::Rect content;
        float fontSize = kUiFontSize;
        bool numeric = false;
        bool sorted = false;
        bool descending = false;
    };

    class ToolbarInput final : public MotionInput {
    public:
        void Paint(xgui::Renderer&, xgui::DrawList&, const xgui::StyleSnapshot&) override;
        void OnPointerMove(const xgui::Point& point) override;

    private:
        float offset_ = 0;
        uint32_t epoch_ = 0;
    };

    struct Marquee {
        xgui::Point start, pointer;
        float offset;
        int modifiers, focus, anchor;
        std::vector<int> initial;
        int first = 0, end = 0;
        int left = 0, right = 1;
        bool active = false, changed = false;
        int delayedClick = -1;
        Snapshot pending;
    };
    void UpdateMarquee(xgui::Point point);
    void FinishMarquee(bool commit);
    bool RowHighlighted(int index) const;
    bool Selecting() const { return marquee_ || pressedCheck_ >= 0 || pressed_ == &checkAll_; }
    void SyncCheckAll();
    xgui::Rect CheckBounds(xgui::Rect item) const;
    int CheckAt(xgui::Point point) const;
    bool IconGrid() const { return viewMode_ == ViewMode::MediumIcons || viewMode_ == ViewMode::LargeIcons; }
    int ItemAt(xgui::Point point) const;
    xgui::Rect ItemBounds(int index) const;
    void UpdateGrid(float width);
    void AddMenu(std::string_view id, std::vector<std::string_view> commands);
    void ShowHiddenCrumbs();
    void FillMenu(xgui::Menu& menu, const std::vector<std::string_view>& commands);
    void MenuCommand(ShellRequest::Kind kind, UINT id);
    void CancelShellMenu();
    void Navigate(std::wstring path, int historyTarget = -1);
    void Visit(const std::wstring& path);
    void EditAddress();
    void SubmitAddress();
    void BeginRename();
    void SubmitRename();
    void ConfirmDelete();
    void ConfirmRecycleAction(bool restore);
    void ConfirmEmptyRecycleBin();
    bool CanChangeRecycled() const;
    bool CanEmptyRecycleBin() const;
    void ConfirmUndo(const FileOperationRequest& request);
    std::vector<std::wstring> SelectedPaths() const;
    bool CanTransferToOther() const;
    void TransferToOther(bool move);
    void CopySelection(bool move);
    void PasteClipboard();
    bool AtComputer() const { return current_ && current_->path == kComputerPath; }
    bool AtRemote() const;
    bool AtGitHub() const { return current_ && IsGitHubPath(current_->path); }
    bool Previewing() const { return current_ && current_->preview; }
    void LayoutPreview(xgui::Renderer& renderer, float width);
    void DrawPreview(xgui::Renderer& renderer, xgui::DrawList& dl, xgui::Rect dirty);
    const Action& EmptyAction() const;
    bool CanOperate() const;
    void StartOperation(FileOperationRequest request, std::wstring status);
    void SelectResult();
    void SelectRow(int index, int modifiers = 0);
    void SelectAll();
    void TickRowChecks(float seconds, xgui::Rect& dirty);
    float RowCheckProgress(int index, bool selected) const;
    std::vector<Row> SelectedRows() const;
    void RevealSelection();
    void FocusInput(xgui::Input& input, bool selectAll);
    bool IsVisible(const xgui::Control* control) const;
    void UpdateRowHeight();
    const std::vector<Row>& Rows() const { return visibleSnapshot_ ? visibleSnapshot_->rows : projected_; }
    void RebuildRows(const Listing* previousListing = nullptr);
    void Layout(xgui::Renderer& renderer);
    void DrawIcons(xgui::Renderer& renderer, xgui::DrawList& dl, xgui::Rect dirty);
    void PaintTooltip(xgui::Renderer& renderer, xgui::DrawList& out);
    void UpdateTooltip(xgui::Control* target);
    void ClearTooltip();
    void FocusNextControl(bool reverse);
    void ClearKeyboardFocus();
    bool DrawShellIcon(xgui::Renderer& renderer, xgui::DrawList& dl, const Entry& row, xgui::Rect box);
    bool IsSortControl(const xgui::Control* control) const;
    xgui::Control* Hit(xgui::Point point);
    Row Selected() const;

    std::function<void(std::wstring)> open_;
    std::function<void()> close_;
    std::function<void(FileOperationRequest)> operation_;
    ShellIcons* shellIcons_ = nullptr;
    std::shared_ptr<FileIconCache> iconCache_;
    std::unordered_map<ShellIconKey, uint32_t, ShellIconKey::Hash> iconTextures_;
    std::function<void(bool)> changeTheme_;
    std::function<void()> settingsOpen_;
    std::function<void()> aboutOpen_, githubClone_;
    PaneActions panes_;
    DisplaySettings display_;
    bool toolbarVisible_ = true;
    std::function<bool(std::string_view)> panelVisible_;
    std::function<void(std::string_view)> panelToggle_;
    std::function<void()> panelRestore_;
    std::function<bool()> favoriteAdd_;
    std::function<void(std::wstring)> editTags_;
    std::function<void()> githubOpen_;
    GitHubDownload githubDownload_;
    uint64_t githubTicket_ = 0;
    struct PreviewLine {
        uint32_t offset, length, number;
    };
    std::vector<PreviewLine> previewLines_;
    int wrapColumns_ = 0;
    ClipboardHooks clipboardHooks_{
        [](const std::vector<std::wstring>& paths, bool move) { return SetClipboardFiles(paths, move); },
        [](ClipboardFiles& files) { return ReadClipboardFiles(files); },
        [] { return HasClipboardFiles(); },
    };
    Snapshot current_;
    // 默认顺序直接引用快照；更新 current_ 后，旧快照仍须保留到选区映射完成。
    Snapshot visibleSnapshot_;
    std::vector<Row> projected_;
    std::vector<int> selection_;
    int rangeAnchor_ = -1;
    std::optional<Marquee> marquee_;
    std::vector<std::wstring> paths_;
    std::vector<std::wstring> history_;
    int historyIndex_ = -1;
    int historyTarget_ = -1;
    ActionRegistry actions_;
    xgui::Theme theme_;
    xgui::DrawList draw_;
    xgui::Button back_, forward_, up_, refresh_, retry_, clearFilter_, emptyAction_;
    xgui::Checkbox checkAll_, rowCheck_;
    std::unordered_map<int, xgui::Motion> rowChecks_;
    int pressedCheck_ = -1;
    ColumnHeader sortName_, sortType_, sortTime_, sortSize_;
    xgui::Button viewDetails_, viewList_, viewMedium_, viewLarge_;
    xgui::MenuBar menuBar_;
    FileMenu contextMenu_;
    std::function<void(ShellRequest)> sendMenu_;
    uint64_t nextMenu_ = 0, activeMenu_ = 0;
    xgui::BreadcrumbBar crumbs_;
    xgui::Button crumbOverflow_;
    std::unique_ptr<xgui::Menu> crumbMenu_;
    ToolbarInput address_, filter_, rename_;
    xgui::ScrollView scroll_;
    xgui::Dialog deleteDialog_, undoDialog_;
    std::wstring operationStatus_;
    std::wstring operationDirectory_;
    std::optional<size_t> emptiedCount_;
    std::wstring selectName_;
    enum class FollowUp { None, Select, Edit, ConfirmUndo };
    FollowUp followUp_ = FollowUp::None;
    bool navigating_ = false;
    bool openingRecycleBin_ = false;
    bool openingGitHub_ = false;
    bool operationPending_ = false;
    bool revealSelection_ = false;
    bool icons_ = false;
    xgui::VirtualList* list_;
    std::array<xgui::Control*, 22> controls_{
        &menuBar_, &back_, &forward_, &up_, &refresh_, &crumbs_, &crumbOverflow_, &address_, &filter_,
        &retry_, &clearFilter_, &emptyAction_,
        &checkAll_, &sortName_, &sortType_, &sortTime_, &sortSize_,
        &viewDetails_, &viewList_, &viewMedium_, &viewLarge_, &scroll_};
    xgui::Control* hover_ = nullptr;
    xgui::Control* pressed_ = nullptr;
    xgui::Input* focused_ = nullptr;
    xgui::Control* keyboardFocus_ = nullptr;
    std::wstring tooltipKey_;
    std::wstring tooltipText_;
    xgui::Rect tooltipAnchor_;
    xgui::Rect tooltipRect_;
    float tooltipWait_ = 0.f;
    bool tooltipVisible_ = false;
    xgui::Rect bounds_;
    xgui::Rect frame_, toolbar_, readOnlyBadge_;
    bool hasFrame_ = false;
    SortColumn sortColumn_ = SortColumn::Name;
    bool descending_ = false;
    ViewMode viewMode_ = ViewMode::Details;
    bool animations_ = true;
    bool marqueeSelection_ = true;
    xgui::Motion viewPosition_;
    HoverFade<int> rowHover_;
    xgui::Rect rowHoverDamage_;
    int columns_ = 1, focusIndex_ = -1;
    float cellWidth_ = 1;
    xgui::Point pointer_{-1, -1};
    bool dark_ = false;
    bool gitDecorations_ = true;
    std::shared_ptr<const GitStatusMap> gitStatuses_;
    std::unordered_map<const Entry*, GitStatus> gitRowStatuses_;
    bool layoutDirty_ = true;
};

}
