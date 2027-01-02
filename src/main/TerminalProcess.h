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

#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

namespace filedeck {

// ConPTY 会话：读写管道都在后台线程，UI 线程只取走有界输出缓冲、入队输入。
class TerminalProcess {
public:
    explicit TerminalProcess(std::function<void()> notify = {});
    ~TerminalProcess();
    TerminalProcess(const TerminalProcess&) = delete;
    TerminalProcess& operator=(const TerminalProcess&) = delete;

    // shell 为完整命令行，默认 PowerShell。-NoLogo 不悄悄换成 cmd。
    bool Start(const std::wstring& cwd, int cols, int rows, std::wstring shell = {});
    // 管道与 ConPTY 启动放到后台线程，避免 PowerShell 首次启动阻塞 UI 线程。
    bool StartAsync(const std::wstring& cwd, int cols, int rows, std::wstring shell = {});
    void Stop();
    bool Running() const { return running_.load(); }
    bool Starting() const { return starting_.load(); }
    bool Started() const { return started_.load(); }
    int ExitCode() const { return exitCode_.load(); }
    bool Resize(int cols, int rows);
    // 非阻塞；输入队列超过上限时丢弃新输入。
    void Write(std::string_view bytes);
    std::string TakeOutput();
    size_t PendingOutput() const;

private:
    bool StartCore(const std::wstring& cwd, int cols, int rows, std::wstring shell);
    void ReadLoop();
    void WriteLoop();
    void WaitLoop();

    std::function<void()> notify_;
    void* hpc_ = nullptr;
    void* inWrite_ = nullptr;
    void* outRead_ = nullptr;
    void* process_ = nullptr;
#ifndef _WIN32
    int masterFd_ = -1;
    int pid_ = -1;
#endif

    std::thread starter_, reader_, writer_, waiter_;
    std::mutex stateMutex_;
    mutable std::mutex outMutex_;
    std::string out_;
    std::mutex inMutex_;
    std::condition_variable inCv_;
    std::deque<std::string> inQueue_;
    size_t inBytes_ = 0;
    std::atomic<bool> stopping_{false};
    std::atomic<bool> started_{false};
    std::atomic<bool> starting_{false};
    std::atomic<bool> cancelStart_{false};
    std::atomic<bool> running_{false};
    std::atomic<int> exitCode_{-1};
};

}
