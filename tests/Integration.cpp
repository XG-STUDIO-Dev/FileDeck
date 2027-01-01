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

#include "main/Diagnostics.h"
#include "main/FileDrag.h"
#include "main/FileOperations.h"
#include "main/LocalDirectory.h"
#include "main/ShellIcons.h"
#include "main/ShellMenu.h"
#include "ui/FileView.h"
#include "ui/Workbench.h"

#include <xgcore/xgcore.h>
#include <xgui/Materials/Mica/Mica.h>
#include <xgui/Popup.h>
#include <process.h>
#include <shlobj.h>
#include <propkey.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <semaphore>
#include <stdexcept>

namespace {

using namespace filedeck;
using namespace std::chrono_literals;

void Check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

void TestLocal() {
    const auto modules = xgcore::Modules();
    for (const auto* name : {"xgfs", "xgwatch", "xgsecure", "xgcrash", "xgsystem", "xgwindow", "xgshell"}) {
        Check(std::find(modules.begin(), modules.end(), name) != modules.end(), name);
    }
    std::wstring dir;
    Check(xgfs::CreateTempDir(L".", dir), "create test directory");
    struct Cleanup {
        std::wstring path;
        ~Cleanup() { xgcrash::Shutdown(); xgfs::Remove(path, true); }
    } cleanup{dir};
    Check(InstallDiagnostics(xgfs::Join(dir, L"dumps")), "crash handler");
    Check(xgsecure::RandomHex(8).size() == 16, "session id");

    std::mutex mutex;
    std::condition_variable ready;
    LocalDirectory provider([&] {
        std::lock_guard lock(mutex);
        ready.notify_one();
    });
    auto waitFor = [&](auto matches) {
        std::unique_lock lock(mutex);
        const bool received = ready.wait_for(lock, 4s, [&] {
            auto result = provider.Take();
            if (result && result->path != kComputerPath) Check(result->sortedByName, "local snapshot sort contract");
            return result && result->complete && matches(*result);
        });
        Check(received, "timeout waiting for directory update");
    };
    provider.Open(dir);
    waitFor([&](const Listing& list) {
        return list.path == dir && list.watching && list.rows.size() == 1 && list.rows[0]->directory;
    });
    const auto source = xgfs::Join(dir, L"测试.txt");
    const auto dest = xgfs::Join(dir, L"renamed.txt");
    Check(xgfs::WriteFile(source, "hello"), "write");
    waitFor([](const Listing& list) { return list.rows.size() == 2 && list.rows[1]->size == 5; });
    Check(xgfs::WriteFile(source, "changed"), "modify");
    waitFor([](const Listing& list) { return list.rows.size() == 2 && list.rows[1]->size == 7; });
    Check(xgfs::Move(source, dest, false), "rename");
    waitFor([](const Listing& list) { return list.rows.size() == 2 && list.rows[1]->name == L"renamed.txt"; });
    const auto upper = xgfs::Join(dir, L"RENAMED.txt");
    Check(MoveFileW(dest.c_str(), upper.c_str()) != FALSE, "change case");
    waitFor([](const Listing& list) { return list.rows.size() == 2 && list.rows[1]->name == L"RENAMED.txt"; });
    const auto first = xgfs::Join(dir, L"alpha.txt");
    Check(xgfs::WriteFile(first, "sort"), "insert before existing file");
    const auto inOrder = [](const Listing& list) {
        return list.rows.size() == 3 && list.rows[0]->directory && list.rows[1]->name == L"alpha.txt" &&
               list.rows[2]->name == L"RENAMED.txt";
    };
    waitFor(inOrder);
    provider.Open(dir);
    waitFor(inOrder);
    Check(xgfs::Remove(first), "remove inserted file");
    Check(xgfs::Remove(upper), "remove");
    waitFor([](const Listing& list) { return list.rows.size() == 1; });
    provider.Open(source);
    waitFor([](const Listing& list) { return list.error != 0; });
    provider.Open(kComputerPath);
    waitFor([](const Listing& list) {
        if (list.path != kComputerPath || list.error || list.watching || list.rows.empty()) return false;
        for (const auto& row : list.rows) {
            if (!row->directory || !row->name.ends_with(L":\\") || !list.drives.contains(row->name) ||
                list.drives.at(row->name).title.empty()) return false;
        }
        return true;
    });
    provider.Open(dir);
    provider.Open(xgfs::Join(dir, L"dumps"));
    waitFor([](const Listing& list) { return !list.error && list.rows.empty() && list.path.ends_with(L"\\dumps"); });
}

void TestOperations() {
    for (auto name : {L"", L".", L"..", L"a\\b", L"../b", L"D:foo", L"f:stream", L"a*", L"\t",
                      L"foo.", L"foo ", L"CON.txt", L"nul", L"Aux .txt", L"lpt1", L"COM².log"})
        Check(!IsValidFileName(name), "invalid Windows name");
    Check(!IsValidFileName(std::wstring_view(L"a\0b", 3)) && !IsValidFileName(std::wstring(256, L'a')), "name limits");
    Check(IsValidFileName(L".git") && IsValidFileName(L"文件 夹") && IsValidFileName(L"compare.txt"), "legal names");

    std::wstring dir;
    Check(xgfs::CreateTempDir(L".", dir), "create operations directory");
    struct Cleanup {
        std::wstring path;
        ~Cleanup() { xgfs::Remove(path, true); }
    } cleanup{dir};
    std::mutex mutex;
    std::condition_variable ready;
    std::thread::id worker;
    FileOperationQueue queue([&] {
        std::lock_guard lock(mutex);
        worker = std::this_thread::get_id();
        ready.notify_one();
    });
    auto runRequest = [&](FileOperationRequest request) {
        const auto kind = request.kind;
        request.origin = 42;
        queue.Enqueue(std::move(request));
        std::unique_lock lock(mutex);
        Check(ready.wait_for(lock, 5s, [&] { return worker != std::thread::id{}; }), "operation timeout");
        Check(worker != std::this_thread::get_id(), "operation must run in background");
        worker = {};
        auto results = queue.Take();
        Check(results.size() == 1 && results.front().request.kind == kind &&
              results.front().request.origin == 42 && queue.Take().empty(), "take once with original owner");
        return std::move(results.front());
    };
    auto run = [&](FileOperationKind kind, std::vector<std::wstring> names = {}, std::wstring target = {}) {
        return runRequest({kind, dir, std::move(names), std::move(target)});
    };
    using enum FileOperationKind;
    Check(xgfs::WriteFile(xgfs::Join(dir, L"新建文件夹"), "existing"), "occupy folder name");
    auto folder = run(NewFolder);
    Check(folder.error.empty() && folder.request.newName == L"新建文件夹 (2)" &&
          xgfs::IsDir(xgfs::Join(dir, folder.request.newName)), "avoid existing file");
    auto second = run(NewFolder);
    Check(second.error.empty() && second.request.newName == L"新建文件夹 (3)", "avoid existing folder");
    Check(run(Rename, {folder.request.newName}, L"项目").error.empty() &&
          xgfs::IsDir(xgfs::Join(dir, L"项目")), "shell rename directory");
    const auto source = xgfs::Join(dir, L"source.txt");
    Check(xgfs::WriteFile(source, "content"), "create rename source");
    std::string data;
    const auto copyDir = xgfs::Join(dir, L"复制目标");
    const auto moveDir = xgfs::Join(dir, L"移动目标");
    const auto sourceFolder = xgfs::Join(dir, L"源目录");
    const auto batchDir = xgfs::Join(dir, L"批量目标");
    Check(xgfs::EnsureDir(copyDir) && xgfs::EnsureDir(moveDir) &&
          xgfs::EnsureDir(xgfs::Join(sourceFolder, L"子目录")) && xgfs::EnsureDir(batchDir) &&
          xgfs::WriteFile(xgfs::Join(sourceFolder, L"子目录\\nested.txt"), "nested"),
          "create transfer directories");
    FileOperationRequest batch{Copy, batchDir};
    batch.sources = {source, sourceFolder};
    const auto batchResult = runRequest(std::move(batch));
    Check(batchResult.error.empty() &&
          xgfs::ReadFile(xgfs::Join(batchDir, L"source.txt"), data) && data == "content" &&
          xgfs::ReadFile(xgfs::Join(batchDir, L"源目录\\子目录\\nested.txt"), data) && data == "nested",
          "copy multiple files and directory");
    FileOperationRequest copy{Copy, copyDir};
    copy.sources = {source};
    Check(runRequest(std::move(copy)).error.empty() &&
          xgfs::ReadFile(xgfs::Join(copyDir, L"source.txt"), data) && data == "content", "copy file");
    FileOperationRequest move{Move, moveDir};
    move.sources = {xgfs::Join(copyDir, L"source.txt")};
    Check(runRequest(std::move(move)).error.empty() && !xgfs::Exists(xgfs::Join(copyDir, L"source.txt")) &&
          xgfs::ReadFile(xgfs::Join(moveDir, L"source.txt"), data) && data == "content", "move file");
    Check(!run(Rename, {L"source.txt"}, L"..\\escape.txt").error.empty(), "reject path as name");
    Check(!run(Rename, {L"source.txt"}, L"新建文件夹").error.empty(), "reject collision");
    Check(!run(Rename, {L"source.txt", L"项目"}, L"merged").error.empty(), "reject multi rename");
    Check(!run(Recycle, {L"source.txt", L".."}).error.empty() && xgfs::Exists(source), "validate whole batch first");
    Check(!run(Recycle, {L"source.txt", L"missing.txt"}).error.empty() && xgfs::Exists(source),
          "do not perform partially prepared recycle");
    Check(xgfs::ReadFile(xgfs::Join(dir, L"新建文件夹"), data) && data == "existing", "preserve collision");
    Check(run(Rename, {L"source.txt"}, L"笔记.txt").error.empty() && !xgfs::Exists(source) &&
          xgfs::ReadFile(xgfs::Join(dir, L"笔记.txt"), data) && data == "content", "shell rename file");
    Check(run(Rename, {L"笔记.txt"}, L"笔记.TXT").error.empty(), "case-only rename");
    WIN32_FIND_DATAW file{};
    const auto find = FindFirstFileW(xgfs::Join(dir, L"笔记.TXT").c_str(), &file);
    Check(find != INVALID_HANDLE_VALUE, "renamed file exists");
    FindClose(find);
    Check(std::wstring_view(file.cFileName) == L"笔记.TXT", "case changed on disk");
    Check(!run(Recycle, {L".."}).error.empty() && !run(Recycle, {L"missing.txt"}).error.empty(), "reject invalid recycle");
    Check(!runRequest({NewFolder, kRecycleBinPath}).error.empty() &&
          !runRequest({Purge, kRecycleBinPath, {L"笔记.TXT"}}).error.empty() &&
          !runRequest({Restore, dir, {L"笔记.TXT"}}).error.empty() && xgfs::Exists(xgfs::Join(dir, L"笔记.TXT")),
          "bin operations reject normal paths, names and missing shell identities");
    const auto content = xgfs::Join(dir, L"$Rtest.txt");
    const auto metadata = xgfs::Join(dir, L"$Itest.txt");
    Check(xgfs::WriteFile(content, "keep") && xgfs::WriteFile(metadata, "keep"), "create ordinary file pair");
    FileOperationRequest empty{Purge, kRecycleBinPath};
    empty.emptyRecycleBin = true;
    empty.recycled.push_back(std::make_shared<RecycleInfo>("test", dir, content, false));
    Check(!runRequest(empty).error.empty() && xgfs::Exists(content) && xgfs::Exists(metadata),
          "empty rejects file pairs outside the current user's recycle bin");
    Check(!run(Rename, {L"missing.txt"}, L"new.txt").error.empty(), "missing source");
}

void TestShellMenu() {
    const auto hwnd = CreateWindowExW(0, L"STATIC", L"", WS_OVERLAPPEDWINDOW, 0, 0, 640, 480,
                                     nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    Check(hwnd && !IsWindowVisible(hwnd), "hidden menu owner");
    std::wstring dir;
    Check(xgfs::CreateTempDir(L".", dir), "create menu directory");
    struct Cleanup {
        HWND hwnd;
        std::wstring path;
        ~Cleanup() { DestroyWindow(hwnd); xgfs::Remove(path, true); }
    } cleanup{hwnd, dir};
    Check(xgfs::WriteFile(xgfs::Join(dir, L"示例 文件.txt"), "filedeck"), "create menu file");
    Check(xgfs::EnsureDir(xgfs::Join(dir, L"项目")), "create menu folder");
    constexpr UINT ready = WM_APP + 42;
    ShellMenu menus(hwnd, ready);
    uint64_t session = 0;
    auto wait = [&](UINT parent = 0) -> ShellUpdate {
        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            if (msg.hwnd == hwnd && msg.message == ready) {
                for (auto& update : menus.Take()) {
                    if (update.session == session && update.parent == parent) return std::move(update);
                }
                continue;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        throw std::runtime_error("missing shell reply");
    };
    auto inspect = [&](std::vector<Row> rows, bool extended = false) {
        const auto start = std::chrono::steady_clock::now();
        menus.Post({ShellRequest::Load, ++session, 0, {dir, rows}, {}, extended});
        const auto response = wait();
        Check(response.kind == ShellUpdate::Items && !response.items.empty(), "shell menu unavailable");
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start);
        std::printf("%s (%lld ms):", rows.empty() ? "background" : rows.size() > 1 ? "multi" :
                    rows.front()->directory ? "folder" : "file", elapsed.count());
        for (const auto& entry : response.items) {
            if (entry.title.empty()) continue;
            Check((entry.command != 0) != (entry.submenu != 0), "ambiguous shell entry");
            Check(entry.title.find(L'\t') == std::wstring::npos, "separate shortcuts");
            if (rows.empty()) Check(entry.title != L"新建文件夹", "duplicate new folder");
            else Check(entry.title != L"删除" && entry.title != L"重命名", "duplicate local action");
            char utf8[4096]{};
            WideCharToMultiByte(CP_UTF8, 0, entry.title.c_str(), -1, utf8, sizeof(utf8), nullptr, nullptr);
            if (entry.enabled && entry.submenu && (entry.title == L"7-Zip" || entry.title == L"打开方式" ||
                                                   entry.title == L"发送到" || entry.title == L"新建")) {
                menus.Post({ShellRequest::Expand, session, entry.submenu});
                const auto child = wait(entry.submenu);
                std::printf(" [%zu]", child.items.size());
                Check(!child.items.empty(), "dynamic shell submenu");
            }
            std::printf(" %s%s |", utf8, entry.submenu ? " >" : "");
        }
        std::printf("\n");
        menus.Post({ShellRequest::Cancel, session});
    };
    const auto file = std::make_shared<Entry>(L"示例 文件.txt", 8, false);
    const auto folder = std::make_shared<Entry>(L"项目", 0, true);
    inspect({file});
    inspect({folder});
    inspect({});
    inspect({folder}, true);
    inspect({folder, file});
    menus.Post({ShellRequest::Load, ++session, 0, {dir, {folder}}});
    menus.Post({ShellRequest::Cancel, session});
    menus.Post({ShellRequest::Load, ++session, 0, {dir, {file}}});
    Check(!wait().items.empty(), "open again after cancellation");
    menus.Post({ShellRequest::Choose, session, 0});
    const auto failure = wait();
    Check(failure.kind == ShellUpdate::Failed && failure.directory == dir, "reject empty shell command");
    menus.Post({ShellRequest::Load, ++session, 0, {dir, {std::make_shared<Entry>(L"missing.txt", 0, false)}}});
    Check(wait().items.empty(), "missing item falls back");
    Check(!IsWindowVisible(hwnd) && xgfs::Exists(xgfs::Join(dir, L"示例 文件.txt")), "non-interactive menu test");
}

void CheckTheme(xgui::Renderer& renderer, bool dark) {
    std::vector<uint8_t> pixels;
    int w = 0, h = 0;
    Check(renderer.ReadPixels(&pixels, &w, &h) && w > 0 && h > 0, "read frame");
    Check(pixels[3] == 255 && (dark ? pixels[0] < 80 : pixels[0] > 200), "theme color");
}

Snapshot SampleDrives() {
    auto computer = std::make_shared<Listing>();
    computer->path = kComputerPath;
    computer->complete = true;
    constexpr uint64_t gb = 1ull << 30;
    computer->rows.push_back(std::make_shared<Entry>(L"C:\\", 256 * gb, true));
    computer->rows.push_back(std::make_shared<Entry>(L"D:\\", 1024 * gb, true));
    computer->drives.emplace(L"C:\\", DriveInfo{L"系统 (C:)", L"本地磁盘 · NTFS", 12 * gb});
    computer->drives.emplace(L"D:\\", DriveInfo{L"数据与项目长期备份 (D:)", L"本地磁盘 · NTFS", 420 * gb});
    return computer;
}

void CheckDriveLines(xgui::Renderer& renderer, xgui::Rect area) {
    std::vector<uint8_t> pixels;
    int w = 0, h = 0;
    Check(renderer.ReadPixels(&pixels, &w, &h), "read drive row");
    const auto px = [&](float v) { return static_cast<int>(std::round(v * renderer.Scale())); };
    const int left = px(area.x), right = px(area.R()), top = px(area.y), bottom = px(area.B());
    Check(left >= 0 && right <= w && top >= 0 && bottom <= h && !area.Empty(), "drive row visible");
    const auto* bg = &pixels[(top * w + left) * 4];
    int bands = 0, gap = px(2);
    for (int y = top; y < bottom; ++y) {
        ++gap;
        for (int x = left; x < right; ++x) {
            const auto* p = &pixels[(y * w + x) * 4];
            if (std::max({std::abs(p[0] - bg[0]), std::abs(p[1] - bg[1]), std::abs(p[2] - bg[2])}) < 32) continue;
            if (gap > px(2)) ++bands;
            gap = 0;
            break;
        }
    }
    Check(bands == 3, "drive name, free space and usage bar need separate lines");
}

void TestNavigation() {
    xgui::Renderer renderer;
    Check(renderer.InitOffscreen(840, 520), "navigation renderer");
    std::wstring opened;
    FileView view([&](std::wstring path) { opened = std::move(path); }, {},
                  [](FileOperationRequest) { Check(false, "unexpected file operation while navigating"); });
    auto show = [&](std::wstring path, bool complete = true) {
        auto snapshot = std::make_shared<Listing>();
        snapshot->path = std::move(path);
        snapshot->complete = complete;
        snapshot->rows.push_back(std::make_shared<Entry>(L"图片", 0, true));
        snapshot->rows.push_back(std::make_shared<Entry>(L"notes.txt", 21, false));
        view.Show(snapshot);
        view.Draw(renderer, renderer.ClientRect());
        opened.clear();
    };
    auto click = [&](float x) {
        view.Press({x, 50}, false);
        view.Release({x, 50});
    };
    auto type = [&](std::wstring_view text) {
        for (wchar_t ch : text) view.Char(ch);
    };
    auto edit = [&] {
        Check(view.KeyDown('L', shortcut::Ctrl) && view.FocusedInput() &&
              view.FocusedInput()->HasSelection(), "select address");
    };

    const std::wstring home = L"C:\\Projects\\Anvil";
    const std::wstring other = L"C:\\Projects\\文件 夹";
    Check(!view.KeyDown('L', shortcut::Ctrl), "address unavailable while starting");
    show(home);
    Check(view.KeyDown(VK_TAB), "focus toolbar button");
    view.Tick(.7f);
    Check(view.TooltipVisible(), "keyboard focus tooltip");
    Check(view.KeyDown(VK_ESCAPE) && !view.TooltipVisible(), "clear toolbar focus");
    xgui::PopupHost::Instance().Attach(&renderer, renderer.ClientRect());
    view.Press({20, 16}, false);
    view.Release({20, 16});
    Check(view.OpenMenuIndex() == 0 && xgui::PopupHost::Instance().Count() == 1, "open file menu");
    view.Draw(renderer, renderer.ClientRect());
    Check(xgui::PopupHost::Instance().Key(VK_DOWN), "menu keyboard navigation");
    Check(xgui::PopupHost::Instance().Key(VK_RETURN) && view.FocusedInput(), "menu opens address");
    xgui::PopupHost::Instance().CloseAll();
    view.Blur();
    Check(!view.KeyDown(VK_LEFT, shortcut::Alt) && !view.KeyDown('L'), "initial history");
    click(550);
    Check(view.FocusedInput() && view.FocusedInput()->Text() == home, "click breadcrumb space");
    view.KeyDown(VK_BACK);
    Check(view.KeyDown(VK_RETURN) && opened.empty(), "empty address stays put");
    type(L"discard");
    Check(view.KeyDown(VK_ESCAPE) && !view.FocusedInput() && opened.empty(), "cancel address");

    Check(view.KeyDown('F', shortcut::Ctrl), "focus filter");
    type(L"NOTES");
    Check(view.VisibleRows() == 1 && view.KeyDown(VK_F5) && opened == home, "refresh while filtering");
    show(home);
    Check(view.VisibleRows() == 1 && !view.KeyDown(VK_LEFT, shortcut::Alt), "refresh keeps filter and history");
    edit();
    type(L"../");
    view.FocusedInput()->SetComposition(L"wen");
    Check(view.KeyDown(VK_RETURN) && opened.empty(), "composition must not submit");
    view.FocusedInput()->CommitText(L"文件 夹");
    Check(view.KeyDown(VK_RETURN) && opened == other && !view.FocusedInput(), "relative address");
    show(other, false);
    Check(view.VisibleRows() == 2, "folder change clears filter");
    show(other);
    click(24);
    Check(opened == home, "back button");
    show(home);
    Check(!view.KeyDown(VK_LEFT, shortcut::Alt), "only one entry per folder visit");
    Check(view.KeyDown(VK_RIGHT, shortcut::Alt) && opened == other, "forward shortcut");
    show(other);
    Check(view.KeyDown(VK_LEFT, shortcut::Alt) && opened == home, "back shortcut");
    show(home);
    click(62);
    Check(opened == other, "forward button");
    show(other);
    Check(view.KeyDown(VK_LEFT, shortcut::Alt), "back before branching");
    show(home);
    edit();
    type(L"  \"D:\\Work Files\" ");
    Check(view.KeyDown(VK_RETURN) && opened == L"D:\\Work Files", "quoted absolute path");
    show(opened);
    Check(!view.KeyDown(VK_RIGHT, shortcut::Alt), "new branch discards forward history");
    const auto* crumbs = dynamic_cast<xgui::BreadcrumbBar*>(view.HitTest({186, 50}));
    Check(crumbs && crumbs->Items() == std::vector<std::wstring>{L"此电脑", L"D:\\", L"Work Files"},
          "computer, drive and directory breadcrumbs");
    click(crumbs->VisibleRectAt(1).CX());
    Check(opened == L"D:\\" && !view.FocusedInput(), "ancestor breadcrumb");
    show(opened);
    edit();
    type(L"E:");
    Check(view.KeyDown(VK_RETURN) && opened == L"E:\\", "drive root");
    show(L"\\\\host\\share\\folder");
    Check(view.KeyDown(VK_BACK) && opened == L"\\\\host\\share", "UNC parent");
    show(opened);
    Check(!view.KeyDown(VK_BACK), "stop at UNC share");

    show(home);
    edit();
    type(std::wstring(160, L'a'));
    view.Draw(renderer, renderer.ClientRect());
    const auto* input = view.FocusedInput();
    Check(input->Bounds().Contains({input->CaretRect().x, input->CaretRect().y}), "long path caret");
    click(input->Bounds().R() - 50);
    Check(input->Caret() > 120 && input->Caret() < 160, "click scrolled text");
    view.KeyDown(VK_HOME);
    view.Draw(renderer, renderer.ClientRect());
    Check(input->CaretRect().x >= input->Bounds().x && input->CaretRect().x < input->Bounds().x + 20,
          "return to path start");
    view.KeyDown(VK_END);
    view.Draw(renderer, renderer.ClientRect());
    Check(input->CaretRect().x < input->Bounds().R() && input->Bounds().R() - input->CaretRect().x < 20,
          "return to path end");
    view.Blur();
    Check(!view.FocusedInput() && opened.empty(), "blur cancels address");

    show(L"D:\\dev");
    Check(crumbs->Items() == std::vector<std::wstring>{L"此电脑", L"D:\\", L"dev"}, "local breadcrumb labels");
    Check(renderer.SavePng(L"computer-breadcrumb.png"), "computer breadcrumb preview");
    click(crumbs->VisibleRectAt(0).CX());
    Check(opened == kComputerPath && !view.FocusedInput(), "computer breadcrumb opens drive list");
    const auto computer = SampleDrives();
    auto showComputer = [&] {
        view.Show(computer);
        view.Draw(renderer, renderer.ClientRect());
        opened.clear();
    };
    showComputer();
    Check(crumbs->Items() == std::vector<std::wstring>{L"此电脑"} && !view.KeyDown(VK_BACK),
          "computer is the top of the local hierarchy");
    Check(renderer.SavePng(L"computer.png"), "computer page preview");
    Check(view.KeyDown(VK_DOWN) && view.ActionEnabled("file.open") && !view.ActionEnabled("folder.new") &&
          !view.ActionEnabled("file.rename") && !view.ActionEnabled("file.delete") && !view.ActionEnabled("file.cut"),
          "drive entries allow navigation only");
    edit();
    Check(view.FocusedInput()->Text() == L"此电脑", "virtual address has a readable label");
    view.KeyDown(VK_ESCAPE);
    Check(view.KeyDown(VK_LEFT, shortcut::Alt) && opened == L"D:\\dev", "back from computer");
    show(opened);
    Check(view.KeyDown(VK_RIGHT, shortcut::Alt) && opened == kComputerPath, "forward to computer");
    showComputer();
    Check(view.KeyDown(VK_F5) && opened == kComputerPath, "refresh computer");
    showComputer();
    view.SetFilter(L"数据");
    Check(view.VisibleRows() == 1 && view.VisibleRow(0)->name == L"D:\\", "filter drives by label");
    view.SetFilter({});
    view.Draw(renderer, renderer.ClientRect());
    view.Press({80, 185}, true);
    view.Release({80, 185});
    Check(opened == L"D:\\", "double click opens the actual drive root");
    show(opened);
    Check(view.KeyDown(VK_BACK) && opened == kComputerPath, "go up from drive root");
    showComputer();
    edit();
    type(L"C:\\Projects");
    Check(view.KeyDown(VK_RETURN) && opened == L"C:\\Projects", "absolute address from computer");
    show(opened);
    edit();
    type(L"此电脑");
    Check(view.KeyDown(VK_RETURN) && opened == kComputerPath, "typed computer address");
    for (const float width : {252.f, 420.f}) {
        view.SetFrame({0, 0, width, 520});
        show(L"D:\\dev\\projects\\work\\filedeck\\src");
        Check(crumbs->Folded() && crumbs->VisibleIndexAt(0) == 0, "narrow address keeps computer crumb");
        auto& popups = xgui::PopupHost::Instance();
        const float dots = crumbs->VisibleRectAt(0).R() + 27;
        click(dots);
        popups.Tick(.3f);
        auto* menu = dynamic_cast<xgui::Menu*>(popups.Top());
        Check(menu && !view.FocusedInput() && menu->Count() == crumbs->Items().size() - crumbs->VisibleCount(),
              "folded menu contains exactly the hidden segments");
        view.Draw(renderer, renderer.ClientRect());
        if (width == 420) Check(renderer.SavePng(L"breadcrumb-overflow.png"), "save folded path menu");
        Check(popups.Key(VK_ESCAPE) && opened.empty(), "dismiss without navigating");
        popups.Tick(.3f);
        click(dots);
        Check(popups.Key(VK_DOWN) && popups.Key(VK_DOWN) && popups.Key(VK_RETURN) && opened == L"D:\\dev",
              "folded ancestor uses the original absolute path");
        popups.Tick(.3f);
        show(opened);
        show(L"D:\\dev\\projects\\work\\filedeck\\src");
        click(crumbs->VisibleRectAt(0).CX());
        Check(opened == kComputerPath, "folded computer crumb opens drive list");
    }
    view.SetFrame({0, 0, 420, 520});
    for (const auto* root : {L"sftp://12/", L"github://org/repo@abc", L"\\\\host\\share\\"}) {
        const bool unc = std::wstring_view(root).starts_with(L"\\\\");
        show(root + std::wstring(unc ? L"long-directory\\nested\\another\\folder" :
            IsGitHubPath(root) ? L"/long-directory/nested/another/folder" : L"long-directory/nested/another/folder"));
        Check(crumbs->Folded(), "remote path folds");
        const bool head = crumbs->VisibleIndexAt(0) == 0;
        click(head ? crumbs->VisibleRectAt(0).R() + 27 : crumbs->Bounds().x + 11);
        auto& popups = xgui::PopupHost::Instance();
        Check(popups.Top() && popups.Key(VK_DOWN) && popups.Key(VK_RETURN), "choose remote ancestor");
        auto expected = std::wstring(root);
        if (head && !IsGitHubPath(root)) expected += L"long-directory";
        if (!head && unc) expected.pop_back();
        if (opened != expected)
            std::fprintf(stderr, "expected ancestor %ls, got %ls\n", expected.c_str(), opened.c_str());
        Check(opened == expected, "folded remote ancestor preserves provider and reference");
        popups.Tick(.3f);
    }
    std::wstring deep = L"C:\\project";
    for (int i = 0; i < 50; ++i) deep += L"\\layer-" + std::to_wstring(i);
    show(deep);
    click(crumbs->VisibleRectAt(0).R() + 27);
    auto& host = xgui::PopupHost::Instance();
    host.Tick(.3f);
    auto* menu = dynamic_cast<xgui::Menu*>(host.Top());
    Check(menu && menu->Count() > 45 && menu->Bounds().h <= renderer.ClientRect().h, "deep menu fits window");
    const auto point = xgui::Point{menu->Bounds().CX(), menu->Bounds().CY()};
    Check(menu->OnWheel(point, -3.f) && host.PointerDown(point, nullptr) && host.PointerUp(point) &&
          opened.starts_with(L"C:\\project\\layer-") && deep.starts_with(opened) && opened != deep,
          "wheel and pointer pick a hidden ancestor");
    host.Tick(.3f);
}

void TestLocations() {
    using State = DriveInfo::State;
    auto drives = std::make_shared<Listing>();
    drives->path = kComputerPath;
    drives->complete = true;
    auto addDrive = [&](std::wstring root, std::wstring title, std::wstring type, State state) {
        drives->rows.push_back(std::make_shared<Entry>(root, 0, true));
        drives->drives.emplace(root, DriveInfo{title, type, 0, state});
    };
    addDrive(L"E:\\", L"读卡器 (E:)", L"可移动磁盘", State::NotReady);
    addDrive(L"F:\\", L"光驱 (F:)", L"光驱", State::NoDisc);
    addDrive(L"Z:\\", L"网络驱动器 (Z:)", L"网络驱动器", State::Network);
    auto unplugged = std::make_shared<Listing>(*drives);
    unplugged->drives.erase(L"E:\\");
    unplugged->rows.erase(unplugged->rows.begin());
    auto empty = std::make_shared<Listing>();
    empty->path = kComputerPath;
    empty->complete = true;
    auto remote = std::make_shared<Listing>();
    remote->path = L"sftp://3/long-folder-name/projects/files";
    remote->complete = true;

    for (int dpi : {96, 120, 144, 192}) {
        xgui::Renderer renderer;
        const int width = dpi == 96 ? 840 : dpi == 120 ? 420 : 252;
        Check(renderer.InitOffscreen(MulDiv(width, dpi, 96), MulDiv(400, dpi, 96), static_cast<float>(dpi)),
              "scaled location renderer");
        const auto client = renderer.ClientRect();
        std::wstring opened;
        bool created = false;
        FileView view([&](std::wstring path) { opened = std::move(path); }, {}, [&](FileOperationRequest request) {
            Check(request.directory == L"C:\\local" && request.kind == FileOperationKind::NewFolder,
                  "unexpected write in read-only location");
            created = true;
        });
        view.SetDark(dpi == 120 || dpi == 192);
        auto show = [&](Snapshot snapshot) {
            opened.clear();
            view.Show(std::move(snapshot));
            view.Draw(renderer, client);
        };
        auto click = [&](xgui::Rect rect) {
            Check(!rect.Empty() && rect.x >= 0 && rect.R() <= client.R(), "location control fits");
            const auto dip = [dpi](float x) { return MulDiv(static_cast<int>(x), dpi, 96) * 96.f / dpi; };
            const xgui::Point p{dip(rect.CX()), dip(rect.CY())};
            view.Press(p, false);
            view.Release(p);
        };
        if (width < 460) {
            view.SetDisplaySettings({.fontSize = 18});
            show(SampleDrives());
            if (dpi == 144) Check(renderer.SavePng(L"computer-space-150.png"), "save narrow drive usage");
            auto* scroll = dynamic_cast<xgui::ScrollView*>(view.HitTest({100, 128}));
            auto* list = scroll ? dynamic_cast<xgui::VirtualList*>(scroll->Content()) : nullptr;
            Check(list != nullptr, "drive list visible");
            CheckDriveLines(renderer, {84, scroll->Bounds().y, client.w - 120, list->RowHeight() - 2});
            view.SetDisplaySettings({});
        }
        show(drives);
        if (dpi == 144) Check(renderer.SavePng(L"computer-devices-150.png"), "save narrow drive preview");
        Check(view.VisibleRows() == 3 && view.KeyDown(VK_DOWN) && view.KeyDown(VK_F5) &&
              opened == kComputerPath, "refresh with selected unready drive");
        show(unplugged);
        Check(view.VisibleRows() == 2 && !view.SelectedCount() && !view.KeyDown(VK_RETURN),
              "removed drive must not transfer selection to next drive");
        Check(view.KeyDown(VK_DOWN) && view.KeyDown(VK_RETURN) && opened == L"F:\\", "open optical drive root");
        for (const auto error : {ERROR_NOT_READY, ERROR_NO_MEDIA_IN_DRIVE, ERROR_BAD_NETPATH}) {
            auto failed = std::make_shared<Listing>();
            failed->path = error == ERROR_BAD_NETPATH ? L"Z:\\" : L"F:\\";
            failed->complete = true;
            failed->error = error;
            show(failed);
            Check(!view.ActionEnabled("folder.new") && view.ReadOnlyBadgeRect().Empty(), "failed drive actions");
            click(view.RetryRect());
            Check(opened == failed->path, "retry unavailable drive by its real root");
        }
        Check(view.KeyDown(VK_BACK) && opened == kComputerPath, "leave disconnected drive");
        for (float height : {232.f, 184.f}) {
            view.SetFrame({0, 0, client.w, height});
            show(empty);
            Check(view.EmptyActionRect().B() < height - 30, "refresh above status bar when terminal expanded");
            click(view.EmptyActionRect());
            Check(opened == kComputerPath, "refresh when no devices remain");
        }
        view.SetFrame(client);
        show(remote);
        const auto badge = view.ReadOnlyBadgeRect();
        Check(!badge.Empty() && badge.R() <= client.R() && !view.HitTest({badge.CX(), badge.CY()}),
              "read-only badge outside path and filter hit areas");
        if (dpi == 192) Check(renderer.SavePng(L"remote-empty-200.png"), "save dark remote preview");
        click(view.EmptyActionRect());
        Check(opened == remote->path, "remote empty action refreshes");
        auto files = std::make_shared<Listing>(*remote);
        files->rows.push_back(std::make_shared<Entry>(L"remote.txt", 10, false));
        show(files);
        Check(view.KeyDown(VK_DOWN) && view.SelectedCount() == 1, "select remote file");
        for (const auto* id : {"folder.new", "file.copy", "file.cut", "file.paste", "file.rename", "file.delete"})
            Check(!view.Invoke(id), "SFTP write and transfer actions disabled");
        using Mode = FileView::ViewMode;
        for (auto mode : {Mode::List, Mode::MediumIcons, Mode::LargeIcons, Mode::Details}) {
            view.SetViewMode(mode);
            show(files);
            Check(view.KeyDown('L', shortcut::Ctrl), "edit remote address");
            view.Draw(renderer, client);
            Check(view.FocusedInput() && view.FocusedInput()->Text() == remote->path, "preserve raw remote address");
            const auto address = view.FocusedInput()->Bounds();
            Check(address.Intersect(view.ReadOnlyBadgeRect()).Empty(), "badge clear of address");
            view.KeyDown(VK_ESCAPE);
            view.Draw(renderer, client);
            const auto* crumbs = dynamic_cast<xgui::BreadcrumbBar*>(view.HitTest({address.x + 18, address.CY()}));
            Check(crumbs && crumbs->VisibleIndexAt(0) == 0, "SFTP root stays visible at narrow widths");
            click(crumbs->VisibleRectAt(0));
            Check(opened == L"sftp://3/", "folded root returns to correct remote connection");
        }
        show(remote);
        Check(view.KeyDown('F', shortcut::Ctrl), "filter remote location");
        view.Char(L'x');
        view.Draw(renderer, client);
        Check(view.FocusedInput() && view.FocusedInput()->Bounds().Intersect(badge).Empty() &&
              view.EmptyActionRect().Empty(), "remote filter and read-only badge do not overlap");
        click(view.ClearFilterRect());
        Check(!view.ActionEnabled("folder.clearFilter"), "clear remote filter");
        show(drives);
        Check(view.ReadOnlyBadgeRect().Empty(), "read-only badge removed on local navigation");
        auto local = std::make_shared<Listing>();
        local->path = L"C:\\local";
        local->complete = local->watching = true;
        for (const auto height : {184.f, 232.f, 320.f, client.h}) {
            view.SetFrame({0, 0, client.w, height});
            show(local);
            const auto action = view.EmptyActionRect();
            const auto* list = dynamic_cast<xgui::ScrollView*>(view.HitTest({18, 120}));
            Check(list && action.y >= list->Bounds().y && action.B() <= list->Bounds().B() &&
                  action.x >= list->Bounds().x && action.R() <= list->Bounds().R(), "empty action fits above terminal");
            Check(view.DropAt({18, 120}).directory == local->path, "empty folder accepts a drop");
            if (height == client.h) {
                Check(std::abs(action.CX() - list->Bounds().CX()) < 1 && action.y > list->Bounds().CY(),
                      "center empty folder and place action under illustration");
                if (dpi == 120) Check(renderer.SavePng(L"empty-folder-dark-125.png"), "dark empty folder");
                if (dpi == 144) Check(renderer.SavePng(L"empty-folder-narrow-150.png"), "narrow empty folder");
            }
        }
        view.SetFilter(L"example");
        view.Draw(renderer, client);
        Check(view.EmptyActionRect().Empty() && !view.ClearFilterRect().Empty(), "filter replaces empty folder action");
        view.SetFilter({});
        show(local);
        click(view.EmptyActionRect());
        Check(created && opened.empty(), "empty local directory restores new folder action");
    }
}

std::shared_ptr<const RecycleInfo> ShellTestItem(const std::wstring& dir, const std::wstring& name) {
    using Microsoft::WRL::ComPtr;
    PIDLIST_ABSOLUTE root = nullptr;
    Check(SUCCEEDED(SHGetKnownFolderIDList(FOLDERID_RecycleBinFolder, KF_FLAG_DEFAULT, nullptr, &root)), "bin id");
    ComPtr<IShellFolder2> folder;
    const auto hr = SHBindToObject(nullptr, root, nullptr, IID_PPV_ARGS(&folder));
    ILFree(root);
    Check(SUCCEEDED(hr), "bind bin");
    ComPtr<IEnumIDList> items;
    Check(folder->EnumObjects(nullptr, SHCONTF_FOLDERS | SHCONTF_NONFOLDERS | SHCONTF_INCLUDEHIDDEN, &items) == S_OK &&
          items, "enumerate shell items");
    constexpr PROPERTYKEY fileName = INIT_PKEY_FileName;
    const PROPERTYKEY folderName{FMTID_Displaced, PID_DISPLACED_FROM};
    PITEMID_CHILD child = nullptr;
    while (items->Next(1, &child, nullptr) == S_OK) {
        const auto matches = [&](const PROPERTYKEY& key, const std::wstring& expected) {
            VARIANT value{};
            const bool match = SUCCEEDED(folder->GetDetailsEx(child, &key, &value)) && value.vt == VT_BSTR &&
                               value.bstrVal && !_wcsicmp(value.bstrVal, expected.c_str());
            VariantClear(&value);
            return match;
        };
        if (matches(fileName, name) && matches(folderName, dir)) {
            const std::string id(reinterpret_cast<const char*>(child), ILGetSize(child));
            ILFree(child);
            return std::make_shared<RecycleInfo>(id, dir);
        }
        ILFree(child);
    }
    return {};
}

void TestRecycleLive() {
    using enum FileOperationKind;
    using Item = std::shared_ptr<const RecycleInfo>;
    std::wstring dir;
    Check(xgfs::CreateTempDir(L".", dir), "create recycle test directory");
    struct Cleanup {
        std::wstring path;
        ~Cleanup() { xgfs::Remove(path, true); }
    } cleanup{dir};
    dir = xgfs::Normalize(dir);
    const auto token = xgsecure::RandomHex(12);
    Check(token.size() == 24, "unique recycle test name");
    std::printf("Recycle test batch: FileDeck-%s\n", token.c_str());
    std::fflush(stdout);
    const std::wstring stem = L"FileDeck-" + std::wstring(token.begin(), token.end());
    const auto name = stem + L".txt";
    const auto conflict = stem + L"-同名.txt";
    const auto locked = stem + L"-locked.txt";
    const auto fallback = stem + L"-shell.txt";
    const auto path = xgfs::Join(dir, name);
    const auto occupied = xgfs::Join(dir, conflict);
    const auto folder = xgfs::Join(dir, stem);
    std::binary_semaphore done(0);
    FileOperationQueue queue([&] { done.release(); });
    auto run = [&](FileOperationKind kind, std::vector<Item> selected = {}, bool empty = false) {
        FileOperationRequest request{kind, kind == Recycle ? dir : kRecycleBinPath};
        if (kind == Recycle) request.names = {name, stem, conflict, locked, fallback};
        for (const auto& item : selected)
            Check(item && _wcsicmp(item->folder.c_str(), dir.c_str()) == 0, "only operate on test items");
        request.recycled = std::move(selected);
        request.emptyRecycleBin = empty;
        queue.Enqueue(std::move(request));
        Check(done.try_acquire_for(90s), "recycle operation timeout");
        return queue.Take().front();
    };
    std::binary_semaphore ready(0);
    LocalDirectory provider([&] { ready.release(); });
    Check(xgfs::WriteFile(path, "content") && xgfs::WriteFile(occupied, "deleted") &&
          xgfs::WriteFile(xgfs::Join(dir, locked), "locked") && xgfs::WriteFile(xgfs::Join(dir, fallback), "test") &&
          CreateDirectoryW(folder.c_str(), nullptr) && xgfs::WriteFile(xgfs::Join(folder, L"nested.txt"), "nested") &&
          run(Recycle).error.empty() &&
          !xgfs::Exists(path) && !xgfs::Exists(folder) && !xgfs::Exists(occupied), "recycle temp files and folder");
    const auto scan = [&] {
        provider.Open(kRecycleBinPath);
        for (;;) {
            Check(ready.try_acquire_for(30s), "bin enumeration timeout");
            const auto list = provider.Take();
            Check(list && list->path == kRecycleBinPath && !list->error && list->sortedByName, "read sorted recycle bin");
            if (list->complete) return list;
        }
    };
    Item fileItem, folderItem, conflictItem, lockedItem, shellItem;
    const auto list = scan();
    std::printf("Unreadable records before fixture locks: %zu\n", list->unreadableRecycled);
    for (const auto& row : list->rows) {
        if (!row->name.starts_with(stem)) continue;
        const auto& data = list->recycled.at(row->recycleIndex);
        if (_wcsicmp(data->folder.c_str(), dir.c_str())) continue;
        Check(row->modified && !data->id.empty() && !data->parsingName.empty(), "recycle bin identity and date");
        if (row->name == name) {
            Check(!row->directory && row->size == 7, "recycled file metadata");
            fileItem = data;
        } else if (row->name == conflict) conflictItem = data;
        else if (row->name == locked) lockedItem = data;
        else if (row->name == fallback) shellItem = data;
        else if (row->name == stem) {
            Check(row->directory, "recycled folder metadata");
            folderItem = data;
        }
    }
    Check(fileItem && folderItem && conflictItem && lockedItem && shellItem && !lockedItem->shellIdentity,
          "find test items by exact original folder and name on a local volume");
    Check(xgfs::WriteFile(occupied, "new"), "create restore conflict");
    const auto restored = run(Restore, {fileItem, conflictItem});
    Check(restored.error.empty() && restored.completed == 2, "restore test files");
    std::string content;
    Check(xgfs::ReadFile(path, content) && content == "content", "restore data to original location");
    Check(xgfs::ReadFile(occupied, content) && content == "new", "preserve existing file");
    bool keptBoth = false;
    for (const auto& entry : std::filesystem::directory_iterator(dir))
        if (xgfs::ReadFile(entry.path().native(), content) && content == "deleted") keptBoth = true;
    Check(keptBoth, "restore collision with a new name");
    Check(!run(Purge, {folderItem, fileItem}).error.empty(), "reject stale batch before mutation");
    const auto changed = std::make_shared<RecycleInfo>(*lockedItem);
    changed->id.back() ^= 1;
    Check(!run(Purge, {folderItem, changed}, true).error.empty() && xgfs::Exists(folderItem->parsingName) &&
          xgfs::Exists(lockedItem->parsingName), "recheck deletion records before modifying a batch");
    const auto asShell = ShellTestItem(dir, fallback);
    bool silentDelete = false;
    if (asShell) {
        Check(!run(Purge, {asShell, asShell}, true).error.empty() && xgfs::Exists(shellItem->parsingName),
              "reject duplicate shell identities before mutation");
        const auto shellResult = run(Purge, {asShell}, true);
        silentDelete = shellResult.error.empty() && shellResult.completed == 1 && !xgfs::Exists(shellItem->parsingName);
        if (!silentDelete) {
            char message[256]{};
            WideCharToMultiByte(CP_UTF8, 0, shellResult.error.c_str(), -1, message, sizeof(message), nullptr, nullptr);
            std::fprintf(stderr, "Shell purge: %s, completed=%zu, remains=%d\n", message, shellResult.completed,
                         xgfs::Exists(shellItem->parsingName));
        }
    }
    if (!silentDelete && xgfs::Exists(shellItem->parsingName)) run(Purge, {shellItem});
    auto record = lockedItem->parsingName;
    const auto slash = record.find_last_of(L'\\');
    Check(slash != record.npos && record.substr(slash + 1).starts_with(L"$R"), "physical test item");
    record[slash + 2] = L'I';
    const auto hold = CreateFileW(record.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    Check(hold != INVALID_HANDLE_VALUE, "temporarily lock test metadata");
    const auto incomplete = scan();
    const auto blocked = run(Purge, {folderItem, lockedItem}, true);
    CloseHandle(hold);
    Check(incomplete->unreadableRecycled == list->unreadableRecycled + 1 && !incomplete->detail.empty() &&
          blocked.error == L"项目正被其他程序使用" && !blocked.completed && xgfs::Exists(folderItem->parsingName),
          "only the locked record blocks empty, not leftover shell metadata");
    const auto busy = CreateFileW(lockedItem->parsingName.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                  0, nullptr);
    Check(busy != INVALID_HANDLE_VALUE, "temporarily lock test file");
    const auto partial = run(Purge, {folderItem, lockedItem}, true);
    CloseHandle(busy);
    const auto retried = run(Purge, {lockedItem});
    Check(partial.completed == 1 && partial.error == L"项目正被其他程序使用" && !xgfs::Exists(folderItem->parsingName) &&
          retried.error.empty() && retried.completed == 1 && !xgfs::Exists(lockedItem->parsingName) &&
          !xgfs::Exists(record) && !run(Restore, {folderItem}).error.empty() && xgfs::Exists(path),
          "partial purge reports count, preserves the failed pair for retry and removes nested content");
    Check(asShell != nullptr, "find test item while enumerating the shell namespace");
    Check(silentDelete, "silent shell purge resolves a confirmed identity without a path");
    for (const auto& item : {fileItem, conflictItem, folderItem, lockedItem, shellItem}) {
        auto metadata = item->parsingName;
        const auto pos = metadata.find_last_of(L'\\');
        Check(pos != metadata.npos && metadata.substr(pos + 1).starts_with(L"$R"), "fixture storage path");
        metadata[pos + 2] = L'I';
        Check(!xgfs::Exists(item->parsingName), "test content removed");
        if (item == folderItem || item == lockedItem) {
            Check(!xgfs::Exists(metadata), "physical purge removed its record");
        } else if (xgfs::Exists(metadata)) {
            // 只清理 Shell 留下的本次测试记录，重新核对原始路径和随机文件名。
            const auto original = xgfs::Join(dir, item == fileItem ? name : item == conflictItem ? conflict : fallback);
            const std::string bytes(reinterpret_cast<const char*>(original.c_str()), (original.size() + 1) * sizeof(wchar_t));
            std::string data;
            Check(xgfs::ReadFile(metadata, data) && (data.find(bytes) == 28 || data.find(bytes) == 24) &&
                  !xgfs::Exists(item->parsingName) && xgfs::Remove(metadata), "clean up test-only shell record");
        }
    }
}

void TestEditing() {
    xgui::Renderer renderer;
    Check(renderer.InitOffscreen(840, 520), "editing renderer");
    auto& popups = xgui::PopupHost::Instance();
    popups.Attach(&renderer, renderer.ClientRect());
    const std::wstring path = L"C:\\Projects\\Anvil";
    std::vector<std::wstring> opened;
    std::vector<FileOperationRequest> requests;
    FileView view([&](std::wstring p) { opened.push_back(std::move(p)); }, {},
                  [&](FileOperationRequest request) { requests.push_back(std::move(request)); });
    auto show = [&](std::wstring file, std::wstring folder = {}, bool watching = true) {
        auto list = std::make_shared<Listing>();
        list->path = path;
        list->complete = true;
        list->watching = watching;
        if (!file.empty()) list->rows.push_back(std::make_shared<Entry>(file, 7, false));
        if (!folder.empty()) list->rows.push_back(std::make_shared<Entry>(folder, 0, true));
        view.Show(list);
        view.Draw(renderer, renderer.ClientRect());
    };
    auto finish = [&](std::wstring name = {}, std::wstring error = {}) {
        Check(requests.size() == 1, "one operation per action");
        auto request = std::move(requests.front());
        requests.clear();
        if (!name.empty()) request.newName = std::move(name);
        view.OperationFinished({std::move(request), std::move(error)});
    };
    using enum FileOperationKind;
    constexpr int newFolderKeys = shortcut::Ctrl | shortcut::Shift;
    Check(!view.KeyDown('N', newFolderKeys), "no creation before listing");
    show(L"notes.txt");
    Check(view.KeyDown('L', shortcut::Ctrl) && view.FocusedInput(), "address for recycle bin");
    view.FocusedInput()->SetText(L"回收站");
    Check(view.KeyDown(VK_RETURN) && requests.empty() && opened == std::vector<std::wstring>{kRecycleBinPath} &&
          !view.FocusedInput(), "recycle bin navigates in this view");
    show(L"notes.txt");
    Check(view.Invoke("recycle.open") && requests.empty() && opened.size() == 2 && opened.back() == kRecycleBinPath,
          "open recycle bin action");
    show(L"notes.txt");
    view.KeyDown('L', shortcut::Ctrl);
    view.FocusedInput()->SetText(L"shell:recyclebinfolder");
    Check(view.KeyDown(VK_RETURN) && requests.empty() && opened.size() == 3 && opened.back() == kRecycleBinPath,
          "shell recycle bin alias is case insensitive");
    opened.clear();
    show(L"notes.txt");
    Check(!view.KeyDown(VK_F2) && !view.KeyDown(VK_DELETE), "no selection");
    view.Press({80, 125}, true);
    view.Release({80, 125});
    Check(requests.size() == 1 && requests[0].kind == Open && requests[0].directory == path &&
          requests[0].names == std::vector<std::wstring>{L"notes.txt"} && opened.empty(), "double click file");
    finish();
    Check(view.KeyDown(VK_RETURN) && requests.size() == 1 && requests[0].kind == Open, "enter opens file");
    finish({}, L"打开失败");
    Check(view.OperationStatus() == L"打开失败" && opened.empty(), "open failure");

    show(L"notes.txt", L"assets");
    Check(view.ContextMenu(xgui::Point{80, 125}) && popups.Key(VK_DOWN) && popups.Key(VK_RETURN) &&
          opened.size() == 1 && opened.back() == path + L"\\assets", "right click selects clicked folder");
    opened.clear();
    popups.Tick(.25f);
    show(L"notes.txt", L"assets");
    Check(view.ContextMenu(xgui::Point{80, 160}), "file context menu");
    popups.Tick(.25f);
    view.Draw(renderer, renderer.ClientRect());
    Check(renderer.SavePng(L"context.png"), "save context menu preview");
    Check(popups.Key(VK_DOWN) && popups.Key(VK_DOWN) && popups.Key(VK_RETURN) &&
          view.FocusedInput() && view.FocusedInput()->Text() == L"notes.txt", "context menu invokes rename");
    popups.Tick(.25f);
    view.KeyDown(VK_ESCAPE);
    Check(view.ContextMenu() && popups.Key(VK_UP) && popups.Key(VK_RETURN) &&
          popups.ModalBlocking() && requests.empty(), "keyboard context menu asks before recycling");
    Check(view.ContextMenu(xgui::Point{80, 125}) && popups.ModalBlocking(), "modal blocks context menu");
    popups.Key(VK_ESCAPE);
    popups.Tick(.25f);
    Check(view.ContextMenu(xgui::Point{80, 280}) && popups.Key(VK_DOWN) && popups.Key(VK_RETURN) &&
          requests.size() == 1 && requests[0].kind == NewFolder, "blank area menu creates folder");
    finish({}, L"没有操作权限");
    popups.Tick(.25f);
    show(L"notes.txt");
    Check(!view.KeyDown(VK_DELETE) && view.KeyDown(VK_DOWN), "blank click clears selection");
    Check(view.KeyDown(VK_F2) && view.FocusedInput() && view.FocusedInput()->SelEnd() == 5, "select stem");
    view.Tick(.25f);
    view.Draw(renderer, renderer.ClientRect());
    Check(view.HitTest({80, 125}) == view.FocusedInput(), "inline editor covers selected row");
    Check(renderer.SavePng(L"rename.png"), "save rename preview");
    view.Char(L'新');
    Check(view.FocusedInput()->Text() == L"新.txt", "preserve extension");
    view.KeyDown(VK_ESCAPE);
    Check(!view.FocusedInput() && requests.empty(), "cancel edit");
    view.KeyDown(VK_F2);
    view.KeyDown(VK_RETURN);
    Check(!view.FocusedInput() && requests.empty(), "unchanged name");
    view.KeyDown(VK_F2);
    view.FocusedInput()->SetText(L"aux.txt");
    view.KeyDown(VK_RETURN);
    Check(view.FocusedInput() && requests.empty() && !view.OperationStatus().empty(), "keep invalid edit");
    view.FocusedInput()->SetText(L"更名.txt");
    show(L"notes.txt", L"assets");
    Check(view.HitTest({80, 165}) == view.FocusedInput(), "editor follows reordered row");
    view.KeyDown(VK_RETURN);
    Check(requests.size() == 1 && requests[0].kind == Rename && requests[0].names == std::vector<std::wstring>{L"notes.txt"} &&
          requests[0].newName == L"更名.txt" && !view.KeyDown(VK_DELETE), "submit once");
    show(L"更名.txt", L"assets");
    finish();
    Check(opened.empty() && view.KeyDown(VK_F2) && view.FocusedInput()->Text() == L"更名.txt",
          "watch before result keeps selection");
    show({}, L"assets");
    Check(!view.FocusedInput() && requests.empty(), "disappearing source cancels rename");

    Check(view.KeyDown('N', newFolderKeys) && requests.size() == 1 && requests[0].kind == NewFolder,
          "create folder shortcut");
    finish(L"新建文件夹 (2)");
    Check(!view.FocusedInput() && opened.empty(), "wait for watch");
    show({}, L"新建文件夹 (2)");
    Check(view.FocusedInput() && view.FocusedInput()->HasSelection() &&
          view.FocusedInput()->Text() == L"新建文件夹 (2)", "edit created folder");
    view.KeyDown(VK_ESCAPE);
    Check(view.KeyDown(VK_DELETE) && popups.ModalBlocking() && requests.empty(), "confirm recycle");
    popups.Tick(.25f);
    view.Draw(renderer, renderer.ClientRect());
    const float singleHeight = popups.Top()->Bounds().h;
    Check(renderer.SavePng(L"recycle.png"), "save confirmation preview");
    Check(popups.Key(VK_ESCAPE) && !popups.ModalBlocking() && requests.empty(), "cancel recycle");
    popups.Tick(.25f);
    view.KeyDown(VK_DELETE);
    show(L"other.txt");
    Check(!popups.ModalBlocking() && requests.empty(), "vanished item closes confirmation");
    popups.Tick(.25f);
    view.KeyDown(VK_DOWN);
    view.KeyDown(VK_DELETE);
    Check(popups.Key(VK_RETURN) && requests.size() == 1 && requests[0].kind == Recycle &&
          requests[0].names == std::vector<std::wstring>{L"other.txt"}, "confirm exact item");
    finish();
    Check(opened.empty() && !view.KeyDown(VK_DELETE), "clear recycled selection before watch");
    popups.Tick(.25f);
    show({}, {}, false);
    view.KeyDown('N', newFolderKeys);
    finish(L"新建文件夹");
    Check(opened.size() == 1 && opened.back() == path, "refresh only without watch");
    show({}, L"新建文件夹", false);
    view.KeyDown(VK_ESCAPE);
    view.KeyDown('N', newFolderKeys);
    view.KeyDown(VK_BACK);
    finish(L"新建文件夹 (2)");
    Check(opened.size() == 2 && opened.back() == L"C:\\Projects" && !view.FocusedInput(),
          "completion must not cancel pending navigation");
    show(L"notes.txt", L"assets");
    std::vector<ShellRequest> sent;
    view.SetShellMenu([&](ShellRequest request) { sent.push_back(std::move(request)); });
    Check(view.ContextMenu(xgui::Point{80, 160}) && sent.size() == 1 && sent.back().target.directory == path &&
          sent.back().target.rows.front()->name == L"notes.txt", "request system file menu");
    Check(popups.Key(VK_ESCAPE) && popups.Empty(), "cancel while loading");
    popups.Tick(.25f);
    Check(sent.back().kind == ShellRequest::Cancel && sent.back().session == sent.front().session, "cancel session");
    Check(view.ContextMenu(), "keyboard reopen");
    view.UpdateMenu({ShellUpdate::Items, sent.front().session, 0, {{L"过期命令", 99}}});
    Check(popups.Key(VK_END) && popups.Key(VK_RETURN) && popups.ModalBlocking(), "ignore stale menu and allow local delete");
    popups.Key(VK_ESCAPE);
    popups.Tick(.25f);
    Check(view.ContextMenu() && sent.back().target.rows.front()->name == L"notes.txt", "shell keyboard selection");
    view.UpdateMenu({ShellUpdate::Items, sent.back().session});
    Check(popups.Key(VK_DOWN) && popups.Key(VK_DOWN) && popups.Key(VK_RETURN) &&
          view.FocusedInput() && view.FocusedInput()->Text() == L"notes.txt", "shell failure retains inline rename");
    view.KeyDown(VK_ESCAPE);
    popups.Tick(.25f);
    Check(view.ContextMenu(xgui::Point{80, 125}) && sent.back().target.rows.front()->directory, "shell folder");
    show(L"notes.txt");
    Check(popups.Empty() && sent.back().kind == ShellRequest::Cancel, "disappearing shell target");
    Check(view.ContextMenu(xgui::Point{80, 280}) && sent.back().target.rows.empty() &&
          sent.back().target.directory == path, "shell background");
    view.Blur();
    Check(popups.Empty() && sent.back().kind == ShellRequest::Cancel, "dismiss on focus loss");
    popups.Tick(.25f);
    show(L"notes.txt", L"assets", false);
    opened.clear();
    Check(view.KeyDown('A', shortcut::Ctrl) && view.KeyDown(VK_DELETE), "batch without watcher");
    popups.Tick(.25f);
    Check(popups.Top()->Bounds().h >= singleHeight + 39, "two filenames in recycle confirmation");
    popups.Key(VK_RETURN);
    finish({}, L"操作已取消");
    Check(opened == std::vector<std::wstring>{path}, "reconcile possible partial success without watcher");
    popups.Tick(.25f);
    auto batch = std::make_shared<Listing>();
    batch->path = path;
    batch->complete = batch->watching = true;
    for (const auto* name : {L"01-报告.txt", L"02-项目资料-归档版本-年度备份-需要保留扩展名.docx",
                             L"03-image.png", L"04-notes.txt", L"05-list.txt"})
        batch->rows.push_back(std::make_shared<Entry>(name, 7, false));
    view.Show(batch);
    Check(view.KeyDown('A', shortcut::Ctrl) && view.KeyDown(VK_DELETE), "confirm larger batch");
    popups.Tick(.25f);
    view.Draw(renderer, renderer.ClientRect());
    Check(popups.Top()->Bounds().h == singleHeight + 80 && renderer.SavePng(L"recycle-batch.png"),
          "three preview names and one remainder line");
    Check(popups.Key(VK_RETURN) && requests.size() == 1 && requests.front().names.size() == batch->rows.size() &&
          requests.front().names[1] == batch->rows[1]->name, "recycle request uses all original names");
    finish();
    popups.Tick(.25f);

    auto stateListing = std::make_shared<Listing>();
    stateListing->path = path;
    stateListing->complete = stateListing->watching = true;
    stateListing->rows.push_back(std::make_shared<Entry>(L"notes.txt", 7, false));
    view.Show(stateListing);
    view.SetFilter(L"missing");
    view.Draw(renderer, renderer.ClientRect());
    Check(view.VisibleRows() == 0 && view.ActionEnabled("folder.clearFilter") &&
              !view.ClearFilterRect().Empty(), "filtered empty state offers clear action");
    const auto clearFilter = view.ClearFilterRect();
    view.Press({clearFilter.CX(), clearFilter.CY()}, false);
    view.Release({clearFilter.CX(), clearFilter.CY()});
    Check(view.VisibleRows() == 1, "clear filter action restores rows");

    auto failedListing = std::make_shared<Listing>(*stateListing);
    failedListing->error = ERROR_ACCESS_DENIED;
    failedListing->detail = L"没有访问权限";
    view.Show(failedListing);
    view.Draw(renderer, renderer.ClientRect());
    Check(view.VisibleRows() == 0 && !view.KeyDown(VK_DOWN), "failed listing hides partial rows behind retry");
    Check(view.ActionEnabled("folder.retry") && !view.RetryRect().Empty(), "read error offers retry action");
    opened.clear();
    const auto retry = view.RetryRect();
    view.Press({retry.CX(), retry.CY()}, false);
    view.Release({retry.CX(), retry.CY()});
    Check(opened == std::vector<std::wstring>{path}, "retry action reopens failed path");

    auto emptyListing = std::make_shared<Listing>();
    emptyListing->path = path;
    emptyListing->complete = emptyListing->watching = true;
    view.Show(emptyListing);
    view.Draw(renderer, renderer.ClientRect());
    Check(renderer.SavePng(L"empty-folder.png"), "light empty folder preview");
    Check(!view.EmptyActionRect().Empty(), "empty state offers new folder action");
    const auto emptyAction = view.EmptyActionRect();
    view.Press({emptyAction.CX(), emptyAction.CY()}, false);
    view.Release({emptyAction.CX(), emptyAction.CY()});
    Check(requests.size() == 1 && requests.front().kind == NewFolder, "empty state new folder action");
    finish(L"新建文件夹");

    ClipboardFiles clipboard;
    bool clipboardAvailable = false;
    std::vector<FileOperationRequest> transferRequests;
    FileView transferView([](std::wstring) {}, {}, [&](FileOperationRequest request) {
        transferRequests.push_back(std::move(request));
    });
    transferView.SetClipboardHooks({
        [&](const std::vector<std::wstring>& paths, bool move) {
            clipboard = {paths, move};
            clipboardAvailable = true;
            return true;
        },
        [&](ClipboardFiles& files) {
            if (!clipboardAvailable) return false;
            files = clipboard;
            return true;
        },
        [&] { return clipboardAvailable; },
    });
    auto transferListing = std::make_shared<Listing>();
    transferListing->path = path;
    transferListing->complete = transferListing->watching = true;
    transferListing->rows.push_back(std::make_shared<Entry>(L"alpha.txt", 7, false));
    transferListing->rows.push_back(std::make_shared<Entry>(L"beta.txt", 6, false));
    transferListing->rows.push_back(std::make_shared<Entry>(L"assets", 0, true));
    transferView.Show(transferListing);
    transferView.Draw(renderer, renderer.ClientRect());
    auto transferRow = [](int index) { return xgui::Point{80, 125.f + index * 36}; };
    transferView.Press(transferRow(1), false);
    transferView.Release(transferRow(1));
    transferView.Press(transferRow(2), false, shortcut::Ctrl);
    transferView.Release(transferRow(2));
    Check(transferView.SelectedCount() == 2, "select multiple files for transfer");
    Check(transferView.KeyDown('C', shortcut::Ctrl), "copy shortcut accepted");
    Check(clipboard.paths == std::vector<std::wstring>{path + L"\\alpha.txt", path + L"\\beta.txt"},
          "copy shortcut writes multiple file paths");
    Check(!clipboard.move, "copy shortcut keeps copy effect");
    Check(transferView.KeyDown('V', shortcut::Ctrl) && transferRequests.size() == 1 &&
          transferRequests.front().kind == Copy && transferRequests.front().directory == path &&
          transferRequests.front().sources == clipboard.paths, "paste shortcut creates copy request");
    auto copied = std::move(transferRequests.front());
    transferRequests.clear();
    transferView.OperationFinished({std::move(copied), {}});
    Check(transferView.KeyDown('X', shortcut::Ctrl) && clipboard.move, "cut shortcut marks clipboard move");
    Check(transferView.KeyDown('V', shortcut::Ctrl) && transferRequests.size() == 1 &&
          transferRequests.front().kind == Move && transferRequests.front().sources == clipboard.paths,
          "paste shortcut creates move request");
    transferView.OperationFinished({std::move(transferRequests.front()), {}});
    transferRequests.clear();
    Check(transferView.KeyDown('F', shortcut::Ctrl) && transferView.FocusedInput() &&
          !transferView.ActionEnabled("file.copy") && !transferView.ActionEnabled("file.cut") &&
          !transferView.ActionEnabled("file.paste"), "text input disables file transfer actions");
    transferView.Blur();
    Check(transferView.KeyDown('V', shortcut::Ctrl) && transferRequests.size() == 1, "start second batch move");
    transferView.OperationFinished({std::move(transferRequests.front()), L"操作已取消"});
    auto remaining = std::make_shared<Listing>(*transferListing);
    remaining->rows.erase(remaining->rows.begin());
    transferView.Show(remaining);
    Check(transferView.OperationStatus() == L"操作已取消" && transferView.SelectedCount() == 1 &&
          transferView.KeyDown('C', shortcut::Ctrl) && clipboard.paths == std::vector<std::wstring>{path + L"\\beta.txt"},
          "partial move keeps cancellation and selects only surviving names");

    popups.CloseAll();
    popups.Attach(nullptr, {});
}

void TestContext() {
    xgui::Renderer renderer;
    Check(renderer.InitOffscreen(840, 520), "context renderer");
    auto& popups = xgui::PopupHost::Instance();
    popups.Attach(&renderer, renderer.ClientRect());
    const std::wstring path = L"C:\\Projects\\Anvil";
    std::vector<ShellRequest> sent;
    std::vector<FileOperationRequest> operations;
    FileView view([](std::wstring) {}, {}, [&](FileOperationRequest r) { operations.push_back(std::move(r)); });
    view.SetShellMenu([&](ShellRequest r) { sent.push_back(std::move(r)); });
    auto show = [&](std::initializer_list<const wchar_t*> files) {
        auto list = std::make_shared<Listing>();
        list->path = path;
        list->complete = list->watching = true;
        for (const auto* file : files) list->rows.push_back(std::make_shared<Entry>(file, 42, false));
        view.Show(list);
        view.Draw(renderer, renderer.ClientRect());
    };
    auto click = [&](int index, int mods = 0) {
        const xgui::Point point{80, 128.f + index * 36};
        view.Press(point, false, mods);
        view.Release(point);
    };
    auto close = [&] {
        popups.Key(VK_ESCAPE);
        popups.Tick(.25f);
        Check(popups.Empty(), "close menu");
    };
    show({L"a.txt", L"b.txt", L"c.txt", L"d.txt"});
    click(0);
    click(2, shortcut::Ctrl);
    Check(!view.KeyDown(VK_F2) && !view.KeyDown(VK_RETURN), "single item actions blocked for multi selection");
    Check(view.ContextMenu(xgui::Point{80, 128}) && sent.back().target.rows.size() == 2 &&
          sent.back().target.rows.back()->name == L"c.txt", "right click keeps non-contiguous selection");
    close();
    click(2, shortcut::Ctrl);
    Check(view.ContextMenu() && sent.back().target.rows.size() == 1 &&
          sent.back().target.rows.front()->name == L"a.txt", "ctrl toggles one row");
    close();
    click(2, shortcut::Shift);
    Check(view.KeyDown(VK_UP, shortcut::Shift) && view.ContextMenu() && sent.back().target.rows.size() == 2 &&
          sent.back().target.rows.back()->name == L"b.txt", "shift arrow shrinks range");
    close();
    Check(view.KeyDown('A', shortcut::Ctrl) && view.ContextMenu() &&
          sent.back().target.rows.size() == 4, "select all visible rows");
    close();
    view.SetFilter(L"b.");
    Check(view.ContextMenu() && sent.back().target.rows.size() == 1 &&
          sent.back().target.rows.front()->name == L"b.txt", "filter removes hidden selections");
    close();
    view.SetFilter({});
    show({L"a.txt", L"b.txt", L"c.txt", L"d.txt"});
    click(1);
    click(3, shortcut::Shift);
    show({L"0.txt", L"a.txt", L"b.txt", L"c.txt", L"d.txt"});
    Check(view.ContextMenu(xgui::Point{80, 200}) && sent.back().target.rows.size() == 3 &&
          sent.back().target.rows.front()->name == L"b.txt", "watch reorders selected range");
    Check(popups.Key(VK_DOWN) && popups.Key(VK_RETURN) && popups.ModalBlocking(), "multi confirmation");
    show({L"0.txt", L"a.txt", L"b.txt", L"d.txt"});
    Check(popups.Empty() && operations.empty(), "missing member invalidates confirmation");
    popups.Tick(.25f);
    Check(view.ContextMenu() && sent.back().target.rows.size() == 2 && popups.Key(VK_DOWN) &&
          popups.Key(VK_RETURN) && popups.ModalBlocking(), "reconfirm surviving selection");
    view.SetSort(FileView::SortColumn::Name);
    Check(popups.Key(VK_RETURN) && operations.size() == 1 && operations.front().kind == FileOperationKind::Recycle &&
          operations.front().names == std::vector<std::wstring>{L"d.txt", L"b.txt"}, "retain exact batch after reordering");
    view.OperationFinished({operations.front(), {}});
    view.SetSort(FileView::SortColumn::Name);
    popups.Tick(.25f);
    Check(!view.KeyDown(VK_DELETE), "clear batch after success");
    view.KeyDown('A', shortcut::Ctrl);
    click(1, shortcut::Ctrl);
    Check(view.ContextMenu(xgui::Point{80, 164}) && sent.back().target.rows.size() == 1 &&
          sent.back().target.rows.front()->name == L"a.txt", "unselected right click replaces selection");
    const auto session = sent.back().session;
    view.UpdateMenu({ShellUpdate::Items, session, 0,
        {{}, {L"用 Visual Studio Code 打开", 101, 0, true, false, {}, std::vector<uint32_t>(256, 0xFF007ACCu)},
         {}, {}, {L"7-Zip", 0, 7}, {L"不可用", 103, 0, false}, {}}});
    const auto root = popups.Top()->Bounds();
    const xgui::Point submenu{root.x + 25, root.B() - 52};
    popups.PointerMove(submenu);
    view.Tick(.1f);
    Check(sent.back().kind == ShellRequest::Load, "hover delay");
    view.Tick(.15f);
    Check(sent.back().kind == ShellRequest::Expand && sent.back().session == session &&
          sent.back().id == 7, "lazy expand");
    view.UpdateMenu({ShellUpdate::Items, session, 7, {{L"添加到压缩包…", 102}, {L"更多操作", 0, 8}}});
    popups.Tick(.25f);
    view.Draw(renderer, renderer.ClientRect());
    std::vector<uint8_t> pixels;
    int width = 0, height = 0;
    Check(renderer.ReadPixels(&pixels, &width, &height), "read icon");
    const size_t icon = (static_cast<int>(root.y + 125) * width + static_cast<int>(root.x + 22)) * 4;
    Check(pixels.at(icon) > 175 && pixels.at(icon + 2) < 30, "shell bitmap drawn in icon column");
    Check(renderer.SavePng(L"submenu.png"), "light cascade preview");
    Check(popups.Key(VK_LEFT) && popups.Top()->Bounds().w == root.w, "left closes one level");
    const auto count = sent.size();
    Check(popups.Key(VK_RIGHT) && sent.size() == count && popups.Top()->Bounds().w > root.w, "cached expansion");
    Check(popups.Key(VK_DOWN) && popups.Key(VK_RIGHT) && sent.back().id == 8, "second submenu");
    view.UpdateMenu({ShellUpdate::Items, session, 8, {{L"选项", 105, 0, false}, {L"选中项", 106, 0, true}}});
    view.SetDark(true);
    view.Draw(renderer, renderer.ClientRect());
    Check(renderer.SavePng(L"submenu-dark.png"), "dark cascade preview");
    Check(popups.Key(VK_ESCAPE) && !popups.Empty() && popups.Key(VK_RIGHT) &&
          popups.Key(VK_RETURN) && popups.Empty() && sent.back().kind == ShellRequest::Choose &&
          sent.back().id == 106 && sent.back().session == session, "choose enabled grandchild");
    popups.Tick(.25f);
    Check(sent.back().kind == ShellRequest::Choose, "close does not cancel chosen command");
    view.UpdateMenu({ShellUpdate::Failed, session, 0, {}, path});
    Check(!view.OperationStatus().empty(), "shell failure reported");

    Check(view.ContextMenu(xgui::Point{80, 164}), "load while clicking");
    const auto loading = popups.Top()->Bounds();
    const xgui::Point rename{loading.x + 50, loading.y + 52};
    popups.PointerMove(rename);
    popups.PointerDown(rename, nullptr);
    view.UpdateMenu({ShellUpdate::Items, sent.back().session, 0, std::vector<ShellEntry>(40, {L"其他命令", 107})});
    Check(popups.Top()->Bounds().y == loading.y && popups.PointerUp(rename) && view.FocusedInput() &&
          view.FocusedInput()->Text() == L"a.txt", "loading must not move or swallow the pressed local action");
    view.KeyDown(VK_ESCAPE);
    popups.Tick(.25f);

    Check(view.ContextMenu(xgui::Point{820, 420}) && sent.back().target.rows.empty(), "blank clears multi selection");
    const auto bg = sent.back().session;
    std::vector<ShellEntry> items;
    for (UINT i = 1; i <= 40; ++i) items.push_back({L"命令 " + std::to_wstring(i), i});
    view.UpdateMenu({ShellUpdate::Items, bg, 0, std::move(items)});
    const auto box = popups.Top()->Bounds();
    Check(box.x >= 0 && box.R() <= 840 && box.y >= 0 && box.B() <= 520, "long menu clamped");
    const xgui::Point last{box.x + 20, box.B() - 20};
    Check(popups.Wheel(last, -100) && popups.PointerDown(last, nullptr) && popups.PointerUp(last) &&
          sent.back().kind == ShellRequest::Choose && sent.back().id == 40, "mouse hits scrolled command");
    popups.Tick(.25f);
    popups.CloseAll();
    popups.Attach(nullptr, {});
}

void TestCheckboxes() {
    using Mode = FileView::ViewMode;
    using xgui::Point;
    xgui::Renderer renderer;
    Check(renderer.InitOffscreen(840, 520), "checkbox renderer");
    auto listing = std::make_shared<Listing>();
    listing->path = L"C:\\Projects";
    listing->complete = listing->watching = true;
    listing->rows = {std::make_shared<Entry>(L"assets", 0, true), std::make_shared<Entry>(L"alpha.txt", 15, false),
                     std::make_shared<Entry>(L"beta.txt", 12, false), std::make_shared<Entry>(L"notes.md", 27, false)};
    std::vector<std::wstring> copied;
    FileView view([](std::wstring) { Check(false, "checkbox opened a folder"); }, {},
                  [](FileOperationRequest) { Check(false, "checkbox started a file operation"); });
    view.SetClipboardHooks({[&](const auto& paths, bool) { copied = paths; return true; }});
    const auto draw = [&] { view.Draw(renderer, renderer.ClientRect()); };
    const auto click = [&](Point p, bool twice = false) {
        view.Move(p);
        view.Press(p, twice);
        view.Release(p);
    };
    const Point header{24, 92}, folder{24, 128}, file{24, 164};
    view.Show(listing);
    draw();
    auto* all = dynamic_cast<xgui::Checkbox*>(view.HitTest(header));
    Check(all && !all->Checked() && !all->Indeterminate(), "empty header checkbox");
    struct BoxStats { int accent = 0; int white = 0; };
    auto boxStats = [&]() {
        draw();
        std::vector<uint8_t> pixels;
        int w = 0, h = 0;
        Check(renderer.ReadPixels(&pixels, &w, &h), "read checkbox animation pixel");
        BoxStats s;
        for (int y = file.y - 13; y <= file.y + 3; ++y) {
            for (int x = file.x - 8; x <= file.x + 8; ++x) {
                const size_t pos = (static_cast<size_t>(y) * w + static_cast<size_t>(x)) * 4;
                const int b = pixels[pos], g = pixels[pos + 1], r = pixels[pos + 2];
                if (b > 110 && b - r > 70) ++s.accent;
                else if (r > 230 && g > 230 && b > 230) ++s.white;
            }
        }
        return s;
    };
    const BoxStats rest = boxStats();
    Check(rest.accent == 0, "unchecked row checkbox has no accent fill");
    view.Move(file);
    view.Press(file, false);
    view.Release(file);
    Check(!view.Tick(.016f).Empty(), "row checkbox toggle animates");
    const BoxStats mid = boxStats();
    Check(mid.accent > 8 && mid.white > 8, "row checkbox fill wipes out instead of cross-fading");
    view.Tick(.25f);
    const BoxStats final = boxStats();
    Check(final.accent > mid.accent + 60 && final.white > 2 && final.white < mid.white,
          "row checkbox check mark draws on after fill");
    click(file);
    view.Tick(.25f);
    const BoxStats cleared = boxStats();
    Check(!view.SelectedCount(), "unchecked row checkbox clears selection");
    Check(cleared.accent == 0, "unchecked row checkbox removes accent fill");
    Check(cleared.white >= rest.white - 80, "unchecked row checkbox restores empty box");
    view.Move(folder);
    Check(view.Cursor() == 1, "checkbox has a hand cursor");
    click(folder);
    click(file);
    Check(view.SelectedCount() == 2 && all->Indeterminate() && view.Invoke("file.copy") &&
          copied == std::vector<std::wstring>{L"C:\\Projects\\assets", L"C:\\Projects\\alpha.txt"},
          "independent folder and file checks drive batch commands");
    draw();
    {
        std::vector<uint8_t> pixels;
        int pw = 0, ph = 0;
        Check(renderer.ReadPixels(&pixels, &pw, &ph), "read indeterminate header pixels");
        int accentPx = 0, whitePx = 0;
        for (int y = header.y - 8; y <= header.y + 8; ++y) {
            for (int x = header.x - 8; x <= header.x + 8; ++x) {
                const size_t pos = (static_cast<size_t>(y) * pw + static_cast<size_t>(x)) * 4;
                const int b = pixels[pos], g = pixels[pos + 1], r = pixels[pos + 2];
                if (b > 110 && b - r > 70) ++accentPx;
                else if (r > 230 && g > 230 && b > 230) ++whitePx;
            }
        }
        Check(accentPx > 80 && whitePx > 4, "indeterminate header shows accent fill with white dash");
    }
    Check(renderer.SavePng(L"checkboxes.png"), "save mixed selection");
    click(folder, true);
    Check(view.SelectedCount() == 1 && view.Invoke("file.copy") &&
          copied == std::vector<std::wstring>{L"C:\\Projects\\alpha.txt"}, "double click only toggles the checkbox");
    click(header);
    Check(view.SelectedCount() == 4 && all->Checked() && !all->Indeterminate() && view.VisibleRow(1) == listing->rows[1],
          "mixed header selects all without sorting");
    click(header);
    Check(!view.SelectedCount() && !all->Checked() && !all->Indeterminate(), "checked header clears selection");
    view.SetFilter(L".txt");
    draw();
    click(header);
    Check(view.SelectedCount() == 2 && all->Checked(), "select all is limited to matching items");
    view.SetFilter({});
    click({80, 92});
    Check(all->Indeterminate() && view.VisibleRow(1) == listing->rows.back() && view.Invoke("file.copy") &&
          copied == std::vector<std::wstring>{L"C:\\Projects\\beta.txt", L"C:\\Projects\\alpha.txt"},
          "checked names follow filter and sort");
    click({80, 92});
    view.Press(file, false);
    Check(view.TakeFileDrag({900, 200}).empty(), "checkbox does not start a file drag");
    view.Move(folder);
    view.Release(folder);
    Check(view.SelectedCount() == 2, "release on a different checkbox cancels without a marquee");
    view.Press(header, false);
    view.CancelPointer();
    view.Press(folder, false);
    Check(view.KeyDown(VK_ESCAPE), "escape cancels pending check");
    view.Release(folder);
    Check(view.SelectedCount() == 2, "cancel leaves checks unchanged");
    view.Press(file, false);
    auto changed = std::make_shared<Listing>(*listing);
    changed->rows.insert(changed->rows.begin() + 1, std::make_shared<Entry>(L"added.txt", 1, false));
    view.Show(changed);
    view.Release(file);
    Check(view.SelectedCount() == 2 && view.Invoke("file.copy") &&
          copied == std::vector<std::wstring>{L"C:\\Projects\\alpha.txt", L"C:\\Projects\\beta.txt"},
          "a watch update cannot toggle a replacement row");
    view.SetFilter(L"missing");
    draw();
    click(header);
    Check(!view.SelectedCount() && all->Disabled() && !view.HitTest(header), "empty list disables select all");
    view.SetFilter({});
    view.Show(listing);

    for (int dpi : {96, 120, 144, 192}) {
        renderer.Resize(MulDiv(840, dpi, 96), MulDiv(520, dpi, 96), static_cast<float>(dpi));
        view.SetDark(dpi >= 144);
        view.SetAnimations(dpi != 120);
        for (Mode mode : {Mode::Details, Mode::List, Mode::MediumIcons, Mode::LargeIcons}) {
            view.SetViewMode(mode);
            view.Tick(.25f);
            draw();
            const bool grid = mode == Mode::MediumIcons || mode == Mode::LargeIcons;
            const float y = mode == Mode::Details ? 128.f : grid ? 94.f : 93.f;
            const float pitch = mode == Mode::MediumIcons ? 822.f / 7 : 822.f / 6;
            const Point first{24, y}, second = grid ? Point{24 + pitch, y} :
                Point{24, y + (mode == Mode::Details ? 36.f : 30.f)};
            click(first);
            click(second);
            Check(view.SelectedCount() == 2 && view.Invoke("file.copy") && copied.back() == L"C:\\Projects\\alpha.txt",
                  "checkbox hit matches visible item across modes and scales");
            view.Tick(.25f);
            draw();
            std::vector<uint8_t> pixels;
            int w = 0, h = 0;
            Check(renderer.ReadPixels(&pixels, &w, &h), "read checkbox pixels");
            for (Point p : {first, second}) {
                const int x = int(p.x * renderer.Scale()), top = int((p.y - 5) * renderer.Scale());
                const size_t pos = (top * w + x) * 4;
                Check(pixels.at(pos) > pixels.at(pos + 2) + 60, "checked box has accent fill");
            }
            click(second);
            click(first);
            Check(!view.SelectedCount(), "independent uncheck in all views");
        }
    }
}

void TestMarquee() {
    xgui::Renderer renderer;
    Check(renderer.InitOffscreen(840, 520), "marquee renderer");
    auto& popups = xgui::PopupHost::Instance();
    popups.Attach(&renderer, renderer.ClientRect());
    ShellTarget target;
    FileView view([](std::wstring) {}, {}, [](FileOperationRequest) { Check(false, "unexpected file action"); });
    view.SetShellMenu([&](ShellRequest r) {
        if (r.kind == ShellRequest::Load) target = std::move(r.target);
    });
    auto show = [&](std::wstring path, int count, int start = 0) {
        auto listing = std::make_shared<Listing>();
        listing->path = std::move(path);
        listing->complete = listing->watching = true;
        for (int i = start; i < start + count; ++i)
            listing->rows.push_back(std::make_shared<Entry>(std::to_wstring(1000 + i) + L".txt", 11, false));
        view.Show(listing);
        view.Draw(renderer, renderer.ClientRect());
    };
    auto row = [](int i) { return xgui::Point{120, 128.f + i * 36}; };
    auto checkRows = [&](std::vector<int> expected, const char* message) {
        Check(view.ContextMenu() && target.rows.size() == expected.size(), message);
        for (size_t i = 0; i < expected.size(); ++i)
            Check(target.rows[i]->name == std::to_wstring(1000 + expected[i]) + L".txt", message);
        popups.Key(VK_ESCAPE);
        popups.Tick(.25f);
    };
    const std::wstring path = L"C:\\Marquee";
    show(path, 6);
    auto* all = dynamic_cast<xgui::Checkbox*>(view.HitTest({24, 92}));
    Check(all && !all->Indeterminate(), "marquee header starts empty");
    view.Press(row(1), false);
    view.Move({122, 166});
    view.Release({122, 166});
    checkRows({1}, "small movement remains a click");
    view.Press({650, 400}, false);
    view.Move(row(2));
    Check(view.SelectedCount() == 4 && all->Indeterminate() && view.Tick(.016f).Contains({24, 92}),
          "upward preview from whitespace updates the mixed header");
    Check(!view.ContextMenu() && view.KeyDown(VK_DELETE) && !popups.ModalBlocking(), "block actions during drag");
    view.Draw(renderer, renderer.ClientRect());
    auto hasBox = [&] {
        std::vector<uint8_t> pixels;
        int width = 0, height = 0;
        Check(renderer.ReadPixels(&pixels, &width, &height), "read marquee preview");
        const size_t outside = (350 * width + 55) * 4, inside = (350 * width + 500) * 4;
        return !std::equal(pixels.begin() + outside, pixels.begin() + outside + 3, pixels.begin() + inside);
    };
    Check(hasBox(), "selection rectangle visible over whitespace");
    Check(renderer.SavePng(L"marquee.png"), "selection rectangle preview");
    view.Move(row(4));
    Check(view.SelectedCount() == 2, "shrink drag preview");
    view.Release(row(3));
    view.Draw(renderer, renderer.ClientRect());
    Check(!hasBox(), "selection rectangle removed on release");
    Check(view.ContextMenu(row(4)) && target.rows.size() == 3 && target.rows.front()->name == L"1003.txt",
          "right click preserves dragged rows including release position");
    popups.Key(VK_ESCAPE);
    popups.Tick(.25f);
    view.Press(row(2), false, shortcut::Ctrl);
    view.Move(row(4));
    Check(view.SelectedCount() == 2, "toggle overlap preview");
    view.Move(row(1));
    view.Move(row(4));
    view.Release(row(4));
    checkRows({2, 5}, "ctrl toggles once against initial selection");
    view.Press(row(0), false, shortcut::Shift);
    view.Move(row(2));
    Check(view.SelectedCount() == 4, "additive preview");
    view.Release(row(2));
    checkRows({0, 1, 2, 5}, "shift adds range");
    view.Press(row(3), false);
    view.Move(row(5));
    Check(view.KeyDown(VK_ESCAPE), "escape cancels drag");
    view.Release(row(5));
    checkRows({0, 1, 2, 5}, "cancel restores previous selection");
    view.Press(row(3), false);
    view.Move(row(5));
    view.CancelPointer();
    checkRows({0, 1, 2, 5}, "capture loss restores previous selection");
    view.Press(row(1), false);
    view.Move(row(4));
    show(path, 5, 2);
    Check(view.VisibleRows() == 6, "hold row positions during drag");
    view.Release(row(4));
    checkRows({2, 3, 4}, "watch update retains surviving names");

    show(L"C:\\Many", 500);
    view.Press(row(1), false);
    const xgui::Point below{500, 550};
    view.Move(below);
    const int initial = view.SelectedCount();
    for (int i = 0; i < 10; ++i) Check(!view.Tick(.016f).Empty(), "keep edge scrolling");
    Check(view.SelectedCount() > initial && view.Wheel(row(8), -2), "scroll while dragging");
    view.SetDark(true);
    view.Draw(renderer, renderer.ClientRect());
    Check(view.LiveRows() < 24 && renderer.SavePng(L"marquee-dark.png"), "virtual drag preview");
    const int count = view.SelectedCount();
    view.Release(row(8));
    Check(count == view.SelectedCount() && count > initial && view.ContextMenu() &&
          target.rows.front()->name == L"1001.txt" && target.rows.size() == count, "content anchor survives scroll");
    popups.Key(VK_ESCAPE);
    popups.Tick(.25f);
    view.Press(row(6), false);
    view.Move({80, 0});
    const int before = view.SelectedCount();
    view.Tick(.1f);
    Check(view.SelectedCount() > before, "top edge scrolling");
    view.Blur();
    Check(view.SelectedCount() == count, "focus loss cancels autoscroll");
    view.Press({826, 125}, false);
    view.Move({826, 300});
    view.Release({826, 300});
    Check(view.SelectedCount() == count, "scrollbar drag does not select");
    view.Press(row(1), false);
    view.Move(row(5));
    show(L"C:\\Next", 5);
    view.Release(row(5));
    Check(!view.SelectedCount(), "navigation cancels drag");

    auto mixed = std::make_shared<Listing>();
    mixed->path = L"C:\\Mixed";
    mixed->complete = mixed->watching = true;
    mixed->rows.push_back(std::make_shared<Entry>(L"assets", 0, true));
    mixed->rows.push_back(std::make_shared<Entry>(L"notes.txt", 11, false));
    view.Show(mixed);
    auto rowFill = [&](int index) {
        view.Draw(renderer, renderer.ClientRect());
        std::vector<uint8_t> pixels;
        int width = 0, height = 0;
        Check(renderer.ReadPixels(&pixels, &width, &height), "read selection background");
        const size_t pos = (static_cast<int>(row(index).y) * width + 400) * 4;
        Check(pixels.at(pos) > pixels.at(pos + 2) + 6, "selected row must have blue tint");
        return std::array{pixels[pos], pixels[pos + 1], pixels[pos + 2]};
    };
    for (bool dark : {false, true}) {
        view.SetDark(dark);
        view.Press(row(0), false);
        view.Release(row(0));
        const auto single = rowFill(0);
        for (int last : {1, 0}) {
            view.Press(row(1 - last), false);
            view.Move(row(last));
            view.Release(row(last));
            Check(view.SelectedCount() == 2 && rowFill(last) == single && rowFill(1 - last) == single,
                  "last dragged row matches other selected rows and single selection");
        }
    }
    popups.CloseAll();
    popups.Attach(nullptr, {});
}

void TestOffscreen() {
    xgui::Renderer renderer;
    Check(renderer.InitOffscreen(840, 520), "offscreen device");
    auto listing = std::make_shared<Listing>();
    listing->path = L"C:\\Projects\\Anvil";
    listing->complete = listing->watching = true;
    listing->rows.push_back(std::make_shared<Entry>(L"assets", 0, true));
    for (int i = 1; i < 100000; ++i)
        listing->rows.push_back(std::make_shared<Entry>(L"文件 " + std::to_wstring(i) + L".txt", 1234, false));
    std::wstring opened;
    FileView view([&](std::wstring path) { opened = std::move(path); });
    view.Show(listing);
    view.Draw(renderer, renderer.ClientRect());
    Check(view.LiveRows() > 0 && view.LiveRows() < 24, "virtualization");
    view.Press({500, 128}, false);
    view.Move({50, 500});
    for (int i = 0; i < 20; ++i) view.Tick(.016f);
    view.Draw(renderer, renderer.ClientRect());
    Check(view.SelectedCount() > 15 && view.LiveRows() < 24, "marquee stays virtualized in large directory");
    view.CancelPointer();
    view.SetFilter(L"文件 9999.txt");
    Check(view.VisibleRows() == 1 && view.VisibleRow(0)->name == L"文件 9999.txt", "file filter");
    view.SetFilter({});
    view.Press({700, 50}, false);
    view.Release({700, 50});
    view.Char(L'9');
    Check(view.VisibleRows() > 0 && view.VisibleRows() < 100000, "input filter");
    Check(view.KeyDown(VK_ESCAPE) && view.VisibleRows() == 100000, "clear input filter");

    auto sorted = std::make_shared<Listing>();
    sorted->path = listing->path;
    sorted->complete = sorted->watching = true;
    sorted->rows.push_back(std::make_shared<Entry>(L"folder", 0, true));
    sorted->rows.push_back(std::make_shared<Entry>(L"small.txt", 3, false));
    sorted->rows.push_back(std::make_shared<Entry>(L"large.txt", 12, false));
    sorted->rows.push_back(std::make_shared<Entry>(L"middle.txt", 7, false));
    view.Show(sorted);
    Check(view.VisibleRow(0)->name == L"folder" && view.VisibleRow(1)->name == L"large.txt",
          "name sort");
    sorted = std::make_shared<Listing>(*sorted);
    sorted->rows = {view.VisibleRow(0), view.VisibleRow(1), view.VisibleRow(2), view.VisibleRow(3)};
    sorted->sortedByName = true;
    view.Show(sorted);
    Check(sorted->rows.back().use_count() == 1, "default view does not duplicate the row array");
    Check(view.KeyDown(VK_DOWN) && view.KeyDown(VK_DOWN), "select large.txt in provider order");
    const std::weak_ptr<const Listing> old = sorted;
    sorted = std::make_shared<Listing>(*sorted);
    sorted->rows.insert(sorted->rows.begin() + 1, std::make_shared<Entry>(L"added.txt", 1, false));
    view.Show(sorted);
    Check(old.expired() && view.SelectedCount() == 1, "release previous snapshot after remapping selection");
    view.SetFilter(L"large.txt");
    Check(view.SelectedCount() == 1 && view.VisibleRows() == 1, "selection follows its name after insertion");
    view.SetFilter({});
    sorted = std::make_shared<Listing>(*sorted);
    sorted->rows.erase(sorted->rows.begin() + 1);
    view.Show(sorted);
    view.SetSort(FileView::SortColumn::Name);
    Check(view.VisibleRow(0)->directory && view.VisibleRow(1)->name == L"small.txt", "reverse provider order");
    view.SetSort(FileView::SortColumn::Name);
    view.SetFilter(L".txt");
    Check(view.VisibleRows() == 3 && view.VisibleRow(0)->name == L"large.txt", "filter keeps provider order");
    view.SetFilter({});
    view.SetSort(FileView::SortColumn::Size);
    Check(view.VisibleRow(0)->name == L"folder" && view.VisibleRow(1)->name == L"small.txt" &&
              view.VisibleRow(3)->name == L"large.txt",
          "size sort");
    view.SetFilter({});
    view.Show(listing);
    view.Draw(renderer, renderer.ClientRect());
    CheckTheme(renderer, false);
    Check(renderer.SavePng(L"light.png"), "save light preview");
    Check(view.KeyDown(VK_DOWN) && view.KeyDown(VK_RETURN) && opened == L"C:\\Projects\\Anvil\\assets", "enter");
    Check(view.KeyDown(VK_BACK) && opened == L"C:\\Projects", "parent");
    Check(view.KeyDown(VK_F5) && opened == listing->path, "refresh");
    view.SetDark(true);
    view.Draw(renderer, renderer.ClientRect());
    CheckTheme(renderer, true);
    Check(renderer.SavePng(L"dark.png"), "save dark preview");
    Check(view.Wheel({100, 150}, -10) && !view.Tick(.05f).Empty(), "scroll");
    view.Draw(renderer, renderer.ClientRect());
    Check(view.LiveRows() < 24, "slot reuse");
    Check(view.KeyDown('A', shortcut::Ctrl), "select large directory");
    view.Draw(renderer, renderer.ClientRect());
    Check(view.LiveRows() < 24, "multi selection stays virtualized");
    view.Press({24, 92}, false);
    view.Release({24, 92});
    Check(!view.SelectedCount() && view.LiveRows() < 24, "header clears all 100000 rows after scrolling");
    auto* scroll = dynamic_cast<xgui::ScrollView*>(view.HitTest({100, 128}));
    Check(scroll && scroll->MaxOffset() > 1000, "large directory scroll range");
    scroll->ScrollTo(36 * 21 + 7);
    view.Draw(renderer, renderer.ClientRect());
    view.Press({24, 121}, false);
    view.Release({24, 121});
    Check(view.SelectedCount() == 1 && view.LiveRows() < 24, "scrolled checkbox still uses a virtual row");
    const auto selectedName = view.VisibleRow(21)->name;
    view.SetFilter(selectedName);
    Check(view.SelectedCount() == 1 && view.VisibleRow(0)->name == selectedName, "checked the scrolled item");
    std::printf("100000 items, %d live rows, Fluent=%d, MDL2=%d\n", view.LiveRows(),
                renderer.HasFontFamily(L"Segoe Fluent Icons"), renderer.HasFontFamily(L"Segoe MDL2 Assets"));

    auto empty = std::make_shared<Listing>();
    empty->path = L"C:\\";
    empty->complete = true;
    view.Show(empty);
    view.Draw(renderer, renderer.ClientRect());
    Check(view.KeyDown(VK_BACK) && opened == kComputerPath && !view.KeyDown(VK_RETURN), "drive root and empty selection");

    renderer.SetBackdrop(renderer.AddMaterial(xgui::MicaSpec(false)));
    renderer.Draw({}, renderer.ClientRect());
    CheckTheme(renderer, false);
}

void TestDetailColumns() {
    xgui::Renderer renderer;
    Check(renderer.InitOffscreen(1440, 400), "details header renderer");
    FileView view([](std::wstring) {}, {}, [](FileOperationRequest) {});
    auto listing = std::make_shared<Listing>();
    listing->path = L"C:\\Projects\\Anvil";
    listing->complete = listing->watching = true;
    listing->rows = {
        std::make_shared<Entry>(L"Anvil.FileDeck.exe", 4194304, false, 133900000000000000ull),
        std::make_shared<Entry>(L"build.log", 720, false, 133800000000000000ull),
        std::make_shared<Entry>(L"文件工作台界面设计与交互说明.json", 1735, false, 133700000000000000ull),
        std::make_shared<Entry>(L"文件工作台界面设计与交互说明.pdf", 85361, false, 133600000000000000ull)
    };
    view.Show(listing);
    const auto draw = [&] { view.Draw(renderer, renderer.ClientRect()); };
    const auto click = [&](float x) {
        view.Press({x, 92}, false);
        view.Release({x, 92});
        draw();
    };
    for (int width : {1440, 840, 520, 410, 360, 252}) {
        const int dpi = width == 1440 ? 96 : width == 520 ? 120 : 144;
        renderer.Resize(MulDiv(width, dpi, 96), MulDiv(400, dpi, 96), static_cast<float>(dpi));
        view.SetDark(width == 840);
        draw();
        std::vector<xgui::Rect> headers;
        Check(dynamic_cast<xgui::Checkbox*>(view.HitTest({24, 92})), "select all before sortable headers");
        for (float x = 40; x < width;) {
            auto* header = dynamic_cast<xgui::Button*>(view.HitTest({x + 1, 92}));
            Check(header && header->Bounds().x == x && header->Bounds().R() > x, "continuous header hit areas");
            headers.push_back(header->Bounds());
            x = header->Bounds().R();
            Check(view.HitTest({x - 1, 92}) == header, "far end belongs to same column");
        }
        const int count = width >= 520 ? 4 : width >= 410 ? 3 : width >= 260 ? 2 : 1;
        Check(headers.size() == count && headers.back().R() == width, "columns reflow within viewport");
        if (count != 4) continue;
        Check(headers[0].R() > width * .32f && headers[0].R() < width * .44f && headers[2].w >= 140,
              "name column shares extra width and full timestamps fit");
        if (width == 1440) {
            std::vector<uint8_t> pixels;
            int w = 0, h = 0;
            Check(renderer.ReadPixels(&pixels, &w, &h) && w == width && h >= 140, "read first details frame");
            const auto hasInk = [&](int x, int cy) {
                for (int y = cy - 8; y < cy + 8; ++y)
                    for (int i = x; i < x + 10; ++i)
                        if (pixels[(y * w + i) * 4 + 2] < 180) return true;
                return false;
            };
            for (int x : {64, int(headers[1].x) + 12, int(headers[2].x) + 12, width - 46})
                Check(hasInk(x, 92) && hasInk(x, 128), "first row aligns with all four headers on first paint");
            Check(renderer.SavePng(L"details-wide.png"), "save wide columns");
            click(headers[0].R() - 6);
            Check(view.VisibleRow(0)->name == listing->rows.back()->name, "sort from trailing space in name header");
            click(headers[1].R() - 6);
            Check(view.VisibleRow(1)->name == listing->rows[2]->name, "type column sort");
            click(headers[2].R() - 6);
            Check(view.VisibleRow(0)->name == listing->rows.back()->name, "time column sort");
            click(headers[3].x + 6);
            Check(view.VisibleRow(0)->name == L"build.log", "size column sort");
            click(headers[3].x + 6);
            Check(view.VisibleRow(0)->name == L"Anvil.FileDeck.exe", "reverse size column sort");
        } else if (width == 840) {
            Check(renderer.SavePng(L"details-dark-150.png"), "save dark size sort");
        } else {
            Check(renderer.SavePng(L"details-compact-125.png"), "save compact columns");
            Check(view.KeyDown(VK_DOWN) && view.KeyDown(VK_F2), "begin rename in compact details");
            draw();
            Check(view.FocusedInput() && view.FocusedInput()->Bounds().R() < headers[1].x,
                  "rename stays inside name column");
            view.KeyDown(VK_ESCAPE);
        }
    }
}

void TestScrollClipping() {
    xgui::Renderer renderer;
    Check(renderer.InitOffscreen(640, 408), "scroll clipping renderer");
    auto listing = std::make_shared<Listing>();
    listing->path = L"C:\\Projects\\Anvil";
    listing->complete = listing->watching = true;
    for (int i = 0; i < 60; ++i)
        listing->rows.push_back(std::make_shared<Entry>(
            L"文件名滚动边界测试-very-long-document-" + std::to_wstring(i) + L".json", 1024, false, 133900000000000000ull));

    using Mode = FileView::ViewMode;
    for (int dpi : {96, 120, 144, 192}) {
        renderer.Resize(MulDiv(640, dpi, 96), MulDiv(408, dpi, 96), static_cast<float>(dpi));
        FileView view([](std::wstring) {});
        view.SetDark(dpi == 120 || dpi == 192);
        view.Show(listing);
        for (auto mode : {Mode::Details, Mode::List, Mode::MediumIcons, Mode::LargeIcons}) {
            view.SetViewMode(mode);
            view.Tick(.25f); // 固定栏的基准帧要等视图按钮的选中背景归位。
            const auto full = renderer.ClientRect();
            view.Draw(renderer, full);
            const xgui::Point point{100, 160};
            auto* scroll = dynamic_cast<xgui::ScrollView*>(view.HitTest(point));
            Check(scroll && scroll->MaxOffset() > 72, "scrollable file viewport");
            const auto box = scroll->Bounds();
            std::vector<uint8_t> initial, frame;
            int w = 0, h = 0;
            Check(renderer.ReadPixels(&initial, &w, &h), "read fixed bars before scrolling");
            const float scale = renderer.Scale();
            const int top = static_cast<int>(box.y * scale) * w * 4;
            const int bottom = static_cast<int>(std::ceil(box.B() * scale)) * w * 4;
            const auto checkBars = [&] {
                Check(renderer.ReadPixels(&frame, &w, &h), "read scrolled frame");
                Check(std::equal(initial.begin(), initial.begin() + top, frame.begin()), "rows stay below the header");
                Check(std::equal(initial.begin() + bottom, initial.end(), frame.begin() + bottom),
                      "rows stay above the status bar");
            };
            if (mode == Mode::Details && dpi == 96) {
                scroll->ScrollTo(18);
                view.Draw(renderer, full);
                checkBars();
                // 首行滚出一半后，剩余的字形仍应与原位置的下半行一致。
                for (int y = 0; y < 10; ++y) {
                    const int dst = top + y * w * 4;
                    const auto src = initial.begin() + dst + 18 * w * 4;
                    Check(std::equal(src, src + 200 * 4, frame.begin() + dst), "keep partially visible filename");
                }
                Check(renderer.SavePng(L"details-scrolled.png"), "save clipped file rows");
            }
            // 详细信息行高 36，偏移 30 时首尾行都露出一小段，但两个文件名均在视口外。
            scroll->ScrollTo(30);
            view.Draw(renderer, full);
            checkBars();
            for (float step : {-1.f, 1.f}) {
                Check(view.Wheel(point, step), "wheel in file viewport");
                for (float dt : {.016f, .032f, .4f}) {
                    const auto dirty = view.Tick(dt);
                    Check(!dirty.Empty(), "wheel produces scroll frames");
                    // 与 InvalidateRect / WM_PAINT 一致，脏区向外取整到物理像素。
                    view.Draw(renderer, xgui::Rect::LTRB(std::floor(dirty.x * scale) / scale,
                                                        std::floor(dirty.y * scale) / scale,
                                                        std::ceil(dirty.R() * scale) / scale,
                                                        std::ceil(dirty.B() * scale) / scale));
                    checkBars();
                }
            }
        }
    }
}

void TestScrollbarHover() {
    xgui::Renderer renderer;
    Check(renderer.InitOffscreen(640, 408), "scrollbar hover renderer");
    auto listing = std::make_shared<Listing>();
    listing->path = L"C:\\Projects\\Anvil";
    listing->complete = listing->watching = true;
    for (int i = 0; i < 60; ++i)
        listing->rows.push_back(std::make_shared<Entry>(L"scroll-" + std::to_wstring(i) + L".txt", 1024, false));

    FileView view([](std::wstring) {});
    view.Show(listing);
    view.Tick(.25f);
    view.Draw(renderer, renderer.ClientRect());
    auto* scroll = dynamic_cast<xgui::ScrollView*>(view.HitTest({100, 160}));
    Check(scroll && scroll->MaxOffset() > 72, "scrollbar hover viewport");
    const auto box = scroll->Bounds();
    const int right = static_cast<int>(box.R());
    const int thumbRow = static_cast<int>(box.y) + 20;
    std::vector<uint8_t> frame;
    int w = 0, h = 0;
    auto grab = [&] { Check(renderer.ReadPixels(&frame, &w, &h), "read scrollbar frame"); };
    auto lum = [&](int x, int y) {
        const size_t i = (static_cast<size_t>(y) * w + x) * 4;
        return frame[i] + frame[i + 1] + frame[i + 2];
    };
    auto darkCount = [&](int y) {
        int count = 0;
        for (int x = right - 20; x < right; ++x) count += lum(x, y) < 600 ? 1 : 0;
        return count;
    };
    auto arrowPixels = [&] {
        int count = 0;
        for (int y = static_cast<int>(box.y) + 5; y < static_cast<int>(box.y) + 18; ++y)
            for (int x = right - 13; x < right - 5; ++x) count += lum(x, y) < 550 ? 1 : 0;
        return count;
    };
    grab();
    Check(darkCount(thumbRow) <= 3, "rest scrollbar stays thin");
    Check(arrowPixels() == 0, "rest scrollbar hides arrows");
    const int trackY = static_cast<int>(box.B()) - 12;
    const int trackRest = lum(right - 8, trackY);
    view.Move({box.R() - 6.f, box.CY()});
    for (int i = 0; i < 40; ++i) view.Tick(.016f);
    view.Draw(renderer, renderer.ClientRect());
    grab();
    Check(trackRest - lum(right - 8, trackY) >= 12, "hover reveals a subtle scrollbar track");
    const int hotWidth = darkCount(thumbRow);
    Check(hotWidth >= 4 && hotWidth <= 8, "hover thumb grows smoothly");
    Check(arrowPixels() >= 4, "hover shows end arrows");
    // 右缘 3px 只剩 10% 的淡色轨道，没有贴边的旧粗滑块。
    Check(lum(right - 3, thumbRow) >= 650, "hover thumb stays inset from the edge");
    Check(renderer.SavePng(L"scrollbar-hover.png"), "save scrollbar hover frame");
}

void TestViews() {
    TestDetailColumns();
    TestScrollClipping();
    TestScrollbarHover();
    xgui::Renderer renderer;
    Check(renderer.InitOffscreen(840, 520), "views renderer");
    auto& popups = xgui::PopupHost::Instance();
    popups.Attach(&renderer, renderer.ClientRect());
    auto listing = std::make_shared<Listing>();
    listing->path = L"C:\\Projects\\Anvil";
    listing->complete = listing->watching = true;
    for (const auto* name : {L"assets", L"docs", L"src", L"tests", L"third_party", L"tools", L"设计稿"})
        listing->rows.push_back(std::make_shared<Entry>(name, 0, true));
    for (const auto* name : {L"build.bat", L"CMakeLists.txt", L"FileDeck.exe", L"layout.json", L"main.cpp",
                             L"README.md", L"workbench-light.png", L"界面设计与交互说明.txt", L"调试日志.log"})
        listing->rows.push_back(std::make_shared<Entry>(name, 1024, false));
    std::vector<Row> targets;
    std::wstring opened;
    FileView view([&](std::wstring path) { opened = std::move(path); }, {}, [](FileOperationRequest) {});
    view.SetShellMenu([&](ShellRequest r) {
        if (r.kind == ShellRequest::Load) targets = std::move(r.target.rows);
    });
    auto draw = [&] { view.Draw(renderer, renderer.ClientRect()); };
    auto click = [&](xgui::Point p, int mods = 0) {
        view.Press(p, false, mods);
        view.Release(p);
        view.Tick(.25f);
        draw();
    };
    auto checkFocus = [&](int i) {
        Check(view.KeyDown(VK_F2), "rename in current mode");
        draw();
        Check(view.FocusedInput() && view.FocusedInput()->Text() == view.VisibleRow(i)->name, "rename exact item");
        const auto box = view.FocusedInput()->Bounds();
        Check(view.KeyDown(VK_ESCAPE), "cancel rename");
        return box;
    };
    using Mode = FileView::ViewMode;
    view.Show(listing);
    draw();
    Check(view.View() == Mode::Details, "default details mode");
    click({746, 16});
    Check(view.View() == Mode::List && renderer.SavePng(L"view-list.png"), "toolbar list mode");
    click({100, 122});
    checkFocus(1);
    click({814, 16});
    Check(view.View() == Mode::LargeIcons && renderer.SavePng(L"view-large.png"), "toolbar large icons");
    const auto edit = checkFocus(1);
    Check(edit.Contains({211, 172}) && !edit.Contains({74, 172}), "rename follows second icon");
    Check(view.KeyDown(VK_DOWN) && view.KeyDown(VK_RIGHT), "grid navigation");
    checkFocus(8);
    Check(view.KeyDown(VK_LEFT, shortcut::Shift) && view.SelectedCount() == 2, "extend horizontally");
    Check(view.ContextMenu() && targets.size() == 2 && targets[0] == view.VisibleRow(7) &&
          targets[1] == view.VisibleRow(8) && view.MenuAnchor().x > 140, "keyboard menu on current cell");
    popups.Key(VK_ESCAPE);
    popups.Tick(.25f);
    click({755, 350});
    Check(view.SelectedCount() == 0, "empty last-row cell clears selection");
    view.Press({211, 120}, false);
    view.Move({348, 236});
    Check(view.SelectedCount() == 4, "rectangular preview across two rows");
    view.Release({348, 236});
    Check(view.ContextMenu(xgui::Point{348, 236}) && targets.size() == 4 &&
          targets[0] == view.VisibleRow(1) && targets[1] == view.VisibleRow(2) &&
          targets[2] == view.VisibleRow(7) && targets[3] == view.VisibleRow(8), "grid context targets");
    popups.Key(VK_ESCAPE);
    popups.Tick(.25f);
    view.Press({348, 236}, false, shortcut::Ctrl);
    view.Move({622, 350});
    Check(view.SelectedCount() == 7, "toggle rectangle clipped by partial row");
    view.Release({622, 350});
    Check(view.SelectedCount() == 7, "grid toggle commit agrees with preview");
    Check(view.KeyDown('V', shortcut::Alt) && view.OpenMenuIndex() == 1, "open view menu");
    for (int i = 0; i < 3; ++i) Check(popups.Key(VK_DOWN), "navigate view menu");
    Check(popups.Key(VK_RETURN) && view.View() == Mode::MediumIcons, "medium icons from menu");
    popups.Tick(.25f);
    view.Tick(.25f);
    view.SetDark(true);
    draw();
    Check(view.SelectedCount() == 7 && renderer.SavePng(L"view-medium.png"), "selection across modes");
    click({182, 190});
    checkFocus(8);
    view.SetFrame({0, 0, 364, 520});
    draw();
    const int beforeScrollbarClick = view.SelectedCount();
    view.Press({348, 300}, false);
    view.Release({348, 300});
    Check(view.SelectedCount() == beforeScrollbarClick, "scrollbar does not select a file");
    Check(checkFocus(8).Contains({294, 314}), "reflow to three columns");
    Check(view.KeyDown('F', shortcut::Ctrl), "narrow filter");
    draw();
    Check(view.FocusedInput()->Bounds().w >= 100, "narrow filter has space");
    view.Char('j');
    Check(view.VisibleRows() == 1 && view.KeyDown(VK_ESCAPE), "filter in grid");
    Check(view.Invoke("view.details") && view.View() == Mode::Details, "return to details");
    view.SetFrame(renderer.ClientRect());
    draw();
    Check(view.Invoke("view.large"), "large icon action");
    draw();
    view.Press({211, 120}, true);
    view.Release({211, 120});
    Check(opened == L"C:\\Projects\\Anvil\\docs", "grid double-click opens correct folder");
    popups.CloseAll();
}

void TestIcons() {
    const auto dir = std::filesystem::temp_directory_path() / L"filedeck-icons-test";
    std::error_code ignored;
    std::filesystem::remove_all(dir, ignored);
    std::filesystem::create_directories(dir / L"sub", ignored);
    {
        std::ofstream file(dir / L"note.txt");
        file << "hello";
    }
    std::atomic<int> notified{0};
    ShellIcons icons([&] { ++notified; });
    const auto text = ShellIconKey::ForEntry(dir.native(), L"note.txt", false, true);
    const auto otherText = ShellIconKey::ForEntry(L"C:\\elsewhere", L"report.v2.TXT", false, true);
    Check(text.source == ShellIconKey::Source::FileType && text.name == L".txt" && text == otherText,
          "type cache ignores path and extension case");
    Check(ShellIconKey::ForEntry({}, L"remote.txt", false, true) == text, "remote uses local type association");
    Check(ShellIconKey::ForEntry({}, L"remote.exe", false, true).source == ShellIconKey::Source::FileType,
          "no remote item lookup");
    for (const auto* name : {L"app.EXE", L"link.lnk", L"custom.ico"}) {
        const auto key = ShellIconKey::ForEntry(dir.native(), name, false, true);
        Check(key.source == ShellIconKey::Source::Item && key.name == (dir / name).native(), "per-item icon");
    }
    auto request = [&](const ShellIconKey& key) {
        const int before = notified.load();
        Check(!icons.Get(key), "uncached icon pending");
        const auto deadline = GetTickCount64() + 5000;
        while (notified.load() == before && GetTickCount64() < deadline) Sleep(10);
        Check(notified.load() > before, "icon notify");
        return icons.Get(key);
    };
    const auto image = request(text);
    Check(image && image->width > 0 && image->height > 0 &&
              image->bgra.size() == static_cast<size_t>(image->width) * image->height * 4,
          "shell icon loaded");
    bool premultiplied = true;
    for (size_t i = 0; i < image->bgra.size(); i += 4) {
        if (image->bgra[i] > image->bgra[i + 3] || image->bgra[i + 1] > image->bgra[i + 3] ||
            image->bgra[i + 2] > image->bgra[i + 3]) {
            premultiplied = false;
            break;
        }
    }
    Check(premultiplied, "shell icon premultiplied");
    Check(icons.Get(otherText) == image, "same extension reuses image");

    const auto missing = ShellIconKey::ForEntry(dir.native(), L"missing.exe", false, false);
    Check(!request(missing) && !icons.Get(missing), "missing item negative cache");

    xgui::Renderer renderer;
    Check(renderer.InitOffscreen(840, 520), "icons renderer");
    auto listing = std::make_shared<Listing>();
    listing->path = dir.wstring();
    listing->complete = listing->watching = true;
    listing->rows.push_back(std::make_shared<Entry>(L"sub", 0, true, 0, FILE_ATTRIBUTE_DIRECTORY));
    listing->rows.push_back(std::make_shared<Entry>(L"note.txt", 5, false, 0, FILE_ATTRIBUTE_NORMAL));
    listing->rows.push_back(std::make_shared<Entry>(L"second.TXT", 0, false));
    listing->rows.push_back(std::make_shared<Entry>(L"test.png", 0, false));
    listing->rows.push_back(std::make_shared<Entry>(L"untitled", 0, false));
    auto cache = std::make_shared<FileIconCache>();
    FileView view([](std::wstring) {}, {}, {}, &icons, cache);
    view.Show(listing);
    auto drawIcons = [&](FileView::ViewMode mode, bool smallIcon) {
        view.SetViewMode(mode);
        xgui::DrawList draw;
        std::vector<uint32_t> handles;
        const auto deadline = GetTickCount64() + 5000;
        do {
            draw.Reset();
            handles.clear();
            view.Paint(renderer, draw, renderer.ClientRect());
            for (const auto& cmd : draw.cmds)
                if (cmd.op == xgui::Op::Bitmap) handles.push_back(cmd.a);
            if (handles.size() == listing->rows.size()) break;
            Sleep(10);
        } while (GetTickCount64() < deadline);
        Check(handles.size() == listing->rows.size(), "every row draws a Shell bitmap");
        const auto expected = icons.Get(ShellIconKey::ForEntry({}, L"sample.txt", false, smallIcon));
        Check(expected && handles[1] == handles[2] && handles[1] == cache->Upload(renderer, expected),
              "both text rows use the Shell association at the requested size");
        renderer.Draw(draw, renderer.ClientRect());
    };
    drawIcons(FileView::ViewMode::Details, true);
    Check(renderer.SavePng(L"icons.png"), "save icons preview");
    drawIcons(FileView::ViewMode::List, true);
    drawIcons(FileView::ViewMode::MediumIcons, false);
    drawIcons(FileView::ViewMode::LargeIcons, false);
    Check(renderer.SavePng(L"icons-large.png"), "large shell icon preview");
    auto remote = std::make_shared<Listing>(*listing);
    remote->path = L"sftp://42/files";
    remote->watching = false;
    view.Show(remote);
    drawIcons(FileView::ViewMode::Details, true);
    std::filesystem::remove_all(dir, ignored);
}

void TestWorkbench() {
    xgui::Renderer renderer;
    Check(renderer.InitOffscreen(1320, 800), "workbench renderer");
    const auto layout = std::filesystem::temp_directory_path() / L"filedeck-workbench-test" / L"layout.json";
    const auto settings = layout.parent_path() / L"settings.json";
    std::error_code ignored;
    std::filesystem::remove(layout, ignored);
    std::filesystem::remove(settings, ignored);
    std::wstring opened;
    Workbench workbench([&](std::wstring path) { opened = std::move(path); }, {}, {}, layout.wstring());
    auto listing = std::make_shared<Listing>();
    listing->path = L"C:\\Projects\\Anvil";
    listing->complete = listing->watching = true;
    listing->rows.push_back(std::make_shared<Entry>(L"assets", 0, true, 133900000000000000ull, FILE_ATTRIBUTE_DIRECTORY));
    listing->rows.push_back(std::make_shared<Entry>(L"README.md", 2048, false, 133900000000000000ull, FILE_ATTRIBUTE_NORMAL));
    listing->rows.push_back(std::make_shared<Entry>(L"build.bat", 512, false, 133800000000000000ull, FILE_ATTRIBUTE_NORMAL));
    listing->rows.push_back(std::make_shared<Entry>(L"main.cpp", 100000, false, 133700000000000000ull, FILE_ATTRIBUTE_NORMAL));
    workbench.Show(listing);
    workbench.Draw(renderer, renderer.ClientRect());
    for (int i = 0; i < 200 && workbench.Terminal().ScreenText().find(L"PS") == std::wstring::npos; ++i) {
        workbench.Tick(.016f);
        Sleep(25);
    }
    workbench.Draw(renderer, renderer.ClientRect());
    Check(workbench.VisibleRows() == 4 && workbench.LiveRows() > 0, "workbench rows");
    Check(workbench.Terminal().Started() && workbench.Terminal().Cols() > 20, "workbench terminal started");
    Check(renderer.SavePng(L"workbench-light.png"), "save workbench light");
    workbench.OpenSettings();
    workbench.Tick(.25f);
    workbench.Draw(renderer, renderer.ClientRect());
    Check(workbench.SettingsOpen() && renderer.SavePng(L"workbench-settings.png"), "settings page");
    workbench.Blur();
    Check(workbench.SettingsOpen() && !workbench.HitTest({12, 114}) && !workbench.HitTest({600, 640}),
          "page survives focus loss and hides workbench controls");
    workbench.Press({80, 54}, false);
    workbench.Release({80, 54});
    Check(!workbench.SettingsOpen() && workbench.CurrentPath() == listing->path, "return from settings");
    workbench.Draw(renderer, renderer.ClientRect());
    workbench.SetThemePreference(Workbench::ThemePreference::Dark);
    Check(workbench.Theme() == Workbench::ThemePreference::Dark && std::filesystem::exists(settings),
          "settings persisted");
    workbench.SetThemePreference(Workbench::ThemePreference::System);

    const float headerY = workbench.FileTabBarRect().B() + 60;
    workbench.Press({820, headerY}, false);
    workbench.Release({820, headerY});
    workbench.Draw(renderer, renderer.ClientRect());
    Check(workbench.VisibleRow(1)->name == L"main.cpp" && workbench.VisibleRow(3)->name == L"README.md",
          "workbench sort by modified time");

    // 关闭工具箱
    workbench.Move({190, 88});
    workbench.Draw(renderer, renderer.ClientRect());
    workbench.Press({190, 88}, false);
    workbench.Release({190, 88});
    Check(!workbench.PanelVisible("panel.toolbox"), "close panel");
    Check(std::filesystem::exists(layout), "layout saved");
    workbench.TogglePanel("panel.toolbox");
    Check(workbench.PanelVisible("panel.toolbox"), "restore panel");

    // 拖动左分隔条
    workbench.Press({211, 300}, false);
    workbench.Move({263, 300});
    workbench.Release({263, 300});
    workbench.Draw(renderer, renderer.ClientRect());
    {
        std::ifstream file(layout);
        const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        Check(text.find("\"left\": 260") != std::string::npos, "splitter drag persisted");
    }

    // 命令面板
    workbench.KeyDown('P', shortcut::Ctrl | shortcut::Shift);
    workbench.Char(L'r');
    workbench.Char(L'e');
    workbench.Tick(.25f);
    workbench.Draw(renderer, renderer.ClientRect());
    Check(renderer.SavePng(L"workbench-palette.png"), "save workbench palette");
    Check(workbench.KeyDown(VK_ESCAPE), "close palette");

    // Git 面板：仓库根目录异步探测
    auto repoListing = std::make_shared<Listing>(*listing);
    repoListing->path = std::filesystem::weakly_canonical(std::filesystem::current_path() / L"..").wstring();
    workbench.Show(repoListing);
    for (int i = 0; i < 80; ++i) {
        workbench.Tick(.016f);
        Sleep(25);
    }
    workbench.Draw(renderer, renderer.ClientRect());
    const auto selectPage = [&](float x) {
        const xgui::Point p{x, 783};
        workbench.Move(p);
        workbench.Press(p, false);
        workbench.Release(p);
        workbench.Draw(renderer, renderer.ClientRect());
        std::ifstream file(layout);
        return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    };
    Check(selectPage(162).find("\"leftPage\": \"panel.git\"") != std::string::npos, "switch to changes");
    Check(renderer.SavePng(L"workbench-git.png"), "save workbench git");
    Check(selectPage(227).find("\"leftPage\": \"panel.git.commits\"") != std::string::npos,
          "switch from changes to commits");
    Check(renderer.SavePng(L"workbench-commits.png"), "save git commits");
    selectPage(32);

    workbench.SetDark(true);
    workbench.Tick(.016f);
    workbench.Draw(renderer, renderer.ClientRect());
    Check(renderer.SavePng(L"workbench-dark.png"), "save workbench dark");

    // P0：窄窗口仍能找到操作，面板全部关闭后保留恢复入口。
    auto local = std::make_shared<Listing>();
    local->path = std::filesystem::current_path().wstring();
    local->complete = local->watching = true;
    local->rows.push_back(std::make_shared<Entry>(L"PLAN.md", 1, false));
    workbench.Show(local);
    xgui::PopupHost::Instance().Attach(&renderer, renderer.ClientRect());
    workbench.Draw(renderer, renderer.ClientRect());
    Check(workbench.ContextMenu(xgui::Point{500, 360}), "favorite context menu");
    Check(xgui::PopupHost::Instance().Key(VK_END) &&
              xgui::PopupHost::Instance().Key(VK_RETURN) &&
              workbench.OperationStatus() == L"已添加到收藏夹",
          "add favorite from path context menu");
    xgui::PopupHost::Instance().Tick(.2f);
    Check(workbench.ContextMenu(xgui::Point{500, 360}), "duplicate favorite context menu");
    Check(xgui::PopupHost::Instance().Key(VK_END) &&
              xgui::PopupHost::Instance().Key(VK_RETURN) &&
              workbench.OperationStatus() == L"已在收藏夹中",
          "duplicate favorite feedback");
    xgui::PopupHost::Instance().CloseAll();
    xgui::PopupHost::Instance().Tick(.2f);

    renderer.Resize(520, 800, 96.f);
    workbench.Draw(renderer, renderer.ClientRect());
    Check(!workbench.MoreButtonRect().Empty(), "narrow more actions button");
    const auto more = workbench.MoreButtonRect();
    workbench.Move({more.CX(), more.CY()});
    workbench.Tick(.7f);
    Check(workbench.TooltipVisible(), "toolbar tooltip");
    workbench.Press({more.CX(), more.CY()}, false);
    workbench.Release({more.CX(), more.CY()});
    Check(xgui::PopupHost::Instance().Count() > 0, "more actions menu opens");
    xgui::PopupHost::Instance().CloseAll();
    xgui::PopupHost::Instance().Tick(.2f);

    for (const char* id : {"panel.toolbox", "panel.remote", "panel.github", "panel.git", "panel.git.commits", "panel.tabs", "panel.quick",
                           "panel.favorites", "panel.pc", "panel.network", "panel.terminal"})
        workbench.TogglePanel(id);
    workbench.Draw(renderer, renderer.ClientRect());
    Check(!workbench.RestorePanelsRect().Empty(), "restore panels entry");
    const auto restore = workbench.RestorePanelsRect();
    workbench.Press({restore.CX(), restore.CY()}, false);
    workbench.Release({restore.CX(), restore.CY()});
    workbench.Draw(renderer, renderer.ClientRect());
    Check(workbench.PanelVisible("panel.toolbox") && workbench.PanelVisible("panel.terminal"),
          "restore all panels");
    xgui::PopupHost::Instance().Attach(nullptr, {});
}

struct TemporarySettings {
    std::wstring directory;
    explicit TemporarySettings(const std::wstring& parent = L".") {
        Check(xgfs::CreateTempDir(parent, directory), "create isolated workbench settings");
    }
    ~TemporarySettings() { xgfs::Remove(directory, true); }
    std::wstring Layout() const { return xgfs::Join(directory, L"layout.json"); }
};

void TestGitPanels() {
    TemporarySettings config(L"");
    const auto outside = std::filesystem::path(config.directory) / L"outside";
    std::filesystem::create_directory(outside);
    std::ofstream(std::filesystem::path(config.Layout()))
        << R"({"left":150,"panels":{"panel.terminal":false}})";
    xgui::Renderer renderer;
    Check(renderer.InitOffscreen(900, 430), "git panel renderer");
    std::counting_semaphore<> listingReady{0};
    LocalDirectory provider([&] { listingReady.release(); });
    auto gitReady = std::make_shared<std::binary_semaphore>(0);
    Workbench bench([&](std::wstring path) { provider.Open(std::move(path)); }, {}, {}, config.Layout(),
                    nullptr, [gitReady] { gitReady->release(); });
    const auto draw = [&] { bench.Draw(renderer, renderer.ClientRect()); };
    const auto open = [&](const std::filesystem::path& path) {
        bench.OpenFolders(path.wstring(), {});
        for (;;) {
            Check(listingReady.try_acquire_for(5s), "timeout waiting for git test directory");
            const auto listing = provider.Take();
            if (!listing) continue; // Open 会丢弃上一目录尚未消费的监听快照。
            Check(!listing->error && listing->watching, "read watched git test directory");
            bench.ShowPane(listing, false);
            if (listing->complete) break;
        }
        draw();
    };
    const auto sync = [&] {
        // 窗口空闲、动画计时器已关闭时，仅收到后台通知才 Tick。
        Check(gitReady->try_acquire_for(10s), "git completion must wake an idle workbench");
        const auto dirty = bench.Tick(0);
        Check(dirty.Contains({50, 125}), "git completion repaints the left panel");
        bench.Draw(renderer, dirty);
    };
    const auto select = [&](float x) {
        const xgui::Point tab{x, 413};
        bench.Press(tab, false);
        bench.Release(tab);
        draw();
    };
    const auto text = [&](float y) {
        bench.Move({50, y});
        const auto value = bench.TooltipText();
        bench.Move({-1, -1});
        return value;
    };
    open(outside);
    sync();
    select(94);
    Check(text(88) == L"Git 更改" && text(125) == L"此目录非Git目录", "changes outside a repository");
    select(131);
    Check(text(88) == L"Git 提交" && text(125) == L"此目录非Git目录", "commits outside a repository");

    const auto root = std::filesystem::current_path();
    open(root.wstring() + L"\\");
    sync();
    const auto title = text(88);
    Check(title.starts_with(L"Git 提交") && title.find(L'(') != std::wstring::npos && !text(125).empty(),
          "first visit to repository root shows commits");
    select(94);
    const auto branch = text(125);
    Check(text(88).starts_with(L"Git 更改") && !branch.empty(), "changes page shows branch");
    open(root / L"src");
    sync();
    Check(text(125) == branch, "subdirectory belongs to the same worktree");
    open(root);
    sync();
    Check(text(125) == branch, "return to repository root");
    open(outside);
    Check(text(125) == L"正在检查 Git…", "previous branch cleared on navigation");
    sync();
    Check(text(88) == L"Git 更改" && text(125) == L"此目录非Git目录", "leaving a repository retains selected page");

    // 只在独立仓库检查 .git 时间戳，开发目录可能同时被其他 Git 客户端写入。
    const auto empty = outside.parent_path() / L"empty repo";
    const auto arg = L"\"" + empty.wstring() + L"\"";
    Check(_wspawnlp(_P_WAIT, L"git.exe", L"git.exe", L"init", L"-q", arg.c_str(), nullptr) == 0,
          "initialize isolated git repository");
    const auto stamp = std::filesystem::last_write_time(empty / L".git");
    select(131);
    open(empty);
    sync();
    Check(text(125) == L"暂无提交", "repository with no commits is still recognized");
    Check(std::filesystem::last_write_time(empty / L".git") == stamp, "git query must not update watched .git");

    open(root);
    Check(gitReady->try_acquire_for(10s), "git result pending before switching directories");
    auto computer = std::make_shared<Listing>();
    computer->path = kComputerPath;
    computer->complete = true;
    bench.Show(computer);
    bench.Tick(0);
    draw();
    Check(text(125) == L"此目录非Git目录", "discard completed git result after navigation");
}

void TestSidebars() {
    TemporarySettings config;
    std::ofstream(std::filesystem::path(config.Layout()))
        << R"({"left":150,"right":170,"panels":{"panel.terminal":false,"panel.quick":false}})";
    xgui::Renderer renderer;
    Check(renderer.InitOffscreen(820, 430), "sidebar renderer");
    std::wstring opened;
    Workbench bench([&](std::wstring path) { opened = std::move(path); }, {}, [](FileOperationRequest) {},
                    config.Layout(), nullptr, {}, [](std::wstring, int, std::wstring, std::wstring) {});
    auto listing = std::make_shared<Listing>();
    listing->path = L"C:\\Projects\\Anvil-FileDeck-中文目录-📂-2026";
    listing->complete = true;
    listing->rows.push_back(std::make_shared<Entry>(L"main.cpp", 32, false));
    bench.Show(listing);
    bench.SetDrives(SampleDrives());
    std::vector<RemoteConnection> connections;
    for (uint32_t id = 1; id <= 8; ++id) {
        RemoteConnection conn;
        conn.id = id;
        conn.target = L"dev@server-" + std::to_wstring(id) + L".example.com:2222";
        conn.host = L"server-" + std::to_wstring(id) + L".example.com";
        conn.user = L"dev";
        conn.port = 2222;
        connections.push_back(conn);
    }
    bench.SetRemoteConnections(connections);
    const auto draw = [&] { bench.Draw(renderer, renderer.ClientRect()); };
    auto click = [&](xgui::Point p) {
        bench.Move(p);
        bench.Press(p, false);
        bench.Release(p);
        draw();
    };
    draw();
    const xgui::Point left{50, 135}, right{710, 90}, path{710, 121};
    const xgui::Point toolbox{19, 413}, remote{56, 413}, title{50, 88};
    Check(bench.DropAt(path).directory.empty(), "navigation does not create a tag");
    auto parent = std::make_shared<Listing>();
    parent->path = L"C:\\Projects";
    parent->complete = true;
    parent->rows.push_back(std::make_shared<Entry>(std::filesystem::path(listing->path).filename().wstring(), 0, true));
    bench.Show(parent);
    draw();
    auto& popups = xgui::PopupHost::Instance();
    popups.Attach(&renderer, renderer.ClientRect());
    const auto bar = bench.FileTabBarRect();
    Check(bench.ContextMenu(xgui::Point{bar.x + 80, bar.B() + 96}) && popups.Key(VK_DOWN) &&
          popups.Key(VK_DOWN) && popups.Key(VK_DOWN) && popups.Key(VK_RETURN), "edit selected folder tags");
    popups.Tick(.3f);
    popups.Attach(nullptr, {});
    Check(bench.FocusedInput(), "folder tag editor");
    for (const auto ch : std::wstring_view(L"review， done, review")) bench.Char(ch);
    draw();
    Check(renderer.SavePng(L"sidebar-tag-editor.png"), "tag editor preview");
    const auto save = [&] {
        Check(bench.KeyDown(VK_RETURN), "save folder tags");
        for (int i = 0; i < 200 && bench.FocusedInput(); ++i) {
            Sleep(5);
            bench.Tick(.01f);
        }
        Check(!bench.FocusedInput(), "tags saved");
        draw();
    };
    save();
    Check(bench.DropAt(path).directory == listing->path, "tag belongs to child folder");
    click(path);
    Check(opened == listing->path, "open tagged directory");
    bench.Show(listing);
    draw();
    auto* tools = dynamic_cast<xgui::ScrollView*>(bench.HitTest(left));
    auto* places = dynamic_cast<xgui::ScrollView*>(bench.HitTest(right));
    Check(tools && places && tools->MaxOffset() == 0 && places->MaxOffset() > 0, "toolbox excludes remote rows");
    const auto initial = tools->MaxOffset();
    const auto pathHit = bench.DropAt(path);
    Check(pathHit.directory == listing->path && pathHit.highlight.Contains(path), "selected path accepts drops");
    const xgui::Point close{tools->Bounds().R() - 20, title.y};
    Check(!tools->Bounds().Contains(title) && !tools->Bounds().Contains(remote), "fixed page title and tabs");
    bench.Move(title);
    bench.Press(title, false);
    bench.Move(close);
    bench.Release(close);
    draw();
    Check(bench.PanelVisible("panel.toolbox") && tools->MaxOffset() == initial, "header drag does not close or fold");
    click(remote);
    Check(bench.PanelVisible("panel.toolbox") && tools->MaxOffset() > 0, "switch to remote without closing toolbox");
    {
        Workbench restored([](std::wstring) {}, {}, {}, config.Layout());
        restored.SetRemoteConnections(connections);
        restored.Draw(renderer, renderer.ClientRect());
        auto* scroll = dynamic_cast<xgui::ScrollView*>(restored.HitTest(left));
        Check(scroll && scroll->MaxOffset() == tools->MaxOffset(), "restore selected tool page");
        Check(restored.ContextMenu(path) && restored.FocusedInput() &&
              restored.FocusedInput()->Text() == L"review, done", "persist and deduplicate tags");
        Check(restored.KeyDown(VK_ESCAPE), "cancel tag edit");
    }
    click(toolbox);
    Check(tools->MaxOffset() == initial, "return to toolbox");
    click(right);
    Check(bench.DropAt(path).directory.empty(), "collapsed path no longer accepts drops");
    click(right);
    Check(bench.DropAt(path).directory == listing->path, "expanded path accepts drops again");

    for (const int dpi : {96, 120, 144, 192}) {
        renderer.Resize(MulDiv(820, dpi, 96), MulDiv(430, dpi, 96), static_cast<float>(dpi));
        bench.SetDark(dpi == 120 || dpi == 192);
        bench.Move({-1, -1});
        bench.Tick(.3f);
        draw();
        if (dpi == 96) Check(renderer.SavePng(L"sidebar-narrow.png"), "save narrow sidebars");
        if (dpi == 120) Check(renderer.SavePng(L"sidebar-dark-125.png"), "save scaled sidebars");
        const auto drive = bench.DropAt({path.x, 280});
        Check(drive.directory == L"C:\\", "first sidebar drive visible");
        CheckDriveLines(renderer, drive.highlight.Deflate({36, 0, 8, 0}));
        Check(bench.Wheel(path, -20), "right sidebar wheel");
        bench.Tick(1.f);
        draw();
        Check(places->Offset() == places->MaxOffset() && tools->Offset() == 0, "right scroll isolated");
        const xgui::Point last{710, places->Bounds().B() - 22};
        opened.clear();
        click(last);
        Check(opened == L"sftp://8/", "bottom network location accessible");
        click(remote);
        Check(bench.Wheel(left, -20), "left sidebar wheel");
        bench.Tick(1.f);
        draw();
        opened.clear();
        click({left.x, tools->Bounds().B() - 22});
        Check(opened == L"sftp://8/" && places->Offset() == places->MaxOffset(), "left scroll isolated");
        auto remoteFolder = std::make_shared<Listing>();
        remoteFolder->path = opened;
        remoteFolder->complete = true;
        bench.Show(remoteFolder);
        click({94, 413});
        Check(tools->Offset() == 0 && tools->MaxOffset() == 0, "empty git page resets the scroll position");
        if (dpi == 96) Check(renderer.SavePng(L"sidebar-git-outside.png"), "save narrow git empty state");
        bench.Show(listing);
        click(toolbox);
        Check(tools->Offset() == 0 && tools->MaxOffset() == initial, "toolbox keeps its own scroll");
        click(remote);
        Check(tools->Offset() > 0 && tools->Offset() == tools->MaxOffset(), "remote scroll restored");
        tools->ScrollTo(0);
        click(toolbox);
        places->ScrollTo(48);
        draw();
        const auto partial = bench.DropAt({path.x, places->Bounds().y + 2});
        Check(partial.directory == listing->path && partial.highlight.y == places->Bounds().y &&
              partial.highlight.h < pathHit.highlight.h && bench.DropAt({path.x, places->Bounds().y - 2}).directory.empty(),
              "sidebar hit and drop highlight clipped to viewport");
        places->ScrollTo(0);
        draw();
    }
    bench.Move(close);
    bench.Tick(.25f);
    draw();
    Check(renderer.SavePng(L"sidebar-hover-200.png"), "save hover target");
    click(close);
    Check(!bench.PanelVisible("panel.toolbox") && tools->MaxOffset() > 0, "close selects remaining tool page");
    bench.TogglePanel("panel.toolbox");
    draw();
    Check(bench.PanelVisible("panel.toolbox") && tools->MaxOffset() == initial, "restore closed panel");
    Check(bench.ContextMenu(path) && bench.FocusedInput(), "edit tags from sidebar");
    bench.FocusedInput()->SetText(L"");
    save();
    Check(bench.DropAt(path).directory.empty(), "clearing labels removes tagged folder");
}

void TestFileDrag() {
    Check(SUCCEEDED(OleInitialize(nullptr)), "initialize OLE drag support");
    struct OleScope { ~OleScope() { OleUninitialize(); } } ole;
    xgui::Renderer renderer;
    Check(renderer.InitOffscreen(1200, 720), "file drag renderer");
    TemporarySettings config;
    const auto root = std::filesystem::absolute(config.directory).lexically_normal();
    const auto source = root / L"源目录", folder = source / L"子目录", other = root / L"另一个标签";
    const auto a = (source / L"a.txt").wstring(), b = (source / L"图 片.txt").wstring();
    Check(xgfs::EnsureDir(folder.wstring()) && xgfs::EnsureDir(other.wstring()) &&
          xgfs::WriteFile(a, "one") && xgfs::WriteFile(b, "two"), "prepare temporary drag files");
    std::ofstream(std::filesystem::path(config.Layout())) << R"({"panels":{"panel.terminal":false}})";
    std::vector<FileOperationRequest> requests;
    std::vector<std::wstring> opened;
    Workbench bench([&](std::wstring p) { opened.push_back(std::move(p)); }, {},
                    [&](FileOperationRequest request) { requests.push_back(std::move(request)); }, config.Layout());
    auto listing = std::make_shared<Listing>();
    listing->path = source.wstring();
    listing->complete = listing->watching = true;
    listing->rows = {std::make_shared<Entry>(L"子目录", 0, true), std::make_shared<Entry>(L"a.txt", 3, false),
                     std::make_shared<Entry>(L"图 片.txt", 3, false)};
    bench.Show(listing);
    const auto draw = [&] { bench.Draw(renderer, renderer.ClientRect()); };
    draw();
    const auto bar = bench.FileTabBarRect();
    const auto row = [&](int i) { return xgui::Point{bar.x + 75, bar.B() + 96 + i * 36.f}; };
    const auto click = [&](xgui::Point p, int mods = 0) { bench.Press(p, false, mods); bench.Release(p); };
    click(row(1));
    click(row(2), shortcut::Ctrl);
    bench.Press(row(0), false);
    Check(bench.TakeFileDrag(row(2)).empty(), "ordinary drag from an unselected row starts a marquee");
    bench.Move(row(2));
    Check(bench.SelectedCount() >= 2, "marquee from an unselected row previews selection");
    bench.CancelPointer();
    Check(bench.SelectedCount() == 2, "cancelled marquee keeps the previous selection");
    bench.Press(row(0), false);
    bench.Move(row(2));
    bench.Release(row(2));
    Check(bench.SelectedCount() == 3, "ordinary drag from an unselected row commits the marquee");
    click(row(1));
    click(row(2), shortcut::Ctrl);
    bench.Press(row(1), false);
    Check(bench.SelectedCount() == 2 && bench.TakeFileDrag({row(1).x + 1, row(1).y}).empty(),
          "keep multi-selection until drag threshold");
    auto paths = bench.TakeFileDrag(row(0));
    Check(paths == std::vector<std::wstring>{a, b} && bench.SelectedCount() == 2,
          "drag an existing selection as a batch");
    bench.CancelPointer();
    bench.Press(row(1), false, shortcut::Shift);
    Check(bench.TakeFileDrag(row(0)) == paths, "move modifier preserves the full selection");
    bench.Press(row(0), false, shortcut::Ctrl);
    Check(bench.TakeFileDrag(row(2)) == std::vector<std::wstring>{folder.wstring()},
          "copy modifier on an unselected folder does not include unrelated files");
    click(row(1));
    click(row(2), shortcut::Ctrl);
    auto data = CreateFileDragData(paths);
    Check(data && !CreateFileDragData({}), "create shell drag data");
    FORMATETC format{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    Check(data->QueryGetData(&format) == S_OK, "expose CF_HDROP to Explorer");
    const HWND hwnd = CreateWindowExW(0, L"STATIC", L"", WS_OVERLAPPEDWINDOW, 20, 40, 1200, 720,
                                       nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    Check(hwnd && !IsWindowVisible(hwnd), "hidden drag owner");
    struct WindowScope {
        HWND hwnd;
        ~WindowScope() { RevokeDragDrop(hwnd); DestroyWindow(hwnd); }
    } window{hwnd};
    auto target = CreateFileDropTarget(hwnd, bench, renderer);
    Check(target && RegisterDragDrop(hwnd, target.Get()) == S_OK, "register native drop target");
    const auto screen = [&](xgui::Point p) {
        POINT pt{std::lround(p.x * renderer.Scale()), std::lround(p.y * renderer.Scale())};
        Check(ClientToScreen(hwnd, &pt) != FALSE, "drop coordinates");
        return POINTL{pt.x, pt.y};
    };
    constexpr DWORD both = DROPEFFECT_COPY | DROPEFFECT_MOVE;
    auto enter = [&](xgui::Point p, DWORD keys = 0, DWORD allowed = DROPEFFECT_COPY | DROPEFFECT_MOVE) {
        Check(target->DragEnter(data.Get(), keys, screen(p), &allowed) == S_OK, "drag enter");
        return allowed;
    };
    auto over = [&](xgui::Point p, DWORD keys = 0) {
        DWORD effect = both;
        Check(target->DragOver(keys, screen(p), &effect) == S_OK, "drag over");
        return effect;
    };
    auto drop = [&](xgui::Point p, DWORD keys = 0) {
        DWORD effect = both;
        Check(target->Drop(data.Get(), keys, screen(p), &effect) == S_OK, "drop");
        return effect;
    };
    {
        Microsoft::WRL::ComPtr<IShellItem> shellFolder, shellFile;
        Microsoft::WRL::ComPtr<IDropTarget> receiver;
        Check(SUCCEEDED(SHCreateItemFromParsingName(folder.c_str(), nullptr, IID_PPV_ARGS(&shellFolder))) &&
              SUCCEEDED(shellFolder->BindToHandler(nullptr, BHID_SFUIObject, IID_PPV_ARGS(&receiver))),
              "bind native Shell folder drop target");
        DWORD effect = both;
        const auto hr = receiver->DragEnter(data.Get(), MK_LBUTTON | MK_CONTROL, screen(row(0)), &effect);
        receiver->DragLeave();
        Check(SUCCEEDED(hr) && (effect & DROPEFFECT_COPY), "Shell folder accepts FileDeck drag data");
        Microsoft::WRL::ComPtr<IDataObject> incoming;
        Check(SUCCEEDED(SHCreateItemFromParsingName(a.c_str(), nullptr, IID_PPV_ARGS(&shellFile))) &&
              SUCCEEDED(shellFile->BindToHandler(nullptr, BHID_DataObject, IID_PPV_ARGS(&incoming))),
              "bind native Shell file data");
        effect = both;
        Check(SUCCEEDED(target->DragEnter(incoming.Get(), MK_LBUTTON, screen(row(0)), &effect)) &&
              effect == DROPEFFECT_MOVE, "FileDeck accepts native Shell drag data");
        target->DragLeave();
    }
    auto perform = [&] {
        std::mutex mutex;
        std::condition_variable ready;
        bool done = false;
        FileOperationQueue queue([&] {
            std::lock_guard lock(mutex);
            done = true;
            ready.notify_one();
        });
        queue.Enqueue(std::move(requests.back()));
        requests.clear();
        std::unique_lock lock(mutex);
        Check(ready.wait_for(lock, 8s, [&] { return done; }), "drop operation timeout");
        auto result = queue.Take();
        Check(result.size() == 1 && result.front().error.empty(), "shell transfer succeeds");
        bench.OperationFinished(result.front());
    };
    Check(enter(row(0)) == DROPEFFECT_MOVE && over(row(0), MK_CONTROL) == DROPEFFECT_COPY &&
          over(row(0), MK_CONTROL | MK_SHIFT) == DROPEFFECT_NONE && over(row(6)) == DROPEFFECT_NONE,
          "same volume, modifier keys and same directory");
    Check(over(row(0)) == DROPEFFECT_MOVE && drop(row(6)) == DROPEFFECT_NONE && requests.empty(),
          "do not redirect a drop after the target changes");
    Check(enter(row(0), 0, DROPEFFECT_COPY) == DROPEFFECT_COPY &&
          over(row(0), MK_SHIFT) == DROPEFFECT_NONE && drop(row(0)) == DROPEFFECT_NONE,
          "do not commit a rejected preview");
    Check(requests.empty() && enter(row(0), MK_CONTROL) == DROPEFFECT_COPY, "leave cancels without dropping");
    draw();
    Check(renderer.SavePng(L"filedrag-folder.png"), "save folder drop feedback");
    Check(drop(row(0), MK_CONTROL) == DROPEFFECT_COPY && requests.size() == 1 &&
          requests.back().sources == paths && requests.back().directory == folder && requests.back().origin &&
          requests.back().kind == FileOperationKind::Copy && enter(row(0)) == DROPEFFECT_NONE,
          "batch into child directory blocks further operations");
    target->DragLeave();
    perform();
    Check(std::filesystem::exists(folder / L"a.txt") && std::filesystem::exists(folder / L"图 片.txt") &&
          std::filesystem::exists(a) && bench.OperationStatus() == L"已复制 2 个项目", "copy keeps originals");

    bench.NewFileTab(other.wstring());
    auto dest = std::make_shared<Listing>();
    dest->path = other.wstring();
    dest->complete = true;
    bench.Show(dest);
    bench.SelectFileTab(0);
    draw();
    const xgui::Point tab{bar.x + 195, bar.CY()};
    Check(enter(tab) == DROPEFFECT_MOVE, "target background folder tab");
    draw();
    Check(renderer.SavePng(L"filedrag-tab.png"), "save tab drop feedback");
    Check(drop(tab) == DROPEFFECT_NONE && requests.size() == 1 && requests.back().directory == other &&
          requests.back().kind == FileOperationKind::Move && bench.ActiveFileTab() == 0,
          "optimized move never asks the drag source to delete the originals");
    opened.clear();
    perform();
    Check(!std::filesystem::exists(a) && !std::filesystem::exists(b) && std::filesystem::exists(other / L"a.txt") &&
          std::filesystem::exists(other / L"图 片.txt") && bench.OperationStatus() == L"已移动 2 个项目",
          "background tab move and status");
    bench.SelectFileTab(1);
    Check(opened == std::vector<std::wstring>{other.wstring()}, "refresh destination on activation");
    bench.Show(dest);
    draw();
    const auto external = root.root_name() == L"C:" ? L"D:\\other\\文档.txt" : L"C:\\other\\文档.txt";
    data = CreateFileDragData({external});
    Check(enter(row(3)) == DROPEFFECT_COPY && over(row(3), MK_SHIFT) == DROPEFFECT_MOVE &&
          drop(row(3)) == DROPEFFECT_COPY && requests.size() == 1 && requests.back().directory == other &&
          requests.back().sources == std::vector<std::wstring>{external}, "external file into empty folder");
    bench.OperationFinished({requests.back(), L"操作已取消"});
    requests.clear();
    data = CreateFileDragData({root.wstring()});
    Check(enter(row(1)) == DROPEFFECT_NONE, "reject recursive drop");
    target->DragLeave();
    data = CreateFileDragData({other.wstring()});
    Check(enter(row(1)) == DROPEFFECT_NONE, "reject self drop");
    target->DragLeave();
    data = CreateFileDragData({L"..\\relative.txt"});
    Check(enter(row(1)) == DROPEFFECT_NONE, "reject relative paths");
    target->DragLeave();
    data = CreateFileDragData({external});
    bench.OpenSettings();
    draw();
    Check(enter(row(1)) == DROPEFFECT_NONE && over(tab) == DROPEFFECT_NONE, "settings blocks hidden targets");
    target->DragLeave();
    bench.CloseSettings();
    bench.SelectFileTab(0);
    Check(opened.back() == source, "returning to source resumes its directory watcher");
    draw();
    click(row(1));
    Check(bench.SelectedCount() == 1, "click collapses previous selection");
    bench.Press(row(6), false);
    Check(bench.TakeFileDrag(row(1)).empty(), "blank area starts a marquee");
    bench.Move(row(1));
    bench.Release(row(1));
    Check(bench.SelectedCount() == 2, "marquee still selects files");
    renderer.Resize(1800, 1080, 144.f);
    draw();
    for (int i = 1; i <= 3; ++i) {
        click({1072.f + 34 * i, 50});
        draw();
        const xgui::Point folderCell{bar.x + 64, bar.B() + 62};
        const xgui::Point fileCell = i == 1 ? xgui::Point{folderCell.x, folderCell.y + 30}
                                            : xgui::Point{folderCell.x + 140, folderCell.y};
        bench.Press(fileCell, false);
        Check(bench.TakeFileDrag(folderCell) == paths, "list and icon views drag selected files");
        Check(enter(folderCell) == DROPEFFECT_COPY && bench.DropAt(folderCell).directory == folder,
              "scaled coordinates hit folder in all view modes");
        target->DragLeave();
    }
    click({1072, 50});
    draw();
    auto remote = std::make_shared<Listing>(*listing);
    remote->path = L"sftp://1/demo";
    bench.NewFileTab(remote->path);
    bench.Show(remote);
    draw();
    bench.Press(row(1), false);
    Check(bench.TakeFileDrag(row(2)).empty(), "SFTP drag source disabled");
    bench.CancelPointer();
    Check(enter(row(0)) == DROPEFFECT_NONE && requests.empty(), "SFTP drop disabled");
    target->DragLeave();
}

void TestAnimations() {
    xgui::Renderer renderer;
    Check(renderer.InitOffscreen(1200, 720), "animation renderer");
    auto& popups = xgui::PopupHost::Instance();
    popups.Attach(&renderer, renderer.ClientRect());
    TemporarySettings config;
    const std::filesystem::path layout(config.Layout());
    std::ofstream(layout) << R"({"panels": {"panel.terminal": false}})";
    std::ofstream(layout.parent_path() / L"settings.json") << R"({"theme": "dark", "gitDecorations": false})";
    auto listing = std::make_shared<Listing>();
    listing->path = L"sftp://1/demo";
    listing->complete = true;
    for (int i = 0; i < 50; ++i)
        listing->rows.push_back(std::make_shared<Entry>(L"file-" + std::to_wstring(i), 10, false));

    Workbench bench([](std::wstring) {}, {}, {}, layout.wstring());
    Check(bench.AnimationsEnabled() && bench.Dark() && !bench.GitDecorations(), "legacy settings default to animation");
    const auto draw = [&] { bench.Draw(renderer, renderer.ClientRect()); };
    const auto step = [&](float dt) {
        const auto dirty = bench.Tick(dt);
        Check(!dirty.Empty(), "animation schedules next frame");
        bench.Draw(renderer, dirty);
        return dirty;
    };
    const auto frame = [&] {
        std::vector<uint8_t> data;
        int w = 0, h = 0;
        Check(renderer.ReadPixels(&data, &w, &h) && w == 1200 && h == 720, "read animation frame");
        return data;
    };
    const auto pixel = [](const std::vector<uint8_t>& data, int x, int y) {
        const auto at = (y * 1200 + x) * 4;
        return std::array{data.at(at), data.at(at + 1), data.at(at + 2)};
    };
    bench.Show(listing);
    bench.Tick(.3f);
    draw();
    const auto bar = bench.FileTabBarRect();
    const int first = static_cast<int>(bar.x) + 88, top = static_cast<int>(bar.y) + 5;
    const auto accent = pixel(frame(), first, top);
    bench.NewFileTab(listing->path);
    bench.Show(listing);
    draw();
    Check(bench.ActiveFileTab() == 1 && pixel(frame(), first, top) == accent, "activate before indicator finishes");
    const auto damage = step(.07f);
    const auto sliding = frame();
    Check(damage.h <= bar.h && pixel(sliding, first, top) != accent &&
          pixel(sliding, first + 164, top) != accent, "indicator travels inside the tab strip");
    draw();
    Check(frame() == sliding, "partial indicator repaint matches full frame");
    bench.SelectFileTab(0);
    draw();
    step(.25f);
    Check(pixel(frame(), first, top) == accent, "quick reversal returns to first tab");

    const xgui::Point point{400, 210};
    auto* scroll = dynamic_cast<xgui::ScrollView*>(bench.HitTest(point));
    Check(scroll && scroll->MaxOffset() > 0, "scrollable animation list");
    const int x = static_cast<int>(scroll->Bounds().x) + 8, y = static_cast<int>(scroll->Bounds().y) + 18;
    const auto idle = pixel(frame(), x, y);
    bench.Move({float(x), float(y)});
    step(.05f);
    const auto partial = pixel(frame(), x, y);
    step(.2f);
    const auto hot = pixel(frame(), x, y);
    Check(partial != idle && partial != hot && idle != hot, "file hover has an intermediate shade");
    bench.Move({-1, -1});
    step(.25f);
    Check(pixel(frame(), x, y) == idle && bench.Tick(.016f).Empty(), "hover fades out and stops repainting");

    // 当前为只读 SFTP，首行“新建文件夹”禁用，第二行“刷新”可用。
    const auto rail = pixel(frame(), 12, 151);
    bench.Move({12, 151});
    step(.05f);
    const auto fading = pixel(frame(), 12, 151);
    Check(step(.2f).h <= 30 && fading != rail && fading != pixel(frame(), 12, 151),
          "toolbox hover repaints one row");
    bench.Move({-1, -1});
    step(.25f);
    Check(pixel(frame(), 12, 151) == rail, "toolbox hover clears");

    const xgui::Point large{1174, 50};
    bench.Press(large, false);
    bench.Release(large);
    draw();
    const auto before = frame();
    step(.07f);
    const auto between = frame();
    step(.2f);
    const auto after = frame();
    Check(pixel(before, 1062, 50) != pixel(between, 1062, 50) &&
          pixel(between, 1164, 50) != pixel(after, 1164, 50), "view highlight slides across the toolbar");
    draw();
    Check(frame() == after, "partial view switch repaint matches full frame");

    Check(bench.KeyDown(VK_OEM_COMMA, shortcut::Ctrl) && bench.SettingsOpen(), "settings shortcut");
    step(.06f);
    const xgui::Point toggle{1078, 404};
    auto* box = dynamic_cast<xgui::Switch*>(bench.HitTest(toggle));
    Check(box && box->On(), "animated settings switch hit");
    const float midY = box->Bounds().y;
    bench.Move(toggle);
    bench.Press(toggle, false);
    bench.Release(toggle);
    draw();
    Check(!bench.AnimationsEnabled() && !box->On() && box->Bounds().y < midY,
          "disabling snaps the settings page to its final state");
    Check(bench.Tick(.016f).Empty(), "disabled settings page is idle");
    Check(renderer.SavePng(L"workbench-settings-off.png"), "save disabled settings");
    Check(bench.KeyDown(VK_ESCAPE) && !bench.SettingsOpen(), "escape returns to files");
    bench.SelectFileTab(1);
    draw();
    Check(pixel(frame(), first + 164, top) == accent, "disabled tab indicator snaps");
    bench.Move({12, 151});
    draw();
    Check(bench.Tick(.016f).Empty() && bench.TooltipPending(), "disabled hover waits without repainting");
    step(.7f);
    Check(bench.TooltipVisible() && !bench.TooltipPending(), "tooltip delay remains independent of motion");
    bench.Move({-1, -1});
    for (int i = 0; i < 3; ++i) {
        if (i == 2) {
            bench.NewFileTab(listing->path);
            bench.Show(listing);
        } else bench.SelectFileTab(i);
        draw();
        auto* list = dynamic_cast<xgui::ScrollView*>(bench.HitTest(point));
        Check(list && bench.Wheel(point, -1) && list->Offset() > 0, "existing and new tabs scroll immediately");
        const float target = list->Offset();
        bench.Tick(.016f);
        Check(list->Offset() == target, "no residual smooth scrolling");
    }
    Check(bench.KeyDown('V', shortcut::Alt) && popups.Top() && popups.Top()->AnimT() == 1.f,
          "menu opens without transition");
    popups.Key(VK_ESCAPE);
    popups.Tick(.016f);
    Check(popups.Count() == 0, "menu closes without transition");
    bench.OpenRemoteDialog();
    draw();
    const auto remote = frame();
    bench.Tick(.05f);
    draw();
    Check(frame() == remote, "disabled SFTP dialog and focused field are final on first paint");
    bench.CloseRemoteDialog();

    Workbench restored([](std::wstring) {}, {}, {}, layout.wstring());
    Check(!restored.AnimationsEnabled() && restored.Dark() && !restored.GitDecorations(), "animation preference restored");
    restored.OpenSettings();
    restored.Draw(renderer, renderer.ClientRect());
    Check(restored.Tick(.016f).Empty(), "reopened settings needs no animation frame");
    for (int i = 0; i < 4; ++i) restored.KeyDown(VK_TAB);
    Check(restored.KeyDown(VK_SPACE) && restored.AnimationsEnabled(), "keyboard re-enables animations");
    restored.CloseSettings();
    restored.OpenPalette();
    restored.Draw(renderer, renderer.ClientRect());
    const float start = restored.FocusedInput()->Bounds().y;
    restored.Tick(.25f);
    restored.Draw(renderer, renderer.ClientRect());
    Check(restored.FocusedInput()->Bounds().y > start, "palette animates after re-enabling");
    Workbench enabled([](std::wstring) {}, {}, {}, layout.wstring());
    Check(enabled.AnimationsEnabled() && !enabled.GitDecorations(), "enabled preference persisted independently");
    popups.Attach(nullptr, {});
}

void TestTerminal() {
    xgui::Renderer renderer;
    Check(renderer.InitOffscreen(960, 320), "terminal renderer");
    const auto dir = std::filesystem::temp_directory_path() / L"filedeck-terminal-test";
    std::error_code ignored;
    std::filesystem::remove_all(dir, ignored);
    std::filesystem::create_directories(dir, ignored);
    std::atomic<int> notified{0};
    {
        TerminalPanel panel([&] { ++notified; });
        panel.SetCwd(dir.wstring());
        panel.SetRect({0, 0, 952, 292});
        panel.SetDark(false);
        panel.SetFocused(true);
        Check(panel.Start(renderer), "terminal start");
        const int initialCols = panel.Cols();
        Check(initialCols > 40 && panel.Rows() > 8, "terminal grid dimensions");

        auto paint = [&] {
            xgui::DrawList dl;
            panel.Paint(renderer, dl);
            renderer.Draw(dl, renderer.ClientRect());
        };
        auto pump = [&](auto&& until, int ms) {
            const auto deadline = GetTickCount64() + static_cast<uint64_t>(ms);
            while (GetTickCount64() < deadline) {
                if (panel.Poll()) paint();
                if (until()) return true;
                Sleep(20);
            }
            return until();
        };
        auto occurrences = [&](const std::wstring& needle) {
            const std::wstring text = panel.ScreenText();
            int count = 0;
            for (size_t pos = text.find(needle); pos != std::wstring::npos; pos = text.find(needle, pos + needle.size())) ++count;
            return count;
        };

        Check(pump([&] { return panel.ScreenText().find(L"PS") != std::wstring::npos; }, 20000), "powershell prompt");
        for (wchar_t ch : std::wstring(L"Write-Output filedeck-ok")) panel.Char(ch);
        panel.Char(L'\r');
        Check(pump([&] { return occurrences(L"filedeck-ok") >= 2; }, 20000), "terminal command output");
        paint();
        Check(renderer.SavePng(L"terminal-light.png"), "save terminal light");

        panel.KeyDown(VK_UP, 0);
        panel.Char(L'\r');
        Check(pump([&] { return occurrences(L"filedeck-ok") >= 4; }, 20000), "terminal history recall");
        Check(notified.load() > 0, "terminal notify");

        panel.SetRect({0, 0, 500, 200});
        Check(panel.Cols() < initialCols, "terminal grid shrinks with panel");
        Sleep(120);
        for (wchar_t ch : std::wstring(L"1..30 | % { \"line $_\" }")) panel.Char(ch);
        panel.Char(L'\r');
        Check(pump([&] { return occurrences(L"line 30") >= 1; }, 20000), "terminal scrollback output");
        Check(pump([&] { return panel.ScrollOffset() == 0; }, 1000), "terminal at bottom");
        panel.Wheel(4.f);
        Check(panel.ScrollOffset() > 0, "terminal wheel scrollback");
        paint();
        Check(renderer.SavePng(L"terminal-scroll.png"), "save terminal scrollback");

        panel.SetDark(true);
        panel.Wheel(-40.f);
        panel.SetRect({0, 0, 952, 292});
        Check(pump([&] { return panel.Running(); }, 300), "terminal still running");
        for (wchar_t ch : std::wstring(L"cls")) panel.Char(ch);
        panel.Char(L'\r');
        Check(pump([&] { return occurrences(L"PS") >= 1 && occurrences(L"line 30") == 0; }, 10000), "terminal cls");
        paint();
        Check(renderer.SavePng(L"terminal-dark.png"), "save terminal dark");

        for (wchar_t ch : std::wstring(L"exit")) panel.Char(ch);
        panel.Char(L'\r');
        Check(pump([&] { return !panel.Running(); }, 10000), "terminal exits");
        Check(panel.StatusText().find(L"已退出") != std::wstring::npos, "terminal exit status");
        paint();
    }
    std::filesystem::remove_all(dir, ignored);
}

void TestRemote() {
    // sidecar 真实进程：就绪握手、无法连接的目标回传错误事件、析构时退出。
    std::atomic<int> notified{0};
    {
        RemoteClient client([&] { ++notified; });
        Check(client.WaitReady(30000), "remote sidecar ready");
        Check(client.Connect(L"127.0.0.1", 1, L"tester", L"pw") > 0, "remote connect queued");
        bool failed = false;
        std::wstring error, target;
        for (int i = 0; i < 800 && !failed; ++i) {
            for (const auto& event : client.TakeEvents()) {
                if (!event.error.empty()) {
                    failed = true;
                    error = event.error;
                    target = event.target;
                }
            }
            if (!failed) Sleep(20);
        }
        Check(failed && target == L"tester@127.0.0.1:1" && !error.empty(), "remote refused connection event");
        Check(notified.load() > 0, "remote notify");
        Check(client.Connections().empty(), "no stuck connection");
    }

    xgui::Renderer renderer;
    Check(renderer.InitOffscreen(1320, 800), "remote renderer");
    std::wstring opened;
    std::wstring connectedHost, connectedUser, connectedPassword;
    int connectedPort = 0;
    uint32_t disconnected = 0;
    TemporarySettings config;
    Workbench workbench([&](std::wstring path) { opened = std::move(path); }, {}, {}, config.Layout(), nullptr, {},
                        [&](std::wstring host, int port, std::wstring user, std::wstring password) {
                            connectedHost = std::move(host);
                            connectedPort = port;
                            connectedUser = std::move(user);
                            connectedPassword = std::move(password);
                        },
                        [&](uint32_t id) { disconnected = id; });
    auto local = std::make_shared<Listing>();
    local->path = L"C:\\Projects\\Anvil";
    local->complete = local->watching = true;
    local->rows.push_back(std::make_shared<Entry>(L"README.md", 2048, false));
    workbench.Show(local);
    workbench.Draw(renderer, renderer.ClientRect());

    workbench.OpenRemoteDialog();
    Check(workbench.RemoteDialogOpen(), "remote dialog opens");
    for (const wchar_t ch : std::wstring(L"alice@example.com:2222")) workbench.Char(ch);
    workbench.KeyDown(VK_TAB);
    for (const wchar_t ch : std::wstring(L"s3cret")) workbench.Char(ch);
    workbench.Tick(.25f);
    workbench.Draw(renderer, renderer.ClientRect());
    Check(renderer.SavePng(L"remote-dialog.png"), "save remote dialog");
    workbench.KeyDown(VK_RETURN);
    Check(!workbench.RemoteDialogOpen(), "remote dialog closes on submit");
    Check(connectedHost == L"example.com" && connectedPort == 2222 && connectedUser == L"alice" &&
          connectedPassword == L"s3cret", "remote dialog parses target");

    workbench.OpenRemoteDialog();
    for (const wchar_t ch : std::wstring(L"bad-target")) workbench.Char(ch);
    workbench.KeyDown(VK_RETURN);
    Check(workbench.RemoteDialogOpen(), "invalid target keeps dialog open");
    workbench.KeyDown(VK_ESCAPE);
    Check(!workbench.RemoteDialogOpen(), "escape closes remote dialog");

    RemoteConnection conn;
    conn.id = 3;
    conn.port = 2222;
    conn.host = L"example.com";
    conn.user = L"alice";
    conn.target = L"alice@example.com:2222";
    conn.home = L"/home/alice";
    workbench.SetRemoteConnections({conn});
    workbench.Draw(renderer, renderer.ClientRect());
    Check(renderer.SavePng(L"remote-panel.png"), "save remote panel");
    Check(workbench.RemoteConnections().size() == 1, "remote connections stored");
    workbench.SetRemoteFailure(L"alice@example.com:2222", L"连接被拒绝");
    workbench.Draw(renderer, renderer.ClientRect());
    Check(renderer.SavePng(L"remote-failure.png"), "save remote retry action");
    Check(!workbench.RemoteRetryRect().Empty(), "remote failure exposes retry row");
    const auto remoteRetry = workbench.RemoteRetryRect();
    workbench.Press({remoteRetry.CX(), remoteRetry.CY()}, false);
    workbench.Release({remoteRetry.CX(), remoteRetry.CY()});
    Check(workbench.RemoteDialogOpen() && workbench.FocusedInput() &&
              workbench.FocusedInput()->Text() == L"alice@example.com:2222",
          "remote failure retry reopens target");
    workbench.KeyDown(VK_ESCAPE);

    const xgui::Point connection{60, remoteRetry.CY() - remoteRetry.h};
    const xgui::Point create{60, connection.y - remoteRetry.h};
    const xgui::Point disconnect{remoteRetry.R() - 14, connection.y};
    opened.clear();
    workbench.Press(connection, false);
    workbench.Release(connection);
    Check(opened == L"sftp://3/", "remote connection row opens sftp path");
    workbench.Move(connection);
    workbench.Press(connection, false);
    workbench.Move(disconnect);
    workbench.Release(disconnect);
    Check(!disconnected, "dragging onto disconnect leaves the connection open");
    workbench.Press(disconnect, false);
    workbench.Release(disconnect);
    Check(disconnected == 3, "disconnect button acts on the hovered connection");
    workbench.Press(create, false);
    workbench.Release(create);
    Check(workbench.RemoteDialogOpen(), "remote new row opens dialog");
    workbench.KeyDown(VK_ESCAPE);

    auto remote = std::make_shared<Listing>();
    remote->path = L"sftp://3/docs";
    remote->complete = true;
    remote->rows.push_back(std::make_shared<Entry>(L"assets", 0, true, 133900000000000000ull, FILE_ATTRIBUTE_DIRECTORY));
    remote->rows.push_back(std::make_shared<Entry>(L"notes.txt", 12, false, 133900000000000000ull, FILE_ATTRIBUTE_NORMAL));
    workbench.Show(remote);
    workbench.Draw(renderer, renderer.ClientRect());
    Check(renderer.SavePng(L"remote-browse.png"), "save remote browse");
    opened.clear();
    const float firstY = workbench.FileTabBarRect().B() + 96;
    workbench.Press({420, firstY}, true);
    workbench.Release({420, firstY});
    Check(opened == L"sftp://3/docs/assets", "remote folder navigates");
    workbench.Press({420, firstY + 36}, true);
    workbench.Release({420, firstY + 36});
    Check(workbench.OperationStatus() == L"远程文件首版仅支持浏览", "remote file is read-only");
    workbench.KeyDown(VK_F2);
    Check(!workbench.FocusedInput(), "rename disabled on remote");
}

// 通过独立命令手动验证公开 API；常规回归无需联网或消耗匿名配额。
void TestGitHubLive() {
    TemporarySettings config;
    std::counting_semaphore<> ready{0};
    RemoteClient client([&] { ready.release(); });
    Check(client.WaitReady(30000), "GitHub sidecar ready");
    auto open = [&](const std::wstring& path) {
        const auto ticket = client.GitHubList(path);
        Check(ready.try_acquire_for(90s), "GitHub response timeout");
        auto results = client.TakeListings();
        Check(results.size() == 1 && results.front().ticket == ticket, "GitHub list ticket");
        if (!results.front().error.empty()) std::fwprintf(stderr, L"%ls\n", results.front().error.c_str());
        Check(results.front().complete && results.front().error.empty(), "GitHub public API request");
        return std::move(results.front());
    };
    const auto root = open(L"github://octocat/Hello-World");
    GitHubLocation location;
    Check(ParseGitHubPath(root.path, location) && location.ref.size() == 40 &&
          std::any_of(root.rows.begin(), root.rows.end(), [](const Row& row) { return row->name == L"README"; }),
          "GitHub repository contents and pinned version");
    const auto file = open(GitHubJoin(root.path, L"README"));
    Check(file.preview && file.preview->text.starts_with(L"Hello World!"), "GitHub live README preview");
    const auto download = [&] {
        const auto ticket = client.GitHubDownload(file.path, config.directory);
        Check(ready.try_acquire_for(90s), "GitHub download timeout");
        auto results = client.TakeGitHubDownloads();
        Check(results.size() == 1 && results.front().ticket == ticket, "GitHub download ticket");
        return std::move(results.front());
    };
    const auto copy = download();
    Check(copy.complete && !download().complete, "download must not overwrite an existing file");
    std::ifstream input(std::filesystem::path(copy.destination), std::ios::binary);
    std::string bytes((std::istreambuf_iterator<char>(input)), {});
    Check(std::wstring(bytes.begin(), bytes.end()) == file.preview->text, "download matches preview");
}

void TestGitHub() {
    GitHubLocation location;
    Check(ParseGitHubPath(MakeGitHubPath(L"xgstudio", L"filedeck", L"feature/main", L"src/read me.md"), location),
          "parse versioned GitHub path");
    Check(location.owner == L"xgstudio" && location.repo == L"filedeck" &&
              location.ref == L"feature/main" && location.path == L"src/read me.md",
          "GitHub path keeps encoded ref and path");
    const auto link = ParseGitHubInput(L"https://github.com/xgstudio/filedeck/tree/feature%2Fmain/src");
    Check(link && ParseGitHubPath(*link, location) && location.ref == L"feature/main" && location.path == L"src",
          "GitHub URL parser");
    Check(ParseGitHubInput(L"xgstudio/filedeck").value_or(L"") == L"github://xgstudio/filedeck",
          "GitHub short repository input");
    const auto blob = ParseGitHubInput(L"https://github.com/acme/demo/blob/main/src/%E4%B8%AD%C3%A9%2520%23.md?plain=1#L2");
    Check(blob && GitHubLeaf(*blob) == L"中é%20#.md" &&
          GitHubJoin(L"github://acme/demo@main/src", L"中é%20#.md") == *blob,
          "GitHub paths decode UTF-8 and literal percent signs once");
    Check(!ParseGitHubInput(L"foo@bar/repo") && !ParseGitHubInput(L"github://a/b@main/%2e%2e") &&
          !ParseGitHubInput(L"https://github.com/a/b/blob/main") &&
          !ParseGitHubInput(L"github://a/b@main/%ff") && !ParseGitHubInput(L"../src"),
          "reject invalid GitHub links");

    xgui::Renderer renderer;
    Check(renderer.InitOffscreen(1120, 720), "GitHub renderer");
    std::wstring opened;
    std::wstring downloadSource, downloadDirectory;
    TemporarySettings config;
    std::ofstream(std::filesystem::path(config.Layout())) << R"({"left":150,"panels":{"panel.terminal":false}})";
    Workbench workbench([&](std::wstring path) { opened = std::move(path); }, {}, [](FileOperationRequest) {
                            Check(false, "GitHub must not invoke a local file operation");
                        }, config.Layout(), nullptr, {},
                        {}, {}, [&](std::wstring source, std::wstring directory) {
                            downloadSource = std::move(source);
                            downloadDirectory = std::move(directory);
                            return uint64_t{42};
                        });
    const auto draw = [&] { workbench.Draw(renderer, renderer.ClientRect()); };
    const auto click = [&](xgui::Point p, bool twice = false) {
        workbench.Move(p);
        workbench.Press(p, twice);
        workbench.Release(p);
        draw();
    };
    const auto address = [&](std::wstring text) {
        Check(workbench.KeyDown('L', shortcut::Ctrl) && workbench.FocusedInput(), "focus GitHub address");
        workbench.FocusedInput()->SetText(std::move(text));
        workbench.KeyDown(VK_RETURN);
    };
    auto local = std::make_shared<Listing>();
    local->path = L"C:\\Projects\\FileDeck";
    local->complete = local->watching = true;
    local->rows.push_back(std::make_shared<Entry>(L"README.md", 20, false));
    workbench.Show(local);
    address(L"src/ui");
    Check(opened == local->path + L"\\src\\ui", "do not send relative local paths to GitHub");
    workbench.Show(local);
    CloneRequest clone;
    bool cancelled = false;
    workbench.SetCloneHooks([&] {
        workbench.Blur();
        return L"D:\\临时目录";
    }, [&](CloneRequest r) { clone = std::move(r); }, [&] { cancelled = true; });
    draw();
    click({75, 703});
    click({70, 125});
    workbench.Tick(.3f);
    draw();
    Check(workbench.FocusedInput(), "GitHub dialog focuses repository input");
    Check(workbench.KeyDown(VK_TAB) && !workbench.FocusedInput() && workbench.KeyDown(VK_TAB, shortcut::Shift) &&
          workbench.FocusedInput(), "Tab visits directory picker and returns without password focus");
    Check(renderer.SavePng(L"github-dialog.png"), "GitHub dialog image");
    workbench.FocusedInput()->SetText(L"https://github.com/acme/demo/blob/main");
    workbench.KeyDown(VK_RETURN);
    Check(workbench.RemoteDialogOpen() && workbench.FocusedInput(), "invalid blob URL keeps the input open");
    workbench.FocusedInput()->SetText(L"");
    for (const wchar_t ch : std::wstring_view(L"xgstudio/filedeck")) workbench.Char(ch);
    workbench.KeyDown(VK_RETURN);
    Check(!workbench.RemoteDialogOpen() && opened == L"github://xgstudio/filedeck",
          "GitHub dialog opens short repository");

    const auto root = MakeGitHubPath(L"xgstudio", L"filedeck", L"0123456789abcdef0123456789abcdef01234567", L"src");
    auto github = std::make_shared<Listing>();
    github->path = root;
    github->detail = L"GitHub 只读 · xgstudio/filedeck · 0123456";
    github->complete = true;
    github->rows.push_back(std::make_shared<Entry>(L"ui", 0, true));
    github->rows.push_back(std::make_shared<Entry>(L"README.md", 80, false));
    workbench.ShowPane(github, false);
    draw();
    Check(workbench.CurrentPath() == root && workbench.OperationStatus().empty(), "GitHub listing enters file view");
    click({65, 155});
    workbench.Tick(.3f);
    draw();
    Check(workbench.FocusedInput() && workbench.FocusedInput()->Text() == L"xgstudio/filedeck", "prefill current repository");
    click({750, 310});
    Check(workbench.RemoteDialogOpen() && workbench.CloneDirectory() == DefaultCloneDirectory(),
          "native picker focus loss keeps dialog and does not replace defaults");
    Check(workbench.KeyDown(VK_RETURN) && clone.repository == L"xgstudio/filedeck" &&
          clone.directory == L"D:\\临时目录" && clone.mirrors, "temporary target and automatic mirror selection");
    const std::wstring timings = L"github.com 不可用    gh-proxy.org 360 ms    ghfast.top 123 ms";
    workbench.SetCloneUpdate({L"ghfast.top  ·  接收对象 42%", {}, false, true, timings, 42});
    draw();
    Check(renderer.SavePng(L"github-cloning.png") && !workbench.FocusedInput(), "clone progress");
    click({750, 428});
    Check(cancelled, "cancel active clone");
    workbench.SetCloneUpdate({L"已取消克隆", {}, true});
    Check(workbench.FocusedInput() && workbench.CurrentPath() == root, "cancel returns to clone form");
    workbench.KeyDown(VK_RETURN);
    workbench.KeyDown(VK_ESCAPE);
    workbench.SetCloneUpdate({L"ghfast.top  ·  克隆完成", L"D:\\临时目录\\filedeck", true, true, timings, 100});
    draw();
    Check(!workbench.RemoteDialogOpen() && workbench.CurrentPath() == root, "background completion keeps browser");
    click({65, 193});
    workbench.Tick(.3f);
    draw();
    Check(workbench.RemoteDialogOpen() && !workbench.FocusedInput() && workbench.CurrentPath() == root &&
          renderer.SavePng(L"github-clone-result.png"), "unverified background result shows warning before opening");
    workbench.KeyDown(VK_ESCAPE);
    draw();
    const float firstY = workbench.FileTabBarRect().B() + 96;
    opened.clear();
    click({420, firstY}, true);
    Check(opened == GitHubJoin(root, L"ui"), "GitHub directory navigation");
    workbench.ShowPane(github, false);
    draw();
    click({420, firstY + 36}, true);
    const auto file = GitHubJoin(root, L"README.md");
    Check(opened == file, "double click requests the pinned GitHub file");
    auto preview = std::make_shared<FilePreview>();
    preview->downloadable = true;
    preview->text = L"# Anvil FileDeck  ·  只读预览\r\n\r\n\t路径：中文目录 / 示例文件 📂\n";
    for (int i = 0; i < 2000; ++i)
        preview->text += L"line " + std::to_wstring(i) + L"  const auto file = GitHubJoin(root, L\"README.md\");\n";
    preview->size = preview->text.size();
    auto snapshot = std::make_shared<Listing>();
    snapshot->complete = true;
    snapshot->path = file;
    snapshot->detail = github->detail;
    snapshot->preview = preview;
    workbench.ShowPane(snapshot, false);
    draw();
    auto* scroll = dynamic_cast<xgui::ScrollView*>(workbench.HitTest({420, firstY + 60}));
    Check(scroll && scroll->MaxOffset() > 20000 && workbench.VisibleRows() == 0 &&
          workbench.LiveRows() > 1 && workbench.LiveRows() < 64, "virtualized GitHub text preview");
    Check(renderer.SavePng(L"github-preview.png"), "GitHub preview image");
    Check(workbench.KeyDown(VK_NEXT) && scroll->Offset() > 0 && workbench.KeyDown(VK_END) &&
          scroll->Offset() == scroll->MaxOffset(), "scroll the GitHub preview");
    Check(!workbench.KeyDown(VK_F2) && !workbench.KeyDown(VK_DELETE) && !workbench.KeyDown('V', shortcut::Ctrl) &&
          !workbench.KeyDown('F', shortcut::Ctrl) && !workbench.FocusedInput(), "GitHub preview is read-only");
    auto replacePreview = [&](FilePreview data) {
        auto update = std::make_shared<Listing>(*snapshot);
        update->preview = std::make_shared<FilePreview>(std::move(data));
        workbench.ShowPane(std::move(update), false);
        draw();
    };
    replacePreview({std::wstring(128 * 1024, L'x'), {}, 200000, true, true});
    Check(scroll->MaxOffset() > 20000 && workbench.LiveRows() < 64 && workbench.KeyDown(VK_END),
          "wrap a single long line without creating controls for the entire preview");
    draw();
    Check(scroll->Offset() == scroll->MaxOffset() && workbench.LiveRows() > 0, "last wrapped line is reachable");
    replacePreview({{}, L"此文件为空", 0, true});
    Check(scroll->MaxOffset() == 0 && scroll->Offset() == 0 && !workbench.KeyDown(VK_RETURN),
          "empty preview drops previous rows and scroll range");
    replacePreview({{}, L"二进制或非 UTF-8 文件，请下载后查看", 256, true});
    Check(renderer.SavePng(L"github-preview-binary.png"), "binary preview notice");
    Check(!workbench.KeyDown('N', shortcut::Ctrl | shortcut::Shift), "no new folder action in a file preview");
    Check(workbench.KeyDown(VK_ESCAPE) && opened == root, "escape returns to GitHub parent");
    workbench.ShowPane(github, false);
    draw();
    Check(workbench.KeyDown(VK_LEFT, shortcut::Alt) && opened == file, "go back to file preview");
    workbench.ShowPane(snapshot, false);
    address(L"C:\\Projects\\FileDeck");
    Check(opened == local->path, "return to local path from preview");
    workbench.ShowPane(local, false);
    draw();
    address(L"https://github.com/acme/demo/blob/main/src/%E4%B8%AD%C3%A9%2520%23.md#L2");
    Check(opened == *blob, "open a GitHub blob link from the local address bar");
    workbench.ShowPane(local, false);
    workbench.NewFileTab(root);
    workbench.ShowPane(github, false);
    workbench.ToggleSplit();
    workbench.ShowPane(local, true);
    draw();
    const int combo = shortcut::Ctrl | shortcut::Shift;
    Check(workbench.KeyDown(VK_DOWN) && !workbench.KeyDown('C', combo), "cannot download a folder");
    Check(workbench.KeyDown(VK_DOWN) && !workbench.KeyDown('M', combo) && workbench.KeyDown('C', combo) &&
          downloadSource == file && downloadDirectory == local->path, "single-file download to the local pane");
    Check(workbench.KeyDown(VK_F6) && workbench.RightFocused(), "switch pane before download finishes");
    workbench.SetGitHubDownloadResult({42, file, local->path + L"\\README.md", {}, true});
    Check(workbench.OperationStatus().empty(), "download result does not go to the newly active pane");
    Check(workbench.KeyDown(VK_F6) && workbench.OperationStatus().starts_with(L"已下载到"), "download status returns to origin");
    Check(workbench.KeyDown(VK_RETURN) && opened == file, "enter previews a GitHub file");
    workbench.ShowPane(snapshot, false);
    workbench.SetDark(true);
    draw();
    Check(renderer.SavePng(L"github-preview-split.png"), "dark narrow preview");
    replacePreview({{}, L"Git LFS 指针，暂不支持下载原文件", 128, false});
    Check(!workbench.KeyDown('C', combo), "unsupported preview cannot be downloaded");
    replacePreview({{}, L"二进制或非 UTF-8 文件，请下载后查看", 256, true});
    downloadSource.clear();
    Check(workbench.KeyDown('C', combo) && downloadSource == file, "download directly from a binary preview");
    workbench.CloseFileTab(1);
    workbench.SetGitHubDownloadResult({42, file, {}, L"失败", false});
    Check(workbench.CurrentPath() == local->path && workbench.OperationStatus().empty(),
          "ignore result for closed GitHub tab");
}

void TestDirty() {
    auto& popups = xgui::PopupHost::Instance();
    int failures = 0;
    auto compareScene = [&](xgui::Renderer& renderer, const std::function<void(xgui::Rect)>& drawFn,
                            const char* label) {
        std::vector<uint8_t> before, after;
        int w = 0, h = 0;
        Check(renderer.ReadPixels(&before, &w, &h), "read partial scene");
        drawFn(renderer.ClientRect());
        Check(renderer.ReadPixels(&after, &w, &h), "read full scene");
        size_t diff = 0;
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const size_t i = (static_cast<size_t>(y) * w + x) * 4;
                const int d = (std::max)({std::abs(int(before[i]) - int(after[i])),
                                          std::abs(int(before[i + 1]) - int(after[i + 1])),
                                          std::abs(int(before[i + 2]) - int(after[i + 2]))});
                if (d > 16) ++diff;
            }
        }
        if (diff) {
            std::wstring png = L"dirty-";
            for (const char* p = label; *p; ++p) png.push_back(static_cast<wchar_t>(*p));
            renderer.SavePng((png + L".png").c_str());
            std::fprintf(stderr, "dirty residue [%s]: %zu px\n", label, diff);
            ++failures;
        }
    };

    // 下拉菜单切换与关闭：旧浮层像素和菜单栏 hot_ 都不能残留
    {
        xgui::Renderer renderer;
        Check(renderer.InitOffscreen(960, 600), "dirty menu renderer");
        popups.CloseAll();
        popups.Tick(.5f);
        popups.Attach(&renderer, renderer.ClientRect());
        std::vector<xgui::Rect> queue;
        xgui::Control::SetDirtyHook([&](xgui::Control* c) {
            while (c->Parent()) c = c->Parent();
            queue.push_back(c->DamageBounds(renderer).Inflate(3));
        });
        popups.SetInvalidateHook([&](xgui::Rect r) { queue.push_back(r); });

        xgui::MenuBar bar;
        bar.AddItem(L"文件", [](xgui::Menu& m) {
            m.AddItem(L"打开最近使用的文件与项目", L"Ctrl+Shift+O");
            m.AddItem(L"导出全部选中项到指定目录", L"Ctrl+Alt+E");
            m.AddSeparator();
            m.AddItem(L"退出");
        });
        bar.AddItem(L"视图", [](xgui::Menu& m) { m.AddItem(L"列表"); });
        bar.AddItem(L"窗口", [](xgui::Menu& m) { m.AddItem(L"拆分窗口到右侧并并排查看"); });
        bar.Measure({900, 32}, &renderer);
        bar.Arrange({8, 0, 900, 32});
        const xgui::Rect r0 = bar.ItemRect(0), r1 = bar.ItemRect(1), r2 = bar.ItemRect(2);
        auto drawBar = [&](xgui::Rect clip) {
            xgui::DrawList out;
            out.FillRect(renderer.ClientRect(), xgui::Color{0.95f, 0.95f, 0.95f, 1.f});
            bar.Paint(renderer, out, bar.Style());
            popups.Paint(renderer, out);
            renderer.Draw(out, clip);
        };
        auto pump = [&]() {
            xgui::Rect u;
            for (const auto& r : queue) u = u.Union(r);
            queue.clear();
            if (!u.Empty()) drawBar(u);
        };
        drawBar(renderer.ClientRect());

        bar.OnPointerMove({r0.x + 5, 16});
        bar.OnPointerDown({r0.x + 5, 16});
        bar.OnPointerUp({r0.x + 5, 16});
        Check(bar.OpenIndex() == 0, "bar menu 0 opened");
        for (int i = 0; i < 40; ++i) {
            pump();
            if (popups.Tick(.016f)) queue.push_back(popups.Damage());
        }
        pump();
        drawBar(renderer.ClientRect());
        queue.clear();

        bar.OnPointerMove({r1.x + 5, 16});
        pump();
        for (int i = 0; i < 40; ++i) {
            if (popups.Tick(.016f)) queue.push_back(popups.Damage());
            pump();
        }
        compareScene(renderer, drawBar, "menu-switch");

        bar.OnPointerMove({r2.x + 5, 16});
        pump();
        for (int i = 0; i < 40; ++i) {
            if (popups.Tick(.016f)) queue.push_back(popups.Damage());
            pump();
        }
        compareScene(renderer, drawBar, "menu-switch-2");

        popups.Key(VK_ESCAPE);
        for (int i = 0; i < 40; ++i) {
            pump();
            if (popups.Tick(.016f)) queue.push_back(popups.Damage());
        }
        pump();
        bar.OnPointerMove({r1.x + 5, 16});
        bar.OnPointerDown({r1.x + 5, 16});
        bar.OnPointerUp({r1.x + 5, 16});
        for (int i = 0; i < 20; ++i) {
            pump();
            if (popups.Tick(.016f)) queue.push_back(popups.Damage());
        }
        if (popups.Top()) {
            const xgui::Rect b = popups.Top()->Bounds();
            const xgui::Point mp{b.x + 30, b.y + 24};
            popups.PointerMove(mp);
            popups.PointerDown(mp, nullptr);
            popups.PointerUp(mp);
        }
        for (int i = 0; i < 40; ++i) {
            pump();
            if (popups.Tick(.016f)) queue.push_back(popups.Damage());
        }
        pump();
        compareScene(renderer, drawBar, "menu-close-dirty");
        std::vector<uint8_t> closePx, leavePx;
        int pw = 0, ph = 0;
        renderer.ReadPixels(&closePx, &pw, &ph);
        bar.OnPointerLeave();
        drawBar(renderer.ClientRect());
        renderer.ReadPixels(&leavePx, &pw, &ph);
        size_t hotDiff = 0;
        for (int y = 0; y < 32; ++y) {
            for (int x = 0; x < 900; ++x) {
                const size_t i = (static_cast<size_t>(y) * pw + x) * 4;
                if (std::abs(int(closePx[i]) - int(leavePx[i])) > 8) ++hotDiff;
            }
        }
        if (hotDiff) {
            std::fprintf(stderr, "stale hot_ pixels: %zu\n", hotDiff);
            ++failures;
        }
        bar.CloseMenu();
        popups.CloseAll();
        popups.Tick(.5f);
        xgui::Control::SetDirtyHook({});
        popups.SetInvalidateHook({});
    }

    // 关闭底部终端：WM_PAINT 先于 WM_TIMER 到达时，layoutDirty_ 也不能被局部 rcPaint 吞掉
    {
        popups.CloseAll();
        popups.Tick(.5f);
        xgui::Renderer renderer;
        Check(renderer.InitOffscreen(1320, 800), "dirty panel renderer");
        popups.Attach(&renderer, renderer.ClientRect());
        std::vector<xgui::Rect> queue;
        xgui::Control::SetDirtyHook([&](xgui::Control* c) {
            while (c->Parent()) c = c->Parent();
            queue.push_back(c->DamageBounds(renderer).Inflate(3));
        });
        popups.SetInvalidateHook([&](xgui::Rect r) { queue.push_back(r); });

        const auto layout = std::filesystem::temp_directory_path() / L"filedeck-dirty-test" / L"layout.json";
        std::error_code ignored;
        std::filesystem::remove(layout, ignored);
        Workbench workbench([](std::wstring) {}, {}, {}, layout.wstring());
        auto listing = std::make_shared<Listing>();
        listing->path = L"C:\\Projects\\Anvil";
        listing->complete = true;
        for (int i = 0; i < 40; ++i)
            listing->rows.push_back(std::make_shared<Entry>(L"alpha-" + std::to_wstring(i) + L".txt", 10, false));
        workbench.Show(listing);
        auto drawDirty = [&](xgui::Rect clip) { workbench.Draw(renderer, clip); };
        drawDirty(renderer.ClientRect());
        for (int i = 0; i < 60 && workbench.Terminal().ScreenText().find(L"PS") == std::wstring::npos; ++i) {
            workbench.Tick(.016f);
            Sleep(16);
            drawDirty(renderer.ClientRect());
        }
        drawDirty(renderer.ClientRect());
        {
            auto* scroll = dynamic_cast<xgui::ScrollView*>(workbench.HitTest({400, 250}));
            Check(scroll && scroll->MaxOffset() > 20, "scrollable workbench");
            scroll->ScrollTo(20);
            drawDirty(renderer.ClientRect());
            const auto box = scroll->Bounds();
            drawDirty({box.x, box.y - 32, box.w, 32});
            drawDirty({box.x, box.B(), box.w, 32});
            compareScene(renderer, drawDirty, "scroll-header-status");
        }
        {
            const xgui::Rect t = workbench.TerminalRect();
            const xgui::Rect client = renderer.ClientRect();
            Check(t.x > 214.f && t.R() < client.w - 254.f && std::abs(t.B() - (client.B() - 4.f)) < 0.5f,
                  "terminal sits between full-height sidebars");
            renderer.SavePng(L"workbench-docked.png");
            workbench.Press({600, 645}, false);
            workbench.Move({600, 605});
            drawDirty(renderer.ClientRect());
            Check(workbench.TerminalRect().B() - workbench.TerminalRect().y > t.B() - t.y + 30.f,
                  "terminal height splitter drag");
            workbench.Move({600, 645});
            workbench.Release({600, 645});
            drawDirty(renderer.ClientRect());
        }
        queue.clear();
        const xgui::Rect oldTerminal = workbench.TerminalRect();

        workbench.TogglePanel("panel.terminal");
        queue.push_back(xgui::Rect(oldTerminal.x + 4, oldTerminal.y - 20, 24, 20));
        for (int i = 0; i < 30; ++i) {
            xgui::Rect u;
            for (const auto& r : queue) u = u.Union(r);
            queue.clear();
            if (!u.Empty()) drawDirty(u);
            if (const xgui::Rect d = workbench.Tick(.016f); !d.Empty()) queue.push_back(d);
            if (popups.Tick(.016f)) queue.push_back(popups.Damage());
        }
        xgui::Rect tail;
        for (const auto& r : queue) tail = tail.Union(r);
        queue.clear();
        if (!tail.Empty()) drawDirty(tail);
        compareScene(renderer, drawDirty, "panel-close");
        workbench.TogglePanel("panel.terminal");
        drawDirty(renderer.ClientRect());
        xgui::Control::SetDirtyHook({});
        popups.SetInvalidateHook({});
        std::filesystem::remove_all(layout.parent_path(), ignored);
    }
    Check(failures == 0, "dirty repaint checks failed");
}
void TestComposition() {
    HWND hwnd = CreateWindowExW(0, L"STATIC", L"", WS_OVERLAPPEDWINDOW, 0, 0, 640, 480,
                                nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    Check(hwnd && !IsWindowVisible(hwnd), "hidden window");
    {
        xgui::Renderer renderer;
        Check(renderer.InitWindow(hwnd, true), "DirectComposition initialization");
        Check(renderer.BackBufferCount() > 0, "swap chain");
        FileView view([](std::wstring) {});
        view.Draw(renderer, renderer.ClientRect());
        renderer.Present();
        CheckTheme(renderer, false);
    }
    DestroyWindow(hwnd);
}

}

namespace filedeck {

struct TerminalTestAccess {
    static void Seed(TerminalPanel& panel, xgui::Renderer& renderer, const xgui::Rect& r, int lineCount,
                     const std::string& tag = "line") {
        panel.SeedOffscreenTest(renderer, r, lineCount, tag);
    }
    static float CellW(TerminalPanel& p) { return p.TestCellWidth(); }
    static float CellH(TerminalPanel& p) { return p.TestCellHeight(); }
    static size_t HistorySize(TerminalPanel& p) { return p.TestHistorySize(); }
    static xgui::Rect ThumbRect(TerminalPanel& p) { return p.TestThumbRect(); }
    static void SetRunning(TerminalPanel& p, bool r) { p.SetTestRunning(r); }
};

}

namespace {

bool IsolateTerminalClipboard() {
    // 剪贴板属于窗口站。仅为此测试进程创建非交互窗口站，在 COM 初始化前切换。
    const auto name = L"FileDeckClipboard-" + std::to_wstring(GetCurrentProcessId());
    const auto station = CreateWindowStationW(name.c_str(), CWF_CREATE_ONLY, GENERIC_ALL, nullptr);
    if (!station || !SetProcessWindowStation(station)) return false;
    const auto desktop = CreateDesktopW(L"Test", nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    if (!desktop || !SetThreadDesktop(desktop)) return false;
    USEROBJECTFLAGS flags{};
    return GetUserObjectInformationW(GetProcessWindowStation(), UOI_FLAGS, &flags, sizeof(flags), nullptr) &&
           !(flags.dwFlags & WSF_VISIBLE);
}

std::wstring ReadClipboardText() {
    std::wstring out;
    if (!OpenClipboard(nullptr)) return out;
    if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
        if (const auto* p = static_cast<const wchar_t*>(GlobalLock(h))) {
            out = p;
            GlobalUnlock(h);
        }
    }
    CloseClipboard();
    return out;
}

void TestTerminalUi() {
    auto& popups = xgui::PopupHost::Instance();
    popups.CloseAll();
    popups.Tick(.5f);
    xgui::Renderer renderer;
    Check(renderer.InitOffscreen(1320, 800), "terminal ui offscreen renderer");
    popups.Attach(&renderer, renderer.ClientRect());

    const auto layout = std::filesystem::temp_directory_path() / L"filedeck-termui-test" / L"layout.json";
    std::error_code ignored;
    std::filesystem::remove(layout, ignored);

    Workbench workbench([](std::wstring) {}, {}, {}, layout.wstring());
    auto listing = std::make_shared<Listing>();
    listing->path = L"C:\\Projects\\Anvil";
    listing->complete = true;
    listing->rows.push_back(std::make_shared<Entry>(L"alpha.txt", 10, false));
    workbench.Show(listing);
    auto drawFull = [&]() { workbench.Draw(renderer, renderer.ClientRect()); };
    drawFull();

    auto& term = workbench.Terminal();
    const xgui::Rect t = workbench.TerminalRect();
    Check(t.w > 100.f && t.h > 60.f, "terminal rect ready");
    TerminalTestAccess::Seed(term, renderer, t, 60);
    drawFull();
    Check(TerminalTestAccess::HistorySize(term) > 20, "scrollback history populated");
    Check(!TerminalTestAccess::ThumbRect(term).Empty(), "scrollbar thumb visible when history exists");
    for (int i = 0; i < 5; ++i) workbench.Tick(.016f);
    term.ConsumeDirty();

    // 滚轮改变偏移后 Workbench::Tick 必须吐出非空脏区，否则 WM_TIMER 会停表导致“卡住不刷”
    const float originX = t.x + 8.f;
    const float originY = t.y + 6.f;
    const float cellW = TerminalTestAccess::CellW(term);
    const float cellH = TerminalTestAccess::CellH(term);
    Check(workbench.Wheel({t.x + t.w * .5f, t.y + t.h * .5f}, .25f), "fractional wheel accepted");
    Check(term.ScrollOffset() > 0, "fractional wheel accumulates to non-zero target");
    Check(!workbench.Tick(.016f).Empty(), "wheel produces repaint dirty without shell output");
    for (int i = 0; i < 80; ++i) {
        workbench.Tick(.016f);
        drawFull();
    }
    Check(term.ScrollOffset() > 0 && std::abs(term.ScrollOffset()) < 100, "smooth scroll converges");
    term.SetAnimations(false);
    Check(term.Wheel(1.f) && !term.Tick(.016f) && term.ConsumeDirty(), "terminal scroll snaps without animation");
    term.SetAnimations(true);

    // 拖动右侧滚动条滑块：松手后视口偏移保持变化
    xgui::Rect thumb = TerminalTestAccess::ThumbRect(term);
    const int beforeDrag = term.ScrollOffset();
    TerminalTestAccess::SetRunning(term, true);
    workbench.Press({thumb.x + thumb.w * .5f, thumb.y + 4.f}, false);
    workbench.Move({thumb.x + thumb.w * .5f, thumb.y - 36.f});
    workbench.Release({thumb.x + thumb.w * .5f, thumb.y - 36.f});
    Check(term.ScrollOffset() > beforeDrag, "scrollbar thumb drag scrolls back");
    for (int i = 0; i < 30; ++i) {
        workbench.Tick(.016f);
        drawFull();
    }

    // 回到底部后鼠标拖拽选中屏幕第 1~2 行，Ctrl+C 写入剪贴板并清除高亮
    Check(workbench.Wheel({t.x + t.w * .5f, t.y + t.h * .5f}, -200.f), "wheel down to bottom");
    for (int i = 0; i < 80; ++i) {
        workbench.Tick(.016f);
        drawFull();
    }
    Check(term.ScrollOffset() == 0, "returned to live bottom");

    const xgui::Point selA{originX + .5f * cellW, originY + 1.5f * cellH};
    const xgui::Point selB{originX + 12.f * cellW, originY + 2.5f * cellH};
    TerminalTestAccess::SetRunning(term, true);
    workbench.Press(selA, false);
    workbench.Move(selB);
    workbench.Release(selB);
    Check(term.HasSelection(), "drag creates text selection");
    const std::wstring selected = term.SelectedText();
    Check(selected.find(L"line-") != std::wstring::npos && selected.find(L"\r\n") != std::wstring::npos,
          "selected text spans multiple lines");
    drawFull();
    renderer.SavePng(L"workbench-terminal-ui.png");

    workbench.KeyDown('C', shortcut::Ctrl);
    Check(!term.HasSelection(), "Ctrl+C clears selection highlight");
    Check(ReadClipboardText() == selected, "Ctrl+C copies selection to clipboard");

    // 右键有选区时复制
    TerminalTestAccess::SetRunning(term, true);
    workbench.Press(selA, false);
    const xgui::Point selC{selB.x, selA.y};
    workbench.Move(selC);
    workbench.Release(selC);
    Check(term.HasSelection(), "second drag selection");
    const std::wstring selected2 = term.SelectedText();
    Check(!selected2.empty() && selected2 != selected, "second selection differs from first");
    Check(workbench.ContextMenu(selC), "right click handled by terminal");
    Check(!term.HasSelection() && ReadClipboardText() == selected2, "right click copies selection");

    std::filesystem::remove_all(layout.parent_path(), ignored);
    popups.CloseAll();
}

std::shared_ptr<Listing> MakeTabListing(const wchar_t* path, const wchar_t* file) {
    auto listing = std::make_shared<Listing>();
    listing->path = path;
    listing->complete = listing->watching = true;
    listing->rows.push_back(std::make_shared<Entry>(file, 42, false));
    return listing;
}

void TestSettings() {
    xgui::Renderer renderer;
    Check(renderer.InitOffscreen(720, 460), "compact settings renderer");
    TemporarySettings config;
    std::ofstream(std::filesystem::path(config.Layout())) << R"({"panels":{"panel.terminal":false}})";
    auto listing = MakeTabListing(L"C:\\Work", L"report.final.txt");
    listing->rows.push_back(std::make_shared<Entry>(L"secret.txt", 2, false, 0, FILE_ATTRIBUTE_HIDDEN));
    listing->rows.push_back(std::make_shared<Entry>(L"hidden", 0, true, 0, FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_DIRECTORY));
    Workbench bench([](std::wstring) {}, {}, [](FileOperationRequest) {}, config.Layout());
    bench.Show(listing);
    bench.NewFileTab(listing->path);
    bench.Show(listing);
    bench.KeyDown('A', shortcut::Ctrl);
    Check(bench.SelectedCount() == 3, "legacy settings show every entry");
    bench.OpenSettings();
    bench.Tick(.25f);
    Check(bench.MarqueeSelection(), "marquee selection is enabled by default");
    const auto draw = [&] { bench.Draw(renderer, renderer.ClientRect()); };
    draw();
    const auto click = [&](xgui::Point p) {
        Check(bench.HitTest(p) != nullptr, "compact settings action is reachable");
        bench.Press(p, false);
        bench.Release(p);
        draw();
    };
    click({72, 192});
    bench.Tick(.25f);
    draw();
    click({660, 135});
    Check(!bench.MarqueeSelection(), "marquee selection setting toggles");
    click({660, 199});
    click({660, 263});
    click({644, 327});
    click({565, 391});
    Check(!bench.Display().showHidden && !bench.Display().showExtensions && bench.Display().fontSize == 18,
          "settings apply immediately");
    bench.Tick(.25f);
    draw();
    Check(renderer.SavePng(L"settings-compact.png"), "save compact settings");
    bench.SetCloneHooks([] { return L"D:\\测试 [GitHub]\\仓库"; }, {}, {});
    click({72, 237});
    bench.Tick(.25f);
    draw();
    click({245, 198});
    click({660, 267});
    bench.Tick(.25f);
    draw();
    Check(bench.CloneDirectory() == L"D:\\测试 [GitHub]\\仓库" && renderer.SavePng(L"settings-github.png"),
          "change default clone folder");
    bench.SetDark(true);
    click({72, 280});
    bench.Tick(.25f);
    draw();
    Check(!bench.HitTest({660, 267}) && renderer.SavePng(L"about.png"), "about hides unrelated controls");
    bench.KeyDown(VK_LEFT, shortcut::Alt);
    draw();
    Check(bench.VisibleRows() == 1 && bench.SelectedCount() == 1 &&
          bench.CurrentViewMode() == FileView::ViewMode::Details, "existing view and visible selection preserved");
    Check(bench.KeyDown(VK_F2) && bench.FocusedInput()->Text() == L"report.final.txt", "rename retains full filename");
    bench.KeyDown(VK_ESCAPE);
    bench.Press({290, 202}, false);
    Check(bench.TakeFileDrag({290, 232}) == std::vector<std::wstring>{L"C:\\Work\\report.final.txt"},
          "hidden suffix remains in drag paths");
    bench.SelectFileTab(0);
    Check(bench.VisibleRows() == 1, "settings reach inactive views");
    bench.NewFileTab();
    Check(bench.CurrentViewMode() == FileView::ViewMode::MediumIcons, "default view applies to new folders");
    std::wstring opened;
    Workbench restored([&](std::wstring path) { opened = std::move(path); }, {}, {}, config.Layout());
    restored.Show(listing);
    CloneRequest request;
    restored.SetCloneHooks({}, [&](CloneRequest r) { request = std::move(r); }, {});
    restored.OpenRemoteDialog(L"owner/repo", Workbench::RemoteProvider::Clone);
    restored.KeyDown(VK_RETURN);
    Check(request.directory == L"D:\\测试 [GitHub]\\仓库" && !request.mirrors, "saved clone preferences");
    restored.SetCloneUpdate({L"克隆完成", request.directory + L"\\repo", true});
    Check(!restored.Display().showHidden && !restored.Display().showExtensions && restored.Display().fontSize == 18 &&
          restored.CurrentViewMode() == FileView::ViewMode::MediumIcons && restored.VisibleRows() == 1 &&
          !restored.MarqueeSelection(),
          "display preferences restored");
    const auto tabs = restored.FileTabCount();
    Check(restored.KeyDown(VK_RETURN) && !restored.RemoteDialogOpen() && restored.FileTabCount() == tabs + 1 &&
          opened == request.directory + L"\\repo", "open finished clone in a new folder tab");
    bench.OpenPalette();
    bench.FocusedInput()->SetText(L"关于 FileDeck");
    Check(bench.KeyDown(VK_RETURN) && bench.SettingsOpen(), "about command opens settings");
    renderer.Resize(1440, 920, 192);
    bench.Tick(.25f);
    draw();
    Check(bench.HitTest({660, 338}) && !bench.HitTest({660, 362}) &&
          renderer.SavePng(L"about-200.png"), "about command skips general page and exposes repo links");
    bench.Wheel({360, 300}, -4);
    bench.Tick(.25f);
    draw();
    Check(renderer.SavePng(L"about-200-scrolled.png"), "about dependencies scroll");
    bench.Wheel({360, 300}, 4);
    bench.Tick(.25f);
    draw();
    click({72, 237});
    bench.Tick(.25f);
    draw();
    click({360, 198});
    Check(bench.CloneDirectory() == DefaultCloneDirectory(), "restore clone directory at 200% scale");
    FileView view([](std::wstring) {});
    view.SetDisplaySettings(restored.Display());
    view.Show(listing);
    Check(view.DisplayName(*view.VisibleRow(0)) == L"report.final" &&
          view.DisplayName(Entry{L".gitignore", 0, false}) == L".gitignore" &&
          view.DisplayName(Entry{L"v1.2", 0, true}) == L"v1.2", "only file suffixes are hidden");
    view.SetFilter(L".txt");
    Check(view.VisibleRows() == 1 && view.VisibleRow(0)->name == L"report.final.txt", "filter uses real names");
    view.Show(MakeTabListing(L"sftp://1/demo", L".env"));
    Check(view.VisibleRows() == 0, "hide SFTP dotfiles");
    renderer.Resize(1360, 800, 96);
    bench.OpenPalette();
    bench.FocusedInput()->SetText(L"关于 FileDeck");
    Check(bench.KeyDown(VK_RETURN) && bench.SettingsOpen(), "wide about");
    bench.Tick(.25f);
    draw();
    Check(renderer.SavePng(L"about-wide-dark.png"), "save wide about");
    bench.SetDark(false);
    bench.Tick(.25f);
    draw();
    Check(renderer.SavePng(L"about-wide-light.png"), "save wide about light");
}

void TestRecycleBin() {
    using enum FileOperationKind;
    xgui::Renderer renderer;
    Check(renderer.InitOffscreen(1360, 800), "recycle bin renderer");
    auto& popups = xgui::PopupHost::Instance();
    popups.Attach(&renderer, renderer.ClientRect());
    TemporarySettings config;
    std::ofstream(std::filesystem::path(config.Layout()))
        << R"({"panels":{"panel.terminal":false,"panel.tabs":false}})";
    std::vector<std::wstring> left, right;
    std::vector<FileOperationRequest> requests;
    auto openLeft = [&](std::wstring path) { left.push_back(std::move(path)); };
    auto openRight = [&](std::wstring path) { right.push_back(std::move(path)); };
    Workbench bench(openLeft, {}, [&](FileOperationRequest r) { requests.push_back(std::move(r)); }, config.Layout());
    int shellRequests = 0;
    bench.SetShellMenu([&](ShellRequest) { ++shellRequests; });
    auto draw = [&] {
        popups.Tick(.3f);
        bench.Draw(renderer, renderer.ClientRect());
    };
    auto click = [&](xgui::Point p) {
        bench.Move(p);
        bench.Press(p, false);
        bench.Release(p);
        draw();
    };
    const auto local = MakeTabListing(L"C:\\Work", L"report.txt");
    bench.OpenFolders(local->path, openRight);
    bench.ShowPane(local, false);
    draw();
    xgui::Point quick{1290, 126};
    for (; quick.y < 350; quick.y += 30) {
        bench.Move(quick);
        if (bench.TooltipText() == L"打开回收站") break;
    }
    Check(quick.y < 350, "recycle bin shortcut in quick access");
    click(quick);
    Check(left.size() == 2 && left.back() == kRecycleBinPath && requests.empty() && bench.FileTabCount() == 1,
          "quick access opens bin in the current tab without launching Explorer");

    auto sample = [](bool reverse) {
        auto bin = std::make_shared<Listing>();
        bin->path = kRecycleBinPath;
        bin->complete = true;
        auto add = [&](const char* id, const wchar_t* folder, uint64_t size, uint64_t time) {
            auto index = static_cast<uint32_t>(bin->recycled.size());
            bin->recycled.push_back(std::make_shared<RecycleInfo>(id, folder));
            bin->rows.push_back(std::make_shared<Entry>(L"report.txt", size, false, time, FILE_ATTRIBUTE_NORMAL, index));
        };
        if (!reverse) add("first", L"C:\\Work", 42, 133800000000000000ull);
        add("second", L"D:\\Archive", 12000, 133900000000000000ull);
        if (reverse) add("first", L"C:\\Work", 42, 133800000000000000ull);
        return bin;
    };
    auto partial = sample(false);
    partial->complete = false;
    bench.ShowPane(partial, false);
    draw();
    const auto bar = bench.FileTabBarRect();
    const xgui::Point tab{bar.x + 48, bar.CY()};
    bench.Move(tab);
    Check(bench.CurrentPath() == kRecycleBinPath && bench.TooltipText() == L"文件夹标签页　回收站" &&
          bench.DropAt(tab).directory.empty() && bench.VisibleRows() == 2, "bin tab title, rows and drop guard");
    Check(bench.KeyDown('L', shortcut::Ctrl) && bench.FocusedInput()->Text() == L"回收站", "bin address label");
    bench.KeyDown(VK_ESCAPE);
    Check(bench.KeyDown('F', shortcut::Ctrl), "filter bin");
    for (wchar_t ch : std::wstring_view(L"archive")) bench.Char(ch);
    Check(bench.VisibleRows() == 1 && bench.VisibleRow(0)->size == 12000, "filter by original location");
    bench.KeyDown(VK_ESCAPE);
    Check(bench.KeyDown(VK_DOWN) && bench.SelectedCount() == 1 && !bench.KeyDown(VK_F2) &&
          !bench.KeyDown('C', shortcut::Ctrl) && !bench.KeyDown('V', shortcut::Ctrl) &&
          !bench.KeyDown('N', shortcut::Ctrl | shortcut::Shift), "bin blocks normal file commands");
    Check(bench.KeyDown(VK_RETURN) && popups.ModalBlocking() && popups.Key(VK_ESCAPE) && requests.empty(),
          "items in a partial bin snapshot can already be selected for restore");
    draw();
    bench.ShowPane(sample(true), false);
    draw();
    Check(bench.SelectedCount() == 1 && bench.VisibleRow(0)->size == 12000 &&
          renderer.SavePng(L"recycle-bin.png"), "same name entries stay distinct after refresh");
    Check(bench.KeyDown(VK_DELETE) && popups.ModalBlocking() && requests.empty(), "purge requires confirmation");
    draw();
    Check(popups.Key(VK_ESCAPE) && requests.empty(), "cancel purge");
    draw();
    Check(bench.ContextMenu() && !shellRequests && popups.Key(VK_DOWN) && popups.Key(VK_RETURN) &&
          popups.ModalBlocking() && requests.empty(), "bin context menu offers restore without shell verbs");
    draw();
    Check(popups.Key(VK_RETURN) && requests.size() == 1 && requests.back().kind == Restore &&
          requests.back().directory == kRecycleBinPath && requests.back().recycled.size() == 1 &&
          requests.back().recycled.front()->id == "first",
          "restore uses selected shell id after reorder");
    bench.OperationFinished({requests.back(), {}, 1});
    Check(left.size() == 2 && bench.VisibleRows() == 1 && bench.VisibleRow(0)->size == 12000 &&
          !bench.SelectedCount(), "restore removes only the selected duplicate without a full scan");
    const auto remaining = sample(true);
    remaining->rows.pop_back();
    draw();
    Check(!bench.SelectedCount() && bench.KeyDown(VK_DOWN) && bench.KeyDown(VK_DELETE) && popups.Key(VK_RETURN) &&
          requests.size() == 2 && requests.back().kind == Purge &&
          requests.back().recycled.size() == 1 && requests.back().recycled.front()->id == "second",
          "purge only the selected duplicate");
    bench.OperationFinished({requests.back(), {}, 1});
    Check(left.size() == 2 && !bench.VisibleRows(), "purge updates the view immediately");
    auto empty = std::make_shared<Listing>();
    empty->path = kRecycleBinPath;
    empty->complete = true;
    draw();
    Check(!bench.VisibleRows() && !bench.KeyDown(VK_DELETE) && renderer.SavePng(L"recycle-bin-empty.png"),
          "empty bin has no delete action");
    Check(bench.KeyDown(VK_LEFT, shortcut::Alt) && left.back() == local->path, "back from recycle bin");
    bench.ShowPane(local, false);
    draw();
    Check(bench.KeyDown(VK_RIGHT, shortcut::Alt) && left.back() == kRecycleBinPath, "forward to recycle bin");
    auto failed = std::make_shared<Listing>(*empty);
    failed->error = ERROR_ACCESS_DENIED;
    bench.ShowPane(failed, false);
    draw();
    const auto attempts = left.size();
    Check(bench.KeyDown(VK_F5) && left.size() == attempts + 1 && left.back() == kRecycleBinPath &&
          requests.size() == 2, "bin read error retries in place");
    bench.ShowPane(sample(false), false);
    draw();
    Check(bench.KeyDown('A', shortcut::Ctrl) && bench.SelectedCount() == 2 && bench.KeyDown(VK_DELETE) &&
          popups.ModalBlocking(), "confirm multiple recycled items");
    bench.ShowPane(remaining, false);
    draw();
    Check(!popups.ModalBlocking() && requests.size() == 2, "changed selection dismisses stale confirmation");
    bench.OpenPalette();
    for (wchar_t ch : std::wstring_view(L"清空回收站")) bench.Char(ch);
    Check(bench.KeyDown(VK_RETURN) && popups.ModalBlocking() && popups.Key(VK_ESCAPE) && requests.size() == 2,
          "empty from command palette uses in-app confirmation");
    draw();
    bench.OpenPalette();
    for (wchar_t ch : std::wstring_view(L"打开回收站")) bench.Char(ch);
    Check(bench.KeyDown(VK_RETURN) && left.size() == attempts + 2 && left.back() == kRecycleBinPath &&
          requests.size() == 2, "command palette uses in-app navigation");
    bench.ShowPane(empty, false);
    bench.SaveLayout();
    Workbench restored(openLeft, {}, {}, config.Layout());
    restored.OpenFolders({}, openRight);
    Check(left.size() == attempts + 3 && left.back() == kRecycleBinPath, "reopen saved recycle bin tab");

    bench.NewFileTab(local->path);
    bench.ShowPane(local, false);
    bench.ToggleSplit();
    bench.ShowPane(empty, true);
    draw();
    Check(bench.KeyDown(VK_DOWN) && !bench.KeyDown('C', shortcut::Ctrl | shortcut::Shift) &&
          bench.KeyDown(VK_DELETE) && popups.Key(VK_RETURN) && requests.back().kind == Recycle,
          "local commands restored and transfer into bin blocked");
    bench.OperationFinished({requests.back(), {}, 1});
    Check(right.size() == 2 && right.back() == kRecycleBinPath && bench.CurrentPath() == local->path,
          "recycling updates the opposite pane without changing focus");
    popups.CloseAll();
    popups.Attach(nullptr, {});
}

void TestEmptyRecycleBin() {
    xgui::Renderer renderer;
    Check(renderer.InitOffscreen(1060, 660), "empty bin offscreen renderer");
    auto& popups = xgui::PopupHost::Instance();
    popups.Attach(&renderer, renderer.ClientRect());
    std::vector<std::wstring> opens;
    std::vector<FileOperationRequest> requests;
    FileView view([&](std::wstring path) { opens.push_back(std::move(path)); }, {},
                  [&](FileOperationRequest request) { requests.push_back(std::move(request)); });
    auto draw = [&] {
        popups.Tick(.3f);
        view.Draw(renderer, renderer.ClientRect());
    };
    auto sample = [](std::initializer_list<const char*> names) {
        auto list = std::make_shared<Listing>();
        list->path = kRecycleBinPath;
        list->complete = true;
        for (const auto name : names) {
            const auto i = static_cast<uint32_t>(list->rows.size());
            const std::string id(name);
            list->recycled.push_back(std::make_shared<RecycleInfo>(id, L"C:\\Work"));
            list->rows.push_back(std::make_shared<Entry>(std::wstring(id.begin(), id.end()), 10, false, 0, 0, i));
        }
        return list;
    };
    constexpr auto command = "recycle.empty";
    view.Show(MakeTabListing(L"C:\\Work", L"ordinary.txt"));
    Check(!view.MenuAction(command) && !view.Invoke(command), "empty is only available in the bin");
    const auto bin = sample({"first", "second"});
    auto partial = sample({"first"});
    partial->complete = false;
    view.Show(partial);
    Check(!view.Invoke(command), "cannot empty a partial listing");
    auto failed = sample({"first"});
    failed->error = ERROR_ACCESS_DENIED;
    view.Show(failed);
    Check(!view.Invoke(command), "cannot empty a failed listing");
    auto unreadable = sample({"second"});
    unreadable->unreadableRecycled = 1;
    view.Show(unreadable);
    Check(!view.Invoke(command) && view.VisibleRows() == 1, "unreadable records block empty but preserve readable rows");
    view.Show(bin);
    draw();
    Check(view.MenuAction(command)->danger && view.ContextMenu() && popups.Key(VK_DOWN) && popups.Key(VK_RETURN) &&
          popups.ModalBlocking() && requests.empty(), "context menu without selection requires confirmation");
    draw();
    Check(popups.Key(VK_ESCAPE) && requests.empty(), "cancel empty");
    draw();
    Check(view.Invoke(command) && popups.ModalBlocking(), "confirm empty");
    view.Show(sample({"first", "replacement"}));
    Check(popups.Key(VK_RETURN) && requests.empty(), "same count with changed identities invalidates confirmation");
    draw();
    view.Show(bin);
    view.SetFilter(L"first");
    draw();
    Check(view.VisibleRows() == 1 && view.Invoke(command), "empty under a filter");
    draw();
    Check(renderer.SavePng(L"recycle-empty-confirm.png") && popups.Key(VK_RETURN) && requests.size() == 1 &&
          requests.back().emptyRecycleBin && requests.back().kind == FileOperationKind::Purge &&
          requests.back().directory == kRecycleBinPath && requests.back().recycled == bin->recycled &&
          !view.Invoke(command), "submit the entire confirmed snapshot once");
    view.OperationFinished({requests.back(), {}, 2});
    Check(opens == std::vector<std::wstring>{kRecycleBinPath} && !view.Invoke(command) &&
          view.OperationStatus().find(L"核对") != std::wstring::npos, "rescan before claiming success");
    view.Show(sample({"new"}));
    Check(view.VisibleRows() == 0 && view.OperationStatus().find(L"还有 1 项") != std::wstring::npos,
          "late arrival remains even when hidden by the filter");
    view.SetFilter({});
    view.Show(bin);
    draw();
    Check(view.Invoke(command) && popups.Key(VK_RETURN) && requests.size() == 2, "submit second empty");
    view.OperationFinished({requests.back(), L"项目正被其他程序使用", 1});
    view.Show(sample({"second"}));
    Check(opens.size() == 2 && view.VisibleRows() == 1 && view.OperationStatus().find(L"1/2") != std::wstring::npos &&
          view.OperationStatus().find(L"其他程序使用") != std::wstring::npos, "report partial count and reason");
    draw();
    Check(view.Invoke(command) && popups.Key(VK_RETURN) && requests.size() == 3, "retry remaining item");
    view.OperationFinished({requests.back(), {}, 1});
    view.Show(partial);
    Check(!view.Invoke(command) && view.OperationStatus().find(L"核对") != std::wstring::npos, "wait for final snapshot");
    view.Show(failed);
    Check(!view.Invoke(command) && view.OperationStatus().find(L"无法确认") != std::wstring::npos,
          "failed verification must not report an empty bin");
    Check(view.Invoke("folder.refresh"), "retry verification");
    view.Show(sample({}));
    Check(!view.Invoke(command) && !view.VisibleRows() && view.OperationStatus().starts_with(L"已清空回收站"),
          "empty confirmed by complete scan");
    draw();
    view.Show(bin);
    Check(view.Invoke(command) && popups.Key(VK_RETURN), "start before leaving bin");
    view.OpenFolder(L"C:\\Work");
    view.OperationFinished({requests.back(), {}, 2});
    Check(opens.back() == L"C:\\Work", "empty result must not interrupt navigation away");
    popups.CloseAll();
    popups.Attach(nullptr, {});
}

void TestPanes() {
    xgui::Renderer renderer;
    Check(renderer.InitOffscreen(1320, 800), "split renderer");
    TemporarySettings config;
    std::ofstream(std::filesystem::path(config.Layout())) << R"({"panels":{"panel.terminal":false}})";
    std::vector<std::wstring> left, right;
    std::vector<FileOperationRequest> requests;
    const auto openLeft = [&](std::wstring path) { left.push_back(std::move(path)); };
    const auto openRight = [&](std::wstring path) { right.push_back(std::move(path)); };
    Workbench bench(openLeft, {}, [&](FileOperationRequest r) { requests.push_back(std::move(r)); }, config.Layout());
    const auto draw = [&] { bench.Draw(renderer, renderer.ClientRect()); };
    const auto alpha = MakeTabListing(L"C:\\Alpha", L"alpha.txt");
    const auto beta = MakeTabListing(L"C:\\[Beta]", L"beta.txt");
    const auto other = MakeTabListing(L"C:\\Alpha", L"same-path.txt");
    const int mods = shortcut::Ctrl | shortcut::Shift;
    bench.OpenFolders(alpha->path, openRight);
    bench.ShowPane(alpha, false);
    draw();
    Check(bench.KeyDown('D', mods) && bench.Split() && right.back() == alpha->path && left.size() == 1,
          "split clones a single tab without cancelling the first provider");
    bench.ShowPane(other, true);
    draw();
    Check(bench.VisibleRow(0)->name == L"alpha.txt" && bench.KeyDown(VK_F6) &&
          bench.VisibleRow(0)->name == L"same-path.txt" && bench.RightFocused(), "same path providers are isolated");
    Check(bench.KeyDown(VK_DOWN) && !bench.KeyDown('M', mods), "no move into the source folder");
    bench.KeyDown('L', shortcut::Ctrl);
    bench.FocusedInput()->SetText(beta->path);
    bench.KeyDown(VK_RETURN);
    Check(right.back() == beta->path && left.size() == 1, "right address uses right provider");
    beta->watching = false;
    bench.ShowPane(beta, true);
    draw();
    const auto row = [&](bool right) {
        const auto rect = bench.PaneRect(right);
        return xgui::Point{rect.x + 60, rect.y + 96};
    };
    Check(bench.HitTest(row(false)) && bench.HitTest(row(true)) &&
          bench.HitTest(row(false)) != bench.HitTest(row(true)), "separate list controls");
    const auto check = [&](bool right) {
        const xgui::Point p{bench.PaneRect(right).x + 24, row(right).y};
        bench.Press(p, false);
        bench.Release(p);
        draw();
    };
    check(false);
    Check(!bench.RightFocused() && bench.SelectedCount() == 1, "checkbox focuses and selects in left pane");
    check(true);
    Check(bench.RightFocused() && bench.SelectedCount() == 1, "checkbox focuses and selects in right pane");
    check(false);
    Check(!bench.SelectedCount() && bench.KeyDown(VK_F6) && bench.SelectedCount() == 1,
          "unchecking left pane preserves right pane selection");
    check(true);
    bench.Press(row(false), false);
    auto paths = bench.TakeFileDrag(row(true));
    Check(!bench.RightFocused() && paths == std::vector<std::wstring>{L"C:\\Alpha\\alpha.txt"} &&
          bench.DropAt(row(true)).directory == beta->path, "drag between panes");
    bench.DropFiles(beta->path, paths, false);
    Check(requests.size() == 1 && requests.back().kind == FileOperationKind::Copy, "copy via drag");
    const auto bar = bench.FileTabBarRect();
    const xgui::Point first{bar.x + 50, bar.CY()}, second{first.x + 164, first.y};
    bench.Press(first, false);
    bench.Move(second);
    draw();
    bench.Release(second);
    Check(bench.ActiveFileTab() == 1 && bench.CurrentPath() == alpha->path && !bench.RightFocused(),
          "reorder keeps the source in the left pane");
    bench.OperationFinished({requests.back(), {}});
    Check(bench.OperationStatus() == L"已复制" && right.size() == 3 && right.back() == beta->path &&
          left.size() == 1, "operation follows stable tab and refreshes unwatched destination");
    bench.ShowPane(beta, true);
    Check(bench.KeyDown('C', mods) && requests.back().directory == beta->path &&
          requests.back().sources == paths && requests.back().origin == requests.front().origin,
          "copy command preserves origin after reordering");
    bench.OperationFinished({requests.back(), {}});
    bench.ShowPane(beta, true);
    Check(bench.KeyDown('M', mods) && requests.back().kind == FileOperationKind::Move, "move to other pane");
    bench.OperationFinished({requests.back(), L"操作已取消"});
    bench.ShowPane(beta, true);
    bench.Press(second, false);
    bench.Move(first);
    Check(bench.ActiveFileTab() == 0 && bench.KeyDown(VK_ESCAPE) && bench.ActiveFileTab() == 1,
          "escape restores tab order");
    draw();
    const auto before = bench.PaneRect(false);
    const xgui::Point grab{before.R() + 3, before.CY()}, moved{grab.x + 60, grab.y};
    bench.Press(grab, false);
    bench.Move(moved);
    draw();
    bench.Release(moved);
    Check(bench.PaneRect(false).w > before.w + 50 && bench.PaneRect(true).w > 240, "splitter resizes panes");
    bench.Press(row(true), false);
    bench.Release(row(true));
    bench.Tick(.3f);
    draw();
    Check(bench.RightFocused() && bench.CurrentPath() == beta->path && renderer.SavePng(L"split.png"),
          "focus and paint right pane");
    bench.SaveLayout();
    Workbench restored(openLeft, {}, {}, config.Layout());
    restored.OpenFolders({}, openRight);
    restored.Draw(renderer, renderer.ClientRect());
    Check(restored.Split() && restored.RightFocused() && restored.ActiveFileTab() == 0 &&
          left.back() == alpha->path && right.back() == beta->path &&
          restored.PaneRect(false).w == bench.PaneRect(false).w, "restore order, focus, paths and divider");
    restored.ShowPane(alpha, false);
    restored.ShowPane(beta, true);
    const xgui::Point toggle{1100, 50};
    restored.Press(toggle, false);
    restored.Release(toggle);
    restored.Draw(renderer, renderer.ClientRect());
    Check(!restored.Split() && restored.CurrentPath() == beta->path && left.back() == beta->path &&
          right.back().empty(), "toolbar collapse retains focused folder and transfers its watcher");
    restored.Press(toggle, false);
    restored.Release(toggle);
    Check(restored.Split() && restored.FileTabCount() == 2 && right.back() == alpha->path,
          "reopen split with existing tabs");
    renderer.Resize(720, 460, 96);
    draw();
    Check(bench.PaneRect(false).w >= 244 && bench.PaneRect(true).w >= 244 &&
          renderer.SavePng(L"split-compact.png"), "both panes usable at minimum size");
    auto empty = std::make_shared<Listing>(*beta);
    empty->rows.clear();
    bench.ShowPane(empty, true);
    draw();
    Check(bench.DropAt(row(true)).directory == beta->path && renderer.SavePng(L"split-empty.png"),
          "empty pane remains a drop target");
    bench.CloseFileTab(bench.ActiveFileTab());
    bench.ShowPane(beta, true);
    Check(!bench.Split() && bench.FileTabCount() == 1 && bench.CurrentPath() == alpha->path &&
          right.back().empty(), "closing a pane cancels its provider and rejects late snapshots");
}

void CheckTabStrips(Workbench& workbench, xgui::Renderer& renderer) {
    workbench.NewFileTab(L"C:\\Projects\\文件夹名称很长时应当保留关闭按钮的空间");
    workbench.NewFileTab(kComputerPath);
    workbench.NewTerminalTab();
    workbench.SelectFileTab(0);
    workbench.SelectTerminalTab(0);
    const auto project = MakeTabListing(L"C:\\Projects\\Anvil", L"README.md");
    workbench.Show(project);
    workbench.Show(MakeTabListing(L"C:\\Projects\\Anvil\\src", L"main.cpp"));
    Check(workbench.KeyDown(VK_LEFT, shortcut::Alt), "prepare both directions of folder history");
    workbench.Show(project);
    const auto draw = [&] { workbench.Draw(renderer, renderer.ClientRect()); };
    const auto click = [&](xgui::Point p) {
        workbench.Press(p, false);
        workbench.Release(p);
    };
    std::vector<uint8_t> pixels;
    int w = 0, h = 0;
    const auto read = [&] {
        Check(renderer.ReadPixels(&pixels, &w, &h), "read tab strips");
    };
    const auto capture = [&] {
        draw();
        read();
    };
    const auto rgb = [&](float x, float y) {
        const int col = static_cast<int>(x * renderer.Scale() + .5f);
        const int row = static_cast<int>(y * renderer.Scale() + .5f);
        Check(col >= 0 && col < w && row >= 0 && row < h, "tab sample inside frame");
        const auto pos = (row * w + col) * 4;
        return std::array{pixels[pos], pixels[pos + 1], pixels[pos + 2]};
    };
    const auto band = [&](xgui::Rect rect) {
        const auto px = [&](float v) { return static_cast<int>(v * renderer.Scale() + .5f); };
        std::vector<uint8_t> result;
        for (int y = px(rect.y); y < px(rect.B()); ++y) {
            const auto row = pixels.begin() + y * w * 4;
            result.insert(result.end(), row + px(rect.x) * 4, row + px(rect.R()) * 4);
        }
        return result;
    };
    for (int dpi : {96, 120, 144, 192}) {
        renderer.Resize(MulDiv(1320, dpi, 96), MulDiv(800, dpi, 96), static_cast<float>(dpi));
        workbench.SetDark(dpi != 96);
        capture();
        const auto bar = workbench.FileTabBarRect();
        const float left = bar.x + 8;
        const xgui::Rect nav{bar.x, bar.B(), 164, 44};
        const auto buttons = band(nav);
        for (int i = 0; i < 4; ++i) {
            auto* button = workbench.HitTest({bar.x + 26 + i * 38, nav.CY()});
            Check(button && button->Bounds().y > bar.B(), "navigation button below tabs");
            workbench.Draw(renderer, button->Bounds().Inflate(3));
        }
        read();
        Check(band(nav) == buttons, "partial navigation redraw matches full frame under active tab");
        const auto checkStrip = [&](float bottom) {
            constexpr float stride = 164;
            const float px = 1.f / renderer.Scale();
            const float top = bottom - bar.h + 4;
            const float cy = (top + bottom) * .5f;
            const auto bg = rgb(left - 4, cy);
            const auto surface = rgb(left + 10, bottom + 1);
            Check(surface != bg && rgb(left + 10, cy) == surface, "active tab uses its content background");
            Check(rgb(left + 80, top + px) != surface && rgb(left + 40, top + px) == surface,
                  "accent is centered and inset from the top corners");
            for (float x : {left + 2, left + 80, left + 158}) {
                for (int dy = 1; dy <= 9; ++dy)
                    Check(rgb(x, bottom - dy * px) == surface, "active tab joins content without seams");
            }
            Check(rgb(left, bottom - px) == surface && rgb(left + 160 - px, bottom - px) == surface,
                  "both side borders curve out at the base");
            const auto rule = rgb(left + stride + 10, bottom - px);
            Check(rule != bg && rule != surface && rgb(left - 6, bottom - px) == rule,
                  "bottom divider stops on both sides of the active tab");
            const float divider = left + 2 * stride - 2;
            Check(rgb(divider, cy) != bg && rgb(divider - px, cy) == bg && rgb(divider + px, cy) == bg,
                  "adjacent inactive tabs separated by one pixel");
        };
        checkStrip(bar.B());
        checkStrip(workbench.TerminalRect().y);
        if (dpi == 96) Check(renderer.SavePng(L"tabs-light.png"), "save light tab strips");
        if (dpi == 144) Check(renderer.SavePng(L"tabs-dark-150.png"), "save dark tab strips");

        workbench.Move({bar.x + 26 + 3 * 38, nav.CY()});
        workbench.Tick(.4f);
        capture();
        const auto hovered = band(nav);
        const xgui::Rect below{nav.x, nav.B(), 240, 36};
        const auto header = band(below);
        workbench.Tick(.4f);
        capture();
        Check(band(nav) == hovered, "refresh tooltip leaves navigation buttons unobscured");
        Check(band(below) != header, "refresh tooltip appears below the navigation buttons");
        if (dpi == 96) Check(renderer.SavePng(L"tabs-navigation.png"), "save navigation tooltip preview");
        workbench.Move({left + 40, bar.CY()});
        workbench.Tick(.4f);
        capture();
        Check(band(nav) == buttons && band(below) == header, "entering the tab clears navigation hover and tooltip");
        workbench.Move({-1, -1});
        capture();
    }

    const auto bar = workbench.FileTabBarRect();
    const float y = bar.CY() + 2;
    const xgui::Point close{bar.x + 8 + 160 - 15, y};
    const xgui::Point add{bar.x + 6 + 4 * 164 + 16, y};
    const auto idle = rgb(close.x + 7, y);
    const auto idleAdd = rgb(add.x + 8, y);
    workbench.Move({bar.x + 50, y});
    capture();
    Check(rgb(close.x + 7, y) == idle, "hovering title does not highlight close");
    workbench.Move(close);
    capture();
    Check(rgb(close.x + 7, y) != idle, "close has its own hover feedback");
    workbench.Move(add);
    capture();
    Check(rgb(add.x + 8, y) != idleAdd && rgb(close.x + 7, y) == idle, "hover follows pointer to add button");
    const xgui::Point inactiveClose{close.x + 164, y};
    click(inactiveClose);
    Check(workbench.ActiveFileTab() == 1 && workbench.FileTabCount() == 4, "hidden close selects inactive tab");
    draw();
    workbench.Tick(.25f);
    capture();
    const float baseline = bar.B() - 1.f / renderer.Scale();
    const float middle = bar.x + 8 + 164 + 80;
    const auto rule = rgb(middle - 164, baseline);
    Check(rule == rgb(middle + 164, baseline) && rule != rgb(middle, baseline) &&
          rgb(middle, baseline) == rgb(middle, bar.B() + 1),
          "the opening in the divider follows the selected tab");
    Check(renderer.SavePng(L"tabs-middle-200.png"), "save selected middle tab");
    workbench.Move(close);
    draw();
    click(close);
    Check(workbench.ActiveFileTab() == 0 && workbench.FileTabCount() == 3, "visible close removes hovered tab");

    renderer.Resize(1080, 900, 144.f);
    workbench.SelectFileTab(2);
    workbench.SelectTerminalTab(1);
    draw();
    workbench.Tick(.25f);
    draw();
    const auto narrow = workbench.FileTabBarRect();
    const float ty = workbench.TerminalRect().y - narrow.h * .5f + 2;
    Check(renderer.SavePng(L"tabs-narrow-150.png"), "save tab overflow preview");
    click({narrow.R() - 38, y});
    Check(workbench.ActiveFileTab() == 1, "folder overflow previous");
    draw();
    click({narrow.R() - 18, y});
    Check(workbench.ActiveFileTab() == 2, "folder overflow next");
    draw();
    click({narrow.x + 24, y});
    Check(workbench.ActiveFileTab() == 2, "last folder remains in the visible slot");
    click({narrow.R() - 70, ty});
    Check(workbench.ActiveTerminalTab() == 0 && workbench.TerminalFocused(), "terminal overflow previous");
    draw();
    click({narrow.R() - 50, ty});
    Check(workbench.ActiveTerminalTab() == 1, "terminal overflow next");
    click({narrow.R() - 64, y});
    Check(workbench.FileTabCount() == 4 && workbench.ActiveFileTab() == 3, "add folder during overflow");
    click({narrow.R() - 96, ty});
    Check(workbench.TerminalTabCount() == 4 && workbench.ActiveTerminalTab() == 3, "add terminal during overflow");
    draw();
    const auto path = workbench.CurrentPath();
    const xgui::Point last{narrow.x + 24, y}, edge{narrow.x, y};
    workbench.Press(last, false);
    workbench.Move(edge);
    for (int i = 0; i < 4; ++i) {
        workbench.Tick(.35f);
        draw();
    }
    Check(workbench.ActiveFileTab() == 0 && workbench.CurrentPath() == path,
          "hold at the edge to drag a tab across overflow");
    workbench.Release(edge);
}

void TestTabs() {
    auto& popups = xgui::PopupHost::Instance();
    popups.CloseAll();
    popups.Tick(.5f);
    xgui::Renderer renderer;
    Check(renderer.InitOffscreen(1320, 800), "tabs offscreen renderer");
    popups.Attach(&renderer, renderer.ClientRect());

    const auto layout = std::filesystem::temp_directory_path() / L"filedeck-tabs-test" / L"layout.json";
    std::error_code ignored;
    std::filesystem::remove(layout, ignored);
    std::vector<std::wstring> openedPaths;
    std::vector<FileOperationRequest> operations;
    Workbench workbench([&](std::wstring p) { openedPaths.push_back(std::move(p)); }, {},
                        [&](FileOperationRequest request) { operations.push_back(std::move(request)); }, layout.wstring());
    workbench.Show(MakeTabListing(L"C:\\Alpha", L"alpha-one.txt"));
    workbench.Draw(renderer, renderer.ClientRect());
    Check(workbench.FileTabCount() == 1 && workbench.CurrentPath() == L"C:\\Alpha", "initial folder tab");

    workbench.NewFileTab(L"C:\\Beta");
    Check(workbench.FileTabCount() == 2 && workbench.ActiveFileTab() == 1 && openedPaths.back() == L"C:\\Beta",
          "new folder tab requests its own path");
    workbench.Show(MakeTabListing(L"C:\\Beta", L"beta-one.txt"));
    workbench.Draw(renderer, renderer.ClientRect());
    Check(workbench.CurrentPath() == L"C:\\Beta" && workbench.VisibleRow(0)->name == L"beta-one.txt",
          "folder tab 2 has independent view state");

    const xgui::Rect bar = workbench.FileTabBarRect();
    Check(bar.h > 20.f && bar.y >= 39.f && bar.y < 80.f, "folder tab bar sits between top bar and view");
    workbench.Press({bar.x + 24.f, bar.y + bar.h * .5f}, false);
    workbench.Release({bar.x + 24.f, bar.y + bar.h * .5f});
    Check(workbench.ActiveFileTab() == 0 && workbench.CurrentPath() == L"C:\\Alpha",
          "click folder tab switches to its directory");

    // 后台标签返回的目录快照必须投递到它自己的 FileView，不能覆盖当前视图
    workbench.Show(MakeTabListing(L"C:\\Beta", L"beta-two.txt"));
    Check(workbench.CurrentPath() == L"C:\\Alpha" && workbench.VisibleRow(0)->name == L"alpha-one.txt",
          "background snapshot does not hijack active tab");
    workbench.SelectFileTab(1);
    Check(workbench.CurrentPath() == L"C:\\Beta" && workbench.VisibleRow(0)->name == L"beta-two.txt",
          "background snapshot routed to owning folder tab");

    Check(workbench.KeyDown('T', shortcut::Ctrl), "Ctrl+T handled");
    Check(workbench.FileTabCount() == 3, "Ctrl+T adds folder tab");
    workbench.CloseFileTab(2);
    Check(workbench.FileTabCount() == 2, "close folder tab");

    workbench.Draw(renderer, renderer.ClientRect());
    TerminalTestAccess::Seed(workbench.Terminal(), renderer, workbench.TerminalRect(), 40, "tabzero");
    Check(workbench.Terminal().ScreenText().find(L"tabzero-") != std::wstring::npos, "terminal tab 0 buffer seeded");
    workbench.NewTerminalTab();
    Check(workbench.TerminalTabCount() == 2 && workbench.ActiveTerminalTab() == 1, "new terminal tab selected");
    workbench.Draw(renderer, renderer.ClientRect());
    TerminalTestAccess::Seed(workbench.Terminal(), renderer, workbench.TerminalRect(), 40, "tabtwo");
    Check(workbench.Terminal().ScreenText().find(L"tabtwo-") != std::wstring::npos &&
          workbench.Terminal().ScreenText().find(L"tabzero") == std::wstring::npos,
          "terminal tab 1 owns a separate terminal screen");
    workbench.SelectTerminalTab(0);
    Check(workbench.Terminal().ScreenText().find(L"tabzero-") != std::wstring::npos,
          "switching back preserves terminal tab 0 session screen");

    const float stripY = workbench.TerminalRect().y - bar.h * .5f + 2;
    const float stripX = workbench.TerminalRect().x + 12.f;
    workbench.Press({stripX, stripY}, false);
    workbench.Release({stripX, stripY});
    Check(workbench.ActiveTerminalTab() == 0, "mouse click terminal tab strip selects session");
    const auto* original = &workbench.Terminal();
    workbench.Press({stripX, stripY}, false);
    workbench.Move({stripX + 164, stripY});
    workbench.Release({stripX + 164, stripY});
    Check(workbench.ActiveTerminalTab() == 1 && &workbench.Terminal() == original &&
          workbench.Terminal().ScreenText().find(L"tabzero-") != std::wstring::npos,
          "reorder retains session and buffer");
    workbench.Press({stripX + 164, stripY}, false);
    workbench.Move({stripX, stripY});
    workbench.CancelPointer();
    Check(workbench.ActiveTerminalTab() == 1 && &workbench.Terminal() == original, "cancel terminal reorder");
    workbench.SelectTerminalTab(0);
    Check(workbench.Terminal().ScreenText().find(L"tabtwo-") != std::wstring::npos, "other session moved intact");
    workbench.Draw(renderer, renderer.ClientRect());
    Check(renderer.SavePng(L"workbench-two-tabs.png"), "save two tabs preview");
    Check(workbench.KeyDown('T', shortcut::Ctrl | shortcut::Shift) && workbench.TerminalTabCount() == 3,
          "Ctrl+Shift+T creates another terminal tab");
    workbench.CloseTerminalTab(2);
    Check(workbench.TerminalTabCount() == 2, "close terminal tab removes session");

    workbench.TogglePanel("panel.toolbox");
    workbench.TogglePanel("panel.toolbox");
    {
        std::ifstream file(layout);
        const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        Check(text.find("\"fileTabs\"") != std::string::npos, "layout persists folder tabs");
    }
    workbench.Draw(renderer, renderer.ClientRect());
    Check(renderer.SavePng(L"workbench-tabs.png"), "save tabs preview");

    workbench.SelectFileTab(1);
    auto beta = MakeTabListing(L"C:\\Beta", L"beta-two.txt");
    beta->watching = false;
    workbench.Show(beta);
    const int mods = shortcut::Ctrl | shortcut::Shift;
    Check(workbench.KeyDown('N', mods) && operations.size() == 1, "start operation on original tab");
    workbench.NewFileTab(beta->path);
    workbench.Show(beta);
    Check(workbench.KeyDown('N', mods) && operations.size() == 2 && operations[0].origin != operations[1].origin,
          "same path, separate operation owners");
    openedPaths.clear();
    operations[0].newName = L"新建文件夹";
    workbench.OperationFinished({std::move(operations[0]), {}});
    Check(openedPaths.empty() && workbench.OperationStatus() == L"正在创建文件夹…" && !workbench.KeyDown('N', mods),
          "background result cannot interrupt active enumeration or unlock another tab");
    workbench.CloseFileTab(2);
    Check(openedPaths == std::vector<std::wstring>{beta->path} && workbench.OperationStatus() == L"已创建文件夹",
          "reactivating the owner refreshes once and keeps its status");
    workbench.Show(beta);
    workbench.OperationFinished({std::move(operations[1]), L"操作已取消"});
    Check(workbench.OperationStatus() == L"已创建文件夹" && workbench.KeyDown('N', mods) && operations.size() == 3,
          "closed tab result ignored and original tab accepts the next operation");
    workbench.OperationFinished({std::move(operations[2]), L"操作已取消"});
    Check(workbench.OperationStatus() == L"操作已取消", "active cancellation reaches the owner");
    CheckTabStrips(workbench, renderer);
    std::filesystem::remove_all(layout.parent_path(), ignored);
    popups.CloseAll();
}

}


void TestTitleBar() {
    auto& popups = xgui::PopupHost::Instance();
    popups.CloseAll();
    popups.Tick(.5f);
    xgui::Renderer renderer;
    Check(renderer.InitOffscreen(1320, 800), "titlebar offscreen renderer");
    popups.Attach(&renderer, renderer.ClientRect());
    const auto layout = std::filesystem::temp_directory_path() / L"filedeck-titlebar-test" / L"layout.json";
    std::error_code ignored;
    std::filesystem::remove(layout, ignored);
    Workbench workbench([](std::wstring) {}, {}, {}, layout.wstring());
    auto listing = std::make_shared<Listing>();
    listing->path = L"C:\\Projects\\Anvil";
    listing->complete = listing->watching = true;
    listing->rows.push_back(std::make_shared<Entry>(L"alpha.txt", 10, false));
    workbench.Show(listing);
    auto drawFull = [&]() { workbench.Draw(renderer, renderer.ClientRect()); };
    drawFull();

    const xgui::Rect cap = workbench.CaptionRect();
    Check(cap.y == 0.f && std::abs(cap.h - 30.f) < .1f, "custom caption sits at top of window");
    const xgui::Rect minB = workbench.CaptionButtonRect(1);
    const xgui::Rect maxB = workbench.CaptionButtonRect(2);
    const xgui::Rect closeB = workbench.CaptionButtonRect(3);
    Check(minB.x > 0.f && std::abs(maxB.x - (minB.R())) < .5f && std::abs(closeB.x - maxB.R()) < .5f &&
          std::abs(closeB.R() - cap.R()) < .5f, "three caption buttons aligned on right");
    Check(workbench.FileTabBarRect().y >= 69.f, "file content shifts below caption and top bar");

    auto pixel = [&](int x, int y, uint8_t& r, uint8_t& g, uint8_t& b) {
        std::vector<uint8_t> px;
        int w = 0, h = 0;
        renderer.ReadPixels(&px, &w, &h);
        const size_t i = (static_cast<size_t>(y) * w + x) * 4;
        b = px[i]; g = px[i + 1]; r = px[i + 2];
    };
    workbench.SetCaptionHot(3);
    drawFull();
    Check(renderer.SavePng(L"titlebar-hover.png"), "save hover titlebar preview");
    uint8_t r = 0, g = 0, b = 0;
    pixel(static_cast<int>(closeB.x + 6), static_cast<int>(closeB.y + 5), r, g, b);
    Check(r > 170 && g < 90 && b < 90, "close caption button hover paints Fluent red");

    workbench.SetCaptionHot(2);
    drawFull();
    workbench.SetWindowMaximized(false);
    drawFull();
    std::vector<uint8_t> before, after;
    int w = 0, h = 0;
    renderer.ReadPixels(&before, &w, &h);
    workbench.SetWindowMaximized(true);
    drawFull();
    renderer.ReadPixels(&after, &w, &h);
    size_t diff = 0;
    for (int y = static_cast<int>(maxB.y); y < static_cast<int>(maxB.B()); ++y)
        for (int x = static_cast<int>(maxB.x); x < static_cast<int>(maxB.R()); ++x) {
            const size_t i = (static_cast<size_t>(y) * w + x) * 4;
            if (std::abs(int(before[i]) - int(after[i])) > 16) ++diff;
        }
    Check(diff > 10, "maximize and restore glyphs render differently");
    Check(renderer.SavePng(L"titlebar-caption.png"), "save titlebar preview");
    workbench.SetWindowMaximized(false);
    workbench.SetCaptionHot(0);
    std::filesystem::remove_all(layout.parent_path(), ignored);
    popups.CloseAll();
}

int main(int argc, char** argv) {
    if (argc != 2) return 1;
    if ((std::string_view(argv[1]) == "terminal-ui" || std::string_view(argv[1]) == "recycle-live") &&
        !IsolateTerminalClipboard()) {
        std::fprintf(stderr, "Cannot isolate test window station (Windows error %lu)\n", GetLastError());
        return 1;
    }
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 1;
    int result = 0;
    try {
        if (std::string_view(argv[1]) == "local") TestLocal();
        else if (std::string_view(argv[1]) == "operations") TestOperations();
        else if (std::string_view(argv[1]) == "recycle-live") TestRecycleLive();
        else if (std::string_view(argv[1]) == "shellmenu") TestShellMenu();
        else if (std::string_view(argv[1]) == "navigation") TestNavigation();
        else if (std::string_view(argv[1]) == "locations") TestLocations();
        else if (std::string_view(argv[1]) == "recycle") TestRecycleBin();
        else if (std::string_view(argv[1]) == "empty-recycle") TestEmptyRecycleBin();
        else if (std::string_view(argv[1]) == "editing") TestEditing();
        else if (std::string_view(argv[1]) == "context") TestContext();
        else if (std::string_view(argv[1]) == "checkboxes") TestCheckboxes();
        else if (std::string_view(argv[1]) == "marquee") TestMarquee();
        else if (std::string_view(argv[1]) == "filedrag") TestFileDrag();
        else if (std::string_view(argv[1]) == "panes") TestPanes();
        else if (std::string_view(argv[1]) == "settings") TestSettings();
        else if (std::string_view(argv[1]) == "offscreen") TestOffscreen();
        else if (std::string_view(argv[1]) == "views") TestViews();
        else if (std::string_view(argv[1]) == "workbench") TestWorkbench();
        else if (std::string_view(argv[1]) == "git") TestGitPanels();
        else if (std::string_view(argv[1]) == "sidebars") TestSidebars();
        else if (std::string_view(argv[1]) == "animations") TestAnimations();
        else if (std::string_view(argv[1]) == "icons") TestIcons();
        else if (std::string_view(argv[1]) == "terminal") TestTerminal();
        else if (std::string_view(argv[1]) == "remote") TestRemote();
        else if (std::string_view(argv[1]) == "github") TestGitHub();
        else if (std::string_view(argv[1]) == "github-live") TestGitHubLive();
        else if (std::string_view(argv[1]) == "composition") TestComposition();
        else if (std::string_view(argv[1]) == "dirty") TestDirty();
        else if (std::string_view(argv[1]) == "terminal-ui") TestTerminalUi();
        else if (std::string_view(argv[1]) == "tabs") TestTabs();
        else if (std::string_view(argv[1]) == "titlebar") TestTitleBar();
        else result = 1;
    } catch (const std::exception& ex) {
        std::fprintf(stderr, "%s\n", ex.what());
        result = 1;
    }
    CoUninitialize();
    return result;
}





