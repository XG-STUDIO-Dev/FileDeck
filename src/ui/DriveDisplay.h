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

#include "main/LocalDirectory.h"

#include <xgui/DrawList.h>

#include <algorithm>
#include <cwchar>

namespace filedeck {

inline std::wstring SizeLabel(uint64_t bytes) {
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

inline std::wstring DriveSpace(const DriveInfo& drive, uint64_t total) {
    if (total) return SizeLabel(drive.freeBytes) + L" 可用，共 " + SizeLabel(total);
    switch (drive.state) {
    case DriveInfo::State::Network: return L"未查询网络驱动器容量";
    case DriveInfo::State::NoDisc: return L"光驱未就绪，请检查光盘";
    case DriveInfo::State::NotReady: return L"设备未就绪，请检查介质";
    default: return L"容量不可用";
    }
}

inline float DriveUsage(const DriveInfo& drive, uint64_t total) {
    return total ? 1.f - std::min(1.f, static_cast<float>(drive.freeBytes) / total) : -1.f;
}

inline void DrawDriveUsage(xgui::DrawList& dl, xgui::Rect track, float used, xgui::Color muted, xgui::Color accent) {
    if (used < 0 || track.w <= 0) return;
    dl.FillRound(track, 2, muted.WithAlpha(.18f));
    track.w *= used;
    if (track.w > 0) dl.FillRound(track, 2, used > .9f ? xgui::Color::Hex(0xFFE04B46) : accent);
}

} // namespace filedeck
