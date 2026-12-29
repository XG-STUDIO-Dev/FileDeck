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

#include "xgipc/xgipc.h"

#include <windows.h>
#include <sddl.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <tuple>
#include <utility>

namespace xgipc {
namespace {

constexpr DWORD kBufferSize = 64 * 1024;
constexpr DWORD kWaitSliceMs = 100;   // 接受/读线程用切片轮询停止标志
constexpr size_t kHeaderSize = 8;

std::wstring MakePath(const std::wstring& name) {
    if (name.size() >= 2 && name[0] == L'\\' && name[1] == L'\\') return name;
    return L"\\\\.\\pipe\\" + name;
}

void SetErr(std::string* err, const char* what, DWORD code = 0) {
    if (!err) return;
    char buf[32];
    std::snprintf(buf, sizeof buf, " (0x%08lx)", static_cast<unsigned long>(code));
    *err = what ? what : "";
    if (code) *err += buf;
}

bool IsClosedError(DWORD code) {
    return code == ERROR_BROKEN_PIPE || code == ERROR_PIPE_NOT_CONNECTED ||
           code == ERROR_NO_DATA || code == ERROR_OPERATION_ABORTED ||
           code == ERROR_INVALID_HANDLE;
}

bool QueryTokenIdentity(HANDLE token, std::wstring* sid, uint32_t* sessionId) {
    if (sid) sid->clear();
    if (sessionId) *sessionId = 0;

    DWORD needed = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    if (!needed) return false;
    std::vector<uint8_t> userData(needed);
    if (!GetTokenInformation(token, TokenUser, userData.data(), needed, &needed)) return false;

    bool ok = true;
    if (sid) {
        LPWSTR text = nullptr;
        if (ConvertSidToStringSidW(reinterpret_cast<PSID>(
                                        reinterpret_cast<TOKEN_USER*>(userData.data())->User.Sid),
                                    &text)) {
            *sid = text;
            LocalFree(text);
        } else {
            ok = false;
        }
    }
    if (sessionId) {
        DWORD size = sizeof(*sessionId);
        if (!GetTokenInformation(token, TokenSessionId, sessionId, size, &size)) ok = false;
    }
    return ok;
}

bool QueryProcessIdentity(DWORD pid, std::wstring* sid, uint32_t* sessionId) {
    if (sid) sid->clear();
    if (sessionId) *sessionId = 0;
    if (!pid) return false;

    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return false;
    HANDLE token = nullptr;
    const bool opened = OpenProcessToken(process, TOKEN_QUERY, &token) != FALSE;
    bool ok = false;
    if (opened) {
        ok = QueryTokenIdentity(token, sid, sessionId);
        CloseHandle(token);
    }
    CloseHandle(process);
    if (sessionId && !*sessionId) {
        DWORD processSession = 0;
        if (ProcessIdToSessionId(pid, &processSession)) *sessionId = processSession;
    }
    return ok;
}

bool QueryNamedPipeClientIdentity(HANDLE pipe, std::wstring* sid, uint32_t* sessionId) {
    if (sid) sid->clear();
    if (sessionId) *sessionId = 0;
    if (!ImpersonateNamedPipeClient(pipe)) return false;

    HANDLE token = nullptr;
    bool ok = false;
    if (OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token)) {
        ok = QueryTokenIdentity(token, sid, sessionId);
        CloseHandle(token);
    }
    const BOOL reverted = RevertToSelf();
    if (!reverted) ok = false;
    return ok;
}

struct PipeSecurity {
    SECURITY_DESCRIPTOR descriptor{};
    PACL acl = nullptr;
    std::vector<uint8_t> sidData;
    SECURITY_ATTRIBUTES attributes{};

    ~PipeSecurity() {
        if (acl) LocalFree(acl);
    }

    bool Build(AccessMode mode, std::string* err) {
        if (mode != AccessMode::CurrentUser && mode != AccessMode::AllUsers) {
            SetErr(err, "invalid pipe access mode");
            return false;
        }
        if (acl) {
            LocalFree(acl);
            acl = nullptr;
        }
        sidData.clear();
        descriptor = SECURITY_DESCRIPTOR{};
        attributes = SECURITY_ATTRIBUTES{};

        PSID sid = nullptr;
        if (mode == AccessMode::AllUsers || mode == AccessMode::Everyone) {
            sidData.resize(SECURITY_MAX_SID_SIZE);
            DWORD sidSize = static_cast<DWORD>(sidData.size());
            if (!CreateWellKnownSid(WinWorldSid, nullptr, sidData.data(), &sidSize)) {
                SetErr(err, "CreateWellKnownSid failed", GetLastError());
                return false;
            }
            sid = reinterpret_cast<PSID>(sidData.data());
        } else {
            HANDLE token = nullptr;
            if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
                SetErr(err, "OpenProcessToken failed", GetLastError());
                return false;
            }
            DWORD needed = 0;
            GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
            if (!needed) {
                const DWORD code = GetLastError();
                CloseHandle(token);
                SetErr(err, "GetTokenInformation size failed", code);
                return false;
            }
            sidData.resize(needed);
            if (!GetTokenInformation(token, TokenUser, sidData.data(), needed, &needed)) {
                const DWORD code = GetLastError();
                CloseHandle(token);
                SetErr(err, "GetTokenInformation failed", code);
                return false;
            }
            CloseHandle(token);
            sid = reinterpret_cast<TOKEN_USER*>(sidData.data())->User.Sid;
        }

