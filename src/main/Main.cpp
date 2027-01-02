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
#include "main/FileDrag.h"
#include "main/FileOperations.h"
#include "main/GitHubClone.h"
#include "main/GitHubPath.h"
#include "main/LocalDirectory.h"
#include "main/RemoteClient.h"
#include "main/ShellMenu.h"
#include "ui/Motion.h"
#include "ui/Workbench.h"

#include <windowsx.h>
#include <dwmapi.h>

#pragma comment(lib, "dwmapi.lib")
#include <imm.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wrl/client.h>
#include <xgcrash/xgcrash.h>
#include <xgsystem/xgsystem.h>
#include <xgwindow/xgwindow.h>
#include <xgui/Popup.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <optional>

namespace {

constexpr UINT listingReady = WM_APP + 1;
constexpr UINT operationReady = WM_APP + 2;
constexpr UINT menuReady = WM_APP + 3;
constexpr UINT iconsReady = WM_APP + 4;
constexpr UINT workbenchReady = WM_APP + 5;
constexpr UINT remoteReady = WM_APP + 6;
constexpr UINT drivesReady = WM_APP + 7;
constexpr UINT cloneReady = WM_APP + 8;
constexpr UINT idiAppIcon = 101;

std::wstring PickCloneDirectory(HWND owner) {
    using Microsoft::WRL::ComPtr;
    ComPtr<IFileOpenDialog> dialog;
    FILEOPENDIALOGOPTIONS flags{};
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog))) ||
        FAILED(dialog->GetOptions(&flags)) ||
        FAILED(dialog->SetOptions(flags | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | FOS_NOCHANGEDIR)))
        return {};
    dialog->SetTitle(L"选择克隆目录");
    ComPtr<IShellItem> item;
    PWSTR path = nullptr;
    if (FAILED(dialog->Show(owner)) || FAILED(dialog->GetResult(&item)) ||
        FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) return {};
    std::wstring result(path);
    CoTaskMemFree(path);
    return result;
}

struct RemoteTarget {
    uint32_t connId = 0;
    std::wstring remotePath;
};

std::optional<RemoteTarget> ParseRemotePath(const std::wstring& path) {
    if (!path.starts_with(L"sftp://")) return std::nullopt;
    const std::wstring_view rest = std::wstring_view(path).substr(7);
    const auto slash = rest.find(L'/');
    const std::wstring idText(rest.substr(0, slash));
    if (idText.empty()) return std::nullopt;
    wchar_t* end = nullptr;
    const unsigned long id = std::wcstoul(idText.c_str(), &end, 10);
    if (!end || *end != L'\0' || id == 0) return std::nullopt;
    std::wstring remote(slash == std::wstring_view::npos ? std::wstring_view() : rest.substr(slash + 1));
    while (!remote.empty() && remote.front() == L'/') remote.erase(remote.begin());
    while (!remote.empty() && remote.back() == L'/') remote.pop_back();
    if (remote.empty()) remote = L".";
    return RemoteTarget{static_cast<uint32_t>(id), std::move(remote)};
}

int KeyModifiers() {
    int modifiers = 0;
    if (GetKeyState(VK_CONTROL) < 0) modifiers |= filedeck::shortcut::Ctrl;
    if (GetKeyState(VK_MENU) < 0) modifiers |= filedeck::shortcut::Alt;
    if (GetKeyState(VK_SHIFT) < 0) modifiers |= filedeck::shortcut::Shift;
    return modifiers;
}

std::wstring ImeText(HIMC context, DWORD part) {
    const LONG bytes = ImmGetCompositionStringW(context, part, nullptr, 0);
    if (bytes <= 0 || bytes % sizeof(wchar_t)) return {};
    std::wstring text(bytes / sizeof(wchar_t), L'\0');
    if (ImmGetCompositionStringW(context, part, text.data(), bytes) != bytes) return {};
    return text;
}

