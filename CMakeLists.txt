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

if(NOT WIN32 OR NOT MSVC)
    message(FATAL_ERROR "FileDeck requires Windows and MSVC.")
endif()
set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreadedDLL)
set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
add_compile_options($<$<CONFIG:Release>:/Gy> $<$<CONFIG:Release>:/Gw>)
add_link_options($<$<CONFIG:Release>:/OPT:REF> $<$<CONFIG:Release>:/OPT:ICF>)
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

function(filedeck_libssh2)
    include(FetchContent)
    set(FILEDECK_LIBSSH2_URL "https://codeload.github.com/libssh2/libssh2/tar.gz/refs/tags/libssh2-1.11.1"
        CACHE STRING "libssh2 1.11.1 archive URL or local file")
    string(REPLACE "\\" "/" archive "${FILEDECK_LIBSSH2_URL}")
    FetchContent_Declare(libssh2
        URL "${archive}"
        URL_HASH SHA512=616efcd7f5c1fb1046104ebce70549e4756e2a55150efa2df5bb7123051d3bf336023cedcbfe932cd7c690a0b4d1f1a93c760ea39f1dba50c2b06d0945dca958
        SOURCE_SUBDIR filedeck-manual-add)
    FetchContent_MakeAvailable(libssh2)
    set(config_dir "${CMAKE_CURRENT_BINARY_DIR}/libssh2-config")
    file(MAKE_DIRECTORY "${config_dir}")
    file(WRITE "${config_dir}/libssh2_config.h"
        "#define HAVE_INTTYPES_H 1\n#define HAVE_STRTOLL 1\n#define HAVE_SNPRINTF 1\n#define HAVE_SELECT 1\n")
    set(sources agent.c bcrypt_pbkdf.c channel.c comp.c chacha.c cipher-chachapoly.c crypt.c crypto.c
        global.c hostkey.c keepalive.c kex.c knownhost.c mac.c misc.c packet.c pem.c poly1305.c
        publickey.c scp.c session.c sftp.c transport.c userauth.c userauth_kbd_packet.c version.c)
    list(TRANSFORM sources PREPEND "${libssh2_SOURCE_DIR}/src/")
    add_library(filedeck_libssh2 STATIC ${sources})
    set_target_properties(filedeck_libssh2 PROPERTIES INTERPROCEDURAL_OPTIMIZATION_RELEASE OFF)
    target_include_directories(filedeck_libssh2 PUBLIC "${libssh2_SOURCE_DIR}/include"
        PRIVATE "${libssh2_SOURCE_DIR}/src" "${config_dir}")
    target_compile_definitions(filedeck_libssh2 PRIVATE LIBSSH2_WINCNG LIBSSH2_ECDSA_WINCNG)
    target_compile_options(filedeck_libssh2 PRIVATE /W0 /utf-8)
    set_target_properties(filedeck_libssh2 PROPERTIES C_STANDARD 99 C_EXTENSIONS OFF)
    target_link_libraries(filedeck_libssh2 PUBLIC ws2_32 crypt32 bcrypt)
    install(FILES "${libssh2_SOURCE_DIR}/COPYING" DESTINATION licenses/libssh2)
endfunction()
filedeck_libssh2()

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
set(FILEDECK_VC_RUNTIME_DLLS msvcp140.dll msvcp140_atomic_wait.dll vcruntime140.dll vcruntime140_1.dll)
set(FILEDECK_RUNTIME_LIBS "")
foreach(lib IN LISTS CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS)
    get_filename_component(name "${lib}" NAME)
    if(name IN_LIST FILEDECK_VC_RUNTIME_DLLS)
        list(APPEND FILEDECK_RUNTIME_LIBS "${lib}")
    endif()
endforeach()
list(LENGTH FILEDECK_RUNTIME_LIBS runtime_count)
list(LENGTH FILEDECK_VC_RUNTIME_DLLS required_count)
if(NOT runtime_count EQUAL required_count)
    message(FATAL_ERROR "MSVC runtime DLLs incomplete. Check MSVC_REDIST_DIR.")
endif()
add_custom_command(TARGET FileDeck POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${FILEDECK_RUNTIME_LIBS} "$<TARGET_FILE_DIR:FileDeck>"
    VERBATIM)
install(TARGETS FileDeck RUNTIME DESTINATION .)
install(FILES ${FILEDECK_RUNTIME_LIBS} DESTINATION .)

add_executable(filedeck_sidecar WIN32
    src/sidecar/SidecarMain.cpp
    src/sidecar/SidecarServer.cpp
    src/sidecar/SidecarGitHub.cpp
    src/sidecar/SidecarHttp.cpp)
target_include_directories(filedeck_sidecar PRIVATE src)
target_compile_features(filedeck_sidecar PRIVATE cxx_std_20)
target_compile_definitions(filedeck_sidecar PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(filedeck_sidecar PRIVATE /utf-8 /permissive- /W4)
target_link_libraries(filedeck_sidecar PRIVATE filedeck_libssh2 winhttp shell32 advapi32)
set_target_properties(filedeck_sidecar PROPERTIES OUTPUT_NAME "filedeck-sidecar" INTERPROCEDURAL_OPTIMIZATION_RELEASE OFF)
add_dependencies(FileDeck filedeck_sidecar)
install(TARGETS filedeck_sidecar RUNTIME DESTINATION .)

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
    add_executable(FileDeckSidecarTests tests/SidecarTests.cpp)
    target_include_directories(FileDeckSidecarTests PRIVATE src)
    target_compile_features(FileDeckSidecarTests PRIVATE cxx_std_20)
    target_compile_definitions(FileDeckSidecarTests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_compile_options(FileDeckSidecarTests PRIVATE /utf-8 /permissive-)
    target_link_libraries(FileDeckSidecarTests PRIVATE ws2_32)
    add_dependencies(FileDeckSidecarTests filedeck_sidecar)
    add_test(NAME remote.sidecar COMMAND FileDeckSidecarTests "$<TARGET_FILE:filedeck_sidecar>")
    set_tests_properties(remote.sidecar PROPERTIES TIMEOUT 150)
endif()