        const DWORD sidLength = GetLengthSid(sid);
        if (!sidLength) {
            SetErr(err, "GetLengthSid failed", GetLastError());
            return false;
        }
        const size_t aclSize = sizeof(ACL) + sizeof(ACCESS_ALLOWED_ACE) - sizeof(DWORD) + sidLength;
        acl = static_cast<PACL>(LocalAlloc(LPTR, aclSize));
        if (!acl || !InitializeAcl(acl, static_cast<DWORD>(aclSize), ACL_REVISION) ||
            !AddAccessAllowedAce(acl, ACL_REVISION, GENERIC_READ | GENERIC_WRITE, sid)) {
            const DWORD code = GetLastError();
            if (acl) {
                LocalFree(acl);
                acl = nullptr;
            }
            SetErr(err, "build pipe ACL failed", code);
            return false;
        }
        if (!InitializeSecurityDescriptor(&descriptor, SECURITY_DESCRIPTOR_REVISION) ||
            !SetSecurityDescriptorDacl(&descriptor, TRUE, acl, FALSE)) {
            const DWORD code = GetLastError();
            LocalFree(acl);
            acl = nullptr;
            SetErr(err, "build pipe security descriptor failed", code);
            return false;
        }
        attributes.nLength = sizeof(attributes);
        attributes.lpSecurityDescriptor = &descriptor;
        attributes.bInheritHandle = FALSE;
        return true;
    }
};

void PutU32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
    p[2] = static_cast<uint8_t>(v >> 16);
    p[3] = static_cast<uint8_t>(v >> 24);
}

uint32_t GetU32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

using Clock = std::chrono::steady_clock;

struct Deadline {
    bool enabled = false;
    Clock::time_point at{};

    static Deadline After(uint32_t ms) {
        Deadline d;
        if (ms) {
            d.enabled = true;
            d.at = Clock::now() + std::chrono::milliseconds(ms);
        }
        return d;
    }

    // 剩余毫秒；已过期返回 0，不限时返回 INFINITE
    DWORD Left() const {
        if (!enabled) return INFINITE;
        const auto left =
            std::chrono::duration_cast<std::chrono::milliseconds>(at - Clock::now()).count();
        return left <= 0 ? 0 : static_cast<DWORD>(left);
    }
};

// 带超时的一次读；*timedOut 区分"超时"和"出错/对端关闭"
bool ReadSome(HANDLE h, HANDLE event, std::mutex& stateMu, const bool& closing, void* buf,
              DWORD cap, DWORD* got, const Deadline& dl, bool* timedOut, std::string* err) {
    *got = 0;
    if (timedOut) *timedOut = false;

    OVERLAPPED ov{};
    ov.hEvent = event;
    BOOL ok = FALSE;
    {
        // Close() takes the same lock before cancelling. Holding it through the
        // overlapped call prevents a cancel-before-ReadFile race.
        std::lock_guard<std::mutex> lk(stateMu);
        if (closing) {
            SetErr(err, "connection is not open");
            return false;
        }
        ResetEvent(event);
        ok = ReadFile(h, buf, cap, got, &ov);
    }
    if (!ok) {
        const DWORD first = GetLastError();
        if (first != ERROR_IO_PENDING) {
            if (IsClosedError(first)) {
                SetErr(err, "peer closed", first);
            } else {
                SetErr(err, "ReadFile failed", first);
            }
            return false;
        }
        for (;;) {
            const DWORD slice = dl.enabled ? (dl.Left() < kWaitSliceMs ? dl.Left() : kWaitSliceMs)
                                           : kWaitSliceMs;
            if (dl.enabled && slice == 0) {
                // 取消与数据到达可能同时发生；读完重叠结果，已收到的数据必须保留，不能当作超时丢弃。
                CancelIoEx(h, &ov);
                DWORD n = 0;
                if (GetOverlappedResult(h, &ov, &n, TRUE)) {
                    if (n > 0) {
                        *got = n;
                        return true;
                    }
                    SetErr(err, "peer closed");
                    return false;
                }
                const DWORD code = GetLastError();
                if (code == ERROR_OPERATION_ABORTED) {
                    if (timedOut) *timedOut = true;
                    SetErr(err, "timeout");
                    return false;
                }
                if (IsClosedError(code)) {
                    SetErr(err, "peer closed", code);
                } else {
                    SetErr(err, "GetOverlappedResult failed", code);
                }
                return false;
            }
            const DWORD w = WaitForSingleObject(event, slice);
            if (w == WAIT_OBJECT_0) break;
            if (w != WAIT_TIMEOUT) {
                CancelIoEx(h, &ov);
                DWORD drained = 0;
                GetOverlappedResult(h, &ov, &drained, TRUE);
                SetErr(err, "WaitForSingleObject failed", GetLastError());
                return false;
            }
        }
        DWORD n = 0;
        if (!GetOverlappedResult(h, &ov, &n, FALSE)) {
            const DWORD code = GetLastError();
            if (IsClosedError(code)) {
                SetErr(err, "peer closed", code);
            } else {
                SetErr(err, "GetOverlappedResult failed", code);
            }
            return false;
        }
        *got = n;
    }

    if (*got == 0) {
        SetErr(err, "peer closed");
        return false;
    }
    return true;
}

} // namespace