class Window {
public:
    explicit Window(HWND hwnd)
        : hwnd_(hwnd), directory_([hwnd] { PostMessageW(hwnd, listingReady, 0, 0); }),
          rightDirectory_([hwnd] { PostMessageW(hwnd, listingReady, 1, 0); }),
          drives_([hwnd] { PostMessageW(hwnd, drivesReady, 0, 0); }),
          operations_([hwnd] { PostMessageW(hwnd, operationReady, 0, 0); }, hwnd),
          shellMenu_(hwnd, menuReady),
          icons_([hwnd] { PostMessageW(hwnd, iconsReady, 0, 0); }),
          remote_([hwnd] { PostMessageW(hwnd, remoteReady, 0, 0); }),
          view_([this](std::wstring path) { OpenPane(false, std::move(path)); },
                [hwnd] { DestroyWindow(hwnd); },
                [this](filedeck::FileOperationRequest request) {
                    operations_.Enqueue(std::move(request));
                },
                {}, &icons_, [hwnd] { PostMessageW(hwnd, workbenchReady, 0, 0); },
                      [this](std::wstring host, int port, std::wstring user, std::wstring password) {
                          remote_.Connect(host, port, user, password);
                      },
                      [this](uint32_t connId) { remote_.Disconnect(connId); },
                      [this](std::wstring source, std::wstring directory) {
                          return remote_.GitHubDownload(source, directory);
                      }) {
        view_.SetThemeNotification([hwnd](bool dark) { xgwindow::SetDarkTitleBar(hwnd, dark); });
        view_.SetCloneHooks([hwnd] { return PickCloneDirectory(hwnd); },
            [this, hwnd](filedeck::CloneRequest request) {
                clone_.Start(std::move(request), [hwnd] { PostMessageW(hwnd, cloneReady, 0, 0); });
            }, [this] { clone_.Cancel(); });
        view_.SetShellMenu([this](filedeck::ShellRequest request) {
            request.shift = GetKeyState(VK_SHIFT) < 0;
            request.ctrl = GetKeyState(VK_CONTROL) < 0;
            if (request.kind == filedeck::ShellRequest::Choose) {
                const auto anchor = view_.MenuAnchor();
                const float scale = renderer_->Scale();
                request.screen = {std::lround(anchor.x * scale), std::lround(anchor.y * scale)};
                ClientToScreen(hwnd_, &request.screen);
            }
            shellMenu_.Post(std::move(request));
        });
    }

    void PrewarmShellMenu() { shellMenu_.Prewarm(); }

    bool Init() {
        if (!renderer_->InitWindow(hwnd_, true)) {
            renderer_ = std::make_unique<xgui::Renderer>();
            if (!renderer_->InitWindow(hwnd_, false)) return false;
        }
        xgui::PopupHost::Instance().Attach(renderer_.get(), renderer_->ClientRect());
        xgui::PopupHost::Instance().SetInvalidateHook([this](xgui::Rect dirty) {
            Invalidate(dirty);
            Animate();
        });
        Theme();
        xgwindow::SetRoundedCorners(hwnd_, xgwindow::CornerPreference::Round);
        MARGINS margins{0, 0, 1, 0};
        DwmExtendFrameIntoClientArea(hwnd_, &margins);
        SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        xgui::Control::SetDirtyHook([this](xgui::Control* control) {
            if (view_.NeedsLayout()) {
                InvalidateRect(hwnd_, nullptr, FALSE);
                return;
            }
            while (control->Parent()) control = control->Parent();
            Invalidate(control->DamageBounds(*renderer_).Inflate(3));
        });
        int argc = 0;
        auto args = CommandLineToArgvW(GetCommandLineW(), &argc);
        view_.OpenFolders(args && argc > 1 ? args[1] : L"",
                          [this](std::wstring path) { OpenPane(true, std::move(path)); });
        drives_.Open(filedeck::kComputerPath);
        LocalFree(args);
        auto target = filedeck::CreateFileDropTarget(hwnd_, view_, *renderer_);
        dropRegistered_ = target && SUCCEEDED(RegisterDragDrop(hwnd_, target.Get()));
        if (!dropRegistered_) OutputDebugStringW(L"FileDeck: OLE drop target unavailable\n");
        return true;
    }

