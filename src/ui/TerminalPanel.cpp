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

#include "ui/TerminalPanel.h"

#include "main/TerminalProcess.h"
#include "ui/ActionRegistry.h"

#ifndef _WIN32
#include "linux/Compat.h"
#endif

// Windows SDK 的 rpcndr.h 会把 small 定义成 char，和 libvterm 的位域字段冲突。
#ifdef small
#undef small
#endif
#include <vterm.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cwchar>
#include <cstring>
#include <deque>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace filedeck {
namespace {

using namespace xgui;

constexpr size_t kMaxHistory = 2000;
constexpr float kPadX = 8.f;
constexpr float kPadY = 6.f;
constexpr float kScrollbarW = 16.f;

struct HistLine {
    std::vector<VTermScreenCell> cells;
};

struct TerminalTheme {
    Color bg;
    Color fg;
    Color ansi[16];
};

const TerminalTheme& ThemeOf(bool dark) {
    static const TerminalTheme light{Color::Hex(0xFFFFFFFF), Color::Hex(0xFF1B1B1B),
        {Color::Hex(0xFF1F1F1F), Color::Hex(0xFFC42B1C), Color::Hex(0xFF0F7B0F), Color::Hex(0xFF9D5D00),
         Color::Hex(0xFF005FB8), Color::Hex(0xFF9600A4), Color::Hex(0xFF006D6D), Color::Hex(0xFF3B3B3B),
         Color::Hex(0xFF6E6E6E), Color::Hex(0xFFD13438), Color::Hex(0xFF107C10), Color::Hex(0xFF8A5A00),
         Color::Hex(0xFF0F6CBD), Color::Hex(0xFFA426A4), Color::Hex(0xFF007C7C), Color::Hex(0xFF000000)}};
    static const TerminalTheme darkTheme{Color::Hex(0xFF141414), Color::Hex(0xFFEBEBEB),
        {Color::Hex(0xFF0C0C0C), Color::Hex(0xFFC50F1F), Color::Hex(0xFF13A10E), Color::Hex(0xFFC19C00),
         Color::Hex(0xFF0037DA), Color::Hex(0xFF881798), Color::Hex(0xFF3A96DD), Color::Hex(0xFFCCCCCC),
         Color::Hex(0xFF767676), Color::Hex(0xFFE74856), Color::Hex(0xFF16C60C), Color::Hex(0xFFF9F1A5),
         Color::Hex(0xFF3B78FF), Color::Hex(0xFFB4009E), Color::Hex(0xFF61D6D6), Color::Hex(0xFFF2F2F2)}};
    return dark ? darkTheme : light;
}

void AppendCodepoint(std::wstring& out, uint32_t cp) {
    if (cp == 0) return;
#ifdef _WIN32
    if (cp >= 0x10000 && cp <= 0x10FFFF) {
        cp -= 0x10000;
        out.push_back(static_cast<wchar_t>(0xD800 + (cp >> 10)));
        out.push_back(static_cast<wchar_t>(0xDC00 + (cp & 0x3FF)));
    } else {
        out.push_back(static_cast<wchar_t>(cp));
    }
#else
    if (cp <= 0x10FFFF) out.push_back(static_cast<wchar_t>(cp));
#endif
}

std::wstring DecodeUtf8(std::string_view bytes) {
    std::wstring out;
    size_t i = 0;
    while (i < bytes.size()) {
        const uint8_t c = static_cast<uint8_t>(bytes[i]);
        uint32_t cp = 0;
        size_t extra = 0;
        if (c < 0x80) { cp = c; extra = 0; }
        else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; extra = 1; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; extra = 2; }
        else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; extra = 3; }
        else { ++i; continue; }
        if (i + extra >= bytes.size()) break;
        bool ok = true;
        for (size_t k = 1; k <= extra; ++k) {
            const uint8_t cc = static_cast<uint8_t>(bytes[i + k]);
            if ((cc & 0xC0) != 0x80) { ok = false; break; }
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (ok) AppendCodepoint(out, cp);
        i += extra + 1;
    }
    return out;
}

struct CellStyle {
    uint32_t fg = 0, bg = 0;
    bool bold = false, underline = false, strike = false;
};

bool SameStyle(const CellStyle& a, const CellStyle& b) {
    return a.fg == b.fg && a.bg == b.bg && a.bold == b.bold && a.underline == b.underline && a.strike == b.strike;
}

}

struct TerminalPanel::Impl {
    struct SelPos { int line = 0, col = 0; };

    explicit Impl(std::function<void()> notify) : process(std::move(notify)) {}

    TerminalProcess process;
    VTerm* vt = nullptr;
    VTermState* state = nullptr;
    VTermScreen* screen = nullptr;

    bool dark = false;
    bool animations = true;
    bool focused = false;
    bool started = false;
    bool pendingStart = false;
    std::wstring cwd;
    bool running = false;
    bool cursorVisible = true;
    bool dirty = true;

    xgui::Rect rect;
    float cellW = 0.f, cellH = 0.f;
    int cols = 0, rows = 0;
    int pixelCols = 0, pixelRows = 0;
    bool metricsReady = false;
    std::wstring monoFamily;
    std::wstring title;

