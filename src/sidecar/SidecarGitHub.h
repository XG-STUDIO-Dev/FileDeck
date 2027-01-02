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

#include "sidecar/SidecarHttp.h"
#include "sidecar/SidecarProtocol.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace filedeck::sidecar {

struct GitHubLocation {
    std::string owner;
    std::string repo;
    std::string ref;
    std::string path;
};

struct GitHubPreview {
    int64_t size = 0;
    std::string text;
    std::string notice;
    bool downloadable = false;
    bool truncated = false;
};

struct GitHubListReply {
    std::string path;
    std::vector<ListEntry> entries;
    std::string detail;
    bool truncated = false;
    bool hasPreview = false;
    GitHubPreview preview;
};

bool ParseGitHubLocation(const std::string& value, GitHubLocation& out);
std::string MakeGitHubLocation(const GitHubLocation& location);
std::string GitHubPreviewJson(const GitHubPreview& preview);

bool GitHubList(const std::string& location, const std::shared_ptr<HttpCancel>& cancel, int timeoutMs,
                GitHubListReply& out, std::string& error, bool& cancelled);
bool GitHubDownload(const std::string& location, const std::shared_ptr<HttpCancel>& cancel, int timeoutMs,
                    const std::function<bool(std::string_view)>& send, std::string& error, bool& cancelled);

}  // namespace filedeck::sidecar