    ~Window() {
        xgui::PopupHost::Instance().CloseAll();
        xgui::PopupHost::Instance().SetInvalidateHook({});
        xgui::PopupHost::Instance().Attach(nullptr, {});
        xgui::Control::SetDirtyHook({});
    }

    LRESULT Message(UINT msg, WPARAM wp, LPARAM lp) {
        const float scale = renderer_->Scale();
        const xgui::Point p(GET_X_LPARAM(lp) / scale, GET_Y_LPARAM(lp) / scale);
        switch (msg) {
        case cloneReady:
            if (auto update = clone_.Take()) view_.SetCloneUpdate(std::move(*update));
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        case menuReady:
            for (auto& update : shellMenu_.Take()) view_.UpdateMenu(std::move(update));
            InvalidateRect(hwnd_, nullptr, FALSE);
            Animate();
            return 0;
        case iconsReady:
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        case workbenchReady:
            if (auto dirty = view_.Tick(0.f); !dirty.Empty()) Invalidate(dirty);
            return 0;
        case remoteReady: {
            for (const auto& event : remote_.TakeEvents())
                if (!event.error.empty()) view_.SetRemoteFailure(event.target, event.error);
            view_.SetRemoteConnections(remote_.Connections());
            for (auto& result : remote_.TakeListings()) {
                const bool right = result.ticket == remoteTickets_[1];
                if (!result.ticket || result.ticket != remoteTickets_[right]) continue;
                remoteTickets_[right] = 0;
                if (result.cancelled) continue;
                auto listing = std::make_shared<filedeck::Listing>();
                listing->path = result.path;
                listing->rows = std::move(result.rows);
                listing->preview = std::move(result.preview);
                listing->complete = result.complete || !result.error.empty();
                listing->detail = result.error.empty() ? result.detail : result.error;
                if (!result.error.empty()) listing->error = 1;
                view_.ShowPane(std::move(listing), right);
            }
            for (const auto& result : remote_.TakeGitHubDownloads())
                view_.SetGitHubDownloadResult(result);
            InvalidateRect(hwnd_, nullptr, FALSE);
            Animate();
            return 0;
        }
        case WM_DEVICECHANGE:
            drives_.Open(filedeck::kComputerPath);
            break;
        case drivesReady:
            if (auto snapshot = drives_.Take()) {
                view_.SetDrives(std::move(snapshot));
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        case listingReady:
            if (auto snapshot = (wp ? rightDirectory_ : directory_).Take()) {
                view_.ShowPane(std::move(snapshot), wp != 0);
                InvalidateRect(hwnd_, nullptr, FALSE);
                if (view_.FocusedInput()) Animate();
            }
            return 0;
        case operationReady:
            for (const auto& result : operations_.Take()) view_.OperationFinished(result);
            InvalidateRect(hwnd_, nullptr, FALSE);
            Animate();
            return 0;
        case WM_THEMECHANGED:
        case WM_SETTINGCHANGE:
            Theme();
            return 0;
        case WM_DPICHANGED: {
            const auto& r = *reinterpret_cast<RECT*>(lp);
            SetWindowPos(hwnd_, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top,
                         SWP_NOACTIVATE | SWP_NOZORDER);
            Resize();
            return 0;
        }
        case WM_SIZE:
            if (wp != SIZE_MINIMIZED) {
                view_.SetWindowMaximized(wp == SIZE_MAXIMIZED);
                Resize();
                Animate();
            }
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT paint{};
            BeginPaint(hwnd_, &paint);
            const auto& r = paint.rcPaint;
            if (!IsRectEmpty(&r)) {
                view_.Draw(*renderer_, xgui::Rect::LTRB(r.left / scale, r.top / scale,
                                                       r.right / scale, r.bottom / scale));
                renderer_->Present();
            }
            EndPaint(hwnd_, &paint);
            return 0;
        }
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:
            if (xgui::PopupHost::Instance().Key(static_cast<int>(wp))) {
                Animate();
                return 0;
            }
            if (view_.KeyDown(static_cast<int>(wp), KeyModifiers())) {
                if (wp == VK_ESCAPE && GetCapture() == hwnd_) ReleaseCapture();
                Animate();
                return 0;
            }
            break;
        case WM_CHAR:
            if (xgui::PopupHost::Instance().Char(static_cast<wchar_t>(wp))) return 0;
            view_.Char(static_cast<wchar_t>(wp));
            Animate();
            return 0;
        case WM_IME_STARTCOMPOSITION:
        case WM_IME_COMPOSITION:
        case WM_IME_ENDCOMPOSITION:
            if (auto* input = view_.FocusedInput()) {
                Ime(*input, msg, lp);
                return 0;
            }
            break;
        case WM_NCMOUSEMOVE: {
            TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE | TME_NONCLIENT, hwnd_, 0};
            TrackMouseEvent(&track);
            const int btn = wp == HTMINBUTTON ? 1 : wp == HTMAXBUTTON ? 2 : wp == HTCLOSE ? 3 : 0;
            view_.SetCaptionHot(btn);
            Animate();
            if (btn) return 0;
            break;
        }
        case WM_NCMOUSELEAVE:
            view_.SetCaptionHot(0);
            Animate();
            return 0;
        case WM_NCRBUTTONUP:
            if (wp == HTCAPTION || wp == HTSYSMENU) {
                SystemMenu(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
                return 0;
            }
            break;
        case WM_MOUSEMOVE: {
            view_.SetCaptionHot(0);
            TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, hwnd_, 0};
            TrackMouseEvent(&track);
            if (xgui::PopupHost::Instance().PointerMove(p) || xgui::PopupHost::Instance().ModalBlocking()) {
                Animate();
                return 0;
            }
            if ((wp & MK_LBUTTON) && GetCapture() == hwnd_) {
                if (auto paths = view_.TakeFileDrag(p); !paths.empty()) {
                    ReleaseCapture();
                    if (auto data = filedeck::CreateFileDragData(paths)) {
                        DWORD effect = DROPEFFECT_NONE;
                        if (SHDoDragDrop(hwnd_, data.Get(), nullptr, DROPEFFECT_COPY | DROPEFFECT_MOVE, &effect)
                            == DRAGDROP_S_DROP) view_.FileDragFinished();
                    }
                    InvalidateRect(hwnd_, nullptr, FALSE);
                    Animate();
                    return 0;
                }
            }
            view_.Move(p);
            Animate();
            return 0;
        }
        case WM_SETCURSOR: {
            if (LOWORD(lp) != HTCLIENT) break;
            const auto cursor = view_.Cursor();
            SetCursor(LoadCursorW(nullptr, cursor == 4 ? IDC_SIZENS : cursor == 3 ? IDC_SIZEWE :
                                  cursor == 2 ? IDC_IBEAM : cursor == 1 ? IDC_HAND : IDC_ARROW));
            return TRUE;
        }
        case WM_MOUSELEAVE:
            view_.SetCaptionHot(0);
            if (GetCapture() == hwnd_) return 0;
            xgui::PopupHost::Instance().PointerMove({-1, -1});
            view_.Move({-1, -1});
            Animate();
            return 0;
        case WM_CONTEXTMENU: {
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            if (pt.x == -1 && pt.y == -1) {
                if (!view_.ContextMenu()) break;
            } else {
                ScreenToClient(hwnd_, &pt);
                if (!view_.ContextMenu(xgui::Point{pt.x / scale, pt.y / scale})) break;
            }
            Animate();
            return 0;
        }
        case WM_LBUTTONDBLCLK:
        case WM_LBUTTONDOWN:
            SetFocus(hwnd_);
            if (xgui::PopupHost::Instance().PointerDown(p, view_.HitTest(p))) {
                Animate();
                return 0;
            }
            SetCapture(hwnd_);
            view_.Press(p, msg == WM_LBUTTONDBLCLK, KeyModifiers());
            Animate();
            return 0;
        case WM_LBUTTONUP:
            if (xgui::PopupHost::Instance().PointerUp(p)) {
                Animate();
                return 0;
            }
            view_.Release(p);
            if (GetCapture() == hwnd_) ReleaseCapture();
            Animate();
            return 0;
        case WM_CAPTURECHANGED:
        case WM_CANCELMODE:
            view_.CancelPointer();
            if (msg == WM_CANCELMODE && GetCapture() == hwnd_) ReleaseCapture();
            Animate();
            return 0;
        case WM_KILLFOCUS:
            view_.Blur();
            if (GetCapture() == hwnd_) ReleaseCapture();
            Animate();
            return 0;
        case WM_MOUSEWHEEL: {
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ScreenToClient(hwnd_, &pt);
            const xgui::Point point{pt.x / scale, pt.y / scale};
            if (xgui::PopupHost::Instance().Wheel(point, GET_WHEEL_DELTA_WPARAM(wp) / 120.f) ||
                (!xgui::PopupHost::Instance().ModalBlocking() &&
                 view_.Wheel(point, GET_WHEEL_DELTA_WPARAM(wp) / 120.f)))
                Animate();
            return 0;
        }
        case WM_TIMER:
            if (wp != 1 || !timerMs_) break;
            {
                // WM_TIMER 的实际间隔可能长于请求值，按经过时间推进动画。
                const auto now = Clock::now();
                const float elapsed = std::chrono::duration<float>(now - lastTick_).count();
                lastTick_ = now;
                const float seconds = timerMs_ == 500 ? .5f : std::min(elapsed, .1f);
                bool moving = false;
                if (auto dirty = view_.Tick(seconds); !dirty.Empty()) {
                    Invalidate(dirty);
                    moving = true;
                }
                if (xgui::PopupHost::Instance().Tick(view_.AnimationsEnabled() ? seconds : filedeck::kFinishMotionSeconds)) {
                    Invalidate(xgui::PopupHost::Instance().Damage());
                    moving = true;
                }
                if (!moving) Animate(view_.TooltipPending() ? 80 : view_.FocusedInput() ? 500 : 0);
            }
            return 0;
        case WM_DESTROY:
            if (dropRegistered_) RevokeDragDrop(hwnd_);
            view_.SaveLayout();
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(hwnd_, msg, wp, lp);
    }

