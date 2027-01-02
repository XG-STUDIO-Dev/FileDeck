# Copyright 2026 XGstudio
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.24)
project(FileDeck LANGUAGES C CXX)

if(WIN32 AND NOT MSVC)
    message(FATAL_ERROR "FileDeck Windows builds require MSVC.")
endif()
if(WIN32)
set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreadedDLL)
set(CMAKE_CXX_EXTENSIONS OFF)

# 默认使用 third_party 下随仓库交付的 UI Pro / Core 快照，可用 -D 变量改指外部工作副本。
set(XGSTUDIO_ROOT "$ENV{XGSTUDIO_ROOT}" CACHE PATH "Optional parent directory of external XG Studio repositories")
set(XG_CORE_DIR "" CACHE PATH "Override the XGStudio-cpp-Core source directory")
set(XG_UI_PRO_DIR "" CACHE PATH "Override the XGStudio-cpp-UI-Pro source directory")
if(NOT XG_CORE_DIR)
    set(XG_CORE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/XG-STUDIO-Dev/XGStudio-cpp-Core")
    if(NOT EXISTS "${XG_CORE_DIR}/CMakeLists.txt" AND XGSTUDIO_ROOT)
        set(XG_CORE_DIR "${XGSTUDIO_ROOT}/XGStudio-cpp-Core")
    endif()
endif()
if(NOT XG_UI_PRO_DIR)
    set(XG_UI_PRO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/XG-STUDIO-Dev/XGStudio-cpp-UI-Pro")
    if(NOT EXISTS "${XG_UI_PRO_DIR}/CMakeLists.txt" AND XGSTUDIO_ROOT)
        set(XG_UI_PRO_DIR "${XGSTUDIO_ROOT}/XGStudio-cpp-UI-Pro")
    endif()
endif()
foreach(dir IN ITEMS XG_CORE_DIR XG_UI_PRO_DIR)
    if(NOT EXISTS "${${dir}}/CMakeLists.txt")
        message(FATAL_ERROR "Missing ${${dir}}/CMakeLists.txt. Pass -DXG_CORE_DIR=<source> and -DXG_UI_PRO_DIR=<source>.")
    endif()
endforeach()

# modCore 在配置时收集已有目标，必须最后引入。
foreach(module IN ITEMS Fs Watch Secure Crash System Window Shell Core)
    string(TOUPPER "${module}" upper)
    set(XG${upper}_BUILD_DEMO OFF)
    add_subdirectory("${XG_CORE_DIR}/mod${module}" "deps/core/${module}" EXCLUDE_FROM_ALL)
endforeach()
set(XGUI_BUILD_DEMO OFF)
set(XGUI_BUILD_SHARED OFF)
set(XGUI_STATIC_RUNTIME OFF)
add_subdirectory("${XG_UI_PRO_DIR}" deps/ui-pro EXCLUDE_FROM_ALL)

function(filedeck_git2)
    include(FetchContent)
    set(FILEDECK_LIBGIT2_URL "https://codeload.github.com/libgit2/libgit2/tar.gz/refs/tags/v1.9.7"
        CACHE STRING "libgit2 1.9.7 archive URL or local file")
    string(REPLACE "\\" "/" archive "${FILEDECK_LIBGIT2_URL}")
    FetchContent_Declare(git2
        URL "${archive}"
        URL_HASH SHA512=96924a4fd87669ad91d40669946cd249b646f3ce85380fc12b553b6c20338ff3c1df5faa6f168b2ca12ed20c8309116a05021f9710ee7ff61e5b8a249172b0ba
        SOURCE_SUBDIR filedeck-manual-add)
    FetchContent_MakeAvailable(git2)
    set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
    set(CMAKE_POLICY_DEFAULT_CMP0126 NEW)
    set(BUILD_SHARED_LIBS OFF)
    set(STATIC_CRT OFF)
    set(BUILD_CLI OFF)
    set(BUILD_TESTS OFF)
    set(USE_SSH OFF)
    set(USE_HTTPS Schannel)
    set(USE_BUNDLED_ZLIB ON)
    add_subdirectory("${git2_SOURCE_DIR}" "${git2_BINARY_DIR}" EXCLUDE_FROM_ALL)
    target_include_directories(libgit2package SYSTEM INTERFACE "$<BUILD_INTERFACE:${git2_SOURCE_DIR}/include>")
    install(FILES "${git2_SOURCE_DIR}/COPYING" DESTINATION licenses/libgit2)
endfunction()
filedeck_git2()

set(FILEDECK_VTERM_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/neovim/libvterm")
add_library(filedeck_vterm STATIC
    "${FILEDECK_VTERM_DIR}/src/encoding.c"
    "${FILEDECK_VTERM_DIR}/src/keyboard.c"
    "${FILEDECK_VTERM_DIR}/src/mouse.c"
    "${FILEDECK_VTERM_DIR}/src/parser.c"
    "${FILEDECK_VTERM_DIR}/src/pen.c"
    "${FILEDECK_VTERM_DIR}/src/screen.c"
    "${FILEDECK_VTERM_DIR}/src/state.c"
    "${FILEDECK_VTERM_DIR}/src/unicode.c"
    "${FILEDECK_VTERM_DIR}/src/vterm.c")
target_include_directories(filedeck_vterm PUBLIC "${FILEDECK_VTERM_DIR}/include" PRIVATE "${FILEDECK_VTERM_DIR}/src")
target_compile_definitions(filedeck_vterm PRIVATE _CRT_SECURE_NO_WARNINGS)
set_target_properties(filedeck_vterm PROPERTIES C_STANDARD 99 C_EXTENSIONS OFF)
if(MSVC)
    target_compile_options(filedeck_vterm PRIVATE /W0)
endif()

add_library(filedeck_lib STATIC
    src/main/Diagnostics.cpp
    src/main/FileDrag.cpp
    src/main/FileOperations.cpp
    src/main/GitHubClone.cpp
    src/main/GitHubPath.cpp
    src/main/LocalDirectory.cpp
    src/main/RecycleBin.cpp
    src/main/RemoteClient.cpp
    src/main/ShellIcons.cpp
    src/main/ShellMenu.cpp
    src/main/TerminalProcess.cpp
    src/ui/FileMenu.cpp
    src/ui/FileView.cpp
    src/ui/TerminalPanel.cpp
    src/ui/Workbench.cpp)
target_include_directories(filedeck_lib PUBLIC src)
target_compile_features(filedeck_lib PUBLIC cxx_std_20)
target_compile_definitions(filedeck_lib PUBLIC UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(filedeck_lib PUBLIC /utf-8 /permissive- /W4)
target_link_libraries(filedeck_lib PUBLIC XGCORE::xgcore XGUI::xgui XGUI::fluent2 shell32 ole32 advapi32
                       PRIVATE filedeck_vterm libgit2package propsys oleaut32)

add_executable(FileDeck WIN32 src/main/Main.cpp assets/FileDeck.rc)
target_link_libraries(FileDeck PRIVATE filedeck_lib imm32)
set_property(DIRECTORY PROPERTY VS_STARTUP_PROJECT FileDeck)

set(CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS_SKIP TRUE)
include(InstallRequiredSystemLibraries)
if(NOT CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS)
    message(FATAL_ERROR "MSVC redistributables missing. Check MSVC_REDIST_DIR.")
endif()
add_custom_command(TARGET FileDeck POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS} "$<TARGET_FILE_DIR:FileDeck>"
    VERBATIM)
install(TARGETS FileDeck RUNTIME DESTINATION .)
install(FILES ${CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS} DESTINATION .)

find_program(GO_EXECUTABLE NAMES go)
if(GO_EXECUTABLE)
    add_custom_target(filedeck_sidecar ALL
        COMMAND "${GO_EXECUTABLE}" build -ldflags "-H=windowsgui -s -w" -o "$<TARGET_FILE_DIR:FileDeck>/filedeck-sidecar.exe" .
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/src/sidecar"
        COMMENT "Building Go SFTP and GitHub sidecar"
        VERBATIM)
    add_dependencies(FileDeck filedeck_sidecar)
    install(FILES "$<TARGET_FILE_DIR:FileDeck>/filedeck-sidecar.exe" DESTINATION .)
else()
    message(WARNING "go not found; filedeck-sidecar.exe will not be built")
endif()

include(CTest)
if(BUILD_TESTING)
    # 手动性能测量会创建 10 万个临时文件，不随常规回归运行。
    add_executable(FileDeckBench EXCLUDE_FROM_ALL tests/LocalBenchmark.cpp)
    target_link_libraries(FileDeckBench PRIVATE filedeck_lib psapi)
    add_executable(FileDeckWindowBaseline EXCLUDE_FROM_ALL tests/WindowBaseline.cpp)
    target_link_libraries(FileDeckWindowBaseline PRIVATE filedeck_lib psapi)
    add_executable(FileDeckTests tests/Integration.cpp)
    target_link_libraries(FileDeckTests PRIVATE filedeck_lib)
    add_executable(FileDeckCloneTests tests/Clone.cpp)
    target_link_libraries(FileDeckCloneTests PRIVATE filedeck_lib libgit2package)
    add_test(NAME core.clone COMMAND FileDeckCloneTests)
    set_tests_properties(core.clone PROPERTIES TIMEOUT 60)
    add_executable(FileDeckTransferTests tests/Transfers.cpp)
    target_link_libraries(FileDeckTransferTests PRIVATE filedeck_lib)
    add_test(NAME core.transfers COMMAND FileDeckTransferTests shell)
    add_test(NAME core.fileclipboard COMMAND FileDeckTransferTests clipboard)
    add_test(NAME ui.transfers COMMAND FileDeckTransferTests view)
    set_tests_properties(core.transfers core.fileclipboard ui.transfers PROPERTIES TIMEOUT 60)
    add_test(NAME core.local COMMAND FileDeckTests local)
    add_test(NAME core.operations COMMAND FileDeckTests operations)
    add_test(NAME core.shellmenu COMMAND FileDeckTests shellmenu)
    add_test(NAME ui.navigation COMMAND FileDeckTests navigation)
    add_test(NAME ui.locations COMMAND FileDeckTests locations)
    add_test(NAME ui.recycle COMMAND FileDeckTests recycle)
    add_test(NAME ui.empty-recycle COMMAND FileDeckTests empty-recycle)
    set_tests_properties(ui.recycle ui.empty-recycle PROPERTIES TIMEOUT 60)
    add_test(NAME ui.operations COMMAND FileDeckTests editing)
    add_test(NAME ui.context COMMAND FileDeckTests context)
    add_test(NAME ui.checkboxes COMMAND FileDeckTests checkboxes)
    add_test(NAME ui.marquee COMMAND FileDeckTests marquee)
    add_test(NAME ui.filedrag COMMAND FileDeckTests filedrag)
    add_test(NAME ui.panes COMMAND FileDeckTests panes)
    add_test(NAME ui.settings COMMAND FileDeckTests settings)
    add_test(NAME ui.offscreen COMMAND FileDeckTests offscreen)
    add_test(NAME ui.views COMMAND FileDeckTests views)
    add_test(NAME ui.workbench COMMAND FileDeckTests workbench)
    add_test(NAME ui.git COMMAND FileDeckTests git WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(NAME ui.sidebars COMMAND FileDeckTests sidebars)
    add_test(NAME ui.animations COMMAND FileDeckTests animations)
    add_test(NAME ui.icons COMMAND FileDeckTests icons)
    add_test(NAME ui.composition COMMAND FileDeckTests composition)
    add_test(NAME ui.dirty COMMAND FileDeckTests dirty)
    add_test(NAME ui.terminal-ui COMMAND FileDeckTests terminal-ui)
    add_test(NAME ui.tabs COMMAND FileDeckTests tabs)
    add_test(NAME ui.titlebar COMMAND FileDeckTests titlebar)
    add_test(NAME ui.terminal COMMAND FileDeckTests terminal)
    add_test(NAME core.remote COMMAND FileDeckTests remote)
    add_test(NAME ui.github COMMAND FileDeckTests github)
    set_tests_properties(core.local core.operations core.shellmenu ui.navigation ui.locations ui.operations ui.context
                         ui.checkboxes ui.marquee ui.filedrag ui.panes ui.settings ui.offscreen ui.views ui.workbench ui.git ui.sidebars ui.animations ui.icons
                         ui.composition ui.dirty ui.terminal-ui ui.tabs ui.titlebar ui.github PROPERTIES TIMEOUT 60)
    set_tests_properties(ui.terminal core.remote PROPERTIES TIMEOUT 90)
    if(GO_EXECUTABLE)
        add_test(NAME remote.sidecar COMMAND "${GO_EXECUTABLE}" test -count=1 -timeout 90s ./...
            WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/src/sidecar")
        set_tests_properties(remote.sidecar PROPERTIES TIMEOUT 150)
    endif()
endif()

else()
# ---- Native Linux (Wayland/X11) build ----
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(Qt6 REQUIRED COMPONENTS Core Gui Widgets Svg)
find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBGIT2 REQUIRED IMPORTED_TARGET libgit2)

set(FILEDECK_VTERM_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/neovim/libvterm")
add_library(filedeck_vterm STATIC
    "${FILEDECK_VTERM_DIR}/src/encoding.c"
    "${FILEDECK_VTERM_DIR}/src/keyboard.c"
    "${FILEDECK_VTERM_DIR}/src/mouse.c"
    "${FILEDECK_VTERM_DIR}/src/parser.c"
    "${FILEDECK_VTERM_DIR}/src/pen.c"
    "${FILEDECK_VTERM_DIR}/src/screen.c"
    "${FILEDECK_VTERM_DIR}/src/state.c"
    "${FILEDECK_VTERM_DIR}/src/unicode.c"
    "${FILEDECK_VTERM_DIR}/src/vterm.c")
target_include_directories(filedeck_vterm PUBLIC "${FILEDECK_VTERM_DIR}/include" PRIVATE "${FILEDECK_VTERM_DIR}/src")
target_compile_options(filedeck_vterm PRIVATE -w)
set_target_properties(filedeck_vterm PROPERTIES C_STANDARD 99 C_EXTENSIONS OFF)

set(XG_UI_PRO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/XG-STUDIO-Dev/XGStudio-cpp-UI-Pro")
file(GLOB_RECURSE FILEDECK_XGUI_SOURCES "${XG_UI_PRO_DIR}/src/*.cpp")
list(FILTER FILEDECK_XGUI_SOURCES EXCLUDE REGEX "/src/(Gfx|Paint|Text|Shadow|Bitmap)\\.cpp$")
list(FILTER FILEDECK_XGUI_SOURCES EXCLUDE REGEX "/src/d3d/")
list(FILTER FILEDECK_XGUI_SOURCES EXCLUDE REGEX "/src/Materials/")
add_library(filedeck_xgui STATIC ${FILEDECK_XGUI_SOURCES} "${XG_UI_PRO_DIR}/packs/fluent2/Pack.cpp")
target_include_directories(filedeck_xgui PUBLIC "${XG_UI_PRO_DIR}/include")
target_include_directories(filedeck_xgui PRIVATE "${XG_UI_PRO_DIR}/src")
target_compile_features(filedeck_xgui PUBLIC cxx_std_17)
target_compile_options(filedeck_xgui PRIVATE -fPIC -w)
target_link_libraries(filedeck_xgui PUBLIC Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Svg)

add_library(filedeck_lib STATIC
    src/linux/DiagnosticsLinux.cpp
    src/linux/FileDragLinux.cpp
    src/linux/FileOperationsLinux.cpp
    src/linux/GitHubCloneLinux.cpp
    src/linux/GitHubPathLinux.cpp
    src/linux/LocalDirectoryLinux.cpp
    src/linux/Platform.cpp
    src/linux/RemoteClientLinux.cpp
    src/linux/ShellIconsLinux.cpp
    src/linux/ShellMenuLinux.cpp
    src/linux/TerminalProcessLinux.cpp
    src/ui/FileMenu.cpp
    src/ui/FileView.cpp
    src/ui/TerminalPanel.cpp
    src/ui/Workbench.cpp)
target_include_directories(filedeck_lib PUBLIC src)
target_compile_features(filedeck_lib PUBLIC cxx_std_20)
target_compile_options(filedeck_lib PRIVATE -fPIC -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)
target_link_libraries(filedeck_lib PUBLIC filedeck_xgui Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Svg
                      PRIVATE filedeck_vterm PkgConfig::LIBGIT2 pthread util dl)

add_executable(FileDeck src/linux/MainLinux.cpp)
target_link_libraries(FileDeck PRIVATE filedeck_lib)
target_compile_options(FileDeck PRIVATE -fPIC -Wall -Wextra -Wno-unused-parameter)
set_target_properties(FileDeck PROPERTIES OUTPUT_NAME "FileDeck")
# 应用窗口图标嵌入二进制（与安装的 hicolor 图标同源：GitHub 仓库头像）。
qt_add_resources(FileDeck "filedeck_icon"
    PREFIX "/"
    BASE "${CMAKE_CURRENT_SOURCE_DIR}/assets/logo"
    FILES "${CMAKE_CURRENT_SOURCE_DIR}/assets/logo/filedeck.png")

find_program(GO_EXECUTABLE NAMES go)
if(GO_EXECUTABLE)
    add_custom_target(filedeck_sidecar ALL
        COMMAND "${GO_EXECUTABLE}" build -ldflags "-s -w" -o "$<TARGET_FILE_DIR:FileDeck>/filedeck-sidecar" .
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/src/sidecar"
        COMMENT "Building Go SFTP and GitHub sidecar"
        VERBATIM)
    add_dependencies(FileDeck filedeck_sidecar)
else()
    message(WARNING "go not found; filedeck-sidecar will not be built")
endif()

install(TARGETS FileDeck RUNTIME DESTINATION bin)
if(GO_EXECUTABLE)
    install(PROGRAMS "${CMAKE_CURRENT_BINARY_DIR}/filedeck-sidecar" DESTINATION bin)
endif()
# Exec 经 /usr/bin/env 解析：xdg-desktop-portal 的 host portal 需要可执行文件路径为绝对路径才能识别 app id。
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/assets/filedeck.desktop" DESTINATION share/applications)
foreach(icon_size IN ITEMS 16 24 32 48 64 128 256)
    install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/assets/icons/hicolor/${icon_size}x${icon_size}/apps/filedeck.png"
            DESTINATION "share/icons/hicolor/${icon_size}x${icon_size}/apps")
endforeach()
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE" "${CMAKE_CURRENT_SOURCE_DIR}/NOTICE"
        DESTINATION share/doc/filedeck)

include(CTest)
if(BUILD_TESTING)
    add_executable(FileDeckLinuxSmoke tests/linux/SmokeTests.cpp)
    target_link_libraries(FileDeckLinuxSmoke PRIVATE filedeck_lib)
    target_compile_options(FileDeckLinuxSmoke PRIVATE -fPIC -Wall -Wextra -Wno-unused-parameter)
    add_test(NAME linux.core COMMAND FileDeckLinuxSmoke)
    add_executable(FileDeckLinuxUiSmoke tests/linux/UiSmokeTests.cpp)
    target_link_libraries(FileDeckLinuxUiSmoke PRIVATE filedeck_lib)
    target_compile_options(FileDeckLinuxUiSmoke PRIVATE -fPIC -Wall -Wextra -Wno-unused-parameter)
    add_test(NAME linux.ui COMMAND FileDeckLinuxUiSmoke)
    set_tests_properties(linux.core linux.ui PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 180)
    # 需要访问 api.github.com 与 raw.githubusercontent.com；离线时用 ctest -LE network 跳过。
    add_executable(FileDeckLinuxNetworkTests tests/linux/NetworkTests.cpp)
    target_link_libraries(FileDeckLinuxNetworkTests PRIVATE filedeck_lib)
    target_compile_options(FileDeckLinuxNetworkTests PRIVATE -fPIC -Wall -Wextra -Wno-unused-parameter)
    add_test(NAME linux.network COMMAND FileDeckLinuxNetworkTests)
    set_tests_properties(linux.network PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 180 LABELS network)
    if(GO_EXECUTABLE)
        add_test(NAME linux.sidecar COMMAND "${GO_EXECUTABLE}" test -count=1 -timeout 90s ./...
            WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/src/sidecar")
        set_tests_properties(linux.sidecar PROPERTIES TIMEOUT 150)
    endif()
endif()
endif()
