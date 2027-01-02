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

#ifdef _WIN32
#include <windows.h>
#else
#include "linux/Compat.h"
#include <functional>
#endif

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

#ifdef _WIN32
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
#else
class ShellMenu {
public:
    explicit ShellMenu(std::function<void()> notify = {});
    ~ShellMenu();

    void Post(ShellRequest request);
    std::deque<ShellUpdate> Take();

private:
    std::function<void()> notify_;
    std::mutex mutex_;
    std::deque<ShellUpdate> updates_;
    ShellTarget target_;
};
#endif

}
