# XG STUDIO Anvil FileDeck（Linux Edition）

Anvil FileDeck 是一个 **IDE 样式的文件工作台**：在同一个窗口里处理本地文件、远程文件、Git 状态与终端。本分支是它的 **Linux 原生移植版**（Qt 6 / Wayland，X11 可回退），不是 Wine 套壳；窗口、输入法、剪贴板、拖放与高分屏交给 Qt 6，界面仍使用 XG STUDIO 自研的 **XG STUDIO C++ UI Pro** 控件与 DrawList 语义，由 QPainter 绘制到 `QImage`。Windows 原生版见 `main` 分支。

## 功能

| 分组 | 内容 |
| --- | --- |
| 文件浏览 | 详细信息、列表、中图标、大图标四种视图；地址栏与面包屑、排序、筛选、隐藏文件；POSIX `opendir`/`stat` 枚举，inotify 增量监听；“此电脑”读取 `/proc/mounts` 与 `statvfs` 显示挂载点和容量 |
| 文件操作 | 新建文件夹、重命名、复制 / 移动（跨文件系统自动回退复制+删除）、用默认程序打开；`text/uri-list` 剪贴板与拖放，可与 Dolphin 等应用互操作 |
| 回收站 | FreeDesktop Trash（默认 `~/.local/share/Trash`）：移入、还原、彻底删除、清空回收站，冲突自动改名；第一版只支持 home trash |
| 多标签与布局 | 文件夹标签与终端标签均为连体标签，支持拖动排序、关闭与恢复；左右侧栏与底部面板可关闭、拖拽缩放并持久化 |
| 终端 | `forkpty` 启动 `$SHELL`（默认 `/bin/bash` 登录 shell）+ libvterm；多终端标签、滚动、拖选复制与输入法 |
| 远程与 GitHub | Go sidecar（Unix domain socket）：只读 SFTP；GitHub 公开仓库只读浏览、文本预览、单文件下载与一键克隆（直连与镜像并行测速） |
| Git | libgit2 状态装饰与最近提交；克隆复用系统 libgit2 |
| Shell 菜单 | 精简固定项：默认程序打开 / 打开 / 在文件管理器中显示 / 在终端中打开 / 复制路径；外部终端自动探测 `$TERMINAL`、`xdg-terminal-exec` 等 |
| 界面 | 自绘标题栏与 Fluent 2 控件、浅色 / 深色主题、Linux 桌面图标与 `.desktop` 集成 |

配置文件保存在 `$XDG_CONFIG_HOME/XGStudio/FileDeck/`（默认 `~/.config/XGStudio/FileDeck/`）：`layout.json`、`settings.json`、`tags.tsv`，崩溃转储在 `dumps/`。

## 技术栈

- **前端 / 绘制**：C++20、[XGStudio-cpp-UI-Pro](https://github.com/XG-STUDIO-Dev/XGStudio-cpp-UI-Pro)、Qt 6 Core / Gui / Widgets / Svg（QPainter 后端）
- **本地文件 / Shell**：POSIX `opendir`/`stat`、inotify、`forkpty`、FreeDesktop Trash、`xdg-open`、`text/uri-list`
- **终端**：[libvterm](https://github.com/neovim/libvterm)（源码内置于 `third_party/neovim/libvterm`）
- **Git**：系统 libgit2 ≥ 1.9（pkg-config）
- **远程 sidecar**：Go 1.26+（`src/sidecar/`，独立进程 `filedeck-sidecar`，Unix domain socket + 二进制帧）

## 构建与安装

以 Arch Linux 为例：

```bash
sudo pacman -S --needed base-devel cmake pkgconf qt6-base qt6-svg libgit2 go git
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
ctest --test-dir build -R '^linux\.' --output-on-failure
cmake --install build --prefix ~/.local
```

- 需要 C++20 编译器（GCC / Clang）、CMake ≥ 3.24、Qt 6、libgit2 ≥ 1.9、Go ≥ 1.26。
- 产物为 `build/FileDeck` 与 `build/filedeck-sidecar`；运行时两者放在同一目录，或用 `FILEDECK_SIDECAR` 指定 sidecar 路径。
- `cmake --install` 安装 `bin/FileDeck`、`bin/filedeck-sidecar`、`share/applications/filedeck.desktop`、16–256px hicolor 图标与 `share/doc/filedeck/{LICENSE,NOTICE}`。
- 所有界面测试通过 `QT_QPA_PLATFORM=offscreen` 离屏运行，不弹出可见窗口；离线环境可用 `ctest -LE network --output-on-failure` 跳过网络测试。
- `XGStudio-cpp-UI-Pro` 源码快照已内置在 `third_party/XG-STUDIO-Dev/`；Linux 构建通过 pkg-config 使用系统 libgit2。完整移植说明见 [`docs/LINUX.md`](docs/LINUX.md)。

## 运行

```bash
./build/FileDeck [起始目录或文件]
```

常用环境变量：`FILEDECK_SIDECAR`（覆盖 sidecar 路径）、`FILEDECK_SIDECAR_LOG`（sidecar 日志路径）。

## 目录结构

| 路径 | 职责 |
| --- | --- |
| `src/linux/` | Linux 入口 `MainLinux.cpp` 与 POSIX / Qt 平台层：本地目录、文件操作、回收站、拖放、Shell 菜单与图标、终端进程、远程 IPC、GitHub 克隆 |
| `src/ui/` | 共享工作台界面：标签、文件列表、侧栏、终端面板、设置页 |
| `src/main/` | Windows 主线实现（保留用于对照，Linux 构建不编译） |
| `src/sidecar/` | Go 远程 sidecar（SFTP + GitHub 公开仓库请求，Unix domain socket） |
| `tests/linux/` | Linux 冒烟、UI 与网络测试 |
| `third_party/XG-STUDIO-Dev/XGStudio-cpp-UI-Pro/`、`third_party/XG-STUDIO-Dev/XGStudio-cpp-Core/` | UI Pro / Core 源码快照，保留各自 Apache-2.0 许可 |
| `third_party/neovim/libvterm/` | 内置 libvterm 源码，保留上游 MIT 许可 |
| `assets/` | 应用图标（hicolor 16–256px）、Logo 与 `filedeck.desktop` |

开发约定见 [AGENTS.md](AGENTS.md)，Linux 详细说明见 [`docs/LINUX.md`](docs/LINUX.md)。

## 已知限制

- 系统撤销未实现；右键菜单为精简固定项，不含桌面环境特有的压缩、发送到、属性等动词。
- 回收站仅 home trash；远程 SFTP 首版只读，且尚未校验 SSH 主机指纹（`ssh.InsecureIgnoreHostKey`）。
- GitHub 浏览与克隆仅支持公开仓库；分支 / Tag 切换、收藏、文件夹递归下载尚未实现。
- 多显示器与分数缩放仅做过离屏适配，尚未在真实多屏会话验证；非 KDE 环境未实测。
- 第一版不做缩略图、搜索索引、压缩包、云盘同步、diff 编辑器、分支图、插件市场。
- Linux 改动以 `if(WIN32)` / `#ifdef _WIN32` 隔离，但本分支未在 MSVC 下重新编译验证 Windows 构建。

## 许可证

本项目以 **Apache License 2.0** 授权，全文见 [LICENSE](LICENSE)。第三方组件与版权声明见 [NOTICE](NOTICE)。贡献指南见 [CONTRIBUTING.md](CONTRIBUTING.md)，贡献者名单见 [CONTRIBUTORS.md](CONTRIBUTORS.md)。
