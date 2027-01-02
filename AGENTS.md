# Anvil FileDeck 开发约定

本文件适用于 `V1` 仓库。默认用中文沟通；修改前先看目录现状和 `git status`，保留用户已有的改动。少写注释，注释只解释约束、设计原因和容易误改的逻辑。

## 产品定位

- FileDeck 是由个人维护、已开源的 Windows 小项目，非公司或企业项目，也非专有项目。开发和文档以个人维护者与开源贡献者的需求为准。
- **XG STUDIO** 用于项目命名。系列：**Anvil**。产品：**FileDeck**。完整名称：**XG STUDIO Anvil FileDeck**。
- 这是一个 **IDE 样式的 Windows 文件工作台**，不是通用资源管理器克隆，也不是代码 IDE。目标是在一个窗口里同时处理本地文件、远程文件、Git 状态和终端。
- 性能是硬需求，不为了补齐 .NET / Go 产品线而更换主技术栈。先按需求选型，再谈语言线。
- 旧 **Anvil Web Studio** 不再对外；`Anvil` 现在作为工具系列名复用。

## 技术与职责

| 位置 | 职责 |
| --- | --- |
| `src/main/` | C++ 前端入口、生命周期、窗口、本地文件 Provider、Win32/Shell 集成、与 sidecar 的 IPC，以及模块装配。 |
| `src/ui/` | 基于 XG STUDIO C++ UI Pro 的界面：Dock 布局、ActionRegistry、文件列表以及左右栏/底部面板。 |
| `src/sidecar/` | C++ 远程文件 sidecar（独立进程 `filedeck-sidecar.exe`），基于 libssh2 + WinHTTP + Win32 命名管道；第一版只支持 SFTP；不要把它用于本地目录热路径。 |
| `assets/` | 图标、主题和静态资源。系列 Logo 在 `assets/logo/anvil-files-deck.svg`。 |
| `third_party/XG-STUDIO-Dev/XGStudio-cpp-UI-Pro/`、`third_party/XG-STUDIO-Dev/XGStudio-cpp-Core/` | 随仓库交付的 UI Pro / Core 源码快照，构建默认使用这两份副本，保留各自 Apache-2.0 许可。 |
| `third_party/<owner>/<repo>/` | 需要随仓库交付的第三方源码；不要只放一个 README 占位。 |

技术选型：

- **前端**：C++20，优先复用 `XGStudio-cpp-UI-Pro`（`xgui` + `xguifluent2`，D3D11 / Direct2D 1.1 / DirectWrite / DirectComposition，Fluent 2）。不要引入 WebView、Electron、Avalonia 或 .NET UI 壳。
- **本地文件**：C++。接入 `XGStudio-cpp-Core` 的 FS / Watch / Crash / Secure 等实际能力，不要只链接基础模块或把源码放进 `third_party` 当摆设。Win32 Shell（图标、`IFileOperation`、拖放、右键）也留在 C++。
- **远程文件**：C++ sidecar，独立进程，通过命名管道和二进制帧通信。使用 libssh2 处理 SSH/SFTP、WinHTTP 处理 GitHub API，保留流式 I/O 与背压；不要为了远程功能把网络或 SSH 阻塞带进主进程。
- **Git**：优先复用 GitForge 已验证的命令封装/状态解析；第一版不做 diff 编辑器和分支图。
- **终端**：用 ConPTY + 成熟 VT 解析库（已内置 `third_party/neovim/libvterm`），不要从零手写 ANSI 解析；回退默认保持 PowerShell，不要悄悄换成 cmd。

C++ 统一使用 MSVC `/MD`（不用 `/MT`），VC 运行库随应用 app-local 部署，安装包只附带实际依赖的 `msvcp140.dll`、`msvcp140_atomic_wait.dll`、`vcruntime140.dll`、`vcruntime140_1.dll`。Release 保持 `/O2`，启用 `/Gy` + `/Gw` + `/OPT:REF` + `/OPT:ICF` 压缩体积，不启用 `/GL` + `/LTCG`（实测会导致部分 clone/transfer 测试访问冲突）。接入 Core / UI Pro 时优先检查现有本地副本和 CMake 目标，通过路径变量或子模块引用，不要写死个人机器的绝对路径。新增模块后同步更新 Core 的 Info 模块清单（如果该版本要求）。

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

