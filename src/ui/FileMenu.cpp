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

#include "ui/FileMenu.h"
#include "ui/Typography.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace filedeck {

using namespace xgui;

std::wstring ShortcutLabel(int key) {
    if (key <= 0) return {};
    std::wstring label;
    if (key & shortcut::Ctrl) label += L"Ctrl+";
    if (key & shortcut::Alt) label += L"Alt+";
    if (key & shortcut::Shift) label += L"Shift+";
    const int vk = key & 0xffff;
    if (vk >= VK_F1 && vk <= VK_F24) return label + L"F" + std::to_wstring(vk - VK_F1 + 1);
    switch (vk) {
    case VK_DELETE: return label + L"Delete";
    case VK_RETURN: return label + L"Enter";
    case VK_BACK: return label + L"Backspace";
    case VK_OEM_COMMA: return label + L",";
    case VK_LEFT: return label + L"←";
    case VK_RIGHT: return label + L"→";
    default: return label + static_cast<wchar_t>(vk);
    }
}

FileMenu::FileMenu(std::function<void(ShellRequest::Kind, UINT)> send)
    : Popup("menu"), send_(std::move(send)) {
    A11y().role = "menu";
    SetGap(0);
    SetTiming(.12f, .08f);
    SetOnClosed([this] { send_(ShellRequest::Cancel, 0); });
}

bool FileMenu::Show(Point anchor, std::vector<const Action*> actions, bool loading) {
    Close();
    SetAnchor({anchor.x, anchor.y, 1, 1});
    actions_ = std::move(actions);
    pages_.clear();
    panes_ = {Pane{}};
    pinnedTop_ = -1;
    pressed_ = hover_ = {};
    delay_ = 0;
    auto& items = pages_[0];
    for (const auto* action : actions_) {
        items.push_back({action->title, 0, 0, action->enabled(), false, ShortcutLabel(action->key)});
    }
    if (loading) {
        items.emplace_back();
        items.push_back({L"正在加载系统菜单…", 0, 0, false});
    }
    return Open();
}

void FileMenu::Populate(UINT parent, std::vector<ShellEntry> items) {
    if (!IsOpen() || !pages_.contains(parent)) return;
    auto& page = pages_.at(parent);
    page.resize(parent ? 0 : actions_.size());
    bool divide = !page.empty();
    for (auto& item : items) {
        if (item.title.empty()) {
            divide = !page.empty();
            continue;
        }
        if (divide) page.emplace_back();
        divide = false;
        page.push_back(std::move(item));
    }
    if (page.empty()) page.push_back({L"暂无可用命令", 0, 0, false});
    for (auto& pane : panes_) {
        if (pane.id != parent) continue;
        // 鼠标已经指向本地命令时固定首行，避免系统菜单加载完把另一项移到指针下。
        if (!parent && (hover_.index >= 0 || pressed_.index >= 0)) pinnedTop_ = pane.box.y;
        Relayout();
        if (parent && pane.keyboard) Select(pane, 1);
        return;
    }
}

void FileMenu::Relayout() {
    Invalidate();
    PopupHost::Instance().Relayout(this);
    Invalidate();
}

