#pragma once

#include <xgui/DrawList.h>
#include <xgui/Renderer.h>

#include <functional>
#include <memory>
#include <string>

namespace filedeck {

struct TerminalTestAccess;

// 底部终端面板：ConPTY 会话接到 libvterm，屏幕网格按主题配色自绘。
// 输入经 libvterm 键盘层编码成 VT 序列，不手写转义表。
class TerminalPanel {
public:
    explicit TerminalPanel(std::function<void()> notify = {});
    ~TerminalPanel();
    TerminalPanel(const TerminalPanel&) = delete;
    TerminalPanel& operator=(const TerminalPanel&) = delete;

    void SetDark(bool dark);
    void SetAnimations(bool enabled);
    xgui::Color Background() const;
    void SetRect(const xgui::Rect& content);
    const xgui::Rect& Rect() const;
    void SetFocused(bool focused);
    bool Focused() const { return focused_; }
    void SetCwd(const std::wstring& cwd);

    // 按当前矩形和字体度量算出列行后启动 ConPTY；Paint 时若尚未启动也会自动调用。
    bool Start(xgui::Renderer& renderer);
    void Restart();
    void Stop();
    bool Started() const;
    bool Running() const;
    int ExitCode() const;

    bool Poll();
    bool KeyDown(int key, int modifiers);
    bool Char(wchar_t ch);
    bool Paste(const std::wstring& text);
    bool Wheel(float steps);
    void ScrollLines(int lines);
    bool Tick(float dt);
    bool ConsumeDirty();

    bool PointerDown(const xgui::Point& p, bool doubleClick = false);
    bool PointerMove(const xgui::Point& p);
    void PointerUp(const xgui::Point& p);
    void CancelPointer();

    bool HasSelection() const;
    void ClearSelection();
    std::wstring SelectedText() const;
    bool CopySelection();

    void Paint(xgui::Renderer& renderer, xgui::DrawList& dl);
    int Rows() const;
    int Cols() const;
    int ScrollOffset() const;
    std::wstring ScreenText() const;
    std::wstring StatusText() const;

private:
    friend struct TerminalTestAccess;
    void SeedOffscreenTest(xgui::Renderer& renderer, const xgui::Rect& r, int lineCount, const std::string& tag = "line");
    float TestCellWidth() const;
    float TestCellHeight() const;
    size_t TestHistorySize() const;
    xgui::Rect TestThumbRect() const;
    void SetTestRunning(bool r);

    bool focused_ = false;
    std::wstring cwd_;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}
