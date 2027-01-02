// Copyright 2026 XGstudio
// SPDX-License-Identifier: Apache-2.0
//
// Linux shell-menu replacement: builds a small fixed menu (open with default
// application, open terminal, copy path) and executes commands synchronously.

#include "main/ShellMenu.h"

#include "linux/Platform.h"

#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#ifndef _WIN32
#include <xgui/Platform.h>
#endif

namespace filedeck {
namespace {

enum : UINT {
    cmdOpen = 1001,
    cmdTerminal = 1002,
    cmdCopyPath = 1003,
    cmdReveal = 1004,
};

constexpr UINT kFirstCommand = cmdOpen;

std::vector<ShellEntry> BuildMenu(const ShellTarget& target) {
    std::vector<ShellEntry> items;
    const bool single = target.rows.size() == 1;
    if (single && !target.rows.front()->directory) {
        ShellEntry open{L"用默认程序打开", cmdOpen};
        items.push_back(std::move(open));
    }
    if (single && target.rows.front()->directory) {
        ShellEntry open{L"打开", cmdOpen};
        items.push_back(std::move(open));
    }
    if (target.rows.empty()) {
        items.push_back({L"在终端中打开", cmdTerminal});
    } else if (single) {
        items.push_back({L"在文件管理器中显示", cmdReveal});
    }
    items.emplace_back();
    items.push_back({L"复制路径", cmdCopyPath});
    return items;
}

std::wstring TargetPath(const ShellTarget& target) {
    if (target.rows.empty()) return target.directory;
    const std::wstring leaf = target.rows.front()->name;
    std::wstring base = target.directory;
    if (base.empty()) base = L"/";
    if (base.back() == L'/') return base + leaf;
    return base + L"/" + leaf;
}

std::string LeafOf(const std::string& path) {
    const auto slash = path.find_last_of('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::string FindInPath(const std::string& name) {
    if (name.empty()) return {};
    if (name.find('/') != std::string::npos) {
        return ::access(name.c_str(), X_OK) == 0 ? name : std::string();
    }
    const char* path = std::getenv("PATH");
    if (!path) return {};
    std::string_view rest(path);
    while (!rest.empty()) {
        const auto split = rest.find(':');
        std::string_view dir = rest.substr(0, split);
        if (dir.empty()) dir = ".";
        std::string candidate(dir);
        candidate.push_back('/');
        candidate += name;
        if (::access(candidate.c_str(), X_OK) == 0) {
            struct stat check{};
            if (::stat(candidate.c_str(), &check) == 0 && S_ISREG(check.st_mode)) return candidate;
        }
        if (split == std::string_view::npos) break;
        rest.remove_prefix(split + 1);
    }
    return {};
}

struct TerminalCommand {
    std::string program;
    std::vector<std::string> args;
};

TerminalCommand BuildTerminal(const std::string& program, const std::string& base, const std::string& dir,
                              std::vector<std::string> prefix = {}) {
    TerminalCommand cmd{program, std::move(prefix)};
    if (base == "konsole") {
        cmd.args.push_back("--workdir");
        cmd.args.push_back(dir);
    } else if (base == "gnome-terminal" || base == "xfce4-terminal" || base == "foot") {
        cmd.args.push_back("--working-directory=" + dir);
    } else if (base == "kitty") {
        cmd.args.push_back("--directory");
        cmd.args.push_back(dir);
    } else if (base == "alacritty") {
        cmd.args.push_back("--working-directory");
        cmd.args.push_back(dir);
    } else if (base == "wezterm") {
        cmd.args.push_back("start");
        cmd.args.push_back("--cwd");
        cmd.args.push_back(dir);
    }
    return cmd;
}

std::optional<TerminalCommand> FindTerminal(const std::string& dir) {
    if (const char* env = std::getenv("TERMINAL"); env && *env) {
        // Honour $TERMINAL, which may carry extra arguments ("kitty --single-instance").
        std::vector<std::string> tokens;
        std::string current;
        for (const char* p = env; *p; ++p) {
            if (*p == ' ' || *p == '\t') {
                if (!current.empty()) { tokens.push_back(std::move(current)); current.clear(); }
            } else {
                current.push_back(*p);
            }
        }
        if (!current.empty()) tokens.push_back(std::move(current));
        if (!tokens.empty()) {
            const std::string program = FindInPath(tokens.front());
            if (!program.empty()) {
                std::vector<std::string> prefix(tokens.begin() + 1, tokens.end());
                return BuildTerminal(program, LeafOf(tokens.front()), dir, std::move(prefix));
            }
        }
    }
    static const char* const candidates[]{
        "xdg-terminal-exec", "konsole", "gnome-terminal", "xfce4-terminal", "kitty", "alacritty",
        "wezterm", "foot", "x-terminal-emulator", "xterm"};
    for (const char* name : candidates) {
        const std::string program = FindInPath(name);
        if (!program.empty()) return BuildTerminal(program, name, dir);
    }
    return std::nullopt;
}

bool Execute(const ShellTarget& target, UINT command) {
    const std::wstring path = TargetPath(target);
    switch (command) {
    case cmdOpen: {
        return platform::OpenExternal(path);
    }
    case cmdTerminal: {
        const std::string dir = platform::PathBytes(target.directory.empty() ? L"/" : target.directory);
        const auto terminal = FindTerminal(dir);
        if (!terminal) return false;
        const pid_t pid = ::fork();
        if (pid == 0) {
            ::setsid();
            (void)!::chdir(dir.c_str());
            std::vector<char*> argv;
            argv.reserve(terminal->args.size() + 2);
            argv.push_back(const_cast<char*>(terminal->program.c_str()));
            for (const auto& arg : terminal->args) argv.push_back(const_cast<char*>(arg.c_str()));
            argv.push_back(nullptr);
            ::execv(terminal->program.c_str(), argv.data());
            ::_exit(127);
        }
        return pid >= 0;
    }
    case cmdCopyPath:
#ifndef _WIN32
        xgui::SetClipboardText(path);
#endif
        return true;
    case cmdReveal:
        platform::OpenExternal(target.directory);
        return true;
    default:
        return false;
    }
}

} // namespace

HRESULT ShellUndo(HWND, const std::wstring&, bool, std::wstring& label) {
    label.clear();
    return E_NOTIMPL;
}

ShellMenu::ShellMenu(std::function<void()> notify) : notify_(std::move(notify)) {}
ShellMenu::~ShellMenu() = default;

void ShellMenu::Post(ShellRequest request) {
    ShellUpdate update{};
    update.session = request.session;
    switch (request.kind) {
    case ShellRequest::Load:
        target_ = request.target;
        update.kind = ShellUpdate::Items;
        update.parent = 0;
        update.items = BuildMenu(target_);
        break;
    case ShellRequest::Expand:
        update.kind = ShellUpdate::Items;
        update.parent = request.id;
        break;
    case ShellRequest::Choose: {
        const bool ok = Execute(target_, request.id);
        update.kind = ok ? ShellUpdate::Invoked : ShellUpdate::Failed;
        update.directory = target_.directory;
        break;
    }
    case ShellRequest::Cancel:
        return;
    }
    {
        std::lock_guard lock(mutex_);
        updates_.push_back(std::move(update));
    }
    if (notify_) notify_();
}

std::deque<ShellUpdate> ShellMenu::Take() {
    std::lock_guard lock(mutex_);
    return std::exchange(updates_, {});
}

} // namespace filedeck
