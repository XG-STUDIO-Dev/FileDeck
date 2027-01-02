// Copyright 2026 XGstudio
// SPDX-License-Identifier: Apache-2.0
//
// Qt 6 widget host for the native Linux FileDeck application.

#include "main/Diagnostics.h"
#include "main/FileDrag.h"
#include "main/FileOperations.h"
#include "main/GitHubClone.h"
#include "main/GitHubPath.h"
#include "main/LocalDirectory.h"
#include "main/RemoteClient.h"
#include "main/ShellIcons.h"
#include "main/ShellMenu.h"
#include "ui/ActionRegistry.h"
#include "ui/Workbench.h"

#include "linux/Compat.h"
#include "linux/Platform.h"

#include <xgui/Popup.h>
#include <xgui/Renderer.h>

#include <QApplication>
#include <QClipboard>
#include <QContextMenuEvent>
#include <QDrag>
#include <QDragEnterEvent>
#include <QDragLeaveEvent>
#include <QDragMoveEvent>
#include <QDropEvent>
#include <QElapsedTimer>
#include <QFileDialog>
#include <QFileInfo>
#include <QFocusEvent>
#include <QGuiApplication>
#include <QIcon>
#include <QInputMethod>
#include <QInputMethodEvent>
#include <QKeyEvent>
#include <QMimeData>
#include <QMouseEvent>
#include <QPainter>
#include <QPalette>
#include <QResizeEvent>
#include <QStyleHints>
#include <QTimer>
#include <QUrl>
#include <QVariant>
#include <QWheelEvent>
#include <QWindow>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <utility>
#include <vector>

