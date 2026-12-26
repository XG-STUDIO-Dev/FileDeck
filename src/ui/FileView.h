#pragma once

#include "main/LocalDirectory.h"
#include "ui/ActionRegistry.h"

#include <xgui/components/BreadcrumbBar.h>
#include <xgui/components/Button.h>
#include <xgui/components/Input.h>
#include <xgui/components/MenuBar.h>
#include <xgui/components/ScrollView.h>
#include <xgui/components/VirtualList.h>

#include <array>

namespace filedeck {

class FileView {
public:
    enum class SortColumn {
        Name,
        Size,
    };

    explicit FileView(std::function<void(std::wstring)> open, std::function<void()> close = {});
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
    void Press(xgui::Point point, bool doubleClick);
    void Release(xgui::Point point);
    void Blur();
    bool Wheel(xgui::Point point, float steps);
    int Cursor() const;
    int OpenMenuIndex() const { return menuBar_.OpenIndex(); }
    xgui::Control* HitTest(xgui::Point point) { return Hit(point); }
    bool NeedsLayout() const { return layoutDirty_; }
    int LiveRows() const { return list_->LiveRows(); }
    int VisibleRows() const { return static_cast<int>(visible_.size()); }
    Row VisibleRow(int index) const;

private:
    class ToolbarInput final : public xgui::Input {
    public:
        void Paint(xgui::Renderer&, xgui::DrawList&, const xgui::StyleSnapshot&) override;
        void OnPointerMove(const xgui::Point& point) override;

    private:
        float offset_ = 0;
        uint32_t epoch_ = 0;
    };

    void Navigate(std::wstring path, int historyTarget = -1);
    void Visit(const std::wstring& path);
    void EditAddress();
    void SubmitAddress();
    void FocusInput(xgui::Input& input, bool selectAll);
    bool IsVisible(const xgui::Control* control) const;
    void RebuildRows();
    void Layout(xgui::Renderer& renderer);
    void DrawIcons();
    xgui::Control* Hit(xgui::Point point);
    Row Selected() const;

    std::function<void(std::wstring)> open_;
    std::function<void()> close_;
    Snapshot current_;
    std::vector<Row> visible_;
    std::vector<std::wstring> paths_;
    std::vector<std::wstring> history_;
    int historyIndex_ = -1;
    int historyTarget_ = -1;
    ActionRegistry actions_;
    xgui::Theme theme_;
    xgui::DrawList draw_;
    xgui::Button back_, forward_, up_, refresh_, sortName_, sortSize_;
    xgui::MenuBar menuBar_;
    xgui::BreadcrumbBar crumbs_;
    ToolbarInput address_, filter_;
    xgui::ScrollView scroll_;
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
