#pragma once

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>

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
    for (auto& ch : path)
        if (ch == L'/') ch = L'\\';
    path = std::filesystem::path(path).lexically_normal().wstring();
    while (path.size() > 3 && (path.back() == L'\\' || path.back() == L'/')) path.pop_back();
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
