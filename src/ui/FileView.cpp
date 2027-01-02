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

#include "ui/FileView.h"
#include "ui/DriveDisplay.h"
#include "main/FileDrag.h"

#include <xgui/packs/Fluent2.h>
#include <xgui/Popup.h>

#ifdef _WIN32
#include <windows.h>
#else
#include "linux/Compat.h"
#include "linux/Platform.h"
#endif

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <iterator>
#include <numeric>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace filedeck {
namespace {

using namespace xgui;

// VirtualList 只管理可见行，命中和悬停由 FileView 按文件处理。
class FileRows final : public VirtualList {
    void OnPointerDown(const Point&) override {}
    void OnPointerMove(const Point&) override {}
};

#ifndef _WIN32
std::wstring LocalJoin(std::wstring_view base, std::wstring_view name) {
    return filedeck::platform::JoinPath(base, name);
}
#else
std::wstring LocalJoin(std::wstring_view base, std::wstring_view name) {
    return (std::filesystem::path(base) / std::filesystem::path(name)).native();
}
#endif

bool IsRemotePath(std::wstring_view path) {
    return path.starts_with(L"sftp://") || IsGitHubPath(path);
}

std::wstring RemoteRoot(std::wstring_view path) {
    const auto scheme = path.find(L"//");
    if (scheme == std::wstring_view::npos) return std::wstring(path);
    const auto slash = path.find(L'/', scheme + 2);
    return std::wstring(slash == std::wstring_view::npos ? std::wstring_view(path) : path.substr(0, slash + 1));
}

std::wstring RemoteJoin(const std::wstring& base, std::wstring_view name) {
    if (base.ends_with(L"/")) return base + std::wstring(name);
    return base + L"/" + std::wstring(name);
}

std::wstring TransferStatus(const FileOperationResult& result) {
    const auto total = result.request.sources.size();
    const std::wstring verb = result.request.kind == FileOperationKind::Move ? L"已移动" : L"已复制";
    if (result.error.empty() && !result.skipped)
        return total > 1 ? verb + L" " + std::to_wstring(total) + L" 个项目" : verb;

    std::wstring status;
    if (result.completed && result.completed < total)
        status = verb + L" " + std::to_wstring(result.completed) + L"/" + std::to_wstring(total) + L" 项，";
    if (result.skipped) {
        status += L"已跳过 " + std::to_wstring(result.skipped) + L" 项";
        if (!result.error.empty()) status += L"，";
    }
    return status + result.error;
}

std::wstring ReadFailure(const Listing& listing) {
    if (!listing.detail.empty()) return listing.detail;
    switch (listing.error) {
    case ERROR_NOT_READY:
    case ERROR_NO_MEDIA_IN_DRIVE: return L"设备未就绪，请检查介质后重试。";
    case ERROR_INVALID_DRIVE:
    case ERROR_DEVICE_NOT_CONNECTED: return L"设备已断开，请重新连接后重试。";
    case ERROR_BAD_NETPATH:
    case ERROR_BAD_NET_NAME:
    case ERROR_NETWORK_UNREACHABLE:
    case ERROR_CONNECTION_UNAVAIL:
    case ERROR_NOT_CONNECTED: return L"网络位置不可用，请检查连接后重试。";
    case ERROR_ACCESS_DENIED: return L"没有访问此位置的权限。";
    case ERROR_PATH_NOT_FOUND: return L"找不到此路径，请检查地址。";
#ifdef _WIN32
    default: return L"无法读取目录，Windows 错误 " + std::to_wstring(listing.error);
#else
    default: return L"无法读取目录，系统错误 " + std::to_wstring(listing.error);
#endif
    }
}

void Bind(Button& button, const Action& action) {
    button.SetText(action.title);
    button.SetVariant("subtle");
    button.SetOnPress([&action] { ActionRegistry::Invoke(action); });
}

void DrawIconPlaceholder(DrawList& dl, bool directory, Rect box, bool dark) {
    const float unit = box.w / 16;
    auto fill = [&](float x, float y, float w, float h, Color color) {
        dl.FillRect({box.x + x * unit, box.y + y * unit, w * unit, h * unit}, color);
    };
    if (directory) {
        const auto back = Color::Hex(0xFFCF8219);
        fill(0, 2, 6, 3, back);
        fill(0, 3.5f, 16, 10.5f, back);
        fill(1, 4.5f, 14, 2, Color::Hex(0xFFFFF3D0));
        fill(0, 5.5f, 16, 8, Color::Hex(0xFFFFC342));
        fill(0, 5.5f, 16, 1, Color::Hex(0xFFFFD878));
        return;
    }
    const auto ink = Color::Hex(dark ? 0xFFB7C6D7 : 0xFF566D83);
    auto line = [&](float x, float y, float x1, float y1) {
        dl.Line({box.x + x * unit, box.y + y * unit}, {box.x + x1 * unit, box.y + y1 * unit},
                std::max(1.f, .55f * unit), ink);
    };
    line(2.5f, 1.5f, 9.5f, 1.5f);
    line(9.5f, 1.5f, 13.5f, 5.5f);
    line(13.5f, 5.5f, 13.5f, 14.5f);
    line(13.5f, 14.5f, 2.5f, 14.5f);
    line(2.5f, 14.5f, 2.5f, 1.5f);
    line(9.5f, 1.5f, 9.5f, 5.5f);
    line(9.5f, 5.5f, 13.5f, 5.5f);
}

void DrawViewModeIcon(DrawList& dl, Rect button, FileView::ViewMode mode, const Color& color) {
    const float x = button.CX() - 8;
    const float y = button.CY() - 8;
    const float weight = 1.35f;
    auto line = [&](float x0, float y0, float x1, float y1, float width = 1.35f) {
        dl.Line({x + x0, y + y0}, {x + x1, y + y1}, width, color);
    };
    auto tile = [&](float tx, float ty, float size, bool filled) {
        const Rect r{x + tx, y + ty, size, size};
        if (filled) dl.FillRound(r, 1.2f, color);
        else dl.StrokeRound(r, 1.1f, weight, color);
    };
    switch (mode) {
    case FileView::ViewMode::Details:
        dl.StrokeRound({x + 1, y + 1, 14, 14}, 2, weight, color);
        line(5.5f, 1.5f, 5.5f, 14.5f);
        line(8.5f, 4.5f, 13, 4.5f);
        line(8.5f, 8, 13, 8);
        line(8.5f, 11.5f, 13, 11.5f);
        break;
    case FileView::ViewMode::List:
        for (const float row : {2.5f, 7.f, 11.5f}) {
            dl.FillRound({x + 1, y + row, 2.5f, 2.5f}, 1, color);
            line(6, row + 1.25f, 15, row + 1.25f);
        }
        break;
    case FileView::ViewMode::MediumIcons:
        for (int row = 0; row < 2; ++row)
            for (int col = 0; col < 2; ++col)
                tile(1.f + col * 7.f, 1.f + row * 7.f, 5.f, false);
        break;
    case FileView::ViewMode::LargeIcons:
        for (int row = 0; row < 2; ++row)
            for (int col = 0; col < 2; ++col)
                tile(1.f + col * 7.f, 1.f + row * 7.f, 5.f, true);
        break;
    }
}

std::wstring TypeLabel(const Entry& entry) {
    if (entry.directory) return L"文件夹";
    const auto dot = entry.name.rfind(L'.');
    if (dot == std::wstring::npos || dot == 0 || dot + 1 >= entry.name.size()) return L"文件";
    std::wstring extension = entry.name.substr(dot + 1);
    if (extension.size() > 10) extension.resize(10);
    for (auto& ch : extension) ch = static_cast<wchar_t>(towupper(ch));
    return extension + L" 文件";
}

uint32_t FileNameLayout(Renderer& renderer, const std::wstring& name, bool preserveExtension,
                        const TextSpec& spec, float width) {
    const auto full = renderer.AddText(name, spec);
    if (renderer.TextBounds(full).w <= width) return full;

    // UI Pro 不绘制内联省略号。短扩展名跟在省略号后，窄栏下也能辨认文件类型。
    std::wstring tail = L"…";
    const auto dot = name.rfind(L'.');
    if (preserveExtension && dot != 0 && dot != std::wstring::npos && dot + 1 < name.size())
        tail.append(name, dot);
    float limit = width - renderer.TextBounds(renderer.AddText(tail, spec)).w;
    if (tail.size() > 1 && limit < spec.size * 3) {
        tail.resize(1);
        limit = width - renderer.TextBounds(renderer.AddText(tail, spec)).w;
    }
    int cut = renderer.TextIndexAt(full, limit);
    if (cut > 0 && renderer.TextCaretX(full, cut) > limit) --cut;
    if (cut > 0 && IS_HIGH_SURROGATE(name[cut - 1])) --cut;
    return renderer.AddText(name.substr(0, cut) + tail, spec, width);
}

std::wstring ModifiedLabel(uint64_t fileTime) {
    if (!fileTime) return {};
    FILETIME value{static_cast<DWORD>(fileTime), static_cast<DWORD>(fileTime >> 32)}, local{};
    SYSTEMTIME time{};
    if (!FileTimeToLocalFileTime(&value, &local) || !FileTimeToSystemTime(&local, &time)) return {};
    wchar_t text[32];
    swprintf_s(text, L"%04u/%02u/%02u %02u:%02u", time.wYear, time.wMonth, time.wDay, time.wHour, time.wMinute);
    return text;
}

struct StateLayout {
    Rect folder, title, detail, action;
};

StateLayout LayoutState(Rect viewport, const Snapshot& current, bool filtered) {
    const bool action = current && current->complete;
    const bool folder = action && !current->error && !filtered && current->rows.empty() && !IsVirtualFolder(current->path);
    const float cx = viewport.CX();
    const float width = std::max(1.f, viewport.w - 16);
    // 终端拉高后先收起插图和说明，最后一行留给标题和操作。
    if (action && viewport.h < 76) {
        const float w = std::min(width, 250.f);
        return {{}, {cx - w / 2, viewport.CY() - 10, std::max(1.f, w - 112), 20}, {},
                {cx + w / 2 - 104, viewport.CY() - 15, 104, 30}};
    }
    const bool detail = viewport.h >= (action ? 110.f : 60.f);
    const float iconH = folder && viewport.h >= 168 ? std::min(64.f, viewport.h - 128) : 0.f;
    const float iconSpace = iconH ? iconH + 14 : 0;
    const float detailSpace = detail ? 24.f : 0.f;
    const float buttonGap = detail ? 16.f : 8.f;
    const float height = iconSpace + 24 + detailSpace + (action ? buttonGap + 32 : 0);
    const float y = viewport.y + std::round((viewport.h - height) * .45f);
    StateLayout state;
    if (iconH) state.folder = {cx - iconH * .625f, y, iconH * 1.25f, iconH};
    state.title = {cx - width / 2, y + iconSpace, width, 24};
    if (detail) state.detail = {state.title.x, state.title.B() + 4, width, 20};
    if (action) state.action = {cx - 64, state.title.B() + detailSpace + buttonGap, 128, 32};
    return state;
}

void DrawEmptyFolder(DrawList& out, Rect box, bool dark) {
    const float u = box.h / 64.f;
    auto panel = [&](float x, float y, float w, float h, float radius, Color color) {
        out.FillRound({box.x + x * u, box.y + y * u, w * u, h * u}, radius * u, color);
    };
    const auto back = Color::Hex(dark ? 0xFFBC7926 : 0xFFD88C23);
    const auto front = Color::Hex(dark ? 0xFFEFB34A : 0xFFFFC451);
    panel(8, 57, 64, 6, 3, Color::Black(dark ? .24f : .07f));
    panel(5, 3, 30, 24, 5, back);
    out.Line({box.x + 30 * u, box.y + 8 * u}, {box.x + 39 * u, box.y + 17 * u}, 10 * u, back);
    panel(5, 12, 70, 44, 5, back);
    panel(9, 17, 62, 24, 3, Color::Hex(dark ? 0xFFFFDA95 : 0xFFFFEDC3));
    panel(2, 23, 76, 37, 6, Color::Hex(dark ? 0xFFFFD57A : 0xFFFFDF8A));
    panel(2, 25, 76, 35, 6, front);
    panel(12, 47, 18, 3, 1.5f, Color::White(.72f));
}

struct ColumnWidths {
    float name, type, time, size;
};

constexpr float kColumnPad = 12.f;
constexpr float kDetailsRight = 36.f; // 始终给滚动条留位，筛选前后数值不横跳。
constexpr float kViewportLeft = 6.f;
constexpr float kCheckLeft = 16.f;
constexpr float kCheckSize = 16.f;
constexpr float kCheckHitPad = 4.f;
constexpr float kIconLeft = kCheckLeft + kCheckSize + 8.f;
constexpr float kNameLeft = kIconLeft + 24.f;
constexpr float kDriveNameLeft = kIconLeft + 44.f;
constexpr float kWideDrive = 460.f;

float DetailFontSize(int fontSize) {
    return static_cast<float>(std::max(kUiFontSize, fontSize - 2));
}

ColumnWidths ColumnsFor(float width, bool computer, float detailSize) {
    if (computer && width >= kWideDrive) {
        const float size = std::round((width - kDriveNameLeft - kDetailsRight) * .52f) + kColumnPad + kDetailsRight;
        return {width - size, 0, 0, size};
    }
    // 先保证日期、大小和短扩展名能完整显示，再把增量按 38:28:22:12 分给四列。
    const float scale = detailSize / 12.f;
    const float extra = std::max(0.f, width - 520.f * scale);
    const float size = width >= 260 * scale ? std::round(104.f * scale + extra * .12f) : 0.f;
    const float time = !computer && width >= 410 * scale ? std::round(140.f * scale + extra * .22f) : 0.f;
    const float type = width >= 520 * scale ? std::round(88.f * scale + extra * .28f) : 0.f;
    return {width - type - time - size, type, time, size};
}

std::wstring PanelTitle(std::string_view id) {
    if (id == "panel.toolbox") return L"工具箱";
    if (id == "panel.remote") return L"远程文件";
    if (id == "panel.github") return L"GitHub";
    if (id == "panel.git") return L"Git 更改";
    if (id == "panel.git.commits") return L"Git 提交";
    if (id == "panel.tabs") return L"标签";
    if (id == "panel.quick") return L"快速访问";
    if (id == "panel.favorites") return L"收藏夹";
    if (id == "panel.pc") return L"此电脑";
    if (id == "panel.network") return L"网络位置";
    if (id == "panel.terminal") return L"终端";
    return {};
}

bool ContainsInsensitive(std::wstring_view text, std::wstring_view query) {
    if (query.empty()) return true;
    if (query.size() > text.size()) return false;
    return FindStringOrdinal(FIND_FROMSTART, text.data(), static_cast<int>(text.size()),
                             query.data(), static_cast<int>(query.size()), TRUE) >= 0;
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

std::wstring RecyclePrompt(const std::vector<Row>& rows) {
    if (rows.size() == 1) return L"确定要将“" + rows.front()->name + L"”移到回收站吗？";
    std::wstring text = L"确定要将选中的 " + std::to_wstring(rows.size()) + L" 个项目移到回收站吗？";
    const size_t shown = std::min<size_t>(3, rows.size());
    for (size_t i = 0; i < shown; ++i) {
        const auto& name = rows[i]->name;
        text += L"\n";
        if (name.size() <= 22) {
            text += name;
        } else {
            // 多选预览限制篇幅，保留后缀，避免在 UTF-16 代理对中间截断。
            const size_t head = IS_HIGH_SURROGATE(name[11]) ? 11 : 12;
            const size_t tail = name.size() - 9;
            text += name.substr(0, head) + L"…" + name.substr(tail + IS_LOW_SURROGATE(name[tail]));
        }
    }
    if (shown < rows.size()) text += L"\n另有 " + std::to_wstring(rows.size() - shown) + L" 项";
    return text;
}

}

FileView::FileView(std::function<void(std::wstring)> open, std::function<void()> close,
                   std::function<void(FileOperationRequest)> operation, ShellIcons* icons,
                   std::shared_ptr<FileIconCache> cache)
    : open_(std::move(open)), close_(std::move(close)), operation_(std::move(operation)), shellIcons_(icons),
      iconCache_(cache ? std::move(cache) : std::make_shared<FileIconCache>()), actions_({
        {"folder.back", L"后退", 0xE72B, shortcut::Alt | VK_LEFT,
            [this] { return historyIndex_ > 0; },
            [this] { Navigate(history_[historyIndex_ - 1], historyIndex_ - 1); }},
        {"folder.forward", L"前进", 0xE72A, shortcut::Alt | VK_RIGHT,
            [this] { return historyIndex_ + 1 < static_cast<int>(history_.size()); },
            [this] { Navigate(history_[historyIndex_ + 1], historyIndex_ + 1); }},
        {"folder.up", L"上一级", 0xE74A, VK_BACK,
            [this] { return paths_.size() > 1 && paths_[paths_.size() - 2] != paths_.back(); },
            [this] { Navigate(paths_[paths_.size() - 2]); }},
        {"folder.refresh", L"刷新", 0xE72C, VK_F5,
            [this] { return current_ != nullptr; }, [this] { Navigate(current_->path); }},
        {"folder.retry", L"重试读取", 0xE72C, -1,
            [this] { return current_ && current_->complete && current_->error; },
            [this] { Navigate(current_->path); }},
        {"file.open", L"打开", 0xE8E5, VK_RETURN,
            [this] { return !AtRecycleBin() && selection_.size() == 1 && (Selected()->directory || CanOperate() || AtRemote()); },
            [this] {
                const auto row = Selected();
                const bool remote = AtRemote();
                if (AtComputer()) {
                    Navigate(row->name);
                } else if (AtGitHub()) {
                    if (row->attributes & FILE_ATTRIBUTE_REPARSE_POINT) {
                        operationStatus_ = L"暂不支持符号链接或子模块";
                        layoutDirty_ = true;
                    } else {
                        Navigate(GitHubJoin(current_->path, row->name));
                    }
                } else if (row->directory) {
                    Navigate(remote ? RemoteJoin(current_->path, row->name)
                                    : LocalJoin(current_->path, row->name));
                } else if (remote) {
                    operationStatus_ = L"远程文件首版仅支持浏览";
                    layoutDirty_ = true;
                } else {
                    StartOperation({FileOperationKind::Open, current_->path, {row->name}, {}}, L"正在打开…");
                }
            }},
        {"file.copy", L"复制", 0xE8C8, shortcut::Ctrl | 'C',
            [this] { return CanOperate() && !focused_ && !selection_.empty(); }, [this] { CopySelection(false); }},
        {"file.cut", L"剪切", 0xE8C6, shortcut::Ctrl | 'X',
            [this] { return CanOperate() && !focused_ && !selection_.empty(); }, [this] { CopySelection(true); }},
        {"file.paste", L"粘贴", 0xE77F, shortcut::Ctrl | 'V',
            [this] { return CanOperate() && !focused_ && clipboardHooks_.has && clipboardHooks_.has(); },
            [this] { PasteClipboard(); }},
        {"file.undo", L"撤销系统文件操作…", 0xE7A7, shortcut::Ctrl | 'Z',
            [this] { return CanOperate() && !focused_ && !undoDialog_.IsOpen(); },
            [this] { StartOperation({FileOperationKind::QueryUndo, current_->path}, L"正在查询系统撤销记录…"); }},
        {"file.rename", L"重命名", 0xE70F, VK_F2,
            [this] { return selection_.size() == 1 && CanOperate(); }, [this] { BeginRename(); }},
        {"folder.tags", L"编辑标签…", 0xE8EC, -1,
            [this] {
                return editTags_ && current_ && current_->complete && !current_->error && !navigating_ &&
                       !IsVirtualFolder(current_->path) && !AtRemote() && selection_.size() == 1 && VisibleRow(selection_.front())->directory;
            },
            [this] { editTags_(SelectedPaths().front()); }},
        {"file.delete", L"删除", 0xE74D, VK_DELETE,
            [this] { return !selection_.empty() && CanOperate(); }, [this] { ConfirmDelete(); }, true},
        {"recycle.open", L"打开回收站", 0xE74D, -1,
            [this] { return !!open_; }, [this] { Navigate(kRecycleBinPath); }},
        {"recycle.restore", L"还原", 0xE7A7, VK_RETURN,
            [this] { return CanChangeRecycled(); }, [this] { ConfirmRecycleAction(true); }},
        {"recycle.purge", L"彻底删除", 0xE74D, VK_DELETE,
            [this] { return CanChangeRecycled(); }, [this] { ConfirmRecycleAction(false); }, true},
        {"recycle.empty", L"清空回收站", 0xE74D, -1,
            [this] { return CanEmptyRecycleBin(); }, [this] { ConfirmEmptyRecycleBin(); }, true},
        {"file.selectAll", L"全选", 0xE8B3, shortcut::Ctrl | 'A',
            [this] { return !focused_ && !Rows().empty(); }, [this] { SelectAll(); }},
        {"folder.new", L"新建文件夹", 0xE710, shortcut::Ctrl | shortcut::Shift | 'N',
            [this] { return CanOperate() && focused_ != &rename_; },
            [this] {
                Blur();
                SetFilter({});
                StartOperation({FileOperationKind::NewFolder, current_->path, {}, {}}, L"正在创建文件夹…");
            }},
        {"folder.address", L"编辑地址", 0xE70F, shortcut::Ctrl | 'L',
            [this] { return current_ != nullptr; }, [this] { EditAddress(); }},
        {"github.open", L"打开 GitHub 仓库", 0xE8B5, -1,
            [this] { return !!githubOpen_; }, [this] { githubOpen_(); }},
        {"github.clone", L"克隆 GitHub 仓库", 0xE896, -1,
            [this] { return !!githubClone_; }, [this] { githubClone_(); }},
        {"folder.filter", L"筛选当前文件夹", 0xE71C, shortcut::Ctrl | 'F',
            [this] { return !Previewing(); }, [this] { FocusInput(filter_, true); }},
        {"folder.clearFilter", L"清除筛选", 0xE10C, -1,
            [this] { return current_ && !filter_.Text().empty(); },
            [this] {
                SetFilter({});
                Blur();
            }},
        {"favorite.add", L"添加到收藏夹", 0xE734, -1,
            [this] { return static_cast<bool>(favoriteAdd_) && current_ && !IsVirtualFolder(current_->path) && !AtGitHub(); },
            [this] {
                if (favoriteAdd_)
                    operationStatus_ = favoriteAdd_() ? L"已添加到收藏夹" : L"已在收藏夹中";
                layoutDirty_ = true;
            }},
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
            [] { return true; }, [this] { if (changeTheme_) changeTheme_(!dark_); else SetDark(!dark_); }},
        {"app.settings", L"设置", 0xE713, shortcut::Ctrl | VK_OEM_COMMA,
            [] { return true; }, [this] { if (settingsOpen_) settingsOpen_(); }},
        {"app.about", L"关于 FileDeck", 0xE946, -1,
            [this] { return !!aboutOpen_; }, [this] { aboutOpen_(); }},
        {"sort.name", L"名称", 0, -1,
            [this] { return current_ && !Previewing(); }, [this] { SetSort(SortColumn::Name); }},
        {"sort.size", L"大小", 0, -1,
            [this] { return current_ && !Previewing(); }, [this] { SetSort(SortColumn::Size); }},
        {"sort.time", L"修改时间", 0, -1,
            [this] { return current_ && !AtComputer() && !AtGitHub(); }, [this] { SetSort(SortColumn::Modified); }},
        {"sort.type", L"类型", 0, -1,
            [this] { return current_ && !Previewing(); }, [this] { SetSort(SortColumn::Type); }},
        {"view.details", L"详细信息", 0, -1,
            [] { return true; }, [this] { SetViewMode(ViewMode::Details); }},
        {"view.list", L"列表", 0, -1,
            [] { return true; }, [this] { SetViewMode(ViewMode::List); }},
        {"view.medium", L"中图标", 0, -1,
            [] { return true; }, [this] { SetViewMode(ViewMode::MediumIcons); }},
        {"view.large", L"大图标", 0, -1,
            [] { return true; }, [this] { SetViewMode(ViewMode::LargeIcons); }},
        {"view.split", L"双栏视图", 0xE89F, shortcut::Ctrl | shortcut::Shift | 'D',
            [this] { return !!panes_.toggle; }, [this] { panes_.toggle(); }},
        {"pane.focus", L"切换到另一栏", 0, VK_F6,
            [this] { return panes_.other && panes_.other(); }, [this] { panes_.focusOther(); }},
        {"pane.copy", L"复制到另一栏", 0xE8C8, shortcut::Ctrl | shortcut::Shift | 'C',
            [this] { return CanTransferToOther(); }, [this] { TransferToOther(false); }},
        {"pane.move", L"移动到另一栏", 0xE8DE, shortcut::Ctrl | shortcut::Shift | 'M',
            [this] { return CanOperate() && CanTransferToOther(); }, [this] { TransferToOther(true); }}
    }), contextMenu_([this](ShellRequest::Kind kind, UINT id) { MenuCommand(kind, id); }) {
    for (auto* control : controls_) control->AttachTheme(&theme_);
    contextMenu_.AttachTheme(&theme_);
    rename_.AttachTheme(&theme_);
    Bind(back_, actions_.Get("folder.back"));
    Bind(forward_, actions_.Get("folder.forward"));
    Bind(up_, actions_.Get("folder.up"));
    Bind(refresh_, actions_.Get("folder.refresh"));
    Bind(retry_, actions_.Get("folder.retry"));
    Bind(clearFilter_, actions_.Get("folder.clearFilter"));
    emptyAction_.SetOnPress([this] { ActionRegistry::Invoke(EmptyAction()); });
    checkAll_.SetOnChange([this](bool all) {
        if (all) ActionRegistry::Invoke(actions_.Get("file.selectAll"));
        else SelectRow(-1);
    });
    checkAll_.SetStateBit(ControlState::Disabled, true);
    // 行内复选框在可见项间复用一个绘制原型，每个可见行单独记录勾选进度。
    rowCheck_.AttachTheme(&theme_);
    Bind(sortName_, actions_.Get("sort.name"));
    Bind(sortType_, actions_.Get("sort.type"));
    Bind(sortTime_, actions_.Get("sort.time"));
    Bind(sortSize_, actions_.Get("sort.size"));
    for (auto* header : {&sortName_, &sortType_, &sortTime_, &sortSize_}) header->SetVariant("transparent");
    Bind(viewDetails_, actions_.Get("view.details"));
    Bind(viewList_, actions_.Get("view.list"));
    Bind(viewMedium_, actions_.Get("view.medium"));
    Bind(viewLarge_, actions_.Get("view.large"));
    for (auto* button : {&viewDetails_, &viewList_, &viewMedium_, &viewLarge_}) {
        button->SetText(L"");
        button->SetGlyph(0);
        button->SetVariant("transparent");
    }
    retry_.SetText(L"重试");
    clearFilter_.SetText(L"清除筛选");
    for (auto* button : {&retry_, &clearFilter_}) button->SetVariant("secondary");
    AddMenu("menu.file", {"folder.address", "github.open", "github.clone", "folder.refresh", "folder.up", "", "file.open",
                          "file.copy", "file.cut", "file.paste", "file.undo", "", "folder.new", "file.rename", "file.delete",
                          "recycle.open", "recycle.empty", "", "pane.copy", "pane.move", "", "favorite.add", "app.close"});
    AddMenu("menu.view", {"view.details", "view.list", "view.medium", "view.large", "",
                          "view.split", "pane.focus", "", "folder.filter", "sort.name", "sort.type", "sort.time", "sort.size", "", "view.dark",
                           "", "panel.toolbox", "panel.remote", "panel.github", "panel.git", "panel.git.commits", "panel.tabs", "panel.quick",
                           "panel.favorites", "panel.pc", "panel.network", "panel.terminal", "", "panel.restore"});
    AddMenu("menu.tools", {"folder.refresh", "folder.address", "folder.filter", "", "file.selectAll",
                           "file.copy", "file.cut", "file.paste", "file.rename", "file.delete", "", "app.settings", "app.about"});
    AddMenu("menu.window", {"app.close"});
    crumbs_.SetOnItemClick([this](int i) { Navigate(paths_.at(i)); });
    crumbOverflow_.SetVariant("transparent");
    crumbOverflow_.SetOnPress([this] { ShowHiddenCrumbs(); });
    address_.SetPlaceholder(L"输入文件夹路径");
    address_.SetOnSubmit([this](const std::wstring&) { SubmitAddress(); });
    filter_.SetPlaceholder(actions_.Get("folder.filter").title);
    filter_.SetOnSubmit([this](const std::wstring&) { Blur(); });
    rename_.SetOnSubmit([this](const std::wstring&) { SubmitRename(); });
    deleteDialog_.AttachTheme(&theme_);
    deleteDialog_.SetCloseText(L"取消");
    deleteDialog_.SetOnClosed([this] { deleteDialog_.SetOnPrimary({}); });
    undoDialog_.AttachTheme(&theme_);
    undoDialog_.SetTitle(L"撤销系统文件操作？");
    undoDialog_.SetPrimaryText(L"撤销");
    undoDialog_.SetOnClose([this] {
        operationStatus_ = L"已取消撤销";
        layoutDirty_ = true;
    });
    undoDialog_.SetOnClosed([this] { undoDialog_.SetOnPrimary({}); });
    filter_.SetOnChange([this](const std::wstring&) {
        scroll_.ScrollTo(0);
        RebuildRows();
    });

    list_ = new FileRows;
    scroll_.SetContent(list_);
    scroll_.SetOnScroll([this] { rowHover_.Finish(); });
    list_->SetRowHeight(36);
    SetDark(false);
}