    std::deque<HistLine> history;
    float scrollTarget = 0.f;
    float scrollPos = 0.f;
    int pushedSincePoll = 0;
    ULONGLONG nextAutoStartTick = 0;
    wchar_t pendingHigh = 0;

    SelPos selAnchor{}, selCaret{};
    bool selectionActive = false;
    bool selDragging = false;
    bool thumbDragging = false;
    bool scrollbarHover = false;
    float thumbGrabOffset = 0.f;

    std::unordered_map<std::wstring, uint32_t> textCache;
    uint32_t textEpoch = 0;

    void ComputeMetrics(Renderer& renderer) {
        if (metricsReady) return;
        monoFamily = renderer.HasFontFamily(L"Cascadia Mono") ? L"Cascadia Mono"
                     : renderer.HasFontFamily(L"Consolas") ? L"Consolas" : L"Courier New";
        TextSpec spec;
        spec.family = monoFamily;
        spec.size = 12.f;
        spec.lineHeight = 17.f;
        const uint32_t sample = renderer.AddText(L"MMMMMMMMMM", spec, 1e6f);
        const xgui::Rect bounds = renderer.TextBounds(sample);
        cellW = bounds.w > 0.f ? bounds.w / 10.f : 7.f;
        cellH = 17.f;
        metricsReady = true;
    }

    std::pair<int, int> GridFor(const xgui::Rect& r) const {
        if (r.Empty() || cellW <= 0.f || cellH <= 0.f) return {0, 0};
        const float availW = r.w - kPadX * 2.f - kScrollbarW;
        const int c = std::max(1, static_cast<int>(availW / cellW));
        const int rw = std::max(1, static_cast<int>((r.h - kPadY * 2.f) / cellH));
        return {c, rw};
    }

    static int ScreenDamage(VTermRect, void*) { return 1; }
    static int ScreenMoveRect(VTermRect, VTermRect, void*) { return 1; }
    static int ScreenMoveCursor(VTermPos, VTermPos, int, void*) { return 1; }
    static int ScreenBell(void*) { return 1; }
    static int ScreenResize(int, int, void*) { return 1; }
    static int ScreenPopLine(int, VTermScreenCell*, void*) { return 0; }
    static int ScreenClear(void* user) {
        auto* self = static_cast<Impl*>(user);
        self->history.clear();
        self->scrollTarget = self->scrollPos = 0.f;
        self->selectionActive = false;
        return 1;
    }
    static int ScreenPushLine(int cols, const VTermScreenCell* cells, void* user) {
        auto* self = static_cast<Impl*>(user);
        HistLine line;
        line.cells.assign(cells, cells + std::max(0, cols));
        self->history.push_back(std::move(line));
        size_t dropped = 0;
        while (self->history.size() > kMaxHistory) {
            self->history.pop_front();
            ++dropped;
        }
        if (dropped) {
            self->selAnchor.line = std::max(0, self->selAnchor.line - static_cast<int>(dropped));
            self->selCaret.line = std::max(0, self->selCaret.line - static_cast<int>(dropped));
        }
        ++self->pushedSincePoll;
        return 1;
    }
    static int ScreenSetProp(VTermProp prop, VTermValue* val, void* user) {
        auto* self = static_cast<Impl*>(user);
        if (prop == VTERM_PROP_CURSORVISIBLE) {
            self->cursorVisible = val->boolean != 0;
            self->dirty = true;
        } else if (prop == VTERM_PROP_TITLE) {
            if (val->string.initial) self->title.clear();
            self->title.append(DecodeUtf8(std::string_view(val->string.str, val->string.len)));
            self->dirty = true;
        }
        return 1;
    }
    static void Output(const char* s, size_t len, void* user) {
        static_cast<Impl*>(user)->process.Write(std::string_view(s, len));
    }

    void CreateVTerm(int newCols, int newRows) {
        DestroyVTerm();
        vt = vterm_new(newRows, newCols);
        if (!vt) return;
        vterm_set_utf8(vt, 1);
        state = vterm_obtain_state(vt);
        screen = vterm_obtain_screen(vt);
        static const VTermScreenCallbacks callbacks = {
            ScreenDamage, ScreenMoveRect, ScreenMoveCursor, ScreenSetProp, ScreenBell, ScreenResize,
            ScreenPushLine, ScreenPopLine, ScreenClear, nullptr};
        vterm_screen_set_callbacks(screen, &callbacks, this);
        vterm_screen_enable_altscreen(screen, 1);
        vterm_screen_reset(screen, 1);
        vterm_output_set_callback(vt, Output, this);
        cols = newCols;
        rows = newRows;
        title.clear();
        history.clear();
        scrollTarget = scrollPos = 0.f;
        pushedSincePoll = 0;
        cursorVisible = true;
        pendingHigh = 0;
        selectionActive = selDragging = thumbDragging = false;
    }

    void DestroyVTerm() {
        if (vt) vterm_free(vt);
        vt = nullptr;
        state = nullptr;
        screen = nullptr;
    }

