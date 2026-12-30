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

// 隐藏窗口下的真实窗口路径基线：DirectComposition 交换链 + 工作台绘制。
// 不调用 ShowWindow，避免在用户桌面创建可见窗口；Present 不等待显示器垂直同步。

#include "main/LocalDirectory.h"
#include "main/ShellIcons.h"
#include "ui/Workbench.h"

#include <windows.h>
#include <xgfs/xgfs.h>
#include <xgui/Popup.h>
#include <xgui/Renderer.h>
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

namespace filedeck {

struct TerminalTestAccess {
    static void Seed(TerminalPanel& panel, xgui::Renderer& renderer, const xgui::Rect& r, int lineCount,
                     const std::string& tag = "line") {
        panel.SeedOffscreenTest(renderer, r, lineCount, tag);
    }
    static size_t HistorySize(TerminalPanel& p) { return p.TestHistorySize(); }
};

}

namespace {

using namespace filedeck;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr int kBigCount = 100000;
constexpr int kDefaultFrames = 900;
const auto kEntry = Clock::now();

void Check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

double Elapsed(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

uint64_t FileTimeValue(const FILETIME& ft) {
    return (uint64_t{ft.dwHighDateTime} << 32) | ft.dwLowDateTime;
}

double SinceProcessCreation() {
    FILETIME created{}, exited{}, kernel{}, user{};
    Check(GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user) != FALSE, "process times");
    FILETIME now{};
    GetSystemTimePreciseAsFileTime(&now);
    return static_cast<double>(FileTimeValue(now) - FileTimeValue(created)) / 10000.;
}

void Memory(const char* stage) {
    PROCESS_MEMORY_COUNTERS_EX counters{};
    Check(GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters),
                               sizeof(counters)) != FALSE, "process memory");
    std::printf("%s: working set %.1f MiB, private %.1f MiB\n", stage, counters.WorkingSetSize / 1048576.,
                counters.PrivateUsage / 1048576.);
    std::fflush(stdout);
}

void EnableRealtimePriority() {
    HANDLE token = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) {
        TOKEN_PRIVILEGES privileges{};
        privileges.PrivilegeCount = 1;
        if (LookupPrivilegeValueW(nullptr, SE_INCREASE_QUOTA_NAME, &privileges.Privileges[0].Luid))
            privileges.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        AdjustTokenPrivileges(token, FALSE, &privileges, 0, nullptr, nullptr);
        CloseHandle(token);
    }
    const BOOL ok = SetPriorityClass(GetCurrentProcess(), REALTIME_PRIORITY_CLASS);
    const DWORD error = ok ? 0 : GetLastError();
    const DWORD actual = GetPriorityClass(GetCurrentProcess());
    std::printf("priority class: 0x%X (%s)%s\n", actual, actual == REALTIME_PRIORITY_CLASS ? "REALTIME" : "other",
                ok ? "" : (" SetPriorityClass failed " + std::to_string(error)).c_str());
    std::fflush(stdout);
}

void CreateBigFixture(const std::wstring& dir) {
    constexpr const wchar_t* extensions[] = {L"txt", L"md", L"cpp", L"png", L"pdf", L"json", L"zip", L"csv"};
    for (int i = 0; i < kBigCount; ++i) {
        wchar_t name[48];
        swprintf_s(name, L"file-%06d.%s", i, extensions[i % std::size(extensions)]);
        const auto file = CreateFileW(xgfs::Join(dir, name).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                      FILE_ATTRIBUTE_NORMAL, nullptr);
        Check(file != INVALID_HANDLE_VALUE, "create fixture file");
        CloseHandle(file);
    }
}

struct ListingPump {
    std::mutex mutex;
    std::condition_variable ready;
    std::atomic<bool> pending{false};

    void Notify() {
        pending.store(true, std::memory_order_release);
        { std::lock_guard lock(mutex); }
        ready.notify_one();
    }
};

}

