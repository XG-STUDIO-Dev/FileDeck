# XG STUDIO Anvil FileDeck 会话交接

交接日期：2026-12-29 · 本地分支：`main`

最近的改动是本地传输冲突处理、系统撤销确认和确认框正文换行。开发约束见 [AGENTS.md](AGENTS.md)，用户设置见 [PLAN.md](PLAN.md#字号与字重)。

## 从哪里继续

1. 先看 `git status --short --branch`、`git diff --cached` 和 `git diff`。交接时有两处既存改动：`src/ui/TerminalPanel.cpp` **已暂存**，`SeedOffscreenTest` 停止 PowerShell 后清空残余输出；`tests/Integration.cpp` **未暂存**，包含 `SampleDrives`、`CheckDriveLines` 和驱动器离屏回归。两处均未纳入 GitHub 提交，后续提交请保留各自的暂存状态。
2. 当前 Release x64 安装目录为 `.build/package`。包含主程序、sidecar、8 个 VC 运行库和 `licenses/libgit2/COPYING`。首次配置需下载固定版本的 libgit2，离线构建方法见[一键克隆](PLAN.md#一键克隆)。
3. [本地文件操作](PLAN.md#本地文件操作)已支持系统撤销确认和部分成功反馈。原生冲突对话框与实际撤销仍需专项验收，勿用自动化触发用户会话的真实撤销命令。
4. [性能记录](PLAN.md#12-性能记录与优化)包括 10 万文件目录的新旧版离屏对比。后续可继续测窗口启动和实际滚动帧率。
5. [GitHub 公开仓库](PLAN.md#github-仓库浏览与下载)待做分支和 Tag 切换、仓库收藏、文件夹递归下载。私有仓库不在计划内。[SFTP](PLAN.md#sftp-远程文件) 待做上传下载与文件管理、SSH 主机指纹校验、传输进度与任务管理。

## 最近改动与代码入口

### 设置、导航和 GitHub 克隆

- `Workbench::LayoutSettings` 和 `PaintSettings` 共用各页的行边界。“常规”显示三种主题预览；“文件浏览”集中管理选择行为和文件显示；“GitHub”保存 `cloneDirectory` 与 `cloneMirrors`；`app.about` 直接进入关于页。
- `recycle.open` 从文件菜单、右栏快速访问、命令面板和地址栏进入，交给 `FileOperationQueue` 的 STA 线程打开 Windows 回收站。`FileView::ShowHiddenCrumbs` 按 UI Pro 的实际可见项构造路径菜单，选择时使用原始路径。
- `Main.cpp` 注入目录选择器和 `CloneTask`。`src/main/GitHubClone.cpp` 负责并行读取 Git 引用、排序回退、取消、临时目录清理和检出，UI 通过 `cloneReady` 取最新进度。关于第三方镜像、默认分支和离线构建见[一键克隆](PLAN.md#一键克隆)。关闭镜像后只请求 GitHub。SFTP 仍未校验主机指纹。
- `LocalDirectory` 从第一个有效目录项开始计时。待取快照已有 64 项时，等 UI 取走再复制部分索引；完整列表移动发布，收到监听事件再复制更新。文件标签共享只读 Git 状态表。`Workbench::Layout` 复用尺寸和缩放不变的布局，局部重绘避开无关的终端区域。

### 本地传输与系统撤销

- `src/main/FileOperations.cpp` 在 `FileOperationQueue` 的 STA 线程调用 `IFileOperation`，为每个顶层项目保留独立的 `OperationSink`。有窗口所有者时请求 `FOFX_ADDUNDORECORD`，跨目录冲突由 Windows 处理。无窗口测试和同目录复制采用 `FOF_RENAMEONCOLLISION` 保留两份。
- `file.undo` 先发 `QueryUndo`。`src/main/ShellMenu.cpp` 从 `IShellView` 的 `SVGIO_BACKGROUND` 获取系统 `undo` 命令。`FileView::ConfirmUndo` 显示系统命令标题，确认后才提交 `Undo`。后台重新检查命令是否可用、标题是否相同。Windows 撤销记录由整个会话共享，连续两次同类操作可能有相同的命令标题。
- `FileView::OperationFinished` 显示完成、跳过和失败信息；同目录刷新时保留选区直到完整快照到达。`Workbench::OperationFinished` 根据发起标签 ID 分发回执，移动时一并检查来源和目标目录。Windows 不返回撤销涉及的目录，撤销请求成功后两栏的本地目录无监听时均需刷新。

### GitHub 公开仓库

- `github.open` 和 `github.clone` 可从左栏 GitHub、文件菜单和命令面板调用。打开与克隆对话框接受 `owner/repo` 简写，地址栏使用完整 GitHub 链接。`src/main/GitHubPath.cpp` 和 `src/sidecar/github.go` 对引用和文件名按路径段做 UTF-8 编解码。
- `RemoteClient` 在后台通过同一条管道发送 SFTP 与 GitHub 请求。每栏独立跟踪票据，导航会取消旧请求。`githubList` 解析引用后固定提交；Contents API 的目录按批回传，对文件则在 `Listing::preview` 中提供内容或说明。超过 1 MiB 的文件先取元数据，再从 raw 响应中读取预览所需的前缀。
- `FileView::LayoutPreview` 按可用宽度计算折行位置，`DrawPreview` 只渲染可见文本行。双栏下载复用 `pane.copy`，`FinishGitHubDownload` 匹配请求票据，目标已存在时拒绝覆盖。
- `ui.github` 和 `remote.sidecar` 使用离屏数据或模拟 HTTP。联网验收单独运行 `.build/Release/FileDeckTests.exe github-live`，读取 `octocat/Hello-World` 并比对 README 的预览和下载内容，不在常规 CTest 中消耗匿名配额。

### 文件夹标签与正文排版

- `b37c0d5` 移除了选中标签、排序列和侧栏标题的额外加粗。`e84bb6c` 保留文件夹标签的外观，让默认文件名、侧栏正文和常用操作跟随它。`Workbench::PaintTabs`、`PaintRow`、`PaintPalette` 和 `FileView::DrawIcons` 共用 [Typography.h](src/ui/Typography.h) 的 `UiText`。
- `UiFontWeight` 仅在字号 ≥ 12 DIP 且 `字号 × renderer.Scale()` ≥ 13 物理像素时返回 300，其他情况返回 400。本机的微软雅黑 UI 会把 350 和 400 匹配到同一字形。`ApplyUiFonts` 设置 UI Pro 主题的字体与基础字号；`Workbench::Layout` 和 `FileView::Layout` 在测量前调用 `SyncButtonWeight`，仅在字重变化时写主题，避免反复使控件样式缓存失效。终端输出继续按 libvterm 的粗体属性区分 400 和 700。
- `FileView::DisplaySettings::fontSize` 默认取 `kUiFontSize`（12）。`Workbench::LoadSettings` 优先读取 `%LOCALAPPDATA%\XGStudio\FileDeck\settings.json` 的 `fontSize`。旧配置仍为 14 时，在“设置 → 文件浏览 → 文件列表字体大小”选 12 即可，无需删除配置。`ApplyDisplaySettings` 同步已打开的标签。
- `FileView.cpp` 的 `DetailFontSize` 为表头、次要列和列宽计算提供同一字号。图标视图文件名比设置值小 1 DIP，次要列小 2 DIP，均以 12 DIP 为下限。`UpdateRowHeight` 与 `DrawIcons` 在 12、14 两档保留相同的行高和文字行框，16、18 两档随字号增高。

### 空文件夹

- `FileView.cpp` 的 `LayoutState` 按列表可用高度居中安排图形、文字和操作。`DrawEmptyFolder` 只在目录确实为空时绘制；筛选无结果、仅有隐藏项、读取失败和加载中保留各自的提示。按钮继续走 `EmptyAction`，本地新建文件夹，SFTP 和“此电脑”刷新。
- `ui.locations` 在 100%、125%、150%、200% 下检查按钮边界、文件拖入目标和筛选切换。`ui.operations` 验证新建，`ui.panes` 验证双栏空目录。

### 左右侧栏

- `d6a0029`：`Workbench::BuildPanels` 只排布当前工具页的内容。左栏顶部固定标题和关闭按钮，底部页签切换工具箱、远程文件、Git 更改、Git 提交。`pageOffsets_` 在会话内保留各页滚动位置。右栏保持分组折叠，分组标题、收藏和连接行的关闭按钮在悬停时显示。
- `layout.json` 的 `leftPage` 保存左栏选中的页，`collapsed` 保存右栏折叠状态，`panels` 保存面板显隐。左栏 `PageTitle` 和 `PageTab` 位于滚动区外，Git 更改和 Git 提交分别开关。切换目录时保留当前页，两个 Git 页在仓库外显示“此目录非Git目录”。
- `Workbench::UpdatePath` 在路径变化时清除上个目录的 Git 内容。`QueryGit` 用 `git --no-optional-locks status` 避免创建索引锁触发根目录监听。结果按请求代次投递，通过 `workbenchReady` 消息唤醒 UI，由 `Tick(0)` 消费。即使动画计时器已停止，首次进入仓库根目录也能刷新。
- `2caed82`：右栏“标签”只列出手动标记的本地目录。右键单个文件夹 → “编辑标签…” → 输入 `review, done` → Enter 保存。右栏单击打开、右键编辑、清空保存移除。`folder.tags` 通过 `SetTagHook` 调用 `Workbench::EditTags`，`SaveTags` 在后台原子写入 `layout.json` 同目录的 `tags.tsv`。路径变更后需要重新标记。
- `744daaa`：右栏有容量数据的驱动器行高 48 DIP，名称、容量和占用条各自留位。窄栏保留盘符和可用空间，悬停查看完整信息。`DriveDisplay.h` 与中央文件区共用容量格式和占用条绘制。
- `Main.cpp` 另启一个本地目录 worker 读取驱动器快照，启动时和 `WM_DEVICECHANGE` 后更新右侧“此电脑”分组；真实目录快照到达时也会复用同一份数据。

### 文件复选框

- `FileView::DrawIcons` 复用已勾选和未勾选两种 UI Pro `Checkbox` 外观。`RowHighlighted` 同时决定勾选和行高亮，`SyncCheckAll` 根据选中数量更新表头的空、半选和全选状态。
- `CheckBounds` 统一绘制和命中位置。按下和松开须在同一复选框内，期间不启动拖放或框选。目录更新、切换视图、失去捕获或按 `Esc` 会取消未完成的勾选。

### 文件拖放、双栏和显示设置

- `Main.cpp` 初始化 OLE，注册并撤销 `FileDrag.cpp` 的 `IDropTarget`。拖出使用 `SHDoDragDrop`。拖入先检查路径、修饰键和源允许的操作，释放时重新检查目标，交给 `FileOperationQueue`。移动由 `IFileOperation` 完成，避免源程序再次删除文件。
- `Workbench::ToggleSplit`、`FocusOther` 和 `ShowPane` 分别处理双栏开关、焦点和快照投递。每个可见栏有独立的 `LocalDirectory` 和远程请求票据。切换焦点不重启枚举。`DragTab` 和 `MoveTab` 调整标签顺序，保留对应的 `FileView`、操作归属和终端会话。
- `Workbench::ApplyDisplaySettings` 同步已有视图，`MakeFileTab` 应用默认视图。隐藏文件在 `FileView::RebuildRows` 过滤，扩展名在绘制名称时处理。无目录参数启动时恢复上次的本地标签，首次启动使用当前工作目录。

### `badd8d2` · 滚动时的文件行裁剪

- 首尾行还露出一小段时，文件名可能已经完全滚出列表。当前 UI Pro 会将空裁剪交集视为无裁剪，导致文件名越过列表边界。单独重绘表头或状态栏也能触发这个问题。
- `Workbench::Paint` 将实际重绘区域传给 `FileView::Paint`。`DrawIcons` 按列表可见区域和重绘区域的交集绘制，文件名再按名称列内的文字框裁剪。交集为空时跳过绘制，部分可见时保留原文字位置。

### `f7e2b7e`、`f21bbe7` · 连体标签与导航按钮局部重绘

- 用户确认文件夹和终端都保留连体样式。`src/ui/Workbench.cpp` 的 `ComputeTabs` 和 `PaintTabs` 共用标签位置。标签栏高 36 DIP，顶部留 4 DIP。活动项使用内容区底色，顶部居中显示短强调线，底部两侧用反向圆弧接到分隔线。关闭按钮预留固定空间，悬停时标题长度保持不变。
- 旧活动项的圆角矩形向下延伸约 10 DIP，靠裁剪隐藏下半部分。只重绘后退、前进、上一级或刷新时，裁剪区与标签栏没有交集，超出部分会盖住按钮组上沿。现在矩形本身就止于栏内。`FileView::PaintTooltip` 在上方空间不足时把提示移到按钮下方。
- 复现和回归：`CheckTabStrips` 先构造可前进和后退的目录历史，再分别用四个按钮的 `Bounds().Inflate(3)` 重绘，逐像素对比导航栏与完整帧。旧实现会在这一步失败。

### `23bf845` · 详细信息列宽和首帧绘制

- `src/ui/FileView.cpp` 的 `ColumnsFor` 按**中央文件区宽度**（DIP）分配列宽。列表字号为 12 或 14 时，普通目录在 520 DIP 下的名称、类型、修改时间、大小分别占 188、88、140、104 DIP；超出部分按 38%、28%、22%、12% 分配。低于 520、410、260 DIP 时依次隐藏类型、修改时间、大小。更大字号按 `DetailFontSize / 12` 放大这些阈值。
- `FileView::Layout` 统一计算 `ColumnHeader` 的点击范围和内容区。点击列头任意位置可排序，再次点击反转方向；当前列显示强调色和箭头。文件大小靠右，滚动条有固定留位，重命名框限于名称列。
- `FileNameLayout` 实测文字宽度，优先保留扩展名。当前 UI Pro 的字形渲染器跳过 DirectWrite 内联对象，所以文件名和标签标题使用文本字符 `…`。`FileView::Paint` 先让 `scroll_.Paint` 更新可见范围，再由 `DrawIcons` 绘制本帧文件行。
- “此电脑”宽度达到 460 DIP 时并排显示名称和容量，较窄时将容量移到名称下方。窄栏 SFTP 只读徽章可能借用表头空间，`FileView::Hit` 会排除徽章区域。

### `246dc8d`、`a90c615` · 标签交互

- `src/ui/Workbench.cpp`：`PressTabs` 按绘制位置处理点击，隐藏的关闭按钮区域只切换标签。
- 窄栏出现前后切换按钮，文件区和终端分别记录可见起点。切换同屏标签时位置不动，选中项越界时才移动可见范围。

### `60271d2` · 文件操作结果回到发起标签

`Workbench::MakeFileTab` 将稳定的标签 ID 写入 `FileOperationRequest::origin`。`OperationFinished` 只向发起标签回传，标签关闭后忽略迟到结果。多个标签打开同一路径时，后台操作不会解除当前标签的操作锁。需要刷新后台目录时设 `refreshOnActivate`，由 `ResumeFileTab` 在切回时触发，避免取消前台枚举。

### `cf6cbd6` · 位置状态、目录排序和性能基准

- `LocalDirectory::BrowseComputer` 区分设备未就绪、光驱无介质和未查询容量的网络驱动器。移除设备后刷新不会把选区转给下一行。SFTP 显示只读徽章，折叠面包屑时保留可点击的连接根。两种位置的空状态均提供“刷新”。
- `src/main/LocalDirectory.cpp` 的 `SortBatch` 在后台合并有序批次，`Listing::sortedByName` 让 `FileView::RebuildRows` 在名称升序时跳过重复排序。
- `FileView.cpp` 的 `RecyclePrompt` 在多选移到回收站时列出最多三个名称，超出部分显示剩余数量。
- `tests/LocalBenchmark.cpp` 提供独立的 `FileDeckBench` 目标。它在临时目录创建 10 万个文件，分别启用和关闭 Shell 图标，离屏测量加载、滚动和内存。运行命令见下文。

## 既有功能

### `8cb10e6` · 工作台视觉层级优化

- 标题栏增加窗口按钮分隔线；顶栏的文件操作按钮归入统一的圆角操作组。
- 文件夹标签和终端标签统一活动态、悬停态、关闭按钮反馈。侧栏使用内缩的分隔线，当前路径显示强调条。
- 文件列表增加导航按钮组、当前排序列提示、列表行分隔线、视图按钮悬停态和更清晰的选中态。
- 状态栏的 Watch 提示改为轻量徽章。原先的空状态卡片已替换为居中提示，见[空文件夹](#空文件夹)。
- 终端内容区、SFTP 对话框、命令面板和设置页补充分隔线、边框和错误提示颜色。

### `b3f72db` · 文件列表状态和远程连接错误恢复

- `FileView` 在内容区显示正在读取、空目录、筛选无结果和读取失败状态。
- 读取失败通过 ActionRegistry 提供“重试”，筛选无结果提供“清除筛选”，本地空目录提供“新建文件夹”；三个入口支持鼠标、键盘焦点和 Tooltip。
- SFTP 连接失败在远程文件面板显示连接目标、错误原因和“重试”入口。重试会重新打开连接对话框并预填目标，密码仍需重新输入。
- `tests/Integration.cpp` 新增上述状态和远程重连入口的离屏覆盖。

### `2cc338e` · 基础设置与 Git 工作区状态装饰

- “设置”可从“工具”菜单、更多操作和命令面板打开，也支持 `Ctrl+,`。当前设置包括跟随系统/浅色/深色主题，以及 Git 状态颜色开关，写入 `settings.json`。
- Git 后台查询解析完整 `git status --porcelain=v1` 状态。文件名、文件夹名、文件夹标签和路径面板会按新增/未跟踪、修改、重命名、删除或冲突显示不同颜色；目录继承子项状态。
- Git 状态装饰可在设置中关闭，主题切换会同步自绘标题栏。

### `c41d185` · 地址栏与独立的“此电脑”页面

用户确认的入口是本地面包屑：`此电脑 › D:\ › dev`。点击首项，在**当前文件夹标签**中进入驱动器页面；点击 `D:\` 进入盘符根目录。右栏原有的盘符快捷入口保持原样。

- `src/main/LocalDirectory.h`、`src/main/LocalDirectory.cpp`：`kComputerPath` 的值是 `filedeck://computer`。`LocalDirectory::Run` 在路径规范化之前分流到 `BrowseComputer`，在 worker 上枚举盘符、读取卷信息并通过 `xgfs::DiskSpace` 查询容量。映射盘跳过容量查询。
- `Listing` 的驱动器行用真实根路径作为 `Entry::name`，总容量放在 `Entry::size`。`Listing::drives` 用同一根路径索引卷标、类型和剩余空间。构造测试快照时要同时填充这两处。
- `src/ui/FileView.cpp`：`Visit` 负责面包屑和历史，`SubmitAddress` 处理手输“此电脑”与绝对路径，`DrawIcons` 绘制卷信息和占用条。`CanOperate` 阻止对虚拟位置执行本地文件操作。UNC 共享根和 SFTP 根保留原来的上级导航规则。
- `src/ui/Workbench.cpp`：标签标题显示“此电脑”。这个虚拟位置不传给 Git、终端工作目录或收藏夹。

**复核路径**：从 `D:\dev` 点击“此电脑” → 后退、前进 → 按卷标筛选 → 双击驱动器 → 在根目录按 `Backspace` 返回 → `F5` 刷新。盘符可替换为当前机器实际存在的驱动器。

### `9a7c09f` · Windows Shell 关联图标

- `src/main/ShellIcons.h`、`src/main/ShellIcons.cpp`：`ShellIconKey::ForEntry` 为普通文件生成按扩展名和尺寸区分的缓存键。`.txt` 和 `.TXT` 共享同一尺寸的图标。后台 STA 用 `SHGetFileInfoW` 和 `SHGFI_USEFILEATTRIBUTES` 查询关联。
- 本地文件夹、程序、快捷方式和 `.ico` 等保留按路径获取的图标。SFTP 条目只按类型查询，不向 Shell 传远程路径。
- `src/ui/FileView.cpp`：`DrawShellIcon` 使用缓存位图；加载中、失败或图集预算耗尽时使用通用占位图标。四种视图均共用这套逻辑。

### `c66db23` · Watch 状态栏

`FileView::Paint` 根据当前目录的 `watching` 状态显示“Watch 服务已开启”或“Watch 服务不可用”，按实测文字宽度为右侧提示留位。该提示仅描述目录变化监听。“此电脑”和 SFTP 页面各自显示驱动器数量或只读状态。

## 验证记录

2026-12-29，GitHub 克隆、设置、导航和性能：

- Release x64 构建及安装通过，完整回归 32/32 通过。工作区包含既有的终端、驱动器及确认框测试改动。`ui.settings` 也覆盖 200% 缩放下从命令面板进入关于页和恢复默认克隆目录。系统回收站和文件夹选择器仅验证调用入口及回执，未弹出真实窗口。
- `FileDeckCloneTests.exe live` 通过 `gh-proxy.org` 克隆 `octocat/Hello-World`、检查 README 并清理临时目录。GitHub 直连和 `ghfast.top` 本次不可用，未与官方核对 HEAD。`core.clone` 用本地仓库验证匹配、跳过不同提交和传输失败后回退。
- `FileDeckBench` 新增 10 万文件筛选耗时。对比数据与计时范围见 [PLAN.md](PLAN.md#12-性能记录与优化)。

2026-12-29，本地传输与系统撤销：

- Release x64 构建成功，已安装到 `.build/package`，10 个文件均通过 SHA-256 对比。回归包含工作区既有的终端和驱动器测试改动。
- 首次完整回归 30/31，`core.shellmenu` 再次出现动态子菜单为空。后台 STA 在读取菜单前增加 `CMF_SYNCCASCADEMENU`，请求 Windows 同步填充子菜单。随后完整回归 31/31 通过，`core.shellmenu` 另连续通过 3 次。
- `tests/Transfers.cpp` 覆盖同名文件保留、部分失败、选区恢复和剪贴板标记。撤销验证读取真实系统菜单，使用不匹配的标题测试拒绝执行，离屏模拟确认和取消。未触发真实系统撤销或原生冲突对话框。

2026-12-29，GitHub 公开仓库：

- Release 构建、`go vet ./...`、模拟 HTTP、命名管道测试和 `github-live` 通过。联网验证了 `octocat/Hello-World` 根目录、固定提交的 README 预览和下载，第二次下载拒绝覆盖。另用 `.build/package-github` 中的 sidecar 读取 `unicode-org/icu` 的 `UnicodeData.txt`（2,243,593 字节），预览返回 131,072 字节并标记截断。断流、取消和限流使用模拟服务验证。
- 两轮完整回归均通过 27/28，`core.shellmenu` 在 `dynamic shell submenu` 失败，两次单独重跑均通过。早期增量构建时 `ui.github` 曾异常退出，清理相关对象文件并重新编译后连续通过。sidecar 冷启动时握手曾超时，管道连接改用 15 秒期限，两项进程集成测试均给启动和握手留出 30 秒。回归使用工作区版本，包含上文所列终端和驱动器测试改动。

2026-12-28 的验证按功能记录，均使用当时的工作区。两轮字体验证均包含上文所列的终端和驱动器测试改动。

- `e84bb6c`：Release 构建、22 项 `ui.*` 回归和安装到 `.build/package` 均成功。对比改动前后的 `tabs-light.png`、`sidebar-dark-125.png`、`tabs-dark-150.png`、`sidebar-hover-200.png`，四档缩放下文件夹标签文字采样区域均为 0 个差异像素。此轮未重跑 `core.*` 和 `remote.*`。
- `b37c0d5`：Release 构建通过，完整回归首次通过 26/27，`core.shellmenu` 在 `dynamic shell submenu` 处失败，单独重跑通过。`ui.context` 通过。
- 空文件夹：Release 构建和 22 项 `ui.*` 离屏回归通过。
- Git 页签和根目录识别：Release 构建和 27 项回归通过。`ui.git` 从非仓库进入真实仓库根目录、进入 `src` 再返回，验证空闲时唤醒和旧结果丢弃。另在 `D:\XGstudio\XGStudio-cpp-UI-Pro` 和 `.git` 为文件的临时 worktree 跑过同一离屏测试。实际开发目录的 `.git` 时间戳有一次变化，来源未确认；改用独立临时仓库检查写入时间后，重跑 `ui.git`、`ui.workbench`、`ui.sidebars` 和上述两条路径均通过。
- `d6a0029`：Release 构建通过，21 项 `ui.*` 和 `core.remote` 共 22 项通过，生成了 Git 更改和提交两个页面的离屏截图。
- `2caed82`：21 项 `ui.*` 通过，覆盖目录标签编辑、去重、持久化和移除。
- `744daaa`：完整回归首次通过 25/26，`core.shellmenu` 单独重跑通过。

常规构建、完整回归和安装命令：

```powershell
cmake --build .build --config Release --parallel 2
ctest --test-dir .build -C Release -R '^(core\.|ui\.|remote\.)' --output-on-failure
cmake --install .build --config Release --prefix .build/package
```

重点回归见 `tests/Integration.cpp`。表中缩放比例均为离屏验证。

| 测试 | 已验证内容 |
| --- | --- |
| `core.local` | 临时目录枚举与监听、本地快照排序标记、真实驱动器枚举、切回本地目录 |
| `ui.filedrag` | Windows Shell 文件数据和文件夹拖放目标、隐藏窗口注册、临时文件多选复制与移动、拒绝递归与只读目标 |
| `ui.panes` | 同路径双栏、独立导航、分隔条、跨栏操作、重排后回执、关闭和布局恢复 |
| `ui.settings`、`ui.animations` | 最小窗口设置布局、关于页、克隆目录与镜像偏好持久化、真实文件名保留、动画开关与键盘操作 |
| `ui.navigation` | 模拟卷信息、面包屑点击、前进后退、根目录返回、按卷标筛选、操作禁用、折叠菜单的鼠标和键盘操作以及 UNC、SFTP、GitHub 跳转 |
| `ui.locations` | 100%、125%、150%、200% 下模拟未就绪设备、移除后刷新、错误重试、SFTP 根导航、只读徽章和操作限制 |
| `ui.icons` | 同后缀复用、按路径取图、失败缓存、四种视图的 Shell 位图及远程条目 |
| `ui.checkboxes` | 四种视图在 100%、125%、150%、200% 下逐项勾选、批量复制目标、表头三态、筛选和排序、取消点击与目录变更 |
| `ui.offscreen`、`ui.views` | 10 万行虚拟化、四种视图切换；`TestDetailColumns` 覆盖 252、360、410、520、840、1440 DIP，检查首帧对齐、整列头命中、排序和重命名边界 |
| `ui.views`、`ui.dirty` | `TestScrollClipping` 在 100%、125%、150%、200% 下逐像素比对四种视图上下滚动前后的固定区域；工作台单独重绘表头和状态栏后与完整帧比对 |
| `ui.tabs` | 同路径标签的操作回执、关闭后的迟到结果、后台快照与终端会话隔离；`CheckTabStrips` 在 100%、125%、150%、200% 检查连体接缝、底部圆弧、分隔线、四个导航按钮的局部重绘及刷新提示的显示和清除，另测选中中间项、窄栏切换和关闭按钮 |
| `ui.terminal-ui` | `IsolateTerminalClipboard()` 在 COM 初始化前切到非交互窗口站和桌面，隔离失败则退出；覆盖滚动、拖选和复制 |
| `ui.workbench` | 设置页离屏打开/关闭、主题设置持久化、工作台布局和 Git 面板；顶栏、面板、标签和弹窗视觉状态 |
| `ui.git` | 依赖 `git.exe`，以含提交和 `src` 的仓库根目录为工作目录。覆盖两个 Git 页签的非仓库提示、直接进入根目录、子目录往返、无提交仓库、切换到“此电脑”时丢弃未消费的结果 |
| `ui.sidebars` | 左栏切页、滚动位置和选中页恢复，右栏分组折叠、目录标签、驱动器行间距、关闭命中、远程连接行、拖放高亮裁剪和 100%、125%、150%、200% 离屏状态 |
| `core.operations`、`ui.operations` | 多源文件和嵌套目录复制、单文件移动、剪贴板替身及输入框焦点；空目录、筛选无结果和读取失败恢复入口 |
| `core.transfers`、`core.fileclipboard` | 临时目录同名复制与移动、混合成功和失败、拒绝递归、查询系统撤销和拒绝不匹配的确认；隔离窗口站验证剪贴板的复制、剪切标记 |
| `ui.transfers` | 离屏检查部分完成、取消、选区恢复、`Ctrl+Z` 确认和取消、失焦后的迟到响应，生成 `undo-confirm.png` |
| `core.remote` | sidecar 握手、连接失败事件，以及远程面板重新连接入口 |
| `core.clone` | 仓库名与链接解析、直连、镜像回退、提交不一致、取消清理、恢复 origin、拒绝覆盖同名目标 |
| `ui.github` | 打开仓库、临时克隆目录、进度、取消与后台结果、文件链接、路径编码、只读文本预览、超长单行、空文件、二进制提示、历史、窄栏与双栏下载回执 |

**字体复核**：构建后运行 `ctest --test-dir .build -C Release -R '^ui\.' --output-on-failure`。修改前先另存要比较的截图，重跑会覆盖同名文件。本机 `.build/weight-review.png` 和 `.build/tab-font-review.png` 分别是两轮手工拼接的对比图（左旧右新），未纳入版本控制。

以下离屏预览位于 `.build/`，由相应测试生成：

- GitHub：`github-dialog.png`、`github-cloning.png`、`github-clone-result.png`、`github-preview.png`、`github-preview-split.png`、`github-preview-binary.png`。
- 设置与导航：`settings-github.png`、`about.png`、`breadcrumb-overflow.png`。
- 空文件夹：`empty-folder.png`、`empty-folder-dark-125.png`、`empty-folder-narrow-150.png`、`split-empty.png`。
- 逐项勾选：`checkboxes.png`（同时勾选文件夹和文件，表头半选）、`view-medium.png`（深色图标视图）。
- 表头与文件行：`details-scrolled.png`（首行滚出一半）、`details-wide.png`（100%）、`details-compact-125.png`（125%）、`details-dark-150.png`（150%）。窄栏截图中可对比同名 `.pdf` 和 `.json` 的扩展名。
- 标签与工作台：`tabs-light.png`、`tabs-dark-150.png`、`tabs-middle-200.png`（选中中间项）、`tabs-narrow-150.png`、`tabs-navigation.png`（刷新提示）、`workbench-light.png`、`workbench-dark.png`。
- 侧栏：`sidebar-narrow.png`、`sidebar-dark-125.png`、`sidebar-hover-200.png`、`sidebar-tag-editor.png`、`remote-panel.png`、`sidebar-git-outside.png`、`workbench-git.png`、`workbench-commits.png`。
- 位置状态：`computer.png`、`computer-devices-150.png`、`remote-empty-200.png`。驱动器截图使用模拟卷信息。
- 双栏、设置与拖放：`split.png`、`split-compact.png`、`settings-compact.png`、`workbench-settings.png`、`filedrag-folder.png`、`filedrag-tab.png`。

单独运行性能基准时，先确认临时目录有足够空间。基准不在上述测试内；记录结果时注明代码版本、图标开关和计时是否包含像素回读。

```powershell
cmake --build .build --config Release --target FileDeckBench --parallel 2
.\.build\Release\FileDeckBench.exe
```

## 未验证项与已知限制

- **安装包**：含主程序、`filedeck-sidecar.exe` 和 app-local VC 运行库；全新环境启动和完整手动流程仍未验证。
- **兼容性与性能**：Windows Server 2025 上的 Mica、DirectComposition 和字体回落仍待专项验证。已测 10 万文件目录的离屏工作集，实际窗口启动和空载内存仍需独立验证。
- **磁盘与文件操作**：空读卡器、无介质光驱和断开的映射盘已用模拟数据覆盖，真实设备仍待验证。尚未验证与可见资源管理器窗口互拖、Windows 原生冲突对话框的替换和跳过，以及执行真实系统撤销后的文件变化。
- **SFTP**：首版只读。`src/sidecar/server.go` 使用 `ssh.InsecureIgnoreHostKey()`，尚未校验服务器主机指纹，存在连接到冒充服务器的风险。
- **间歇性测试失败**：`core.shellmenu` 的 `dynamic shell submenu` 曾多次在首次展开时返回空列表，改为同步填充后仍需关注冷启动表现。历史日志保留在 `.build/regression-shellmenu.log` 和 `.build/regression-random.log`。早前 `core.remote` 的 `remote sidecar ready` 也曾偶发失败。

## 保留的开发约束

- 所有界面验收使用离屏渲染；必须提供 HWND 时只创建隐藏窗口。不要在用户桌面直接启动可见的 `FileDeck.exe`。
- 目录枚举、Shell 查询、文件操作和网络请求留在后台。复制和移动沿用 `FileOperationQueue`、`IFileOperation`、`CF_HDROP` 与 `Preferred DropEffect`。相关提交：`0d89b9c`、`10e07b8`、`7751fb3`。
- 每轮按改动范围验证，只暂存本轮文件并本地提交。排除 `.build/`、日志和临时截图。远端为 `origin`（`XG-STUDIO-Dev/FileDeck`），仓库以 Apache-2.0 开源。