    void ApplySize(int newCols, int newRows, bool resizeProcess) {
        if (newCols <= 0 || newRows <= 0) return;
        pixelCols = newCols;
        pixelRows = newRows;
        if (!started || !vt) return;
        if (newCols == cols && newRows == rows) return;
        cols = newCols;
        rows = newRows;
        vterm_set_size(vt, rows, cols);
        scrollTarget = scrollPos = 0.f;
        selectionActive = false;
        if (resizeProcess) process.Resize(cols, rows);
        dirty = true;
    }

    bool Start(Renderer& renderer, const std::wstring& directory) {
        if (started) return true;
        ComputeMetrics(renderer);
        auto [gc, gr] = GridFor(rect);
        if (gc <= 0 || gr <= 0) return false;
        CreateVTerm(gc, gr);
        if (!vt || !process.StartAsync(directory, gc, gr)) {
            DestroyVTerm();
            return false;
        }
        started = true;
        pendingStart = true;
        running = true;
        pixelCols = gc;
        pixelRows = gr;
        dirty = true;
        return true;
    }

    int MaxScroll() const { return static_cast<int>(history.size()); }

    xgui::Rect TrackRect() const {
        if (rect.Empty()) return {};
        return {rect.R() - 11.f, rect.y + 5.f, 7.f, std::max(0.f, rect.h - 10.f)};
    }

    float ThumbLength(const xgui::Rect& track) const {
        const float total = static_cast<float>(history.size() + std::max(1, rows));
        if (total <= 0.f || track.h <= 0.f) return track.h;
        return std::max(28.f, std::min(track.h, track.h * std::max(1, rows) / total));
    }

    xgui::Rect ThumbRect() const {
        const xgui::Rect track = TrackRect();
        const int maxS = MaxScroll();
        if (maxS <= 0 || track.Empty()) return {};
        const float len = ThumbLength(track);
        const float pos = std::clamp(scrollTarget / static_cast<float>(maxS), 0.f, 1.f);
        return {track.x, track.y + (1.f - pos) * (track.h - len), track.w, len};
    }

    std::pair<SelPos, SelPos> OrderedSel() const {
        auto keyOf = [](SelPos p) { return static_cast<long long>(p.line) * 1000000LL + p.col; };
        return keyOf(selAnchor) <= keyOf(selCaret) ? std::make_pair(selAnchor, selCaret)
                                                  : std::make_pair(selCaret, selAnchor);
    }

    bool HasSel() const {
        if (!selectionActive) return false;
        const auto [s, e] = OrderedSel();
        return s.line != e.line || s.col != e.col;
    }

    std::pair<int, int> PointToCell(const xgui::Point& p) const {
        const float originX = rect.x + kPadX;
        const float originY = rect.y + kPadY;
        const int total = std::max(1, static_cast<int>(history.size()) + rows);
        const float maxS = static_cast<float>(MaxScroll());
        const float topFloat = std::clamp(maxS - scrollPos, 0.f, static_cast<float>(total - 1));
        const int topLine = static_cast<int>(std::floor(topFloat));
        const float frac = topFloat - topLine;
        const int visRow = std::clamp(static_cast<int>(std::floor((p.y - originY + frac * cellH) / cellH)),
                                      0, std::max(0, rows - 1));
        const int col = std::clamp(static_cast<int>(std::floor((p.x - originX) / cellW)), 0, std::max(0, cols - 1));
        return {std::min(topLine + visRow, total - 1), col};
    }

    void ScrollBy(float lines) {
        const float maxS = static_cast<float>(MaxScroll());
        scrollTarget = std::clamp(scrollTarget + lines, 0.f, maxS);
        if (!animations) scrollPos = scrollTarget;
        dirty = true;
    }

    void SnapToBottom() {
        if (scrollTarget != 0.f || scrollPos != 0.f) dirty = true;
        scrollTarget = scrollPos = 0.f;
    }

    bool TickScroll(float dt) {
        const float maxS = static_cast<float>(MaxScroll());
        scrollTarget = std::clamp(scrollTarget, 0.f, maxS);
        if (thumbDragging) {
            if (scrollPos != scrollTarget) { scrollPos = scrollTarget; dirty = true; }
            return false;
        }
        if (std::abs(scrollTarget - scrollPos) <= 0.02f) {
            if (scrollPos != scrollTarget) { scrollPos = scrollTarget; dirty = true; }
            return false;
        }
        const float k = dt > 0.f ? 1.f - std::exp(-dt * 28.f) : 0.f;
        scrollPos += (scrollTarget - scrollPos) * k;
        dirty = true;
        return true;
    }

    Color ResolveColor(const VTermColor& c, bool foreground) const {
        const TerminalTheme& theme = ThemeOf(dark);
        if (foreground ? VTERM_COLOR_IS_DEFAULT_FG(&c) : VTERM_COLOR_IS_DEFAULT_BG(&c))
            return foreground ? theme.fg : theme.bg;
        if (VTERM_COLOR_IS_INDEXED(&c)) {
            if (c.indexed.idx < 16) return theme.ansi[c.indexed.idx];
            VTermColor rgb = c;
            vterm_screen_convert_color_to_rgb(screen, &rgb);
            return Color::Rgb(rgb.rgb.red, rgb.rgb.green, rgb.rgb.blue);
        }
        return Color::Rgb(c.rgb.red, c.rgb.green, c.rgb.blue);
    }

