#pragma once

#include "main/RemoteClient.h"
#include "ui/FileView.h"
#include "ui/TerminalPanel.h"

#include <xgui/components/Button.h>
#include <xgui/components/Input.h>
#include <xgui/components/Menu.h>
#include <xgui/components/MenuBar.h>

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace filedeck {

// IDE 样式工作台：顶栏 + 左右底面板 + 中央 FileView。面板显隐和尺寸写 JSON 持久化。
class Workbench {
public:
    explicit Workbench(std::function<void(std::wstring)> open, std::function<void()> close = {},
                       std::function<void(FileOperationRequest)> operation = {}, std::wstring layoutPath = {},
                       ShellIcons* icons = nullptr, std::function<void()> terminalNotify = {},
                       std::function<void(std::wstring, int, std::wstring, std::wstring)> remoteConnect = {},
                       std::function<void(uint32_t)> remoteDisconnect = {});
    ~Workbench();

    void SetDark(bool dark);
    void Show(Snapshot snapshot);
    void Draw(xgui::Renderer& renderer, xgui::Rect dirty);
    xgui::Rect Tick(float seconds);
    bool KeyDown(int key, int modifiers = 0);
    void Char(wchar_t ch);
    xgui::Input* FocusedInput();
    void Move(xgui::Point point);
    void Press(xgui::Point point, bool doubleClick, int modifiers = 0);
    void Release(xgui::Point point);
    void CancelPointer();
    bool ContextMenu(std::optional<xgui::Point> point = {});
    void SetShellMenu(std::function<void(ShellRequest)> send) { view_.SetShellMenu(std::move(send)); }
    xgui::Rect MenuAnchor() const { return view_.MenuAnchor(); }
    void UpdateMenu(ShellUpdate update) { view_.UpdateMenu(std::move(update)); }
    void Blur();
    void OperationFinished(const FileOperationResult& result) { view_.OperationFinished(result); }
    bool Wheel(xgui::Point point, float steps);
    int Cursor() const;
    int OpenMenuIndex() const { return opMenu_.OpenIndex(); }
    xgui::Control* HitTest(xgui::Point point);
    bool NeedsLayout() const;
    int LiveRows() const { return view_.LiveRows(); }
    int VisibleRows() const { return view_.VisibleRows(); }
    int SelectedCount() const { return view_.SelectedCount(); }
    Row VisibleRow(int index) const { return view_.VisibleRow(index); }
    const std::wstring& OperationStatus() const { return view_.OperationStatus(); }

    bool PanelVisible(std::string_view id) const;
    void TogglePanel(std::string_view id);
    void OpenPalette();
    void ClosePalette();
    TerminalPanel& Terminal() { return terminal_; }
    bool TerminalFocused() const { return termFocused_; }
    const xgui::Rect& TerminalRect() const { return terminalRect_; }

    void SetRemoteConnections(std::vector<RemoteConnection> connections);
    void SetRemoteNotice(std::wstring text);
    void OpenRemoteDialog();
    void CloseRemoteDialog();
    bool RemoteDialogOpen() const { return remoteOpen_; }
    const std::vector<RemoteConnection>& RemoteConnections() const { return remoteConns_; }

private:
    struct GitInfo {
        std::wstring key;
        bool repo = false;
        std::wstring branch;
        std::vector<std::pair<std::wstring, std::wstring>> changes;
        std::vector<std::wstring> commits;
    };
    struct GitState {
        std::mutex mutex;
        bool cancelled = false;
        bool ready = false;
        uint64_t generation = 0;
        GitInfo info;
    };
    struct PanelRow {
        enum Type { Action, Path, Favorite, FavAdd, Info, Close, RemoteNew, RemoteConn } type = Info;
        xgui::Rect rect;
        std::wstring text;
        std::wstring trailing;
        std::string id;
        std::wstring path;
        int index = -1;
        bool enabled = true;
        bool accent = false;
        bool strong = false;
    };
    struct PanelSection {
        xgui::Rect header;
        std::string panel;
        std::wstring title;
    };

    void Layout(xgui::Renderer& renderer);
    void BuildPanels();
    void Paint(xgui::Renderer& renderer);
    void PaintSectionTitle(xgui::Renderer& renderer, const PanelSection& section);
    void PaintRow(xgui::Renderer& renderer, const PanelRow& row);
    void PaintTopBar(xgui::Renderer& renderer);
    void PaintSplitter(xgui::Renderer& renderer, int kind, const xgui::Rect& rect);
    void PaintPalette(xgui::Renderer& renderer);
    void PaintRemoteDialog(xgui::Renderer& renderer);
    void PaintTerminal(xgui::Renderer& renderer);
    void SubmitRemoteDialog();
    void FocusRemoteInput(int index);
    void PasteClipboardToTerminal();
    void FillOpMenu(xgui::Menu& menu);
    void RefreshPalette();
    int PaletteRowAt(xgui::Point point) const;
    void ExecutePaletteActive();
    void UpdatePath();
    void SyncGit();
    void QueryGit(const std::wstring& path);
    void ActivateRow(const PanelRow& row, float pointX);
    void RemoveFavorite(int index);
    void AddFavoriteCurrent();
    xgui::Control* HitControl(xgui::Point point);
    const PanelRow* HitRow(xgui::Point point) const;
    int HitSplitter(xgui::Point point) const;
    void ClearControlHover();
    void LoadLayout();
    void SaveLayout() const;

    std::function<void(std::wstring)> open_;
    std::function<void(std::wstring, int, std::wstring, std::wstring)> remoteConnect_;
    std::function<void(uint32_t)> remoteDisconnect_;
    FileView view_;
    TerminalPanel terminal_;
    xgui::Theme theme_;
    xgui::DrawList draw_;
    xgui::MenuBar opMenu_;
    xgui::Button paletteButton_, btnNew_, btnRefresh_, btnRename_, btnDelete_;
    xgui::Input paletteInput_;
    xgui::Input remoteTarget_, remotePassword_;
    std::vector<xgui::Control*> controls_;
    std::vector<xgui::Control*> topButtons_;

    xgui::Rect bounds_;
    xgui::Rect topRect_, leftRect_, rightRect_, bottomRect_, viewFrame_, addrRect_;
    xgui::Rect leftSplit_, rightSplit_, bottomSplit_;
    xgui::Rect terminalRect_;
    bool termFocused_ = false;
    bool termMouse_ = false;
    bool leftShown_ = true, rightShown_ = true, bottomShown_ = true;
    bool layoutDirty_ = true;
    float leftW_ = 208.f, rightW_ = 248.f, bottomH_ = 152.f;
    float dragStartX_ = 0.f, dragStartY_ = 0.f, dragStartSize_ = 0.f;
    int dragKind_ = 0;

    std::vector<PanelRow> rows_;
    std::vector<PanelSection> sections_;
    std::wstring hotKey_;
    int hotSplit_ = 0;
    xgui::Control* hoverCtl_ = nullptr;
    xgui::Control* pressedCtl_ = nullptr;
    bool pressedRow_ = false;
    PanelRow pressedRowData_;
    xgui::Point pressedRowPoint_{};
    bool viewPressed_ = false;
    xgui::Point mouse_{-1, -1};

    bool paletteOpen_ = false;
    std::wstring paletteQuery_;
    std::vector<const Action*> paletteItems_;
    int paletteActive_ = 0;
    xgui::Rect paletteRect_, paletteInputRect_;

    bool remoteOpen_ = false;
    int remoteFocus_ = 0;
    std::wstring remoteError_, remotePending_, remoteNotice_;
    std::vector<RemoteConnection> remoteConns_;
    xgui::Rect remoteDialogRect_, remoteTargetRect_, remotePasswordRect_;

    std::wstring layoutPath_;
    std::map<std::string, bool> panels_;
    std::vector<std::wstring> favorites_;
    std::vector<std::wstring> tabs_;
    std::vector<std::pair<std::wstring, std::wstring>> quick_;
    std::vector<std::pair<std::wstring, std::wstring>> drives_;
    std::wstring lastPath_;

    std::shared_ptr<GitState> gitState_ = std::make_shared<GitState>();
    uint64_t gitGeneration_ = 0, gitApplied_ = 0;
    std::wstring gitRequested_;
    GitInfo git_;
};

}