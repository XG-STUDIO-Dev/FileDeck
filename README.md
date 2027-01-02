# XG STUDIO Anvil FileDeck

Anvil FileDeck 是一个 **IDE 样式的 Windows 文件工作台**：在同一个窗口里处理本地文件、SFTP 远程文件、Git 状态与提交、PowerShell 终端。界面基于 XG STUDIO 自研的 **XG STUDIO C++ UI Pro**（D3D11 + DirectWrite + DirectComposition，Fluent 2），不依赖 WebView、Electron、Avalonia 或 .NET UI 壳。

## 功能

| 分组 | 内容 |
| --- | --- |
| 文件浏览 | 详细信息、列表、中图标、大图标四种视图；地址栏与面包屑、排序、筛选、隐藏文件；虚拟化列表可承载 10 万项目录 |
| 文件操作 | 新建文件夹、重命名、移到回收站、打开；复制、剪切、粘贴、拖放与双栏跨栏操作，接入 Windows 冲突处理和系统撤销确认 |
| 回收站 | 在当前标签页浏览 Windows 回收站，按名称或原位置筛选，查看删除时间；还原、彻底删除所选项目或清空回收站，执行前均需确认 |
| 多标签与布局 | 文件夹标签与终端标签均为连体标签，支持拖动排序、关闭与恢复；左右侧栏、底部面板可关闭、拖拽缩放并持久化到 `layout.json` |
| 终端 | ConPTY + libvterm，多终端标签、PowerShell 默认 shell、滚动、拖选和复制 |
| 远程与 GitHub | C++ sidecar（命名管道 IPC）：只读 SFTP；GitHub 公开仓库只读浏览、文本预览、单文件下载与一键克隆（支持镜像回退） |
| Git | 工作区状态装饰（文件名 / 文件夹 / 标签 / 路径着色）与最近提交列表 |
| 界面 | 自绘标题栏、浅色 / 深色主题、Windows Shell 文件图标（后台加载 + LRU 缓存）、Fluent 2 控件 |

在右栏“快速访问”中点击“打开回收站”，或在地址栏输入 `回收站` / `shell:RecycleBinFolder`。按 `Alt+←` 返回原目录，`F5` 刷新外部变更。选中项目后按 `Enter` 还原到原位置，按 `Delete` 彻底删除。若原文件夹已不存在，请先重新创建该文件夹再还原。

在回收站列表中右键选择“清空回收站”，或从“文件”“操作”“更多”和命令面板执行。**清空会永久删除确认框列出的全部项目，包括被筛选或隐藏的项目。** 读取未完成或有项目无法读取时，清空按钮不可用。确认后新增的项目会保留。操作结束后 FileDeck 会重新读取回收站，在状态栏显示删除结果和失败原因。

## 技术栈