// 服务端要把 accept 到的裸句柄包成 Connection，而 impl_ 是私有的。
struct ServerAccess;

// ---------------- Connection ----------------

struct Connection::Impl {
    HANDLE pipe = INVALID_HANDLE_VALUE;
    HANDLE event = nullptr;    // 读用的 OVERLAPPED 事件
    HANDLE wevent = nullptr;   // 写用的 OVERLAPPED 事件
    uint32_t peerPid = 0;
    std::wstring peerSid;
    uint32_t peerSessionId = 0;
    std::mutex stateMu;
    std::condition_variable stateCv;
    bool closing = false;
    size_t activeIo = 0;
    // Interrupt() 每调一次加一；阻塞中的写靠它发现"刚才那一刀正好砍在发起写之前"
    std::atomic<uint32_t> cancelEpoch{0};

    std::mutex writeMu;
    std::mutex readMu;
    std::vector<uint8_t> rx;   // 已读但还组成不了一条消息的字节

    ~Impl() { Close(); }

    bool BeginIo(HANDLE* outPipe) {
        std::lock_guard<std::mutex> lk(stateMu);
        if (closing || pipe == INVALID_HANDLE_VALUE) return false;
        ++activeIo;
        *outPipe = pipe;
        return true;
    }

    void EndIo() {
        std::lock_guard<std::mutex> lk(stateMu);
        if (activeIo > 0) --activeIo;
        if (activeIo == 0) stateCv.notify_all();
    }

    void Close() {
        std::unique_lock<std::mutex> lk(stateMu);
        closing = true;
        if (pipe != INVALID_HANDLE_VALUE) CancelIoEx(pipe, nullptr);
        // BeginIo() 与 closing 共用 stateMu，因而不会出现"取消先发生，
        // 新的 ReadFile/WriteFile 后开始"的窗口。
        stateCv.wait(lk, [&] { return activeIo == 0; });
        if (pipe != INVALID_HANDLE_VALUE) {
            ::CloseHandle(pipe);
            pipe = INVALID_HANDLE_VALUE;
        }
        if (event) {
            ::CloseHandle(event);
            event = nullptr;
        }
        if (wevent) {
            ::CloseHandle(wevent);
            wevent = nullptr;
        }
        rx.clear();
    }

    struct IoGuard {
        Impl* owner = nullptr;
        bool closeOnExit = false;
        ~IoGuard() {
            if (!owner) return;
            owner->EndIo();
            if (closeOnExit) owner->Close();
        }
    };
};

struct ServerAccess {
    static Connection Wrap(HANDLE pipe, uint32_t pid, const std::wstring& sid, uint32_t sessionId,
                           std::string* err) {
        Connection conn;
        conn.impl_.reset(new Connection::Impl());
        conn.impl_->pipe = pipe;
        conn.impl_->event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        conn.impl_->wevent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!conn.impl_->event || !conn.impl_->wevent) {
            SetErr(err, "CreateEvent failed", GetLastError());
            conn.impl_.reset();   // Close() 会关掉管道和已经建好的那个事件
            return Connection();
        }
        conn.impl_->peerPid = pid;
        conn.impl_->peerSid = sid;
        conn.impl_->peerSessionId = sessionId;
        return conn;
    }
};

Connection::Connection() noexcept = default;
Connection::~Connection() = default;

Connection::Connection(Connection&& other) noexcept : impl_(std::move(other.impl_)) {}

Connection& Connection::operator=(Connection&& other) noexcept {
    if (this != &other) impl_ = std::move(other.impl_);
    return *this;
}

bool Connection::Valid() const {
    if (!impl_) return false;
    std::lock_guard<std::mutex> lk(impl_->stateMu);
    return !impl_->closing && impl_->pipe != INVALID_HANDLE_VALUE;
}

void Connection::Close() {
    if (impl_) impl_->Close();
}

void Connection::Interrupt() {
    if (!impl_) return;
    impl_->cancelEpoch.fetch_add(1);
    std::lock_guard<std::mutex> lk(impl_->stateMu);
    if (!impl_->closing && impl_->pipe != INVALID_HANDLE_VALUE)
        CancelIoEx(impl_->pipe, nullptr);
}