    CellStyle StyleOf(const VTermScreenCell& cell) const {
        const TerminalTheme& theme = ThemeOf(dark);
        Color fg = ResolveColor(cell.fg, true);
        Color bg = ResolveColor(cell.bg, false);
        bool bold = cell.attrs.bold != 0;
        if (bold && !cell.attrs.reverse && VTERM_COLOR_IS_INDEXED(&cell.fg) && cell.fg.indexed.idx < 8)
            fg = theme.ansi[cell.fg.indexed.idx + 8];
        if (cell.attrs.reverse) std::swap(fg, bg);
        if (cell.attrs.conceal) fg = bg;
        return CellStyle{fg.Key(), bg.Key(), bold, cell.attrs.underline != 0, cell.attrs.strike != 0};
    }

    uint32_t TextHandle(Renderer& renderer, const std::wstring& text, bool bold) {
        if (renderer.TextEpoch() != textEpoch || textCache.size() > 4096) {
            textCache.clear();
            textEpoch = renderer.TextEpoch();
        }
        std::wstring key;
        key.reserve(text.size() + 1);
        key.push_back(bold ? L'\x01' : L'\x02');
        key += text;
        if (const auto it = textCache.find(key); it != textCache.end()) return it->second;
        TextSpec spec;
        spec.family = monoFamily;
        spec.size = 12.f;
        spec.lineHeight = cellH;
        spec.weight = bold ? 700 : 400;
        const uint32_t handle = renderer.AddText(text, spec, 1e6f);
        textCache.emplace(std::move(key), handle);
        return handle;
    }

    bool Poll() {
        bool changed = false;
        std::string out = process.TakeOutput();
        if (vt && !out.empty()) {
            const int pushed = pushedSincePoll;
            pushedSincePoll = 0;
            vterm_input_write(vt, out.data(), out.size());
            vterm_screen_flush_damage(screen);
            if (scrollTarget > 0.f) {
                const float maxS = static_cast<float>(MaxScroll());
                scrollTarget = std::clamp(scrollTarget + pushed, 0.f, maxS);
                scrollPos = std::clamp(scrollPos + pushed, 0.f, maxS);
            }
            changed = true;
        }
        const bool nowRunning = process.Running() || (pendingStart && process.Starting());
        if (nowRunning != running) {
            running = nowRunning;
            changed = true;
        }
        if (pendingStart && process.Started()) pendingStart = false;
        if (pendingStart && !process.Starting() && !process.Started()) {
            // 后台启动失败：回到未启动状态，由下一帧按重试间隔重新拉起。
            pendingStart = false;
            started = false;
            running = false;
            nextAutoStartTick = GetTickCount64() + 2000;
            changed = true;
        }
        if (changed) dirty = true;
        return changed;
    }

    bool Char(wchar_t ch) {
        if (!vt) return true;
        if (ch >= 0xD800 && ch <= 0xDBFF) {
            pendingHigh = ch;
            return true;
        }
        uint32_t cp = ch;
        if (ch >= 0xDC00 && ch <= 0xDFFF) {
            if (!pendingHigh) return true;
            cp = 0x10000 + ((static_cast<uint32_t>(pendingHigh) - 0xD800) << 10) + (static_cast<uint32_t>(ch) - 0xDC00);
            pendingHigh = 0;
        } else {
            pendingHigh = 0;
        }
        selectionActive = false;
        SnapToBottom();
        dirty = true;
        if (!process.Running()) return true;
        if (cp == '\r') vterm_keyboard_key(vt, VTERM_KEY_ENTER, VTERM_MOD_NONE);
        else if (cp == '\b' || cp == 127) vterm_keyboard_key(vt, VTERM_KEY_BACKSPACE, VTERM_MOD_NONE);
        else if (cp == '\t') vterm_keyboard_key(vt, VTERM_KEY_TAB, VTERM_MOD_NONE);
        else if (cp == 27) vterm_keyboard_key(vt, VTERM_KEY_ESCAPE, VTERM_MOD_NONE);
        else if (cp > 0 && cp < 32) vterm_keyboard_unichar(vt, cp + 0x60, VTERM_MOD_CTRL);
        else if (cp >= 32) vterm_keyboard_unichar(vt, cp, VTERM_MOD_NONE);
        return true;
    }

