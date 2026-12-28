#pragma once

#include <xgui/Renderer.h>
#include <xgui/Theme.h>

namespace filedeck {

// 微软雅黑 UI 的 350 和 400 匹配同一字形。小号提示和不足 13 物理像素的文字保留常规笔画。
constexpr int UiFontWeight(float size, float scale) {
    return size >= 12.f && size * scale >= 13.f ? DWRITE_FONT_WEIGHT_LIGHT : DWRITE_FONT_WEIGHT_NORMAL;
}

inline void SetUiFont(xgui::TextSpec& spec, float size, const xgui::Renderer& renderer) {
    spec.size = size;
    spec.weight = UiFontWeight(size, renderer.Scale());
}

inline void ApplyButtonFont(xgui::Theme& theme) {
    constexpr float size = 13.f;
    theme.SetNumber("button.font.size", size, xgui::Origin::Code);
    theme.SetNumber("button.font.weight", UiFontWeight(size, 1.f), xgui::Origin::Code);
}

} // namespace filedeck