Size FileMenu::MeasurePopup(Renderer* renderer, const Rect& client) {
    if (client.h != ClientRect().h) pinnedTop_ = -1;
    const auto& style = Style();
    row_ = style.Number("menu.item.height", 32);
    pad_ = style.Number("menu.pad.y", 4);
    separator_ = style.Number("menu.sep.height", 9);
    label_.family = style.TextOf("font.family", kUiFontFamily);
    SetUiFont(label_, style.Number("menu.font.size", kUiFontSize), *renderer);
    label_.ellipsis = true;
    hint_ = label_;
    SetUiFont(hint_, style.Number("menu.shortcut.size", 12), *renderer);
    iconFont_ = renderer->HasFontFamily(L"Segoe Fluent Icons") ? L"Segoe Fluent Icons" :
                renderer->HasFontFamily(L"Segoe MDL2 Assets") ? L"Segoe MDL2 Assets" : L"";
    const float maxWidth = std::min(420.f, std::max(1.f, client.w - 16));
    for (auto& pane : panes_) {
        float width = 212;
        pane.height = pad_;
        pane.tops.clear();
        for (const auto& item : pages_.at(pane.id)) {
            pane.tops.push_back(pane.height);
            pane.height += item.title.empty() ? separator_ : row_;
            if (item.title.empty()) continue;
            float need = 60 + renderer->TextBounds(renderer->AddText(item.title, label_)).w;
            if (item.submenu) need += 16;
            if (!item.shortcut.empty()) need += 24 + renderer->TextBounds(renderer->AddText(item.shortcut, hint_)).w;
            width = std::max(width, need);
        }
        pane.height += pad_;
        pane.box.w = std::min(std::ceil(width), maxWidth);
        const float top = !pane.id && pinnedTop_ >= 0 ? pinnedTop_ : client.y + 8;
        pane.box.h = std::min(pane.height, std::max(1.f, client.B() - top - 8));
        pane.scroll = std::clamp(pane.scroll, 0.f, pane.height - pane.box.h);
        if (pane.keyboard) Reveal(pane);
    }
    return {panes_.front().box.w, panes_.front().box.h};
}

void FileMenu::Arrange(const Rect& root) {
    panes_.front().box = root;
    if (pinnedTop_ >= 0) panes_.front().box.y = pinnedTop_;
    Rect total = panes_.front().box;
    const auto client = ClientRect();
    for (size_t i = 1; i < panes_.size(); ++i) {
        const auto& parent = panes_[i - 1];
        auto& box = panes_[i].box;
        const float right = client.R() - 8 - parent.box.R(), left = parent.box.x - client.x - 8;
        box.x = right >= box.w || right >= left ? parent.box.R() : parent.box.x - box.w;
        box.y = parent.box.y + parent.tops[parent.active] - parent.scroll - pad_;
        box.x = std::clamp(box.x, client.x + 8, std::max(client.x + 8, client.R() - 8 - box.w));
        box.y = std::clamp(box.y, client.y + 8, std::max(client.y + 8, client.B() - 8 - box.h));
        total = total.Union(box);
    }
    Popup::Arrange(total);
}

FileMenu::Hit FileMenu::At(Point p) const {
    for (int i = static_cast<int>(panes_.size()) - 1; i >= 0; --i) {
        const auto& pane = panes_[i];
        if (!pane.box.Contains(p)) continue;
        const float y = p.y - pane.box.y;
        if (y < pad_ || y >= pane.box.h - pad_) return {i, -1};
        const auto it = std::upper_bound(pane.tops.begin(), pane.tops.end(), y + pane.scroll);
        const int index = static_cast<int>(it - pane.tops.begin()) - 1;
        if (index >= 0) {
            const auto& item = pages_.at(pane.id)[index];
            if (!item.title.empty() && item.enabled) return {i, index};
        }
        return {i, -1};
    }
    return {};
}

void FileMenu::Reveal(Pane& pane) {
    if (pane.active < 0) return;
    const float top = pane.tops[pane.active] - pad_;
    pane.scroll = std::clamp(pane.scroll, std::min(top, top + row_ + 2 * pad_ - pane.box.h), top);
}

void FileMenu::Select(Pane& pane, int direction) {
    const auto& items = pages_.at(pane.id);
    int i = pane.active < 0 && direction < 0 ? 0 : pane.active;
    const int count = static_cast<int>(items.size());
    for (int step = 0; step < count; ++step) {
        i = (i + direction + count) % count;
        if (!items[i].enabled || items[i].title.empty()) continue;
        pane.active = i;
        pane.keyboard = true;
        Reveal(pane);
        Invalidate();
        return;
    }
}

void FileMenu::Expand(Hit hit, bool keyboard) {
    delay_ = 0;
    auto& parent = panes_[hit.pane];
    parent.active = hit.index;
    UINT child = hit.index >= 0 ? pages_.at(parent.id)[hit.index].submenu : 0;
    panes_.resize(hit.pane + 1);
    if (!child) {
        Relayout();
        return;
    }
    auto [page, load] = pages_.try_emplace(child);
    if (load) page->second.push_back({L"正在加载…", 0, 0, false});
    panes_.push_back({child});
    panes_.back().keyboard = keyboard;
    Relayout();
    if (load) send_(ShellRequest::Expand, child);
    else if (keyboard) Select(panes_.back(), 1);
}

