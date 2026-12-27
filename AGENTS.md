# Anvil FileDeck 开发约定

本文件适用于 `V1` 仓库。默认用中文沟通；修改前先看目录现状和 `git status`，保留用户已有的改动。少写注释，注释只解释约束、设计原因和容易误改的逻辑。

## 产品定位

- FileDeck 是由个人维护、希望将来开源的小项目，非公司或企业项目，也非专有项目。开发和文档以个人维护者与开源贡献者的需求为准。
- **XG STUDIO** 用于项目命名。系列：**Anvil**。产品：**FileDeck**。完整名称：**XG STUDIO Anvil FileDeck**。
- 这是一个 **IDE 样式的 Windows 文件工作台**，不是通用资源管理器克隆，也不是代码 IDE。目标是在一个窗口里同时处理本地文件、远程文件、Git 状态和终端。
- 性能是硬需求，不为了补齐 .NET / Go 产品线而更换主技术栈。先按需求选型，再谈语言线。
- 旧 **Anvil Web Studio** 不再对外；`Anvil` 现在作为工具系列名复用。

## 技术与职责

| 位置 | 职责 |
| --- | --- |
| `src/main/` | C++ 前端入口、生命周期、窗口、本地文件 Provider、Win32/Shell 集成、与 Go sidecar 的 IPC，以及模块装配。 |
| `src/ui/` | 基于 XG STUDIO C++ UI Pro 的界面：Dock 布局、ActionRegistry、文件列表以及左右栏/底部面板。 |
| `src/sidecar/` | Go 远程文件 sidecar（独立进程 `filedeck-sidecar.exe`），第一版只支持 SFTP；不要把它用于本地目录热路径。 |
| `assets/` | 图标、主题和静态资源。系列 Logo 在 `assets/logo/anvil-files-deck.svg`。 |
| `third_party/<owner>/<repo>/` | 需要随仓库交付的第三方源码；不要只放一个 README 占位。 |

技术选型：

- **前端**：C++20，优先复用 `XGStudio-cpp-UI-Pro`（`xgui` + `xguifluent2`，D3D11 / Direct2D 1.1 / DirectWrite / DirectComposition，Fluent 2）。不要引入 WebView、Electron、Avalonia 或 .NET UI 壳。
- **本地文件**：C++。接入 `XGStudio-cpp-Core` 的 FS / Watch / Crash / Secure 等实际能力，不要只链接基础模块或把源码放进 `third_party` 当摆设。Win32 Shell（图标、`IFileOperation`、拖放、右键）也留在 C++。
- **远程文件**：Go sidecar，独立进程，通过命名管道和二进制帧/Protobuf 通信。发挥 Go 在并发 I/O、网络、连接池、重试和内存安全上的优势；不要用 cgo 把 Go 嵌进 C++ 进程。
- **Git**：优先复用 GitForge 已验证的命令封装/状态解析；第一版不做 diff 编辑器和分支图。
- **终端**：用 ConPTY + 成熟 VT 解析库（已内置 `third_party/neovim/libvterm`），不要从零手写 ANSI 解析；回退默认保持 PowerShell，不要悄悄换成 cmd。

C++ 统一使用 MSVC `/MD`（不用 `/MT`），VC 运行库随应用 app-local 部署。接入 Core / UI Pro 时优先检查现有本地副本和 CMake 目标，通过路径变量或子模块引用，不要写死个人机器的绝对路径。新增模块后同步更新 Core 的 Info 模块清单（如果该版本要求）。

## 界面结构

```text
┌ 自绘标题栏：Logo | Anvil FileDeck | 最小化 最大化 关闭 ┐
├ 顶栏：操作 | 命令面板 | 快捷操作 | 地址栏 ─────────────┤
├──────────┬────────────────────────────┬──────────────┤
│ 左栏      │ 文件夹标签栏（多标签 + 切换） │ 右栏          │
│          │ 中央：虚拟文件列表           │ 右栏          │
│ 工具箱    │                            │ 标签          │
│ 远程文件  │                            │ 快速访问      │
│ Git 更改  │                            │ 收藏夹        │
│ Git 提交  │                            │ 此电脑        │
│          ├────────────────────────────┤              │
│          │ 底部：多标签终端（夹在两栏间）│              │
└──────────┴────────────────────────────┴──────────────┘
```

