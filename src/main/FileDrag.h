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

#ifdef _WIN32
#include <windows.h>
#include <ole2.h>
#include <wrl/client.h>
#endif

#include <string>
#include <string_view>
#include <vector>

namespace xgui { class Renderer; }

namespace filedeck {

class Workbench;

bool ValidTransfer(const std::vector<std::wstring>& paths, std::wstring_view directory);
#ifdef _WIN32
Microsoft::WRL::ComPtr<IDataObject> CreateFileDragData(const std::vector<std::wstring>& paths);
Microsoft::WRL::ComPtr<IDropTarget> CreateFileDropTarget(HWND window, Workbench& view, xgui::Renderer& renderer);
#endif

}