    int HitTestFrame(LPARAM lp) const {
        POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        ScreenToClient(hwnd_, &pt);
        RECT rc{};
        GetClientRect(hwnd_, &rc);
        if (!IsZoomed(hwnd_)) {
            const int edge = 5;
            const bool left = pt.x >= 0 && pt.x < edge;
            const bool right = pt.x < rc.right && pt.x >= rc.right - edge;
            const bool top = pt.y >= 0 && pt.y < edge;
            const bool bottom = pt.y < rc.bottom && pt.y >= rc.bottom - edge;
            if (top && left) return HTTOPLEFT;
            if (top && right) return HTTOPRIGHT;
            if (bottom && left) return HTBOTTOMLEFT;
            if (bottom && right) return HTBOTTOMRIGHT;
            if (left) return HTLEFT;
            if (right) return HTRIGHT;
            if (top) return HTTOP;
            if (bottom) return HTBOTTOM;
        }
        const float scale = renderer_->Scale();
        const xgui::Point p(pt.x / scale, pt.y / scale);
        for (int id = 1; id <= 3; ++id)
            if (view_.CaptionButtonRect(id).Contains(p))
                return id == 1 ? HTMINBUTTON : id == 2 ? HTMAXBUTTON : HTCLOSE;
        if (view_.CaptionRect().Contains(p)) return HTCAPTION;
        return HTCLIENT;
    }

private:
    void OpenPane(bool right, std::wstring path) {
        auto& local = right ? rightDirectory_ : directory_;
        auto& ticket = remoteTickets_[right];
        if (ticket) {
            remote_.CancelList(ticket);
            ticket = 0;
        }
        if (filedeck::IsGitHubPath(path)) {
            local.Open({});
            ticket = remote_.GitHubList(path);
        } else if (auto target = ParseRemotePath(path)) {
            local.Open({});
            std::wstring display = L"sftp://" + std::to_wstring(target->connId) + L"/";
            if (target->remotePath != L".") display += target->remotePath;
            ticket = remote_.List(target->connId, target->remotePath, display);
        } else {
            local.Open(std::move(path));
        }
    }