- 窗口标题栏自绘（顶部 30px，左侧绘制项目 Logo（由 `assets/logo/anvil-files-deck.svg` 栅格化的像素，不另画替代图标）、标题和最小化/最大化/关闭矢量按钮），原生窗口样式保留 `WS_OVERLAPPEDWINDOW` 并用 `WM_NCCALCSIZE=0` 扩展客户区；命中测试把标题区映射为 `HTCAPTION`、三个按钮映射为 `HTMINBUTTON`/`HTMAXBUTTON`/`HTCLOSE`（最大化时与四边外 5px 物理像素缩放热区一并处理，按钮按下/弹起自行接管并在弹起时执行最小化、最大化-还原或 `WM_CLOSE`），从而保留系统拖动、双击最大化、Aero Snap、Win11 Snap 布局与 DWM 圆角阴影，最大化矩形由 `WM_GETMINMAXINFO` 钳制到工作区。
- 顶栏的操作菜单、命令面板、快捷操作和快捷键必须共用 `ActionRegistry`：命令 ID、标题、图标、快捷键、启用条件、执行函数只注册一次。
- 所有面板都接入统一的 View 系统：可关闭、可从“视图”菜单恢复，显示状态/尺寸写 JSON 持久化。分隔条必须有始终可见的拖动带和把手，不能只做透明热区。
- 第一版只做分隔条缩放、关闭/恢复和布局持久化；跨区域拖拽停靠放二期，不要一上来做完整 VS Code docking。
- 左侧的“工具箱”先放高频动作入口，不要变成插件平台或脚本市场。
- Git 更改和 Git 提交页签由用户独立开关，切换目录时保留选中页；仓库外显示“此目录非Git目录”。后台用 `git rev-parse --show-toplevel --is-inside-work-tree` 判断，兼容子目录和 worktree 的 `.git` 文件。查询状态用 `git --no-optional-locks status`，避免写入索引触发根目录监听；查询结束主动通知 UI。
- 右侧“标签”先做简单路径映射 + 本地存储，不要碰 NTFS ADS；快速访问、收藏夹、此电脑、网络位置统一走地点/Provider 列表。
- 边界说死：IDE 样式可以，不做代码编辑器、LSP、扩展市场；否则会重新变成 Web Studio。

### 文件夹与终端标签

- 文件夹和终端都保留连体标签，共用 `Workbench::ComputeTabs` 计算绘制和命中范围。选中项只圆上两角，底边与内容区同色相接，底部分隔线在选中项下断开，两侧用小圆弧过渡。相邻非活动项之间保留 1 个物理像素的分隔线。连体轮廓在栏内画完，向下延伸再裁剪会在局部重绘时盖住导航按钮。
- 标签过多时保持选中项可见，同屏切换时保持标签位置稳定。标题、`×`、`+` 和前后切换按钮分别处理悬停和点击；隐藏的 `×` 不能触发关闭。保留 `Ctrl+T` 新建文件夹标签、`Ctrl+Shift+T` 新建终端标签。
- 每个文件夹标签独立持有 `FileView`、历史、滚动和选区，至少保留一个标签。路径写入 `layout.json` 的 `fileTabs`，恢复后按需加载。每个终端标签独立持有 ConPTY + libvterm 会话，后台会话也要 `Poll`，避免管道阻塞。
- 目录快照按请求路径投递。文件操作结果按 `FileOperationRequest::origin` 匹配发起标签的稳定 ID，同路径的多个标签也要隔离。忽略已关闭标签的回执；后台标签需要刷新时延至再次激活，避免打断当前标签的枚举。

### 详细信息视图

- `FileView::Layout` 按中央文件区宽度调用 `ColumnsFor`。表头、文件行和重命名框共用列边界，大小右对齐，预留滚动条空间。宽窗口让四列分摊新增空间；收窄时依次隐藏类型、修改时间、大小，始终保留名称。
- 整个可见列头都能触发排序，用强调色和箭头标明当前列及方向。长文件名按实测宽度省略，空间允许时保留扩展名。重命名框限制在名称列内。
- “此电脑”按驱动器名称和总容量布局，窄栏将容量信息移到名称下方。SFTP 只读徽章要避开地址、筛选和列标题，点击徽章不能触发排序。

