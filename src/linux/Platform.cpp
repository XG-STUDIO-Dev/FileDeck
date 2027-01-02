// Copyright 2026 XGstudio
// SPDX-License-Identifier: Apache-2.0

#include "linux/Platform.h"

#include <xgui/Platform.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fcntl.h>
#include <fstream>
#include <pwd.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

namespace filedeck::platform {
namespace {

std::string Env(const char* name) {
    const char* value = ::getenv(name);
    return value ? std::string(value) : std::string();
}

std::wstring HomeFromEnv() {
    std::string home = Env("HOME");
    if (home.empty()) {
        if (const passwd* pw = ::getpwuid(::getuid()); pw && pw->pw_dir) home = pw->pw_dir;
    }
    return FromUtf8(home);
}

} // namespace

std::string ToUtf8(std::wstring_view text) { return xgui::WideToUtf8(std::wstring(text)); }
std::wstring FromUtf8(std::string_view text) { return xgui::Utf8ToWide(std::string(text)); }

std::wstring NormalizePath(std::wstring_view input) {
    if (input.empty()) return {};
    std::wstring path(input);
    const std::string bytes = PathBytes(path);
    std::error_code ec;
    auto p = std::filesystem::path(bytes).lexically_normal();
    std::string result = p.string();
    while (result.size() > 1 && result.back() == '/') result.pop_back();
    if (result.empty()) result = ".";
    return PathFromBytes(result);
}

std::wstring JoinPath(std::wstring_view base, std::wstring_view name) {
    if (base.empty()) return std::wstring(name);
    if (name.empty()) return std::wstring(base);
    std::wstring result(base);
    if (result.back() != L'/') result.push_back(L'/');
    if (name.front() == L'/') result.append(name.substr(1));
    else result.append(name);
    return result;
}

std::wstring ParentPath(std::wstring_view path) {
    if (path.empty()) return {};
    std::wstring p(path);
    while (p.size() > 1 && p.back() == L'/') p.pop_back();
    const auto slash = p.find_last_of(L'/');
    if (slash == std::wstring::npos) return {};
    if (slash == 0) return L"/";
    return p.substr(0, slash);
}

std::wstring LeafPath(std::wstring_view path) {
    if (path.empty()) return {};
    std::wstring p(path);
    while (p.size() > 1 && p.back() == L'/') p.pop_back();
    const auto slash = p.find_last_of(L'/');
    return slash == std::wstring::npos ? p : p.substr(slash + 1);
}

bool IsAbsolutePath(std::wstring_view path) { return !path.empty() && path.front() == L'/'; }

std::wstring ExpandUserPath(std::wstring_view path) {
    if (path.empty() || path[0] != L'~') return std::wstring(path);
    const std::wstring home = HomeDir();
    if (path.size() == 1) return home;
    if (path[1] == L'/') return home + std::wstring(path.substr(1));
    return std::wstring(path);
}

std::wstring HomeDir() { return HomeFromEnv(); }

std::wstring ConfigBaseDir() {
    std::string base = Env("XDG_CONFIG_HOME");
    if (base.empty()) base = Env("HOME") + "/.config";
    return PathFromBytes(base);
}

std::wstring ConfigDir() { return ConfigBaseDir() + L"/XGStudio/FileDeck"; }

std::wstring TrashDir() {
    std::string base = Env("XDG_DATA_HOME");
    if (base.empty()) base = Env("HOME") + "/.local/share";
    return PathFromBytes(base) + L"/Trash";
}

std::vector<std::pair<std::wstring, std::wstring>> XdgUserDirs() {
    struct Entry { const char* key; const wchar_t* title; unsigned glyph; };
    const Entry entries[] = {
        {"XDG_DESKTOP_DIR", L"桌面", 0xE7F4}, {"XDG_DOWNLOAD_DIR", L"下载", 0xE896},
        {"XDG_DOCUMENTS_DIR", L"文档", 0xE8A5}, {"XDG_PICTURES_DIR", L"图片", 0xEB9F},
        {"XDG_MUSIC_DIR", L"音乐", 0xE8D6}, {"XDG_VIDEOS_DIR", L"视频", 0xE714},
    };
    (void)entries;
    std::vector<std::pair<std::wstring, std::wstring>> result;
    const std::wstring home = HomeDir();
    const wchar_t* fallbackNames[] = {L"Desktop", L"Downloads", L"Documents", L"Pictures", L"Music", L"Videos"};
    const wchar_t* titles[] = {L"桌面", L"下载", L"文档", L"图片", L"音乐", L"视频"};
    const std::wstring configPath = ConfigBaseDir() + L"/user-dirs.dirs";
    std::string config;
    {
        std::ifstream file(PathBytes(configPath));
        if (file) config.assign((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    }
    for (int i = 0; i < 6; ++i) {
        std::wstring value;
        const std::string key = std::string(entries[i].key) + "=";
        const auto pos = config.find(key);
        if (pos != std::string::npos) {
            auto end = config.find('\n', pos);
            std::string line = config.substr(pos + key.size(), end == std::string::npos ? std::string::npos : end - pos - key.size());
            for (auto& ch : line) if (ch == '"') ch = ' ';
            auto first = line.find_first_not_of(" \t\r");
            auto last = line.find_last_not_of(" \t\r");
            if (first != std::string::npos) line = line.substr(first, last - first + 1);
            if (line.rfind("$HOME", 0) == 0) value = home + FromUtf8(std::string_view(line).substr(5));
            else value = FromUtf8(line);
        }
        if (value.empty()) value = JoinPath(home, fallbackNames[i]);
        struct stat st{};
        if (::stat(PathBytes(value).c_str(), &st) == 0 && S_ISDIR(st.st_mode))
            result.push_back({value, titles[i]});
    }
    return result;
}

bool OpenExternal(const std::wstring& target) {
    if (target.empty()) return false;
    const pid_t pid = ::fork();
    if (pid < 0) return false;
    if (pid == 0) {
        ::setsid();
        const int devNull = ::open("/dev/null", O_RDWR);
        if (devNull >= 0) { ::dup2(devNull, STDIN_FILENO); ::dup2(devNull, STDOUT_FILENO); ::dup2(devNull, STDERR_FILENO); }
        const std::string t = PathBytes(target);
        ::execlp("xdg-open", "xdg-open", t.c_str(), static_cast<char*>(nullptr));
        ::_exit(127);
    }
    return true;
}

CommandResult RunCommand(const std::wstring& cwd, const std::vector<std::wstring>& args, int timeoutMs) {
    CommandResult result;
    if (args.empty()) return result;
    std::vector<std::string> bytes;
    bytes.reserve(args.size());
    for (const auto& arg : args) bytes.push_back(PathBytes(arg));
    int pipeFd[2];
    if (::pipe(pipeFd) != 0) return result;
    const pid_t pid = ::fork();
    if (pid < 0) {
        ::close(pipeFd[0]);
        ::close(pipeFd[1]);
        return result;
    }
    if (pid == 0) {
        ::close(pipeFd[0]);
        if (!cwd.empty()) {
            if (::chdir(PathBytes(cwd).c_str()) != 0) ::_exit(127);
        }
        ::dup2(pipeFd[1], STDOUT_FILENO);
        const int devNull = ::open("/dev/null", O_WRONLY);
        if (devNull >= 0) { ::dup2(devNull, STDERR_FILENO); ::close(devNull); }
        ::close(pipeFd[1]);
        std::vector<char*> argv;
        argv.reserve(bytes.size() + 1);
        for (auto& arg : bytes) argv.push_back(arg.data());
        argv.push_back(nullptr);
        ::execvp(argv[0], argv.data());
        ::_exit(127);
    }
    ::close(pipeFd[1]);
    std::string out;
    // Use non-blocking reads with an overall deadline.
    ::fcntl(pipeFd[0], F_SETFL, O_NONBLOCK);
    const int64_t deadline = timeoutMs > 0 ? NowFileTime() + static_cast<int64_t>(timeoutMs) * 10000LL : 0;
    bool killed = false;
    while (true) {
        char buffer[4096];
        ssize_t n;
        while ((n = ::read(pipeFd[0], buffer, sizeof(buffer))) > 0) out.append(buffer, static_cast<size_t>(n));
        int status = 0;
        const pid_t done = ::waitpid(pid, &status, WNOHANG);
        if (done == pid) {
            result.code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
            while ((n = ::read(pipeFd[0], buffer, sizeof(buffer))) > 0) out.append(buffer, static_cast<size_t>(n));
            break;
        }
        if (timeoutMs > 0 && NowFileTime() > deadline) {
            if (!killed) { ::kill(pid, SIGKILL); killed = true; }
        }
        ::usleep(5000);
    }
    ::close(pipeFd[0]);
    result.output = FromUtf8(out);
    return result;
}

uint64_t UnixTimeToFileTime(time_t seconds, long nanoseconds) {
    return static_cast<uint64_t>(static_cast<int64_t>(seconds) + 11644473600LL) * 10000000ULL +
           static_cast<uint64_t>(nanoseconds / 100);
}

uint64_t NowFileTime() {
    timespec ts{};
    ::clock_gettime(CLOCK_REALTIME, &ts);
    return UnixTimeToFileTime(ts.tv_sec, ts.tv_nsec);
}

} // namespace filedeck::platform
