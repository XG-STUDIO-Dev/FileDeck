#include "ui/FileView.h"

#include <xgui/packs/Fluent2.h>
#include <xgui/Popup.h>

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <numeric>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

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

std::unordered_map<std::wstring_view, bool> RowTypes(const std::vector<Row>& rows) {
    std::unordered_map<std::wstring_view, bool> names;
    names.reserve(rows.size());
    for (const auto& row : rows) names.emplace(row->name, row->directory);
    return names;
}

}

FileView::FileView(std::function<void(std::wstring)> open, std::function<void()> close,
                   std::function<void(FileOperationRequest)> operation)
    : open_(std::move(open)), close_(std::move(close)), operation_(std::move(operation)), actions_({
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
        {"file.open", L"打开", 0xE8E5, VK_RETURN,
            [this] { return selection_.size() == 1 && (Selected()->directory || CanOperate()); },
            [this] {
                const auto row = Selected();
                if (row->directory) Navigate((std::filesystem::path(current_->path) / row->name).native());
                else StartOperation({FileOperationKind::Open, current_->path, {row->name}, {}}, L"正在打开…");
            }},
        {"file.rename", L"重命名", 0xE70F, VK_F2,
            [this] { return selection_.size() == 1 && CanOperate(); }, [this] { BeginRename(); }},
        {"file.delete", L"删除", 0xE74D, VK_DELETE,
            [this] { return !selection_.empty() && CanOperate(); }, [this] { ConfirmDelete(); }},
        {"file.selectAll", L"全选", 0xE8B3, shortcut::Ctrl | 'A',
            [this] { return !focused_ && !visible_.empty(); }, [this] { SelectAll(); }},
        {"folder.new", L"新建文件夹", 0xE710, shortcut::Ctrl | shortcut::Shift | 'N',
            [this] { return CanOperate() && focused_ != &rename_; },
            [this] {
                Blur();
                SetFilter({});
                StartOperation({FileOperationKind::NewFolder, current_->path, {}, {}}, L"正在创建文件夹…");
            }},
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
        {"view.dark", L"深色主题", 0, -1,
            [] { return true; }, [this] { SetDark(!dark_); }},
        {"sort.name", L"名称", 0, -1,
            [this] { return current_ != nullptr; }, [this] { SetSort(SortColumn::Name); }},
        {"sort.size", L"大小", 0, -1,
            [this] { return current_ != nullptr; }, [this] { SetSort(SortColumn::Size); }}
    }), contextMenu_([this](ShellRequest::Kind kind, UINT id) { MenuCommand(kind, id); }) {
    for (auto* control : controls_) control->AttachTheme(&theme_);
    contextMenu_.AttachTheme(&theme_);
    rename_.AttachTheme(&theme_);
    Bind(back_, actions_.Get("folder.back"));
    Bind(forward_, actions_.Get("folder.forward"));
    Bind(up_, actions_.Get("folder.up"));
    Bind(refresh_, actions_.Get("folder.refresh"));
    Bind(sortName_, actions_.Get("sort.name"));
    Bind(sortSize_, actions_.Get("sort.size"));
    AddMenu("menu.file", {"folder.address", "folder.refresh", "folder.up", "", "file.open",
                          "folder.new", "file.rename", "file.delete", "", "app.close"});
    AddMenu("menu.view", {"folder.filter", "sort.name", "sort.size", "", "view.dark"});
    AddMenu("menu.tools", {"folder.refresh", "folder.address", "folder.filter", "", "file.selectAll", "file.rename", "file.delete"});
    AddMenu("menu.window", {"app.close"});
    crumbs_.SetOnItemClick([this](int i) { Navigate(paths_.at(i)); });
    address_.SetPlaceholder(L"输入文件夹路径");
    address_.SetOnSubmit([this](const std::wstring&) { SubmitAddress(); });
    filter_.SetPlaceholder(actions_.Get("folder.filter").title);
    filter_.SetOnSubmit([this](const std::wstring&) { Blur(); });
    rename_.SetOnSubmit([this](const std::wstring&) { SubmitRename(); });
    deleteDialog_.AttachTheme(&theme_);
    deleteDialog_.SetTitle(L"移到回收站");
    deleteDialog_.SetPrimaryText(L"移到回收站");
    deleteDialog_.SetCloseText(L"取消");
    deleteDialog_.SetOnClosed([this] { deleteDialog_.SetOnPrimary({}); });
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

void FileView::AddMenu(std::string_view id, std::vector<std::string_view> commands) {
    menuBar_.AddItem(actions_.Get(id).title, [this, commands = std::move(commands)](Menu& menu) {
        FillMenu(menu, commands);
    });
}

void FileView::FillMenu(Menu& menu, const std::vector<std::string_view>& commands) {
    menu.SetCheckGlyph(icons_ ? 0xE73E : 0);
    std::vector<const Action*> items;
    for (const auto command : commands) {
        if (command.empty()) {
            menu.AddSeparator();
            items.push_back(nullptr);
            continue;
        }
        const auto& action = actions_.Get(command);
        items.push_back(&action);
        std::wstring title = action.title;
        if (command.starts_with("sort.")) title = L"按" + title + L"排序";
        if (command == "view.dark" && dark_ && !icons_) title += L" (已启用)";
        const auto index = command == "view.dark" ? menu.AddToggle(title, dark_) :
            menu.AddItem(title, ShortcutLabel(action.key), icons_ ? action.glyph : 0);
        menu.SetEnabledItem(index, action.enabled());
        if (command == "file.delete") menu.SetDanger(index, true);
    }
    menu.SetOnPick([items = std::move(items)](size_t i) {
        if (i < items.size() && items[i]) ActionRegistry::Invoke(*items[i]);
    });
}

bool FileView::ContextMenu(std::optional<Point> point) {
    auto& host = PopupHost::Instance();
    if (host.ModalBlocking()) return true;
    if (contextMenu_.IsOpen() && point && contextMenu_.Contains(*point)) return true;
    if (!current_ || navigating_ || pressed_ || (focused_ && !point)) return false;
    const auto viewport = scroll_.Bounds();
    if (point && (Hit(*point) != &scroll_ || (scroll_.MaxOffset() > 0 && point->x >= viewport.R() - 12))) {
        CancelShellMenu();
        return false;
    }
    host.CloseAllAnimated();
    Blur();
    Point anchor{viewport.x + 40, viewport.y + 8};
    if (point) {
        anchor = *point;
        scroll_.ScrollTo(scroll_.Offset());
        list_->OnPointerDown({anchor.x, anchor.y + scroll_.Offset()});
        const int index = list_->Selected();
        if (!std::binary_search(selection_.begin(), selection_.end(), index)) SelectRow(index);
    } else if (Selected()) {
        RevealSelection();
        anchor.y = viewport.y + (list_->Selected() + 1) * list_->RowHeight() - scroll_.Offset();
    }

    std::vector<const Action*> commands;
    if (selection_.empty()) {
        commands = {&actions_.Get("folder.new"), &actions_.Get("folder.refresh")};
    } else {
        if (selection_.size() == 1) commands = {&actions_.Get("file.open"), &actions_.Get("file.rename")};
        commands.push_back(&actions_.Get("file.delete"));
    }
    const bool load = sendMenu_ && CanOperate();
    if (!contextMenu_.Show(anchor, std::move(commands), load)) return false;
    if (load) {
        activeMenu_ = ++nextMenu_;
        sendMenu_({ShellRequest::Load, activeMenu_, 0, {current_->path, SelectedRows()}});
    }
    return true;
}

void FileView::MenuCommand(ShellRequest::Kind kind, UINT id) {
    if (!activeMenu_) return;
    const auto session = activeMenu_;
    if (kind != ShellRequest::Expand) activeMenu_ = 0;
    sendMenu_({kind, session, id});
}

void FileView::CancelShellMenu() {
    contextMenu_.Close();
    MenuCommand(ShellRequest::Cancel, 0);
}

void FileView::UpdateMenu(ShellUpdate update) {
    if (update.kind == ShellUpdate::Items) {
        if (activeMenu_ && update.session == activeMenu_)
            contextMenu_.Populate(update.parent, std::move(update.items));
        return;
    }
    if (update.session != nextMenu_ || !current_ || current_->path != update.directory ||
        navigating_ || operationPending_) return;
    if (update.kind == ShellUpdate::Failed) operationStatus_ = L"系统菜单命令执行失败";
    else if (!current_->watching && !activeMenu_) ActionRegistry::Invoke(actions_.Get("folder.refresh"));
}

void FileView::Navigate(std::wstring path, int historyTarget) {
    if (focused_ != &filter_) Blur();
    navigating_ = true;
    followUp_ = FollowUp::None;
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
    SelectRow(-1);
    scroll_.ScrollTo(0);
    if (focused_ != &filter_) Blur();
    deleteDialog_.Close();
    CancelShellMenu();
    followUp_ = FollowUp::None;
    operationStatus_.clear();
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

void FileView::BeginRename() {
    const auto row = Selected();
    if (!row || !CanOperate()) return;
    layoutDirty_ = true;
    operationStatus_.clear();
    rename_.SetText(row->name);
    FocusInput(rename_, true);
    const auto dot = row->name.rfind(L'.');
    if (!row->directory && dot != 0 && dot != std::wstring::npos) {
        rename_.SetCaret(static_cast<int>(dot));
        rename_.SetCaret(0, true);
    }
}

void FileView::SubmitRename() {
    const auto row = Selected();
    if (!row || !CanOperate() || row->name == rename_.Text()) {
        Blur();
        return;
    }
    if (!IsValidFileName(rename_.Text())) {
        operationStatus_ = L"名称无效，请修改后重试";
        layoutDirty_ = true;
        rename_.Invalidate();
        return;
    }
    FileOperationRequest request{FileOperationKind::Rename, current_->path, {row->name}, rename_.Text()};
    Blur();
    StartOperation(std::move(request), L"正在重命名…");
}

void FileView::ConfirmDelete() {
    auto rows = SelectedRows();
    Blur();
    const auto target = rows.size() == 1 ? L"“" + rows.front()->name + L"”" :
                                          L"选中的 " + std::to_wstring(rows.size()) + L" 个项目";
    deleteDialog_.SetText(L"确定要将" + target + L"移到回收站吗？");
    deleteDialog_.SetOnPrimary([this, path = current_->path, rows = std::move(rows)] {
        if (!CanOperate() || path != current_->path || rows.size() != selection_.size()) return;
        FileOperationRequest request{FileOperationKind::Recycle, path};
        request.names.reserve(rows.size());
        const auto types = RowTypes(rows);
        for (int index : selection_) {
            const auto& selected = visible_[index];
            const auto it = types.find(selected->name);
            if (it == types.end() || it->second != selected->directory) return;
            request.names.push_back(selected->name);
        }
        StartOperation(std::move(request), L"正在移到回收站…");
    });
    deleteDialog_.Open();
}

bool FileView::CanOperate() const {
    return operation_ && current_ && current_->complete && !current_->error && !navigating_ && !operationPending_;
}

void FileView::StartOperation(FileOperationRequest request, std::wstring status) {
    operationPending_ = true;
    operationStatus_ = std::move(status);
    selectName_.clear();
    followUp_ = FollowUp::None;
    if (request.kind == FileOperationKind::NewFolder) followUp_ = FollowUp::Edit;
    if (request.kind == FileOperationKind::Rename) followUp_ = FollowUp::Select;
    layoutDirty_ = true;
    scroll_.Invalidate();
    operation_(std::move(request));
}

void FileView::OperationFinished(const FileOperationResult& result) {
    operationPending_ = false;
    const auto& request = result.request;
    if (!current_ || current_->path != request.directory) return;
    if (!result.error.empty()) {
        operationStatus_ = result.error;
        followUp_ = FollowUp::None;
        // Shell 批量操作可能在部分成功后中断；没有监听时需要重新核对目录。
        if (request.names.size() > 1 && !navigating_ && !current_->watching) {
            navigating_ = true;
            open_(current_->path);
        }
        return;
    }
    switch (request.kind) {
    case FileOperationKind::Open: operationStatus_.clear(); return;
    case FileOperationKind::Rename: operationStatus_ = L"已重命名"; break;
    case FileOperationKind::Recycle:
        operationStatus_ = request.names.size() > 1 ?
            L"已将 " + std::to_wstring(request.names.size()) + L" 个项目移到回收站" : L"已移到回收站";
        break;
    case FileOperationKind::NewFolder: operationStatus_ = L"已创建文件夹"; break;
    }
    if (navigating_) return;
    if (!request.names.empty() && !selection_.empty()) {
        std::unordered_set<std::wstring_view> affected(request.names.begin(), request.names.end());
        std::erase_if(selection_, [&](int i) { return affected.contains(visible_[i]->name); });
        if (!std::binary_search(selection_.begin(), selection_.end(), list_->Selected()))
            list_->SetSelected(selection_.empty() ? -1 : selection_.front());
        rangeAnchor_ = list_->Selected();
    }
    selectName_ = request.newName;
    SelectResult();
    if (!current_->watching) {
        navigating_ = true;
        open_(current_->path);
    }
}

void FileView::SelectResult() {
    // 监听快照和操作回执可能以任意顺序到达；用户已切换焦点时不抢回选择。
    if (followUp_ == FollowUp::None || selectName_.empty() || !current_->complete) return;
    const auto found = std::find_if(visible_.begin(), visible_.end(),
        [this](const Row& row) { return row->name == selectName_; });
    if (found == visible_.end()) return;
    SelectRow(static_cast<int>(found - visible_.begin()));
    revealSelection_ = true;
    layoutDirty_ = true;
    if (followUp_ == FollowUp::Edit) BeginRename();
    followUp_ = FollowUp::None;
}

void FileView::SelectRow(int index, int modifiers) {
    const bool toggle = modifiers & shortcut::Ctrl;
    if (index >= 0 && (modifiers & shortcut::Shift) && rangeAnchor_ >= 0) {
        const auto [first, last] = std::minmax(rangeAnchor_, index);
        if (!toggle) selection_.clear();
        auto start = std::lower_bound(selection_.begin(), selection_.end(), first);
        start = selection_.erase(start, std::upper_bound(start, selection_.end(), last));
        const int length = last - first + 1;
        start = selection_.insert(start, length, 0);
        std::iota(start, start + length, first);
    } else {
        if (!toggle || index < 0) selection_.clear();
        if (index >= 0) {
            auto it = std::lower_bound(selection_.begin(), selection_.end(), index);
            if (it != selection_.end() && *it == index) {
                it = selection_.erase(it);
                index = it != selection_.end() ? *it : selection_.empty() ? -1 : selection_.back();
            } else selection_.insert(it, index);
        }
        rangeAnchor_ = index;
    }
    list_->SetSelected(index);
    layoutDirty_ = true;
    scroll_.Invalidate();
}

void FileView::SelectAll() {
    followUp_ = FollowUp::None;
    selection_.resize(visible_.size());
    std::iota(selection_.begin(), selection_.end(), 0);
    rangeAnchor_ = std::max(0, list_->Selected());
    list_->SetSelected(rangeAnchor_);
    layoutDirty_ = true;
    scroll_.Invalidate();
}

std::vector<Row> FileView::SelectedRows() const {
    std::vector<Row> rows;
    rows.reserve(selection_.size());
    for (int index : selection_) rows.push_back(visible_[index]);
    return rows;
}

void FileView::RevealSelection() {
    if (list_->Selected() < 0) return;
    const float y = list_->Selected() * list_->RowHeight();
    const float bottom = y + list_->RowHeight() - scroll_.ViewportHeight();
    scroll_.ScrollTo(std::clamp(scroll_.Offset(), std::min(y, bottom), y));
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
    const auto anchor = VisibleRow(rangeAnchor_);
    const auto previous = SelectedRows();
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
    selection_.clear();
    int focus = -1;
    rangeAnchor_ = -1;
    if (!previous.empty()) {
        // 监听可能更新大小并改变排序；用名称和类型恢复选区，避免把操作套到原行号的新项目上。
        const auto names = RowTypes(previous);
        for (int i = 0; i < static_cast<int>(visible_.size()); ++i) {
            const auto& row = visible_[i];
            const auto it = names.find(row->name);
            if (it == names.end() || it->second != row->directory) continue;
            selection_.push_back(i);
            if (selected && row->name == selected->name) focus = i;
            if (anchor && row->name == anchor->name) rangeAnchor_ = i;
            if (selection_.size() == previous.size()) break;
        }
    }
    if (focus < 0 && !selection_.empty()) focus = selection_.front();
    list_->SetSelected(focus);
    if (rangeAnchor_ < 0) rangeAnchor_ = focus;
    if (selection_.size() != previous.size()) {
        if (focused_ == &rename_) Blur();
        deleteDialog_.Close();
        CancelShellMenu();
    }
}

void FileView::Show(Snapshot snapshot) {
    if (!snapshot) return;
    const bool pathChanged = !current_ || current_->path != snapshot->path;
    if (pathChanged) Visit(snapshot->path);
    historyTarget_ = -1;
    navigating_ = false;
    current_ = std::move(snapshot);
    if (pathChanged && !filter_.Text().empty()) SetFilter({});
    else RebuildRows();
    SelectResult();
}

void FileView::Layout(Renderer& renderer) {
    const Rect client = renderer.ClientRect();
    if (!layoutDirty_ && client.w == bounds_.w && client.h == bounds_.h) return;
    if (client.w != bounds_.w) list_->SetItemCount(list_->ItemCount());
    bounds_ = client;
    layoutDirty_ = false;
    icons_ = renderer.HasFontFamily(L"Segoe Fluent Icons") || renderer.HasFontFamily(L"Segoe MDL2 Assets");
    auto arrange = [&](Control& control, Rect box) {
        control.Style();
        control.Measure({box.w, box.h}, &renderer);
        control.Arrange(box);
    };
    auto button = [&](Button& control, const Action& action, float x, const wchar_t* fallback) {
        control.SetText(icons_ ? L"" : fallback);
        control.SetGlyph(icons_ ? action.glyph : 0);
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
    if (revealSelection_ || focused_ == &rename_) RevealSelection();
    revealSelection_ = false;
    if (focused_ == &rename_) {
        const auto viewport = scroll_.Bounds();
        const float y = viewport.y + list_->Selected() * list_->RowHeight() - scroll_.Offset();
        arrange(rename_, {viewport.x + 34, y + 2, std::max(1.f, viewport.w - 112), 32});
    }
}

bool FileView::IsVisible(const Control* control) const {
    if (control == &address_) return focused_ == &address_;
    if (control == &crumbs_) return focused_ != &address_;
    if (control == &rename_) return focused_ == &rename_;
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
        if (i != list_->Selected() && std::binary_search(selection_.begin(), selection_.end(), i)) {
            draw_.FillRound({viewport.x + 4, y - 10, viewport.w - 8, list_->RowHeight()}, 4, accent.WithAlpha(.10f));
            draw_.FillRound({viewport.x + 5, y - 2, 3, list_->RowHeight() - 16}, 1.5f, accent);
        }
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
    if (IsVisible(&rename_)) rename_.Paint(renderer, draw_, rename_.Style());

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
            write(filter_.Text().empty() ? L"此文件夹为空" : L"没有匹配项", 24, 122);
    }
    if (!selection_.empty()) status += L"    已选择 " + std::to_wstring(selection_.size()) + L" 项";
    if (!operationStatus_.empty()) status += L"    " + operationStatus_;
    draw_.PushClip({0, h - 30, w - (current_ && current_->watching ? 96.f : 8.f), 30});
    write(status, 18, h - 23);
    draw_.PopClip();
    if (current_ && current_->watching) {
        draw_.Circle({w - 82, h - 15}, 3, theme_.ColorOf("surface.accent", Color{}));
        write(L"自动更新", w - 72, h - 23);
    }
    xgui::PopupHost::Instance().Paint(renderer, draw_);
    renderer.Draw(draw_, dirty);
}

Rect FileView::Tick(float seconds) {
    Rect dirty;
    for (auto* control : controls_) {
        const bool animated = control->TickAnimation(seconds);
        if (control->Tick(seconds) || animated) dirty = dirty.Union(control->Bounds().Inflate(3));
    }
    const bool renameAnimated = rename_.TickAnimation(seconds);
    if (rename_.Tick(seconds) || renameAnimated) dirty = dirty.Union(rename_.Bounds().Inflate(3));
    if (contextMenu_.HoverTick(seconds)) dirty = dirty.Union(contextMenu_.Bounds().Inflate(36));
    return dirty;
}

bool FileView::KeyDown(int key, int modifiers) {
    if (contextMenu_.IsOpen()) return contextMenu_.PopupKey(key);
    if (focused_ && focused_->Composing()) return true;
    const bool extend = !focused_ && (key == VK_UP || key == VK_DOWN) && modifiers == shortcut::Shift;
    if ((modifiers && !extend) || key == VK_F5) {
        if (actions_.HandleKey(key | modifiers)) return true;
        if (!focused_ || (modifiers & shortcut::Alt) || key == VK_F5) return false;
    }
    if (focused_) {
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
    followUp_ = FollowUp::None;
    int index = list_->Selected();
    index = std::clamp(index + (key == VK_UP ? -1 : 1), 0, list_->ItemCount() - 1);
    SelectRow(index, modifiers);
    RevealSelection();
    return true;
}

void FileView::Char(wchar_t ch) {
    if (focused_) focused_->OnChar(ch);
}

Control* FileView::Hit(Point p) {
    if (IsVisible(&rename_) && rename_.HitBounds().Contains(p)) return &rename_;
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

void FileView::Press(Point p, bool doubleClick, int modifiers) {
    CancelShellMenu();
    followUp_ = FollowUp::None;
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
    const int previous = list_->Selected();
    pressed_->OnPointerDown(p);
    if (pressed_ == &scroll_) {
        if (scroll_.MaxOffset() > 0 && p.x >= scroll_.Bounds().R() - 12) {
            list_->SetSelected(previous);
            return;
        }
        SelectRow(list_->Selected(), modifiers);
        if (doubleClick && !modifiers) ActionRegistry::Invoke(actions_.Get("file.open"));
    }
}

void FileView::Release(Point p) {
    if (!pressed_) return;
    pressed_->SetStateBit(ControlState::Pressed, false);
    pressed_->OnPointerUp(p);
    if (pressed_ == Hit(p) && pressed_ != &menuBar_) pressed_->OnActivate();
    pressed_ = nullptr;
}

void FileView::Blur() {
    CancelShellMenu();
    followUp_ = FollowUp::None;
    if (!focused_) return;
    if (focused_ == &rename_) {
        operationStatus_.clear();
        layoutDirty_ = true;
    }
    focused_->SetComposition({});
    focused_->SetCaret(focused_->Caret());
    focused_->SetStateBit(ControlState::Focused, false);
    focused_ = nullptr;
}

bool FileView::Wheel(Point p, float steps) {
    if (focused_ == &rename_ || contextMenu_.IsOpen()) return false;
    followUp_ = FollowUp::None;
    return scroll_.Bounds().Contains(p) && scroll_.OnWheel(p, steps);
}

int FileView::Cursor() const {
    return hover_ ? hover_->CursorKind() : 0;
}

}