- 窗口标题栏自绘（顶部 30px，左侧绘制项目 Logo（由 `assets/logo/anvil-files-deck.svg` 栅格化的像素，不另画替代图标）、标题和最小化/最大化/关闭矢量按钮），原生窗口样式保留 `WS_OVERLAPPEDWINDOW` 并用 `WM_NCCALCSIZE=0` 扩展客户区；命中测试把标题区映射为 `HTCAPTION`、三个按钮映射为 `HTMINBUTTON`/`HTMAXBUTTON`/`HTCLOSE`（最大化时与四边外 5px 物理像素缩放热区一并处理，按钮按下/弹起自行接管并在弹起时执行最小化、最大化-还原或 `WM_CLOSE`），从而保留系统拖动、双击最大化、Aero Snap、Win11 Snap 布局与 DWM 圆角阴影，最大化矩形由 `WM_GETMINMAXINFO` 钳制到工作区。
- 顶栏的操作菜单、命令面板、快捷操作和快捷键必须共用 `ActionRegistry`：命令 ID、标题、图标、快捷键、启用条件、执行函数只注册一次。
- 文件夹与终端标签栏均采用连体标签样式（选中项实底、只圆上两角，底边与下方内容区同色无缝衔接并断开底部分隔线；未选中标签平铺相邻，非活动相邻项之间以 1px 分隔线区分）：中央文件区与底部终端都支持多标签页：每个文件夹标签持有独立的 `FileView`（各自的历史、滚动和选区互不覆盖，后台标签的异步目录快照按路径投递回所属标签），底部终端每个标签持有独立的 ConPTY + libvterm 会话（后台会话继续 `Poll` 读取管道避免阻塞）。支持标签点击切换、`×` 关闭、`+` 新建及快捷键 `Ctrl+T`（新建文件夹标签）/`Ctrl+Shift+T`（新建终端标签）；文件夹标签至少保留一个；文件夹标签路径写入 `layout.json` 的 `fileTabs` 并在重新激活时懒加载。
- 所有面板都接入统一的 View 系统：可关闭、可从“视图”菜单恢复，显示状态/尺寸写 JSON 持久化。分隔条必须有始终可见的拖动带和把手，不能只做透明热区。
- 第一版只做分隔条缩放、关闭/恢复和布局持久化；跨区域拖拽停靠放二期，不要一上来做完整 VS Code docking。
- 左侧的“工具箱”先放高频动作入口，不要变成插件平台或脚本市场。
- Git 更改/Git 提交只在当前目录处于 Git 仓库时显示；用 `git rev-parse --show-toplevel --is-inside-work-tree` 判断，兼容 worktree 的 `.git` 文件。
- 右侧“标签”先做简单路径映射 + 本地存储，不要碰 NTFS ADS；快速访问、收藏夹、此电脑、网络位置统一走地点/Provider 列表。
- 边界说死：IDE 样式可以，不做代码编辑器、LSP、扩展市场；否则会重新变成 Web Studio。

## 性能与线程模型

目标是：首屏 100–200ms 内出现、10 万项目录不堵 UI、滚动不掉帧；以实际测量为准。

- **UI 线程只做输入和渲染**，禁止同步目录枚举、Shell 图标查询、文件操作或网络请求。
- 目录枚举在 worker 线程进行，按约 16ms 合并成批回传 UI；导航时取消上一轮枚举（generation/cancel token）。
- 文件列表必须虚拟化，只绘制可见行；不要每个条目创建控件或预加载位图。
- 图标通过后台 STA 队列调用 `IShellItemImageFactory` 等技术，带 LRU 缓存；加载完成前显示通用图标，绝不把 Shell 调用塞进绘制循环。
- 复制/移动/重命名/删除优先走 `IFileOperation`，把进度、撤销、提权交给系统；所有操作走后台队列。
- 文件监听用 `ReadDirectoryChangesW`（或 Core Watch 的封装），防抖、合并事件后增量更新列表；不要在每次事件里整目录重扫。
- 远程操作不占 UI 线程：Go sidecar 负责连接、超时、重试、流式读写和背压；sidecar 崩溃时 UI 仍应存活并可重连。

## Go sidecar 约定

