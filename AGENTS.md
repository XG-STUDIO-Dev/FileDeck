# Anvil FileDeck 开发约定（Linux Edition）

本文件适用于 `FileDeck` 的 `linux-edition` 分支。默认用中文沟通；修改前先看目录现状和 `git status`，保留用户已有的改动。少写注释，注释只解释约束、设计原因和容易误改的逻辑。

## 产品定位

- FileDeck 是由个人维护、已开源的桌面文件工作台，非公司或企业项目。开发和文档以个人维护者与开源贡献者的需求为准。
- **XG STUDIO** 用于项目命名。系列：**Anvil**。产品：**FileDeck**。完整名称：**XG STUDIO Anvil FileDeck**。
- 本分支是 **IDE 样式的 Linux 文件工作台**原生移植（Qt 6 / Wayland，X11 可回退），不是通用资源管理器克隆，也不是代码 IDE，更不是 Wine 或 Web 套壳。目标是在一个窗口里同时处理本地文件、远程文件、Git 状态和终端。
- Windows 原生版位于 `main` 分支；本分支共享 `src/ui/` 界面代码，但平台实现与构建以 Linux 为准。
- 性能是硬需求，不为了补齐技术栈而更换主框架；Qt 6 只负责窗口、输入、剪贴板、拖放与高分屏，绘制仍走 XG STUDIO C++ UI Pro。

## 技术与职责

| 位置 | 职责 |
| --- | --- |
| `src/linux/` | Linux 平台层与入口：`MainLinux.cpp`（Qt 无边框窗口与自绘标题栏）、POSIX 目录与文件操作、FreeDesktop Trash、inotify、拖放、Shell 菜单与图标、`forkpty` 终端进程、sidecar IPC、GitHub 克隆。 |
| `src/ui/` | 基于 XG STUDIO C++ UI Pro 的共享界面：Dock 布局、ActionRegistry、FileView、TerminalPanel、Workbench、设置页。 |
| `src/sidecar/` | Go 远程文件 sidecar（独立进程 `filedeck-sidecar`），通过 Unix domain socket 提供 SFTP 与 GitHub 公开仓库请求；不要把它用于本地目录热路径。 |
| `src/main/` | Windows 主线实现（保留用于接口对照，Linux 构建不编译）。 |
| `src/xgfs/` | 本地文件系统抽象接口，Linux 实现位于 `src/linux/`。 |
| `assets/` | hicolor 图标、Logo 与 `filedeck.desktop`；系列 Logo 在 `assets/logo/anvil-files-deck.svg`。 |
| `third_party/XG-STUDIO-Dev/XGStudio-cpp-UI-Pro/` | Linux 构建实际使用的 UI Pro 源码快照，保留 Apache-2.0 许可；`XGStudio-cpp-Core` 快照随仓库保留但不参与 Linux 构建。 |
| `third_party/neovim/libvterm/` | 内置 libvterm 源码，保留上游 MIT 许可。 |

技术选型：

- **前端 / 绘制**：C++20，复用 `XGStudio-cpp-UI-Pro`（`xgui` + Fluent 2），绘制后端为 Qt 6 QPainter（输出到 `QImage`）。不要引入 WebView、Electron、GTK 套壳或额外 UI 框架。
- **本地文件**：POSIX `opendir` / `stat` / `rename` / 复制移动；目录监听用 inotify（防抖、合并事件）；回收站遵循 FreeDesktop Trash。Linux 没有 Windows Shell 统一撤销栈，系统撤销返回不可用。
- **远程文件**：Go sidecar，独立进程，通过 Unix domain socket（仅当前用户可访问）和二进制帧通信。sidecar 负责连接、超时、流式读写与背压；不要用 cgo 把 Go 嵌进 C++ 进程。
- **Git**：系统 libgit2（pkg-config，≥ 1.9）负责状态与本地克隆；第一版不做 diff 编辑器和分支图。
- **终端**：`forkpty` 启动 `$SHELL`（默认 `/bin/bash` 登录 shell）+ 成熟 VT 解析库 libvterm；不要从零手写 ANSI 解析。
- **编译**：GCC 或 Clang（`-fPIC -Wall -Wextra`），CMake ≥ 3.24；不要写死个人机器绝对路径。

## 界面结构

```text
┌────────────────────────────────────────────────────────┐
│ Logo | Anvil FileDeck             最小化 最大化 关闭   │
├────────────────────────────────────────────────────────┤
│ 菜单 | 快捷操作 | 命令面板 | 视图切换 / 更多操作       │
├──────────┬────────────────────────────────┬────────────┤
│ 工具箱   │ 文件夹标签栏                   │ 标签       │
│ 远程文件 │ 导航 | 地址栏 / 面包屑 | 筛选  │ 快速访问   │
│ Git 更改 │ 名称 | 类型 | 修改时间 | 大小  │ 收藏夹     │
│ Git 提交 │ 虚拟文件列表                   │ 此电脑     │
│          │ 状态栏                         │            │
│          ├────────────────────────────────┤            │
│          │ 终端标签栏与终端内容           │            │
└──────────┴────────────────────────────────┴────────────┘
```

