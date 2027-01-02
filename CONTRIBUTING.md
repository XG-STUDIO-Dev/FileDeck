# 参与贡献

感谢愿意改进 XG STUDIO Anvil FileDeck。开始之前请先读 [AGENTS.md](AGENTS.md)：里面写了产品边界、界面结构、线程模型、性能要求和回归范围。

## 开发环境

- Windows x64、Visual Studio 2022（C++ 桌面开发工作负载）、CMake 3.24+。
- `XGStudio-cpp-Core` 与 `XGStudio-cpp-UI-Pro` 已内置于 `third_party/XG-STUDIO-Dev/`，无需额外准备。若要用外部工作副本，配置时传 `-DXG_CORE_DIR=<path>`、`-DXG_UI_PRO_DIR=<path>`。
- 无需单独安装 Go；`filedeck-sidecar.exe` 是 C++ 目标，随主构建生成，静态链接配置时下载的 libssh2 1.11.1。

```powershell
cmake -S . -B .build -G "Visual Studio 17 2022" -A x64
cmake --build .build --config Release --parallel 2
ctest --test-dir .build -C Release -R '^(core\.|ui\.|remote\.)' --output-on-failure
```

## 提交改动前

1. 只改与本次目标相关的文件，不改写无关代码或格式。
2. 界面验证一律使用离屏渲染；必须提供 HWND 时只能创建隐藏窗口，不要在桌面上弹出可见的 GUI 窗口。
3. 按改动范围跑对应回归（见 `AGENTS.md` 的“构建与验证”表）；新增测试尽量同时覆盖 100% / 125% / 150% / 200% 缩放和深色 / 浅色主题。
4. 不要触发真实的系统撤销、文件冲突对话框或向用户剪贴板写入测试数据。
5. 修改 sidecar 后运行 `ctest --test-dir .build -C Release -R '^remote\\.sidecar$' --output-on-failure`，或直接运行 `.build/Release/FileDeckSidecarTests.exe .build/Release/filedeck-sidecar.exe`。

## 代码风格

- C++20，MSVC `/utf-8 /permissive- /W4`；不要引入新的 UI 框架或 WebView。
- 注释少而精：只解释约束、设计原因和容易误改的逻辑。
- UI 线程只做输入和渲染；目录枚举、Shell 图标、文件操作和网络请求放到后台。
- sidecar 保持 C++20，使用标准库与 Win32 / libssh2 / WinHTTP，不引入额外运行时或脚本依赖，也不要把阻塞网络调用放回主进程。
- 提交信息沿用现有风格：`feat:`、`fix:`、`docs:`、`test:` 等短前缀 + 英文简述；一次提交只做一件事。

## 许可证与文件头

- 本项目使用 **Apache License 2.0**（见 [LICENSE](LICENSE)）。提交贡献即表示你同意以同一许可证授权你的改动。
- 新建的自有源码文件（`.cpp` / `.h` / `CMakeLists.txt` 等）必须在文件头加入完整 Apache-2.0 声明，格式与现有文件一致：

```cpp
// Copyright 2026 XGstudio
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//
// SPDX-License-Identifier: Apache-2.0
```

- C++ 文件使用 `//` 注释块，CMake 文件使用 `#` 前缀。
- `third_party/` 下的第三方源码保留各自原有许可证与版权头，不要改写成 Apache-2.0。
- 新增第三方依赖时，在 [NOTICE](NOTICE) 登记名称、版权声明和许可证，并把许可证文本放到仓库或安装目录可访问的位置。

## 提交贡献者

如果你希望出现在 [CONTRIBUTORS.md](CONTRIBUTORS.md) 中，请在 Pull Request 描述里注明希望使用的名字与链接。新增贡献者请按“名字 — 说明”的格式追加。