    bool KeyDown(int key, int modifiers) {
        if (!vt || !process.Running()) return true;
        const bool shiftOnly = (modifiers & shortcut::Shift) && !(modifiers & (shortcut::Ctrl | shortcut::Alt));
        if (shiftOnly && key == VK_PRIOR) { ScrollBy(-static_cast<float>(std::max(1, rows - 1))); return true; }
        if (shiftOnly && key == VK_NEXT) { ScrollBy(static_cast<float>(std::max(1, rows - 1))); return true; }
        VTermModifier mod = VTERM_MOD_NONE;
        if (modifiers & shortcut::Shift) mod = static_cast<VTermModifier>(mod | VTERM_MOD_SHIFT);
        if (modifiers & shortcut::Alt) mod = static_cast<VTermModifier>(mod | VTERM_MOD_ALT);
        if (modifiers & shortcut::Ctrl) mod = static_cast<VTermModifier>(mod | VTERM_MOD_CTRL);
        VTermKey mapped = VTERM_KEY_NONE;
        switch (key) {
        case VK_UP: mapped = VTERM_KEY_UP; break;
        case VK_DOWN: mapped = VTERM_KEY_DOWN; break;
        case VK_LEFT: mapped = VTERM_KEY_LEFT; break;
        case VK_RIGHT: mapped = VTERM_KEY_RIGHT; break;
        case VK_INSERT: mapped = VTERM_KEY_INS; break;
        case VK_DELETE: mapped = VTERM_KEY_DEL; break;
        case VK_HOME: mapped = VTERM_KEY_HOME; break;
        case VK_END: mapped = VTERM_KEY_END; break;
        case VK_PRIOR: mapped = VTERM_KEY_PAGEUP; break;
        case VK_NEXT: mapped = VTERM_KEY_PAGEDOWN; break;
        default:
            if (key >= VK_F1 && key <= VK_F12) mapped = static_cast<VTermKey>(VTERM_KEY_FUNCTION(key - VK_F1 + 1));
            break;
        }
        if (mapped != VTERM_KEY_NONE) {
            vterm_keyboard_key(vt, mapped, mod);
            selectionActive = false;
            SnapToBottom();
            dirty = true;
        }
        return true;
    }

    bool Paste(const std::wstring& text) {
        if (!vt || !process.Running() || text.empty()) return false;
        selectionActive = false;
        vterm_keyboard_start_paste(vt);
        for (size_t i = 0; i < text.size(); ++i) {
            wchar_t ch = text[i];
            if (ch == L'\r') continue;
            if (ch == L'\n') {
                vterm_keyboard_key(vt, VTERM_KEY_ENTER, VTERM_MOD_NONE);
                continue;
            }
            if (ch >= 0xD800 && ch <= 0xDBFF && i + 1 < text.size() && text[i + 1] >= 0xDC00 && text[i + 1] <= 0xDFFF) {
                const uint32_t cp = 0x10000 + ((static_cast<uint32_t>(ch) - 0xD800) << 10) +
                                    (static_cast<uint32_t>(text[i + 1]) - 0xDC00);
                vterm_keyboard_unichar(vt, cp, VTERM_MOD_NONE);
                ++i;
                continue;
            }
            vterm_keyboard_unichar(vt, static_cast<uint32_t>(ch), VTERM_MOD_NONE);
        }
        vterm_keyboard_end_paste(vt);
        SnapToBottom();
        dirty = true;
        return true;
    }

    void GetLine(int logical, std::vector<VTermScreenCell>& out) const {
        out.assign(static_cast<size_t>(cols), VTermScreenCell{});
        if (logical < 0) return;
        if (logical < static_cast<int>(history.size())) {
            const auto& cells = history[logical].cells;
            const size_t n = std::min(cells.size(), static_cast<size_t>(cols));
            for (size_t i = 0; i < n; ++i) out[i] = cells[i];
            return;
        }
        const int screenRow = logical - static_cast<int>(history.size());
        if (!screen || screenRow < 0 || screenRow >= rows) return;
        for (int col = 0; col < cols; ++col) vterm_screen_get_cell(screen, VTermPos{screenRow, col}, &out[col]);
    }

    std::wstring SelectedText() const {
        if (!HasSel()) return {};
        const auto [s, e] = OrderedSel();
        const int maxLine = static_cast<int>(history.size()) + std::max(0, rows - 1);
        const int last = std::min(e.line, maxLine);
        std::wstring result;
        bool firstLine = true;
        std::vector<VTermScreenCell> line;
        for (int l = s.line; l <= last; ++l) {
            if (l < 0) continue;
            GetLine(l, line);
            const int c0 = std::clamp(l == s.line ? s.col : 0, 0, cols);
            const int c1 = std::clamp(l == e.line ? e.col : cols, c0, cols);
            std::wstring part;
            for (int c = c0; c < c1; ++c) {
                if (line[c].width == 0) continue;
                AppendCodepoint(part, line[c].chars[0] ? line[c].chars[0] : ' ');
            }
            while (!part.empty() && (part.back() == L' ' || part.back() == L'\t')) part.pop_back();
            if (!firstLine) result += L"\r\n";
            firstLine = false;
            result += part;
        }
        return result;
    }

    bool CopySelection() {
        const std::wstring text = SelectedText();
        if (text.empty()) return false;
#ifdef _WIN32
        if (!OpenClipboard(nullptr)) return false;
        const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
        HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
        bool ok = false;
        if (mem) {
            if (void* dst = GlobalLock(mem)) {
                std::memcpy(dst, text.c_str(), bytes);
                GlobalUnlock(mem);
                EmptyClipboard();
                if (SetClipboardData(CF_UNICODETEXT, mem)) ok = true;
            }
        }
        if (!ok && mem) GlobalFree(mem);
        CloseClipboard();
        return ok;
#else
        xgui::SetClipboardText(text);
        return true;
#endif
    }