namespace {

// 带取消感知的写：Overlapped + 分片等待，既能被 Interrupt() 从外面叫醒（服务端踢人/停机时
// 写线程可能正卡在满管道的写里），也补上了"取消恰好发生在发起写之前"的窗口。
bool WriteChunk(HANDLE pipe, HANDLE ev, const std::atomic<uint32_t>& epoch, std::mutex& stateMu,
                const bool& closing, const uint8_t* data, size_t size, std::string* err) {
    size_t sent = 0;
    while (sent < size) {
        const uint32_t myEpoch = epoch.load();
        const DWORD want = static_cast<DWORD>(size - sent);
        OVERLAPPED ov{};
        ov.hEvent = ev;
        DWORD wrote = 0;
        BOOL ok = FALSE;
        {
            // See the matching comment in ReadSome().
            std::lock_guard<std::mutex> lk(stateMu);
            if (closing) {
                SetErr(err, "connection is not open");
                return false;
            }
            ResetEvent(ev);
            ok = WriteFile(pipe, data + sent, want, &wrote, &ov);
        }
        if (!ok) {
            const DWORD code = GetLastError();
            if (code != ERROR_IO_PENDING) {
                if (IsClosedError(code)) {
                    SetErr(err, "peer closed", code);
                } else {
                    SetErr(err, "WriteFile failed", code);
                }
                return false;
            }
            for (;;) {
                const DWORD w = WaitForSingleObject(ev, kWaitSliceMs);
                if (w == WAIT_OBJECT_0) break;
                if (w != WAIT_TIMEOUT) {
                    CancelIoEx(pipe, &ov);
                    DWORD drained = 0;
                    GetOverlappedResult(pipe, &ov, &drained, TRUE);
                    SetErr(err, "WaitForSingleObject failed", GetLastError());
                    return false;
                }
                if (epoch.load() != myEpoch) {
                    CancelIoEx(pipe, &ov);
                    DWORD drained = 0;
                    GetOverlappedResult(pipe, &ov, &drained, TRUE);
                    SetErr(err, "connection interrupted");
                    return false;
                }
            }
            if (!GetOverlappedResult(pipe, &ov, &wrote, FALSE)) {
                const DWORD code = GetLastError();
                if (IsClosedError(code)) {
                    SetErr(err, "peer closed", code);
                } else {
                    SetErr(err, "WriteFile failed", code);
                }
                return false;
            }
        }
        if (wrote == 0) {
            SetErr(err, "peer closed");
            return false;
        }
        sent += wrote;
    }
    return true;
}

} // namespace

bool Connection::Send(const Message& message, std::string* err) {
    if (!impl_) {
        SetErr(err, "connection is not open");
        return false;
    }
    if (message.data.size() > kMaxMessageSize) {
        SetErr(err, "message too large");
        return false;
    }

    uint8_t header[kHeaderSize];
    PutU32(header, static_cast<uint32_t>(message.data.size()));
    PutU32(header + 4, message.type);

    std::lock_guard<std::mutex> lk(impl_->writeMu);
    HANDLE pipe = INVALID_HANDLE_VALUE;
    if (!impl_->BeginIo(&pipe)) {
        SetErr(err, "connection is not open");
        return false;
    }
    bool ok = false;
    {
        Impl::IoGuard io{impl_.get()};
        ok = WriteChunk(pipe, impl_->wevent, impl_->cancelEpoch, impl_->stateMu, impl_->closing,
                        header, kHeaderSize, err);
        if (ok && !message.data.empty()) {
            ok = WriteChunk(pipe, impl_->wevent, impl_->cancelEpoch, impl_->stateMu,
                            impl_->closing, message.data.data(), message.data.size(), err);
        }
    }
    if (!ok) impl_->Close();
    return ok;
}

bool Connection::Recv(Message& out, uint32_t timeoutMs, std::string* err) {
    if (!impl_) {
        SetErr(err, "connection is not open");
        return false;
    }
    const Deadline dl = Deadline::After(timeoutMs);

    std::lock_guard<std::mutex> lk(impl_->readMu);
    HANDLE pipe = INVALID_HANDLE_VALUE;
    if (!impl_->BeginIo(&pipe)) {
        SetErr(err, "connection is not open");
        return false;
    }
    Impl::IoGuard io{impl_.get()};
    out = Message{};

    for (;;) {
        if (impl_->rx.size() >= kHeaderSize) {
            const uint32_t len = GetU32(impl_->rx.data());
            const uint32_t type = GetU32(impl_->rx.data() + 4);
            if (len > kMaxMessageSize) {
                SetErr(err, "message too large");
                io.closeOnExit = true;
                return false;
            }
            if (impl_->rx.size() >= kHeaderSize + len) {
                out.type = type;
                out.data.assign(impl_->rx.begin() + kHeaderSize,
                                impl_->rx.begin() + kHeaderSize + len);
                impl_->rx.erase(impl_->rx.begin(), impl_->rx.begin() + kHeaderSize + len);
                return true;
            }
        }

        // 还差多少：header 没好先读 header，好了就精确读剩下的 payload
        size_t want = kBufferSize;
        if (impl_->rx.size() < kHeaderSize) {
            want = kHeaderSize - impl_->rx.size();
        } else {
            const size_t total = kHeaderSize + GetU32(impl_->rx.data());
            const size_t missing = total - impl_->rx.size();
            if (missing < want) want = missing;
        }
        if (want == 0) want = 1;

        const size_t old = impl_->rx.size();
        impl_->rx.resize(old + want);
        DWORD got = 0;
        bool timedOut = false;
        const bool ok = ReadSome(pipe, impl_->event, impl_->stateMu, impl_->closing,
                                 impl_->rx.data() + old, static_cast<DWORD>(want), &got, dl,
                                 &timedOut, err);
        impl_->rx.resize(old + (ok ? got : 0));
        if (!ok) {
            // 超时：保留已读的半条消息，连接仍然可用
            return false;
        }
    }
}

