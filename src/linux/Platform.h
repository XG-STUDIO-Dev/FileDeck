// Copyright 2026 XGstudio
// SPDX-License-Identifier: Apache-2.0
//
// Linux platform helpers: UTF-8 path conversion, XDG directories, process
// spawning and small filesystem utilities used by the portable app layer.

#pragma once

#include <cstdint>
#include <ctime>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace filedeck::platform {

std::string ToUtf8(std::wstring_view text);
std::wstring FromUtf8(std::string_view text);

// Native Linux paths are stored as UTF-8 bytes; convert to/from std::wstring
// explicitly so results do not depend on the process locale.
inline std::string PathBytes(std::wstring_view path) { return ToUtf8(path); }
inline std::wstring PathFromBytes(std::string_view bytes) { return FromUtf8(bytes); }

std::wstring NormalizePath(std::wstring_view path);
std::wstring JoinPath(std::wstring_view base, std::wstring_view name);
std::wstring ParentPath(std::wstring_view path);
std::wstring LeafPath(std::wstring_view path);
bool IsAbsolutePath(std::wstring_view path);
std::wstring ExpandUserPath(std::wstring_view path);

std::wstring HomeDir();
std::wstring ConfigDir();       // $XDG_CONFIG_HOME/XGStudio/FileDeck
std::wstring ConfigBaseDir();   // $XDG_CONFIG_HOME or ~/.config
std::wstring TrashDir();        // ~/.local/share/Trash
// Resolve XDG user directories (Desktop, Download, Documents, ...). Values are
// only returned when the directory exists.
std::vector<std::pair<std::wstring, std::wstring>> XdgUserDirs();

bool OpenExternal(const std::wstring& target);

struct CommandResult {
    int code = -1;
    std::wstring output;
};
CommandResult RunCommand(const std::wstring& cwd, const std::vector<std::wstring>& args, int timeoutMs);

uint64_t UnixTimeToFileTime(time_t seconds, long nanoseconds);
uint64_t NowFileTime();

} // namespace filedeck::platform