void FileView::AddMenu(std::string_view id, std::vector<std::string_view> commands) {
    menuBar_.AddItem(actions_.Get(id).title, [this, commands = std::move(commands)](Menu& menu) {
        FillMenu(menu, commands);
    });
}

const Action* FileView::MenuAction(std::string_view id) const {
    if (AtRecycleBin()) {
        if (id == "file.rename") id = "recycle.restore";
        if (id == "file.delete") id = "recycle.purge";
        if (id == "file.open" || id == "file.copy" || id == "file.cut" || id == "file.paste" ||
            id == "file.undo" || id == "folder.new" || id == "folder.tags" || id == "favorite.add" ||
            id == "pane.copy" || id == "pane.move") return nullptr;
    } else if (id == "recycle.restore" || id == "recycle.purge" || id == "recycle.empty") {
        return nullptr;
    }
    return &Command(id);
}

void FileView::FillMenu(Menu& menu, const std::vector<std::string_view>& commands) {
    if (!animations_) menu.SetTiming(0, 0);
    menu.SetCheckGlyph(icons_ ? 0xE73E : 0);
    std::vector<std::function<void()>> items;
    for (auto command : commands) {
        if (command.empty()) {
            if (items.empty() || !items.back()) continue;
            menu.AddSeparator();
            items.emplace_back();
            continue;
        }
        if (command.starts_with("panel.")) {
            if (command == "panel.restore") {
                menu.AddItem(L"恢复所有面板");
                items.push_back([this] { if (panelRestore_) panelRestore_(); });
                continue;
            }
            menu.AddToggle(PanelTitle(command), panelVisible_ && panelVisible_(command));
            items.push_back([this, command = std::string(command)] { if (panelToggle_) panelToggle_(command); });
            continue;
        }
        const auto* shown = MenuAction(command);
        if (!shown) continue;
        const auto& action = *shown;
        command = action.id;
        items.push_back([&action] { ActionRegistry::Invoke(action); });
        std::wstring title = action.title;
        if (command.starts_with("sort.")) title = L"按" + title + L"排序";
        const bool checked = command == "view.dark" ? dark_ :
            (command == "view.split" && panes_.other && panes_.other()) ||
            (command == "view.details" && viewMode_ == ViewMode::Details) ||
            (command == "view.list" && viewMode_ == ViewMode::List) ||
            (command == "view.medium" && viewMode_ == ViewMode::MediumIcons) ||
            (command == "view.large" && viewMode_ == ViewMode::LargeIcons);
        if (checked && !icons_) title += L" (当前)";
        const auto index = command.starts_with("view.") ? menu.AddToggle(title, checked) :
            menu.AddItem(title, ShortcutLabel(action.key), icons_ ? action.glyph : 0);
        menu.SetEnabledItem(index, action.enabled());
        if (action.danger) menu.SetDanger(index, true);
    }
    menu.SetOnPick([items = std::move(items)](size_t i) {
        if (i < items.size() && items[i]) items[i]();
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
        const int index = ItemAt(anchor);
        if (!std::binary_search(selection_.begin(), selection_.end(), index)) SelectRow(index);
    } else if (Selected()) {
        RevealSelection();
        const auto box = ItemBounds(focusIndex_);
        anchor = {box.x + 24, box.B()};
    }

    std::vector<const Action*> commands;
    if (AtRecycleBin()) {
        if (!selection_.empty()) {
            commands.push_back(&actions_.Get("recycle.restore"));
            commands.push_back(&actions_.Get("recycle.purge"));
        }
        commands.push_back(&actions_.Get("recycle.empty"));
        commands.push_back(&actions_.Get("folder.refresh"));
    } else if (AtComputer()) {
        if (selection_.size() == 1) commands.push_back(&actions_.Get("file.open"));
        commands.push_back(&actions_.Get("folder.refresh"));
    } else if (AtGitHub()) {
        if (selection_.size() == 1) commands.push_back(&actions_.Get("file.open"));
        if (ActionEnabled("github.clone")) commands.push_back(&actions_.Get("github.clone"));
        if (CanTransferToOther()) commands.push_back(&actions_.Get("pane.copy"));
        if (Previewing()) commands.push_back(&actions_.Get("folder.up"));
        commands.push_back(&actions_.Get("folder.refresh"));
    } else if (selection_.empty()) {
        commands = {&actions_.Get("folder.new"), &actions_.Get("folder.refresh"), &actions_.Get("favorite.add")};
        if (!AtRemote()) {
            commands.push_back(&actions_.Get("file.paste"));
            commands.push_back(&actions_.Get("file.undo"));
        }
    } else {
        if (selection_.size() == 1) commands = {&actions_.Get("file.open"), &actions_.Get("file.rename")};
        if (ActionEnabled("folder.tags")) commands.push_back(&actions_.Get("folder.tags"));
        if (panes_.other && panes_.other() && !AtRemote()) {
            commands.push_back(&actions_.Get("pane.copy"));
            commands.push_back(&actions_.Get("pane.move"));
        }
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
    openingRecycleBin_ = path == kRecycleBinPath;
    openingGitHub_ = IsGitHubPath(path);
    layoutDirty_ = true;
    followUp_ = FollowUp::None;
    historyTarget_ = historyTarget;
    open_(std::move(path));
}

void FileView::ShowHiddenCrumbs() {
    if (!crumbs_.Folded() || paths_.empty() || (crumbMenu_ && crumbMenu_->IsOpen())) return;
    auto menu = std::make_unique<Menu>();
    menu->AttachTheme(&theme_);
    menu->SetOwner(&crumbOverflow_);
    menu->SetAnchor(crumbOverflow_.ScreenBounds());
    menu->SetPlacement(1);
    menu->SetGap(4);
    if (!animations_) menu->SetTiming(0, 0);
    std::vector<size_t> hidden;
    size_t visible = 0;
    for (size_t i = 0; i < paths_.size(); ++i) {
        if (crumbs_.VisibleIndexAt(visible) == static_cast<int>(i)) {
            ++visible;
            continue;
        }
        hidden.push_back(i);
    }
    // 末项本身超宽时控件也会折叠，菜单仍可查看完整名称。
    if (hidden.empty()) hidden.push_back(paths_.size() - 1);
    for (auto i : hidden) menu->AddItem(crumbs_.Items()[i], icons_ ? 0xE8B7 : 0);
    menu->SetOnPick([this, hidden = std::move(hidden)](size_t i) {
        if (i < hidden.size() && hidden[i] < paths_.size()) Navigate(paths_[hidden[i]]);
    });
    crumbMenu_ = std::move(menu);
    ClearTooltip();
    crumbMenu_->Open();
}

void FileView::Visit(const std::wstring& path) {
    if (crumbMenu_) crumbMenu_->Close();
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
    const bool bin = path == kRecycleBinPath;
    actions_.SetTitle("sort.type", bin ? L"原位置" : L"类型");
    actions_.SetTitle("sort.time", bin ? L"删除时间" : L"修改时间");
    filter_.SetPlaceholder(bin ? L"筛选名称或原位置" : actions_.Get("folder.filter").title);
    if (IsVirtualFolder(path)) {
        paths_.push_back(path);
        labels.emplace_back(bin ? L"回收站" : L"此电脑");
    } else if (IsGitHubPath(path)) {
        GitHubLocation location;
        ParseGitHubPath(path, location);
        const auto root = MakeGitHubPath(location.owner, location.repo, location.ref);
        labels.emplace_back(L"GitHub");
        paths_.push_back(root);
        labels.push_back(location.owner + L"/" + location.repo);
        paths_.push_back(root);
        if (!location.ref.empty()) {
            labels.push_back(location.ref.size() > 8 ? location.ref.substr(0, 8) : location.ref);
            paths_.push_back(root);
        }
        std::wstring at = root;
        for (const auto& part : GitHubPathParts(path)) {
            at = GitHubJoin(at, part);
            labels.push_back(part);
            paths_.push_back(at);
        }
    } else if (IsRemotePath(path)) {
        const std::wstring root = RemoteRoot(path);
        labels.push_back(L"SFTP");
        paths_.push_back(root);
        std::wstring at = root;
        size_t pos = root.size();
        while (pos < path.size()) {
            const auto next = path.find(L'/', pos);
            const std::wstring part = path.substr(pos, next == std::wstring::npos ? std::wstring::npos : next - pos);
            if (!part.empty() && part != L".") {
                at += part;
                labels.push_back(part);
                paths_.push_back(at);
                if (next != std::wstring::npos) at.push_back(L'/');
            }
            if (next == std::wstring::npos) break;
            pos = next + 1;
        }
    } else {
#ifdef _WIN32
        const std::filesystem::path location(path);
        auto at = location.root_path();
        const auto parts = location.relative_path();
        auto part = parts.begin();
        if (location.has_root_directory() && location.root_name().native().ends_with(L":")) {
            paths_.emplace_back(kComputerPath);
            labels.emplace_back(L"此电脑");
        }
        // UNC 地址从共享根开始，避免把服务器名当作可枚举的目录。
        if (at.native().starts_with(L"\\\\") && part != parts.end()) at /= *part++;
        labels.push_back(at.native());
        paths_.push_back(at.native());
        for (; part != parts.end(); ++part) {
            if (part->empty()) continue;
            at /= *part;
            labels.push_back(part->native());
            paths_.push_back(at.native());
        }
#else
        std::wstring at;
        size_t pos = 0;
        if (!path.empty() && path.front() == L'/') {
            paths_.emplace_back(kComputerPath);
            labels.emplace_back(L"此电脑");
            at = L"/";
            labels.push_back(L"/");
            paths_.push_back(L"/");
            pos = 1;
        }
        while (pos < path.size()) {
            const auto next = path.find(L'/', pos);
            const std::wstring part = path.substr(pos, next == std::wstring::npos ? std::wstring::npos : next - pos);
            if (!part.empty()) {
                at += L"/" + part;
                labels.push_back(part);
                paths_.push_back(at);
            }
            if (next == std::wstring::npos) break;
            pos = next + 1;
        }
        if (labels.empty()) {
            labels.push_back(L"/");
            paths_.push_back(L"/");
        }
#endif
    }
    crumbs_.SetItems(std::move(labels));
    SelectRow(-1);
    scroll_.ScrollTo(0);
    if (focused_ != &filter_) Blur();
    deleteDialog_.Close();
    undoDialog_.Close();
    CancelShellMenu();
    followUp_ = FollowUp::None;
    githubTicket_ = 0;
    emptiedCount_.reset();
    operationStatus_.clear();
}

void FileView::ColumnHeader::Paint(Renderer& renderer, DrawList& draw, const StyleSnapshot& style) {
    const auto box = Bounds();
    if (box.Empty() || content.Empty()) return;
    if (!Disabled()) {
        const auto hover = bgHover_.Mix(bgPressed_, PressT());
        draw.FillRect(box, hover.WithAlpha(hover.a * std::max(HoverT(), PressT())));
        if (HasState(ControlState::Focused) && FocusVisible())
            draw.StrokeRound(box.Inflate(-2.f), 3.f, 1.f, focusRing_);
    }
    const auto accent = style.ColorOf("surface.accent", fg_);
    const auto ink = Disabled() ? fgDisabled_ : sorted ? accent :
                     style.ColorOf("text.secondary", fg_).Mix(fg_, HoverT());
    TextSpec label;
    label.family = spec_.family;
    SetUiFont(label, fontSize, renderer);
    label.lineHeight = fontSize + 6.f;
    const auto id = renderer.AddText(text_, label);
    const float width = renderer.TextBounds(id).w;
    const float x = numeric ? content.R() - width : content.x;
    const float cy = box.CY();
    draw.PushClip(box);
    draw.Text(id, {x, cy - label.lineHeight * .5f, width, label.lineHeight}, ink);
    if (sorted) {
        const float cx = numeric ? x - 11.f : x + width + 11.f;
        const float dy = descending ? 2.f : -2.f;
        draw.Line({cx - 4.f, cy - dy}, {cx, cy + dy}, 1.5f, ink);
        draw.Line({cx, cy + dy}, {cx + 4.f, cy - dy}, 1.5f, ink);
    }
    draw.PopClip();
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
    MotionInput::Paint(renderer, draw, style);
    caretRect_.x -= offset_;
}

void FileView::ToolbarInput::OnPointerMove(const Point& point) {
    scrollX_ = -offset_;
    Input::OnPointerMove(point);
    scrollX_ = -offset_;
}

void FileView::FocusInput(Input& input, bool selectAll) {
    if (focused_ != &input) Blur();
    ClearKeyboardFocus();
    focused_ = &input;
    keyboardFocus_ = &input;
    layoutDirty_ = true;
    input.SetStateBit(ControlState::Focused, true);
    if (selectAll) {
        input.SetCaret(static_cast<int>(input.Text().size()));
        input.SetCaret(0, true);
    }
    input.Invalidate();
}

void FileView::ClearKeyboardFocus() {
    if (keyboardFocus_) keyboardFocus_->SetStateBit(ControlState::Focused, false);
    keyboardFocus_ = nullptr;
}

void FileView::FocusNextControl(bool reverse) {
    std::array<Control*, 20> candidates{
        &menuBar_, &back_, &forward_, &up_, &refresh_, &crumbOverflow_, &address_, &filter_,
        &retry_, &clearFilter_, &emptyAction_,
        &checkAll_, &sortName_, &sortType_, &sortTime_, &sortSize_,
        &viewDetails_, &viewList_, &viewMedium_, &viewLarge_};
    int current = -1;
    for (int i = 0; i < static_cast<int>(candidates.size()); ++i)
        if (candidates[i] == keyboardFocus_) { current = i; break; }
    for (size_t step = 1; step <= candidates.size(); ++step) {
        const int offset = reverse ? -static_cast<int>(step) : static_cast<int>(step);
        const int index = (current + offset + static_cast<int>(candidates.size()) * 2) %
                          static_cast<int>(candidates.size());
        Control* target = candidates[index];
        if (!IsVisible(target) || !target->AcceptsPointer()) continue;
        if (target == &address_ || target == &filter_) {
            FocusInput(*static_cast<Input*>(target), false);
        } else {
            Blur();
            keyboardFocus_ = target;
            target->SetStateBit(ControlState::Focused, true);
            UpdateTooltip(target);
        }
        layoutDirty_ = true;
        return;
    }
}

void FileView::UpdateTooltip(Control* target) {
    if (!target) {
        ClearTooltip();
        return;
    }

    std::wstring text;
    Rect anchor = target->Bounds();
    if (target == &scroll_ && AtRecycleBin() && !marquee_) {
        const auto index = ItemAt(pointer_);
        if (const auto row = VisibleRow(index)) {
            text = row->name + L"\n原位置：" + current_->RecycleData(*row).folder +
                   L"\n删除时间：" + ModifiedLabel(row->modified);
            anchor = ItemBounds(index).Intersect(scroll_.Bounds());
        }
    }
    if (target == &back_) text = actions_.Get("folder.back").title;
    else if (target == &forward_) text = actions_.Get("folder.forward").title;
    else if (target == &up_) text = actions_.Get("folder.up").title;
    else if (target == &refresh_) text = actions_.Get("folder.refresh").title;
    else if (target == &crumbOverflow_) text = L"显示折叠的路径";
    else if (target == &retry_) text = actions_.Get("folder.retry").title;
    else if (target == &clearFilter_) text = actions_.Get("folder.clearFilter").title;
    else if (target == &emptyAction_) {
        const auto& action = EmptyAction();
        text = std::wstring(action.title) + L"　" + ShortcutLabel(action.key);
    } else if (target == &checkAll_) {
        const auto& action = actions_.Get("file.selectAll");
        text = checkAll_.Checked() ? L"取消全选" : std::wstring(action.title) + L"　" + ShortcutLabel(action.key);
    } else if (target == &sortName_) text = L"按名称排序";
    else if (target == &sortType_) text = AtRecycleBin() ? L"按原位置排序" : L"按类型排序";
    else if (target == &sortTime_) text = AtRecycleBin() ? L"按删除时间排序" : L"按修改时间排序";
    else if (target == &sortSize_) text = AtComputer() ? L"按总容量排序" : L"按大小排序";
    else if (target == &viewDetails_) text = actions_.Get("view.details").title;
    else if (target == &viewList_) text = actions_.Get("view.list").title;
    else if (target == &viewMedium_) text = actions_.Get("view.medium").title;
    else if (target == &viewLarge_) text = actions_.Get("view.large").title;
    else if (target == &address_) text = L"编辑地址　" + ShortcutLabel(actions_.Get("folder.address").key);
    else if (target == &filter_) text = (AtRecycleBin() ? L"筛选名称或原位置　" : L"筛选当前文件夹　") +
                                         ShortcutLabel(actions_.Get("folder.filter").key);
    else if (target == &menuBar_) text = L"菜单";
    if (text.empty()) {
        ClearTooltip();
        return;
    }
    if (target == &back_) text += L"　" + ShortcutLabel(actions_.Get("folder.back").key);
    else if (target == &forward_) text += L"　" + ShortcutLabel(actions_.Get("folder.forward").key);
    else if (target == &up_) text += L"　" + ShortcutLabel(actions_.Get("folder.up").key);
    else if (target == &refresh_) text += L"　" + ShortcutLabel(actions_.Get("folder.refresh").key);

    const std::wstring key = std::to_wstring(reinterpret_cast<uintptr_t>(target)) + L"|" + text;
    if (key != tooltipKey_) {
        tooltipKey_ = key;
        tooltipText_ = std::move(text);
        tooltipWait_ = 0.f;
        tooltipVisible_ = false;
        layoutDirty_ = true;
    }
    tooltipAnchor_ = anchor;
}

void FileView::ClearTooltip() {
    const bool changed = !tooltipKey_.empty() || tooltipVisible_;
    tooltipKey_.clear();
    tooltipText_.clear();
    tooltipAnchor_ = {};
    tooltipRect_ = {};
    tooltipWait_ = 0.f;
    tooltipVisible_ = false;
    if (changed) layoutDirty_ = true;
}

void FileView::PaintTooltip(Renderer& renderer, DrawList& out) {
    if (!tooltipVisible_ || tooltipText_.empty() || tooltipAnchor_.Empty() || bounds_.Empty()) return;
    auto spec = UiText(theme_, renderer);
    spec.lineHeight = 16;
    spec.wrap = true;
    const float maxTextW = std::min(320.f, std::max(80.f, bounds_.w - 24.f));
    const auto handle = renderer.AddText(tooltipText_, spec, maxTextW);
    const auto textBounds = renderer.TextBounds(handle);
    const float width = std::min(maxTextW + 18.f, std::max(80.f, textBounds.w + 18.f));
    const float height = std::max(26.f, textBounds.h + 10.f);
    const float gap = 6.f;
    float x = tooltipAnchor_.x + (tooltipAnchor_.w - width) * .5f;
    float y = tooltipAnchor_.y - gap - height;
    if (y < bounds_.y + 8.f) y = tooltipAnchor_.B() + 12.f; // 留出导航栏下边距和提示阴影。
    x = std::clamp(x, bounds_.x + 8.f, std::max(bounds_.x + 8.f, bounds_.R() - width - 8.f));
    y = std::clamp(y, bounds_.y + 8.f, std::max(bounds_.y + 8.f, bounds_.B() - height - 8.f));
    tooltipRect_ = {x, y, width, height};
    const auto bg = theme_.ColorOf("tooltip.bg", dark_ ? Color::Hex(0xFF2B2B2B) : Color::Hex(0xFFFFFFFF));
    const auto fg = theme_.ColorOf("tooltip.fg", dark_ ? Color::Hex(0xFFFFFFFF) : Color::Hex(0xFF1B1B1B));
    const auto stroke = theme_.ColorOf("tooltip.stroke", dark_ ? Color::Hex(0xFF3D3D3D) : Color::Hex(0xFFE0E0E0));
    out.FillRound(tooltipRect_.Inflate(5.f), 8.f, Color::Black(.12f));
    out.FillRound(tooltipRect_, 4.f, bg);
    out.StrokeRound(tooltipRect_, 4.f, 1.f, stroke);
    out.Text(handle, {tooltipRect_.x + 9.f, tooltipRect_.y + 5.f, width - 18.f, textBounds.h}, fg);
}

void FileView::EditAddress() {
    if (focused_ != &address_) address_.SetText(AtComputer() ? L"此电脑" : AtRecycleBin() ? L"回收站" : current_->path);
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

    if (IsGitHubPath(text) || text.starts_with(L"https://github.com/") || text.starts_with(L"http://github.com/")) {
        if (const auto github = ParseGitHubInput(text)) Navigate(*github);
        else {
            operationStatus_ = L"GitHub 地址无效，请使用仓库、tree 或 blob 链接";
            layoutDirty_ = true;
        }
        return;
    }
    if (IsRemotePath(text)) {
        Navigate(std::wstring(text));
        return;
    }
    if (text == L"此电脑" || text == kComputerPath) {
        Navigate(kComputerPath);
        return;
    }
    if (text == L"回收站" || text == kRecycleBinPath || CompareStringOrdinal(text.data(), static_cast<int>(text.size()),
                                              L"shell:RecycleBinFolder", -1, TRUE) == CSTR_EQUAL) {
        Invoke("recycle.open");
        return;
    }
#ifdef _WIN32
    std::filesystem::path target(text);
    if (target.has_root_name() && !target.has_root_directory() && !target.has_relative_path())
        target /= L"\\";
    if (target.is_absolute()) {
        Navigate(target.lexically_normal().native());
        return;
    }
#else
    if (text.find_first_not_of(L" \t") == std::wstring::npos) return;
    if (text.front() == L'~') {
        Navigate(platform::NormalizePath(platform::ExpandUserPath(text)));
        return;
    }
    if (platform::IsAbsolutePath(text)) {
        Navigate(platform::NormalizePath(text));
        return;
    }
#endif
    if (AtGitHub()) {
        GitHubLocation location;
        if (!ParseGitHubPath(current_->path, location)) return;
        std::wstring value(text);
        std::replace(value.begin(), value.end(), L'\\', L'/');
        auto parts = GitHubPathParts(current_->path);
        if (Previewing() && !parts.empty()) parts.pop_back();
        if (value.starts_with(L'/')) parts.clear();
        for (size_t pos = 0; pos < value.size();) {
            const auto end = value.find(L'/', pos);
            const auto part = value.substr(pos, end - pos);
            if (part == L"..") {
                if (!parts.empty()) parts.pop_back();
            } else if (!part.empty() && part != L".") parts.push_back(part);
            if (end == value.npos) break;
            pos = end + 1;
        }
        auto path = MakeGitHubPath(location.owner, location.repo, location.ref);
        for (const auto& part : parts) path = GitHubJoin(path, part);
        Navigate(std::move(path));
        return;
    }
    if (AtRemote()) {
        std::wstring value(text);
        std::replace(value.begin(), value.end(), L'\\', L'/');
        if (value.starts_with(L"/")) Navigate(RemoteRoot(current_->path) + value.substr(1));
        else if (value == L".") Navigate(current_->path);
        else if (value == L"..") {
            const std::wstring& here = current_->path;
            const std::wstring root = RemoteRoot(here);
            std::wstring trimmed = here;
            while (trimmed.size() > root.size() && trimmed.back() == L'/') trimmed.pop_back();
            const auto slash = trimmed.rfind(L'/');
            Navigate(slash != std::wstring::npos && slash + 1 > root.size() ? trimmed.substr(0, slash + 1) : root);
        } else Navigate(RemoteJoin(current_->path, value));
        return;
    }
    if (IsVirtualFolder(current_->path)) return;
#ifdef _WIN32
    Navigate((std::filesystem::path(current_->path) / target).lexically_normal().native());
#else
    Navigate(platform::NormalizePath(platform::JoinPath(current_->path, text)));
#endif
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
    deleteDialog_.SetTitle(L"移到回收站");
    deleteDialog_.SetPrimaryText(L"移到回收站");
    deleteDialog_.SetText(RecyclePrompt(rows));
    deleteDialog_.SetOnPrimary([this, path = current_->path, rows = std::move(rows)] {
        if (!CanOperate() || path != current_->path || rows.size() != selection_.size()) return;
        FileOperationRequest request{FileOperationKind::Recycle, path};
        request.names.reserve(rows.size());
        const auto types = RowTypes(rows);
        for (int index : selection_) {
            const auto& selected = Rows()[index];
            const auto it = types.find(selected->name);
            if (it == types.end() || it->second != selected->directory) return;
            request.names.push_back(selected->name);
        }
        StartOperation(std::move(request), L"正在移到回收站…");
    });
    deleteDialog_.Open();
}

bool FileView::CanChangeRecycled() const {
    // 已显示的项目执行前还会逐项核对，无需等整个回收站读完。
    return operation_ && AtRecycleBin() && !current_->error && !navigating_ &&
           !operationPending_ && !selection_.empty() && !deleteDialog_.IsOpen();
}

bool FileView::CanEmptyRecycleBin() const {
    return operation_ && AtRecycleBin() && current_->complete && !current_->error && !current_->unreadableRecycled &&
           !navigating_ && !operationPending_ && !current_->rows.empty() && !deleteDialog_.IsOpen();
}

void FileView::ConfirmRecycleAction(bool restore) {
    Blur();
    const auto rows = SelectedRows();
    const auto& first = current_->RecycleData(*rows.front());
    const auto title = actions_.Get(restore ? "recycle.restore" : "recycle.purge").title;
    std::wstring target = rows.size() == 1 ? L"“" + rows.front()->name + L"”" :
                          L"选中的 " + std::to_wstring(rows.size()) + L" 个项目";
    std::wstring text = restore ? L"将" + target + L"还原到原位置？同名项目将保留两份。"
                                : L"彻底删除" + target + L"？此操作无法撤销。";
    if (rows.size() == 1) text += L"\n原位置：" + first.folder + L"\n删除时间：" + ModifiedLabel(rows.front()->modified);
    deleteDialog_.SetTitle(std::wstring(title) + L"回收站项目");
    deleteDialog_.SetPrimaryText(title);
    deleteDialog_.SetText(text);
    FileOperationRequest request{restore ? FileOperationKind::Restore : FileOperationKind::Purge, kRecycleBinPath};
    request.recycled.reserve(rows.size());
    for (const auto& row : rows) request.recycled.push_back(current_->recycled.at(row->recycleIndex));
    deleteDialog_.SetOnPrimary([this, restore, request = std::move(request)]() mutable {
        if (!AtRecycleBin() || operationPending_ || navigating_ || current_->error ||
            selection_.size() != request.recycled.size()) return;
        for (size_t i = 0; i < selection_.size(); ++i)
            if (current_->RecycleData(*Rows()[selection_[i]]).id != request.recycled[i]->id) return;
        StartOperation(std::move(request), restore ? L"正在还原…" : L"正在彻底删除…");
    });
    deleteDialog_.Open();
}

void FileView::ConfirmEmptyRecycleBin() {
    if (!CanEmptyRecycleBin()) return;
    Blur();
    const auto count = current_->rows.size();
    deleteDialog_.SetTitle(L"清空回收站");
    deleteDialog_.SetPrimaryText(L"清空");
    auto text = L"将永久删除回收站的全部 " + std::to_wstring(count) + L" 个项目，此操作无法撤销。";
    if (count > Rows().size()) text += L"\n包括当前未显示的 " + std::to_wstring(count - Rows().size()) + L" 个项目。";
    deleteDialog_.SetText(text);
    deleteDialog_.SetOnPrimary([this, confirmed = current_] {
        // 只接受同一份不可变快照。确认框回调复制时也无需复制整批项目。
        if (confirmed != current_ || !CanEmptyRecycleBin()) {
            if (AtRecycleBin()) {
                operationStatus_ = L"回收站内容已变化，请重新确认";
                layoutDirty_ = true;
            }
            return;
        }
        FileOperationRequest request{FileOperationKind::Purge, kRecycleBinPath};
        request.emptyRecycleBin = true;
        request.recycled.reserve(confirmed->rows.size());
        for (const auto& row : confirmed->rows)
            request.recycled.push_back(confirmed->recycled.at(row->recycleIndex));
        StartOperation(std::move(request), L"正在清空回收站…");
    });
    deleteDialog_.Open();
}

void FileView::ConfirmUndo(const FileOperationRequest& request) {
    if (followUp_ != FollowUp::ConfirmUndo || !CanOperate() || focused_ || !PopupHost::Instance().Empty() ||
        request.undoLabel.empty()) {
        operationStatus_.clear();
        followUp_ = FollowUp::None;
        return;
    }
    Blur();
    operationStatus_.clear();
#ifdef _WIN32
    undoDialog_.SetText(L"Windows 当前命令：“" + request.undoLabel +
                        L"”。\n撤销记录与资源管理器共享，可能影响其他目录或程序的文件。撤销复制会移除副本。");
#else
    undoDialog_.SetText(L"系统当前命令：“" + request.undoLabel +
                        L"”。\n撤销记录可能与桌面环境共享，可能影响其他目录或程序的文件。撤销复制会移除副本。");
#endif
    undoDialog_.SetOnPrimary([this, path = request.directory, label = request.undoLabel] {
        if (!CanOperate() || current_->path != path || focused_) return;
        FileOperationRequest undo{FileOperationKind::Undo, path};
        undo.undoLabel = label;
        StartOperation(std::move(undo), L"正在请求系统撤销…");
    });
    undoDialog_.Open();
}

std::vector<std::wstring> FileView::SelectedPaths() const {
    std::vector<std::wstring> paths;
    paths.reserve(selection_.size());
#ifdef _WIN32
    const auto base = std::filesystem::path(current_->path).lexically_normal();
    for (int index : selection_) paths.push_back((base / VisibleRow(index)->name).native());
#else
    const auto base = platform::NormalizePath(current_->path);
    for (int index : selection_) paths.push_back(platform::JoinPath(base, VisibleRow(index)->name));
#endif
    return paths;
}

void FileView::CopySelection(bool move) {
    if (!CanOperate() || selection_.empty()) return;
    const auto paths = SelectedPaths();
    if (!clipboardHooks_.set || !clipboardHooks_.set(paths, move)) {
        operationStatus_ = move ? L"无法剪切所选项目" : L"无法复制所选项目";
    } else {
        operationStatus_ = (move ? L"已剪切 " : L"已复制 ") + std::to_wstring(paths.size()) + L" 个项目";
    }
    layoutDirty_ = true;
}

void FileView::PasteClipboard() {
    if (!CanOperate()) return;
    ClipboardFiles clipboard;
    if (!clipboardHooks_.read || !clipboardHooks_.read(clipboard)) {
        operationStatus_ = L"剪贴板中没有文件";
        layoutDirty_ = true;
        return;
    }
    TransferFiles(current_->path, std::move(clipboard.paths), clipboard.move);
}

void FileView::TransferFiles(std::wstring directory, std::vector<std::wstring> paths, bool move) {
    if (!CanOperate() || directory.empty() || paths.empty()) return;
    FileOperationRequest request{move ? FileOperationKind::Move : FileOperationKind::Copy, std::move(directory)};
    request.sources = std::move(paths);
    StartOperation(std::move(request), move ? L"正在移动…" : L"正在复制…");
}

bool FileView::CanTransferToOther() const {
    const auto* dest = panes_.other ? panes_.other() : nullptr;
    if (!dest || focused_ || navigating_ || !dest->AcceptsFiles()) return false;
    if (AtGitHub()) {
        if (!githubDownload_ || githubTicket_ || current_->error) return false;
        if (Previewing()) return current_->preview->downloadable;
        const auto row = Selected();
        return selection_.size() == 1 && row && !row->directory && !(row->attributes & FILE_ATTRIBUTE_REPARSE_POINT);
    }
    return !selection_.empty() && CanOperate() && _wcsicmp(current_->path.c_str(), dest->Current()->path.c_str()) != 0;
}

void FileView::TransferToOther(bool move) {
    if (AtGitHub()) {
        if (move || !CanTransferToOther()) return;
        const auto source = Previewing() ? current_->path : GitHubJoin(current_->path, Selected()->name);
        githubTicket_ = githubDownload_(source, panes_.other()->Current()->path);
        operationStatus_ = githubTicket_ ? L"正在下载 " + GitHubLeaf(source) + L"…" : L"无法开始下载";
        layoutDirty_ = true;
        return;
    }
    const auto& directory = panes_.other()->Current()->path;
    auto paths = SelectedPaths();
    if (!ValidTransfer(paths, directory)) {
        operationStatus_ = L"无法传送到原目录、项目本身或其子目录";
        layoutDirty_ = true;
        scroll_.Invalidate();
        return;
    }
    TransferFiles(directory, std::move(paths), move);
}

bool FileView::AtRemote() const {
    return current_ && IsRemotePath(current_->path);
}

bool FileView::CanOperate() const {
    return operation_ && current_ && current_->complete && !current_->error && !navigating_ && !operationPending_ &&
           !IsVirtualFolder(current_->path) && !AtRemote();
}

const Action& FileView::EmptyAction() const {
    return actions_.Get(AtComputer() || AtRecycleBin() || AtRemote() ? "folder.refresh" : "folder.new");
}

void FileView::StartOperation(FileOperationRequest request, std::wstring status) {
    operationPending_ = true;
    emptiedCount_.reset();
    operationDirectory_ = current_->path;
    operationStatus_ = std::move(status);
    selectName_.clear();
    followUp_ = FollowUp::None;
    if (request.kind == FileOperationKind::NewFolder) followUp_ = FollowUp::Edit;
    if (request.kind == FileOperationKind::Rename) followUp_ = FollowUp::Select;
    if (request.kind == FileOperationKind::QueryUndo) followUp_ = FollowUp::ConfirmUndo;
    layoutDirty_ = true;
    scroll_.Invalidate();
    operation_(std::move(request));
}

void FileView::OperationFinished(const FileOperationResult& result, bool allowDialog) {
    if (Selecting() && result.request.kind != FileOperationKind::Open &&
        result.request.kind != FileOperationKind::QueryUndo) CancelPointer();
    operationPending_ = false;
    layoutDirty_ = true;
    const auto& request = result.request;
    // 拖到子目录或其他标签时，目标目录与显示操作结果的发起目录不同。
    if (!current_ || current_->path != operationDirectory_) return;
    const auto refresh = [this] {
        if (!current_->watching && !navigating_) {
            navigating_ = true;
            open_(current_->path);
        }
    };
    const bool transfer = request.kind == FileOperationKind::Copy || request.kind == FileOperationKind::Move;
    if (request.kind == FileOperationKind::Restore || request.kind == FileOperationKind::Purge) {
        const auto total = request.recycled.size();
        const bool success = result.error.empty() && result.completed == total;
        operationStatus_ = (request.kind == FileOperationKind::Restore ? L"已还原 " : L"已彻底删除 ") +
                           std::to_wstring(result.completed);
        if (!success) {
            operationStatus_ += L"/" + std::to_wstring(total) + L" 项，" +
                                (result.error.empty() ? L"部分项目未完成" : result.error);
        } else {
            operationStatus_ += L" 个项目";
        }
        if (request.emptyRecycleBin) {
            // 删除期间可能有新项目进入，重新枚举后才能判断回收站是否为空。
            if (navigating_ && !openingRecycleBin_) return;
            if (success) {
                emptiedCount_ = result.completed;
                operationStatus_ += L"，正在核对回收站…";
            }
            Navigate(kRecycleBinPath);
            return;
        }
        // 在同一份完整快照上只移除已确认成功的项目。刷新过或仍在分批读取时交给后台重新核对。
        if (success && AtRecycleBin() && current_->complete && !navigating_ && result.completed) {
            std::unordered_set<const RecycleInfo*> removed;
            for (const auto& item : request.recycled) removed.insert(item.get());
            auto updated = std::make_shared<Listing>(*current_);
            for (auto& item : updated->recycled)
                if (removed.contains(item.get())) item.reset();
            const auto count = std::erase_if(updated->rows, [&](const Row& row) {
                return !updated->recycled[row->recycleIndex];
            });
            if (count == result.completed) {
                Show(std::move(updated));
                return;
            }
        }
        refresh();
        return;
    }
    if (!result.error.empty() && !transfer) {
        operationStatus_ = result.error;
        followUp_ = FollowUp::None;
        // Shell 批量操作可能在部分成功后中断；没有监听时需要重新核对目录。
        if (request.names.size() > 1) refresh();
        return;
    }
    switch (request.kind) {
    case FileOperationKind::Copy:
    case FileOperationKind::Move:
        operationStatus_ = TransferStatus(result);
        refresh();
        return;
    case FileOperationKind::QueryUndo:
        if (!allowDialog) followUp_ = FollowUp::None;
        ConfirmUndo(request);
        return;
    case FileOperationKind::Undo:
        operationStatus_ = L"已请求系统撤销";
        refresh();
        return;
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
        std::erase_if(selection_, [&](int i) { return affected.contains(Rows()[i]->name); });
        if (!std::binary_search(selection_.begin(), selection_.end(), focusIndex_))
            focusIndex_ = selection_.empty() ? -1 : selection_.front();
        rangeAnchor_ = focusIndex_;
        SyncCheckAll();
    }
    selectName_ = request.newName;
    SelectResult();
    refresh();
}

void FileView::SelectResult() {
    // 监听快照和操作回执可能以任意顺序到达；用户已切换焦点时不抢回选择。
    if (followUp_ == FollowUp::None || selectName_.empty() || !current_->complete) return;
    const auto& rows = Rows();
    const auto found = std::find_if(rows.begin(), rows.end(),
        [this](const Row& row) { return row->name == selectName_; });
    if (found == rows.end()) return;
    SelectRow(static_cast<int>(found - rows.begin()));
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
    focusIndex_ = index;
    SyncCheckAll();
    layoutDirty_ = true;
    scroll_.Invalidate();
}

void FileView::SelectAll() {
    followUp_ = FollowUp::None;
    selection_.resize(Rows().size());
    std::iota(selection_.begin(), selection_.end(), 0);
    rangeAnchor_ = focusIndex_ = std::max(0, focusIndex_);
    SyncCheckAll();
    layoutDirty_ = true;
    scroll_.Invalidate();
}

void FileView::SyncCheckAll() {
    const int count = SelectedCount();
    const bool all = count > 0 && count == VisibleRows();
    const bool partial = count > 0 && !all;
    checkAll_.SetStateBit(ControlState::Disabled, !VisibleRows());
    if (checkAll_.Indeterminate() != partial) checkAll_.SetIndeterminate(partial);
    if (checkAll_.Checked() != all) checkAll_.SetChecked(all);
}

float FileView::RowCheckProgress(int index, bool selected) const {
    const auto it = rowChecks_.find(index);
    return it != rowChecks_.end() ? it->second.Value() : (selected ? 1.f : 0.f);
}

void FileView::TickRowChecks(float seconds, xgui::Rect& dirty) {
    if (!list_ || Rows().empty() || scroll_.ViewportHeight() <= 0.f) {
        rowChecks_.clear();
        return;
    }
    const int first = list_->LastFirst() * columns_;
    const int end = std::min(VisibleRows(), list_->LastLast() * columns_);
    const float step = animations_ ? seconds : kFinishMotionSeconds;
    for (int i = first; i < end; ++i) {
        const float target = RowHighlighted(i) ? 1.f : 0.f;
        auto [it, inserted] = rowChecks_.try_emplace(i);
        if (inserted) {
            it->second.Jump(target);
            continue;
        }
        const float before = it->second.Value();
        it->second.Set(target, animations_ ? .16f : 0.f, xgui::curves::decelerateMin);
        it->second.Tick(step);
        if (std::fabs(it->second.Value() - before) > 0.0001f)
            dirty = dirty.Union(CheckBounds(ItemBounds(i)).Inflate(5.f));
    }
    for (auto it = rowChecks_.begin(); it != rowChecks_.end();) {
        if (it->first < first || it->first >= end) it = rowChecks_.erase(it);
        else ++it;
    }
}

std::vector<Row> FileView::SelectedRows() const {
    std::vector<Row> rows;
    rows.reserve(selection_.size());
    for (int index : selection_) rows.push_back(Rows()[index]);
    return rows;
}

bool FileView::RowHighlighted(int index) const {
    if (!marquee_ || !marquee_->active)
        return std::binary_search(selection_.begin(), selection_.end(), index);
    const auto& drag = *marquee_;
    const bool inside = index >= drag.first && index < drag.end &&
                        index % columns_ >= drag.left && index % columns_ < drag.right;
    if (!(drag.modifiers & (shortcut::Ctrl | shortcut::Shift))) return inside;
    const bool selected = std::binary_search(drag.initial.begin(), drag.initial.end(), index);
    return drag.modifiers & shortcut::Ctrl ? inside != selected : inside || selected;
}

int FileView::SelectedCount() const {
    if (!marquee_ || !marquee_->active) return static_cast<int>(selection_.size());
    const auto& drag = *marquee_;
    const int span = drag.right - drag.left;
    const int length = drag.end - drag.first;
    const int count = length / columns_ * span + std::clamp(length % columns_ - drag.left, 0, span);
    if (!(drag.modifiers & (shortcut::Ctrl | shortcut::Shift))) return count;
    const auto first = std::lower_bound(drag.initial.begin(), drag.initial.end(), drag.first);
    const auto end = std::lower_bound(first, drag.initial.end(), drag.end);
    const int overlap = span == columns_ ? static_cast<int>(end - first) :
        static_cast<int>(std::count_if(first, end, [&](int i) {
            return i % columns_ >= drag.left && i % columns_ < drag.right;
        }));
    return static_cast<int>(drag.initial.size()) + count - overlap * (drag.modifiers & shortcut::Ctrl ? 2 : 1);
}

void FileView::UpdateMarquee(Point p) {
    auto& drag = *marquee_;
    if (!drag.active) {
        if (std::abs(p.x - drag.start.x) < 4 && std::abs(p.y - drag.start.y) < 4) return;
        drag.active = true;
        selection_.clear();
        focusIndex_ = -1;
        scroll_.OnPointerLeave();
    }
    drag.pointer = p;
    drag.changed = true;
    const auto viewport = scroll_.Bounds();
    const float from = drag.start.y - viewport.y + drag.offset;
    const float to = std::clamp(p.y - viewport.y, 0.f, viewport.h) + scroll_.Offset();
    const float row = list_->RowHeight();
    drag.first = std::clamp(static_cast<int>(std::floor(std::min(from, to) / row)) * columns_, 0, VisibleRows());
    const int end = static_cast<int>(std::ceil(std::max(from, to) / row));
    drag.end = std::min(VisibleRows(), std::max(drag.first + columns_, end * columns_));
    auto col = [&](float x) { return std::clamp(int((x - viewport.x) / cellWidth_), 0, columns_ - 1); };
    drag.left = col(std::min(p.x, drag.start.x));
    drag.right = col(std::max(p.x, drag.start.x)) + 1;
    if (viewMode_ == ViewMode::Details) SyncCheckAll();
}

void FileView::FinishMarquee(bool commit) {
    auto drag = std::move(*marquee_);
    marquee_.reset();
    if (!commit) {
        selection_ = std::move(drag.initial);
        rangeAnchor_ = drag.anchor;
        focusIndex_ = drag.focus;
        if (drag.active) scroll_.ScrollTo(drag.offset);
    } else if (drag.active) {
        // 拖动时只判断可见行，松手才生成整段索引并与按下前的选区合并。
        selection_.clear();
        for (int base = drag.first; base < drag.end; base += columns_)
            for (int i = base + drag.left; i < std::min(base + drag.right, drag.end); ++i)
                selection_.push_back(i);
        const bool down = drag.pointer.y + scroll_.Offset() >= drag.start.y + drag.offset;
        const int focus = selection_.empty() ? -1 : down ? selection_.back() : selection_.front();
        rangeAnchor_ = selection_.empty() ? -1 : down ? selection_.front() : selection_.back();
        if (drag.modifiers & (shortcut::Ctrl | shortcut::Shift)) {
            std::vector<int> merged;
            merged.reserve(drag.initial.size() + selection_.size());
            if (drag.modifiers & shortcut::Ctrl)
                std::ranges::set_symmetric_difference(drag.initial, selection_, std::back_inserter(merged));
            else
                std::ranges::set_union(drag.initial, selection_, std::back_inserter(merged));
            selection_ = std::move(merged);
        }
        focusIndex_ = std::binary_search(selection_.begin(), selection_.end(), focus) ? focus :
                      selection_.empty() ? -1 : selection_.front();
        if (!std::binary_search(selection_.begin(), selection_.end(), rangeAnchor_)) rangeAnchor_ = focusIndex_;
    }
    if (drag.active || !commit) {
        SyncCheckAll();
        layoutDirty_ = true;
        scroll_.Invalidate();
    }
    if (drag.pending) Show(std::move(drag.pending));
}

void FileView::RevealSelection() {
    if (focusIndex_ < 0) return;
    const float y = (focusIndex_ / columns_) * list_->RowHeight();
    const float bottom = y + list_->RowHeight() - scroll_.ViewportHeight();
    scroll_.ScrollTo(std::clamp(scroll_.Offset(), std::min(y, bottom), y));
}

void FileView::SetAnimations(bool enabled) {
    if (animations_ == enabled) return;
    animations_ = enabled;
    for (auto* control : controls_) ConfigureControlMotion(*control, enabled);
    ConfigureControlMotion(rename_, enabled);
    for (auto* input : {&address_, &filter_, &rename_}) input->SetAnimations(enabled);
    contextMenu_.SetTiming(enabled ? .12f : 0.f, enabled ? .08f : 0.f);
    deleteDialog_.SetTiming(enabled ? .18f : 0.f, enabled ? .10f : 0.f);
    undoDialog_.SetTiming(enabled ? .18f : 0.f, enabled ? .10f : 0.f);
    if (!enabled) {
        viewPosition_.Jump(static_cast<float>(viewMode_));
        rowHover_.Finish();
        scroll_.Tick(kFinishMotionSeconds);
    }
    layoutDirty_ = true;
}

void FileView::SetDark(bool dark) {
    if (dark) ApplyFluent2Dark(theme_);
    else ApplyFluent2(theme_);
    ApplyUiFonts(theme_);
    theme_.SetNumber("checkbox.box.size", kCheckSize, Origin::Code);
    theme_.SetColor("button.subtle.stroke.disabled", Color::Transparent(), Origin::Code);
    theme_.SetNumber("menubar.padx", 10, Origin::Code);
    theme_.SetDark(dark);
    dark_ = dark;
    layoutDirty_ = true;
}

void FileView::SetClipboardHooks(ClipboardHooks hooks) {
    if (hooks.set) clipboardHooks_.set = std::move(hooks.set);
    if (hooks.read) clipboardHooks_.read = std::move(hooks.read);
    if (hooks.has) clipboardHooks_.has = std::move(hooks.has);
}

Row FileView::Selected() const {
    return VisibleRow(focusIndex_);
}

Row FileView::VisibleRow(int index) const {
    return index >= 0 && index < VisibleRows() ? Rows()[index] : nullptr;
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

void FileView::SetViewMode(ViewMode mode) {
    if (viewMode_ == mode) return;
    if (Selecting()) CancelPointer();
    viewMode_ = mode;
    viewPosition_.Set(static_cast<float>(mode), animations_ && !bounds_.Empty() ? .16f : 0.f,
                      curves::decelerateMin);
    rowHover_.Finish();
    UpdateRowHeight();
    revealSelection_ = true;
    scroll_.ScrollTo(0);
    layoutDirty_ = true;
    scroll_.Invalidate();
}

void FileView::SetDisplaySettings(DisplaySettings settings) {
    settings.fontSize = std::clamp(settings.fontSize, 12, 18);
    const bool filterChanged = settings.showHidden != display_.showHidden;
    const bool sizeChanged = settings.fontSize != display_.fontSize;
    display_ = settings;
    if (filterChanged) RebuildRows();
    if (sizeChanged) {
        UpdateRowHeight();
        revealSelection_ = true;
    }
    layoutDirty_ = true;
}

std::wstring FileView::DisplayName(const Entry& row) const {
    if (!display_.showExtensions && !row.directory) {
        const auto dot = row.name.rfind(L'.');
        if (dot != 0 && dot != std::wstring::npos && dot + 1 < row.name.size())
            return row.name.substr(0, dot);
    }
    return row.name;
}

void FileView::UpdateRowHeight() {
    if (Previewing()) {
        list_->SetRowHeight(static_cast<float>(std::max(14, display_.fontSize) + 7));
        return;
    }
    const float height = viewMode_ == ViewMode::Details ? (AtComputer() ? 56.f : 36.f) :
                         viewMode_ == ViewMode::List ? 30.f :
                         viewMode_ == ViewMode::MediumIcons ? 86.f : 116.f;
    // 12 和 14 共用原来的行高，保留复选框、重命名框和驱动器容量条的空间。
    const int extra = std::max(0, display_.fontSize - 14);
    list_->SetRowHeight(height + extra * (AtComputer() && viewMode_ == ViewMode::Details ? 2.f : 1.f));
}

void FileView::RebuildRows(const Listing* previousListing) {
    if (AtRecycleBin() && hover_ == &scroll_) ClearTooltip();
    rowHover_.Finish();
    rowChecks_.clear();
    if (Selecting()) CancelPointer();
    layoutDirty_ = true;
    const auto selected = Selected();
    const auto anchor = VisibleRow(rangeAnchor_);
    const auto previous = SelectedRows();
    visibleSnapshot_.reset();
    projected_.clear();
    if (current_ && !current_->error) {
        const std::wstring_view query = filter_.Text();
        const bool ordered = current_->sortedByName && sortColumn_ == SortColumn::Name && !descending_;
        const bool all = query.empty() && display_.showHidden;
        if (all && ordered) {
            visibleSnapshot_ = current_;
        } else if (all) {
            projected_ = current_->rows;
        } else {
            for (const auto& row : current_->rows) {
                if (!display_.showHidden && ((row->attributes & FILE_ATTRIBUTE_HIDDEN) ||
                    (AtRemote() && row->name.starts_with(L'.')))) continue;
                if (query.empty() || ContainsInsensitive(row->name, query) ||
                    (AtRecycleBin() && ContainsInsensitive(current_->RecycleData(*row).folder, query)) ||
                    (AtComputer() && ContainsInsensitive(current_->drives.at(row->name).title, query)))
                    projected_.push_back(row);
            }
        }

        const auto before = [this](const Row& a, const Row& b) {
            if (a->directory != b->directory) return a->directory;
            if (sortColumn_ == SortColumn::Size && a->size != b->size)
                return descending_ ? a->size > b->size : a->size < b->size;
            if (sortColumn_ == SortColumn::Modified && a->modified != b->modified)
                return descending_ ? a->modified > b->modified : a->modified < b->modified;
            if (sortColumn_ == SortColumn::Type) {
                const int byType = AtRecycleBin() ? CompareNames(current_->RecycleData(*a).folder, current_->RecycleData(*b).folder)
                                 : AtComputer() ? CompareNames(current_->drives.at(a->name).type, current_->drives.at(b->name).type)
                                                : CompareNames(TypeLabel(*a), TypeLabel(*b));
                if (byType != CSTR_EQUAL) return descending_ ? byType == CSTR_GREATER_THAN : byType == CSTR_LESS_THAN;
            }
            const int order = CompareNames(a->name, b->name);
            return descending_ ? order == CSTR_GREATER_THAN : order == CSTR_LESS_THAN;
        };
        if (!ordered) std::stable_sort(projected_.begin(), projected_.end(), before);
    }

    list_->SetItemCount((VisibleRows() + columns_ - 1) / columns_);
    selection_.clear();
    int focus = -1;
    rangeAnchor_ = -1;
    if (!previous.empty() && AtRecycleBin()) {
        const auto& old = previousListing ? *previousListing : *current_;
        std::unordered_set<std::string_view> ids;
        for (const auto& row : previous) ids.insert(old.RecycleData(*row).id);
        for (int i = 0; i < VisibleRows(); ++i) {
            const auto& id = current_->RecycleData(*Rows()[i]).id;
            if (!ids.contains(id)) continue;
            selection_.push_back(i);
            if (selected && id == old.RecycleData(*selected).id) focus = i;
            if (anchor && id == old.RecycleData(*anchor).id) rangeAnchor_ = i;
        }
    } else if (!previous.empty()) {
        // 监听可能更新大小并改变排序；用名称和类型恢复选区，避免把操作套到原行号的新项目上。
        const auto names = RowTypes(previous);
        for (int i = 0; i < VisibleRows(); ++i) {
            const auto& row = Rows()[i];
            const auto it = names.find(row->name);
            if (it == names.end() || it->second != row->directory) continue;
            selection_.push_back(i);
            if (selected && row->name == selected->name) focus = i;
            if (anchor && row->name == anchor->name) rangeAnchor_ = i;
            if (selection_.size() == previous.size()) break;
        }
    }
    if (focus < 0 && !selection_.empty()) focus = selection_.front();
    focusIndex_ = focus;
    if (rangeAnchor_ < 0) rangeAnchor_ = focus;
    SyncCheckAll();
    if (selection_.size() != previous.size()) {
        if (focused_ == &rename_) Blur();
        deleteDialog_.Close();
        CancelShellMenu();
    }
}

void FileView::Show(Snapshot snapshot) {
    if (!snapshot) return;
    const bool pathChanged = !current_ || current_->path != snapshot->path;
    // 同目录刷新时，尚未枚举到的项目可能仍在磁盘上。等完整快照再按名称和类型恢复选区。
    if (!pathChanged && !AtRemote() && current_->complete && !snapshot->complete && !selection_.empty()) return;
    if (marquee_) {
        // 拖动期间保持行号稳定，松手后按名称将选区映射到最新目录快照。
        if (!pathChanged) {
            marquee_->pending = std::move(snapshot);
            return;
        }
        marquee_->pending.reset();
        CancelPointer();
    }
    if (pathChanged) Visit(snapshot->path);
    historyTarget_ = -1;
    navigating_ = false;
    openingRecycleBin_ = false;
    openingGitHub_ = false;
    const bool changeRowHeight = AtComputer() != (snapshot->path == kComputerPath) ||
                                 Previewing() != static_cast<bool>(snapshot->preview);
    if (Previewing() || snapshot->preview) {
        previewLines_.clear();
        wrapColumns_ = 0;
        if (focused_ == &filter_) Blur();
    }
    auto previousListing = std::exchange(current_, std::move(snapshot));
    if (AtRecycleBin() && emptiedCount_) {
        const auto count = std::to_wstring(*emptiedCount_);
        operationStatus_ = L"已删除 " + count + L" 项，";
        if (!current_->complete) operationStatus_ += L"正在核对回收站…";
        else if (current_->error || current_->unreadableRecycled) operationStatus_ += L"无法确认已清空";
        else if (!current_->rows.empty()) operationStatus_ += L"回收站还有 " + std::to_wstring(current_->rows.size()) + L" 项";
        else operationStatus_ = L"已清空回收站，删除 " + count + L" 个项目";
    }
    if (changeRowHeight) UpdateRowHeight();
    if (pathChanged && !filter_.Text().empty()) SetFilter({});
    else RebuildRows(previousListing.get());
    SelectResult();
}

void FileView::SetWorkbenchActions(std::function<void(Menu&)> operations, std::function<void(bool)> changeTheme,
                                   std::function<void()> openSettings) {
    menuBar_.AddItem(L"操作", std::move(operations));
    changeTheme_ = std::move(changeTheme);
    settingsOpen_ = std::move(openSettings);
}

void FileView::SetGitStatus(std::shared_ptr<const GitStatusMap> statuses) {
    gitStatuses_ = std::move(statuses);
    layoutDirty_ = true;
}

GitStatus FileView::GitStatusForPath(const std::wstring& path) const {
    if (!gitDecorations_ || !gitStatuses_ || path.empty()) return GitStatus::None;
    return GitStatusAt(*gitStatuses_, path);
}

void FileView::SetToolbarVisible(bool visible) {
    if (toolbarVisible_ == visible) return;
    toolbarVisible_ = visible;
    layoutDirty_ = true;
}

void FileView::SetFrame(Rect frame, Rect toolbar) {
    if (hasFrame_ && frame_.x == frame.x && frame_.y == frame.y && frame_.w == frame.w && frame_.h == frame.h &&
        toolbar_.x == toolbar.x && toolbar_.y == toolbar.y && toolbar_.w == toolbar.w && toolbar_.h == toolbar.h) return;
    frame_ = frame;
    toolbar_ = toolbar;
    hasFrame_ = true;
    layoutDirty_ = true;
}

bool FileView::Invoke(std::string_view id) {
    for (const auto& action : actions_.All()) {
        if (action.id != id) continue;
        if (!action.enabled()) return false;
        ActionRegistry::Invoke(action);
        return true;
    }
    if (id == "menu.file" || id == "menu.view" || id == "menu.tools" || id == "menu.window") {
        menuBar_.OpenItem(id == "menu.file" ? 0 : id == "menu.view" ? 1 : id == "menu.tools" ? 2 : 3);
        return true;
    }
    return false;
}

// VirtualList 的一行对应一排图标；选区和焦点始终使用文件索引。
void FileView::UpdateGrid(float width) {
    const float pitch = viewMode_ == ViewMode::LargeIcons ? 136.f :
                        viewMode_ == ViewMode::MediumIcons ? 108.f : width;
    const int n = std::max(1, int(width / pitch));
    cellWidth_ = width / n;
    if (n == columns_) return;
    columns_ = n;
    list_->SetItemCount((VisibleRows() + n - 1) / n);
    revealSelection_ = true;
}

int FileView::ItemAt(Point p) const {
    const auto viewport = scroll_.Bounds();
    if (!viewport.Contains(p)) return -1;
    if (scroll_.MaxOffset() > 0.f && p.x >= viewport.R() - 16.f) return -1;
    const int col = int((p.x - viewport.x) / cellWidth_);
    const int row = int((p.y - viewport.y + scroll_.Offset()) / list_->RowHeight());
    const int index = row * columns_ + col;
    return col < columns_ && index < VisibleRows() ? index : -1;
}

Rect FileView::ItemBounds(int index) const {
    const auto viewport = scroll_.Bounds();
    return {viewport.x + index % columns_ * cellWidth_,
            viewport.y + index / columns_ * list_->RowHeight() - scroll_.Offset(),
            cellWidth_, list_->RowHeight()};
}

Rect FileView::CheckBounds(Rect item) const {
    return {item.x + kCheckLeft - kViewportLeft, IconGrid() ? item.y + 8 : item.CY() - kCheckSize / 2,
            kCheckSize, kCheckSize};
}

int FileView::CheckAt(Point p) const {
    const int index = ItemAt(p);
    return index >= 0 && CheckBounds(ItemBounds(index)).Inflate(kCheckHitPad).Contains(p) ? index : -1;
}

bool FileView::AcceptsFiles() const {
    return CanOperate() && !pressed_ && focused_ != &rename_ && !contextMenu_.IsOpen();
}

FileDropLocation FileView::DropAt(Point p) const {
    const auto viewport = scroll_.Bounds();
    if (!AcceptsFiles() || !viewport.Contains(p) ||
        (scroll_.MaxOffset() > 0 && p.x >= viewport.R() - 16)) return {};
    const int index = ItemAt(p);
    if (const auto row = VisibleRow(index); row && row->directory) {
        return {LocalJoin(current_->path, row->name),
                ItemBounds(index).Intersect(viewport)};
    }
    return {current_->path, viewport};
}

void FileView::Layout(Renderer& renderer) {
    const Rect client = hasFrame_ ? frame_ : renderer.ClientRect();
    if (SyncButtonWeight(theme_, renderer)) layoutDirty_ = true;
    if (!layoutDirty_ && client.w == bounds_.w && client.h == bounds_.h) return;
    if (client.w != bounds_.w && Selecting()) CancelPointer();
    bounds_ = client;
    layoutDirty_ = false;
    icons_ = renderer.HasFontFamily(L"Segoe Fluent Icons") || renderer.HasFontFamily(L"Segoe MDL2 Assets");
    auto arrange = [&](Control& control, Rect box) {
        control.Style();
        control.Measure({box.w, box.h}, &renderer);
        control.Arrange(box);
    };
    const Rect bar = toolbar_.Empty() ? Rect{client.x, client.y, client.w, 32} : toolbar_;
    const float navY = toolbar_.Empty() ? bar.B() : client.y;
    const float step = client.w < 280 ? 26.f : client.w < 460 ? 28.f : 38.f;
    auto button = [&](Button& control, const Action& action, int index, const wchar_t* fallback) {
        control.SetText(icons_ ? L"" : fallback);
        control.SetGlyph(icons_ ? action.glyph : 0);
        control.SetStateBit(ControlState::Disabled, !action.enabled());
        arrange(control, {client.x + 8 + step * index, navY + 6, step - 2, 32});
    };
    arrange(menuBar_, {bar.x + 8, bar.CY() - 16, std::min(252.f, bar.w - 8), 32});
    button(back_, actions_.Get("folder.back"), 0, L"←");
    button(forward_, actions_.Get("folder.forward"), 1, L"→");
    button(up_, actions_.Get("folder.up"), 2, L"↑");
    button(refresh_, actions_.Get("folder.refresh"), 3, L"↻");
    retry_.SetStateBit(ControlState::Disabled, !actions_.Get("folder.retry").enabled());
    clearFilter_.SetStateBit(ControlState::Disabled, !actions_.Get("folder.clearFilter").enabled());
    const float filterWidth = !Previewing() && client.w >= 420 ? std::clamp(client.w * .24f, 132.f, 230.f) : 0.f;
    const float filterX = client.w - filterWidth - 12;
    const float pathX = 20.f + 4 * step;
    const float pathRight = filterWidth ? filterX - 14 : filterX;
    Rect path{client.x + pathX, navY + 6, std::max(1.f, pathRight - pathX), 32};
    readOnlyBadge_ = {};
    if (AtRemote()) {
        // 折叠路径也要能点到 SFTP 根。窄栏借用表头；无表头时地址独占下一行。
        if (path.w < 174 && viewMode_ == ViewMode::Details && !Previewing()) {
            readOnlyBadge_ = {client.x + 112, navY + 48, 40, 24};
        } else {
            readOnlyBadge_ = {path.R() - 34, navY + 10, 40, 24};
            if (path.w < 174) path = {client.x + 12, navY + 44, client.w - 24, 32};
            else path.w -= 46;
        }
    }
    arrange(crumbs_, path);
    // BreadcrumbBar 未公开省略号矩形：保留首项时跳过其后 16 DIP 的分隔符。
    const float dotsX = crumbs_.VisibleIndexAt(0) == 0 ? crumbs_.VisibleRectAt(0).R() + 16 : path.x;
    arrange(crumbOverflow_, crumbs_.Folded() ? Rect{dotsX, path.y + 2, 22, 28}.Intersect(path) : Rect{});
    arrange(address_, crumbs_.Bounds().Inflate(Insets(6, 0, 6, 0)));
    arrange(filter_, filterWidth ? Rect{client.x + filterX, navY + 6, filterWidth, 32} : address_.Bounds());
    constexpr float modeWidth = 32.f;
    constexpr float modeGap = 2.f;
    constexpr float modeGroupWidth = modeWidth * 4 + modeGap * 3;
    float viewX = bar.R() - modeGroupWidth - 10;
    auto mode = [&](Button& b, float w) {
        arrange(b, {viewX, bar.CY() - 14, w, 28});
        viewX += w + 2;
    };
    mode(viewDetails_, modeWidth);
    mode(viewList_, modeWidth);
    mode(viewMedium_, modeWidth);
    mode(viewLarge_, modeWidth);
    const bool computer = AtComputer();
    const auto detailSize = DetailFontSize(display_.fontSize);
    auto cols = ColumnsFor(client.w, computer, detailSize);
    if (AtGitHub()) {
        cols.name += cols.time;
        cols.time = 0;
    }
    arrange(checkAll_, {client.x + kCheckLeft, navY + 60 - kCheckSize / 2, kCheckSize, kCheckSize});
    if (keyboardFocus_ == &checkAll_ && (!IsVisible(&checkAll_) || checkAll_.Disabled())) ClearKeyboardFocus();
    float columnX = client.x + kIconLeft;
    auto header = [&](ColumnHeader& control, const Action& action, SortColumn column, float width) {
        const bool size = column == SortColumn::Size;
        const float left = column == SortColumn::Name ? (computer ? kDriveNameLeft : kNameLeft) - kIconLeft : kColumnPad;
        const float right = size || (column == SortColumn::Name && !cols.size) ? kDetailsRight : kColumnPad;
        const Rect box{columnX, navY + 45, width, 30};
        columnX += width;
        control.content = box.Deflate({left, 0, right, 0});
        control.fontSize = detailSize;
        control.numeric = size && !(computer && client.w >= kWideDrive);
        control.sorted = sortColumn_ == column;
        control.descending = descending_;
        control.SetText(computer && size ? L"总容量" : action.title);
        control.SetStateBit(ControlState::Disabled, !action.enabled());
        arrange(control, box);
        if (keyboardFocus_ == &control && !IsVisible(&control)) ClearKeyboardFocus();
    };
    header(sortName_, actions_.Get("sort.name"), SortColumn::Name, cols.name - kIconLeft);
    header(sortType_, actions_.Get("sort.type"), SortColumn::Type, cols.type);
    header(sortTime_, actions_.Get("sort.time"), SortColumn::Modified, cols.time);
    header(sortSize_, actions_.Get("sort.size"), SortColumn::Size, cols.size);
    const float top = Previewing() ? path.B() + 42 : viewMode_ == ViewMode::Details ? navY + 78 : path.B() + 8;
    const float width = std::max(1.f, client.w - 18);
    if (Previewing()) LayoutPreview(renderer, width);
    else UpdateGrid(width);
    arrange(scroll_, {client.x + kViewportLeft, top, width, std::max(1.f, client.B() - top - 32)});
    const auto state = LayoutState(scroll_.Bounds(), current_, !filter_.Text().empty());
    if (IsVisible(&emptyAction_)) {
        const auto& action = EmptyAction();
        emptyAction_.SetText(action.title);
        emptyAction_.SetGlyph(icons_ && !state.detail.Empty() ? action.glyph : 0);
        emptyAction_.SetVariant(action.id == "folder.new" ? "primary" : "secondary");
        emptyAction_.SetStateBit(ControlState::Disabled, !action.enabled());
    }
    for (auto* control : {&retry_, &clearFilter_, &emptyAction_}) {
        if (IsVisible(control)) arrange(*control, state.action);
        else {
            if (keyboardFocus_ == control) ClearKeyboardFocus();
            control->Arrange({});
        }
    }
    if (revealSelection_ || focused_ == &rename_) RevealSelection();
    revealSelection_ = false;
    if (focused_ == &rename_) {
        const auto box = ItemBounds(focusIndex_);
        if (IconGrid())
            arrange(rename_, {box.x + 4, box.B() - 34, std::max(1.f, box.w - 8), 32});
        else if (viewMode_ == ViewMode::Details)
            arrange(rename_, {sortName_.content.x - 4, box.y + 1, std::max(1.f, sortName_.content.w + 8), box.h - 2});
        else
            arrange(rename_, {client.x + kNameLeft - 4, box.y + 1,
                              std::max(1.f, client.w - kNameLeft - kDetailsRight + 4), box.h - 2});
    }
}

bool FileView::IsVisible(const Control* control) const {
    if (control == &menuBar_) return toolbarVisible_;
    if (Previewing() && (control == &filter_ || control == &checkAll_ || IsSortControl(control) ||
                         control == &emptyAction_ || control == &clearFilter_)) return false;
    if (control == &viewDetails_ || control == &viewList_ || control == &viewMedium_ || control == &viewLarge_)
        return !Previewing() && toolbarVisible_ && (toolbar_.Empty() ? bounds_.w : toolbar_.w) >= 560;
    if (bounds_.w < 420) {
        if (control == &filter_) return focused_ == &filter_;
        if (control == &crumbs_ && focused_ == &filter_) return false;
    }
    if (control == &crumbOverflow_) return IsVisible(&crumbs_) && !crumbOverflow_.Bounds().Empty();
    if (control == &address_) return focused_ == &address_;
    if (control == &crumbs_) return focused_ != &address_;
    if (control == &retry_) return current_ && current_->complete && current_->error;
    if (control == &clearFilter_)
        return current_ && current_->complete && !current_->error && Rows().empty() && !filter_.Text().empty();
    if (control == &emptyAction_)
        return current_ && current_->complete && !current_->error && Rows().empty() && filter_.Text().empty();
    if (control == &rename_) return focused_ == &rename_;
    if (control == &checkAll_) return viewMode_ == ViewMode::Details;
    if (IsSortControl(control)) return viewMode_ == ViewMode::Details && control->Bounds().w > 0;
    return true;
}

bool FileView::IsSortControl(const Control* control) const {
    return control == &sortName_ || control == &sortType_ || control == &sortTime_ || control == &sortSize_;
}

namespace {
constexpr float previewGutter = 64.f;

TextSpec PreviewFont(int fontSize) {
    return {.family = L"Consolas", .size = static_cast<float>(std::max(14, fontSize)), .weight = 400};
}
}

void FileView::LayoutPreview(Renderer& renderer, float width) {
    const auto font = PreviewFont(display_.fontSize);
    const float cell = std::max(1.f, renderer.TextBounds(renderer.AddText(L"00000000", font)).w / 8);
    const int columns = std::max(4, static_cast<int>((width - previewGutter - 24) / cell));
    if (columns != wrapColumns_) {
        wrapColumns_ = columns;
        previewLines_.clear();
        const auto& text = current_->preview->text;
        uint32_t start = 0, lineNumber = 1, number = 1;
        int used = 0;
        // 仅存换行位置，长行续行不重复显示行号。保留 UTF-16 代理对。
        for (uint32_t i = 0; i < text.size(); ++i) {
            const auto ch = text[i];
            if (ch == L'\r' || ch == L'\n') {
                previewLines_.push_back({start, i - start, number});
                if (ch == L'\r' && i + 1 < text.size() && text[i + 1] == L'\n') ++i;
                start = i + 1;
                number = ++lineNumber;
                used = 0;
                continue;
            }
            const int cells = ch == L'\t' ? 4 : ch < 128 ? 1 : 2;
            if (used + cells > columns) {
                previewLines_.push_back({start, i - start, number});
                start = i;
                number = 0;
                used = 0;
            }
            used += cells;
            if (IS_HIGH_SURROGATE(ch) && i + 1 < text.size() && IS_LOW_SURROGATE(text[i + 1])) ++i;
        }
        if (start < text.size()) previewLines_.push_back({start, static_cast<uint32_t>(text.size()) - start, number});
    }
    list_->SetItemCount(static_cast<int>(previewLines_.size()));
}

void FileView::DrawPreview(Renderer& renderer, DrawList& dl, Rect dirty) {
    const auto& preview = *current_->preview;
    const auto viewport = scroll_.Bounds();
    const auto primary = theme_.ColorOf("text.primary", Color{});
    const auto secondary = theme_.ColorOf("text.secondary", Color{});
    const auto stroke = theme_.ColorOf("stroke.subtle", Color{});
    const auto info = UiText(theme_, renderer);
    const auto heading = Rect{bounds_.x, viewport.y - 36, bounds_.w, 32};
    if (heading.Intersects(dirty)) {
        dl.FillRect(heading, Color::Hex(dark_ ? 0xFF25262A : 0xFFF7F8FA));
        dl.FillRect({heading.x, heading.B(), heading.w, 1.f / renderer.Scale()}, stroke);
        const auto size = renderer.AddText(SizeLabel(preview.size), info);
        const auto sizeBox = renderer.TextBounds(size);
        const float width = std::max(1.f, heading.w - sizeBox.w - 48);
        const auto name = FileNameLayout(renderer, GitHubLeaf(current_->path), true, info, width);
        dl.Text(name, {heading.x + 16, heading.CY() - renderer.TextBounds(name).h / 2, width, 22}, primary);
        dl.Text(size, {heading.R() - sizeBox.w - 16, heading.CY() - sizeBox.h / 2, sizeBox.w, 22}, secondary);
    }
    const auto clip = viewport.Intersect(dirty);
    if (clip.Empty()) return;
    dl.PushClip(clip);
    if (previewLines_.empty()) {
        auto message = info;
        message.align = 1;
        message.wrap = true;
        const auto id = renderer.AddText(preview.notice.empty() ? L"此文件为空" : preview.notice, message, viewport.w - 24);
        const auto h = renderer.TextBounds(id).h;
        dl.Text(id, {viewport.x + 12, viewport.CY() - h / 2, viewport.w - 24, h}, secondary);
    } else {
        const auto font = PreviewFont(display_.fontSize);
        const auto height = list_->RowHeight();
        dl.FillRect({viewport.x + previewGutter - 12, viewport.y, 1, viewport.h}, stroke);
        for (int i = list_->LastFirst(); i < std::min(list_->LastLast(), list_->ItemCount()); ++i) {
            const auto& line = previewLines_[i];
            const float y = viewport.y + i * height - scroll_.Offset();
            if (y + height < clip.y || y > clip.B()) continue;
            if (line.number) {
                const auto id = renderer.AddText(std::to_wstring(line.number), info);
                const auto box = renderer.TextBounds(id);
                dl.Text(id, {viewport.x + previewGutter - 20 - box.w, y + (height - box.h) / 2, box.w, height}, secondary);
            }
            if (!line.length) continue;
            std::wstring content;
            for (auto ch : std::wstring_view(preview.text).substr(line.offset, line.length)) {
                if (ch == L'\t') content += L"    ";
                else content += ch;
            }
            const auto id = renderer.AddText(content, font);
            dl.Text(id, {viewport.x + previewGutter, y + (height - renderer.TextBounds(id).h) / 2,
                         viewport.w - previewGutter - 16, height}, primary);
        }
    }
    dl.PopClip();
}

void FileView::DrawIcons(Renderer& renderer, DrawList& dl, Rect dirty) {
    if (!list_->ItemCount()) return;
    const auto viewport = scroll_.Bounds();
    const float width = scroll_.MaxOffset() > 0.f ? std::max(1.f, viewport.w - 16.f) : viewport.w;
    const auto clip = viewport.WithWidth(width).Intersect(dirty);
    if (clip.Empty()) return;
    const auto accent = theme_.ColorOf("surface.accent", Color{});
    const auto primary = theme_.ColorOf("text.primary", Color{});
    const auto secondary = theme_.ColorOf("text.secondary", Color{});
    const bool details = viewMode_ == ViewMode::Details;
    const bool list = viewMode_ == ViewMode::List;
    const bool grid = IconGrid();
    const bool computer = AtComputer();
    const float iconSize = grid ? (viewMode_ == ViewMode::MediumIcons ? 40.f : 64.f) :
                           computer && details ? 32.f : 16.f;
    const int nameSize = std::max(kUiFontSize, display_.fontSize - (grid ? 1 : 0));
    auto nameSpec = UiText(theme_, renderer, static_cast<float>(nameSize));
    nameSpec.align = grid ? 1 : 0;
    nameSpec.ellipsis = true;
    TextSpec detailSpec = nameSpec;
    SetUiFont(detailSpec, DetailFontSize(display_.fontSize), renderer);
    const float lineHeight = std::max(20.f, display_.fontSize + 6.f);
    if (details && !computer) {
        nameSpec.lineHeight = detailSpec.lineHeight = lineHeight;
        nameSpec.ellipsis = false;
    }
    TextSpec rightSpec = detailSpec;
    rightSpec.align = 2;
    auto cell = [&](const std::wstring& value, float x, float y, float w, const Color& color, const TextSpec& spec) {
        if (value.empty() || w <= 1) return;
        const auto id = renderer.AddText(value, spec, w);
        dl.Text(id, {x, y, w, lineHeight}, color);
    };
    dl.PushClip(clip);
    const int end = std::min(VisibleRows(), list_->LastLast() * columns_);
    const int hot = ItemAt(pointer_);
    for (int i = list_->LastFirst() * columns_; i < end; ++i) {
        const auto box = ItemBounds(i);
        if (!box.Intersects(clip)) continue;
        const float x = grid ? std::round(box.CX() - iconSize / 2) : bounds_.x + kIconLeft;
        const float rowY = box.y;
        const float y = std::round(grid ? rowY + 10.f : box.CY() - iconSize / 2);
        const Rect highlight{box.x + 4, rowY + 2, box.w - 8, box.h - 4};
        const float opacity = marquee_ ? 0.f : rowHover_.Opacity(i, i == hot);
        const bool selected = RowHighlighted(i);
        if (selected) {
            dl.FillRound(highlight, 5, accent.WithAlpha(dark_ ? .28f : .16f));
            if (grid) dl.StrokeRound(highlight, 5, 1, accent.WithAlpha(.72f));
        } else if (opacity > 0.f) {
            const auto fill = theme_.ColorOf("item.hover", Color{});
            dl.FillRound(highlight, 5, fill.WithAlpha(fill.a * opacity));
        } else if (!grid) {
            dl.FillRect({box.x + 14, box.B() - 1, box.w - 28, 1},
                        theme_.ColorOf("stroke.subtle", Color{}).WithAlpha(.42f));
        }
        const Rect check = CheckBounds(box);
        if (i == hot && !marquee_ && check.Inflate(kCheckHitPad).Contains(pointer_))
            dl.FillRound(check.Inflate(3), 5, accent.WithAlpha(pressedCheck_ == i ? .34f : .16f));
        auto checkIt = rowChecks_.find(i);
        if (checkIt == rowChecks_.end()) {
            checkIt = rowChecks_.emplace(i, xgui::Motion{}).first;
            checkIt->second.Jump(selected ? 1.f : 0.f);
        }
        rowCheck_.Arrange(check);
        rowCheck_.PaintProgress(renderer, dl, rowCheck_.Style(), checkIt->second.Value());
        const auto& row = *Rows()[i];
        const GitStatus git = gitDecorations_ && gitStatuses_ && !gitStatuses_->empty() && !computer && !AtRecycleBin() && !AtRemote()
            ? GitStatusForPath(LocalJoin(current_->path, row.name))
            : GitStatus::None;
        const Color nameColor = GitStatusColor(git, dark_, primary);
        const Rect iconBox{x, y, iconSize, iconSize};
        // Shell 按实际路径取图也可能唤醒空光驱或重连映射盘。
        if (computer && !row.size) {
            const float unit = iconSize / 16;
            dl.FillRect({x + unit, y + 3 * unit, 14 * unit, 10 * unit}, secondary);
            dl.FillRect({x + 2 * unit, y + 4 * unit, 12 * unit, 5 * unit}, primary.WithAlpha(.45f));
            dl.FillRect({x + 11 * unit, y + 10 * unit, 2 * unit, 2 * unit}, Color::White());
        } else if (!DrawShellIcon(renderer, dl, row, iconBox)) {
            DrawIconPlaceholder(dl, row.directory, iconBox, dark_);
        }
        if (git != GitStatus::None && !grid) {
            dl.FillRound({iconBox.R() + 1.f, box.CY() - 7.f, 3.f, 14.f}, 1.5f, GitStatusColor(git, dark_, primary));
        }
        if (computer) {
            const auto& drive = current_->drives.at(row.name);
            const auto meter = [&](Rect track) {
                DrawDriveUsage(dl, track, DriveUsage(drive, row.size), secondary, accent);
            };
            if (grid) {
                meter({box.x + 20, box.B() - lineHeight - 13, box.w - 40, 3});
                cell(drive.title, box.x + 9, box.B() - lineHeight - 8, box.w - 18, primary, nameSpec);
            } else if (list) {
                cell(drive.title, bounds_.x + kNameLeft, rowY + 5, bounds_.w - kNameLeft - kDetailsRight, primary, nameSpec);
            } else {
                const float left = sortName_.content.x, right = bounds_.R() - kDetailsRight;
                const bool wide = bounds_.w >= kWideDrive;
                const float split = wide ? sortSize_.content.x : left;
                cell(drive.title, left, rowY + 6, wide ? sortName_.content.w : right - left, primary, nameSpec);
                if (wide) cell(drive.type, left, rowY + lineHeight + 8, sortName_.content.w, secondary, detailSpec);
                cell(DriveSpace(drive, row.size), split, rowY + (wide ? 7 : lineHeight + 4), right - split, secondary, detailSpec);
                meter({split, wide ? rowY + lineHeight + 14 : box.B() - 11, right - split, 5});
            }
            continue;
        }
        std::wstring stripped;
        if (!display_.showExtensions && !row.directory) stripped = DisplayName(row);
        const auto& nameText = stripped.empty() ? row.name : stripped;
        if (details) {
            const float ty = std::round(rowY + 8);
            const Rect name{sortName_.content.x, ty, sortName_.content.w, lineHeight};
            // 首尾行可见时文字可能已完全滚出。UI Pro 会把空裁剪交集当成无裁剪。
            const auto nameClip = name.Intersect(clip);
            if (!nameClip.Empty()) {
                dl.PushClip(nameClip);
                dl.Text(FileNameLayout(renderer, nameText, display_.showExtensions && !row.directory,
                                       nameSpec, name.w), name, nameColor);
                dl.PopClip();
            }
            if (!sortType_.content.Empty()) {
                const auto& column = sortType_.content;
                if (AtRecycleBin()) {
                    const auto& folder = current_->RecycleData(row).folder;
                    const Rect area{column.x, ty, column.w, lineHeight};
                    const auto visible = area.Intersect(clip);
                    if (!visible.Empty()) {
                        dl.PushClip(visible);
                        dl.Text(FileNameLayout(renderer, folder.empty() ? L"未知位置" : folder, false,
                                               nameSpec, area.w), area, secondary);
                        dl.PopClip();
                    }
                } else {
                    cell(AtGitHub() && (row.attributes & FILE_ATTRIBUTE_REPARSE_POINT) ? L"链接 / 子模块" : TypeLabel(row),
                         column.x, ty, column.w, secondary, detailSpec);
                }
            }
            if (!sortTime_.content.Empty())
                cell(ModifiedLabel(row.modified), sortTime_.content.x, ty, sortTime_.content.w, secondary, detailSpec);
            if (!sortSize_.content.Empty() && !row.directory)
                cell(SizeLabel(row.size), sortSize_.content.x, ty, sortSize_.content.w, secondary, rightSpec);
        } else if (grid)
            cell(nameText, box.x + 9, box.B() - lineHeight - 8, box.w - 18, nameColor, nameSpec);
        else cell(nameText, bounds_.x + kNameLeft, rowY + 5, bounds_.w - kNameLeft - kDetailsRight, nameColor, nameSpec);
    }
    if (marquee_ && marquee_->active) {
        const auto& drag = *marquee_;
        const float y = drag.start.y + drag.offset - scroll_.Offset();
        const Rect box{std::min(drag.start.x, drag.pointer.x), std::min(y, drag.pointer.y),
                       std::max(1.f, std::abs(drag.start.x - drag.pointer.x)),
                       std::max(1.f, std::abs(y - drag.pointer.y))};
        dl.FillRect(box, accent.WithAlpha(.12f));
        dl.StrokeRound(box, 0, 1, accent);
    }
    dl.PopClip();
}

uint32_t FileIconCache::Upload(Renderer& renderer, const Image& image) {
    if (auto it = handles_.find(image); it != handles_.end()) return it->second;
    // 为应用资源和系统菜单留出空间，超过预算时保留通用矢量图标。
    if (handles_.size() >= 512 || image->width > 64 || image->height > 64) return 0xFFFFFFFFu;
    const auto handle = renderer.AddImagePixels(image->bgra.data(), image->width, image->height);
    if (handle != 0xFFFFFFFFu) handles_.emplace(image, handle);
    return handle;
}

bool FileView::DrawShellIcon(Renderer& renderer, DrawList& dl, const Entry& row, Rect box) {
    if (!shellIcons_ || !current_) return false;
    const std::wstring_view parent = AtRemote() || AtRecycleBin() ? std::wstring_view{} : current_->path;
    auto key = AtComputer() ? ShellIconKey{ShellIconKey::Source::Item, row.name, false}
                            : ShellIconKey::ForEntry(parent, row.name, row.directory, !IconGrid());
    auto it = iconTextures_.find(key);
    if (it == iconTextures_.end()) {
        const auto image = shellIcons_->Get(key);
        if (!image) return false;
        const uint32_t handle = iconCache_->Upload(renderer, image);
        if (iconTextures_.size() >= 512) iconTextures_.clear();
        it = iconTextures_.emplace(std::move(key), handle).first;
    }
    if (it->second == 0xFFFFFFFFu) return false;
    dl.Bitmap(it->second, box, 0);
    return true;
}

void FileView::Draw(Renderer& renderer, Rect dirty) {
    Layout(renderer);
    draw_.Reset();
    Paint(renderer, draw_, dirty);
    xgui::PopupHost::Instance().Paint(renderer, draw_);
    renderer.Draw(draw_, dirty);
}

void FileView::Paint(Renderer& renderer, DrawList& out, Rect dirty) {
    Layout(renderer);
    const auto base = theme_.ColorOf("surface.base", Color{});
    const auto card = theme_.ColorOf("surface.card", Color{});
    const auto line = theme_.ColorOf("stroke.subtle", Color{});
    const auto text = theme_.ColorOf("text.secondary", Color{});
    const Rect area = bounds_;
    const float w = area.w, h = area.h;
    const float x0 = area.x, y0 = area.y;
    const float navY = toolbar_.Empty() ? y0 + 32 : y0;
    out.FillRect(area, card);
    const float navBottom = address_.Bounds().B() + 6;
    out.FillRect({x0, navY, w, navBottom - navY}, base);
    out.FillRect({x0, area.B() - 30, w, 30}, base);
    const float px = 1.f / renderer.Scale();
    if (!Previewing() && viewMode_ == ViewMode::Details) {
        const Rect band{x0, sortName_.Bounds().y, w, sortName_.Bounds().h};
        out.FillRect(band, Color::Hex(dark_ ? 0xFF25262A : 0xFFF7F8FA));
        out.FillRect({x0, band.B(), w, px}, line);
        const auto divider = text.WithAlpha(dark_ ? .22f : .26f);
        for (const auto* column : {&sortType_, &sortTime_, &sortSize_}) {
            const auto box = column->Bounds();
            if (!box.Empty()) out.FillRect({box.x, box.CY() - 8.f, px, 16.f}, divider);
        }
    }
    if (IsVisible(&viewDetails_)) {
        const Rect group = Rect::LTRB(viewDetails_.Bounds().x - 5, viewDetails_.Bounds().y - 3,
                                     viewLarge_.Bounds().R() + 5, viewDetails_.Bounds().B() + 3);
        out.FillRound(group, 7, base);
        out.StrokeRound(group, 7, 1, line);
        auto active = viewDetails_.Bounds();
        active.x += (viewList_.Bounds().x - active.x) * viewPosition_.Value();
        const auto accent = theme_.ColorOf("surface.accent", Color{});
        out.FillRound(active.Inflate(-2), 5, accent.WithAlpha(dark_ ? .25f : .14f));
    }
    if (IsVisible(&crumbs_)) {
        out.FillRound(address_.Bounds(), 4, card);
        out.StrokeRound(address_.Bounds(), 4, 1, line);
    }
    if (!readOnlyBadge_.Empty()) {
        const auto accent = theme_.ColorOf("surface.accent", Color{});
        out.FillRound(readOnlyBadge_, 5, accent.WithAlpha(dark_ ? .22f : .12f));
        auto spec = UiText(theme_, renderer);
        spec.align = 1;
        const auto id = renderer.AddText(L"只读", spec, readOnlyBadge_.w);
        out.Text(id, {readOnlyBadge_.x, readOnlyBadge_.CY() - renderer.TextBounds(id).h / 2,
                      readOnlyBadge_.w, renderer.TextBounds(id).h}, theme_.ColorOf("text.primary", text));
    }
    out.FillRect({x0, navBottom, w, px}, line);
    out.FillRect({x0, area.B() - 30, w, 1}, line);
    if (!back_.Bounds().Empty() && !refresh_.Bounds().Empty()) {
        const Rect navGroup = Rect::LTRB(back_.Bounds().x - 4.f, back_.Bounds().y - 2.f,
                                         refresh_.Bounds().R() + 4.f, back_.Bounds().B() + 2.f);
        out.FillRound(navGroup, 8.f, card);
        out.StrokeRound(navGroup, 8.f, 1.f, line.WithAlpha(.75f));
    }
    // VirtualList 在 Paint 中更新本帧可见行范围，文件单元格随后按该范围绘制。
    if (IsVisible(&scroll_) && scroll_.Bounds().Intersects(dirty)) {
        scroll_.Paint(renderer, out, scroll_.Style());
        if (!Previewing()) DrawIcons(renderer, out, dirty);
    }
    if (Previewing()) DrawPreview(renderer, out, dirty);
    for (auto* control : controls_) {
        if (control == &scroll_ || !IsVisible(control)) continue;
        if (control == &crumbs_) out.PushClip(crumbs_.Bounds());
        control->Paint(renderer, out, control->Style());
        if (control == &crumbs_) out.PopClip();
    }
    if (IsVisible(&viewDetails_)) {
        const auto accent = theme_.ColorOf("surface.accent", Color{});
        const auto primary = theme_.ColorOf("text.primary", text);
        const auto drawMode = [&](Button& button, ViewMode mode) {
            const bool active = viewMode_ == mode;
            if (!active && button.HoverT() > 0.f) {
                const auto hover = theme_.ColorOf("item.hover", Color{});
                out.FillRound(button.Bounds().Inflate(-2.f), 5.f, hover.WithAlpha(hover.a * button.HoverT()));
            }
            const Color color = active ? accent : text.Mix(primary, button.HoverT());
            DrawViewModeIcon(out, button.Bounds(), mode, color);
        };
        drawMode(viewDetails_, ViewMode::Details);
        drawMode(viewList_, ViewMode::List);
        drawMode(viewMedium_, ViewMode::MediumIcons);
        drawMode(viewLarge_, ViewMode::LargeIcons);
    }
    if (!Previewing() && !list_->ItemCount() && scroll_.Bounds().Intersects(dirty)) {
        const auto state = LayoutState(scroll_.Bounds(), current_, !filter_.Text().empty());
        if (!state.folder.Empty()) DrawEmptyFolder(out, state.folder, dark_);
        auto title = UiText(theme_, renderer, state.detail.Empty() ? kUiFontSize : state.folder.Empty() ? 15.f : 17.f);
        title.align = 1;
        title.ellipsis = true;
        TextSpec detail = title;
        SetUiFont(detail, kUiFontSize, renderer);
        std::wstring titleText;
        std::wstring detailText;
        if (!current_) {
            titleText = L"正在打开文件夹…";
            detailText = L"正在读取目录内容，请稍候。";
        } else if (!current_->complete) {
            titleText = L"正在读取…";
            detailText = Rows().empty() ? L"正在准备文件列表，请稍候。" : L"已显示部分结果，仍在读取目录。";
        } else if (current_->error) {
            titleText = L"无法读取此位置";
            detailText = ReadFailure(*current_);
        } else if (AtRecycleBin() && current_->unreadableRecycled && current_->rows.empty()) {
            titleText = L"无法完整读取回收站";
            detailText = current_->detail;
        } else if (!filter_.Text().empty()) {
            titleText = L"没有匹配项";
            detailText = L"筛选条件：“" + filter_.Text() + L"”";
        } else if (!display_.showHidden && !current_->rows.empty()) {
            titleText = L"没有可见项目";
            detailText = L"可在设置中开启“显示隐藏文件”。";
        } else if (AtRecycleBin()) {
            titleText = L"回收站为空";
            detailText = L"移到回收站的文件和文件夹会显示在这里。";
        } else {
            titleText = AtComputer() ? L"未找到驱动器" : L"此文件夹为空";
            detailText = AtComputer() ? L"连接设备后，请刷新驱动器列表。" :
                          AtGitHub() ? L"GitHub 仓库只支持只读浏览。" :
                          AtRemote() ? L"SFTP 仅支持只读浏览。" :
                         L"拖入文件，或按 " + ShortcutLabel(actions_.Get("file.paste").key) + L" 粘贴";
        }
        const auto centered = [&](const std::wstring& content, const TextSpec& spec, Rect box, Color ink) {
            const auto id = renderer.AddText(content, spec, box.w);
            box.y += std::round((box.h - renderer.TextBounds(id).h) / 2);
            out.Text(id, box, ink);
        };
        centered(titleText, title, state.title, theme_.ColorOf("text.primary", text));
        if (!state.detail.Empty()) centered(detailText, detail, state.detail, text);
    }
    if (IsVisible(&rename_)) rename_.Paint(renderer, out, rename_.Style());

    const auto label = UiText(theme_, renderer);
    auto write = [&](const std::wstring& value, float x, float y) {
        const auto id = renderer.AddText(value, label);
        out.Text(id, {x, y, renderer.TextBounds(id).w, 20}, text);
    };
    const auto unit = AtComputer() ? L" 个驱动器" : L" 个项目";
    std::wstring status = std::to_wstring(VisibleRows()) + unit;
    if (current_ && !filter_.Text().empty())
        status = std::to_wstring(VisibleRows()) + L" / " +
                 std::to_wstring(current_->rows.size()) + unit;
    if (!current_ || !current_->complete) status += L"    正在读取…";
    else if (current_->error) status = ReadFailure(*current_);
    else if (!current_->detail.empty()) status = current_->detail;
    else {
        if (AtGitHub()) status += L"    GitHub 只读浏览";
        else if (AtRecycleBin() && !Rows().empty()) status += L"    Enter 还原    Delete 彻底删除";
        else if (AtRecycleBin()) status += L"    回收站";
        else if (AtRemote()) status += L"    SFTP 只读浏览";
        else if (!current_->watching && !AtComputer()) status += L"    Watch 服务不可用";
    }
    if (Previewing()) {
        if (current_->preview->truncated) status = L"仅预览前 128 KiB    " + status;
        else if (current_->preview->notice.empty()) status = L"UTF-8    " + status;
    }
    if (const int count = SelectedCount()) status += L"    已选择 " + std::to_wstring(count) + L" 项";
    if (openingGitHub_) status = L"正在读取 GitHub…";
    else if (!operationStatus_.empty()) status = operationStatus_ + L"    " + status;
    float statusRight = area.R() - 8;
    if (current_ && current_->watching && w >= 400) {
        const auto watchLabel = renderer.AddText(L"Watch 服务已开启", label);
        const float width = renderer.TextBounds(watchLabel).w;
        const float x = area.R() - 18 - width;
        out.FillRound({x - 22.f, y0 + h - 27.f, width + 30.f, 24.f}, 6.f,
                      theme_.ColorOf("surface.accent", Color{}).WithAlpha(dark_ ? .18f : .10f));
        out.Circle({x - 10, y0 + h - 15}, 3, theme_.ColorOf("surface.accent", Color{}));
        out.Text(watchLabel, {x, y0 + h - 23, width, 20}, text);
        statusRight = x - 30;
    }
    out.PushClip({x0, y0 + h - 30, std::max(0.f, statusRight - x0), 30});
    write(status, x0 + 18, y0 + h - 23);
    out.PopClip();
    PaintTooltip(renderer, out);
}

Rect FileView::Tick(float seconds) {
    Rect dirty;
    if (viewPosition_.Tick(seconds) && IsVisible(&viewDetails_))
        dirty = dirty.Union(viewDetails_.Bounds().Union(viewLarge_.Bounds()).Inflate(3));
    if (rowHover_.Tick(seconds)) dirty = dirty.Union(rowHoverDamage_);
    TickRowChecks(seconds, dirty);
    if (pointer_.x >= 0 && bounds_.Contains(pointer_)) UpdateTooltip(Hit(pointer_));
    else if (focused_) UpdateTooltip(focused_);
    else if (keyboardFocus_) UpdateTooltip(keyboardFocus_);
    else ClearTooltip();
    if (TooltipPending()) {
        tooltipWait_ += seconds;
        if (tooltipWait_ >= .7f) {
            tooltipVisible_ = true;
            dirty = dirty.Union(bounds_);
        }
    }
    const float motionSeconds = animations_ ? seconds : kFinishMotionSeconds;
    for (auto* control : controls_) {
        const bool animated = control->TickAnimation(motionSeconds);
        const float dt = (control == &scroll_ || control == &checkAll_) ? motionSeconds : seconds;
        if (control->Tick(dt) || animated)
            dirty = dirty.Union(control->Bounds().Inflate(3));
    }
    const bool renameAnimated = rename_.TickAnimation(motionSeconds);
    if (rename_.Tick(seconds) || renameAnimated) dirty = dirty.Union(rename_.Bounds().Inflate(3));
    if (contextMenu_.HoverTick(seconds)) dirty = dirty.Union(contextMenu_.Bounds().Inflate(36));
    if (marquee_ && marquee_->active) {
        const auto viewport = scroll_.Bounds();
        const float y = marquee_->pointer.y;
        const float edge = std::min(24.f, viewport.h / 3);
        const float speed = std::clamp((y - viewport.B() + edge) / edge, 0.f, 2.f) -
                            std::clamp((viewport.y + edge - y) / edge, 0.f, 2.f);
        const float offset = std::clamp(scroll_.Offset() + speed * list_->RowHeight() * 20 * seconds,
                                        0.f, scroll_.MaxOffset());
        if (offset != scroll_.Offset()) {
            scroll_.ScrollTo(offset);
            UpdateMarquee(marquee_->pointer);
        }
        if (std::exchange(marquee_->changed, false)) {
            dirty = dirty.Union({bounds_.x, viewport.y, bounds_.w, bounds_.y + bounds_.h - viewport.y});
            if (IsVisible(&checkAll_)) dirty = dirty.Union(checkAll_.Bounds().Inflate(2));
        }
    }
    return dirty;
}

bool FileView::KeyDown(int key, int modifiers) {
    if (Selecting()) {
        if (key == VK_ESCAPE) CancelPointer();
        return true;
    }
    if (contextMenu_.IsOpen()) return contextMenu_.PopupKey(key);
    if (focused_ && focused_->Composing()) return true;
    if (key == VK_TAB && !(modifiers & (shortcut::Ctrl | shortcut::Alt))) {
        FocusNextControl((modifiers & shortcut::Shift) != 0);
        return true;
    }
    if (keyboardFocus_ && keyboardFocus_ != focused_ && (key == VK_RETURN || key == VK_SPACE)) {
        keyboardFocus_->OnActivate();
        return true;
    }
    if (keyboardFocus_ && keyboardFocus_ != focused_ && key == VK_ESCAPE) {
        Blur();
        return true;
    }
    const bool horizontal = IconGrid() && (key == VK_LEFT || key == VK_RIGHT);
    const bool extend = !focused_ && (horizontal || key == VK_UP || key == VK_DOWN) && modifiers == shortcut::Shift;
    if ((modifiers && !extend) || key == VK_F5 || key == VK_F6) {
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
    if (Previewing()) {
        const auto page = std::max(list_->RowHeight(), scroll_.ViewportHeight() - list_->RowHeight());
        switch (key) {
        case VK_ESCAPE: return Invoke("folder.up");
        case VK_HOME: scroll_.ScrollTo(0); break;
        case VK_END: scroll_.ScrollTo(scroll_.MaxOffset()); break;
        case VK_UP: scroll_.ScrollTo(scroll_.Offset() - list_->RowHeight()); break;
        case VK_DOWN: scroll_.ScrollTo(scroll_.Offset() + list_->RowHeight()); break;
        case VK_PRIOR: scroll_.ScrollTo(scroll_.Offset() - page); break;
        case VK_NEXT: scroll_.ScrollTo(scroll_.Offset() + page); break;
        default: return actions_.HandleKey(key);
        }
        return true;
    }
    if (!horizontal && key != VK_DOWN && key != VK_UP) return actions_.HandleKey(key);
    if (!list_->ItemCount()) return false;
    followUp_ = FollowUp::None;
    if (focusIndex_ >= 0 && ((key == VK_UP && focusIndex_ < columns_) ||
        (key == VK_DOWN && focusIndex_ / columns_ == list_->ItemCount() - 1))) return true;
    const int delta = horizontal ? (key == VK_LEFT ? -1 : 1) : (key == VK_UP ? -columns_ : columns_);
    const int index = focusIndex_ < 0 ? 0 : std::clamp(focusIndex_ + delta, 0, VisibleRows() - 1);
    SelectRow(index, modifiers);
    RevealSelection();
    return true;
}

void FileView::Char(wchar_t ch) {
    if (focused_) focused_->OnChar(ch);
}

Control* FileView::Hit(Point p) {
    if (IsVisible(&rename_) && rename_.HitBounds().Contains(p)) return &rename_;
    if (readOnlyBadge_.Contains(p)) return nullptr;
    if (IsVisible(&checkAll_) && checkAll_.Bounds().Inflate(kCheckHitPad).Contains(p))
        return checkAll_.AcceptsPointer() ? &checkAll_ : nullptr;
    if (current_ && IsVisible(&crumbs_) && address_.Bounds().Contains(p)) {
        if (crumbOverflow_.Bounds().Contains(p)) return &crumbOverflow_;
        for (size_t i = 0; i < crumbs_.VisibleCount(); ++i) {
            if (crumbs_.VisibleIndexAt(i) + 1 < static_cast<int>(paths_.size()) &&
                crumbs_.VisibleRectAt(i).Contains(p)) return &crumbs_;
        }
        return &address_;
    }
    for (auto* control : {static_cast<Control*>(&retry_), static_cast<Control*>(&clearFilter_),
                          static_cast<Control*>(&emptyAction_)})
        if (IsVisible(control) && control->AcceptsPointer() && control->HitBounds().Contains(p)) return control;
    for (auto* control : controls_) {
        if (IsVisible(control) && control->AcceptsPointer() && control->HitBounds().Contains(p)) return control;
    }
    return nullptr;
}

void FileView::Move(Point p) {
    const int previous = ItemAt(pointer_), next = ItemAt(p);
    if (previous != next) {
        rowHover_.Change(previous, next, animations_ && !marquee_);
        const auto from = previous < 0 ? Rect{} : ItemBounds(previous);
        const auto to = next < 0 ? Rect{} : ItemBounds(next);
        rowHoverDamage_ = from.Union(to).Intersect(scroll_.Bounds());
        scroll_.Invalidate();
    } else if (next >= 0 && CheckAt(pointer_) != CheckAt(p)) {
        scroll_.Invalidate();
    }
    pointer_ = p;
    if (marquee_) {
        UpdateMarquee(p);
        if (marquee_->active) return;
    }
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
    UpdateTooltip(target);
}

void FileView::Press(Point p, bool doubleClick, int modifiers) {
    ClearTooltip();
    ClearKeyboardFocus();
    CancelShellMenu();
    followUp_ = FollowUp::None;
    auto* target = Hit(p);
    if (target == &address_ && focused_ != &address_) {
        ActionRegistry::Invoke(actions_.Get("folder.address"));
        return;
    }
    if (target == &filter_) FocusInput(filter_, false);
    else if (target != focused_) Blur();
    pressed_ = target;
    if (!pressed_) return;
    pressed_->SetStateBit(ControlState::Pressed, true);
    const int previous = focusIndex_;
    pressed_->OnPointerDown(p);
    if (pressed_ == &scroll_) {
        if (Previewing()) return;
        if (scroll_.MaxOffset() > 0 && p.x >= scroll_.Bounds().R() - 16) return;
        pressedCheck_ = CheckAt(p);
        if (pressedCheck_ >= 0) {
            scroll_.ScrollTo(scroll_.Offset());
            return;
        }
        if (!doubleClick && !navigating_ && !Rows().empty()) {
            scroll_.ScrollTo(scroll_.Offset());
            const int index = ItemAt(p);
            const bool selected = CanOperate() && std::binary_search(selection_.begin(), selection_.end(), index);
            auto initial = modifiers || selected ? selection_ : std::move(selection_);
            marquee_.emplace(Marquee{p, p, scroll_.Offset(), modifiers, previous, rangeAnchor_, std::move(initial)});
            if (selected) {
                // 已选项目按下时先保留多选，松手仍是单击时再收起或切换选区。
                marquee_->delayedClick = index;
                return;
            }
        }
        SelectRow(ItemAt(p), modifiers);
        if (doubleClick && !modifiers) ActionRegistry::Invoke(actions_.Get(AtRecycleBin() ? "recycle.restore" : "file.open"));
    }
}

std::vector<std::wstring> FileView::TakeFileDrag(Point p) {
    if (!marquee_ || marquee_->active || !CanOperate()) return {};
    const auto start = marquee_->start;
    if (std::abs(p.x - start.x) < 4 && std::abs(p.y - start.y) < 4) return {};
    const int index = ItemAt(start);
    if (index < 0 || (viewMode_ == ViewMode::Details && start.x >= sortName_.Bounds().R() &&
                      marquee_->delayedClick < 0)) return {};
    // Keep an ordinary drag inside this view for marquee selection; leave the view to drag files.
    // Ctrl / Shift explicitly requests a copy or move drag.
    if (marqueeSelection_ && marquee_->delayedClick < 0 && bounds_.Contains(p) &&
        !(marquee_->modifiers & (shortcut::Ctrl | shortcut::Shift)))
        return {};
    // When leaving the view, drag an unselected starting row as the only item.
    if (marquee_->delayedClick < 0) SelectRow(index);
    FinishMarquee(true);
    Release({-1, -1});
    Move({-1, -1});
    return CanOperate() ? SelectedPaths() : std::vector<std::wstring>{};
}

void FileView::Release(Point p) {
    if (!pressed_) return;
    const bool listPress = marquee_ || pressedCheck_ >= 0;
    if (pressedCheck_ >= 0) {
        const int index = std::exchange(pressedCheck_, -1);
        if (CheckAt(p) == index) SelectRow(index, shortcut::Ctrl);
    }
    if (marquee_) {
        UpdateMarquee(p);
        if (!marquee_->active && marquee_->delayedClick >= 0)
            SelectRow(marquee_->delayedClick, marquee_->modifiers);
        FinishMarquee(true);
    }
    pressed_->SetStateBit(ControlState::Pressed, false);
    pressed_->OnPointerUp(p);
    if (pressed_ == Hit(p) && pressed_ != &menuBar_) pressed_->OnActivate();
    pressed_ = nullptr;
    if (listPress) Move(p);
}

void FileView::CancelPointer() {
    if (marquee_) FinishMarquee(false);
    Release({-1, -1});
}

void FileView::Blur() {
    if (crumbMenu_) crumbMenu_->Close();
    ClearTooltip();
    ClearKeyboardFocus();
    if (Selecting()) CancelPointer();
    CancelShellMenu();
    undoDialog_.Close();
    followUp_ = FollowUp::None;
    if (!focused_) return;
    layoutDirty_ = true;
    if (focused_ == &rename_) {
        operationStatus_.clear();
    }
    focused_->SetComposition({});
    focused_->SetCaret(focused_->Caret());
    focused_->SetStateBit(ControlState::Focused, false);
    focused_ = nullptr;
}

bool FileView::Wheel(Point p, float steps) {
    if (pressedCheck_ >= 0 || pressed_ == &checkAll_) return true;
    if (marquee_) {
        if (marquee_->active) {
            scroll_.ScrollTo(scroll_.Offset() - steps * list_->RowHeight() * 3);
            UpdateMarquee(p);
        }
        return true;
    }
    if (focused_ == &rename_ || contextMenu_.IsOpen()) return false;
    followUp_ = FollowUp::None;
    if (!scroll_.Bounds().Contains(p) || !scroll_.OnWheel(p, steps)) return false;
    if (AtRecycleBin()) ClearTooltip();
    if (!animations_) scroll_.Tick(kFinishMotionSeconds);
    return true;
}

int FileView::Cursor() const {
    if (hover_ == &scroll_ && !marquee_ && CheckAt(pointer_) >= 0) return 1;
    return hover_ ? hover_->CursorKind() : 0;
}

}