uint32_t Connection::PeerProcessId() const { return impl_ ? impl_->peerPid : 0; }
std::wstring Connection::PeerUserSid() const { return impl_ ? impl_->peerSid : std::wstring(); }
uint32_t Connection::PeerSessionId() const { return impl_ ? impl_->peerSessionId : 0; }

// ---------------- Server ----------------

struct Server::Impl {
    struct ClientEntry {
        uint32_t id = 0;
        uint32_t pid = 0;
        std::wstring userSid;
        uint32_t sessionId = 0;
        Connection conn;
        std::thread th;   // 读线程
        std::thread wx;   // 写线程（BroadcastAsync 的队列由它发）
        std::atomic<bool> done{false};
        std::atomic<bool> killed{false};   // Disconnect / 写失败打的标记：读线程退出

        // 异步发送队列
        std::mutex qMu;
        std::condition_variable qCv;
        std::deque<std::shared_ptr<const Message>> q;
        bool qStop = false;
        size_t maxQueued = 0;
    };

    std::wstring path;
    ServerOptions options;
    PipeSecurity security;
    HANDLE pendingInstance = INVALID_HANDLE_VALUE;
    bool firstInstance = true;
    std::atomic<bool> running{false};
    std::atomic<bool> stop{false};
    std::thread acceptThread;

    mutable std::mutex mu;   // 保护 clients / nextId
    std::vector<std::shared_ptr<ClientEntry>> clients;
    std::condition_variable clientCv;
    uint32_t nextId = 1;

    // 收件箱：(客户端信息, 消息)
    std::mutex inMu;
    std::condition_variable inCv;
    std::deque<std::pair<ClientInfo, Message>> inbound;
    size_t inboundBytes = 0;

    ~Impl() { Stop(); }

    // 停掉一个连接的读/写线程并关句柄。调用方必须持有 mu。
    // 句柄必须在两个线程都 join 之后才关，不能和还在进行的 ReadFile/WriteFile 抢。
    static void RequestStop(ClientEntry& c) {
        c.killed = true;
        {
            std::lock_guard<std::mutex> lk(c.qMu);
            c.qStop = true;
        }
        c.qCv.notify_all();
        c.conn.Interrupt();
    }

    static void StopEntry(ClientEntry& c) {
        RequestStop(c);
        if (c.th.joinable()) c.th.join();
        if (c.wx.joinable()) c.wx.join();
        c.conn.Close();
    }

    // 调用方必须持有 mu：回收已结束的连接（读线程退出 = 这个连接结束了）
    void ReapLocked() {
        for (auto it = clients.begin(); it != clients.end();) {
            auto& c = *it;
            if (c->done.load()) {
                StopEntry(*c);
                it = clients.erase(it);
            } else {
                ++it;
            }
        }
    }

    void Stop() {
        stop = true;
        {
            std::lock_guard<std::mutex> lk(mu);
            for (auto& c : clients) {
                RequestStop(*c);
            }
        }
        clientCv.notify_all();
        inCv.notify_all();

        if (acceptThread.joinable()) acceptThread.join();

        std::vector<std::shared_ptr<ClientEntry>> left;
        {
            std::lock_guard<std::mutex> lk(mu);
            left.swap(clients);
        }
        for (auto& c : left) {
            RequestStop(*c);
            if (c->th.joinable()) c->th.join();
            if (c->wx.joinable()) c->wx.join();
            c->conn.Close();
        }
        {
            std::lock_guard<std::mutex> lk(inMu);
            inbound.clear();
            inboundBytes = 0;
        }
        running = false;
    }

