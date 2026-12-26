#pragma once

#include <windows.h>

#include <atomic>
#include <optional>
#include <string>
#include <thread>

namespace filedeck {

struct ShellTarget {
    std::wstring directory;
    std::wstring name; // 空名称表示当前目录的背景菜单。
    bool folder = false;
};

enum class MenuResult { Cancel, Fallback, Open, Rename, Recycle, NewFolder, Refresh, Invoked, Failed };

class ShellMenu {
public:
    ShellMenu(HWND owner, UINT ready, UINT finished);
    ~ShellMenu();

    bool Begin(ShellTarget target, bool extended);
    HMENU Ready() const;
    std::optional<LRESULT> Forward(UINT message, WPARAM wp, LPARAM lp) const;
    void Choose(UINT id, POINT screen, bool shift, bool ctrl);
    MenuResult Finish();

private:
    void Run(std::stop_token stop);

    HWND owner_;
    UINT ready_, finished_;
    HANDLE wake_ = nullptr;
    // 每个阶段只有一方持有数据；UI 在 Ready 期间借用菜单，Choose 后归还给 STA。
    enum class Stage { Idle, Loading, Ready, Chosen, Finished };
    std::atomic<Stage> stage_ = Stage::Idle;
    ShellTarget target_;
    bool extended_ = false;
    HMENU menu_ = nullptr;
    HWND relay_ = nullptr;
    UINT command_ = 0;
    POINT screen_{};
    bool shift_ = false, ctrl_ = false;
    MenuResult result_ = MenuResult::Cancel;
    std::jthread worker_;
};

}
