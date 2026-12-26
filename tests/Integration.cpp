#include "main/Diagnostics.h"
#include "main/LocalDirectory.h"
#include "ui/FileView.h"

#include <xgcore/xgcore.h>
#include <xgui/Materials/Mica/Mica.h>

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
    for (const auto* name : {"xgfs", "xgwatch", "xgsecure", "xgcrash", "xgsystem", "xgwindow"}) {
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

void CheckTheme(xgui::Renderer& renderer, bool dark) {
    std::vector<uint8_t> pixels;
    int w = 0, h = 0;
    Check(renderer.ReadPixels(&pixels, &w, &h) && w > 0 && h > 0, "read frame");
    Check(pixels[3] == 255 && (dark ? pixels[0] < 80 : pixels[0] > 200), "theme color");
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
    view.Press({700, 20}, false);
    view.Release({700, 20});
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