- 窗口使用 Qt 无边框窗口（`Qt::Window | Qt::FramelessWindowHint`）+ 自绘标题栏；标题栏左侧使用 `assets/logo/anvil-files-deck.svg` 栅格化出来的项目 Logo，不另画替代图标。窗口拖动、最大化/还原、最小化、关闭、圆角与阴影需在 Wayland 与 X11 回退下都可用。
- 顶栏的操作菜单、命令面板、快捷操作和快捷键必须共用 `ActionRegistry`：命令 ID、标题、图标、快捷键、启用条件、执行函数只注册一次。
- 所有面板都接入统一的 View 系统：可关闭、可从“视图”菜单恢复，显示状态/尺寸写 JSON 持久化。分隔条必须始终可见的拖动带和把手，不能只做透明热区。
- 第一版只做分隔条缩放、关闭/恢复和布局持久化；跨区域拖拽停靠放二期，不要一上来做完整 VS Code docking。
- 左侧“工具箱”先放高频动作入口，不要变成插件平台或脚本市场。
- Git 更改和 Git 提交页签由用户独立开关，切换目录时保留选中页；仓库外显示“此目录非 Git 目录”。
- 右侧“标签”先做简单路径映射 + 本地存储；快速访问、收藏夹、此电脑、网络位置统一走地点 / Provider 列表。
- 边界说死：IDE 样式可以，不做代码编辑器、LSP、扩展市场。

### 文件夹与终端标签

- 文件夹和终端都保留连体标签，共用 `Workbench::ComputeTabs` 计算绘制和命中范围。选中项只圆上两角，底边与内容区同色相接，底部分隔线在选中项下断开，两侧用小圆弧过渡。
- 标签过多时保持选中项可见，同屏切换时保持标签位置稳定。标题、`×`、`+` 和前后切换按钮分别处理悬停和点击；隐藏的 `×` 不能触发关闭。保留 `Ctrl+T` 新建文件夹标签、`Ctrl+Shift+T` 新建终端标签。
- 每个文件夹标签独立持有 `FileView`、历史、滚动和选区，至少保留一个标签。路径写入 `layout.json` 的 `fileTabs`，恢复后按需加载。每个终端标签独立持有 `forkpty` + libvterm 会话，后台会话也要 `Poll`，避免管道阻塞。
- 目录快照按请求路径投递。文件操作结果按 `FileOperationRequest::origin` 匹配发起标签的稳定 ID，同路径的多个标签也要隔离。忽略已关闭标签的回执；后台标签需要刷新时延至再次激活。

### 详细信息视图

- `FileView::Layout` 按中央文件区宽度调用 `ColumnsFor`。表头、文件行和重命名框共用列边界，大小右对齐，预留滚动条空间。宽窗口让四列分摊新增空间；收窄时依次隐藏类型、修改时间、大小，始终保留名称。
- 整个可见列头都能触发排序，用强调色和箭头标明当前列及方向。长文件名按实测宽度省略，空间允许时保留扩展名。重命名框限制在名称列内。
- “此电脑”按挂载点名称和总容量布局，窄栏将容量信息移到名称下方。SFTP 只读徽章要避开地址、筛选和列标题，点击徽章不能触发排序。

## 性能与线程模型

目标是：首屏 100–200ms 内出现、10 万项目录不堵 UI、滚动不掉帧；以实际测量为准。

- **UI 线程只做输入和渲染**，禁止同步目录枚举、图标查询、文件操作或网络请求。
- 目录枚举在 worker 线程进行，按批回传 UI；导航时取消上一轮枚举（generation / cancel token）。`Listing::sortedByName` 表示文件夹优先、名称升序，部分快照和增量更新也须满足该顺序。
- 文件列表必须虚拟化，只绘制可见行；不要每个条目创建控件或预加载位图。`FileView::Paint` 要先调用 `scroll_.Paint` 再调用 `DrawIcons`，保证首帧有数据时就能看到文件行。
- 图标通过后台队列加载（桌面图标主题 / 文件类型关联），带 LRU 缓存；加载完成前显示通用占位图标，绝不把阻塞 I/O 塞进绘制循环。
- 复制 / 移动 / 重命名 / 删除走后台队列，并处理取消与错误快照；跨文件系统（EXDEV）回退为复制后删除。
- 文件监听用 inotify，防抖、合并事件后增量更新列表；不要在每次事件里整目录重扫。
- 远程操作不占 UI 线程：Go sidecar 负责连接、超时、重试、流式读写和背压；sidecar 崩溃时 UI 仍应存活并可重连。

## Go sidecar 约定