    void SystemMenu(int screenX, int screenY) {
        HMENU menu = GetSystemMenu(hwnd_, FALSE);
        if (!menu) return;
        const UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_LEFTBUTTON, screenX, screenY, 0, hwnd_, nullptr);
        if (cmd) PostMessageW(hwnd_, WM_SYSCOMMAND, cmd, 0);
    }
    void Ime(xgui::Input& input, UINT msg, LPARAM flags) {
        if (msg == WM_IME_ENDCOMPOSITION) input.SetComposition({});
        else if (auto context = ImmGetContext(hwnd_)) {
            if (msg == WM_IME_COMPOSITION) {
                if (flags & GCS_RESULTSTR) input.CommitText(ImeText(context, GCS_RESULTSTR));
                if (flags & GCS_COMPSTR) input.SetComposition(ImeText(context, GCS_COMPSTR));
            }
            const auto caret = input.CaretRect();
            const float scale = renderer_->Scale();
            CANDIDATEFORM candidate{};
            candidate.dwStyle = CFS_CANDIDATEPOS;
            candidate.ptCurrentPos = {std::lround(caret.x * scale), std::lround(caret.B() * scale)};
            ImmSetCandidateWindow(context, &candidate);
            ImmReleaseContext(hwnd_, context);
        }
        input.Invalidate();
        Animate();
    }

    void Animate(UINT interval = 16) {
        if (timerMs_ == interval) return;
        if (!interval) KillTimer(hwnd_, 1);
        lastTick_ = Clock::now();
        timerMs_ = interval && SetTimer(hwnd_, 1, interval, nullptr) ? interval : 0;
    }

    void Invalidate(xgui::Rect rect) {
        const float s = renderer_->Scale();
        RECT dirty{static_cast<LONG>(std::floor(rect.x * s)), static_cast<LONG>(std::floor(rect.y * s)),
                   static_cast<LONG>(std::ceil(rect.R() * s)), static_cast<LONG>(std::ceil(rect.B() * s))};
        InvalidateRect(hwnd_, &dirty, FALSE);
    }

    void Theme() {
        const bool dark = xgsystem::AppsMode() == xgsystem::Mode::Dark;
        view_.SetSystemDark(dark);
        xgwindow::SetDarkTitleBar(hwnd_, view_.Dark());
        InvalidateRect(hwnd_, nullptr, FALSE);
    }

    void Resize() {
        RECT rc{};
        GetClientRect(hwnd_, &rc);
        renderer_->Resize(rc.right, rc.bottom, static_cast<float>(GetDpiForWindow(hwnd_)));
        xgui::PopupHost::Instance().Attach(renderer_.get(), renderer_->ClientRect());
        InvalidateRect(hwnd_, nullptr, FALSE);
    }

    HWND hwnd_;
    filedeck::LocalDirectory directory_, rightDirectory_, drives_;
    filedeck::FileOperationQueue operations_;
    filedeck::ShellMenu shellMenu_;
    filedeck::ShellIcons icons_;
    filedeck::RemoteClient remote_;
    filedeck::CloneTask clone_;
    filedeck::Workbench view_;
    std::unique_ptr<xgui::Renderer> renderer_ = std::make_unique<xgui::Renderer>();
    using Clock = std::chrono::steady_clock;
    Clock::time_point lastTick_;
    UINT timerMs_ = 0;
    bool dropRegistered_ = false;
    uint64_t remoteTickets_[2]{};
};

LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_GETMINMAXINFO) {
        const int dpi = GetDpiForWindow(hwnd);
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
        mmi->ptMinTrackSize = {MulDiv(720, dpi, 96), MulDiv(460, dpi, 96)};
        MONITORINFO mi{sizeof(mi)};
        if (GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &mi)) {
            mmi->ptMaxPosition = {mi.rcWork.left - mi.rcMonitor.left, mi.rcWork.top - mi.rcMonitor.top};
            mmi->ptMaxSize = {mi.rcWork.right - mi.rcWork.left, mi.rcWork.bottom - mi.rcWork.top};
        }
        return 0;
    }
    if (msg == WM_NCCALCSIZE && wp) {
        if (IsZoomed(hwnd)) {
            MONITORINFO mi{sizeof(mi)};
            if (GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &mi))
                reinterpret_cast<NCCALCSIZE_PARAMS*>(lp)->rgrc[0] = mi.rcWork;
        }
        return 0;
    }
    auto* window = reinterpret_cast<Window*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCLBUTTONDOWN || msg == WM_NCLBUTTONUP) {
        const bool captionBtn = wp == HTMINBUTTON || wp == HTMAXBUTTON || wp == HTCLOSE;
        if (captionBtn) {
            if (msg == WM_NCLBUTTONUP && window) {
                if (wp == HTMINBUTTON) ShowWindow(hwnd, SW_MINIMIZE);
                else if (wp == HTMAXBUTTON) ShowWindow(hwnd, IsZoomed(hwnd) ? SW_RESTORE : SW_MAXIMIZE);
                else PostMessageW(hwnd, WM_CLOSE, 0, 0);
            }
            return 0;
        }
    }
    if (msg == WM_NCHITTEST) {
        if (!window) return DefWindowProcW(hwnd, msg, wp, lp);
        const int hit = window->HitTestFrame(lp);
        if (hit != HTCLIENT) return hit;
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    return window ? window->Message(msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
}

int Run(HINSTANCE instance, int show) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = WindowProc;
    wc.hInstance = instance;
    wc.lpszClassName = L"XGStudio.Anvil.FileDeck";
    wc.hIcon = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(idiAppIcon), IMAGE_ICON, 0, 0,
                                             LR_DEFAULTSIZE | LR_SHARED));
    wc.hIconSm = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(idiAppIcon), IMAGE_ICON,
                                               GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    if (!RegisterClassExW(&wc)) return 1;
    auto hwnd = CreateWindowExW(0, wc.lpszClassName, L"Anvil FileDeck",
                                WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 1320, 800,
                                nullptr, nullptr, instance, nullptr);
    if (!hwnd) return 1;
    Window window(hwnd);
    window.PrewarmShellMenu();
    if (!window.Init()) {
        DestroyWindow(hwnd);
        return 1;
    }
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&window));
    ShowWindow(hwnd, show);
    UpdateWindow(hwnd);
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}

}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    xgsystem::EnablePerMonitorDpi();
    if (FAILED(OleInitialize(nullptr))) return 1;
    std::jthread diagnostics([] {
        const auto hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (!filedeck::InstallDiagnostics()) OutputDebugStringW(L"FileDeck: diagnostics unavailable\n");
        if (SUCCEEDED(hr)) CoUninitialize();
    });
    const int result = Run(instance, show);
    diagnostics.join();
    xgcrash::Shutdown();
    OleUninitialize();
    return result;
}