void FileMenu::Activate(Hit hit, bool keyboard) {
    if (hit.index < 0) return;
    const auto id = panes_[hit.pane].id;
    const auto& item = pages_.at(id)[hit.index];
    if (!item.enabled || item.title.empty()) return;
    if (item.submenu) {
        Expand(hit, keyboard);
    } else if (!id && static_cast<size_t>(hit.index) < actions_.size()) {
        const auto* action = actions_[hit.index];
        Close();
        send_(ShellRequest::Cancel, 0);
        ActionRegistry::Invoke(*action);
    } else if (item.command) {
        Close();
        send_(ShellRequest::Choose, item.command);
    }
}

void FileMenu::OnPointerMove(const Point& p) {
    auto hit = At(p);
    if (hit == hover_) return;
    hover_ = hit;
    delay_ = 0;
    if (hit.pane < 0) {
        if (!panes_.back().keyboard) {
            panes_.back().active = -1;
            Invalidate();
        }
        return;
    }
    auto& pane = panes_[hit.pane];
    pane.keyboard = false;
    if (static_cast<size_t>(hit.pane + 1) < panes_.size()) {
        // 斜向移入子菜单时，短暂经过相邻行不应立即收起子菜单。
        if (hit.index != pane.active) delay_ = .22f;
        return;
    }
    pane.active = hit.index;
    if (hit.index >= 0 && pages_.at(pane.id)[hit.index].submenu) delay_ = .22f;
    Invalidate();
}

bool FileMenu::HoverTick(float seconds) {
    if (!IsOpen() || delay_ <= 0) return false;
    delay_ -= seconds;
    if (delay_ <= 0) Expand(hover_, false);
    return true;
}

void FileMenu::OnPointerDown(const Point& p) {
    delay_ = 0;
    pressed_ = At(p);
    if (pressed_.pane < 0) Close();
}

void FileMenu::OnPointerUp(const Point& p) {
    const Hit down = std::exchange(pressed_, {});
    if (down == At(p)) Activate(down, false);
}

bool FileMenu::OnWheel(const Point& p, float delta) {
    auto hit = At(p);
    if (hit.pane < 0) return true;
    auto& pane = panes_[hit.pane];
    if (pane.height <= pane.box.h) return true;
    delay_ = 0;
    hover_ = pressed_ = {};
    pane.scroll = std::clamp(pane.scroll - delta * row_ * 2, 0.f, pane.height - pane.box.h);
    pane.active = -1;
    panes_.resize(hit.pane + 1);
    Relayout();
    OnPointerMove(p);
    return true;
}

bool FileMenu::PopupKey(int key) {
    if (key == VK_SHIFT || key == VK_CONTROL || key == VK_MENU) return true;
    delay_ = 0;
    hover_ = pressed_ = {};
    auto& pane = panes_.back();
    const Hit hit{static_cast<int>(panes_.size()) - 1, pane.active};
    switch (key) {
    case VK_ESCAPE:
    case VK_LEFT:
        if (panes_.size() > 1) {
            panes_.pop_back();
            Relayout();
        } else if (key == VK_ESCAPE) Close();
        break;
    case VK_HOME: case VK_END:
        pane.active = -1;
        [[fallthrough]];
    case VK_UP: case VK_DOWN:
        Select(pane, key == VK_UP || key == VK_END ? -1 : 1);
        break;
    case VK_RIGHT:
        if (hit.index >= 0 && pages_.at(pane.id)[hit.index].submenu) Expand(hit, true);
        break;
    case VK_RETURN: case VK_SPACE:
        Activate(hit, true);
        break;
    }
    return true;
}

void FileMenu::Paint(Renderer& renderer, DrawList& draw, const StyleSnapshot& style) {
    for (auto& pane : panes_) PaintPane(pane, renderer, draw, style);
}