    void SelectWordAt(int lineNo, int colNo) {
        std::vector<VTermScreenCell> line;
        GetLine(lineNo, line);
        auto isSpace = [](const VTermScreenCell& c) {
            return c.width == 0 || c.chars[0] == 0 || c.chars[0] == L' ' || c.chars[0] == L'\t';
        };
        int a = std::clamp(colNo, 0, std::max(0, cols - 1));
        int b = a;
        if (!isSpace(line[a])) {
            while (a > 0 && !isSpace(line[a - 1])) --a;
            while (b < cols - 1 && !isSpace(line[b + 1])) ++b;
        }
        selAnchor = {lineNo, a};
        selCaret = {lineNo, std::min(cols, b + 1)};
        selectionActive = true;
        dirty = true;
    }

    bool PointerDown(const xgui::Point& p, bool doubleClick) {
        const xgui::Rect thumb = ThumbRect();
        const xgui::Rect track = TrackRect();
        if (!thumb.Empty() && thumb.Inflate(3.f).Contains(p)) {
            thumbDragging = true;
            thumbGrabOffset = p.y - thumb.y;
            dirty = true;
            return true;
        }
        if (!thumb.Empty() && xgui::Rect(track.x - 4.f, track.y, track.w + 10.f, track.h).Contains(p)) {
            ScrollBy(static_cast<float>(p.y < thumb.y ? -std::max(1, rows - 1) : std::max(1, rows - 1)));
            return true;
        }
        if (!rect.Contains(p) || p.x >= track.x - 2.f) return false;
        const auto [lineNo, colNo] = PointToCell(p);
        if (doubleClick) {
            SelectWordAt(lineNo, colNo);
        } else {
            selAnchor = selCaret = {lineNo, colNo};
            selectionActive = true;
            selDragging = true;
            dirty = true;
        }
        return true;
    }

    bool PointerMove(const xgui::Point& p) {
        if (thumbDragging) {
            const xgui::Rect track = TrackRect();
            const float len = ThumbLength(track);
            const float travel = std::max(1.f, track.h - len);
            const float ratio = std::clamp((p.y - thumbGrabOffset - track.y) / travel, 0.f, 1.f);
            const float maxS = static_cast<float>(MaxScroll());
            scrollTarget = (1.f - ratio) * maxS;
            scrollPos = scrollTarget;
            dirty = true;
            return true;
        }
        if (selDragging) {
            const auto [lineNo, colNo] = PointToCell(p);
            selCaret = {lineNo, colNo};
            dirty = true;
            return true;
        }
        const bool overThumb = ThumbRect().Inflate(3.f).Contains(p) || TrackRect().Contains(p);
        if (overThumb != scrollbarHover) {
            scrollbarHover = overThumb;
            dirty = true;
        }
        return false;
    }

    void PointerUp() {
        if (!selDragging && !thumbDragging) return;
        selDragging = false;
        thumbDragging = false;
        if (!HasSel()) selectionActive = false;
        dirty = true;
    }

