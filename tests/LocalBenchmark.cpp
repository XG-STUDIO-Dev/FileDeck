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

#include "main/LocalDirectory.h"
#include "ui/Workbench.h"

#include <xgfs/xgfs.h>
#include <process.h>
#include <psapi.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <semaphore>
#include <stdexcept>

namespace {

using namespace filedeck;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr int count = 100000;

void Check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

double Elapsed(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

void Memory(const char* stage) {
    PROCESS_MEMORY_COUNTERS_EX counters{};
    Check(GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters),
                               sizeof(counters)) != FALSE, "process memory");
    std::printf("%s: working set %.1f MiB, private %.1f MiB\n", stage, counters.WorkingSetSize / 1048576.,
                counters.PrivateUsage / 1048576.);
}

void MeasureRecycleBin() {
    xgui::Renderer renderer;
    Check(renderer.InitOffscreen(1320, 800), "offscreen renderer");
    std::binary_semaphore ready{0};
    LocalDirectory provider([&] { ready.release(); });
    ShellIcons icons([] {});
    FileView view([&](std::wstring path) { provider.Open(std::move(path)); }, {}, {}, &icons);
    std::vector<uint8_t> pixels;
    const auto draw = [&] {
        view.Draw(renderer, renderer.ClientRect());
        int w = 0, h = 0;
        Check(renderer.ReadPixels(&pixels, &w, &h), "offscreen frame");
    };
    draw();
    for (int pass = 1; pass <= 2; ++pass) {
        const auto start = Clock::now();
        Check(view.Invoke("recycle.open"), "open recycle bin");
        int batches = 0;
        double first = 0;
        for (;;) {
            Check(ready.try_acquire_for(60s), "recycle bin listing timeout");
            const auto list = provider.Take();
            Check(list && !list->error && list->path == kRecycleBinPath && list->sortedByName, "recycle bin listing");
            view.Show(list);
            draw();
            ++batches;
            if (!first && view.LiveRows() > 0) first = Elapsed(start);
            if (!list->complete) continue;
            const auto elapsed = Elapsed(start);
            Check(view.VisibleRows() == list->rows.size(), "recycle bin row count");
            for (const auto& row : list->rows)
                Check(!list->RecycleData(*row).id.empty(), "missing recycle bin identity");
            std::printf("recycle %d: %zu entries, first rows %.2f ms, complete %.2f ms, %d frames\n",
                        pass, list->rows.size(), first, elapsed, batches);
            std::fflush(stdout);
            break;
        }
    }
    Memory("recycle bin");
}

