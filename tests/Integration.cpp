#include "main/Diagnostics.h"
#include "main/FileOperations.h"
#include "main/LocalDirectory.h"
#include "main/ShellMenu.h"
#include "ui/FileView.h"

#include <xgcore/xgcore.h>
#include <xgui/Materials/Mica/Mica.h>
#include <xgui/Popup.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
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
    Check(xgfs::Remove(upper), "remove");
    waitFor([](const Listing& list) { return list.rows.size() == 1; });
    provider.Open(source);
    waitFor([](const Listing& list) { return list.error != 0; });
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
    auto run = [&](FileOperationKind kind, std::wstring name = {}, std::wstring target = {}) {
        queue.Enqueue({kind, dir, std::move(name), std::move(target)});
        std::unique_lock lock(mutex);
        Check(ready.wait_for(lock, 5s, [&] { return worker != std::thread::id{}; }), "operation timeout");
        Check(worker != std::this_thread::get_id(), "operation must run in background");
        worker = {};
        auto results = queue.Take();
        Check(results.size() == 1 && results.front().request.kind == kind && queue.Take().empty(), "take once");
        return std::move(results.front());
    };
    using enum FileOperationKind;
    Check(xgfs::WriteFile(xgfs::Join(dir, L"新建文件夹"), "existing"), "occupy folder name");
    auto folder = run(NewFolder);
    Check(folder.error.empty() && folder.request.newName == L"新建文件夹 (2)" &&
          xgfs::IsDir(xgfs::Join(dir, folder.request.newName)), "avoid existing file");
    auto second = run(NewFolder);
    Check(second.error.empty() && second.request.newName == L"新建文件夹 (3)", "avoid existing folder");
    Check(run(Rename, folder.request.newName, L"项目").error.empty() &&
          xgfs::IsDir(xgfs::Join(dir, L"项目")), "shell rename directory");
    const auto source = xgfs::Join(dir, L"source.txt");
    Check(xgfs::WriteFile(source, "content"), "create rename source");
    Check(!run(Rename, L"source.txt", L"..\\escape.txt").error.empty(), "reject path as name");
    Check(!run(Rename, L"source.txt", L"新建文件夹").error.empty(), "reject collision");
    std::string data;
    Check(xgfs::ReadFile(xgfs::Join(dir, L"新建文件夹"), data) && data == "existing", "preserve collision");
    Check(run(Rename, L"source.txt", L"笔记.txt").error.empty() && !xgfs::Exists(source) &&
          xgfs::ReadFile(xgfs::Join(dir, L"笔记.txt"), data) && data == "content", "shell rename file");
    Check(run(Rename, L"笔记.txt", L"笔记.TXT").error.empty(), "case-only rename");
    WIN32_FIND_DATAW file{};
    const auto find = FindFirstFileW(xgfs::Join(dir, L"笔记.TXT").c_str(), &file);
    Check(find != INVALID_HANDLE_VALUE, "renamed file exists");
    FindClose(find);
    Check(std::wstring_view(file.cFileName) == L"笔记.TXT", "case changed on disk");
    Check(!run(Recycle, L"..").error.empty() && !run(Recycle, L"missing.txt").error.empty(), "reject invalid recycle");
    Check(!run(Rename, L"missing.txt", L"new.txt").error.empty(), "missing source");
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
    constexpr UINT ready = WM_APP + 42, finished = WM_APP + 43;
    ShellMenu menus(hwnd, ready, finished);
    auto wait = [&] {
        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            if (msg.hwnd == hwnd && (msg.message == ready || msg.message == finished)) return msg.message;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        return UINT{0};
    };
    auto inspect = [&](std::wstring name, bool folder, bool extended) {
        const auto start = std::chrono::steady_clock::now();
        Check(menus.Begin({dir, name, folder}, extended), "request shell menu");
        Check(wait() == ready, "shell menu unavailable");
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start);
        const auto menu = menus.Ready();
        Check(menu && GetMenuItemCount(menu) > 0, "populated native menu");
        Check(!menus.Begin({dir, {}, false}, false), "one active menu");
        Check(menus.Forward(WM_INITMENUPOPUP, reinterpret_cast<WPARAM>(menu), 0).has_value(), "shell messages");
        std::printf("%s (%lld ms):", name.empty() ? "background" : folder ? "folder" : "file", elapsed.count());
        int newFolders = 0;
        UINT create = 0;
        for (int i = 0; i < GetMenuItemCount(menu); ++i) {
            wchar_t label[512]{};
            if (!GetMenuStringW(menu, i, label, 512, MF_BYPOSITION)) continue;
            if (std::wstring_view(label).starts_with(L"新建文件夹")) ++newFolders;
            if (std::wstring_view(label) == L"新建文件夹") create = GetMenuItemID(menu, i);
            char utf8[2048]{};
            WideCharToMultiByte(CP_UTF8, 0, label, -1, utf8, sizeof(utf8), nullptr, nullptr);
            const auto sub = GetSubMenu(menu, i);
            if (sub && std::wstring_view(label) == L"7-Zip") {
                menus.Forward(WM_INITMENUPOPUP, reinterpret_cast<WPARAM>(sub), MAKELPARAM(i, 0));
                Check(GetMenuItemCount(sub) > 0, "7-Zip submenu");
                menus.Forward(WM_UNINITMENUPOPUP, reinterpret_cast<WPARAM>(sub), 0);
            }
            std::printf(" %s%s |", utf8, sub ? " >" : "");
        }
        std::printf("\n");
        if (name.empty()) {
            Check(newFolders == 1 && create > 0x6fff && create < 0x8000, "one new folder entry");
            menus.Choose(create, {}, false, false);
            Check(wait() == finished && menus.Finish() == MenuResult::NewFolder, "return to FileDeck command");
        } else {
            menus.Choose(0, {}, false, false);
            Check(wait() == finished && menus.Finish() == MenuResult::Cancel, "cancel native menu");
        }
    };
    inspect(L"示例 文件.txt", false, false);
    inspect(L"项目", true, false);
    inspect({}, false, false);
    inspect(L"项目", true, true);
    Check(menus.Begin({dir, L"missing.txt", false}, false) && wait() == finished &&
          menus.Finish() == MenuResult::Fallback, "missing item falls back");
    Check(!IsWindowVisible(hwnd) && xgfs::Exists(xgfs::Join(dir, L"示例 文件.txt")), "non-interactive menu test");
}

