#include "ui/FileView.h"

#include <xgui/packs/Fluent2.h>

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <string_view>

namespace filedeck {
namespace {

using namespace xgui;

std::wstring SizeLabel(uint64_t bytes) {
    constexpr const wchar_t* units[] = {L"B", L"KB", L"MB", L"GB", L"TB", L"PB", L"EB"};
    size_t unit = 0;
    double size = static_cast<double>(bytes);
    while (size >= 1024) {
        size /= 1024;
        ++unit;
    }
    wchar_t text[32];
    swprintf_s(text, unit && size < 10 ? L"%.1f %s" : L"%.0f %s", size, units[unit]);
    return text;
}

void Bind(Button& button, const Action& action) {
    button.SetText(action.title);
    button.SetVariant("subtle");
    button.SetOnPress([&action] { ActionRegistry::Invoke(action); });
}

bool ContainsInsensitive(std::wstring_view text, std::wstring_view query) {
    if (query.empty()) return true;
    if (query.size() > text.size()) return false;
    for (size_t i = 0; i + query.size() <= text.size(); ++i) {
        if (CompareStringOrdinal(text.data() + i, static_cast<int>(query.size()),
                                 query.data(), static_cast<int>(query.size()), TRUE) == CSTR_EQUAL)
            return true;
    }
    return false;
}

int CompareNames(std::wstring_view a, std::wstring_view b) {
    const int order = CompareStringOrdinal(a.data(), static_cast<int>(a.size()),
                                           b.data(), static_cast<int>(b.size()), TRUE);
    if (order != CSTR_EQUAL) return order;
    if (a == b) return CSTR_EQUAL;
    return a < b ? CSTR_LESS_THAN : CSTR_GREATER_THAN;
}

}

FileView::FileView(std::function<void(std::wstring)> open)
    : open_(std::move(open)), actions_({
        {"folder.up", L"上一级", 0xE74A, VK_BACK,
            [this] { return paths_.size() > 1; }, [this] { open_(paths_[paths_.size() - 2]); }},
        {"folder.refresh", L"刷新", 0xE72C, VK_F5,
            [this] { return current_ != nullptr; }, [this] { open_(current_->path); }},
        {"folder.enter", L"进入文件夹", 0xE8B7, VK_RETURN,
            [this] { auto row = Selected(); return row && row->directory; },
            [this] { open_((std::filesystem::path(current_->path) / Selected()->name).native()); }},
        {"sort.name", L"名称", 0, -1,
            [this] { return current_ != nullptr; }, [this] { SetSort(SortColumn::Name); }},
        {"sort.size", L"大小", 0, -1,
            [this] { return current_ != nullptr; }, [this] { SetSort(SortColumn::Size); }}
    }) {
    for (auto* control : controls_) control->AttachTheme(&theme_);
    Bind(up_, actions_.Get("folder.up"));
    Bind(refresh_, actions_.Get("folder.refresh"));
    Bind(sortName_, actions_.Get("sort.name"));
    Bind(sortSize_, actions_.Get("sort.size"));
    crumbs_.SetOnItemClick([this](int i) { open_(paths_.at(i)); });
    filter_.SetPlaceholder(L"筛选当前文件夹");
    filter_.SetOnChange([this](const std::wstring&) {
        RebuildRows();
        layoutDirty_ = true;
    });

    list_ = new VirtualList;
    scroll_.SetContent(list_);
    list_->SetRowHeight(36);
    list_->SetTitleProvider([this](int i) { return L"\u2003\u2003" + visible_[i]->name; });
    list_->SetNumberProvider([this](int i) {
        const auto& row = *visible_[i];
        return row.directory ? std::wstring{} : SizeLabel(row.size);
    });
    SetDark(false);
}

void FileView::SetDark(bool dark) {
    if (dark) ApplyFluent2Dark(theme_);
    else ApplyFluent2(theme_);
    theme_.SetDark(dark);
    layoutDirty_ = true;
}

Row FileView::Selected() const {
    const int i = list_->Selected();
    return i >= 0 && i < static_cast<int>(visible_.size()) ? visible_[i] : nullptr;
}

Row FileView::VisibleRow(int index) const {
    return index >= 0 && index < static_cast<int>(visible_.size()) ? visible_[index] : nullptr;
}

void FileView::SetFilter(std::wstring filter) {
    if (filter_.Text() == filter) return;
    filter_.SetText(filter);
}

void FileView::SetSort(SortColumn column) {
    if (sortColumn_ == column) descending_ = !descending_;
    else {
        sortColumn_ = column;
        descending_ = false;
    }
    RebuildRows();
}

void FileView::RebuildRows() {
    const auto selected = Selected();
    visible_.clear();
    if (current_) {
        const std::wstring_view query = filter_.Text();
        for (const auto& row : current_->rows)
            if (ContainsInsensitive(row->name, query)) visible_.push_back(row);

        std::stable_sort(visible_.begin(), visible_.end(), [this](const Row& a, const Row& b) {
            if (a->directory != b->directory) return a->directory;
            if (sortColumn_ == SortColumn::Size && a->size != b->size)
                return descending_ ? a->size > b->size : a->size < b->size;
            const int order = CompareNames(a->name, b->name);
            return descending_ ? order == CSTR_GREATER_THAN : order == CSTR_LESS_THAN;
        });
    }

    list_->SetItemCount(static_cast<int>(visible_.size()));
    int selection = -1;
    if (selected) {
        for (int i = 0; i < static_cast<int>(visible_.size()); ++i) {
            if (visible_[i]->name == selected->name) {
                selection = i;
                break;
            }
        }
    }
    list_->SetSelected(selection);
    layoutDirty_ = true;
}

void FileView::Show(Snapshot snapshot) {
    if (!snapshot) return;
    const bool pathChanged = !current_ || current_->path != snapshot->path;
    if (pathChanged) {
        list_->SetSelected(-1);
        paths_.clear();
        std::vector<std::wstring> labels;
        const std::filesystem::path path(snapshot->path);
        auto at = path.root_path();
        labels.push_back(at.native());
        paths_.push_back(at.native());
        for (const auto& part : path.relative_path()) {
            at /= part;
            labels.push_back(part.native());
            paths_.push_back(at.native());
        }
        crumbs_.SetItems(std::move(labels));
        scroll_.ScrollTo(0);
    }
    current_ = std::move(snapshot);
    RebuildRows();
}

void FileView::Layout(Renderer& renderer) {
    const Rect client = renderer.ClientRect();
    if (!layoutDirty_ && client.w == bounds_.w && client.h == bounds_.h) return;
    if (client.w != bounds_.w) list_->SetItemCount(list_->ItemCount());
    bounds_ = client;
    layoutDirty_ = false;
    const bool icons = renderer.HasFontFamily(L"Segoe Fluent Icons") || renderer.HasFontFamily(L"Segoe MDL2 Assets");
    auto arrange = [&](Control& control, Rect box) {
        control.Style();
        control.Measure({box.w, box.h}, &renderer);
        control.Arrange(box);
    };
    auto button = [&](Button& control, const Action& action, float x, float width) {
        control.SetGlyph(icons ? action.glyph : 0);
        control.SetStateBit(ControlState::Disabled, !action.enabled());
        arrange(control, {x, 10, width, 32});
    };
    button(up_, actions_.Get("folder.up"), 8, 94);
    button(refresh_, actions_.Get("folder.refresh"), 106, 80);
    const float filterX = std::max(198.f, client.w - 202.f);
    arrange(crumbs_, {198, 10, std::max(1.f, filterX - 204.f), 32});
    arrange(filter_, {filterX, 10, std::max(1.f, client.w - filterX - 8.f), 32});
    arrange(sortName_, {18, 53, 120, 30});
    arrange(sortSize_, {std::max(150.f, client.w - 142.f), 53, 120, 30});
    arrange(scroll_, {6, 86, std::max(1.f, client.w - 18), std::max(1.f, client.h - 118)});
}

void FileView::DrawIcons() {
    if (!list_->ItemCount()) return;
    const auto viewport = scroll_.Bounds();
    const auto accent = theme_.ColorOf("surface.accent", Color{});
    const auto file = theme_.ColorOf("text.secondary", Color{});
    draw_.PushClip(viewport);
    for (int i = list_->LastFirst(); i < list_->LastLast(); ++i) {
        const float x = viewport.x + 18;
        const float y = std::round(viewport.y + i * list_->RowHeight() - scroll_.Offset() + 10);
        if (visible_[i]->directory) {
            draw_.FillRect({x, y + 2, 7, 3}, accent);
            draw_.FillRect({x, y + 4, 16, 10}, accent);
        } else {
            draw_.StrokeRound({x + 2.5f, y + 1.5f, 11, 13}, 0, 1, file);
            draw_.FillRect({x + 5, y + 6, 6, 1}, file);
            draw_.FillRect({x + 5, y + 9, 4, 1}, file);
        }
    }
    draw_.PopClip();
}

void FileView::Draw(Renderer& renderer, Rect dirty) {
    Layout(renderer);
    const auto base = theme_.ColorOf("surface.base", Color{});
    const auto card = theme_.ColorOf("surface.card", Color{});
    const auto line = theme_.ColorOf("stroke.subtle", Color{});
    const auto text = theme_.ColorOf("text.secondary", Color{});
    const float w = bounds_.w, h = bounds_.h;
    draw_.Reset();
    draw_.FillRect(bounds_, base);
    draw_.FillRound(crumbs_.Bounds().Inflate(Insets(6, 0, 6, 0)), 4, card);
    draw_.StrokeRound(crumbs_.Bounds().Inflate(Insets(6, 0, 6, 0)), 4, 1, line);
    draw_.FillRect({0, 52, w, h - 82}, card);
    for (const float y : {52.f, 83.f, h - 30}) draw_.FillRect({0, y, w, 1}, line);
    for (auto* control : controls_) control->Paint(renderer, draw_, control->Style());
    DrawIcons();

    TextSpec label;
    label.size = 12;
    auto write = [&](const std::wstring& value, float x, float y) {
        const auto id = renderer.AddText(value, label);
        draw_.Text(id, {x, y, renderer.TextBounds(id).w, 20}, text);
    };
    std::wstring status = std::to_wstring(list_->ItemCount()) + L" 个项目";
    if (current_ && !filter_.Text().empty())
        status = std::to_wstring(list_->ItemCount()) + L" / " +
                 std::to_wstring(current_->rows.size()) + L" 个项目";
    if (!current_ || !current_->complete) status += L"    正在读取…";
    else if (current_->error) status = L"无法读取目录，Windows 错误 " + std::to_wstring(current_->error);
    else {
        if (!current_->watching) status += L"    自动更新不可用";
        if (!list_->ItemCount())
            write(filter_.Text().empty() ? L"此文件夹为空" : L"没有匹配项", 24, 102);
    }
    write(status, 18, h - 23);
    if (current_ && current_->watching) {
        draw_.Circle({w - 82, h - 15}, 3, theme_.ColorOf("surface.accent", Color{}));
        write(L"自动更新", w - 72, h - 23);
    }
    renderer.Draw(draw_, dirty);
}

Rect FileView::Tick(float seconds) {
    Rect dirty;
    for (auto* control : controls_) {
        const bool animated = control->TickAnimation(seconds);
        if (control->Tick(seconds) || animated) dirty = dirty.Union(control->Bounds().Inflate(3));
    }
    return dirty;
}

bool FileView::KeyDown(int key) {
    if (key == VK_F5) return actions_.HandleKey(key);
    if (focused_) {
        if (key == VK_ESCAPE) {
            filter_.SetText({});
            Blur();
        } else {
            focused_->OnKeyDown(key);
        }
        return true;
    }
    if (key != VK_DOWN && key != VK_UP) return actions_.HandleKey(key);
    if (!list_->ItemCount()) return false;
    int index = list_->Selected();
    index = std::clamp(index + (key == VK_UP ? -1 : 1), 0, list_->ItemCount() - 1);
    list_->SetSelected(index);
    const float y = index * list_->RowHeight();
    const float bottom = y + list_->RowHeight() - scroll_.ViewportHeight();
    if (y < scroll_.Offset()) scroll_.ScrollTo(y);
    else if (bottom > scroll_.Offset()) scroll_.ScrollTo(bottom);
    return true;
}

void FileView::Char(wchar_t ch) {
    if (focused_) focused_->OnChar(ch);
}

Control* FileView::Hit(Point p) const {
    for (auto* control : controls_) {
        if (control->AcceptsPointer() && control->HitBounds().Contains(p)) return control;
    }
    return nullptr;
}

void FileView::Move(Point p) {
    auto* target = Hit(p);
    if (hover_ != target) {
        if (hover_) {
            hover_->SetStateBit(ControlState::Hovered, false);
            hover_->OnPointerLeave();
        }
        hover_ = target;
        if (hover_) hover_->SetStateBit(ControlState::Hovered, true);
    }
    if (auto* receiver = pressed_ ? pressed_ : hover_) receiver->OnPointerMove(p);
}

void FileView::Press(Point p, bool doubleClick) {
    pressed_ = Hit(p);
    if (focused_ && focused_ != pressed_) focused_->SetStateBit(ControlState::Focused, false);
    focused_ = pressed_ == &filter_ ? pressed_ : nullptr;
    if (focused_) focused_->SetStateBit(ControlState::Focused, true);
    if (!pressed_) return;
    pressed_->SetStateBit(ControlState::Pressed, true);
    pressed_->OnPointerDown(p);
    if (doubleClick && pressed_ == &scroll_ && p.x < scroll_.Bounds().R() - 12)
        ActionRegistry::Invoke(actions_.Get("folder.enter"));
}

void FileView::Release(Point p) {
    if (!pressed_) return;
    pressed_->SetStateBit(ControlState::Pressed, false);
    pressed_->OnPointerUp(p);
    if (pressed_ == Hit(p)) pressed_->OnActivate();
    pressed_ = nullptr;
}

void FileView::Blur() {
    if (focused_) focused_->SetStateBit(ControlState::Focused, false);
    focused_ = nullptr;
}

bool FileView::Wheel(Point p, float steps) {
    return scroll_.Bounds().Contains(p) && scroll_.OnWheel(p, steps);
}

int FileView::Cursor() const {
    return hover_ ? hover_->CursorKind() : 0;
}

}