namespace {

using filedeck::FileOperationRequest;
using filedeck::FileOperationResult;
using filedeck::FileOperationKind;
using filedeck::Listing;
using filedeck::LocalDirectory;
using filedeck::RemoteConnection;
using filedeck::Row;
using filedeck::ShellRequest;
using filedeck::ShellUpdate;
using filedeck::Workbench;

std::wstring FromQString(const QString& text) {
    const QByteArray bytes = text.toUtf8();
    return filedeck::platform::FromUtf8(std::string_view(bytes.constData(), static_cast<size_t>(bytes.size())));
}

QString ToQString(const std::wstring& text) {
    const std::string bytes = filedeck::platform::ToUtf8(text);
    return QString::fromUtf8(bytes.data(), static_cast<qsizetype>(bytes.size()));
}

int QtKeyToVk(int key) {
    if (key >= Qt::Key_A && key <= Qt::Key_Z) return key;
    if (key >= Qt::Key_0 && key <= Qt::Key_9) return key;
    switch (key) {
    case Qt::Key_Space: return VK_SPACE;
    case Qt::Key_Backspace: return VK_BACK;
    case Qt::Key_Tab:
    case Qt::Key_Backtab: return VK_TAB;
    case Qt::Key_Return:
    case Qt::Key_Enter: return VK_RETURN;
    case Qt::Key_Escape: return VK_ESCAPE;
    case Qt::Key_Delete: return VK_DELETE;
    case Qt::Key_Insert: return VK_INSERT;
    case Qt::Key_Home: return VK_HOME;
    case Qt::Key_End: return VK_END;
    case Qt::Key_PageUp: return VK_PRIOR;
    case Qt::Key_PageDown: return VK_NEXT;
    case Qt::Key_Left: return VK_LEFT;
    case Qt::Key_Right: return VK_RIGHT;
    case Qt::Key_Up: return VK_UP;
    case Qt::Key_Down: return VK_DOWN;
    case Qt::Key_Shift: return VK_SHIFT;
    case Qt::Key_Control: return VK_CONTROL;
    case Qt::Key_Alt:
    case Qt::Key_AltGr: return VK_MENU;
    case Qt::Key_Meta: return VK_LWIN;
    case Qt::Key_CapsLock: return VK_CAPITAL;
    case Qt::Key_Comma: return VK_OEM_COMMA;
    case Qt::Key_Period: return VK_OEM_PERIOD;
    case Qt::Key_Minus: return VK_OEM_MINUS;
    case Qt::Key_Plus:
    case Qt::Key_Equal: return VK_OEM_PLUS;
    case Qt::Key_Slash: return VK_OEM_2;
    case Qt::Key_Semicolon: return VK_OEM_1;
    case Qt::Key_Apostrophe: return VK_OEM_7;
    case Qt::Key_BracketLeft: return VK_OEM_4;
    case Qt::Key_Backslash: return VK_OEM_5;
    case Qt::Key_BracketRight: return VK_OEM_6;
    case Qt::Key_QuoteLeft: return VK_OEM_3;
    default: break;
    }
    if (key >= Qt::Key_F1 && key <= Qt::Key_F24) return VK_F1 + (key - Qt::Key_F1);
    if (key >= Qt::Key_0 && key <= Qt::Key_9) return '0' + (key - Qt::Key_0);
    return 0;
}

int ModifiersFromQt(Qt::KeyboardModifiers mods) {
    int out = 0;
    if (mods & Qt::ControlModifier) out |= filedeck::shortcut::Ctrl;
    if (mods & Qt::AltModifier) out |= filedeck::shortcut::Alt;
    if (mods & Qt::ShiftModifier) out |= filedeck::shortcut::Shift;
    return out;
}

void UpdateXguiModifiers(Qt::KeyboardModifiers mods) {
    xgui::SetModifierState((mods & Qt::ControlModifier) != 0, (mods & Qt::ShiftModifier) != 0);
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

bool SameVolume(const std::wstring& source, const std::wstring& directory) {
    struct stat a{}, b{};
    const auto sa = filedeck::platform::PathBytes(source);
    const auto sb = filedeck::platform::PathBytes(directory);
    if (::lstat(sa.c_str(), &a) != 0 || ::stat(sb.c_str(), &b) != 0) return false;
    return a.st_dev == b.st_dev;
}

class DeckWindow final : public QWidget {
public:
    explicit DeckWindow(std::wstring initial)
        : directory_([this] { ListingReady(false); }),
          rightDirectory_([this] { ListingReady(true); }),
          drives_([this] { DrivesReady(); }),
          operations_([this] { OperationsReady(); }),
          shellMenu_([this] { MenuReady(); }),
          icons_([this] { IconReady(); }),
          remote_([this] { RemoteReady(); }),
          view_([this](std::wstring path) { OpenPane(false, std::move(path)); },
                [this] { close(); },
                [this](FileOperationRequest request) { operations_.Enqueue(std::move(request)); },
                std::wstring(), &icons_, [] {},
                [this](std::wstring host, int port, std::wstring user, std::wstring password) {
                    remote_.Connect(host, port, user, password);
                },
                [this](uint32_t connId) { remote_.Disconnect(connId); },
                [this](std::wstring source, std::wstring directory) {
                    return remote_.GitHubDownload(source, directory);
                }),
          initial_(std::move(initial)) {
        setWindowFlags(Qt::Window | Qt::FramelessWindowHint);
        setWindowTitle(QStringLiteral("FileDeck"));
        setAttribute(Qt::WA_OpaquePaintEvent, true);
        setAttribute(Qt::WA_InputMethodEnabled, true);
        setAttribute(Qt::WA_DeleteOnClose, false);
        setFocusPolicy(Qt::StrongFocus);
        setMouseTracking(true);
        setAcceptDrops(true);
        setMinimumSize(720, 460);
        resize(1320, 800);

        renderer_.InitOffscreen(1320, 800, 96.f);

        xgui::PopupHost::Instance().Attach(&renderer_, renderer_.ClientRect());
        xgui::PopupHost::Instance().SetInvalidateHook([this](xgui::Rect) { update(); });
        xgui::Control::SetDirtyHook([this](xgui::Control*) { update(); });

        view_.SetThemeNotification([this](bool) { update(); });
        view_.SetCloneHooks(
            [this]() -> std::wstring {
                const QString start = ToQString(view_.CloneDirectory());
                const QString picked = QFileDialog::getExistingDirectory(this, QStringLiteral("选择克隆目录"), start);
                return picked.isEmpty() ? std::wstring() : FromQString(picked);
            },
            [this](filedeck::CloneRequest request) {
                clone_.Start(std::move(request), [] {});
            },
            [this] { clone_.Cancel(); });
        view_.SetShellMenu([this](ShellRequest request) {
            const Qt::KeyboardModifiers mods = QGuiApplication::keyboardModifiers();
            request.shift = (mods & Qt::ShiftModifier) != 0;
            request.ctrl = (mods & Qt::ControlModifier) != 0;
            if (request.kind == ShellRequest::Choose) {
                const auto anchor = view_.MenuAnchor();
                const QPoint global = mapToGlobal(QPoint(std::lround(anchor.x), std::lround(anchor.y)));
                request.screen = {global.x(), global.y()};
            }
            shellMenu_.Post(std::move(request));
        });

        ApplySystemTheme();
        if (QStyleHints* hints = QGuiApplication::styleHints()) {
            connect(hints, &QStyleHints::colorSchemeChanged, this, [this](Qt::ColorScheme) {
                ApplySystemTheme();
                update();
            });
        }

        view_.OpenFolders(initial_, [this](std::wstring path) { OpenPane(true, std::move(path)); });
        drives_.Open(filedeck::kComputerPath);

        connect(&timer_, &QTimer::timeout, this, [this] { OnTick(); });
        timer_.setTimerType(Qt::PreciseTimer);
        timer_.setInterval(16);
        elapsed_.start();
        timer_.start();
    }

    ~DeckWindow() override {
        timer_.stop();
        view_.SaveLayout();
        xgui::PopupHost::Instance().CloseAll();
        xgui::PopupHost::Instance().SetInvalidateHook({});
        xgui::PopupHost::Instance().Attach(nullptr, {});
        xgui::Control::SetDirtyHook({});
    }

protected:
    void resizeEvent(QResizeEvent* event) override {
        QWidget::resizeEvent(event);
        SyncRenderer();
    }

    void changeEvent(QEvent* event) override {
        QWidget::changeEvent(event);
        if (event->type() == QEvent::WindowStateChange) {
            view_.SetWindowMaximized(isMaximized() || isFullScreen());
            update();
        }
    }

    void closeEvent(QCloseEvent* event) override {
        view_.SaveLayout();
        xgui::PopupHost::Instance().CloseAll();
        event->accept();
    }

    void paintEvent(QPaintEvent*) override {
        SyncRenderer();
        const auto client = renderer_.ClientRect();
        view_.Draw(renderer_, client);
        QPainter painter(this);
        painter.setRenderHint(QPainter::SmoothPixmapTransform, false);
        painter.drawImage(QRectF(0, 0, width(), height()), renderer_.Image());
    }

    void focusInEvent(QFocusEvent* event) override {
        QWidget::focusInEvent(event);
        if (QGuiApplication::inputMethod()) QGuiApplication::inputMethod()->update(Qt::ImQueryAll);
    }

    void focusOutEvent(QFocusEvent* event) override {
        QWidget::focusOutEvent(event);
        pressedOnView_ = false;
        pressedCaption_ = 0;
        view_.SetCaptionHot(0);
        view_.Blur();
        UpdateXguiModifiers(Qt::NoModifier);
        update();
    }

    void leaveEvent(QEvent* event) override {
        QWidget::leaveEvent(event);
        view_.SetCaptionHot(0);
        if (!pressedOnView_) {
            xgui::PopupHost::Instance().PointerMove({-1, -1});
            view_.Move({-1, -1});
            update();
        }
    }

    void mousePressEvent(QMouseEvent* event) override {
        const QPointF qp = event->position();
        const xgui::Point p{float(qp.x()), float(qp.y())};
        UpdateXguiModifiers(event->modifiers());
        if (event->button() != Qt::LeftButton) {
            event->ignore();
            return;
        }
        if (const Qt::Edges edges = EdgesAt(qp); edges != Qt::Edges{}) {
            if (QWindow* handle = windowHandle()) handle->startSystemResize(edges);
            event->accept();
            return;
        }
        if (const int button = CaptionButtonAt(p)) {
            pressedCaption_ = button;
            view_.SetCaptionHot(button);
            update();
            event->accept();
            return;
        }
        if (view_.CaptionRect().Contains(p)) {
            if (QWindow* handle = windowHandle()) handle->startSystemMove();
            event->accept();
            return;
        }
        if (xgui::PopupHost::Instance().PointerDown(p, view_.HitTest(p))) {
            update();
            event->accept();
            return;
        }
        pressedOnView_ = true;
        view_.Press(p, false, ModifiersFromQt(event->modifiers()));
        UpdateCursor(p);
        update();
        event->accept();
    }

    void mouseDoubleClickEvent(QMouseEvent* event) override {
        const QPointF qp = event->position();
        const xgui::Point p{float(qp.x()), float(qp.y())};
        UpdateXguiModifiers(event->modifiers());
        if (event->button() != Qt::LeftButton) return;
        if (const int button = CaptionButtonAt(p)) {
            pressedCaption_ = button;
            view_.SetCaptionHot(button);
            update();
            return;
        }
        if (view_.CaptionRect().Contains(p)) {
            ToggleMaximize();
            return;
        }
        if (xgui::PopupHost::Instance().PointerDown(p, view_.HitTest(p))) {
            update();
            return;
        }
        pressedOnView_ = true;
        view_.Press(p, true, ModifiersFromQt(event->modifiers()));
        update();
    }

    void mouseReleaseEvent(QMouseEvent* event) override {
        const QPointF qp = event->position();
        const xgui::Point p{float(qp.x()), float(qp.y())};
        UpdateXguiModifiers(event->modifiers());
        if (event->button() != Qt::LeftButton) return;
        if (pressedCaption_) {
            const int button = std::exchange(pressedCaption_, 0);
            if (button == CaptionButtonAt(p)) {
                if (button == 1) showMinimized();
                else if (button == 2) ToggleMaximize();
                else if (button == 3) close();
            }
            return;
        }
        if (xgui::PopupHost::Instance().PointerUp(p)) {
            update();
            return;
        }
        if (pressedOnView_) {
            pressedOnView_ = false;
            view_.Release(p);
            UpdateCursor(p);
            update();
        }
    }

    void mouseMoveEvent(QMouseEvent* event) override {
        const QPointF qp = event->position();
        const xgui::Point p{float(qp.x()), float(qp.y())};
        UpdateXguiModifiers(event->modifiers());
        const int button = CaptionButtonAt(p);
        view_.SetCaptionHot(button);
        if (button || view_.CaptionRect().Contains(p)) {
            UpdateCursor(p);
            update();
            return;
        }
        if (xgui::PopupHost::Instance().PointerMove(p) || xgui::PopupHost::Instance().ModalBlocking()) {
            update();
            return;
        }
        if (pressedOnView_ && (event->buttons() & Qt::LeftButton)) {
            if (auto paths = view_.TakeFileDrag(p); !paths.empty()) {
                pressedOnView_ = false;
                StartFileDrag(paths);
                view_.FileDragFinished();
                update();
                return;
            }
        }
        view_.Move(p);
        UpdateCursor(p);
        update();
    }

    void wheelEvent(QWheelEvent* event) override {
        const QPointF qp = event->position();
        const xgui::Point p{float(qp.x()), float(qp.y())};
        UpdateXguiModifiers(event->modifiers());
        float delta = float(event->angleDelta().y()) / 120.f;
        if (delta == 0.f && !event->pixelDelta().isNull()) delta = float(event->pixelDelta().y()) / 60.f;
        if (delta == 0.f) {
            event->ignore();
            return;
        }
        const bool handled = xgui::PopupHost::Instance().Wheel(p, delta) ||
            (!xgui::PopupHost::Instance().ModalBlocking() && view_.Wheel(p, delta));
        if (handled) update();
        event->accept();
    }

    void keyPressEvent(QKeyEvent* event) override {
        UpdateXguiModifiers(event->modifiers());
        const int vk = QtKeyToVk(event->key());
        if (vk == 0) {
            event->ignore();
            return;
        }
        if (xgui::PopupHost::Instance().Key(vk) || view_.KeyDown(vk, ModifiersFromQt(event->modifiers()))) {
            update();
        }
        const Qt::KeyboardModifiers mods = event->modifiers();
        const QString text = event->text();
        if (!text.isEmpty() && !(mods & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier))) {
            const QList<uint> codepoints = text.toUcs4();
            for (const uint cp : codepoints) {
                if (cp == 0) continue;
                const wchar_t ch = static_cast<wchar_t>(cp);
                if (!xgui::PopupHost::Instance().Char(ch)) view_.Char(ch);
            }
            if (!codepoints.isEmpty()) update();
        }
        event->accept();
    }

    void keyReleaseEvent(QKeyEvent* event) override {
        UpdateXguiModifiers(event->modifiers());
        QWidget::keyReleaseEvent(event);
    }

    void inputMethodEvent(QInputMethodEvent* event) override {
        auto* input = view_.FocusedInput();
        if (!input) {
            event->ignore();
            return;
        }
        if (event->preeditString().isEmpty() && event->commitString().isEmpty()) {
            input->SetComposition({});
        } else {
            if (!event->commitString().isEmpty()) input->CommitText(FromQString(event->commitString()));
            input->SetComposition(FromQString(event->preeditString()));
        }
        input->Invalidate();
        update();
        event->accept();
    }

    QVariant inputMethodQuery(Qt::InputMethodQuery query) const override {
        switch (query) {
        case Qt::ImEnabled:
            return const_cast<Workbench&>(view_).FocusedInput() != nullptr;
        case Qt::ImCursorRectangle: {
            if (auto* input = const_cast<Workbench&>(view_).FocusedInput()) {
                const xgui::Rect r = CaretInWidget(*input);
                return QRectF(r.x, r.y, std::max(1.f, r.w), std::max(1.f, r.h));
            }
            return QRectF();
        }
        default:
            return QWidget::inputMethodQuery(query);
        }
    }

    void contextMenuEvent(QContextMenuEvent* event) override {
        const bool shown = event->reason() == QContextMenuEvent::Keyboard
            ? view_.ContextMenu()
            : view_.ContextMenu(xgui::Point{float(event->pos().x()), float(event->pos().y())});
        if (shown) {
            update();
            event->accept();
        } else {
            event->ignore();
        }
    }

    void dragEnterEvent(QDragEnterEvent* event) override {
        dragPaths_ = ExtractPaths(event->mimeData());
        dragInternal_ = event->mimeData()->hasFormat("application/x-filedeck-files");
        dragDir_.clear();
        dragLocation_ = {};
        dragAction_ = Qt::IgnoreAction;
        HandleDrag(event);
    }

    void dragMoveEvent(QDragMoveEvent* event) override {
        HandleDrag(event);
    }

    void dragLeaveEvent(QDragLeaveEvent* event) override {
        QWidget::dragLeaveEvent(event);
        dragPaths_.clear();
        dragDir_.clear();
        dragLocation_ = {};
        dragAction_ = Qt::IgnoreAction;
        if (view_.PreviewDrop({}, 0, false)) update();
    }

    void dropEvent(QDropEvent* event) override {
        const QPointF qp = event->position();
        const xgui::Point p{float(qp.x()), float(qp.y())};
        const auto location = view_.DropAt(p);
        if (dragAction_ != Qt::IgnoreAction && !dragPaths_.empty() && !dragDir_.empty() &&
            location.directory == dragDir_) {
            const bool move = dragAction_ == Qt::MoveAction;
            view_.DropFiles(dragDir_, dragPaths_, move);
            if (dragInternal_) dragHandledInternally_ = true;
            event->setDropAction(dragAction_);
            event->accept();
        } else {
            event->ignore();
        }
        dragPaths_.clear();
        dragDir_.clear();
        dragLocation_ = {};
        dragAction_ = Qt::IgnoreAction;
        view_.PreviewDrop({}, 0, false);
        update();
    }

    bool focusNextPrevChild(bool) override { return false; }

private:
    static xgui::Rect CaretInWidget(const xgui::Input& input) {
        const xgui::Rect caret = input.CaretRect();
        const xgui::Rect box = input.Bounds();
        return {box.x + caret.x, box.y + caret.y, caret.w, caret.h};
    }

    void SyncInputMethod() {
        QInputMethod* im = QGuiApplication::inputMethod();
        if (!im) return;
        xgui::Input* input = view_.FocusedInput();
        if (input != focusedInput_) {
            focusedInput_ = input;
            lastCaret_ = input ? CaretInWidget(*input) : xgui::Rect{};
            im->update(Qt::ImQueryAll);
            return;
        }
        if (!input) return;
        const xgui::Rect caret = CaretInWidget(*input);
        if (caret.x != lastCaret_.x || caret.y != lastCaret_.y || caret.w != lastCaret_.w || caret.h != lastCaret_.h) {
            lastCaret_ = caret;
            im->update(Qt::ImCursorRectangle);
        }
    }

    void SyncRenderer() {
        const qreal dpr = devicePixelRatioF() > 0.0 ? devicePixelRatioF() : 1.0;
        const int pw = std::max(1, static_cast<int>(std::lround(width() * dpr)));
        const int ph = std::max(1, static_cast<int>(std::lround(height() * dpr)));
        renderer_.Resize(pw, ph, static_cast<float>(96.0 * dpr));
        xgui::PopupHost::Instance().Attach(&renderer_, renderer_.ClientRect());
    }

    void ApplySystemTheme() {
        bool dark = false;
        if (QStyleHints* hints = QGuiApplication::styleHints()) {
            const Qt::ColorScheme scheme = hints->colorScheme();
            if (scheme == Qt::ColorScheme::Dark) dark = true;
            else if (scheme == Qt::ColorScheme::Light) dark = false;
            else dark = palette().color(QPalette::Window).lightness() < 128;
        } else {
            dark = palette().color(QPalette::Window).lightness() < 128;
        }
        view_.SetSystemDark(dark);
    }

    void ToggleMaximize() {
        if (isMaximized()) showNormal();
        else showMaximized();
    }

    Qt::Edges EdgesAt(QPointF p) const {
        if (isMaximized() || isFullScreen()) return {};
        const qreal edge = 5.0;
        Qt::Edges edges;
        if (p.x() >= 0 && p.x() < edge) edges |= Qt::LeftEdge;
        if (p.x() <= width() && p.x() > width() - edge) edges |= Qt::RightEdge;
        if (p.y() >= 0 && p.y() < edge) edges |= Qt::TopEdge;
        if (p.y() <= height() && p.y() > height() - edge) edges |= Qt::BottomEdge;
        return edges;
    }

    int CaptionButtonAt(xgui::Point p) const {
        for (int id = 1; id <= 3; ++id) {
            if (view_.CaptionButtonRect(id).Contains(p)) return id;
        }
        return 0;
    }

    void UpdateCursor(xgui::Point p) {
        const Qt::Edges edges = EdgesAt(QPointF(p.x, p.y));
        if (edges != Qt::Edges{}) {
            const bool l = edges & Qt::LeftEdge, r = edges & Qt::RightEdge;
            const bool t = edges & Qt::TopEdge, b = edges & Qt::BottomEdge;
            if ((l && t) || (r && b)) { setCursor(Qt::SizeFDiagCursor); return; }
            if ((r && t) || (l && b)) { setCursor(Qt::SizeBDiagCursor); return; }
            if (l || r) { setCursor(Qt::SizeHorCursor); return; }
            if (t || b) { setCursor(Qt::SizeVerCursor); return; }
        }
        if (CaptionButtonAt(p) || view_.CaptionRect().Contains(p)) {
            setCursor(Qt::ArrowCursor);
            return;
        }
        switch (view_.Cursor()) {
        case 4: setCursor(Qt::SizeVerCursor); break;
        case 3: setCursor(Qt::SizeHorCursor); break;
        case 2: setCursor(Qt::IBeamCursor); break;
        case 1: setCursor(Qt::PointingHandCursor); break;
        default: setCursor(Qt::ArrowCursor); break;
        }
    }

    std::vector<std::wstring> ExtractPaths(const QMimeData* mime) const {
        std::vector<std::wstring> paths;
        if (!mime || !mime->hasUrls()) return paths;
        for (const QUrl& url : mime->urls()) {
            if (!url.isLocalFile()) continue;
            const QString local = url.toLocalFile();
            if (local.isEmpty()) continue;
            paths.push_back(FromQString(local));
        }
        return paths;
    }

    template <typename Event>
    void HandleDrag(Event* event) {
        const QPointF qp = event->position();
        const xgui::Point p{float(qp.x()), float(qp.y())};
        const auto location = view_.DropAt(p);
        if (dragPaths_.empty() || location.directory.empty() ||
            !filedeck::ValidTransfer(dragPaths_, location.directory)) {
            dragDir_.clear();
            dragLocation_ = {};
            dragAction_ = Qt::IgnoreAction;
            if (view_.PreviewDrop({}, 0, false)) update();
            event->ignore();
            return;
        }
        const Qt::KeyboardModifiers mods = event->modifiers();
        const Qt::DropActions allowed = event->possibleActions();
        const Qt::DropAction preferred = SameVolume(dragPaths_.front(), location.directory) ? Qt::MoveAction : Qt::CopyAction;
        Qt::DropAction action = preferred;
        if ((mods & Qt::ShiftModifier) && !(mods & Qt::ControlModifier)) action = Qt::MoveAction;
        else if ((mods & Qt::ControlModifier) && !(mods & Qt::ShiftModifier)) action = Qt::CopyAction;
        if (!(allowed & action)) {
            if (allowed & Qt::CopyAction) action = Qt::CopyAction;
            else if (allowed & Qt::MoveAction) action = Qt::MoveAction;
            else action = Qt::IgnoreAction;
        }
        if (action == Qt::IgnoreAction) {
            dragDir_.clear();
            dragLocation_ = {};
            dragAction_ = Qt::IgnoreAction;
            if (view_.PreviewDrop({}, 0, false)) update();
            event->ignore();
            return;
        }
        if (location.directory != dragDir_ || !dragLocation_.highlight.Contains(p)) {
            dragDir_ = location.directory;
            dragLocation_ = location;
            if (view_.PreviewDrop(location, dragPaths_.size(), action == Qt::MoveAction)) update();
        } else if (action == Qt::MoveAction && dragAction_ != Qt::MoveAction) {
            if (view_.PreviewDrop(location, dragPaths_.size(), true)) update();
        }
        dragAction_ = action;
        event->setDropAction(action);
        event->accept();
    }

    void StartFileDrag(const std::vector<std::wstring>& paths) {
        auto* mime = new QMimeData();
        QList<QUrl> urls;
        for (const auto& path : paths) {
            urls.append(QUrl::fromLocalFile(ToQString(path)));
        }
        mime->setUrls(urls);
        mime->setData("application/x-filedeck-files", QByteArray("1"));
        dragHandledInternally_ = false;
        QDrag drag(this);
        drag.setMimeData(mime);
        drag.exec(Qt::CopyAction | Qt::MoveAction, Qt::MoveAction);
        dragInternal_ = false;
        (void)dragHandledInternally_;
    }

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

    void ListingReady(bool) {
        listingNotify_.store(true);
    }
    void DrivesReady() { drivesNotify_.store(true); }
    void OperationsReady() { operationsNotify_.store(true); }
    void MenuReady() { menuNotify_.store(true); }
    void IconReady() { iconsNotify_.store(true); }
    void RemoteReady() { remoteNotify_.store(true); }

    void OnTick() {
        const qint64 ns = elapsed_.nsecsElapsed();
        elapsed_.restart();
        float seconds = static_cast<float>(ns) / 1e9f;
        seconds = std::clamp(seconds, 0.f, 0.1f);
        bool changed = false;

        if (listingNotify_.exchange(false)) {
            if (auto snapshot = directory_.Take()) {
                view_.ShowPane(std::move(snapshot), false);
                changed = true;
            }
            if (auto snapshot = rightDirectory_.Take()) {
                view_.ShowPane(std::move(snapshot), true);
                changed = true;
            }
        }
        if (drivesNotify_.exchange(false)) {
            if (auto snapshot = drives_.Take()) {
                view_.SetDrives(std::move(snapshot));
                changed = true;
            }
        }
        if (menuNotify_.exchange(false)) {
            for (auto& update : shellMenu_.Take()) {
                view_.UpdateMenu(std::move(update));
                changed = true;
            }
        }
        if (operationsNotify_.exchange(false)) {
            for (const auto& result : operations_.Take()) {
                view_.OperationFinished(result);
                changed = true;
            }
        }
        if (remoteNotify_.exchange(false)) {
            for (const auto& event : remote_.TakeEvents()) {
                if (!event.error.empty()) view_.SetRemoteFailure(event.target, event.error);
                changed = true;
            }
            view_.SetRemoteConnections(remote_.Connections());
            for (auto& result : remote_.TakeListings()) {
                const bool right = result.ticket == remoteTickets_[1];
                if (!result.ticket || result.ticket != remoteTickets_[right]) continue;
                remoteTickets_[right] = 0;
                if (result.cancelled) continue;
                auto listing = std::make_shared<Listing>();
                listing->path = result.path;
                listing->rows = std::move(result.rows);
                listing->preview = std::move(result.preview);
                listing->complete = result.complete || !result.error.empty();
                listing->detail = result.error.empty() ? result.detail : result.error;
                if (!result.error.empty()) listing->error = 1;
                view_.ShowPane(std::move(listing), right);
                changed = true;
            }
            for (const auto& result : remote_.TakeGitHubDownloads()) {
                view_.SetGitHubDownloadResult(result);
                changed = true;
            }
        }
        if (auto update = clone_.Take()) {
            view_.SetCloneUpdate(std::move(*update));
            changed = true;
        }
        if (iconsNotify_.exchange(false)) changed = true;

        if (auto dirty = view_.Tick(seconds); !dirty.Empty()) changed = true;
        if (xgui::PopupHost::Instance().Tick(view_.AnimationsEnabled() ? seconds : 0.5f)) changed = true;
        SyncInputMethod();
        if (changed) update();
    }

    xgui::Renderer renderer_;
    LocalDirectory directory_;
    LocalDirectory rightDirectory_;
    LocalDirectory drives_;
    filedeck::FileOperationQueue operations_;
    filedeck::ShellMenu shellMenu_;
    filedeck::ShellIcons icons_;
    filedeck::RemoteClient remote_;
    filedeck::CloneTask clone_;
    Workbench view_;
    std::wstring initial_;
    QTimer timer_;
    QElapsedTimer elapsed_;
    std::atomic<bool> listingNotify_{false};
    std::atomic<bool> drivesNotify_{false};
    std::atomic<bool> operationsNotify_{false};
    std::atomic<bool> menuNotify_{false};
    std::atomic<bool> iconsNotify_{false};
    std::atomic<bool> remoteNotify_{false};
    uint64_t remoteTickets_[2]{};
    xgui::Input* focusedInput_ = nullptr;
    xgui::Rect lastCaret_{};
    bool pressedOnView_ = false;
    int pressedCaption_ = 0;
    std::vector<std::wstring> dragPaths_;
    std::wstring dragDir_;
    filedeck::FileDropLocation dragLocation_;
    Qt::DropAction dragAction_ = Qt::IgnoreAction;
    bool dragInternal_ = false;
    bool dragHandledInternally_ = false;
};

} // namespace

int main(int argc, char** argv) {
    QApplication::setApplicationName(QStringLiteral("FileDeck"));
    QApplication::setApplicationDisplayName(QStringLiteral("FileDeck"));
    QApplication::setOrganizationName(QStringLiteral("XGStudio"));
    QApplication::setDesktopFileName(QStringLiteral("filedeck"));
    QApplication app(argc, argv);
    QApplication::setWindowIcon(QIcon(QStringLiteral(":/filedeck.png")));

    const QStringList arguments = QApplication::arguments();
    std::wstring initial;
    if (arguments.size() > 1) initial = FromQString(arguments.at(1));

    filedeck::InstallDiagnostics();

    DeckWindow window(std::move(initial));
    window.show();
    window.setFocus();
    return app.exec();
}