## 性能与线程模型

目标是：首屏 100–200ms 内出现、10 万项目录不堵 UI、滚动不掉帧；以实际测量为准。

- **UI 线程只做输入和渲染**，禁止同步目录枚举、Shell 图标查询、文件操作或网络请求。
- 目录枚举在 worker 线程进行：首批约 512 行或 2ms 内尽快出屏，之后按约 16ms 合并成批回传 UI；导航时取消上一轮枚举（generation/cancel token）。
- `Listing::sortedByName` 表示文件夹优先、名称升序。标记为有序的部分快照和增量更新也须满足该顺序；默认排序时复用后台结果。
- 文件列表必须虚拟化，只绘制可见行；不要每个条目创建控件或预加载位图。UI Pro 的 `VirtualList` 在绘制时更新可见范围，`FileView::Paint` 要先调用 `scroll_.Paint` 再调用 `DrawIcons`，保证首帧有数据时就能看到文件行。
- 图标通过后台 STA 队列调用 `IShellItemImageFactory` 等技术，带 LRU 缓存；加载完成前显示通用图标，绝不把 Shell 调用塞进绘制循环。
- 复制/移动/重命名/删除优先走 `IFileOperation`，把进度、撤销、提权交给系统；所有操作走后台队列。
- 文件监听用 `ReadDirectoryChangesW`（或 Core Watch 的封装），防抖、合并事件后增量更新列表；不要在每次事件里整目录重扫。
- 远程操作不占 UI 线程：C++ sidecar 负责连接、超时、流式读写和背压；sidecar 崩溃时 UI 仍应存活并可重连。

## 远程 sidecar 约定

- 独立可执行文件，随应用放在输出目录；不要显示控制台窗口。默认懒启动，仅在首次远程/GitHub 操作或显式 `WaitReady` 时拉起，应用启动时不提前创建 sidecar 进程。
- 命名管道仅允许当前用户访问；协议带版本握手，支持取消、分块列表、流式读写和背压。
- 列表/元数据批量返回，避免逐文件 RPC；文件内容分块传输，禁止无界缓冲。
- 第一版只实现 SFTP；WebDAV / S3 / FTP 等后续按真实需求加，不要提前堆协议。
- 首版 SSH 不校验 known_hosts / 主机指纹（libssh2 直接握手），属于已知限制，接入保存的主机指纹前必须在文档和汇报里说明。

## UI 与资源

- 界面按 Fluent 2，深浅两套；优先用 UI Pro 已有控件和 `VirtualList` / `Input` / `AutoSuggestBox` / `Menu` / `Popover` / `Dialog` / `ScrollView`，不要在应用层复制一套控件。
- 使用 UI Pro 前先看它的 `docs/plan/Controls.md`，确认控件成熟度；缺什么就在 UI Pro 里补或明确放在应用层，不绕开自研库另起炉灶。
- 文件图标采用硬边高对比矢量风格，不用柔和圆角底和发虚小字；16px 仍要清楚。
- Logo 是 Anvil 铁砧剪影 + 低透明度文件夹衬底；不要加渐变、光效或复杂装饰。
- 需要确认 Windows Server 2025 上的 Mica / DirectComposition 和图标字体回落是否正常；不能把它们当成已在所有目标机器上验证。

## 第一版范围

先做：Dock 布局 + 命令面板/快捷键 + 本地文件列表 + 地址栏/面包屑、排序过滤、基本文件操作、收藏夹/快速访问/此电脑、Git 更改/提交、SFTP 远程文件。

第一版不做：缩略图、搜索索引、压缩包、云盘同步、系统级右键菜单扩展、Shell 扩展、网络位置深度浏览、diff 编辑器、分支图、跨区拖拽停靠、插件市场。远程和终端可以按阶段后置，但不要把临时外挂方案当最终实现。

## 构建与验证

Windows x64、Visual Studio 2022（桌面 C++ 工作负载、Windows SDK、VC 运行库）、CMake 3.24+。在 `V1` 下运行；构建默认使用 `third_party/XG-STUDIO-Dev/` 内随仓库交付的 UI Pro 与 Core 源码快照，不需要额外设置 `XGSTUDIO_ROOT`：

