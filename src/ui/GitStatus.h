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

#pragma once

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>

#ifndef _WIN32
#include "linux/Platform.h"
#endif

namespace filedeck {

enum class GitStatus {
    None,
    Untracked,
    Added,
    Modified,
    Renamed,
    Deleted,
    Conflict,
};

using GitStatusMap = std::unordered_map<std::wstring, GitStatus>;

inline std::wstring NormalizeGitPath(std::wstring path) {
    if (path.empty()) return {};
#ifdef _WIN32
    for (auto& ch : path)
        if (ch == L'/') ch = L'\\';
    path = std::filesystem::path(path).lexically_normal().wstring();
    while (path.size() > 3 && (path.back() == L'\\' || path.back() == L'/')) path.pop_back();
#else
    path = filedeck::platform::NormalizePath(path);
    while (path.size() > 1 && path.back() == L'/') path.pop_back();
#endif
    std::transform(path.begin(), path.end(), path.begin(), [](wchar_t ch) {
        return static_cast<wchar_t>(towlower(ch));
    });
    return path;
}

inline GitStatus MergeGitStatus(GitStatus a, GitStatus b) {
    auto rank = [](GitStatus status) {
        switch (status) {
        case GitStatus::Conflict: return 6;
        case GitStatus::Deleted: return 5;
        case GitStatus::Modified: return 4;
        case GitStatus::Renamed: return 3;
        case GitStatus::Added: return 2;
        case GitStatus::Untracked: return 1;
        default: return 0;
        }
    };
    return rank(b) > rank(a) ? b : a;
}

inline GitStatus GitStatusFromCode(std::wstring_view code) {
    if (code == L"??") return GitStatus::Untracked;
    if (code.find(L'U') != std::wstring_view::npos) return GitStatus::Conflict;
    if (code.find(L'D') != std::wstring_view::npos) return GitStatus::Deleted;
    if (code.find(L'R') != std::wstring_view::npos || code.find(L'C') != std::wstring_view::npos)
        return GitStatus::Renamed;
    if (code.find(L'A') != std::wstring_view::npos) return GitStatus::Added;
    if (code.find(L'M') != std::wstring_view::npos) return GitStatus::Modified;
    return GitStatus::None;
}

inline GitStatus GitStatusAt(const GitStatusMap& statuses, const std::wstring& path) {
    const auto it = statuses.find(NormalizeGitPath(path));
    return it == statuses.end() ? GitStatus::None : it->second;
}

} // namespace filedeck
