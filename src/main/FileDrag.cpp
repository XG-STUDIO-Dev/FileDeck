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

#include "main/FileDrag.h"
#include "ui/Workbench.h"

#include <shlobj.h>
#include <wrl/implements.h>

#include <string_view>

namespace filedeck {
namespace {

using namespace Microsoft::WRL;
using Path = std::wstring_view;

bool Same(Path a, Path b) {
    return a.size() == b.size() &&
           CompareStringOrdinal(a.data(), int(a.size()), b.data(), int(b.size()), TRUE) == CSTR_EQUAL;
}

Path Root(Path path) {
    if (path.size() >= 3 && path[1] == L':' && path[2] == L'\\' &&
        ((path[0] >= L'A' && path[0] <= L'Z') || (path[0] >= L'a' && path[0] <= L'z')))
        return path.substr(0, 2);
    if (!path.starts_with(L"\\\\") || path.starts_with(L"\\\\?\\") || path.starts_with(L"\\\\.\\")) return {};
    const auto host = path.find(L'\\', 2);
    if (host == path.npos || host <= 2 || host + 1 >= path.size() || path[host + 1] == L'\\') return {};
    return path.substr(0, path.find(L'\\', host + 1));
}

bool ValidPath(Path path, bool source) {
    const auto root = Root(path);
    if (root.empty() || path.find_first_of(L"/:*?\"<>|", root.size()) != path.npos) return false;
    if (source && (path.size() <= root.size() + 1 || path.back() == L'\\')) return false;
    for (size_t pos = root.size() + 1; pos < path.size();) {
        const auto end = path.find(L'\\', pos);
        const auto name = path.substr(pos, end - pos);
        if (name.empty() || name.back() == L'.' || name.back() == L' ') return false;
        if (end == path.npos) break;
        pos = end + 1;
    }
    return true;
}

// 一次线性读取整个 Unicode 文件列表，避免按索引反复从头扫描大选区。
std::vector<std::wstring> ReadPaths(IDataObject* object) {
    FORMATETC format{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    STGMEDIUM data{};
    if (!object || FAILED(object->GetData(&format, &data))) return {};
    struct Release {
        STGMEDIUM& data;
        ~Release() { ReleaseStgMedium(&data); }
    } release{data};
    if (data.tymed != TYMED_HGLOBAL || !data.hGlobal) return {};
    const auto bytes = GlobalSize(data.hGlobal);
    if (bytes < sizeof(DROPFILES)) return {};
    const auto* drop = static_cast<const DROPFILES*>(GlobalLock(data.hGlobal));
    if (!drop) return {};
    struct Unlock {
        HGLOBAL memory;
        ~Unlock() { GlobalUnlock(memory); }
    } unlock{data.hGlobal};
    if (!drop->fWide || drop->pFiles < sizeof(DROPFILES) || drop->pFiles >= bytes ||
        drop->pFiles % sizeof(wchar_t)) return {};
    const auto* first = reinterpret_cast<const BYTE*>(drop) + drop->pFiles;
    Path names(reinterpret_cast<const wchar_t*>(first), (bytes - drop->pFiles) / sizeof(wchar_t));
    std::vector<std::wstring> paths;
    while (!names.empty() && names.front()) {
        const auto length = names.find(L'\0');
        if (length == names.npos || length > 32767 || !ValidPath(names.substr(0, length), true)) return {};
        paths.emplace_back(names.substr(0, length));
        names.remove_prefix(length + 1);
    }
    if (names.empty()) return {};
    return paths;
}

DWORD DefaultEffect(const std::vector<std::wstring>& paths, Path target) {
    if (paths.empty() || !ValidPath(target, false)) return DROPEFFECT_NONE;
    const auto root = Root(target);
    if (target.ends_with(L'\\')) target.remove_suffix(1);
    bool sameVolume = true;
    for (Path path : paths) {
        if (!ValidPath(path, true)) return DROPEFFECT_NONE;
        if (Same(path.substr(0, path.rfind(L'\\')), target)) return DROPEFFECT_NONE;
        if (target.size() >= path.size() && Same(target.substr(0, path.size()), path) &&
            (target.size() == path.size() || target[path.size()] == L'\\')) return DROPEFFECT_NONE;
        if (!Same(root, Root(path))) sameVolume = false;
    }
    return sameVolume ? DROPEFFECT_MOVE : DROPEFFECT_COPY;
}

DWORD ChooseEffect(DWORD preferred, DWORD keys, DWORD allowed) {
    const bool copy = keys & MK_CONTROL, move = keys & MK_SHIFT;
    if (!preferred || (copy && move) || (keys & (MK_ALT | MK_RBUTTON))) return DROPEFFECT_NONE;
    if (copy) return allowed & DROPEFFECT_COPY;
    if (move) return allowed & DROPEFFECT_MOVE;
    if (allowed & preferred) return preferred;
    return allowed & DROPEFFECT_COPY;
}

void MarkOptimizedMove(IDataObject* object) {
    // IFileOperation 负责移动。即使后台操作失败，源应用也不能再删除原件。
    FORMATETC format{static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_PERFORMEDDROPEFFECT)),
                     nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    STGMEDIUM data{TYMED_HGLOBAL};
    data.hGlobal = GlobalAlloc(GHND, sizeof(DWORD)); // DROPEFFECT_NONE
    if (data.hGlobal && FAILED(object->SetData(&format, &data, TRUE))) ReleaseStgMedium(&data);
}

class FileDropTarget final : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IDropTarget> {
public:
    FileDropTarget(HWND hwnd, Workbench& view, xgui::Renderer& renderer)
        : hwnd_(hwnd), view_(view), renderer_(renderer) {}