    // 一条客户端连接一条读线程：把成帧后的消息丢进收件箱，断了就标记 done。
    // 句柄的关闭交给 StopEntry（在调用方线程上、两个线程都退出之后）。
    static void ReaderLoop(Impl* self, std::shared_ptr<ClientEntry> entry) {
        while (!self->stop.load() && !entry->killed.load()) {
            Message msg;
            std::string err;
            if (entry->conn.Recv(msg, 200, &err)) {
                bool overflow = false;
                {
                    std::lock_guard<std::mutex> lk(self->inMu);
                    const bool tooMany = self->options.maxQueuedInbound != 0 &&
                                         self->inbound.size() >= self->options.maxQueuedInbound;
                    const bool tooManyBytes =
                        self->options.maxQueuedInboundBytes != 0 &&
                        (self->inboundBytes >= self->options.maxQueuedInboundBytes ||
                         msg.data.size() > self->options.maxQueuedInboundBytes - self->inboundBytes);
                    if (tooMany || tooManyBytes) {
                        overflow = true;
                    } else {
                        ClientInfo info;
                        info.id = entry->id;
                        info.pid = entry->pid;
                        info.userSid = entry->userSid;
                        info.sessionId = entry->sessionId;
                        self->inboundBytes += msg.data.size();
                        self->inbound.emplace_back(std::move(info), std::move(msg));
                    }
                }
                if (overflow) {
                    // 收件箱达到上限时断开生产者，保留已入队消息供应用层处理，
                    // 避免静默丢消息或让后台线程无限占用内存。
                    RequestStop(*entry);
                    break;
                }
                self->inCv.notify_all();
            } else if (err != "timeout") {
                break;   // 对端关闭 / 被 Interrupt
            }
        }
        entry->done = true;
        self->clientCv.notify_all();
        self->inCv.notify_all();
    }

    // 写线程：只服务 BroadcastAsync 排进来的消息。写失败说明对端断了，叫醒读线程收尾。
    static void WriterLoop(Impl* self, std::shared_ptr<ClientEntry> entry) {
        for (;;) {
            std::shared_ptr<const Message> msg;
            {
                std::unique_lock<std::mutex> lk(entry->qMu);
                entry->qCv.wait(lk, [&] {
                    return !entry->q.empty() || entry->qStop || self->stop.load() ||
                           entry->killed.load();
                });
                if (entry->q.empty()) break;
                if (entry->qStop || self->stop.load() || entry->killed.load()) break;
                msg = entry->q.front();
                entry->q.pop_front();
            }
            std::string err;
            if (!entry->conn.Send(*msg, &err)) {
                entry->killed = true;
                entry->conn.Interrupt();
                self->clientCv.notify_all();
                break;
            }
        }
    }

    HANDLE CreateInstance(bool first) const {
        DWORD flags = PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED;
        if (first) flags |= FILE_FLAG_FIRST_PIPE_INSTANCE;
        return CreateNamedPipeW(path.c_str(), flags, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
                                PIPE_UNLIMITED_INSTANCES, kBufferSize, kBufferSize, 0,
                                const_cast<SECURITY_ATTRIBUTES*>(&security.attributes));
    }

    void AcceptFailed() {
        if (stop.exchange(true)) return;
        running = false;
        {
            std::lock_guard<std::mutex> lk(mu);
            for (auto& c : clients) RequestStop(*c);
        }
        clientCv.notify_all();
        inCv.notify_all();
    }

    void AcceptLoop() {
        while (!stop.load()) {
            HANDLE inst = pendingInstance;
            pendingInstance = INVALID_HANDLE_VALUE;
            if (inst == INVALID_HANDLE_VALUE) {
                inst = CreateInstance(firstInstance);
                if (inst == INVALID_HANDLE_VALUE) break;
            }
            firstInstance = false;

            HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (!ev) {
                ::CloseHandle(inst);
                break;
            }
            OVERLAPPED ov{};
            ov.hEvent = ev;

            bool connected = false;
            const BOOL ok = ConnectNamedPipe(inst, &ov);
            if (ok) {
                connected = true;
            } else {
                const DWORD code = GetLastError();
                if (code == ERROR_PIPE_CONNECTED) {
                    connected = true;
                } else if (code != ERROR_IO_PENDING) {
                    ::CloseHandle(ev);
                    ::CloseHandle(inst);
                    break;
                }
            }

            while (!connected && !stop.load()) {
                const DWORD w = WaitForSingleObject(ev, kWaitSliceMs);
                if (w == WAIT_TIMEOUT) continue;
                if (w != WAIT_OBJECT_0) {
                    CancelIoEx(inst, &ov);
                    connected = false;
                    break;
                }
                DWORD dummy = 0;
                if (GetOverlappedResult(inst, &ov, &dummy, FALSE)) {
                    connected = true;
                } else {
                    break;
                }
            }
            ::CloseHandle(ev);

            if (!connected) {
                CancelIoEx(inst, nullptr);
                ::CloseHandle(inst);
                break;
            }
            if (stop.load()) {
                DisconnectNamedPipe(inst);
                ::CloseHandle(inst);
                break;
            }

            DWORD pid = 0;
            GetNamedPipeClientProcessId(inst, &pid);
            bool reject = false;
            {
                std::lock_guard<std::mutex> lk(mu);
                ReapLocked();
                reject = options.maxClients != 0 && clients.size() >= options.maxClients;
            }
            if (reject) {
                DisconnectNamedPipe(inst);
                ::CloseHandle(inst);
                continue;
            }

            std::wstring userSid;
            uint32_t sessionId = 0;
            if (!QueryNamedPipeClientIdentity(inst, &userSid, &sessionId))
                QueryProcessIdentity(pid, &userSid, &sessionId);
            Connection conn = ServerAccess::Wrap(inst, pid, userSid, sessionId, nullptr);
            if (!conn.Valid()) break;

            auto entry = std::make_shared<ClientEntry>();
            entry->pid = pid;
            entry->userSid = userSid;
            entry->sessionId = sessionId;
            entry->maxQueued = options.maxQueuedPerClient;
            entry->conn = std::move(conn);
            bool threadStartFailed = false;
            {
                std::lock_guard<std::mutex> lk(mu);
                if (nextId == 0) {
                    // 连接号不复用；耗尽 uint32_t 后拒绝新连接，不能回到 0。
                    entry->conn.Close();
                    continue;
                }
                entry->id = nextId++;
                clients.push_back(entry);
                // Stop() 需要在同一把锁下看到 joinable 的线程，避免它在
                // clients 交换后才被创建，造成句柄关闭与线程启动竞态。
                try {
                    entry->th = std::thread(ReaderLoop, this, entry);
                    entry->wx = std::thread(WriterLoop, this, entry);
                } catch (...) {
                    RequestStop(*entry);
                    if (entry->th.joinable()) entry->th.join();
                    if (entry->wx.joinable()) entry->wx.join();
                    clients.pop_back();
                    entry->conn.Close();
                    threadStartFailed = true;
                }
            }
            if (threadStartFailed) {
                AcceptFailed();
                break;
            }
            clientCv.notify_all();
        }
        if (!stop.load()) AcceptFailed();
    }
};

