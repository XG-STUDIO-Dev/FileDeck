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

#include "main/Diagnostics.h"

#include <windows.h>
#include <xgcore/xgcore.h>

namespace filedeck {

bool InstallDiagnostics(const std::wstring& dumpDir) {
    const auto id = xgsecure::RandomHex(8);
    xgcrash::Options options;
    // Core 按文件名排序轮换转储，时间必须排在随机会话 ID 前面。
    FILETIME time{};
    GetSystemTimeAsFileTime(&time);
    options.appName = L"FileDeck-" + std::to_wstring((uint64_t{time.dwHighDateTime} << 32) | time.dwLowDateTime);
    if (!id.empty()) options.appName += L"-" + std::wstring(id.begin(), id.end());
    options.dumpDir = dumpDir;
    if (!xgcrash::Install(options)) return false;

    std::string info = "FileDeck session=" + id + " Core=" + xgcore::VersionString();
    for (const auto& module : xgcore::Modules()) info += ' ' + module;
    OutputDebugStringA((info + '\n').c_str());
    return true;
}

}
