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

#include "main/FileOperations.h"
#include "main/ShellMenu.h"
#include "ui/FileView.h"

#include <xgfs/xgfs.h>
#include <xgui/Popup.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <semaphore>
#include <stdexcept>

namespace {

using namespace filedeck;
using enum FileOperationKind;
namespace fs = std::filesystem;

void Check(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

void TestClipboard() {
    // 进程在 COM 初始化前切换到独立窗口站，隔离失败时禁止访问剪贴板。
    const auto name = L"FileDeckTransfer-" + std::to_wstring(GetCurrentProcessId());
    const auto station = CreateWindowStationW(name.c_str(), CWF_CREATE_ONLY, GENERIC_ALL, nullptr);
    Check(station && SetProcessWindowStation(station), "isolated window station");
    const auto desktop = CreateDesktopW(L"Test", nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    USEROBJECTFLAGS flags{};
    Check(desktop && SetThreadDesktop(desktop) &&
          GetUserObjectInformationW(GetProcessWindowStation(), UOI_FLAGS, &flags, sizeof(flags), nullptr) &&
          !(flags.dwFlags & WSF_VISIBLE), "noninteractive desktop");
    const std::vector<std::wstring> paths{L"C:\\资料\\文档.txt", L"D:\\file.txt"};
    for (const bool cut : {true, false}) {
        ClipboardFiles files;
        Check(SetClipboardFiles(paths, cut) && HasClipboardFiles() && ReadClipboardFiles(files) &&
              files.paths == paths && files.move == cut, "clipboard paths and preferred drop effect");
    }
}

void TestShell() {
    std::wstring root;
    Check(xgfs::CreateTempDir(L".", root), "temporary directory");
    struct Cleanup {
        std::wstring path;
        ~Cleanup() { xgfs::Remove(path, true); }
    } cleanup{root};
    const auto src = xgfs::Join(root, L"来源"), dst = xgfs::Join(root, L"目标");
    const auto file = xgfs::Join(src, L"记录.txt"), existing = xgfs::Join(dst, L"记录.txt");
    Check(xgfs::EnsureDir(src) && xgfs::EnsureDir(dst) &&
          xgfs::WriteFile(file, "new") && xgfs::WriteFile(existing, "old"), "prepare collision");
    std::binary_semaphore ready{0};
    FileOperationQueue queue([&] { ready.release(); });
    auto run = [&](FileOperationKind kind, std::wstring directory, std::vector<std::wstring> paths) {
        queue.Enqueue({kind, std::move(directory), {}, {}, std::move(paths), 17});
        Check(ready.try_acquire_for(std::chrono::seconds(15)), "queue timed out");
        auto results = queue.Take();
        Check(results.size() == 1 && results.front().request.origin == 17, "one receipt with owner");
        return std::move(results.front());
    };
    const auto copies = [&](const std::wstring& dir) {
        size_t count = 0;
        for (const auto& entry : fs::directory_iterator(dir)) {
            std::string data;
            Check(entry.path().extension() == L".txt" && xgfs::ReadFile(entry.path().native(), data),
                  "preserve extension");
            if (data == "new") ++count;
        }
        return count;
    };
    const auto copy = run(Copy, dst, {file});
    std::string data;
    Check(copy.error.empty() && copy.completed == 1 && copies(dst) == 1 && xgfs::Exists(file) &&
          xgfs::ReadFile(existing, data) && data == "old", "unattended copy preserves existing file");
    Check(run(Copy, src, {file}).completed == 1 && copies(src) == 2, "paste into same directory creates copy");
    const auto noop = run(Move, src, {file});
    Check(noop.error.empty() && noop.skipped == 1 && !noop.completed && copies(src) == 2, "skip same-parent move");
    const auto move = run(Move, dst, {existing, xgfs::Join(src, L"missing.txt"), file});
    Check(!move.error.empty() && move.skipped == 1 && move.completed == 1 && !xgfs::Exists(file) &&
          move.moveSourceDirectories == std::vector<std::wstring>{src} && copies(dst) == 2 &&
          xgfs::ReadFile(existing, data) && data == "old", "later move cannot mask a missing or skipped source");
    Check(!run(Copy, dst, {root}).error.empty() && !run(Move, dst, {dst}).error.empty(),
          "reject recursive paste before Shell execution");

    const auto query = run(QueryUndo, dst, {});
    Check((query.error.empty() && !query.request.undoLabel.empty()) ||
          query.error == L"没有可撤销的系统文件操作", "query Windows undo without invoking it");
    const auto hwnd = CreateWindowW(L"STATIC", L"", WS_OVERLAPPEDWINDOW, 0, 0, 100, 100,
                                    nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    Check(hwnd && !IsWindowVisible(hwnd), "hidden owner");
    // 长度超过 Shell 命令缓冲区，保证测试不可能命中真实的会话撤销记录。
    std::wstring stale(1024, L'!');
    const auto hr = ShellUndo(hwnd, dst, true, stale);
    DestroyWindow(hwnd);
    Check(hr == S_FALSE || hr == HRESULT_FROM_WIN32(ERROR_RETRY), "reject stale undo confirmation");
}

float CheckConfirmation(xgui::Renderer& renderer) {
    auto* dialog = xgui::PopupHost::Instance().Top();
    Check(dialog && dialog->Modal(), "confirmation dialog visible");
    const auto card = dialog->Bounds();
    const auto& style = dialog->Style();
    const float padding = style.Number("dialog.padding", 24);
    const float buttonTop = card.B() - padding - style.Number("dialog.button.height", 32);
    const auto client = renderer.ClientRect();
    Check(card.x >= client.x && card.R() <= client.R() && card.y >= client.y && card.B() <= client.B(),
          "dialog fits client");
    xgui::DrawList draw;
    dialog->Paint(renderer, draw, style);
    float height = 0;
    for (const auto& cmd : draw.cmds) {
        if (cmd.op != xgui::Op::Text) continue;
        const auto text = renderer.TextBounds(cmd.a);
        Check(cmd.f[0] >= card.x + padding - 1 && cmd.f[0] + text.w <= card.R() - padding + 1,
              "confirmation text crosses card padding");
        if (text.h < 32) continue;
        Check(cmd.f[1] + text.h <= buttonTop - 16, "wrapped text overlaps confirmation buttons");
        height = text.h;
    }
    Check(height >= 60, "long confirmation needs at least three lines");
    return height;
}

void TestView() {
    xgui::Renderer renderer;
    Check(renderer.InitOffscreen(840, 520), "offscreen renderer");
    auto& popups = xgui::PopupHost::Instance();
    popups.Attach(&renderer, renderer.ClientRect());
    std::vector<FileOperationRequest> requests;
    std::vector<std::wstring> refreshed;
    FileView view([&](std::wstring p) { refreshed.push_back(std::move(p)); }, {},
                  [&](FileOperationRequest r) { requests.push_back(std::move(r)); });
    const std::wstring path = L"C:\\source";
    auto show = [&](std::wstring dir, bool complete, std::initializer_list<const wchar_t*> names) {
        auto list = std::make_shared<Listing>();
        list->path = std::move(dir);
        list->complete = complete;
        for (auto name : names) list->rows.push_back(std::make_shared<Entry>(name, 1, false));
        view.Show(list);
        view.Draw(renderer, renderer.ClientRect());
    };
    auto take = [&](FileOperationKind expected) {
        Check(requests.size() == 1 && requests.front().kind == expected, "one expected operation");
        auto r = std::move(requests.front());
        requests.clear();
        return r;
    };
    show(path, true, {L"a", L"b", L"c"});
    Check(view.Invoke("file.selectAll") && view.SelectedCount() == 3, "select transfer batch");
    view.TransferFiles(L"C:\\target", {path + L"\\a", path + L"\\b", path + L"\\c"}, true);
    Check(!view.ActionEnabled("file.undo"), "no undo while transfer pending");
    view.OperationFinished({take(Move), L"操作已取消", 1, 1});
    Check(view.OperationStatus() == L"已移动 1/3 项，已跳过 1 项，操作已取消" &&
          refreshed == std::vector<std::wstring>{path}, "partial status and refresh without watch");
    show(path, false, {L"new"});
    show(path, true, {L"new", L"c", L"b"});
    Check(view.SelectedCount() == 2, "partial refresh retains surviving selections");
    view.TransferFiles(L"C:\\target", {path + L"\\b", path + L"\\c"}, false);
    view.OperationFinished({take(Copy), L"没有操作权限", 1});
    Check(view.OperationStatus() == L"已复制 1/2 项，没有操作权限", "report partial failure");
    show(path, true, {L"b", L"c"});
    Check(view.KeyDown('F', shortcut::Ctrl) && !view.ActionEnabled("file.undo"), "input keeps Ctrl+Z");
    view.Blur();
    const auto query = [&] {
        Check(view.KeyDown('Z', shortcut::Ctrl) && !view.ActionEnabled("file.undo"), "query only once");
        auto r = take(QueryUndo);
        r.undoLabel = L"撤销 移动";
        return r;
    };
    view.OperationFinished({query(), {}});
    popups.Tick(.3f);
    view.Draw(renderer, renderer.ClientRect());
    Check(popups.ModalBlocking() && requests.empty() && renderer.SavePng(L"undo-confirm.png"), "confirm before undo");
    const float normalHeight = CheckConfirmation(renderer);
    for (int dpi : {96, 120, 144, 192}) {
        renderer.Resize(MulDiv(320, dpi, 96), MulDiv(460, dpi, 96), static_cast<float>(dpi));
        popups.Attach(&renderer, renderer.ClientRect());
        view.Draw(renderer, renderer.ClientRect());
        Check(CheckConfirmation(renderer) > normalHeight, "narrower dialog reflows its message");
        if (dpi == 144) Check(renderer.SavePng(L"undo-narrow-150.png"), "narrow undo preview");
    }
    renderer.Resize(840, 520, 96);
    popups.Attach(&renderer, renderer.ClientRect());
    view.Draw(renderer, renderer.ClientRect());
    Check(CheckConfirmation(renderer) == normalHeight, "wider dialog returns to original line count");
    Check(popups.Key(VK_ESCAPE) && requests.empty() && view.SelectedCount() == 2, "cancel keeps selection");
    popups.Tick(.3f);
    view.OperationFinished({query(), {}});
    Check(popups.Key(VK_RETURN), "confirm undo");
    auto undo = take(Undo);
    Check(undo.undoLabel == L"撤销 移动" && undo.directory == path, "bind confirmation to displayed command");
    popups.Tick(.3f);
    view.OperationFinished({undo, {}});
    Check(refreshed.size() == 3 && refreshed.back() == path, "refresh after undo request");
    show(path, true, {L"a", L"b", L"c"});
    view.OperationFinished({query(), {}}, false);
    Check(popups.Empty() && requests.empty(), "no confirmation over another pane or command palette");
    view.OperationFinished({query(), L"没有可撤销的系统文件操作"});
    Check(popups.Empty() && view.OperationStatus() == L"没有可撤销的系统文件操作", "empty undo stack");
    const auto late = query();
    view.Blur();
    view.OperationFinished({late, {}});
    Check(popups.Empty() && requests.empty(), "late reply must not take focus");
    const auto name = std::wstring(195, L'W') + L"文档.txt";
    show(path, true, {name.c_str()});
    Check(view.Invoke("file.selectAll") && view.Invoke("file.delete"), "confirm long filename");
    popups.Tick(.3f);
    view.Draw(renderer, renderer.ClientRect());
    Check(renderer.SavePng(L"recycle-long-name.png"), "long filename preview");
    CheckConfirmation(renderer);
    Check(popups.Key(VK_ESCAPE) && requests.empty(), "cancel recycle after reflow");
    popups.Tick(.3f);
    show(L"sftp://1/", true, {});
    Check(!view.ActionEnabled("file.undo"), "no Windows undo for remote folders");
    show(kComputerPath, true, {});
    Check(!view.ActionEnabled("file.undo"), "no Windows undo for virtual folders");
    popups.CloseAll();
    popups.Attach(nullptr, {});
}

}

int main(int argc, char** argv) {
    if (argc != 2) return 1;
    const std::string_view test(argv[1]);
    if (test != "clipboard" && FAILED(OleInitialize(nullptr))) return 1;
    int result = 0;
    try {
        if (test == "shell") TestShell();
        else if (test == "clipboard") TestClipboard();
        else if (test == "view") TestView();
        else result = 1;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        result = 1;
    }
    if (test != "clipboard") OleUninitialize();
    return result;
}
