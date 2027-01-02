// Copyright 2026 XGstudio
// SPDX-License-Identifier: Apache-2.0

#include "main/TerminalProcess.h"

#include "linux/Platform.h"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <pty.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#include <vector>

namespace filedeck {
namespace {
constexpr size_t kMaxOutput = 4u << 20;
constexpr size_t kMaxInput = 64u << 10;
}

TerminalProcess::TerminalProcess(std::function<void()> notify) : notify_(std::move(notify)) {}

TerminalProcess::~TerminalProcess() { Stop(); }

bool TerminalProcess::Start(const std::wstring& cwd, int cols, int rows, std::wstring shell) {
    if (started_ || starting_.load()) return false;
    return StartCore(cwd, cols, rows, std::move(shell));
}

bool TerminalProcess::StartAsync(const std::wstring& cwd, int cols, int rows, std::wstring shell) {
    if (started_ || starting_.exchange(true)) return false;
    cancelStart_.store(false);
    if (starter_.joinable()) starter_.join();
    starter_ = std::thread([this, cwd, cols, rows, shell = std::move(shell)]() mutable {
        StartCore(cwd, cols, rows, std::move(shell));
        starting_.store(false);
        if (notify_) notify_();
    });
    return true;
}

bool TerminalProcess::StartCore(const std::wstring& cwd, int cols, int rows, std::wstring shell) {
    if (started_) return false;
    cols = std::max(1, cols);
    rows = std::max(1, rows);
    if (cancelStart_.load()) return false;

    std::vector<std::string> args;
    std::string shellPath;
    if (shell.empty()) {
        const char* envShell = std::getenv("SHELL");
        shellPath = (envShell && *envShell) ? envShell : "/bin/bash";
        auto slash = shellPath.find_last_of('/');
        const std::string base = slash == std::string::npos ? shellPath : shellPath.substr(slash + 1);
        args.push_back("-" + base);
    } else {
        const std::string text = platform::ToUtf8(shell);
        std::string current;
        char quote = 0;
        for (size_t i = 0; i < text.size(); ++i) {
            const char ch = text[i];
            if (quote) {
                if (ch == quote) { quote = 0; continue; }
                if (ch == '\\' && quote == '"' && i + 1 < text.size()) { current.push_back(text[++i]); continue; }
                current.push_back(ch);
                continue;
            }
            if (ch == '\'' || ch == '"') { quote = ch; continue; }
            if (ch == ' ' || ch == '\t') {
                if (!current.empty()) { args.push_back(std::move(current)); current.clear(); }
                continue;
            }
            current.push_back(ch);
        }
        if (!current.empty()) args.push_back(std::move(current));
        if (args.empty()) return false;
        shellPath = args.front();
    }
    if (shellPath.empty()) return false;

    const std::string cwdBytes = cwd.empty() ? std::string() : platform::ToUtf8(cwd);
    struct stat cwdStat{};
    const bool validCwd = !cwdBytes.empty() && ::stat(cwdBytes.c_str(), &cwdStat) == 0 && S_ISDIR(cwdStat.st_mode);

    struct winsize ws{};
    ws.ws_col = static_cast<unsigned short>(cols);
    ws.ws_row = static_cast<unsigned short>(rows);
    int master = -1;
    const pid_t pid = ::forkpty(&master, nullptr, nullptr, &ws);
    if (pid < 0) return false;
    if (pid == 0) {
        if (validCwd) (void)!::chdir(cwdBytes.c_str());
        ::setenv("TERM", "xterm-256color", 1);
        ::setenv("COLORTERM", "truecolor", 1);
        // Restore default signal dispositions in the child.
        ::signal(SIGHUP, SIG_DFL);
        ::signal(SIGINT, SIG_DFL);
        ::signal(SIGPIPE, SIG_DFL);
        std::vector<char*> argv;
        argv.reserve(args.size() + 1);
        for (auto& arg : args) argv.push_back(arg.data());
        argv.push_back(nullptr);
        ::execvp(shellPath.c_str(), argv.data());
        ::_exit(127);
    }
    if (cancelStart_.load()) {
        // The child may not have completed setsid() yet; kill the pid directly
        // and reap it so cancellation never leaves an orphan shell behind.
        ::kill(pid, SIGKILL);
        ::kill(-pid, SIGKILL);
        int status = 0;
        ::waitpid(pid, &status, 0);
        ::close(master);
        return false;
    }
    ::fcntl(master, F_SETFD, FD_CLOEXEC);
    ::fcntl(master, F_SETFL, ::fcntl(master, F_GETFL) | O_NONBLOCK);
    {
        std::lock_guard lock(inMutex_);
        stopping_ = false;
    }
    {
        std::lock_guard lock(outMutex_);
        out_.clear();
    }
    {
        std::lock_guard lock(stateMutex_);
        masterFd_ = master;
        pid_ = static_cast<int>(pid);
    }
    exitCode_ = -1;
    running_ = true;
    reader_ = std::thread([this] { ReadLoop(); });
    writer_ = std::thread([this] { WriteLoop(); });
    waiter_ = std::thread([this] { WaitLoop(); });
    started_ = true;
    return true;
}

void TerminalProcess::Stop() {
    cancelStart_.store(true);
    if (starter_.joinable()) starter_.join();
    cancelStart_.store(false);
    if (!started_.exchange(false)) return;
    {
        std::lock_guard lock(inMutex_);
        stopping_ = true;
    }
    inCv_.notify_all();
    pid_t pid = -1;
    int master = -1;
    {
        std::lock_guard lock(stateMutex_);
        pid = static_cast<pid_t>(pid_);
        master = masterFd_;
    }
    if (pid > 0) {
        ::kill(-pid, SIGHUP);
        ::kill(pid, SIGHUP);
        ::kill(-pid, SIGTERM);
    }
    // Give the shell a short grace period, then make sure every process in the
    // session is gone so the reader thread can never block on a lingering child.
    for (int i = 0; i < 50 && running_.load(); ++i) ::usleep(10000);
    if (pid > 0 && ::kill(-pid, 0) == 0) ::kill(-pid, SIGKILL);
    if (pid > 0 && ::kill(pid, 0) == 0) ::kill(pid, SIGKILL);
    if (waiter_.joinable()) waiter_.join();
    if (reader_.joinable()) reader_.join();
    if (writer_.joinable()) writer_.join();
    {
        std::lock_guard lock(stateMutex_);
        if (masterFd_ >= 0) ::close(masterFd_);
        masterFd_ = -1;
        pid_ = -1;
    }
    (void)master;
    running_ = false;
    std::lock_guard lock(inMutex_);
    inQueue_.clear();
    inBytes_ = 0;
}

bool TerminalProcess::Resize(int cols, int rows) {
    if (!running_.load()) return false;
    int master = -1;
    pid_t pid = -1;
    {
        std::lock_guard lock(stateMutex_);
        master = masterFd_;
        pid = static_cast<pid_t>(pid_);
    }
    if (master < 0) return false;
    struct winsize ws{};
    ws.ws_col = static_cast<unsigned short>(std::max(1, cols));
    ws.ws_row = static_cast<unsigned short>(std::max(1, rows));
    const bool ok = ::ioctl(master, TIOCSWINSZ, &ws) == 0;
    if (ok && pid > 0) ::kill(-pid, SIGWINCH);
    return ok;
}

void TerminalProcess::Write(std::string_view bytes) {
    if (bytes.empty() || (!running_ && !starting_)) return;
    std::lock_guard lock(inMutex_);
    if (stopping_ || inBytes_ + bytes.size() > kMaxInput) return;
    inQueue_.emplace_back(bytes);
    inBytes_ += bytes.size();
    inCv_.notify_one();
}

std::string TerminalProcess::TakeOutput() {
    std::lock_guard lock(outMutex_);
    std::string out;
    out.swap(out_);
    return out;
}

size_t TerminalProcess::PendingOutput() const {
    std::lock_guard lock(outMutex_);
    return out_.size();
}

void TerminalProcess::ReadLoop() {
    int master;
    {
        std::lock_guard lock(stateMutex_);
        master = masterFd_;
    }
    if (master < 0) return;
    char buffer[8192];
    for (;;) {
        const ssize_t n = ::read(master, buffer, sizeof(buffer));
        if (n > 0) {
            {
                std::lock_guard lock(outMutex_);
                out_.append(buffer, static_cast<size_t>(n));
                if (out_.size() > kMaxOutput) out_.erase(0, out_.size() - kMaxOutput);
            }
            if (notify_) notify_();
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (stopping_.load() || (!running_.load() && started_.load())) break;
            ::usleep(2000);
            continue;
        }
        break;
    }
    if (notify_) notify_();
}

void TerminalProcess::WriteLoop() {
    int master;
    {
        std::lock_guard lock(stateMutex_);
        master = masterFd_;
    }
    if (master < 0) return;
    for (;;) {
        std::string chunk;
        {
            std::unique_lock lock(inMutex_);
            inCv_.wait(lock, [this] { return stopping_ || !inQueue_.empty(); });
            if (stopping_ && inQueue_.empty()) break;
            chunk = std::move(inQueue_.front());
            inQueue_.pop_front();
            inBytes_ -= chunk.size();
        }
        size_t offset = 0;
        while (offset < chunk.size()) {
            const ssize_t n = ::write(master, chunk.data() + offset, chunk.size() - offset);
            if (n > 0) { offset += static_cast<size_t>(n); continue; }
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) { ::usleep(1000); continue; }
            if (stopping_) return;
            break;
        }
    }
}

void TerminalProcess::WaitLoop() {
    pid_t pid;
    {
        std::lock_guard lock(stateMutex_);
        pid = static_cast<pid_t>(pid_);
    }
    if (pid <= 0) return;
    int status = 0;
    for (;;) {
        const pid_t r = ::waitpid(pid, &status, 0);
        if (r == pid) {
            exitCode_ = WIFEXITED(status) ? WEXITSTATUS(status) : (WIFSIGNALED(status) ? 128 + WTERMSIG(status) : -1);
            break;
        }
        if (r < 0 && errno == EINTR) continue;
        break;
    }
    running_ = false;
    if (notify_) notify_();
}

} // namespace filedeck