void FileMenu::PaintPane(Pane& pane, Renderer& r, DrawList& draw, const StyleSnapshot& style) {
    const auto box = pane.box;
    const auto text = style.ColorOf("menu.item.fg", Color{});
    const auto muted = style.ColorOf("text.secondary", text);
    const auto disabled = style.ColorOf("menu.item.fg.disabled", muted);
    const auto accent = style.ColorOf("menu.check.fg", text);
    const auto hover = style.ColorOf("menu.item.hover", Color{});
    PaintCard(draw, box, style.Number("popup.radius", 8), style.ColorOf("popup.bg", Color{}),
              style.ColorOf("popup.stroke", Color{}));
    draw.PushClip({box.x, box.y + pad_, box.w, box.h - 2 * pad_});
    const auto& items = pages_.at(pane.id);
    for (size_t i = 0; i < items.size(); ++i) {
        const auto& item = items[i];
        const float y = box.y + pane.tops[i] - pane.scroll;
        if (y + row_ <= box.y) continue;
        if (y >= box.B()) break;
        if (item.title.empty()) {
            draw.FillRect({box.x + 12, std::floor(y + separator_ / 2), box.w - 24, 1}, style.ColorOf("menu.sep", hover));
            continue;
        }
        const auto* action = pane.id == 0 && i < actions_.size() ? actions_[i] : nullptr;
        const float cy = y + row_ / 2;
        auto fg = item.enabled ? text : disabled;
        if (item.enabled && action && (action->id == "file.delete" || action->id == "recycle.purge"))
            fg = style.ColorOf("menu.danger.fg", fg);
        if (pane.active == static_cast<int>(i) && item.enabled)
            draw.FillRound({box.x + 4, y, box.w - 8, row_}, 5, hover);
        auto write = [&](uint32_t id, float x, float width, Color color) {
            const auto h = r.TextBounds(id).h;
            draw.Text(id, {x, std::round(cy - h / 2), width, h}, color);
        };
        const float x = box.x + 14;
        if (item.checked) {
            draw.Line({x + 2, cy}, {x + 6, cy + 4}, 1.6f, accent);
            draw.Line({x + 6, cy + 4}, {x + 14, cy - 4}, 1.6f, accent);
        } else if (action && action->glyph && !iconFont_.empty()) {
            TextSpec icon;
            icon.family = iconFont_;
            icon.size = 16;
            write(r.AddText(std::wstring(1, static_cast<wchar_t>(action->glyph)), icon), x, 18, fg);
        } else if (!item.icon.empty()) {
            auto it = images_.find(item.icon);
            // UI Pro 图集没有单图释放接口，重复打开菜单时复用同一位图。
            if (it == images_.end() && images_.size() < 256) {
                const int side = static_cast<int>(std::sqrt(item.icon.size()));
                it = images_.emplace(item.icon, r.AddImagePixels(item.icon.data(), side, side)).first;
            }
            if (it != images_.end() && it->second != UINT32_MAX) draw.Bitmap(it->second, {x, cy - 8, 16, 16});
        }
        float end = box.R() - 16;
        const auto hint = item.enabled ? muted : disabled;
        if (item.submenu) {
            draw.Line({end - 5, cy - 4}, {end - 1, cy}, 1.4f, hint);
            draw.Line({end - 1, cy}, {end - 5, cy + 4}, 1.4f, hint);
            end -= 16;
        }
        if (!item.shortcut.empty()) {
            const auto id = r.AddText(item.shortcut, hint_, std::max(1.f, box.w * .45f));
            const float w = std::ceil(r.TextBounds(id).w);
            write(id, end - w, w, hint);
            end -= w + 20;
        }
        const float width = std::max(1.f, end - box.x - 40);
        write(r.AddText(item.title, label_, width), box.x + 40, width, fg);
    }
    draw.PopClip();
    if (pane.height > box.h) {
        const float track = box.h - 2 * pad_;
        const float h = std::max(20.f, track * box.h / pane.height);
        const float y = box.y + pad_ + (track - h) * pane.scroll / (pane.height - box.h);
        draw.FillRound({box.R() - 5, y, 3, h}, 1.5f, muted.WithAlpha(.45f));
    }
}

}