int wmain(int argc, wchar_t** argv) {
    std::wstring scratch;
    std::wstring bigDir;
    bool ownBigDir = false;
    int result = 0;
    try {
        bool idleOnly = false;
        bool terminalsOnly = false;
        int frames = kDefaultFrames;
        std::wstring fixtureDir;
        for (int i = 1; i < argc; ++i) {
            const std::wstring_view arg = argv[i];
            if (arg == L"--idle" && argc == 2) idleOnly = true;
            else if (arg == L"--terminals" && argc == 2) terminalsOnly = true;
            else if (arg == L"--dir" && i + 1 < argc) bigDir = argv[++i];
            else if (arg == L"--fixture" && i + 1 < argc) fixtureDir = argv[++i];
            else if (arg == L"--frames" && i + 1 < argc) frames = _wtoi(argv[++i]);
            else Check(false, "usage: FileDeckWindowBaseline.exe [--idle] [--terminals] [--fixture <dir>] "
                              "[--dir <100k directory>] [--frames N]");
        }
        Check(frames > 0 && frames <= 10000, "frame count out of range");
        Check(!idleOnly || (fixtureDir.empty() && bigDir.empty()), "idle takes no directory");
        if (!fixtureDir.empty()) fixtureDir = std::filesystem::absolute(fixtureDir).wstring();
        if (!bigDir.empty()) bigDir = std::filesystem::absolute(bigDir).wstring();

        EnableRealtimePriority();
        Check(SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) != FALSE ||
                  GetLastError() == ERROR_ACCESS_DENIED, "dpi awareness");
        Check(SUCCEEDED(OleInitialize(nullptr)), "OLE initialization");

        const auto entry = kEntry;
        std::printf("entry -> now %.2f ms, since process creation %.2f ms\n", Elapsed(entry), SinceProcessCreation());

        Check(xgfs::CreateTempDir({}, scratch), "create scratch directory");
        WNDCLASSW wc{};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"FileDeck.WindowBaseline";
        Check(RegisterClassW(&wc) != 0, "register window class");
        const HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"Anvil FileDeck baseline", WS_OVERLAPPEDWINDOW,
                                          CW_USEDEFAULT, CW_USEDEFAULT, 1320, 800, nullptr, nullptr, wc.hInstance,
                                          nullptr);
        Check(hwnd && !IsWindowVisible(hwnd), "hidden window");

        xgui::Renderer renderer;
        const bool composed = renderer.InitWindow(hwnd, true);
        if (!composed) Check(renderer.InitWindow(hwnd, false), "window renderer");
        const double rendererReady = Elapsed(entry);
        std::printf("window renderer ready at %.2f ms from entry (DirectComposition %s), client %d x %d\n",
                    rendererReady, composed ? "yes" : "no", int(renderer.ClientRect().w),
                    int(renderer.ClientRect().h));
        xgui::PopupHost::Instance().Attach(&renderer, renderer.ClientRect());

        ListingPump pump;
        LocalDirectory provider([&] { pump.Notify(); });
        ShellIcons icons([] {});
        Workbench workbench([&](std::wstring path) { provider.Open(std::move(path)); }, {}, {},
                            xgfs::Join(scratch, L"layout.json"), &icons);
        const double workbenchReady = Elapsed(entry);
        auto frame = [&] {
            workbench.Draw(renderer, renderer.ClientRect());
            renderer.Present();
        };
        const auto firstDrawStart = Clock::now();
        workbench.Draw(renderer, renderer.ClientRect());
        const auto firstDrawEnd = Clock::now();
        renderer.Present();
        const double firstFrame = Elapsed(entry);
        std::printf("workbench ready at %.2f ms, first frame at %.2f ms from entry (%.2f ms since creation), "
                    "first draw %.2f ms, first present %.2f ms\n",
                    workbenchReady, firstFrame, SinceProcessCreation(),
                    std::chrono::duration<double, std::milli>(firstDrawEnd - firstDrawStart).count(),
                    std::chrono::duration<double, std::milli>(Clock::now() - firstDrawEnd).count());
        Memory("idle: first frame, no folder");

        auto load = [&](const std::wstring& dir, const char* label, bool report) {
            const auto open = Clock::now();
            provider.Open(dir);
            int batches = 0;
            double firstRows = 0;
            double worstShow = 0;
            for (;;) {
                Snapshot snapshot;
                {
                    std::unique_lock lock(pump.mutex);
                    Check(pump.ready.wait_for(lock, 60s, [&] { return pump.pending.load(std::memory_order_acquire); }),
                          "listing timeout");
                }
                snapshot = provider.Take();
                Check(snapshot && !snapshot->error && snapshot->path == dir, "listing failed");
                pump.pending.store(false, std::memory_order_release);
                const auto before = Clock::now();
                workbench.Show(snapshot);
                worstShow = std::max(worstShow, Elapsed(before));
                frame();
                ++batches;
                if (!firstRows && workbench.LiveRows() > 0) {
                    firstRows = Elapsed(open);
                    if (report)
                        std::printf("%s: first rows frame %.2f ms from Open, %d rows\n", label, firstRows,
                                    workbench.VisibleRows());
                }
                if (snapshot->complete) break;
            }
            const double complete = Elapsed(open);
            if (report)
                std::printf("%s: complete frame %.2f ms from Open, %d batches, max Show %.2f ms, %d live rows\n",
                            label, complete, batches, worstShow, workbench.LiveRows());
            std::fflush(stdout);
        };

        std::wstring emptyDir;
        Check(xgfs::EnsureDir(xgfs::Join(scratch, L"empty")), "create empty folder");
        emptyDir = xgfs::Join(scratch, L"empty");
        load(emptyDir, "empty folder", true);
        Memory("idle: empty folder loaded");
        if (idleOnly) {
            DestroyWindow(hwnd);
            xgfs::Remove(scratch, true);
            OleUninitialize();
            return 0;
        }
        if (terminalsOnly) {
            if (!workbench.PanelVisible("panel.terminal")) workbench.TogglePanel("panel.terminal");
            auto settle = [&] {
                frame();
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
            Check(workbench.TerminalTabCount() == 1, "expected one default terminal");
            std::printf("terminal: started %d, running %d, %d x %d\n", int(workbench.Terminal().Started()),
                        int(workbench.Terminal().Running()), workbench.Terminal().Cols(),
                        workbench.Terminal().Rows());
            Memory("one terminal (prompt)");
            TerminalTestAccess::Seed(workbench.Terminal(), renderer, workbench.TerminalRect(), 2000, "seed");
            frame();
            std::printf("terminal history lines: %zu\n", TerminalTestAccess::HistorySize(workbench.Terminal()));
            Memory("one terminal (2000 history lines)");
            for (int i = 1; i < 3; ++i) {
                workbench.NewTerminalTab();
                frame();
                TerminalTestAccess::Seed(workbench.Terminal(), renderer, workbench.TerminalRect(), 2000, "tab");
                frame();
            }
            Check(workbench.TerminalTabCount() == 3, "expected three terminals");
            std::printf("terminal history lines: %zu\n", TerminalTestAccess::HistorySize(workbench.Terminal()));
            Memory("three terminals (2000 history lines each)");
            DestroyWindow(hwnd);
            xgui::PopupHost::Instance().Attach(nullptr, {});
            xgfs::Remove(scratch, true);
            OleUninitialize();
            return 0;
        }

        if (!fixtureDir.empty()) {
            bigDir = fixtureDir;
            std::error_code ec;
            if (!std::filesystem::exists(bigDir, ec)) Check(xgfs::EnsureDir(bigDir), "create fixture directory");
            if (std::filesystem::is_empty(bigDir, ec)) {
                const auto fixture = Clock::now();
                CreateBigFixture(bigDir);
                std::printf("fixture: %d files created in %.2f s\n", kBigCount,
                            std::chrono::duration<double>(Clock::now() - fixture).count());
                std::fflush(stdout);
            }
        } else if (bigDir.empty()) {
            Check(xgfs::CreateTempDir({}, bigDir), "create 100k fixture directory");
            ownBigDir = true;
            const auto fixture = Clock::now();
            CreateBigFixture(bigDir);
            std::printf("fixture: %d files created in %.2f s\n", kBigCount,
                        std::chrono::duration<double>(Clock::now() - fixture).count());
            std::fflush(stdout);
        }
        load(bigDir, "100k folder", true);
        Check(workbench.VisibleRows() == kBigCount && workbench.LiveRows() > 0, "incomplete 100k listing");
        Memory("100k loaded");

        std::vector<double> drawTimes, presentTimes;
        drawTimes.reserve(frames);
        presentTimes.reserve(frames);
        for (int i = 0; i < frames; ++i) {
            const auto before = Clock::now();
            Check(workbench.Wheel({550, 300}, -3.f), "scroll rejected");
            workbench.Tick(1.f / 60.f);
            workbench.Draw(renderer, renderer.ClientRect());
            const auto drawn = Clock::now();
            renderer.Present();
            const auto presented = Clock::now();
            const double drawMs = std::chrono::duration<double, std::milli>(drawn - before).count();
            const double presentMs = std::chrono::duration<double, std::milli>(presented - before).count();
            drawTimes.push_back(drawMs);
            presentTimes.push_back(presentMs);
            if (drawMs > 6.0 || presentMs > 25.0)
                std::printf("  spike frame %d: draw %.2f ms, present %.2f ms\n", i, drawMs, presentMs);
        }
        auto report = [frames](const char* stage, std::vector<double>& samples) {
            std::sort(samples.begin(), samples.end());
            const auto over60 = std::count_if(samples.begin(), samples.end(), [](double ms) { return ms > 1000. / 60; });
            const auto over50 = std::count_if(samples.begin(), samples.end(), [](double ms) { return ms > 1000. / 50; });
            const double p50 = samples[samples.size() / 2 - 1];
            const double p95 = samples[samples.size() * 95 / 100 - 1];
            const double p99 = samples[samples.size() * 99 / 100 - 1];
            std::printf("%s: p50 %.2f ms, p95 %.2f ms, p99 %.2f ms, max %.2f ms; >16.67ms %d/%d, >20ms %d/%d; "
                        "p95 fps %.1f\n",
                        stage, p50, p95, p99, samples.back(), int(over60), frames, int(over50), frames, 1000. / p95);
        };
        report("scroll Draw only (hidden window)", drawTimes);
        report("scroll Draw + Present (hidden window)", presentTimes);
        Memory("after scroll");
        DestroyWindow(hwnd);
        xgui::PopupHost::Instance().Attach(nullptr, {});
        if (ownBigDir) xgfs::Remove(bigDir, true);
        xgfs::Remove(scratch, true);
        OleUninitialize();
    } catch (const std::exception& ex) {
        std::fprintf(stderr, "%s\n", ex.what());
        result = 1;
        if (!scratch.empty()) xgfs::Remove(scratch, true);
        if (ownBigDir && !bigDir.empty()) xgfs::Remove(bigDir, true);
    }
    return result;
}
