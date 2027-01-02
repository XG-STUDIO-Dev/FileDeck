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
