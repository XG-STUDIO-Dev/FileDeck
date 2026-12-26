#include "ui/FileView.h"

#include <xgui/packs/Fluent2.h>
#include <xgui/components/Menu.h>
#include <xgui/Popup.h>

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

FileView::FileView(std::function<void(std::wstring)> open, std::function<void()> close)
    : open_(std::move(open)), close_(std::move(close)), actions_({
        {"folder.back", L"后退", 0xE72B, shortcut::Alt | VK_LEFT,
            [this] { return historyIndex_ > 0; },
            [this] { Navigate(history_[historyIndex_ - 1], historyIndex_ - 1); }},
        {"folder.forward", L"前进", 0xE72A, shortcut::Alt | VK_RIGHT,
            [this] { return historyIndex_ + 1 < static_cast<int>(history_.size()); },
            [this] { Navigate(history_[historyIndex_ + 1], historyIndex_ + 1); }},
        {"folder.up", L"上一级", 0xE74A, VK_BACK,
            [this] { return paths_.size() > 1; }, [this] { Navigate(paths_[paths_.size() - 2]); }},
        {"folder.refresh", L"刷新", 0xE72C, VK_F5,
            [this] { return current_ != nullptr; }, [this] { Navigate(current_->path); }},
        {"folder.enter", L"进入文件夹", 0xE8B7, VK_RETURN,
            [this] { auto row = Selected(); return row && row->directory; },
            [this] { Navigate((std::filesystem::path(current_->path) / Selected()->name).native()); }},
        {"folder.address", L"编辑地址", 0xE70F, shortcut::Ctrl | 'L',
            [this] { return current_ != nullptr; }, [this] { EditAddress(); }},
        {"folder.filter", L"筛选当前文件夹", 0xE71C, shortcut::Ctrl | 'F',
            [] { return true; }, [this] { FocusInput(filter_, true); }},
        {"app.close", L"退出", 0, shortcut::Alt | VK_F4,
            [this] { return static_cast<bool>(close_); }, [this] { close_(); }},
        {"menu.file", L"文件", 0, shortcut::Alt | 'F',
            [] { return true; }, [this] { menuBar_.OpenItem(0); }},
        {"menu.view", L"视图", 0, shortcut::Alt | 'V',
            [] { return true; }, [this] { menuBar_.OpenItem(1); }},
        {"menu.tools", L"工具", 0, shortcut::Alt | 'T',
            [] { return true; }, [this] { menuBar_.OpenItem(2); }},
        {"menu.window", L"窗口", 0, shortcut::Alt | 'W',
            [] { return true; }, [this] { menuBar_.OpenItem(3); }},
        {"sort.name", L"名称", 0, -1,
            [this] { return current_ != nullptr; }, [this] { SetSort(SortColumn::Name); }},
        {"sort.size", L"大小", 0, -1,
            [this] { return current_ != nullptr; }, [this] { SetSort(SortColumn::Size); }}
    }) {
    for (auto* control : controls_) control->AttachTheme(&theme_);
    Bind(back_, actions_.Get("folder.back"));
    Bind(forward_, actions_.Get("folder.forward"));
    Bind(up_, actions_.Get("folder.up"));
    Bind(refresh_, actions_.Get("folder.refresh"));
    Bind(sortName_, actions_.Get("sort.name"));
    Bind(sortSize_, actions_.Get("sort.size"));
    menuBar_.AddItem(L"文件", [this](Menu& menu) {
        const auto address = menu.AddItem(L"打开位置…", L"Ctrl+L");
        const auto refresh = menu.AddItem(L"刷新", L"F5");
        const auto parent = menu.AddItem(L"上一级", L"Backspace");
        menu.AddSeparator();
        const auto quit = menu.AddItem(L"退出", L"Alt+F4");
        menu.SetEnabledItem(address, actions_.Get("folder.address").enabled());
        menu.SetEnabledItem(refresh, actions_.Get("folder.refresh").enabled());
        menu.SetEnabledItem(parent, actions_.Get("folder.up").enabled());
        menu.SetEnabledItem(quit, actions_.Get("app.close").enabled());
        menu.SetOnPick([this, address, refresh, parent, quit](size_t index) {
            if (index == address) ActionRegistry::Invoke(actions_.Get("folder.address"));
            else if (index == refresh) ActionRegistry::Invoke(actions_.Get("folder.refresh"));
            else if (index == parent) ActionRegistry::Invoke(actions_.Get("folder.up"));
            else if (index == quit) ActionRegistry::Invoke(actions_.Get("app.close"));
        });
    });
    menuBar_.AddItem(L"视图", [this](Menu& menu) {
        const auto filter = menu.AddItem(L"筛选当前文件夹", L"Ctrl+F");
        const auto name = menu.AddItem(L"按名称排序");
        const auto size = menu.AddItem(L"按大小排序");
        menu.AddSeparator();
        const auto dark = menu.AddToggle(L"深色主题", dark_);
        menu.SetCheckGlyph(0xE73E);
        menu.SetOnPick([this, filter, name, size, dark](size_t index) {
            if (index == filter) ActionRegistry::Invoke(actions_.Get("folder.filter"));
            else if (index == name) {
                SetSort(SortColumn::Name);
            } else if (index == size) {
                SetSort(SortColumn::Size);
            } else if (index == dark) {
                SetDark(!dark_);
            }
        });
    });
    menuBar_.AddItem(L"工具", [this](Menu& menu) {
        const auto refresh = menu.AddItem(L"重新读取目录", L"F5");
        const auto address = menu.AddItem(L"编辑地址", L"Ctrl+L");
        const auto filter = menu.AddItem(L"打开筛选", L"Ctrl+F");
        menu.SetEnabledItem(refresh, actions_.Get("folder.refresh").enabled());
        menu.SetOnPick([this, refresh, address, filter](size_t index) {
            if (index == refresh) ActionRegistry::Invoke(actions_.Get("folder.refresh"));
            else if (index == address) ActionRegistry::Invoke(actions_.Get("folder.address"));
            else if (index == filter) ActionRegistry::Invoke(actions_.Get("folder.filter"));
        });
    });
    menuBar_.AddItem(L"窗口", [this](Menu& menu) {
        const auto close = menu.AddItem(L"关闭窗口", L"Alt+F4");
        menu.SetEnabledItem(close, actions_.Get("app.close").enabled());
        menu.SetOnPick([this, close](size_t index) {
            if (index == close) ActionRegistry::Invoke(actions_.Get("app.close"));
        });
    });
    crumbs_.SetOnItemClick([this](int i) { Navigate(paths_.at(i)); });
    address_.SetPlaceholder(L"输入文件夹路径");
    address_.SetOnSubmit([this](const std::wstring&) { SubmitAddress(); });
    filter_.SetPlaceholder(actions_.Get("folder.filter").title);
    filter_.SetOnSubmit([this](const std::wstring&) { Blur(); });
    filter_.SetOnChange([this](const std::wstring&) {
        scroll_.ScrollTo(0);
        RebuildRows();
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

void FileView::Navigate(std::wstring path, int historyTarget) {
    if (focused_ == &address_) Blur();
    historyTarget_ = historyTarget;
    open_(std::move(path));
}

void FileView::Visit(const std::wstring& path) {
    // 等目录快照抵达再移动历史游标，取消的导航不应留下记录。
    if (historyTarget_ >= 0 && history_[historyTarget_] == path) {
        historyIndex_ = historyTarget_;
    } else {
        history_.resize(historyIndex_ + 1);
        history_.push_back(path);
        if (history_.size() > 64) history_.erase(history_.begin());
        historyIndex_ = static_cast<int>(history_.size()) - 1;
    }

    paths_.clear();
    std::vector<std::wstring> labels;
    const std::filesystem::path location(path);
    auto at = location.root_path();
    const auto parts = location.relative_path();
    auto part = parts.begin();
    // UNC 地址从共享根开始，避免把服务器名当作可枚举的目录。
    if (at.native().starts_with(L"\\\\") && part != parts.end()) at /= *part++;
    labels.push_back(at.native());
    paths_.push_back(at.native());
    for (; part != parts.end(); ++part) {
        at /= *part;
        labels.push_back(part->native());
        paths_.push_back(at.native());
    }
    crumbs_.SetItems(std::move(labels));
    list_->SetSelected(-1);
    scroll_.ScrollTo(0);
    if (focused_ == &address_) Blur();
}

void FileView::ToolbarInput::Paint(Renderer& renderer, DrawList& draw, const StyleSnapshot& style) {
    if (epoch_ != renderer.TextEpoch()) {
        epoch_ = renderer.TextEpoch();
        handle_ = 0xFFFFFFFFu;
    }
    UpdateTextArea();
    EnsureLayout(renderer);
    // 当前 UI Pro 用正值计算滚动距离，绘制与指针命中却使用带符号的文本偏移。
    scrollX_ = std::min(offset_, std::max(0.f, handleWidth_ - TextArea().w + 2));
    ScrollToCaret(renderer);
    offset_ = scrollX_;
    scrollX_ = -offset_;
    Input::Paint(renderer, draw, style);
    caretRect_.x -= offset_;
}

void FileView::ToolbarInput::OnPointerMove(const Point& point) {
    scrollX_ = -offset_;
    Input::OnPointerMove(point);
    scrollX_ = -offset_;
}

void FileView::FocusInput(Input& input, bool selectAll) {
    if (focused_ != &input) Blur();
    focused_ = &input;
    input.SetStateBit(ControlState::Focused, true);
    if (selectAll) {
        input.SetCaret(static_cast<int>(input.Text().size()));
        input.SetCaret(0, true);
    }
    input.Invalidate();
}

void FileView::EditAddress() {
    if (focused_ != &address_) address_.SetText(current_->path);
    FocusInput(address_, true);
}

void FileView::SubmitAddress() {
    std::wstring_view text = address_.Text();
    const auto start = text.find_first_not_of(L" \t\r\n");
    if (start == text.npos) return;
    text = text.substr(start, text.find_last_not_of(L" \t\r\n") - start + 1);
    if (text.size() >= 2 && text.front() == L'"' && text.back() == L'"')
        text = text.substr(1, text.size() - 2);
    if (text.empty()) return;

    std::filesystem::path target(text);
    if (target.has_root_name() && !target.has_root_directory() && !target.has_relative_path())
        target /= L"\\";
    Navigate((std::filesystem::path(current_->path) / target).lexically_normal().native());
}

void FileView::SetDark(bool dark) {
    if (dark) ApplyFluent2Dark(theme_);
    else ApplyFluent2(theme_);
    theme_.SetDark(dark);
    dark_ = dark;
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
    layoutDirty_ = true;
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
}

void FileView::Show(Snapshot snapshot) {
    if (!snapshot) return;
    const bool pathChanged = !current_ || current_->path != snapshot->path;
    if (pathChanged) Visit(snapshot->path);
    historyTarget_ = -1;
    current_ = std::move(snapshot);
    if (pathChanged && !filter_.Text().empty()) SetFilter({});
    else RebuildRows();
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
    auto button = [&](Button& control, const Action& action, float x, const wchar_t* fallback) {
        control.SetText(icons ? L"" : fallback);
        control.SetGlyph(icons ? action.glyph : 0);
        control.SetStateBit(ControlState::Disabled, !action.enabled());
        arrange(control, {x, 34, 36, 32});
    };
    arrange(menuBar_, {8, 0, std::max(1.f, client.w - 16), 32});
    button(back_, actions_.Get("folder.back"), 8, L"←");
    button(forward_, actions_.Get("folder.forward"), 46, L"→");
    button(up_, actions_.Get("folder.up"), 84, L"↑");
    button(refresh_, actions_.Get("folder.refresh"), 122, L"↻");
    const float filterWidth = std::clamp(client.w * .24f, 132.f, 230.f);
    const float filterX = client.w - filterWidth - 12;
    arrange(crumbs_, {172, 34, std::max(1.f, filterX - 186), 32});
    arrange(address_, crumbs_.Bounds().Inflate(Insets(6, 0, 6, 0)));
    arrange(filter_, {filterX, 34, filterWidth, 32});
    auto header = [&](Button& control, const Action& action, SortColumn column, float x) {
        std::wstring label = action.title;
        if (sortColumn_ == column) label += descending_ ? L" ↓" : L" ↑";
        control.SetText(std::move(label));
        control.SetStateBit(ControlState::Disabled, !action.enabled());
        arrange(control, {x, 77, 82, 30});
    };
    header(sortName_, actions_.Get("sort.name"), SortColumn::Name, 8);
    header(sortSize_, actions_.Get("sort.size"), SortColumn::Size, client.w - 94);
    arrange(scroll_, {6, 110, std::max(1.f, client.w - 18), std::max(1.f, client.h - 142)});
}

bool FileView::IsVisible(const Control* control) const {
    if (control == &address_) return focused_ == &address_;
    if (control == &crumbs_) return focused_ != &address_;
    return true;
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
    if (IsVisible(&crumbs_)) {
        draw_.FillRound(address_.Bounds(), 4, card);
        draw_.StrokeRound(address_.Bounds(), 4, 1, line);
    }
    draw_.FillRect({0, 76, w, h - 106}, card);
    for (const float y : {32.f, 76.f, 107.f, h - 30}) draw_.FillRect({0, y, w, 1}, line);
    for (auto* control : controls_) {
        if (IsVisible(control)) control->Paint(renderer, draw_, control->Style());
    }
    DrawIcons();
    xgui::PopupHost::Instance().Paint(renderer, draw_);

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

bool FileView::KeyDown(int key, int modifiers) {
    if (modifiers || key == VK_F5) {
        if (actions_.HandleKey(key | modifiers)) return true;
        if (!focused_ || (modifiers & shortcut::Alt) || key == VK_F5) return false;
    }
    if (focused_) {
        if (focused_->Composing()) return true;
        if (key == VK_ESCAPE) {
            if (focused_ == &filter_) SetFilter({});
            Blur();
        } else {
            focused_->OnKeyDown(key);
            if (focused_) focused_->Invalidate();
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

Control* FileView::Hit(Point p) {
    if (current_ && IsVisible(&crumbs_) && address_.Bounds().Contains(p)) {
        for (size_t i = 0; i < crumbs_.VisibleCount(); ++i) {
            if (crumbs_.VisibleIndexAt(i) + 1 < static_cast<int>(paths_.size()) &&
                crumbs_.VisibleRectAt(i).Contains(p)) return &crumbs_;
        }
        return &address_;
    }
    for (auto* control : controls_) {
        if (IsVisible(control) && control->AcceptsPointer() && control->HitBounds().Contains(p)) return control;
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
    if (pressed_ == &address_ && focused_ != &address_) {
        pressed_ = nullptr;
        ActionRegistry::Invoke(actions_.Get("folder.address"));
        return;
    }
    if (pressed_ == &filter_) FocusInput(filter_, false);
    else if (pressed_ != focused_) Blur();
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
    if (pressed_ == Hit(p) && pressed_ != &menuBar_) pressed_->OnActivate();
    pressed_ = nullptr;
}

void FileView::Blur() {
    if (!focused_) return;
    focused_->SetComposition({});
    focused_->SetCaret(focused_->Caret());
    focused_->SetStateBit(ControlState::Focused, false);
    focused_ = nullptr;
}

bool FileView::Wheel(Point p, float steps) {
    return scroll_.Bounds().Contains(p) && scroll_.OnWheel(p, steps);
}

int FileView::Cursor() const {
    return hover_ ? hover_->CursorKind() : 0;
}

}
