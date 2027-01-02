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

#include "main/ShellMenu.h"
#include "ui/ActionRegistry.h"

#include <xgui/Popup.h>
#include <xgui/Renderer.h>

#include <map>

namespace filedeck {

// UI Pro 的 Menu 尚无级联和位图接口。文件菜单用一个 Popup 统一处理各层的输入和退场。
class FileMenu final : public xgui::Popup {
public:
    explicit FileMenu(std::function<void(ShellRequest::Kind, UINT)> send);
    bool Show(xgui::Point anchor, std::vector<const Action*> actions, bool loading);
    void Populate(UINT parent, std::vector<ShellEntry> items);
    bool HoverTick(float seconds);
    bool Contains(xgui::Point p) const { return At(p).pane >= 0; }

    xgui::Size MeasurePopup(xgui::Renderer*, const xgui::Rect&) override;
    void Arrange(const xgui::Rect&) override;
    xgui::Rect DamageBounds(const xgui::Renderer&) const override { return Bounds().Inflate(36); }
    void Paint(xgui::Renderer&, xgui::DrawList&, const xgui::StyleSnapshot&) override;
    void OnPointerMove(const xgui::Point&) override;
    void OnPointerDown(const xgui::Point&) override;
    void OnPointerUp(const xgui::Point&) override;
    bool OnWheel(const xgui::Point&, float delta) override;
    bool PopupKey(int key) override;

private:
    struct Pane {
        UINT id = 0;
        int active = -1;
        float scroll = 0, height = 0;
        xgui::Rect box;
        std::vector<float> tops;
        bool keyboard = false;
    };
    struct Hit {
        int pane = -1, index = -1;
        bool operator==(const Hit&) const = default;
    };
    Hit At(xgui::Point p) const;
    void Relayout();
    void Select(Pane& pane, int direction);
    void Reveal(Pane& pane);
    void Expand(Hit hit, bool keyboard);
    void Activate(Hit hit, bool keyboard);
    void PaintPane(Pane&, xgui::Renderer&, xgui::DrawList&, const xgui::StyleSnapshot&);

    std::function<void(ShellRequest::Kind, UINT)> send_;
    std::vector<const Action*> actions_;
    std::map<UINT, std::vector<ShellEntry>> pages_;
    std::vector<Pane> panes_;
    std::map<std::vector<uint32_t>, uint32_t> images_;
    std::wstring iconFont_;
    xgui::TextSpec label_, hint_;
    float row_ = 32, pad_ = 4, separator_ = 9;
    float pinnedTop_ = -1;
    Hit pressed_, hover_;
    float delay_ = 0;
};

std::wstring ShortcutLabel(int key);

}
