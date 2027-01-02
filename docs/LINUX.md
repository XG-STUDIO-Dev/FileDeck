# FileDeck Linux 原生移植

本目录是 `github.com/XG-STUDIO-Dev/FileDeck` 的 Linux 原生移植（非 Wine）。窗口、输入法、剪贴板、拖放与高分屏由 Qt 6 / Wayland（X11 回退可用）托管；界面仍使用 XG STUDIO C++ UI Pro 的自绘控件与 DrawList 语义，后端改为 QPainter 绘制到 `QImage`。

## 功能概览

- 本地目录浏览：POSIX `opendir`/`stat`，inotify 监听增量更新；符号链接指向目录时按目录导航；`此电脑` 读取 `/proc/mounts` + `statvfs` 显示挂载点与容量。
- 文件操作：新建文件夹（自动重名）、重命名、复制/移动（同目录复制生成 `name (2).ext`，同目录移动跳过，跨文件系统自动回退复制+删除）、打开（`xdg-open`）。
- 回收站：FreeDesktop Trash 规范，写入 `$XDG_DATA_HOME/Trash/{files,info}`（默认 `~/.local/share/Trash`），支持移入、还原、彻底删除、清空回收站与冲突自动改名；只支持 home trash。
- 文件剪贴板与拖放：`text/uri-list` + 内部 `application/x-filedeck-files` / `application/x-filedeck-move`，可与 Dolphin 等应用互相粘贴/拖放。
- 终端：`forkpty` 启动 `$SHELL`（默认 `/bin/bash` 登录 shell），libvterm 解析，支持标签页与输入法。
- Shell 菜单：精简固定项（用默认程序打开 / 打开 / 在文件管理器中显示 / 在终端中打开 / 复制路径）。外部终端按 `$TERMINAL` → `xdg-terminal-exec` → `konsole` / `gnome-terminal` / `xfce4-terminal` / `kitty` / `alacritty` / `wezterm` / `foot` / `x-terminal-emulator` / `xterm` 查找。
- 远程：Go sidecar（`filedeck-sidecar`，Unix domain socket）提供 SFTP 浏览与 GitHub API 列目录/文件下载；GitHub 克隆使用系统 libgit2，支持 GitHub 直连与 `gh-proxy.org`、`ghfast.top` 镜像并行测速，单个失效镜像不会阻塞克隆。
- 状态与布局：`$XDG_CONFIG_HOME/XGStudio/FileDeck/`（默认 `~/.config/XGStudio/FileDeck/`）下的 `layout.json`、`settings.json`、`tags.tsv`；崩溃转储在 `dumps/`。
- 桌面集成：`assets/filedeck.desktop`（`Exec=/usr/bin/env FileDeck %F`，绝对路径形式的 Exec 便于 xdg-desktop-portal 按 app id 识别应用）、应用图标（GitHub 仓库头像，16–256px hicolor 图标 + 嵌入二进制的 256px 窗口图标）与 `cmake --install` 安装规则。

## 构建依赖（Arch 包名）

```bash
sudo pacman -S --needed base-devel cmake pkgconf qt6-base qt6-svg libgit2 go git
```

- C++20 编译器（GCC 或 Clang）、CMake ≥ 3.24、Unix Makefiles（或 ninja）
- Qt 6：Core / Gui / Widgets / Svg
- libgit2 ≥ 1.9（pkg-config 名 `libgit2`）
- Go ≥ 1.26（sidecar 模块要求，见 `src/sidecar/go.mod`）
- libvterm 随仓库 `third_party/neovim/libvterm` 源码编译
- `forkpty` 来自 glibc 的 `libutil`，链接时已包含

## 构建

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
```

产物：

- `build/FileDeck`：主程序
- `build/filedeck-sidecar`：远程 sidecar（需与 `FileDeck` 同目录，或用 `FILEDECK_SIDECAR` 指定）

## 安装（用户级示例）

```bash
cmake --install build --prefix ~/.local
```

安装内容：`bin/FileDeck`、`bin/filedeck-sidecar`、`share/applications/filedeck.desktop`、`share/icons/hicolor/{16x16…256x256}/apps/filedeck.png`、`share/doc/filedeck/{LICENSE,NOTICE}`。确保 `~/.local/bin` 在 `PATH` 中；安装后任务栏/启动器会显示应用名 **FileDeck** 与 GitHub 仓库头像图标（蓝色 XG 六边形），并避免 host portal 的 `App info not found for 'filedeck'` 提示。

## 运行

```bash
./build/FileDeck [起始目录或文件]
```

常用环境变量：

- `FILEDECK_SIDECAR`：覆盖 sidecar 可执行文件路径
- `FILEDECK_SIDECAR_LOG`：sidecar 日志文件路径

## 测试

```bash
cd build
ctest -R '^linux\.' --output-on-failure     # 全部 Linux 测试
ctest -LE network --output-on-failure       # 离线环境跳过网络测试
```

- `linux.core`：目录浏览/inotify/错误快照、文件操作、回收站、跨文件系统（EXDEV）移动/回收站、权限错误、剪贴板、Shell 菜单、图标缓存、PTY 进程、sidecar 错误路径、GitHub 路径解析、libgit2 本地克隆、崩溃转储。
- `linux.ui`：Qt 离屏驱动 `Workbench` + 真实 POSIX 后端，覆盖导航、地址栏、重命名/新建/复制/移动/删除、回收站还原/清空、右键与 Shell 菜单、多标签、双栏、布局与主题持久化、终端面板、拖放目标。
- `linux.network`（需联网，标签 `network`）：真实 GitHub 列目录/下载、真实 HTTPS 克隆（直连或镜像）、错误路径。
- `linux.sidecar`：Go sidecar 单元测试（协议、SFTP 客户端、GitHub API）。

## 已知限制与与 Windows 版的差异

- **系统撤销未实现**：Linux 没有 Windows Shell 的统一撤销栈；`QueryUndo` 返回“没有可撤销的系统文件操作”，`Undo` 失败。
- **回收站仅 home trash**：不写各挂载点的 `.Trash/$uid`；跨文件系统移入/还原走复制+删除回退（已测试）。
- **右键菜单为精简固定项**：不包含桌面环境特有的压缩、发送到、属性等动词。
- **远程 SFTP 首版仅浏览**：与 Windows 版一致，远程文件编辑/上传未实现。
- **多显示器 / 分数缩放**：布局按 `devicePixelRatio` 适配并做过离屏渲染，但仅在单屏 1920×1080 @ scale 1 的真实 Wayland 会话验证过。
- **非 KDE 环境**：系统深浅色检测依赖 Qt `QStyleHints::colorScheme` / 调色板；仅在 KDE Wayland 实测。
- **Windows 构建分支**：改动均以 `if(WIN32)` / `#ifdef _WIN32` 隔离，但本仓库未在 MSVC 下重新编译验证。
- **拖出文件需要 Ctrl/Shift 或关闭“拖动时优先框选”**：默认开启“拖动时优先框选”时，在列表内按住拖动会优先框选；按住 Ctrl/Shift 拖动或关闭该设置即可拖出文件（与 Windows 版逻辑一致）。