    void Paint(Renderer& renderer, DrawList& dl) {
        if (rect.Empty()) return;
        if (!started && GetTickCount64() >= nextAutoStartTick) {
            if (!Start(renderer, cwd)) nextAutoStartTick = GetTickCount64() + 2000;
        }
        if (!metricsReady) return;
        const TerminalTheme& theme = ThemeOf(dark);
        dl.FillRound(rect, 4, theme.bg);
        if (!vt) return;
        dl.PushClip(rect);
        const float originX = rect.x + kPadX;
        const float originY = rect.y + kPadY;
        const int total = static_cast<int>(history.size()) + rows;
        const int maxS = std::max(0, total - rows);
        scrollPos = std::clamp(scrollPos, 0.f, static_cast<float>(maxS));
        const float topFloat = static_cast<float>(maxS) - scrollPos;
        const int topLine = static_cast<int>(std::floor(topFloat));
        const float frac = topFloat - topLine;
        const bool selOn = HasSel();
        const auto [selS, selE] = OrderedSel();
        const Color selColor = Color::Hex(0xFF0F6CBD).WithAlpha(dark ? .34f : .24f);
        std::vector<VTermScreenCell> line;
        const uint32_t defaultBg = theme.bg.Key();
        for (int vis = 0; vis <= rows; ++vis) {
            const int logical = topLine + vis;
            if (logical < 0 || logical >= total) break;
            GetLine(logical, line);
            const float rowY = originY - frac * cellH + vis * cellH;
            int col = 0;
            while (col < cols) {
                const VTermScreenCell& cell = line[col];
                if (cell.width == 0) { ++col; continue; }
                const CellStyle style = StyleOf(cell);
                const int runStart = col;
                int runCols = 0;
                std::wstring text;
                while (col < cols) {
                    const VTermScreenCell& cc = line[col];
                    if (cc.width == 0) break;
                    if (!SameStyle(StyleOf(cc), style)) break;
                    AppendCodepoint(text, cc.chars[0] ? cc.chars[0] : ' ');
                    const int width = cc.width == 2 ? 2 : 1;
                    if (width == 2) text.push_back(L' ');
                    col += width;
                    runCols += width;
                }
                if (runCols <= 0) { ++col; continue; }
                const float runX = originX + runStart * cellW;
                const float runW = runCols * cellW;
                if (style.bg != defaultBg) dl.FillRect({runX, rowY, runW, cellH}, Color::Hex(style.bg));
                const bool visible = text.find_first_not_of(L' ') != std::wstring::npos;
                if (visible) {
                    const uint32_t handle = TextHandle(renderer, text, style.bold);
                    const xgui::Rect bounds = renderer.TextBounds(handle);
                    dl.Text(handle, {runX, rowY, bounds.w + 2.f, cellH}, Color::Hex(style.fg));
                }
                if (style.underline) dl.FillRect({runX, rowY + cellH - 2.f, runW, 1.f}, Color::Hex(style.fg));
                if (style.strike) dl.FillRect({runX, rowY + cellH * .55f, runW, 1.f}, Color::Hex(style.fg));
            }
            if (selOn && logical >= selS.line && logical <= selE.line) {
                const int sc = logical == selS.line ? std::clamp(selS.col, 0, cols) : 0;
                const int ec = logical == selE.line ? std::clamp(selE.col, 0, cols) : cols;
                if (ec > sc) dl.FillRect({originX + sc * cellW, rowY, (ec - sc) * cellW, cellH}, selColor);
            }
        }
        if (scrollPos <= 0.01f && cursorVisible && state && running) {
            VTermPos cursor{};
            vterm_state_get_cursorpos(state, &cursor);
            if (cursor.row >= 0 && cursor.row < rows && cursor.col >= 0 && cursor.col < cols) {
                const xgui::Rect caret{originX + cursor.col * cellW, originY + cursor.row * cellH, cellW, cellH};
                if (focused) dl.FillRect(caret, Color::Hex(0xFF0F6CBD).WithAlpha(.42f));
                else dl.StrokeRound(caret, 0.f, 1.f, Color::Hex(0xFF0F6CBD).WithAlpha(.7f));
            }
        }
        const xgui::Rect thumb = ThumbRect();
        if (!thumb.Empty()) {
            const xgui::Rect track = TrackRect();
            dl.FillRound(track, track.w * .5f, theme.ansi[7].WithAlpha(dark ? .10f : .08f));
            Color tc = theme.ansi[7];
            float alpha = (thumbDragging || scrollbarHover) ? .85f : .5f;
            if (thumbDragging) tc = Color::Hex(0xFF0F6CBD);
            dl.FillRound(thumb, thumb.w * .5f, tc.WithAlpha(alpha));
        }
        dl.PopClip();
        dirty = false;
    }

    std::wstring ScreenText() const {
        std::wstring out;
        if (!vt) return out;
        std::vector<VTermScreenCell> line;
        for (int r = 0; r < rows; ++r) {
            GetLine(static_cast<int>(history.size()) + r, line);
            std::wstring text;
            for (int c = 0; c < cols; ++c) {
                if (line[c].width == 0) continue;
                AppendCodepoint(text, line[c].chars[0] ? line[c].chars[0] : ' ');
            }
            while (!text.empty() && text.back() == L' ') text.pop_back();
            out += text;
            if (r + 1 < rows) out.push_back(L'\n');
        }
        return out;
    }
};

TerminalPanel::TerminalPanel(std::function<void()> notify) : impl_(std::make_unique<Impl>(std::move(notify))) {}

TerminalPanel::~TerminalPanel() {
    if (impl_) {
        impl_->process.Stop();
        impl_->DestroyVTerm();
    }
}

void TerminalPanel::SetAnimations(bool enabled) {
    impl_->animations = enabled;
    if (!enabled && impl_->scrollPos != impl_->scrollTarget) {
        impl_->scrollPos = impl_->scrollTarget;
        impl_->dirty = true;
    }
}

void TerminalPanel::SetDark(bool dark) {
    if (impl_->dark == dark) return;
    impl_->dark = dark;
    impl_->textCache.clear();
    impl_->dirty = true;
}

xgui::Color TerminalPanel::Background() const {
    return ThemeOf(impl_->dark).bg;
}

void TerminalPanel::SetRect(const xgui::Rect& content) {
    if (impl_->rect.x == content.x && impl_->rect.y == content.y && impl_->rect.w == content.w && impl_->rect.h == content.h)
        return;
    impl_->rect = content;
    impl_->dirty = true;
    if (impl_->metricsReady) {
        auto [gc, gr] = impl_->GridFor(content);
        if (gc > 0 && gr > 0) impl_->ApplySize(gc, gr, true);
    }
}

const xgui::Rect& TerminalPanel::Rect() const {
    return impl_->rect;
}

void TerminalPanel::SetFocused(bool focused) {
    focused_ = focused;
    if (impl_->focused == focused) return;
    impl_->focused = focused;
    impl_->dirty = true;
}

void TerminalPanel::SetCwd(const std::wstring& cwd) {
    cwd_ = cwd;
    impl_->cwd = cwd;
}

bool TerminalPanel::Start(xgui::Renderer& renderer) {
    impl_->nextAutoStartTick = 0;
    return impl_->Start(renderer, impl_->cwd);
}

