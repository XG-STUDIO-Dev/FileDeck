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

#include <functional>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

namespace filedeck {

struct CloneRequest {
    std::wstring repository;
    std::wstring directory;
    bool mirrors = true;
};

struct CloneUpdate {
    std::wstring message;
    std::wstring path;
    bool finished = false;
    bool unverified = false;
    std::wstring measurements;
    int percent = -1;
};

using CloneReport = std::function<void(CloneUpdate)>;
void CloneGitHub(const CloneRequest& request, std::stop_token stop, const CloneReport& report);

class CloneTask {
public:
    void Start(CloneRequest request, std::function<void()> notify);
    void Cancel() { worker_.request_stop(); }
    std::optional<CloneUpdate> Take();

private:
    std::mutex mutex_;
    std::optional<CloneUpdate> latest_;
    std::jthread worker_;
};

namespace clone_detail {
struct Source {
    std::wstring label;
    std::string url;
};
// 测试可替换传输端点；生产入口只从仓库名生成固定的 HTTPS 地址。
CloneUpdate CloneFromSources(const CloneRequest& request, const std::vector<Source>& sources,
                             std::stop_token stop, const CloneReport& report);
}

}
