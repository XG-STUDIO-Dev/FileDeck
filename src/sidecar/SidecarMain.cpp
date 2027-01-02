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

#include <windows.h>
#include <shellapi.h>

#include "sidecar/SidecarJson.h"
#include "sidecar/SidecarServer.h"

#include <string>

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return 2;
    std::wstring pipe;
    std::wstring logPath;
    for (int i = 1; i < argc; ++i) {
        const std::wstring arg = argv[i];
        auto takeValue = [&](const wchar_t* prefix, std::wstring& target) {
            const size_t length = wcslen(prefix);
            if (arg == prefix) {
                if (i + 1 < argc) target = argv[++i];
            } else if (arg.rfind(prefix, 0) == 0 && arg.size() > length && arg[length] == L'=') {
                target = arg.substr(length + 1);
            }
        };
        takeValue(L"--pipe", pipe);
        takeValue(L"--log", logPath);
    }
    LocalFree(argv);
    if (pipe.empty()) return 2;
    return filedeck::sidecar::RunSidecar(filedeck::sidecar::Utf8FromWide(pipe),
                                         filedeck::sidecar::Utf8FromWide(logPath));
}
