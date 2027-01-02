// UI-level smoke test for the native Linux FileDeck build.
// Drives Workbench + real POSIX providers (LocalDirectory, FileOperationQueue,
// ShellMenu, ShellIcons) through the same wiring MainLinux uses, rendering
// with the offscreen Qt backend.
#include "main/FileDrag.h"
#include "main/FileOperations.h"
#include "main/LocalDirectory.h"
#include "main/ShellIcons.h"
#include "main/ShellMenu.h"
#include "linux/Platform.h"
#include "linux/Xgfs.h"
#include "ui/Workbench.h"

#include <xgui/Popup.h>
#include <xgui/Renderer.h>
#include <xgui/Platform.h>

#include <QApplication>
#include <QClipboard>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace std::chrono_literals;
using namespace filedeck;

static int failures = 0;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); ++failures; } } while (0)

static std::wstring W(const std::string& s) { return platform::FromUtf8(s); }
static std::string U(const std::wstring& s) { return platform::ToUtf8(s); }

static std::string ReadAll(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

static std::vector<std::string> ListDir(const std::string& path) {
    std::vector<std::string> names;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(path, ec))
        names.push_back(entry.path().filename().string());
    return names;
}

int main(int argc, char** argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);

    std::error_code tempEc;
    auto tempBase = std::filesystem::temp_directory_path(tempEc);
    if (tempEc) tempBase = "/tmp";
    std::string tmpl = (tempBase / "filedeck-ui-smoke-XXXXXX").string();
    char* made = ::mkdtemp(tmpl.data());
    if (!made) { std::fprintf(stderr, "mkdtemp failed\n"); return 1; }
    const std::string root = made;
    const std::string shots = root + "/shots";
    std::filesystem::create_directories(shots);
    const std::string configHome = root + "/config";
    const std::string dataHome = root + "/data";
    ::setenv("XDG_CONFIG_HOME", configHome.c_str(), 1);
    ::setenv("XDG_DATA_HOME", dataHome.c_str(), 1);
    const std::string work = root + "/work";
    std::filesystem::create_directories(work + "/alpha");
    std::filesystem::create_directories(work + "/beta");
    { std::ofstream(work + "/alpha/inner.txt") << "inner"; }
    { std::ofstream(work + "/notes.txt") << "hello"; }
    { std::ofstream(work + "/.secret") << "hidden"; }
    ::symlink("alpha", (work + "/zlink").c_str());
    const std::string configDir = configHome + "/XGStudio/FileDeck";
    std::filesystem::create_directories(configDir);
    const std::string layoutPath = configDir + "/layout.json";
    const std::string settingsPath = configDir + "/settings.json";
    { std::ofstream(layoutPath) << R"({"panels":{"panel.terminal":false}})"; }
    const std::wstring wroot = W(work);
    const std::wstring wlayout = W(layoutPath);
    const std::string trashFiles = dataHome + "/Trash/files";
    const std::string trashInfo = dataHome + "/Trash/info";

    {
        const auto wctx = platform::ConfigDir();
        CHECK(wctx == W(configDir));

        xgui::Renderer renderer;
        CHECK(renderer.InitOffscreen(1320, 800));
        auto& popups = xgui::PopupHost::Instance();
        popups.Attach(&renderer, renderer.ClientRect());
        popups.SetInvalidateHook([](xgui::Rect) {});
        xgui::Control::SetDirtyHook([](xgui::Control*) {});

        LocalDirectory left([&] {});
        LocalDirectory right([&] {});
        LocalDirectory drives([&] {});
        std::vector<FileOperationResult> results;
        std::mutex resultMutex;
        FileOperationQueue ops([&] {});
        ShellMenu menu([&] {});
        ShellIcons icons([&] {});
        std::vector<std::wstring> rightOpened;
        Workbench bench([&](std::wstring path) { left.Open(std::move(path)); }, {},
                        [&](FileOperationRequest request) { ops.Enqueue(std::move(request)); },
                        wlayout, &icons, [] {},
                        [](std::wstring, int, std::wstring, std::wstring) {}, [](uint32_t) {},
                        [](std::wstring, std::wstring) -> uint64_t { return 0; });
        bench.SetShellMenu([&](ShellRequest request) { menu.Post(std::move(request)); });
        bench.SetCloneHooks([] { return std::wstring(); }, [](CloneRequest) {}, [] {});
        const auto draw = [&] { bench.Draw(renderer, renderer.ClientRect()); };
        const auto drain = [&]() -> bool {
            bool progress = false;
            if (auto s = left.Take()) { bench.ShowPane(std::move(s), false); progress = true; }
            if (auto s = right.Take()) { bench.ShowPane(std::move(s), true); progress = true; }
            if (auto s = drives.Take()) { bench.SetDrives(std::move(s)); progress = true; }
            for (auto& update : menu.Take()) { bench.UpdateMenu(std::move(update)); progress = true; }
            for (auto& result : ops.Take()) {
                { std::lock_guard lock(resultMutex); results.push_back(result); }
                bench.OperationFinished(result);
                progress = true;
            }
            return progress;
        };
        const auto pump = [&](std::function<bool()> until, int timeoutMs = 8000) -> bool {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
            for (;;) {
                drain();
                bench.Tick(0.016f);
                popups.Tick(0.016f);
                draw();
                if (until && until()) return true;
                if (std::chrono::steady_clock::now() >= deadline) return until ? until() : true;
                std::this_thread::sleep_for(5ms);
            }
        };
        const auto rowPoint = [&](int index) {
            const auto pane = bench.PaneRect(false);
            return xgui::Point{pane.x + 90.f, pane.y + 96.f + 36.f * static_cast<float>(index)};
        };
        const auto clickRow = [&](int index, int mods = 0) {
            const auto p = rowPoint(index);
            bench.Move(p);
            bench.Press(p, false, mods);
            bench.Release(p);
            pump(nullptr, 25);
        };
        const auto rowIndex = [&](const std::wstring& name) -> int {
            for (int i = 0; i < bench.VisibleRows(); ++i)
                if (bench.VisibleRow(i)->name == name) return i;
            return -1;
        };
        const auto selectNamed = [&](const std::wstring& name, int mods = 0) -> bool {
            const int i = rowIndex(name);
            if (i < 0) return false;
            clickRow(i, mods);
            return true;
        };
        const auto lastResult = [&]() -> FileOperationResult {
            std::lock_guard lock(resultMutex);
            return results.empty() ? FileOperationResult{} : results.back();
        };
        const auto setAddress = [&](const std::wstring& text) {
            CHECK(bench.KeyDown('L', shortcut::Ctrl));
            CHECK(bench.FocusedInput() != nullptr);
            if (bench.FocusedInput()) bench.FocusedInput()->SetText(text);
            bench.KeyDown(VK_RETURN);
        };
        const auto typeText = [&](const std::wstring& text) {
            for (wchar_t ch : text) bench.Char(ch);
        };

        // ---- 1. Initial listing, sorting, hidden filtering, symlink ----
        bench.OpenFolders(wroot, [&](std::wstring path) { rightOpened.push_back(path); right.Open(std::move(path)); });
        CHECK(pump([&] { return bench.CurrentPath() == wroot && bench.VisibleRows() == 5; }));
        CHECK(bench.VisibleRow(0)->name == L"alpha" && bench.VisibleRow(0)->directory);
        CHECK(bench.VisibleRow(1)->name == L"beta" && bench.VisibleRow(1)->directory);
        CHECK(bench.VisibleRow(2)->name == L"zlink" && bench.VisibleRow(2)->directory &&
              (bench.VisibleRow(2)->attributes & FILE_ATTRIBUTE_REPARSE_POINT));
        CHECK(bench.VisibleRow(3)->name == L".secret" && !bench.VisibleRow(3)->directory &&
              (bench.VisibleRow(3)->attributes & FILE_ATTRIBUTE_HIDDEN));
        CHECK(bench.VisibleRow(4)->name == L"notes.txt" && !bench.VisibleRow(4)->directory && bench.VisibleRow(4)->size == 5);
        CHECK(bench.VisibleRow(4)->modified > 130000000000000000ull);
        renderer.SavePng(W(shots + "/main.png").c_str());
        CHECK(xgfs::Remove(wroot + L"/.secret", false));
        CHECK(pump([&] { return bench.VisibleRows() == 4; }));

        // ---- 2. Open folder / up / computer root / history ----
        clickRow(0);
        CHECK(bench.SelectedCount() == 1);
        CHECK(bench.KeyDown(VK_RETURN));
        CHECK(pump([&] { return bench.CurrentPath() == wroot + L"/alpha" && bench.VisibleRows() == 1 && bench.VisibleRow(0)->name == L"inner.txt"; }));
        CHECK(bench.KeyDown(VK_BACK));
        CHECK(pump([&] { return bench.CurrentPath() == wroot && bench.VisibleRows() == 4; }));
        // Up from "/" reaches 此电脑 through the root breadcrumb.
        setAddress(L"/");
        CHECK(pump([&] { return bench.CurrentPath() == L"/" && bench.VisibleRows() >= 1; }));
        CHECK(bench.KeyDown(VK_BACK));
        CHECK(pump([&] { return bench.CurrentPath() == kComputerPath && bench.VisibleRows() >= 1; }));
        bool foundRootRow = false;
        for (int i = 0; i < bench.VisibleRows(); ++i)
            if (bench.VisibleRow(i)->name == L"/") foundRootRow = true;
        CHECK(foundRootRow);
        CHECK(bench.KeyDown(VK_LEFT, shortcut::Alt));
        CHECK(pump([&] { return bench.CurrentPath() == L"/" && bench.VisibleRows() >= 1; }));
        CHECK(bench.KeyDown(VK_LEFT, shortcut::Alt));
        CHECK(pump([&] { return bench.CurrentPath() == wroot && bench.VisibleRows() == 4; }));
        // Symlink directory navigates like a directory.
        CHECK(selectNamed(L"zlink"));
        CHECK(bench.SelectedCount() == 1);
        CHECK(bench.KeyDown(VK_RETURN));
        CHECK(pump([&] { return bench.CurrentPath() == wroot + L"/zlink" && bench.VisibleRows() == 1 && bench.VisibleRow(0)->name == L"inner.txt"; }));
        CHECK(bench.KeyDown(VK_LEFT, shortcut::Alt));
        CHECK(pump([&] { return bench.CurrentPath() == wroot && bench.VisibleRows() == 4; }));

        // ---- 3. Address bar: absolute, ~, relative ----
        CHECK(selectNamed(L"beta"));
        CHECK(bench.KeyDown(VK_RETURN));
        CHECK(pump([&] { return bench.CurrentPath() == wroot + L"/beta" && bench.VisibleRows() == 0; }));
        setAddress(L"~");
        CHECK(pump([&] { return bench.CurrentPath() == platform::HomeDir(); }));
        setAddress(wroot);
        CHECK(pump([&] { return bench.CurrentPath() == wroot && bench.VisibleRows() == 4; }));
        setAddress(L"alpha/../beta");
        CHECK(pump([&] { return bench.CurrentPath() == wroot + L"/beta" && bench.VisibleRows() == 0; }));
        setAddress(L"..");
        CHECK(pump([&] { return bench.CurrentPath() == wroot && bench.VisibleRows() == 4 && !bench.FocusedInput(); }));
        // Missing paths surface as an in-place read error and history still works.
        setAddress(wroot + L"/does-not-exist");
        CHECK(pump([&] { return bench.CurrentPath() == wroot + L"/does-not-exist" && bench.VisibleRows() == 0; }));
        CHECK(bench.KeyDown(VK_LEFT, shortcut::Alt));
        CHECK(pump([&] { return bench.CurrentPath() == wroot && bench.VisibleRows() == 4; }));

        // ---- 4. New folder (shortcut) + follow-up inline rename ----
        CHECK(bench.KeyDown('N', shortcut::Ctrl | shortcut::Shift));
        CHECK(pump([&] {
            return bench.FocusedInput() != nullptr && bench.FocusedInput()->Text() == L"新建文件夹" &&
                   bench.FocusedInput()->HasSelection();
        }));
        CHECK(xgfs::IsDir(wroot + L"/新建文件夹"));
        typeText(L"docs");
        CHECK(bench.FocusedInput() && bench.FocusedInput()->Text() == L"docs");
        CHECK(bench.KeyDown(VK_RETURN));
        CHECK(pump([&] {
            return !bench.FocusedInput() && xgfs::IsDir(wroot + L"/docs") && !xgfs::Exists(wroot + L"/新建文件夹") &&
                   bench.OperationStatus() == L"已重命名" && bench.VisibleRows() == 5;
        }));
        CHECK(lastResult().request.kind == FileOperationKind::Rename && lastResult().error.empty());

        // ---- 5. Rename existing file, keep extension; conflict rejected ----
        CHECK(selectNamed(L"notes.txt"));
        CHECK(bench.KeyDown(VK_F2));
        CHECK(pump([&] { return bench.FocusedInput() != nullptr && bench.FocusedInput()->HasSelection(); }, 1000));
        CHECK(bench.FocusedInput() && bench.FocusedInput()->Text() == L"notes.txt");
        typeText(L"renamed");
        CHECK(bench.FocusedInput() && bench.FocusedInput()->Text() == L"renamed.txt");
        CHECK(bench.KeyDown(VK_RETURN));
        CHECK(pump([&] {
            return !bench.FocusedInput() && xgfs::Exists(wroot + L"/renamed.txt") && !xgfs::Exists(wroot + L"/notes.txt") &&
                   bench.VisibleRows() == 5 && bench.OperationStatus() == L"已重命名";
        }));
        { std::ofstream(work + "/other.txt") << "other"; }
        CHECK(pump([&] { return bench.VisibleRows() == 6; }));
        CHECK(selectNamed(L"renamed.txt"));
        CHECK(bench.KeyDown(VK_F2));
        CHECK(pump([&] { return bench.FocusedInput() != nullptr; }, 1000));
        if (bench.FocusedInput()) bench.FocusedInput()->SetText(L"other.txt");
        CHECK(bench.KeyDown(VK_RETURN));
        CHECK(pump([&] { return bench.OperationStatus() == L"已存在同名项目"; }));
        CHECK(!bench.FocusedInput() && xgfs::Exists(wroot + L"/renamed.txt") && xgfs::Exists(wroot + L"/other.txt"));
        CHECK(lastResult().request.kind == FileOperationKind::Rename && !lastResult().error.empty());

        // ---- 6. Copy / paste, unique name, cut / paste move ----
        CHECK(selectNamed(L"renamed.txt"));
        CHECK(bench.KeyDown('C', shortcut::Ctrl));
        CHECK(bench.OperationStatus() == L"已复制 1 个项目");
        {
            ClipboardFiles files;
            CHECK(ReadClipboardFiles(files) && !files.move && files.paths == std::vector<std::wstring>{wroot + L"/renamed.txt"});
        }
        CHECK(selectNamed(L"beta"));
        CHECK(bench.KeyDown(VK_RETURN));
        CHECK(pump([&] { return bench.CurrentPath() == wroot + L"/beta" && bench.VisibleRows() == 0; }));
        CHECK(bench.KeyDown('V', shortcut::Ctrl));
        CHECK(pump([&] {
            return bench.VisibleRows() == 1 && bench.VisibleRow(0)->name == L"renamed.txt" &&
                   xgfs::Exists(wroot + L"/beta/renamed.txt") && bench.OperationStatus() == L"已复制";
        }));
        CHECK(lastResult().request.kind == FileOperationKind::Copy && lastResult().error.empty() && lastResult().completed == 1);
        CHECK(bench.KeyDown('V', shortcut::Ctrl));
        CHECK(pump([&] { return xgfs::Exists(wroot + L"/beta/renamed (2).txt") && bench.VisibleRows() == 2; }));
        CHECK(selectNamed(L"renamed (2).txt"));
        CHECK(bench.KeyDown('X', shortcut::Ctrl));
        CHECK(bench.OperationStatus() == L"已剪切 1 个项目");
        {
            ClipboardFiles files;
            CHECK(ReadClipboardFiles(files) && files.move && files.paths.size() == 1);
        }
        setAddress(wroot);
        CHECK(pump([&] { return bench.CurrentPath() == wroot && bench.VisibleRows() == 6; }));
        CHECK(bench.KeyDown('V', shortcut::Ctrl));
        CHECK(pump([&] {
            return xgfs::Exists(wroot + L"/renamed (2).txt") && !xgfs::Exists(wroot + L"/beta/renamed (2).txt") &&
                   bench.VisibleRows() == 7 && bench.OperationStatus() == L"已移动";
        }));
        CHECK(lastResult().request.kind == FileOperationKind::Move && lastResult().error.empty());

        // ---- 7. Recycle -> trash metadata -> restore -> purge -> empty ----
        CHECK(selectNamed(L"renamed (2).txt"));
        CHECK(bench.KeyDown(VK_DELETE));
        CHECK(popups.ModalBlocking());
        draw();
        CHECK(popups.Key(VK_RETURN));
        CHECK(pump([&] {
            return !xgfs::Exists(wroot + L"/renamed (2).txt") && bench.VisibleRows() == 6 &&
                   bench.OperationStatus() == L"已移到回收站";
        }));
        CHECK(lastResult().request.kind == FileOperationKind::Recycle && lastResult().error.empty() && lastResult().completed == 1);
        {
            const auto files = ListDir(trashFiles);
            CHECK(files == std::vector<std::string>{"renamed (2).txt"});
            const std::string info = ReadAll(trashInfo + "/renamed (2).txt.trashinfo");
            CHECK(info.find("[Trash Info]") == 0);
            CHECK(info.find("Path=" + work + "/renamed%20%282%29.txt") != std::string::npos);
            CHECK(info.find("DeletionDate=") != std::string::npos);
        }
        setAddress(L"回收站");
        CHECK(pump([&] {
            return bench.CurrentPath() == kRecycleBinPath && bench.VisibleRows() == 1 &&
                   bench.VisibleRow(0)->name == L"renamed (2).txt" && bench.VisibleRow(0)->modified > 130000000000000000ull;
        }));
        CHECK(selectNamed(L"renamed (2).txt"));
        CHECK(bench.SelectedCount() == 1);
        CHECK(bench.KeyDown(VK_RETURN));
        CHECK(popups.ModalBlocking());
        draw();
        CHECK(popups.Key(VK_RETURN));
        CHECK(pump([&] {
            return xgfs::Exists(wroot + L"/renamed (2).txt") && bench.VisibleRows() == 0 &&
                   bench.OperationStatus().starts_with(L"已还原 1 个项目");
        }));
        CHECK(lastResult().request.kind == FileOperationKind::Restore && lastResult().error.empty() && lastResult().completed == 1);
        CHECK(ListDir(trashFiles).empty());
        CHECK(bench.KeyDown(VK_LEFT, shortcut::Alt));
        CHECK(pump([&] { return bench.CurrentPath() == wroot && bench.VisibleRows() == 7; }));
        // recycle again and purge completely
        CHECK(selectNamed(L"renamed (2).txt"));
        CHECK(bench.KeyDown(VK_DELETE));
        draw();
        CHECK(popups.Key(VK_RETURN));
        CHECK(pump([&] { return !xgfs::Exists(wroot + L"/renamed (2).txt") && bench.VisibleRows() == 6; }));
        setAddress(L"回收站");
        CHECK(pump([&] { return bench.CurrentPath() == kRecycleBinPath && bench.VisibleRows() == 1 && bench.VisibleRow(0)->name == L"renamed (2).txt"; }));
        CHECK(selectNamed(L"renamed (2).txt"));
        CHECK(bench.KeyDown(VK_DELETE));
        CHECK(popups.ModalBlocking());
        draw();
        CHECK(popups.Key(VK_RETURN));
        CHECK(pump([&] {
            return bench.VisibleRows() == 0 && ListDir(trashFiles).empty() &&
                   bench.OperationStatus().starts_with(L"已彻底删除 1 个项目");
        }));
        CHECK(lastResult().request.kind == FileOperationKind::Purge && lastResult().error.empty() && lastResult().completed == 1);
        CHECK(bench.KeyDown(VK_LEFT, shortcut::Alt));
        CHECK(pump([&] { return bench.CurrentPath() == wroot && bench.VisibleRows() == 6; }));
        // recycle two files, then empty the bin from the command palette
        CHECK(selectNamed(L"other.txt"));
        CHECK(bench.KeyDown(VK_DELETE));
        draw();
        CHECK(popups.Key(VK_RETURN));
        CHECK(pump([&] { return !xgfs::Exists(wroot + L"/other.txt") && bench.VisibleRows() == 5; }));
        CHECK(selectNamed(L"renamed.txt"));
        CHECK(bench.KeyDown(VK_DELETE));
        draw();
        CHECK(popups.Key(VK_RETURN));
        CHECK(pump([&] { return !xgfs::Exists(wroot + L"/renamed.txt") && bench.VisibleRows() == 4; }));
        setAddress(L"回收站");
        CHECK(pump([&] { return bench.CurrentPath() == kRecycleBinPath && bench.VisibleRows() == 2; }));
        CHECK(bench.VisibleRow(0)->name == L"other.txt" && bench.VisibleRow(1)->name == L"renamed.txt");
        bench.OpenPalette();
        typeText(L"清空回收站");
        CHECK(bench.KeyDown(VK_RETURN));
        CHECK(popups.ModalBlocking());
        draw();
        CHECK(popups.Key(VK_RETURN));
        CHECK(pump([&] {
            return bench.CurrentPath() == kRecycleBinPath && bench.VisibleRows() == 0 && ListDir(trashFiles).empty() &&
                   bench.OperationStatus().starts_with(L"已清空回收站，删除 2 个项目");
        }, 10000));
        CHECK(lastResult().request.kind == FileOperationKind::Purge && lastResult().request.emptyRecycleBin &&
              lastResult().error.empty() && lastResult().completed == 2);
        CHECK(bench.KeyDown(VK_LEFT, shortcut::Alt));
        CHECK(pump([&] { return bench.CurrentPath() == wroot && bench.VisibleRows() == 4; }));

        // ---- 8. Context menu + shell-menu integration (copy path) ----
        pump(nullptr, 200);
        const int docsIndex = rowIndex(L"docs");
        CHECK(docsIndex == 2);
        CHECK(bench.ContextMenu(rowPoint(docsIndex)));
        CHECK(pump([&] { return popups.Count() > 0; }, 500));
        pump(nullptr, 150);  // let the shell menu items populate
        const std::wstring beforeClipboard = xgui::ClipboardText();
        (void)beforeClipboard;
        CHECK(popups.Key(VK_END));
        CHECK(popups.Key(VK_RETURN));
        CHECK(pump([&] { return xgui::ClipboardText() == wroot + L"/docs"; }));
        CHECK(bench.SelectedCount() == 1);
        // local context menu on a file-less area
        pump(nullptr, 200);

        // ---- 9. File tabs, split panes, layout persistence ----
        CHECK(bench.KeyDown('T', shortcut::Ctrl));
        CHECK(bench.FileTabCount() == 2);
        CHECK(pump([&] { return bench.CurrentPath() == wroot && bench.VisibleRows() == 4; }));
        setAddress(wroot + L"/beta");
        CHECK(pump([&] { return bench.CurrentPath() == wroot + L"/beta" && bench.VisibleRows() == 1 && bench.VisibleRow(0)->name == L"renamed.txt"; }));
        bench.SelectFileTab(0);
        CHECK(pump([&] { return bench.CurrentPath() == wroot && bench.VisibleRows() == 4; }));
        bench.SelectFileTab(1);
        CHECK(pump([&] { return bench.CurrentPath() == wroot + L"/beta"; }));
        bench.CloseFileTab(1);
        CHECK(pump([&] { return bench.FileTabCount() == 1 && bench.CurrentPath() == wroot && bench.VisibleRows() == 4; }));
        CHECK(bench.KeyDown('D', shortcut::Ctrl | shortcut::Shift));
        CHECK(bench.Split());
        CHECK(pump([&] { return !rightOpened.empty() && rightOpened.back() == wroot; }));
        CHECK(bench.KeyDown(VK_F6));
        CHECK(bench.RightFocused());
        CHECK(pump([&] { return bench.CurrentPath() == wroot && bench.VisibleRows() == 4; }));
        setAddress(wroot + L"/alpha");
        CHECK(pump([&] { return bench.CurrentPath() == wroot + L"/alpha" && bench.VisibleRows() == 1; }));
        renderer.SavePng(W(shots + "/split.png").c_str());
        CHECK(bench.KeyDown(VK_F6));
        CHECK(!bench.RightFocused());
        CHECK(pump([&] { return bench.CurrentPath() == wroot && bench.VisibleRows() == 4; }));
        bench.TogglePanel("panel.toolbox");
        CHECK(!bench.PanelVisible("panel.toolbox"));
        bench.SaveLayout();
        {
            const std::string layout = ReadAll(layoutPath);
            CHECK(layout.find("\"panel.toolbox\": false") != std::string::npos);
            CHECK(layout.find("\"splitRatio\"") != std::string::npos);
        }
        {
            std::vector<std::wstring> rleft, rright;
            Workbench restored([&](std::wstring p) { rleft.push_back(std::move(p)); }, {}, {}, wlayout);
            restored.OpenFolders({}, [&](std::wstring p) { rright.push_back(std::move(p)); });
            restored.Draw(renderer, renderer.ClientRect());
            CHECK(!restored.PanelVisible("panel.toolbox"));
            CHECK(restored.Split() && !restored.RightFocused() && restored.FileTabCount() == 2);
            CHECK(!rleft.empty() && rleft.back() == wroot);
            CHECK(!rright.empty() && rright.back() == wroot + L"/alpha");
        }
        bench.TogglePanel("panel.toolbox");

        // ---- 10. Settings + theme persistence ----
        bench.OpenSettings();
        pump(nullptr, 120);
        CHECK(bench.SettingsOpen());
        renderer.SavePng(W(shots + "/settings.png").c_str());
        bench.SetThemePreference(Workbench::ThemePreference::Dark);
        CHECK(bench.Theme() == Workbench::ThemePreference::Dark && bench.Dark());
        CHECK(ReadAll(settingsPath).find("\"theme\": \"dark\"") != std::string::npos);
        {
            Workbench check([&](std::wstring) {}, {}, {}, wlayout);
            CHECK(check.Theme() == Workbench::ThemePreference::Dark && check.Dark());
        }
        bench.OpenSettings(Workbench::SettingsPage::About);
        pump(nullptr, 150);
        renderer.SavePng(W(shots + "/about-dark.png").c_str());
        CHECK(bench.KeyDown(VK_ESCAPE) && !bench.SettingsOpen());
        bench.SetThemePreference(Workbench::ThemePreference::Light);
        CHECK(!bench.Dark());
        pump(nullptr, 120);
        renderer.SavePng(W(shots + "/light.png").c_str());
        bench.SetThemePreference(Workbench::ThemePreference::System);

        // ---- 11. Terminal panel: PTY shell + vterm rendering + input ----
        bench.TogglePanel("panel.terminal");
        CHECK(bench.PanelVisible("panel.terminal"));
        CHECK(pump([&] { return bench.Terminal().Started(); }, 10000));
        CHECK(pump([&] { return bench.Terminal().Running() && !bench.Terminal().ScreenText().empty(); }, 10000));
        const auto tr = bench.TerminalRect();
        CHECK(tr.w > 100.f && tr.h > 60.f);
        bench.Press({tr.x + tr.w * .5f, tr.y + tr.h * .5f}, false);
        bench.Release({tr.x + tr.w * .5f, tr.y + tr.h * .5f});
        CHECK(pump([&] { return bench.TerminalFocused(); }, 1000));
        typeText(L"echo fd-ok-$((40+2))");
        bench.Char(L'\r');
        CHECK(pump([&] { return bench.Terminal().ScreenText().find(L"fd-ok-42") != std::wstring::npos; }, 10000));
        renderer.SavePng(W(shots + "/terminal.png").c_str());
        bench.NewTerminalTab();
        CHECK(bench.TerminalTabCount() == 2 && bench.ActiveTerminalTab() == 1);
        CHECK(pump([&] { return bench.Terminal().Started(); }, 10000));
        bench.CloseTerminalTab(1);
        CHECK(bench.TerminalTabCount() == 1);

        // ---- 12. Drop targeting: row directory, preview state, copy through DropFiles ----
        pump(nullptr, 120);
        {
            const xgui::Point betaPoint{bench.PaneRect(false).x + 90.f, bench.PaneRect(false).y + 96.f + 36.f};
            const auto location = bench.DropAt(betaPoint);
            CHECK(location.directory == wroot + L"/beta" && !location.highlight.Empty());
            CHECK(bench.PreviewDrop(location, 1, false));
            CHECK(!bench.PreviewDrop(location, 1, false));
            bench.DropFiles(location.directory, {wroot + L"/docs"}, false);
            CHECK(pump([&] { return xgfs::IsDir(wroot + L"/beta/docs") && lastResult().request.kind == FileOperationKind::Copy &&
                                    lastResult().error.empty() && lastResult().completed == 1; }));
            CHECK(!ValidTransfer({wroot + L"/docs"}, wroot));
            CHECK(ValidTransfer({wroot + L"/docs"}, wroot + L"/beta"));
            CHECK(!ValidTransfer({wroot + L"/docs"}, wroot + L"/docs/inner"));
        }
        bench.SaveLayout();
        renderer.SavePng(W(shots + "/final.png").c_str());
        popups.CloseAll();
        popups.Tick(0.5f);
        popups.Attach(nullptr, {});
        xgui::Control::SetDirtyHook({});
    }

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    if (failures == 0) std::printf("ALL UI SMOKE TESTS PASSED\n");
    else std::printf("%d UI SMOKE TESTS FAILED\n", failures);
    return failures == 0 ? 0 : 1;
}
