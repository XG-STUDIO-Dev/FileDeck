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

#include "main/TerminalProcess.h"

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <windows.h>

#include <algorithm>
#include <vector>

namespace filedeck {
namespace {

constexpr size_t kMaxOutput = 4u << 20;
constexpr size_t kMaxInput = 64u << 10;
constexpr int kPipeBuffer = 64 * 1024;

}

TerminalProcess::TerminalProcess(std::function<void()> notify) : notify_(std::move(notify)) {}

TerminalProcess::~TerminalProcess() {
    Stop();
}

bool TerminalProcess::Start(const std::wstring& cwd, int cols, int rows, std::wstring shell) {
    if (started_ || starting_.load()) return false;
    return StartCore(cwd, cols, rows, std::move(shell));
}

bool TerminalProcess::StartAsync(const std::wstring& cwd, int cols, int rows, std::wstring shell) {
    if (started_ || starting_.exchange(true)) return false;
    cancelStart_.store(false);
    if (starter_.joinable()) starter_.join();
    starter_ = std::thread([this, cwd, cols, rows, shell = std::move(shell)]() mutable {
        StartCore(cwd, cols, rows, std::move(shell));
        starting_.store(false);
        if (notify_) notify_();
    });
    return true;
}

bool TerminalProcess::StartCore(const std::wstring& cwd, int cols, int rows, std::wstring shell) {
    if (started_) return false;
    cols = std::max(1, cols);
    rows = std::max(1, rows);

    HANDLE inRead = nullptr, inWrite = nullptr, outRead = nullptr, outWrite = nullptr;
    if (!CreatePipe(&inRead, &inWrite, nullptr, kPipeBuffer) || !CreatePipe(&outRead, &outWrite, nullptr, kPipeBuffer)) {
        if (inRead) CloseHandle(inRead);
        if (inWrite) CloseHandle(inWrite);
        if (outRead) CloseHandle(outRead);
        if (outWrite) CloseHandle(outWrite);
        return false;
    }
    HPCON hpc = nullptr;
    const HRESULT hr = CreatePseudoConsole(COORD{static_cast<SHORT>(cols), static_cast<SHORT>(rows)}, inRead, outWrite, 0, &hpc);
    CloseHandle(inRead);
    CloseHandle(outWrite);
    if (FAILED(hr) || !hpc) {
        CloseHandle(inWrite);
        CloseHandle(outRead);
        std::lock_guard lock(inMutex_);
        inQueue_.clear();
        inBytes_ = 0;
        return false;
    }

    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    std::vector<unsigned char> attrBuffer(attrSize);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuffer.data());
    bool ok = InitializeProcThreadAttributeList(attrs, 1, 0, &attrSize) &&
              UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, hpc, sizeof(hpc), nullptr, nullptr);
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    // 显式清空标准句柄，否则子进程会继承调用方被重定向的 stdout 而不是走 ConPTY。
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = nullptr;
    si.StartupInfo.hStdOutput = nullptr;
    si.StartupInfo.hStdError = nullptr;
    si.lpAttributeList = attrs;
    PROCESS_INFORMATION pi{};
    std::wstring command = shell.empty() ? L"powershell.exe -NoLogo" : std::move(shell);
    std::vector<wchar_t> commandLine(command.begin(), command.end());
    commandLine.push_back(L'\0');
    const wchar_t* workDir = nullptr;
    if (!cwd.empty()) {
        const DWORD attr = GetFileAttributesW(cwd.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) workDir = cwd.c_str();
    }
    if (ok && !cancelStart_.load()) {
        ok = CreateProcessW(nullptr, commandLine.data(), nullptr, nullptr, FALSE,
                            EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT, nullptr, workDir,
                            &si.StartupInfo, &pi) != FALSE;
    } else {
        ok = false;
    }
    DeleteProcThreadAttributeList(attrs);
    if (!ok || cancelStart_.load()) {
        if (pi.hProcess) {
            TerminateProcess(pi.hProcess, 1);
            CloseHandle(pi.hProcess);
        }
        if (pi.hThread) CloseHandle(pi.hThread);
        ClosePseudoConsole(hpc);
        CloseHandle(inWrite);
        CloseHandle(outRead);
        std::lock_guard lock(inMutex_);
        inQueue_.clear();
        inBytes_ = 0;
        return false;
    }
    CloseHandle(pi.hThread);

    {
        // 保留启动期间已排队的输入，避免用户在 PowerShell 尚未就绪时敲的键被丢掉。
        std::lock_guard lock(inMutex_);
        stopping_ = false;
    }
    {
        std::lock_guard lock(outMutex_);
        out_.clear();
    }
    {
        std::lock_guard lock(stateMutex_);
        hpc_ = hpc;
        inWrite_ = inWrite;
        outRead_ = outRead;
        process_ = pi.hProcess;
    }
    exitCode_ = -1;
    running_ = true;
    reader_ = std::thread([this] { ReadLoop(); });
    writer_ = std::thread([this] { WriteLoop(); });
    waiter_ = std::thread([this] { WaitLoop(); });
    started_ = true;
    return true;
}

