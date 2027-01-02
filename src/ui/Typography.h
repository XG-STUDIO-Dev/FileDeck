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

#include <xgui/Renderer.h>
#include <xgui/Theme.h>
#ifndef _WIN32
#include "linux/Compat.h"
#endif

namespace filedeck {

inline constexpr int kUiFontSize = 12;
#ifdef _WIN32
inline constexpr wchar_t kUiFontFamily[] = L"Microsoft YaHei UI";
#else
inline constexpr wchar_t kUiFontFamily[] = L"Noto Sans CJK SC";
#endif

// 微软雅黑 UI 的 350 和 400 匹配同一字形。小号提示和不足 13 物理像素的文字保留常规笔画。
constexpr int UiFontWeight(float size, float scale) {
    return size >= kUiFontSize && size * scale >= 13.f ? DWRITE_FONT_WEIGHT_LIGHT : DWRITE_FONT_WEIGHT_NORMAL;
}

inline void SetUiFont(xgui::TextSpec& spec, float size, const xgui::Renderer& renderer) {
    spec.size = size;
    spec.weight = UiFontWeight(size, renderer.Scale());
}

inline xgui::TextSpec UiText(const xgui::Theme& theme, const xgui::Renderer& renderer, float size = kUiFontSize) {
    return {.family = theme.TextOf("core.font.family", kUiFontFamily),
            .size = size, .weight = UiFontWeight(size, renderer.Scale())};
}

inline void ApplyUiFonts(xgui::Theme& theme) {
    theme.SetText("core.font.family", kUiFontFamily, xgui::Origin::Code);
    for (const char* key : {"core.font.size", "button.font.size", "menubar.font.size",
                            "menu.font.size", "input.font.size", "checkbox.font.size"})
        theme.SetNumber(key, kUiFontSize, xgui::Origin::Code);
}

inline bool SyncButtonWeight(xgui::Theme& theme, const xgui::Renderer& renderer) {
    const int weight = UiFontWeight(kUiFontSize, renderer.Scale());
    // 重写同一个主题值也会让所有控件的样式缓存失效。
    if (theme.Number("button.font.weight", 400) == weight) return false;
    theme.SetNumber("button.font.weight", weight, xgui::Origin::Code);
    return true;
}

} // namespace filedeck