- 独立可执行文件，随应用放在输出目录；不要显示控制台窗口。
- 命名管道仅允许当前用户访问；协议带版本握手，支持取消、分块列表、流式读写和背压。
- 列表/元数据批量返回，避免逐文件 RPC；文件内容分块传输，禁止无界缓冲。
- 第一版只实现 SFTP；WebDAV / S3 / FTP 等后续按真实需求加，不要提前堆协议。
- 首版 SSH 不校验 known_hosts / 主机指纹（`ssh.InsecureIgnoreHostKey`），属于已知限制，接入保存的主机指纹前必须在文档和汇报里说明。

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

Windows x64、Visual Studio 2022（桌面 C++ 工作负载、Windows SDK、VC 运行库）、CMake 3.24+。在 `V1` 下运行，`XGSTUDIO_ROOT` 环境变量指向两个源码库的共同父目录：

```powershell
cmake -S . -B .build -G "Visual Studio 17 2022" -A x64
cmake --build .build --config Release --parallel 2
ctest --test-dir .build -C Release --output-on-failure
cmake --install .build --config Release --prefix .build/package
```

- 依赖目录默认名为 `XGStudio-cpp-Core` 和 `XGStudio-cpp-UI-Pro`。也可在首次配置时传 `-DXGSTUDIO_ROOT=<共同父目录>`，或分别用 CMake 变量 `XG_CORE_DIR`、`XG_UI_PRO_DIR` 指定源码根目录。
- 程序为 `.build/Release/FileDeck.exe`，可传入一个目录参数，默认浏览当前工作目录。安装目录包含程序、`filedeck-sidecar.exe` 和 app-local VC 运行库；sidecar 由 CMake 调用 Go 工具链构建（找不到 `go` 时警告并跳过；也可用环境变量 `FILEDECK_SIDECAR` 覆盖 sidecar 路径）。
- `core.local` 使用临时目录验证枚举和监听；`ui.navigation` 离屏验证地址栏、面包屑、导航历史和筛选焦点；`ui.offscreen` 在构建目录生成 `light.png`、`dark.png`；`ui.composition` 用隐藏窗口验证 DirectComposition；`ui.dirty` 离屏模拟局部 `rcPaint` 与 `WM_TIMER` 先后顺序，差分比对场景纹理像素，验证切换/关闭下拉菜单与关闭终端面板无残影且菜单关闭后不残留悬停项；`ui.terminal-ui` 不依赖 ConPTY 直接注入 libvterm 滚屏历史，离屏验证小数滚轮平滑滚动与即时脏区重绘、滚动条滑块拖动、鼠标拖拽选区高亮、`Ctrl+C`/右键复制到剪贴板；`ui.tabs` 离屏验证文件夹多标签切换与后台快照隔离路由、终端多标签会话缓冲独立与标签栏鼠标切换；`ui.titlebar` 离屏验证自绘标题栏几何、关闭按钮悬停红底和最大化/还原图标切换；`core.remote` 启动真实 sidecar 验证握手和连接失败事件；`remote.sidecar` 在 `src/sidecar/` 运行 Go 端到端测试（内置 ssh+sftp 测试服务器）。

- 代码落地后按改动范围完成编译和相关验证；所有测试（包括人工验收）均使用离屏渲染。若底层 API 必须提供 HWND，只能创建隐藏窗口；禁止在用户主桌面创建或弹出可见 GUI 窗口。
- 用无头 Edge/Chrome 做界面测试时，只清理本次启动的进程树，禁止按进程名批量关闭浏览器。
- 未实测的性能、内存或兼容性结论必须标注“未验证”，不要把目标写成结果。

## Git 与汇报

- `V1` 已初始化本地 Git，主分支为 `main`。每次完成一轮修改（含文档）后，按范围验证并创建本地提交，汇报提交哈希。
- 现阶段仅在本地开发，不创建 GitHub 或其他远端仓库、不添加远端、不 push。等项目完善并由维护者明确要求后再处理远端发布。
- 提交前区分已有改动和本轮改动，只暂存本轮相关文件，排除 `.build/`、构建产物、日志和临时截图。
- 汇报主要变化、验证结果、未验证项；构建/测试受阻时直接说明剩余工作。
- 项目许可证尚未确定；未经维护者决定，不添加授权条款或许可证头。