void CheckTheme(xgui::Renderer& renderer, bool dark) {
    std::vector<uint8_t> pixels;
    int w = 0, h = 0;
    Check(renderer.ReadPixels(&pixels, &w, &h) && w > 0 && h > 0, "read frame");
    Check(pixels[3] == 255 && (dark ? pixels[0] < 80 : pixels[0] > 200), "theme color");
}

void TestNavigation() {
    xgui::Renderer renderer;
    Check(renderer.InitOffscreen(840, 520), "navigation renderer");
    std::wstring opened;
    FileView view([&](std::wstring path) { opened = std::move(path); });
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
    click(186);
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
    Check(!view.KeyDown(VK_F2) && !view.KeyDown(VK_DELETE), "no selection");
    view.Press({80, 125}, true);
    view.Release({80, 125});
    Check(requests.size() == 1 && requests[0].kind == Open && requests[0].directory == path &&
          requests[0].name == L"notes.txt" && opened.empty(), "double click file");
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
    Check(requests.size() == 1 && requests[0].kind == Rename && requests[0].name == L"notes.txt" &&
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
          requests[0].name == L"other.txt", "confirm exact item");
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
    ShellTarget target;
    view.SetShellMenu([&](ShellTarget t) { target = std::move(t); return true; });
    Check(view.ContextMenu(xgui::Point{80, 160}) && view.ShellAnchor() && target.directory == path &&
          target.name == L"notes.txt" && !target.folder, "request system file menu");
    Check(view.KeyDown(VK_ESCAPE) && !view.ShellAnchor(), "cancel while loading");
    view.ShellMenuFinished(MenuResult::Fallback);
    Check(popups.Empty() && view.ContextMenu(), "no stale fallback");
    view.ShellMenuReady();
    view.ShellMenuFinished(MenuResult::Rename);
    Check(view.FocusedInput() && view.FocusedInput()->Text() == L"notes.txt", "native rename uses inline editor");
    view.KeyDown(VK_ESCAPE);
    Check(view.ContextMenu() && target.name == L"notes.txt", "native keyboard menu");
    view.ShellMenuFinished(MenuResult::Recycle);
    Check(popups.ModalBlocking() && requests.empty(), "native delete retains confirmation");
    popups.Key(VK_ESCAPE);
    popups.Tick(.25f);
    Check(view.ContextMenu(xgui::Point{80, 125}) && target.name == L"assets" && target.folder, "native folder");
    view.KeyDown(VK_DOWN);
    view.ShellMenuFinished(MenuResult::Recycle);
    Check(!popups.ModalBlocking() && requests.empty(), "stale command ignored");
    Check(view.ContextMenu(xgui::Point{80, 280}) && target.name.empty() && target.directory == path, "native background");
    view.ShellMenuFinished(MenuResult::Fallback);
    Check(popups.Count() && popups.Key(VK_ESCAPE), "local menu on shell failure");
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
    std::printf("100000 items, %d live rows, Fluent=%d, MDL2=%d\n", view.LiveRows(),
                renderer.HasFontFamily(L"Segoe Fluent Icons"), renderer.HasFontFamily(L"Segoe MDL2 Assets"));

    auto empty = std::make_shared<Listing>();
    empty->path = L"C:\\";
    empty->complete = true;
    view.Show(empty);
    view.Draw(renderer, renderer.ClientRect());
    Check(!view.KeyDown(VK_BACK) && !view.KeyDown(VK_RETURN), "root and empty selection");

    renderer.SetBackdrop(renderer.AddMaterial(xgui::MicaSpec(false)));
    renderer.Draw({}, renderer.ClientRect());
    CheckTheme(renderer, false);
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

int main(int argc, char** argv) {
    if (argc != 2 || FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 1;
    int result = 0;
    try {
        if (std::string_view(argv[1]) == "local") TestLocal();
        else if (std::string_view(argv[1]) == "operations") TestOperations();
        else if (std::string_view(argv[1]) == "shellmenu") TestShellMenu();
        else if (std::string_view(argv[1]) == "navigation") TestNavigation();
        else if (std::string_view(argv[1]) == "editing") TestEditing();
        else if (std::string_view(argv[1]) == "offscreen") TestOffscreen();
        else if (std::string_view(argv[1]) == "composition") TestComposition();
        else result = 1;
    } catch (const std::exception& ex) {
        std::fprintf(stderr, "%s\n", ex.what());
        result = 1;
    }
    CoUninitialize();
    return result;
}
