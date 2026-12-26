#pragma once

#include "main/LocalDirectory.h"
#include "ui/ActionRegistry.h"

#include <xgui/components/BreadcrumbBar.h>
#include <xgui/components/Button.h>
#include <xgui/components/Input.h>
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

    explicit FileView(std::function<void(std::wstring)> open);
    void SetDark(bool dark);
    void Show(Snapshot snapshot);
    void SetFilter(std::wstring filter);
    void SetSort(SortColumn column);
    void Draw(xgui::Renderer& renderer, xgui::Rect dirty);
    xgui::Rect Tick(float seconds);
    bool KeyDown(int key);
    void Char(wchar_t ch);
    void Move(xgui::Point point);
    void Press(xgui::Point point, bool doubleClick);
    void Release(xgui::Point point);
    void Blur();
    bool Wheel(xgui::Point point, float steps);
    int Cursor() const;
    int LiveRows() const { return list_->LiveRows(); }
    int VisibleRows() const { return static_cast<int>(visible_.size()); }
    Row VisibleRow(int index) const;

private:
    void RebuildRows();
    void Layout(xgui::Renderer& renderer);
    void DrawIcons();
    xgui::Control* Hit(xgui::Point point) const;
    Row Selected() const;

    std::function<void(std::wstring)> open_;
    Snapshot current_;
    std::vector<Row> visible_;
    std::vector<std::wstring> paths_;
    ActionRegistry actions_;
    xgui::Theme theme_;
    xgui::DrawList draw_;
    xgui::Button up_, refresh_, sortName_, sortSize_;
    xgui::BreadcrumbBar crumbs_;
    xgui::Input filter_;
    xgui::ScrollView scroll_;
    xgui::VirtualList* list_;
    std::array<xgui::Control*, 7> controls_{
        &up_, &refresh_, &crumbs_, &filter_, &sortName_, &sortSize_, &scroll_};
    xgui::Control* hover_ = nullptr;
    xgui::Control* pressed_ = nullptr;
    xgui::Control* focused_ = nullptr;
    xgui::Rect bounds_;
    SortColumn sortColumn_ = SortColumn::Name;
    bool descending_ = false;
    bool layoutDirty_ = true;
};

}
