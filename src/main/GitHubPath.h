#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace filedeck {

struct GitHubLocation {
    std::wstring owner;
    std::wstring repo;
    std::wstring ref;
    std::wstring path;
};

// github://owner/repo@ref/path 的各段按 UTF-8 转义，分支名中的斜杠属于引用。
std::wstring MakeGitHubPath(std::wstring_view owner, std::wstring_view repo, std::wstring_view ref = {},
                            std::wstring_view path = {});
bool ParseGitHubPath(std::wstring_view value, GitHubLocation& out);
std::optional<std::wstring> ParseGitHubInput(std::wstring_view value);
std::wstring GitHubJoin(std::wstring_view base, std::wstring_view name);
std::wstring GitHubLeaf(std::wstring_view value);
std::vector<std::wstring> GitHubPathParts(std::wstring_view value);
bool IsGitHubPath(std::wstring_view value);
std::wstring DefaultCloneDirectory();
std::wstring CloneRepositoryName(std::wstring_view input);

} // namespace filedeck