Server::Server() noexcept : impl_(new Impl()) {}
Server::~Server() { Stop(); }

bool Server::Start(const std::wstring& name, std::string* err) {
    return Start(name, ServerOptions{}, err);
}

bool Server::Start(const std::wstring& name, const ServerOptions& options, std::string* err) {
    Stop();
    if (name.empty()) {
        SetErr(err, "pipe name is empty");
        return false;
    }

    impl_->path = MakePath(name);
    impl_->options = options;
    if (!impl_->security.Build(options.access, err)) return false;
    impl_->stop = false;
    impl_->firstInstance = true;
    impl_->nextId = 1;

    // 先建第一个实例：名字被别人占了要在这里就报出来，而不是悄悄跑起来
    HANDLE first = impl_->CreateInstance(true);
    if (first == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        SetErr(err, code == ERROR_ACCESS_DENIED ? "pipe name is already in use"
                                                : "CreateNamedPipe failed",
               code);
        return false;
    }
    impl_->pendingInstance = first;
    impl_->running = true;
    Impl* self = impl_.get();
    impl_->acceptThread = std::thread([self] { self->AcceptLoop(); });
    return true;
}

void Server::Stop() {
    if (!impl_) return;
    impl_->Stop();
}

bool Server::Running() const { return impl_ && impl_->running.load(); }

std::wstring Server::PipePath() const { return impl_ ? impl_->path : std::wstring(); }

size_t Server::ClientCount() const {
    if (!impl_) return 0;
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->ReapLocked();
    return impl_->clients.size();
}

std::vector<uint32_t> Server::Clients() const {
    std::vector<uint32_t> out;
    if (!impl_) return out;
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->ReapLocked();
    out.reserve(impl_->clients.size());
    for (const auto& c : impl_->clients) out.push_back(c->id);
    return out;
}

bool Server::ClientInfoOf(uint32_t id, ClientInfo* out) const {
    if (!impl_) return false;
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->ReapLocked();
    for (const auto& c : impl_->clients) {
        if (c->id == id) {
            if (out) {
                out->id = c->id;
                out->pid = c->pid;
                out->userSid = c->userSid;
                out->sessionId = c->sessionId;
            }
            return true;
        }
    }
    return false;
}

bool Server::WaitClients(size_t count, uint32_t timeoutMs, std::string* err) {
    if (!impl_ || !impl_->running) {
        SetErr(err, "server is not running");
        return false;
    }
    const Deadline dl = Deadline::After(timeoutMs);
    std::unique_lock<std::mutex> lk(impl_->mu);
    for (;;) {
        impl_->ReapLocked();
        if (impl_->clients.size() >= count) return true;
        if (impl_->stop.load()) {
            SetErr(err, "stopped");
            return false;
        }
        const DWORD left = dl.Left();
        if (dl.enabled && left == 0) {
            SetErr(err, "timeout");
            return false;
        }
        impl_->clientCv.wait_for(lk,
                                 std::chrono::milliseconds(dl.enabled && left < 50 ? left : 50));
    }
}