- 独立可执行文件 `filedeck-sidecar`，随应用放在输出目录；不要显示控制台窗口。默认懒启动，仅在首次远程 / GitHub 操作或显式 `WaitReady` 时拉起，应用启动时不提前创建 sidecar 进程。
- 使用 Unix domain socket，socket 权限仅允许当前用户访问；协议带版本握手，支持取消、分块列表、流式读写和背压。
- 列表 / 元数据批量返回，避免逐文件 RPC；文件内容分块传输，禁止无界缓冲。
- 第一版只实现 SFTP；WebDAV / S3 / FTP 等后续按真实需求加，不要提前堆协议。
- 首版 SSH 不校验 known_hosts / 主机指纹（`ssh.InsecureIgnoreHostKey`），属于已知限制，接入保存的主机指纹前必须在文档和汇报里说明。

## UI 与资源

- 界面按 Fluent 2，深浅两套；优先用 UI Pro 已有控件和 `VirtualList` / `Input` / `AutoSuggestBox` / `Menu` / `Popover` / `Dialog` / `ScrollView`，不要在应用层复制一套控件。
- 使用 UI Pro 前先看它的 `docs/plan/Controls.md`，确认控件成熟度；缺什么就在 UI Pro 里补或明确放在应用层，不绕开自研库另起炉灶。
- 文件图标采用硬边高对比矢量风格，不用柔和圆角底和发虚小字；16px 仍要清楚。
- Logo 是 Anvil 铁砧剪影 + 低透明度文件夹衬底；不要加渐变、光效或复杂装饰。
- Linux 桌面集成：`assets/filedeck.desktop`、hicolor 16–256px 图标、窗口图标由 `assets/logo/filedeck.png` 嵌入资源。

## 第一版范围

先做：布局 + 命令面板 / 快捷键 + 本地文件列表 + 地址栏 / 面包屑、排序过滤、基本文件操作、收藏夹 / 快速访问 / 此电脑、Git 更改 / 提交、SFTP 远程文件、终端。

第一版不做：缩略图、搜索索引、压缩包、云盘同步、系统级右键菜单扩展、diff 编辑器、分支图、跨区拖拽停靠、插件市场。

## 构建与验证

Linux（以 Arch 包名为例）需要 `base-devel cmake pkgconf qt6-base qt6-svg libgit2 go git`。在仓库根目录运行：

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
ctest --test-dir build -R '^linux\.' --output-on-failure
cmake --install build --prefix ~/.local
```

- 产物为 `build/FileDeck` 与 `build/filedeck-sidecar`；找不到 `go` 时 sidecar 目标跳过并警告。
- `ctest` 覆盖 `linux.core`、`linux.ui`、`linux.network`、`linux.sidecar`；离线环境用 `ctest --test-dir build -LE network --output-on-failure`。
- `linux.ui` 与 `linux.network` 通过 `QT_QPA_PLATFORM=offscreen` 离屏运行，不弹可见窗口；不要在用户主桌面弹出 GUI 窗口。
- 本分支未在 MSVC 下重新验证 Windows 构建；Windows 构建与回归见 `main` 分支。

| 改动范围 | 重点回归 |
| --- | --- |
| 本地目录 / 导航 / 回收站 | `linux.core`（枚举、inotify、文件操作、Trash、EXDEV、权限错误）；`linux.ui`（地址栏、导航、重命名 / 复制 / 移动 / 删除、回收站还原与清空）。 |
| 文件列表 / 布局 / 标签 / 终端 | `linux.ui`（Qt 离屏驱动 Workbench + 真实 POSIX 后端，多标签、双栏、主题与布局持久化、终端面板、拖放目标）。 |
| 远程 / GitHub / 克隆 | `linux.core`（sidecar 错误路径、GitHub 路径解析、libgit2 本地克隆）；`linux.network`（需联网：真实 GitHub 与 HTTPS 克隆）；`linux.sidecar`（Go 单元测试）。 |
| 菜单 / 图标 / 桌面集成 | `linux.core`（Shell 菜单、图标缓存）；`linux.ui`（右键与 Shell 菜单）；手动检查 `.desktop`、hicolor 图标与安装路径。 |

- 代码落地后按改动范围完成编译和相关验证；未实测的性能、内存或兼容性结论必须标注“未验证”，不要把目标写成结果。
- 需要确认 Wayland / X11 回退、KDE 与非 KDE 桌面差异时，写明实际测试环境；不要假设所有桌面环境一致。
- 修改 sidecar 后在 `src/sidecar/` 运行 `go vet ./...` 与 `go test ./...`（或 `ctest -R '^linux\.sidecar$'`）。

## Git 与汇报

- 本分支为 `linux-edition`，远端 `origin` 为 `XG-STUDIO-Dev/FileDeck`。每次完成一轮修改（含文档）后，按范围验证并创建本地提交，汇报提交哈希。
- 提交前区分已有改动和本轮改动，只暂存本轮相关文件，排除 `build/`、构建产物、日志和临时截图。
- 汇报主要变化、验证结果、未验证项；构建 / 测试受阻时直接说明剩余工作。
- 项目许可证为 Apache-2.0，见 `LICENSE`、`NOTICE` 与 `CONTRIBUTORS.md`。新建自有源码文件必须在文件头加入完整 Apache-2.0 许可头（格式见现行源文件与 `CONTRIBUTING.md`）；`third_party/` 第三方代码保留原许可证并登记到 `NOTICE`。
