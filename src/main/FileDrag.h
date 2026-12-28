#pragma once

#include <windows.h>
#include <ole2.h>
#include <wrl/client.h>

#include <string>
#include <string_view>
#include <vector>

namespace xgui { class Renderer; }

namespace filedeck {

class Workbench;

bool ValidTransfer(const std::vector<std::wstring>& paths, std::wstring_view directory);
Microsoft::WRL::ComPtr<IDataObject> CreateFileDragData(const std::vector<std::wstring>& paths);
Microsoft::WRL::ComPtr<IDropTarget> CreateFileDropTarget(HWND window, Workbench& view, xgui::Renderer& renderer);

}