void Measure(const std::wstring& dir, bool withIcons) {
    const auto start = Clock::now();
    std::mutex mutex;
    std::condition_variable ready;
    LocalDirectory provider([&] {
        std::lock_guard lock(mutex);
        ready.notify_one();
    });
    std::atomic<int> iconResults{};
    std::unique_ptr<ShellIcons> icons;
    if (withIcons) icons = std::make_unique<ShellIcons>([&] { ++iconResults; });
    xgui::Renderer renderer;
    Check(renderer.InitOffscreen(1320, 800), "offscreen renderer");
    const double rendererReady = Elapsed(start);
    Workbench workbench([&](std::wstring path) { provider.Open(std::move(path)); }, {}, {},
                        xgfs::Join(dir, L"layout.json"), icons.get());
    std::vector<uint8_t> pixels;
    auto readback = [&] {
        int w = 0, h = 0;
        Check(renderer.ReadPixels(&pixels, &w, &h) && w == 1320 && h == 800, "read back offscreen frame");
    };
    auto frame = [&] {
        workbench.Draw(renderer, renderer.ClientRect());
        readback();
    };
    const auto open = Clock::now();
    provider.Open(dir);
    frame();
    std::printf("icons %s: renderer ready %.2f ms, first workbench frame %.2f ms\n",
                withIcons ? "on" : "off", rendererReady, Elapsed(start));
    auto load = [&](bool report) {
        int batches = 0;
        double worst = 0;
        for (;;) {
            Snapshot snapshot;
            {
                std::unique_lock lock(mutex);
                Check(ready.wait_for(lock, 30s, [&] { return bool(snapshot = provider.Take()); }), "listing timeout");
            }
            Check(!snapshot->error && snapshot->path == dir, "listing failed");
            const auto before = Clock::now();
            workbench.Show(snapshot);
            worst = std::max(worst, Elapsed(before));
            frame();
            ++batches;
            if (report && batches == 1)
                std::printf("first listing frame %.2f ms from Open, %d entries\n", Elapsed(open), workbench.VisibleRows());
            if (snapshot->complete) break;
        }
        Check(workbench.VisibleRows() == count && workbench.LiveRows() > 0, "incomplete listing");
        if (report)
            std::printf("complete frame %.2f ms from Open, %d batches, max Show %.2f ms, %d live rows\n",
                        Elapsed(open), batches, worst, workbench.LiveRows());
    };
    load(true);
    auto settle = [&] {
        const auto deadline = Clock::now() + 20s;
        while (workbench.Terminal().ScreenText().find(L"PS") == std::wstring::npos) {
            Check(Clock::now() < deadline, "PowerShell prompt timeout");
            workbench.Tick(.016f);
            Sleep(16);
        }
        workbench.Tick(.016f);
        frame();
    };
    settle();
    Memory("one file tab + one terminal");
    std::vector<double> drawTimes, times;
    constexpr int frames = 120;
    drawTimes.reserve(frames);
    times.reserve(frames);
    for (int i = 0; i < frames; ++i) {
        const auto before = Clock::now();
        Check(workbench.Wheel({550, 300}, -3.f), "scroll rejected");
        workbench.Tick(1.f / 60.f);
        workbench.Draw(renderer, renderer.ClientRect());
        drawTimes.push_back(Elapsed(before));
        readback();
        times.push_back(Elapsed(before));
    }
    auto report = [](const char* stage, std::vector<double>& samples) {
        std::sort(samples.begin(), samples.end());
        const auto over = std::count_if(samples.begin(), samples.end(), [](double ms) { return ms > 1000. / 60; });
        std::printf("%s: p50 %.2f ms, p95 %.2f ms, max %.2f ms, over 16.67 ms %d/%d\n", stage,
                    samples[frames / 2 - 1], samples[frames * 95 / 100 - 1], samples.back(), int(over), frames);
    };
    report("scroll to Draw return", drawTimes);
    report("scroll + readback", times);
    std::printf("icon results %d\n", iconResults.load());
    Memory("after scroll");
    for (int i = 1; i < 3; ++i) {
        workbench.NewFileTab(dir);
        load(false);
        workbench.NewTerminalTab();
        frame();
        settle();
    }
    Check(workbench.FileTabCount() == 3 && workbench.TerminalTabCount() == 3, "tab count");
    Memory("three file tabs + three terminals");

    workbench.Blur();
    Check(workbench.KeyDown('F', shortcut::Ctrl) && workbench.FocusedInput(), "focus filter");
    auto* filter = workbench.FocusedInput();
    std::vector<double> filters;
    for (int i = 0; i < 11; ++i) {
        const auto before = Clock::now();
        filter->SetText(L".TXT");
        filters.push_back(Elapsed(before));
        Check(workbench.VisibleRows() == count / 8, "case-insensitive extension filter");
        filter->SetText(L"");
    }
    std::sort(filters.begin(), filters.end());
    std::printf("filter .TXT (without drawing): median %.2f ms\n", filters[filters.size() / 2]);
}

void Compare(const std::wstring& dir) {
    // 两组共用目录，各用独立进程，避免继承首轮的渲染器和内存分配器缓存。
    wchar_t exe[MAX_PATH];
    const DWORD size = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    Check(size && size < MAX_PATH, "benchmark executable path");
    const auto program = std::wstring(L"\"") + exe + L"\"";
    const auto path = L"\"" + dir + L"\"";
    for (const auto mode : {L"--icons", L"--no-icons"})
        Check(_wspawnl(_P_WAIT, exe, program.c_str(), mode, path.c_str(), nullptr) == 0, "benchmark process failed");
}

}

int wmain(int argc, wchar_t** argv) {
    std::wstring dir;
    int result = 0;
    try {
        if (argc == 2 && std::wstring_view(argv[1]) == L"--recycle") {
            Check(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)), "COM initialization");
            MeasureRecycleBin();
            CoUninitialize();
            return 0;
        }
        if (argc == 3) {
            const std::wstring_view mode = argv[1];
            Check(mode == L"--icons" || mode == L"--no-icons", "unknown benchmark mode");
            Check(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)), "COM initialization");
            Measure(argv[2], mode == L"--icons");
            CoUninitialize();
            return 0;
        }
        Check(argc == 1, "usage: FileDeckBench.exe [--recycle]");
        Check(xgfs::CreateTempDir({}, dir), "create fixture directory");
        constexpr const wchar_t* extensions[] = {L"txt", L"md", L"cpp", L"png", L"pdf", L"json", L"zip", L"csv"};
        for (int i = 0; i < count; ++i) {
            wchar_t name[48];
            swprintf_s(name, L"file-%06d.%s", i, extensions[i % std::size(extensions)]);
            const auto file = CreateFileW(xgfs::Join(dir, name).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                          FILE_ATTRIBUTE_NORMAL, nullptr);
            Check(file != INVALID_HANDLE_VALUE, "create fixture file");
            CloseHandle(file);
        }
        Compare(dir);
    } catch (const std::exception& ex) {
        std::fprintf(stderr, "%s\n", ex.what());
        result = 1;
    }
    if (!dir.empty() && !xgfs::Remove(dir, true)) {
        std::fprintf(stderr, "cleanup failed: %ls\n", dir.c_str());
        result = 1;
    }
    return result;
}