bool Server::Recv(Message& out, ClientInfo* from, uint32_t timeoutMs, std::string* err) {
    if (!impl_ || !impl_->running) {
        SetErr(err, "server is not running");
        return false;
    }
    const Deadline dl = Deadline::After(timeoutMs);
    std::unique_lock<std::mutex> lk(impl_->inMu);
    for (;;) {
        if (!impl_->inbound.empty()) {
            auto& front = impl_->inbound.front();
            impl_->inboundBytes -= front.second.data.size();
            out = std::move(front.second);
            if (from) *from = std::move(front.first);
            impl_->inbound.pop_front();
            return true;
        }
        if (impl_->stop.load()) {
            SetErr(err, "stopped");
            return false;
        }
        const DWORD left = dl.Left();
        if (dl.enabled && left == 0) {
            SetErr(err, "timeout");
            return false;
        }
        impl_->inCv.wait_for(lk, std::chrono::milliseconds(dl.enabled && left < 50 ? left : 50));
    }
}

bool Server::Send(uint32_t clientId, const Message& message, std::string* err) {
    if (!impl_ || !impl_->running) {
        SetErr(err, "server is not running");
        return false;
    }
    std::shared_ptr<Impl::ClientEntry> target;
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        impl_->ReapLocked();
        for (const auto& c : impl_->clients) {
            if (c->id == clientId) {
                target = c;
                break;
            }
        }
    }
    if (!target) {
        SetErr(err, "no such client");
        return false;
    }
    return target->conn.Send(message, err);
}

size_t Server::Broadcast(const Message& message, std::string* err) {
    if (!impl_ || !impl_->running) {
        SetErr(err, "server is not running");
        return 0;
    }
    std::vector<std::shared_ptr<Impl::ClientEntry>> snapshot;
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        impl_->ReapLocked();
        snapshot = impl_->clients;
    }
    size_t sent = 0;
    std::string firstErr;
    for (const auto& c : snapshot) {
        std::string e;
        if (c->conn.Send(message, &e)) {
            ++sent;
        } else if (firstErr.empty()) {
            firstErr = e;
        }
    }
    if (err) *err = firstErr;
    return sent;
}

void Server::Disconnect(uint32_t clientId) {
    if (!impl_) return;
    std::lock_guard<std::mutex> lk(impl_->mu);
    for (const auto& c : impl_->clients) {
        if (c->id != clientId) continue;
        // 标记 + 叫醒阻塞读/写：光 CancelIoEx 有竞态（取消恰好落在两次 I/O 之间就丢了），
        // 读线程会一直轮询下去，连接也永远不关
        Impl::RequestStop(*c);
        if (c->th.joinable()) c->th.join();
        if (c->wx.joinable()) c->wx.join();
        c->conn.Close();
        c->done = true;
        break;
    }
    impl_->clientCv.notify_all();
}

size_t Server::BroadcastAsync(const Message& message) {
    if (!impl_ || !impl_->running || message.data.size() > kMaxMessageSize) return 0;
    auto shared = std::make_shared<const Message>(message);
    std::vector<std::shared_ptr<Impl::ClientEntry>> snapshot;
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        impl_->ReapLocked();
        snapshot = impl_->clients;
    }
    size_t queued = 0;
    for (const auto& c : snapshot) {
        if (c->killed.load()) continue;
        bool pushed = false;
        {
            std::lock_guard<std::mutex> lk(c->qMu);
            if (!c->qStop && c->q.size() < c->maxQueued) {
                c->q.push_back(shared);
                pushed = true;
            }
        }
        if (pushed) {
            c->qCv.notify_one();
            ++queued;
        }
    }
    return queued;
}

// ---------------- 客户端 ----------------

bool Connect(const std::wstring& name, Connection& out, uint32_t timeoutMs, std::string* err) {
    if (name.empty()) {
        SetErr(err, "pipe name is empty");
        return false;
    }
    const std::wstring path = MakePath(name);
    const Deadline dl = Deadline::After(timeoutMs);

    for (;;) {
        HANDLE h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                               FILE_FLAG_OVERLAPPED, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            DWORD pid = 0;
            GetNamedPipeServerProcessId(h, &pid);
            std::wstring sid;
            uint32_t sessionId = 0;
            QueryProcessIdentity(pid, &sid, &sessionId);
            out = ServerAccess::Wrap(h, pid, sid, sessionId, err);
            return out.Valid();
        }

        const DWORD code = GetLastError();
        if (code != ERROR_PIPE_BUSY && code != ERROR_FILE_NOT_FOUND) {
            SetErr(err, code == ERROR_ACCESS_DENIED ? "access denied" : "CreateFile(pipe) failed",
                   code);
            return false;
        }
        const DWORD left = dl.Left();
        if (dl.enabled && left == 0) {
            SetErr(err, code == ERROR_PIPE_BUSY ? "server is busy" : "server is not listening", code);
            return false;
        }
        DWORD wait = dl.enabled ? (left < kWaitSliceMs ? left : kWaitSliceMs) : kWaitSliceMs;
        if (wait == 0) wait = 1;
        WaitNamedPipeW(path.c_str(), wait);
    }
}

} // namespace xgipc
