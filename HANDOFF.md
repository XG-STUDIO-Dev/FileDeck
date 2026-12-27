# FileDeck 会话交接

## 1. 当前总目标与验收标准

继续完善 XG STUDIO Anvil FileDeck，使其成为可在 Windows 上使用的 IDE 样式文件工作台；当前功能轮次的验收标准是：本地文件复制、剪切、粘贴支持多选、后台执行、系统冲突处理和撤销，快捷键与菜单可用，Release 构建、测试和安装包生成通过。

## 2. 已完成改动清单

- `src/main/FileOperations.h`
  - `FileOperationKind` 增加 `Copy`、`Move`。
  - `FileOperationRequest` 增加绝对源路径列表 `sources`。
  - 增加 `ClipboardFiles`、`SetClipboardFiles`、`ReadClipboardFiles`、`HasClipboardFiles`。
- `src/main/FileOperations.cpp`
  - `ShellOperation` 使用 `IFileOperation::CopyItem` 和 `MoveItem`。
  - `OperationSink` 接收复制/移动结果。
  - 加入 `CF_HDROP` 和 `Preferred DropEffect` 剪贴板读写。
  - 复制/移动仍通过 `FileOperationQueue` 的后台 STA 线程执行。
- `src/ui/FileView.h`
  - 增加 `CopySelection`、`PasteClipboard` 私有操作。
- `src/ui/FileView.cpp`
  - `ActionRegistry` 增加 `file.copy`、`file.cut`、`file.paste`。
  - 接入 `Ctrl+C`、`Ctrl+X`、`Ctrl+V`、文件菜单、工具菜单和命令面板。
  - 文本输入框获得焦点时不拦截复制、剪切、粘贴快捷键。
  - 粘贴后按监听状态刷新目录；无目录监听时主动重新枚举。
  - 远程 SFTP 路径保持只读。
- `src/ui/Workbench.cpp`
  - “操作”菜单增加复制、剪切、粘贴入口。
- `tests/Integration.cpp`
  - `core.operations` 增加多源文件、目录及嵌套文件的后台复制测试，以及移动文件测试。
  - `ui.operations` 增加离屏验证：多选复制、剪切、粘贴请求和输入框焦点下的文件操作禁用。
- `PLAN.md`
  - 当前状态增加本地复制、剪切、粘贴功能。
  - 更新本轮测试波动记录。
- 之前的提交 `8e3902e`
  - 修正 `src/sidecar/server_test.go` 的 SFTP 流测试时序。
- 当前功能提交 `0d89b9c`
  - `添加本地文件复制剪切粘贴`。

## 3. 已运行验证与真实结果

- `cmake --build .build --config Release --parallel 2`
  - 通过，生成 `.build/Release/FileDeck.exe`、`FileDeckTests.exe` 和 `filedeck-sidecar.exe`。
- `ctest --test-dir .build -C Release --output-on-failure`
  - 首轮 18/19 通过，`core.remote` 出现一次环境波动失败；单独重跑通过，随后完整相关测试通过。
- `ctest --test-dir .build -C Release -R "core.remote" --output-on-failure`
  - 通过。
- `cmake --install .build --config Release --prefix .build/package`
  - 通过，已更新 `.build/package/`。
- 包内 10 个文件已逐个与 `.build/Release/` 对比 SHA-256，全部一致：
  - `FileDeck.exe`
  - `filedeck-sidecar.exe`
  - 8 个 VC 运行库 DLL
- `git diff --check`
  - 通过。
- 当前已知限制：
  - 尚未做全新环境下的人工启动验收。
  - 尚未实测高 DPI、Windows Server 2025、10 万项目目录性能。
  - SFTP 仍使用 `ssh.InsecureIgnoreHostKey()`，主机指纹校验尚未接入。

## 4. 未完成事项与下一步第一条指令

1. 新会话首条指令执行：`阅读 HANDOFF.md 继续执行`，随后读取 `HANDOFF.md`、`src/main/FileOperations.*`、`src/ui/FileView.*` 和 `tests/Integration.cpp`。
2. 检查 `git status --short --branch`，确认交接提交后工作区状态。
3. 继续使用离屏渲染和自动化测试覆盖本地多选复制、剪切、粘贴、同名冲突、目录粘贴、撤销，以及文本输入框焦点行为；禁止启动可见的 `.build/package/FileDeck.exe` 窗口。

## 5. 关键约束与已排雷结论

- 默认使用中文沟通；修改前先检查目录现状和 `git status`，保留用户已有改动。
- 继续使用 C++20、现有 XGStudio Core/UI Pro、Win32/Shell 和 Go SFTP sidecar；不要引入 WebView、Electron、Avalonia、.NET UI 壳或 cgo。
- UI 线程禁止同步目录枚举、Shell 图标查询、文件操作和网络请求；复制/移动必须继续走后台队列。
- 本地文件操作优先使用 `IFileOperation`，保留系统进度、撤销、冲突处理和提权能力。
- 远程文件首版保持 SFTP 只读；不要把 sidecar 用于本地目录热路径。
- 不创建远端仓库、不添加远端、不 push。
- 不把 `.build/`、构建产物、日志和临时截图加入 Git。
- 已验证 `IFileOperation::CopyItem`/`MoveItem` 在当前 Windows 环境下可通过 `core.operations`；不要改回同步文件复制。
- 已验证 SFTP 流测试的失败来自测试发送/接收时序，已在 `8e3902e` 修复；不要重复修改 sidecar 生产逻辑。