```powershell
cmake -S . -B .build -G "Visual Studio 17 2022" -A x64
cmake --build .build --config Release --parallel 2
ctest --test-dir .build -C Release -R '^(core\.|ui\.|remote\.)' --output-on-failure
cmake --install .build --config Release --prefix .build/package
```

- 如需使用外部工作副本，在首次配置时分别传 `-DXG_CORE_DIR=<源码目录>`、`-DXG_UI_PRO_DIR=<源码目录>`；更新内置快照时同步替换 `third_party/XG-STUDIO-Dev/` 下对应目录。
- 程序为 `.build/Release/FileDeck.exe`，可传入一个目录参数，默认浏览当前工作目录。安装目录包含程序、`filedeck-sidecar.exe` 和 app-local VC 运行库；sidecar 作为 C++ 目标随主构建生成并静态链接 libssh2（也可用环境变量 `FILEDECK_SIDECAR` 覆盖 sidecar 路径）。
- 上述 `ctest` 命令只选 FileDeck 测试。UI Pro 还会注册 `XGUI.*` 测试，默认构建不生成这些测试程序。性能基准 `FileDeckBench` 也要单独构建，运行前确认临时目录可容纳 10 万个文件。

| 改动范围 | 重点回归 |
| --- | --- |
| 本地目录与导航 | `core.local` 验证枚举、排序和监听；`ui.navigation` 验证地址栏、历史和筛选；`ui.locations` 验证设备状态、窄栏和 SFTP 只读入口。 |
| 文件列表 | `ui.offscreen` 验证虚拟化并生成 `light.png`、`dark.png`；`ui.views` 验证四种视图、表头首帧对齐、宽窄切换、排序命中和重命名范围。 |
| 文件夹与终端标签 | `ui.tabs` 验证连体标签接缝、圆弧与分隔线、导航按钮局部重绘和悬停提示、溢出切换、关闭按钮命中、目录快照与操作回执归属、终端会话隔离。 |
| 窗口与重绘 | `ui.titlebar` 验证标题栏几何、悬停和最大化图标；`ui.composition` 用隐藏窗口验证 DirectComposition；`ui.dirty` 比对局部重绘像素，检查菜单和面板关闭后的残影及悬停状态。 |
| 终端交互 | `ui.terminal-ui` 注入 libvterm 历史，验证滚动、拖选和复制。保留 `IsolateTerminalClipboard()` 在 COM 初始化前创建的非交互窗口站和桌面；隔离失败时停止测试，禁止回退到用户剪贴板。 |
| 远程文件 | `core.remote` 验证真实 sidecar 握手和连接失败事件；`remote.sidecar` 运行 `tests/SidecarTests.cpp`，用本地模拟 GitHub HTTP 服务验证协议、目录、预览、下载、取消和限制逻辑。 |

- 代码落地后按改动范围完成编译和相关验证；所有测试（包括人工验收）均使用离屏渲染。若底层 API 必须提供 HWND，只能创建隐藏窗口；禁止在用户主桌面创建或弹出可见 GUI 窗口。
- 用无头 Edge/Chrome 做界面测试时，只清理本次启动的进程树，禁止按进程名批量关闭浏览器。
- 未实测的性能、内存或兼容性结论必须标注“未验证”，不要把目标写成结果。

## Git 与汇报

- `V1` 已初始化本地 Git，主分支为 `main`。每次完成一轮修改（含文档）后，按范围验证并创建本地提交，汇报提交哈希。
- 仓库已发布在 GitHub：`XG-STUDIO-Dev/FileDeck`，远端为 `origin`，主分支 `main`。按维护者要求提交并推送。
- 提交前区分已有改动和本轮改动，只暂存本轮相关文件，排除 `.build/`、构建产物、日志和临时截图。
- 汇报主要变化、验证结果、未验证项；构建/测试受阻时直接说明剩余工作。
- 项目许可证为 Apache-2.0，见 `LICENSE`、`NOTICE` 与 `CONTRIBUTORS.md`。新建自有源码文件必须在文件头加入完整 Apache-2.0 许可头（格式见现行源文件与 `CONTRIBUTING.md`）；`third_party/` 第三方代码保留原许可证并登记到 `NOTICE`。
