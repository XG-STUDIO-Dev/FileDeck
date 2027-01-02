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

#include <xgui/Motion.h>
#include <xgui/components/Input.h>

namespace filedeck {

// UI Pro 的复选框和滚动条没有立即完成接口。只快进视觉过渡，保留输入计时。
inline constexpr float kFinishMotionSeconds = 2.f;

inline void ConfigureControlMotion(xgui::Control& control, bool enabled) {
    control.SetHoverMotion(enabled ? xgui::motion::fast : 0.f);
    control.SetPressMotion(enabled ? 90.f : 0.f);
    if (!enabled) control.TickAnimation(kFinishMotionSeconds);
}

class MotionInput : public xgui::Input {
public:
    void SetAnimations(bool enabled) {
        animations_ = enabled;
        if (!enabled) SnapFocus();
    }

    bool Tick(float seconds) override {
        // 只跳过焦点下划线的过渡，光标仍按真实时间闪烁。
        const bool changed = !animations_ && SnapFocus();
        return Input::Tick(seconds) || changed;
    }

    void Paint(xgui::Renderer& renderer, xgui::DrawList& draw, const xgui::StyleSnapshot& style) override {
        if (!animations_) SnapFocus();
        Input::Paint(renderer, draw, style);
    }

private:
    bool SnapFocus() {
        const float target = HasState(xgui::ControlState::Focused) ? 1.f : 0.f;
        const bool changed = focusM_.Value() != target;
        focusM_.Jump(target);
        return changed;
    }
    bool animations_ = true;
};

// 虚拟列表只保留刚离开的行和当前行的透明度，快速扫过时不积累动画。
template<class Key>
class HoverFade {
public:
    void Change(const Key& from, const Key& to, bool enabled) {
        if (!enabled) {
            Finish();
            return;
        }
        const float start = Opacity(to, false);
        outgoing_ = Opacity(from, true);
        incoming_ = start;
        previous_ = from;
        progress_.Jump(0.f);
        progress_.Set(1.f, .12f, xgui::curves::decelerateMin);
    }

    float Opacity(const Key& key, bool hot) const {
        if (progress_.Settled()) return hot ? 1.f : 0.f;
        if (hot) return xgui::Lerp(incoming_, 1.f, progress_.Value());
        return key == previous_ ? outgoing_ * (1.f - progress_.Value()) : 0.f;
    }

    bool Tick(float seconds) { return progress_.Tick(seconds); }
    void Finish() { progress_.Jump(1.f); }

private:
    Key previous_{};
    float incoming_ = 0.f, outgoing_ = 0.f;
    xgui::Motion progress_;
};

}