void TerminalProcess::Stop() {
    cancelStart_.store(true);
    if (starter_.joinable()) starter_.join();
    cancelStart_.store(false);
    if (!started_.exchange(false)) return;
    {
        std::lock_guard lock(inMutex_);
        stopping_ = true;
    }
    inCv_.notify_all();
    if (process_) TerminateProcess(static_cast<HANDLE>(process_), 1);
    if (hpc_) {
        ClosePseudoConsole(static_cast<HPCON>(hpc_));
        hpc_ = nullptr;
    }
    if (outRead_) CancelIoEx(static_cast<HANDLE>(outRead_), nullptr);
    if (waiter_.joinable()) waiter_.join();
    if (reader_.joinable()) reader_.join();
    if (writer_.joinable()) writer_.join();
    if (inWrite_) CloseHandle(static_cast<HANDLE>(inWrite_));
    if (outRead_) CloseHandle(static_cast<HANDLE>(outRead_));
    if (process_) CloseHandle(static_cast<HANDLE>(process_));
    inWrite_ = outRead_ = process_ = nullptr;
    running_ = false;
    std::lock_guard lock(inMutex_);
    inQueue_.clear();
    inBytes_ = 0;
}

bool TerminalProcess::Resize(int cols, int rows) {
    std::lock_guard lock(stateMutex_);
    if (!hpc_) return false;
    return SUCCEEDED(ResizePseudoConsole(static_cast<HPCON>(hpc_),
                                         COORD{static_cast<SHORT>(std::max(1, cols)), static_cast<SHORT>(std::max(1, rows))}));
}

void TerminalProcess::Write(std::string_view bytes) {
    if (bytes.empty() || (!running_ && !starting_)) return;
    std::lock_guard lock(inMutex_);
    if (stopping_ || inBytes_ + bytes.size() > kMaxInput) return;
    inQueue_.emplace_back(bytes);
    inBytes_ += bytes.size();
    inCv_.notify_one();
}

std::string TerminalProcess::TakeOutput() {
    std::lock_guard lock(outMutex_);
    std::string out;
    out.swap(out_);
    return out;
}

size_t TerminalProcess::PendingOutput() const {
    std::lock_guard lock(outMutex_);
    return out_.size();
}

void TerminalProcess::ReadLoop() {
    char buffer[8192];
    for (;;) {
        DWORD read = 0;
        if (!ReadFile(static_cast<HANDLE>(outRead_), buffer, sizeof(buffer), &read, nullptr) || read == 0) break;
        {
            std::lock_guard lock(outMutex_);
            out_.append(buffer, read);
            if (out_.size() > kMaxOutput) out_.erase(0, out_.size() - kMaxOutput);
        }
        if (notify_) notify_();
    }
    if (notify_) notify_();
}

void TerminalProcess::WriteLoop() {
    for (;;) {
        std::string chunk;
        {
            std::unique_lock lock(inMutex_);
            inCv_.wait(lock, [this] { return stopping_ || !inQueue_.empty(); });
            if (stopping_ && inQueue_.empty()) break;
            chunk = std::move(inQueue_.front());
            inQueue_.pop_front();
            inBytes_ -= chunk.size();
        }
        DWORD written = 0;
        if (!WriteFile(static_cast<HANDLE>(inWrite_), chunk.data(), static_cast<DWORD>(chunk.size()), &written, nullptr)) break;
    }
}

void TerminalProcess::WaitLoop() {
    if (!process_) return;
    WaitForSingleObject(static_cast<HANDLE>(process_), INFINITE);
    DWORD code = 0;
    if (GetExitCodeProcess(static_cast<HANDLE>(process_), &code)) exitCode_ = static_cast<int>(code);
    running_ = false;
    if (notify_) notify_();
}

}