    IFACEMETHODIMP DragEnter(IDataObject* object, DWORD keys, POINTL point, DWORD* effect) override {
        paths_ = keys & MK_RBUTTON ? std::vector<std::wstring>{} : ReadPaths(object);
        allowed_ = *effect;
        directory_.clear();
        preferred_ = DROPEFFECT_NONE;
        return DragOver(keys, point, effect);
    }

    IFACEMETHODIMP DragOver(DWORD keys, POINTL point, DWORD* effect) override {
        const auto hit = Hit(point);
        if (hit.directory != directory_) {
            directory_ = hit.directory;
            preferred_ = DefaultEffect(paths_, directory_);
        }
        *effect = ChooseEffect(preferred_, keys, *effect & allowed_);
        accepted_ = *effect != DROPEFFECT_NONE;
        if (view_.PreviewDrop(*effect ? hit : FileDropLocation{}, paths_.size(), *effect == DROPEFFECT_MOVE))
            InvalidateRect(hwnd_, nullptr, FALSE);
        return S_OK;
    }

    IFACEMETHODIMP DragLeave() override {
        paths_.clear();
        directory_.clear();
        preferred_ = DROPEFFECT_NONE;
        accepted_ = false;
        if (view_.PreviewDrop({}, 0, false)) InvalidateRect(hwnd_, nullptr, FALSE);
        return S_OK;
    }

    IFACEMETHODIMP Drop(IDataObject* object, DWORD keys, POINTL point, DWORD* effect) override {
        const auto hit = Hit(point);
        const auto selected = ChooseEffect(preferred_, keys, *effect & allowed_);
        *effect = DROPEFFECT_NONE;
        // 目录监听可能在最后一次 DragOver 后改变鼠标下的行。
        if (object && accepted_ && selected && hit.directory == directory_) {
            const bool move = selected == DROPEFFECT_MOVE;
            view_.DropFiles(std::move(directory_), std::move(paths_), move);
            if (move) MarkOptimizedMove(object);
            else *effect = DROPEFFECT_COPY;
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return DragLeave();
    }

private:
    FileDropLocation Hit(POINTL point) const {
        POINT p{point.x, point.y};
        if (paths_.empty() || !ScreenToClient(hwnd_, &p)) return {};
        return view_.DropAt({p.x / renderer_.Scale(), p.y / renderer_.Scale()});
    }

    HWND hwnd_;
    Workbench& view_;
    xgui::Renderer& renderer_;
    std::vector<std::wstring> paths_;
    std::wstring directory_;
    DWORD allowed_ = 0, preferred_ = DROPEFFECT_NONE;
    bool accepted_ = false;
};

}

bool ValidTransfer(const std::vector<std::wstring>& paths, std::wstring_view directory) {
    return DefaultEffect(paths, directory) != DROPEFFECT_NONE;
}

Microsoft::WRL::ComPtr<IDropTarget> CreateFileDropTarget(HWND window, Workbench& view, xgui::Renderer& renderer) {
    return Microsoft::WRL::Make<FileDropTarget>(window, view, renderer);
}

}