void TerminalPanel::Restart() {
    impl_->process.Stop();
    impl_->DestroyVTerm();
    impl_->started = false;
    impl_->pendingStart = false;
    impl_->running = false;
    impl_->history.clear();
    impl_->textCache.clear();
    impl_->nextAutoStartTick = 0;
    impl_->scrollTarget = impl_->scrollPos = 0.f;
    impl_->dirty = true;
}

void TerminalPanel::Stop() {
    Restart();
}

bool TerminalPanel::Started() const { return impl_->started; }
bool TerminalPanel::Running() const { return impl_->running; }
int TerminalPanel::ExitCode() const { return impl_->process.ExitCode(); }

bool TerminalPanel::Poll() {
    return impl_->Poll();
}

bool TerminalPanel::KeyDown(int key, int modifiers) {
    return impl_->KeyDown(key, modifiers);
}

bool TerminalPanel::Char(wchar_t ch) {
    return impl_->Char(ch);
}

bool TerminalPanel::Paste(const std::wstring& text) {
    return impl_->Paste(text);
}

bool TerminalPanel::Wheel(float steps) {
    if (!impl_->vt) return false;
    impl_->ScrollBy(steps * 3.f);
    return true;
}

void TerminalPanel::ScrollLines(int lines) {
    impl_->ScrollBy(static_cast<float>(lines));
}

bool TerminalPanel::Tick(float dt) {
    return impl_->TickScroll(dt);
}

bool TerminalPanel::ConsumeDirty() {
    const bool d = impl_->dirty;
    impl_->dirty = false;
    return d;
}

bool TerminalPanel::PointerDown(const xgui::Point& p, bool doubleClick) {
    return impl_->PointerDown(p, doubleClick);
}

bool TerminalPanel::PointerMove(const xgui::Point& p) {
    return impl_->PointerMove(p);
}

void TerminalPanel::PointerUp(const xgui::Point&) {
    impl_->PointerUp();
}

void TerminalPanel::CancelPointer() {
    impl_->selDragging = false;
    impl_->thumbDragging = false;
}

bool TerminalPanel::HasSelection() const {
    return impl_->HasSel();
}

void TerminalPanel::ClearSelection() {
    impl_->selectionActive = false;
    impl_->selDragging = false;
    impl_->dirty = true;
}

std::wstring TerminalPanel::SelectedText() const {
    return impl_->SelectedText();
}

bool TerminalPanel::CopySelection() {
    return impl_->CopySelection();
}

void TerminalPanel::Paint(xgui::Renderer& renderer, xgui::DrawList& dl) {
    impl_->Paint(renderer, dl);
}

void TerminalPanel::SeedOffscreenTest(xgui::Renderer& renderer, const xgui::Rect& r, int lineCount, const std::string& tag) {
    impl_->process.Stop();
    // 首帧启动的 PowerShell 可能已写入清屏序列，避免下一次 Poll 冲掉测试内容。
    impl_->process.TakeOutput();
    impl_->pendingStart = false;
    impl_->rect = r;
    impl_->ComputeMetrics(renderer);
    const auto [gc, gr] = impl_->GridFor(r);
    impl_->CreateVTerm(gc, gr);
    impl_->started = true;
    impl_->running = false;
    impl_->pixelCols = gc;
    impl_->pixelRows = gr;
    std::string bytes;
    for (int i = 0; i < lineCount; ++i) {
        bytes += tag + "-" + (i < 10 ? std::string("0") : std::string()) + std::to_string(i) + " alpha beta gamma\r\n";
    }
    vterm_input_write(impl_->vt, bytes.data(), bytes.size());
    vterm_screen_flush_damage(impl_->screen);
    impl_->pushedSincePoll = 0;
    impl_->dirty = true;
}

float TerminalPanel::TestCellWidth() const { return impl_->cellW; }
float TerminalPanel::TestCellHeight() const { return impl_->cellH; }
size_t TerminalPanel::TestHistorySize() const { return impl_->history.size(); }
xgui::Rect TerminalPanel::TestThumbRect() const { return impl_->ThumbRect(); }
void TerminalPanel::SetTestRunning(bool r) { impl_->running = r; }

int TerminalPanel::Rows() const { return impl_->rows; }
int TerminalPanel::Cols() const { return impl_->cols; }
int TerminalPanel::ScrollOffset() const { return static_cast<int>(std::lround(impl_->scrollTarget)); }

std::wstring TerminalPanel::ScreenText() const {
    return impl_->ScreenText();
}

std::wstring TerminalPanel::StatusText() const {
    if (!impl_->started) return {};
    if (impl_->running) {
#ifdef _WIN32
        if (impl_->title.find(L"powershell.exe") != std::wstring::npos) return L"Windows PowerShell";
        return impl_->title.empty() ? L"Windows PowerShell" : impl_->title;
#else
        return impl_->title.empty() ? L"终端" : impl_->title;
#endif
    }
    const int code = impl_->process.ExitCode();
    return code >= 0 ? L"已退出 (" + std::to_wstring(code) + L")" : L"已退出";
}

}
