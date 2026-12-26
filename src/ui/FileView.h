#pragma once

#include "main/LocalDirectory.h"
#include "main/FileOperations.h"
#include "ui/FileMenu.h"

#include <xgui/components/BreadcrumbBar.h>
#include <xgui/components/Button.h>
#include <xgui/components/Dialog.h>
#include <xgui/components/Input.h>
#include <xgui/components/Menu.h>
#include <xgui/components/MenuBar.h>
#include <xgui/components/ScrollView.h>
#include <xgui/components/VirtualList.h>

#include <array>
#include <memory>
#include <optional>

namespace filedeck {

class FileView {
public:
    enum class SortColumn {
        Name,
        Size,
    };

    explicit FileView(std::function<void(std::wstring)> open, std::function<void()> close = {},
                      std::function<void(FileOperationRequest)> operation = {});
    void SetDark(bool dark);
    void Show(Snapshot snapshot);
    void SetFilter(std::wstring filter);
    void SetSort(SortColumn column);
    void Draw(xgui::Renderer& renderer, xgui::Rect dirty);
    xgui::Rect Tick(float seconds);
    bool KeyDown(int key, int modifiers = 0);
    void Char(wchar_t ch);
    xgui::Input* FocusedInput() { return focused_; }
    void Move(xgui::Point point);
    void Press(xgui::Point point, bool doubleClick, int modifiers = 0);
    void Release(xgui::Point point);
    void CancelPointer();
    bool ContextMenu(std::optional<xgui::Point> point = {});
    void SetShellMenu(std::function<void(ShellRequest)> send) { sendMenu_ = std::move(send); }
    xgui::Rect MenuAnchor() const { return contextMenu_.Anchor(); }
    void UpdateMenu(ShellUpdate update);
    void Blur();
    void OperationFinished(const FileOperationResult& result);
    bool Wheel(xgui::Point point, float steps);
    int Cursor() const;
    int OpenMenuIndex() const { return menuBar_.OpenIndex(); }
    xgui::Control* HitTest(xgui::Point point) { return Hit(point); }
    bool NeedsLayout() const { return layoutDirty_; }
    int LiveRows() const { return list_->LiveRows(); }
    int VisibleRows() const { return static_cast<int>(visible_.size()); }
    int SelectedCount() const;
    Row VisibleRow(int index) const;
    const std::wstring& OperationStatus() const { return operationStatus_; }

private:
    class ToolbarInput final : public xgui::Input {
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
        bool active = false, changed = false;
        Snapshot pending;
    };
    void UpdateMarquee(xgui::Point point);
    void FinishMarquee(bool commit);
    bool RowHighlighted(int index) const;
    void AddMenu(std::string_view id, std::vector<std::string_view> commands);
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
    bool CanOperate() const;
    void StartOperation(FileOperationRequest request, std::wstring status);
    void SelectResult();
    void SelectRow(int index, int modifiers = 0);
    void SelectAll();
    std::vector<Row> SelectedRows() const;
    void RevealSelection();
    void FocusInput(xgui::Input& input, bool selectAll);
    bool IsVisible(const xgui::Control* control) const;
    void RebuildRows();
    void Layout(xgui::Renderer& renderer);
    void DrawIcons();
    xgui::Control* Hit(xgui::Point point);
    Row Selected() const;

    std::function<void(std::wstring)> open_;
    std::function<void()> close_;
    std::function<void(FileOperationRequest)> operation_;
    Snapshot current_;
    std::vector<Row> visible_;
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
    xgui::Button back_, forward_, up_, refresh_, sortName_, sortSize_;
    xgui::MenuBar menuBar_;
    FileMenu contextMenu_;
    std::function<void(ShellRequest)> sendMenu_;
    uint64_t nextMenu_ = 0, activeMenu_ = 0;
    xgui::BreadcrumbBar crumbs_;
    ToolbarInput address_, filter_, rename_;
    xgui::ScrollView scroll_;
    xgui::Dialog deleteDialog_;
    std::wstring operationStatus_;
    std::wstring selectName_;
    enum class FollowUp { None, Select, Edit };
    FollowUp followUp_ = FollowUp::None;
    bool navigating_ = false;
    bool operationPending_ = false;
    bool revealSelection_ = false;
    bool icons_ = false;
    xgui::VirtualList* list_;
    std::array<xgui::Control*, 11> controls_{
        &menuBar_, &back_, &forward_, &up_, &refresh_, &crumbs_, &address_, &filter_, &sortName_, &sortSize_, &scroll_};
    xgui::Control* hover_ = nullptr;
    xgui::Control* pressed_ = nullptr;
    xgui::Input* focused_ = nullptr;
    xgui::Rect bounds_;
    SortColumn sortColumn_ = SortColumn::Name;
    bool descending_ = false;
    bool dark_ = false;
    bool layoutDirty_ = true;
};

}
