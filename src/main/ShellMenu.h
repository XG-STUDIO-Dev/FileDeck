#pragma once

#include "main/LocalDirectory.h"

#include <windows.h>

#include <atomic>
#include <deque>
#include <mutex>
#include <thread>

namespace filedeck {

HRESULT ShellUndo(HWND owner, const std::wstring& directory, bool invoke, std::wstring& label);

struct ShellTarget {
    std::wstring directory;
    std::vector<Row> rows; // 空集合表示当前目录的背景菜单。
};

struct ShellEntry {
    std::wstring title; // 空标题表示分隔线。
    UINT command = 0;
    UINT submenu = 0;
    bool enabled = true;
    bool checked = false;
    std::wstring shortcut;
    std::vector<uint32_t> icon;
};

struct ShellRequest {
    enum Kind { Load, Expand, Choose, Cancel } kind;
    uint64_t session;
    UINT id = 0;
    ShellTarget target;
    POINT screen{};
    bool shift = false, ctrl = false;
};

struct ShellUpdate {
    enum Kind { Items, Invoked, Failed } kind;
    uint64_t session;
    UINT parent = 0;
    std::vector<ShellEntry> items;
    std::wstring directory;
};

class ShellMenu {
public:
    ShellMenu(HWND owner, UINT notify);
    ~ShellMenu();

    void Post(ShellRequest request);
    std::deque<ShellUpdate> Take();

private:
    void Run(std::stop_token stop);

    HWND owner_;
    UINT notify_;
    HANDLE wake_ = nullptr;
    std::atomic<uint64_t> loading_ = 0;
    std::mutex mutex_;
    std::deque<ShellRequest> requests_;
    std::deque<ShellUpdate> updates_;
    std::jthread worker_;
};

}
