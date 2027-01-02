# 参与贡献

感谢愿意改进 XG STUDIO Anvil FileDeck（Linux Edition）。开始之前请先读 [AGENTS.md](AGENTS.md) 与 [`docs/LINUX.md`](docs/LINUX.md)：里面写了产品边界、Linux 平台层、线程模型、性能要求和回归范围。

## 开发环境

- Linux（当前以 Arch 包名验证）：C++20 编译器（GCC / Clang）、CMake 3.24+、pkg-config、Qt 6（Core / Gui / Widgets / Svg）、libgit2 ≥ 1.9、Go ≥ 1.26、git。
- `XGStudio-cpp-UI-Pro` 源码快照已内置于 `third_party/XG-STUDIO-Dev/`；Linux 构建通过 pkg-config 使用系统 libgit2。
- 安装依赖（Arch）：

```bash
sudo pacman -S --needed base-devel cmake pkgconf qt6-base qt6-svg libgit2 go git
```

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
ctest --test-dir build -R '^linux\.' --output-on-failure
```

## 提交改动前

1. 只改与本次目标相关的文件，不改写无关代码或格式。
2. 界面验证一律使用 `QT_QPA_PLATFORM=offscreen` 离屏渲染，不要在桌面上弹出可见的 GUI 窗口。
3. 按改动范围跑对应回归（见 `AGENTS.md` 的“构建与验证”表）；需要联网的测试可以用 `ctest --test-dir build -LE network --output-on-failure` 跳过，但应在提交说明里注明未跑 `linux.network`。
4. 不要破坏用户真实文件或配置目录；测试使用临时目录，不写入用户真实的 `~/.config/XGStudio/FileDeck/` 与 `~/.local/share/Trash`。
5. 修改 sidecar 后在 `src/sidecar/` 运行 `go vet ./...` 与 `go test ./...`，或运行 `ctest --test-dir build -R '^linux\.sidecar$' --output-on-failure`。

## 代码风格

- C++20、Qt 6（Core / Gui / Widgets / Svg）；绘制走 XG STUDIO C++ UI Pro + QPainter 后端，不要引入新的 UI 框架或 WebView。
- POSIX 文件操作与 Qt 的平台能力放在 `src/linux/`；共享界面代码放在 `src/ui/`，平台相关逻辑用 `if(WIN32)` / `#ifdef _WIN32` 隔离。
- 注释少而精：只解释约束、设计原因和容易误改的逻辑。
- UI 线程只做输入和渲染；目录枚举、图标加载、文件操作和网络请求放到后台。
- Go 代码保持 `gofmt` 格式，sidecar 不要用 cgo 嵌入 C++ 进程。
- 提交信息沿用现有风格：`feat:`、`fix:`、`docs:`、`test:` 等短前缀 + 英文简述；一次提交只做一件事。

## 许可证与文件头

- 本项目使用 **Apache License 2.0**（见 [LICENSE](LICENSE)）。提交贡献即表示你同意以同一许可证授权你的改动。
- 新建的自有源码文件（`.cpp` / `.h` / `.go` / `.c` / `CMakeLists.txt` 等）必须在文件头加入完整 Apache-2.0 声明，格式与现有文件一致：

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

- Go 文件使用同样的 `//` 注释块，CMake 文件使用 `#` 前缀。
- `third_party/` 下的第三方源码保留各自原有许可证与版权头，不要改写成 Apache-2.0。
- 新增第三方依赖时，在 [NOTICE](NOTICE) 登记名称、版权声明和许可证，并把许可证文本放到仓库或安装目录可访问的位置。

## 提交贡献者

如果你希望出现在 [CONTRIBUTORS.md](CONTRIBUTORS.md) 中，请在 Pull Request 描述里注明希望使用的名字与链接。新增贡献者请按“名字 — 说明”的格式追加。
