// Copyright 2026 XGstudio
// SPDX-License-Identifier: Apache-2.0

#include "main/Diagnostics.h"

#include "linux/Platform.h"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <execinfo.h>
#include <fcntl.h>
#include <filesystem>
#include <system_error>
#include <sys/stat.h>
#include <unistd.h>

namespace filedeck {
namespace {

char g_dumpDir[1024] = "/tmp";

void CrashHandler(int sig) {
    void* frames[64];
    const int count = ::backtrace(frames, 64);
    char path[1200];
    const std::time_t now = std::time(nullptr);
    std::snprintf(path, sizeof(path), "%s/filedeck-crash-%ld.log", g_dumpDir, static_cast<long>(now));
    const int fd = ::open(path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (fd >= 0) {
        const char* head = "FileDeck crash dump\n";
        (void)!::write(fd, head, std::char_traits<char>::length(head));
        ::backtrace_symbols_fd(frames, count, fd);
        ::close(fd);
    }
    ::signal(sig, SIG_DFL);
    ::raise(sig);
}

} // namespace

bool InstallDiagnostics(const std::wstring& dumpDir) {
    std::string dir = dumpDir.empty() ? (platform::ToUtf8(platform::ConfigDir()) + "/dumps") : platform::ToUtf8(dumpDir);
    if (dir.size() >= sizeof(g_dumpDir)) dir.resize(sizeof(g_dumpDir) - 1);
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) dir = "/tmp";
    std::snprintf(g_dumpDir, sizeof(g_dumpDir), "%s", dir.c_str());
    struct sigaction sa {};
    sa.sa_handler = CrashHandler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESETHAND | SA_NODEFER;
    ::sigaction(SIGSEGV, &sa, nullptr);
    ::sigaction(SIGABRT, &sa, nullptr);
    ::sigaction(SIGBUS, &sa, nullptr);
    ::sigaction(SIGFPE, &sa, nullptr);
    return true;
}

} // namespace filedeck