- **前端**：C++20（MSVC `/utf-8 /permissive- /W4`，`/MD`），[XGStudio-cpp-UI-Pro](https://github.com/XG-STUDIO-Dev/XGStudio-cpp-UI-Pro) + [XGStudio-cpp-Core](https://github.com/XG-STUDIO-Dev/XGStudio-cpp-Core)
- **本地文件 / Shell**：Win32、COM、`IFileOperation`、`ReadDirectoryChangesW`、`IShellItemImageFactory`
- **终端**：ConPTY + [libvterm](https://github.com/neovim/libvterm)（源码已内置于 `third_party/neovim/libvterm`）
- **Git**：libgit2 1.9.7（配置时通过 FetchContent 下载固定版本），状态查询复用 `git.exe`
- **远程 sidecar**：C++20 + libssh2 1.11.1 + WinHTTP + Win32 命名管道（`src/sidecar/`，独立进程 `filedeck-sidecar.exe`）

## 构建

要求 Windows x64、Visual Studio 2022（“使用 C++ 的桌面开发”工作负载与 Windows SDK）、CMake 3.24+。不再需要 Go 工具链。

`XGStudio-cpp-Core` 与 `XGStudio-cpp-UI-Pro` 的源码快照已内置在 `third_party/XG-STUDIO-Dev/`，克隆后可直接配置。需要改用外部工作副本时，用 `-DXG_CORE_DIR=...` / `-DXG_UI_PRO_DIR=...` 指定。

```powershell
cmake -S . -B .build -G "Visual Studio 17 2022" -A x64
cmake --build .build --config Release --parallel 2
ctest --test-dir .build -C Release -R '^(core\.|ui\.|remote\.)' --output-on-failure
cmake --install .build --config Release --prefix .build/package
```

- 首次配置会下载 libgit2 1.9.7 与 libssh2 1.11.1 的固定版本归档并校验 SHA-512；离线或镜像构建可用缓存变量 `FILEDECK_LIBGIT2_URL`、`FILEDECK_LIBSSH2_URL` 指向本地归档。
- 主程序为 `.build/Release/FileDeck.exe`，可传入目录参数，默认打开当前工作目录。
- 安装目录包含 `FileDeck.exe`、`filedeck-sidecar.exe`、实际依赖的 app-local VC 运行库（`msvcp140.dll`、`msvcp140_atomic_wait.dll`、`vcruntime140.dll`、`vcruntime140_1.dll`）、`licenses/libgit2/COPYING` 和 `licenses/libssh2/COPYING`。
- 所有界面测试都使用离屏渲染，不需要在桌面上弹出可见窗口。开发约束与验证范围见 [AGENTS.md](AGENTS.md)，计划与验证记录见 [PLAN.md](PLAN.md)。
- `ui.recycle` 和 `ui.empty-recycle` 使用模拟数据验证回收站交互。另可手动运行 `.build\Release\FileDeckTests.exe recycle-live`：它会在当前目录创建临时文件和文件夹，移入 Windows 回收站，按原路径与随机名称核对后，仅对这些测试项目验证还原、静默 Shell 删除、批量删除、文件占用及重试。此项需要支持回收站的本地卷，默认不随 CTest 运行。

## 目录结构

| 路径 | 职责 |
| --- | --- |
| `src/main/` | C++ 入口、窗口与自绘标题栏、本地目录 Provider、Shell 集成、文件操作与与 sidecar 的 IPC |
| `src/ui/` | 基于 UI Pro 的工作台：标签、文件列表、侧栏、终端面板、设置页 |
| `src/sidecar/` | C++ 远程 sidecar（libssh2 SFTP + WinHTTP GitHub 公开仓库请求） |
| `tests/` | C++ 集成测试与性能基准 |
| `third_party/XG-STUDIO-Dev/XGStudio-cpp-UI-Pro/`、`third_party/XG-STUDIO-Dev/XGStudio-cpp-Core/` | 随仓库交付的 UI Pro 与 Core 源码快照，保留各自 Apache-2.0 许可 |
| `third_party/neovim/libvterm/` | 内置 libvterm 源码，保留上游 MIT 许可 |
| `assets/logo/` | Anvil FileDeck 图标与 Logo |

开发约束、界面结构、性能要求与回归范围见 [AGENTS.md](AGENTS.md)。

## 已知限制

- SFTP 第一版只读，且尚未校验 SSH 主机指纹 / known_hosts，存在连接到冒充服务器的风险。
- GitHub 浏览与克隆仅支持公开仓库；分支 / Tag 切换、收藏、文件夹递归下载尚未实现。
- 第一版不做缩略图、搜索索引、压缩包、云盘同步、diff 编辑器、分支图、插件市场。
- Windows Server 2025 上的 Mica、DirectComposition 与字体回落仍待专项验证。

## 许可证

本项目以 **Apache License 2.0** 授权，全文见 [LICENSE](LICENSE)。第三方组件与版权声明见 [NOTICE](NOTICE)。贡献指南见 [CONTRIBUTING.md](CONTRIBUTING.md)，贡献者名单见 [CONTRIBUTORS.md](CONTRIBUTORS.md)。
