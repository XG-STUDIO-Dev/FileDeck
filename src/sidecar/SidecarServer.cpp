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

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <sddl.h>

#include <libssh2.h>
#include <libssh2_sftp.h>

#include "sidecar/SidecarGitHub.h"
#include "sidecar/SidecarJson.h"
#include "sidecar/SidecarProtocol.h"
#include "sidecar/SidecarServer.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace filedeck::sidecar {

namespace {

constexpr uint32_t ReadLe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

constexpr void WriteLe32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
}

bool WaitIo(HANDLE handle, OVERLAPPED& ov, DWORD& transferred) {
    WaitForSingleObject(ov.hEvent, INFINITE);
    return GetOverlappedResult(handle, &ov, &transferred, FALSE) != FALSE;
}

bool WriteAll(HANDLE handle, const void* data, size_t size) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    while (size > 0) {
        OVERLAPPED ov{};
        ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!ov.hEvent) return false;
        DWORD written = 0;
        const DWORD want = static_cast<DWORD>(std::min<size_t>(size, 1u << 20));
        BOOL ok = WriteFile(handle, bytes, want, &written, &ov);
        if (!ok) {
            const DWORD code = GetLastError();
            if (code != ERROR_IO_PENDING) {
                CloseHandle(ov.hEvent);
                return false;
            }
            ok = WaitIo(handle, ov, written);
        }
        CloseHandle(ov.hEvent);
        if (!ok || written == 0) return false;
        bytes += written;
        size -= written;
    }
    return true;
}

bool ReadAll(HANDLE handle, void* data, size_t size) {
    auto* bytes = static_cast<uint8_t*>(data);
    while (size > 0) {
        OVERLAPPED ov{};
        ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!ov.hEvent) return false;
        DWORD read = 0;
        const DWORD want = static_cast<DWORD>(std::min<size_t>(size, 1u << 20));
        BOOL ok = ReadFile(handle, bytes, want, &read, &ov);
        if (!ok) {
            const DWORD code = GetLastError();
            if (code != ERROR_IO_PENDING) {
                CloseHandle(ov.hEvent);
                return false;
            }
            ok = WaitIo(handle, ov, read);
        }
        CloseHandle(ov.hEvent);
        if (!ok || read == 0) return false;
        bytes += read;
        size -= read;
    }
    return true;
}

struct Frame {
    uint32_t type = 0;
    uint32_t req = 0;
    std::string payload;
};

bool WriteFrame(HANDLE handle, uint32_t type, uint32_t req, std::string_view payload) {
    if (payload.size() > kMaxFrameSize) return false;
    uint8_t header[12];
    WriteLe32(header, static_cast<uint32_t>(payload.size()));
    WriteLe32(header + 4, type);
    WriteLe32(header + 8, req);
    return WriteAll(handle, header, sizeof(header)) &&
           (payload.empty() || WriteAll(handle, payload.data(), payload.size()));
}

bool ReadFrame(HANDLE handle, Frame& frame) {
    uint8_t header[12];
    if (!ReadAll(handle, header, sizeof(header))) return false;
    const uint32_t size = ReadLe32(header);
    if (size > kMaxFrameSize) return false;
    frame.type = ReadLe32(header + 4);
    frame.req = ReadLe32(header + 8);
    frame.payload.resize(size);
    if (size > 0 && !ReadAll(handle, frame.payload.data(), size)) return false;
    return true;
}

std::string ErrorPayload(std::string_view code, std::string_view message) {
    return "{\"code\":" + JsonQuote(code) + ",\"message\":" + JsonQuote(message) + "}";
}

void LogToFile(const std::string& path, const std::string& text) {
    if (path.empty()) return;
    const std::wstring wide = WideFromUtf8(path);
    HANDLE file = CreateFileW(wide.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    const std::string line = text + "\r\n";
    WriteAll(file, line.data(), line.size());
    CloseHandle(file);
}

struct OutQueue {
    HANDLE pipe = nullptr;
    std::mutex mu;
    std::condition_variable cv;
    std::deque<std::string> frames;
    bool stopped = false;

    explicit OutQueue(HANDLE h) : pipe(h) {}

    bool Enqueue(uint32_t type, uint32_t req, std::string_view payload) {
        if (payload.size() > kMaxFrameSize) return false;
        std::string raw;
        raw.resize(12 + payload.size());
        WriteLe32(reinterpret_cast<uint8_t*>(raw.data()), static_cast<uint32_t>(payload.size()));
        WriteLe32(reinterpret_cast<uint8_t*>(raw.data()) + 4, type);
        WriteLe32(reinterpret_cast<uint8_t*>(raw.data()) + 8, req);
        if (!payload.empty()) std::memcpy(raw.data() + 12, payload.data(), payload.size());
        std::unique_lock lock(mu);
        cv.wait(lock, [&] { return stopped || frames.size() < 512; });
        if (stopped) return false;
        frames.push_back(std::move(raw));
        lock.unlock();
        cv.notify_all();
        return true;
    }

    void WriterLoop() {
        while (true) {
            std::string raw;
            {
                std::unique_lock lock(mu);
                cv.wait(lock, [&] { return stopped || !frames.empty(); });
                if (stopped && frames.empty()) return;
                raw = std::move(frames.front());
                frames.pop_front();
                lock.unlock();
                cv.notify_all();
            }
            if (!WriteAll(pipe, raw.data(), raw.size())) {
                std::lock_guard lock(mu);
                stopped = true;
                frames.clear();
                cv.notify_all();
                return;
            }
        }
    }

    void Stop() {
        std::lock_guard lock(mu);
        stopped = true;
        cv.notify_all();
    }
};

struct RequestState {
    explicit RequestState(uint32_t requestId) : id(requestId) {}
    uint32_t id = 0;
    std::mutex mu;
    bool finished = false;
    bool cancelled = false;
    std::shared_ptr<HttpCancel> httpCancel;

    bool IsCancelled() {
        std::lock_guard lock(mu);
        return cancelled;
    }
};

struct Connection {
    uint32_t id = 0;
    std::string host;
    int port = 22;
    std::string user;
    SOCKET socket = INVALID_SOCKET;
    LIBSSH2_SESSION* session = nullptr;
    LIBSSH2_SFTP* sftp = nullptr;
    std::mutex mu;
    bool closed = false;
};

struct ReadStream {
    uint32_t id = 0;
    std::shared_ptr<Connection> conn;
    LIBSSH2_SFTP_HANDLE* handle = nullptr;
    std::mutex mu;
    std::condition_variable cv;
    int credits = static_cast<int>(kInitialCredits);
    bool stopped = false;
};

struct WriteChunk {
    uint8_t flags = 0;
    std::string data;
};

struct WriteStream {
    uint32_t id = 0;
    std::shared_ptr<Connection> conn;
    LIBSSH2_SFTP_HANDLE* handle = nullptr;
    std::mutex mu;
    std::condition_variable cv;
    std::deque<WriteChunk> queue;
    bool stopped = false;
    bool handleClosed = false;
};

class SidecarServer : public std::enable_shared_from_this<SidecarServer> {
public:
    SidecarServer(HANDLE pipe, std::string logPath) : pipe_(pipe), logPath_(std::move(logPath)) {}

    int Serve() {
        Frame hello;
        if (!ReadFrame(pipe_, hello)) return 1;
        if (hello.type != FrameHello || hello.payload.size() != 8) {
            const std::string payload = ErrorPayload("handshake", "hello required");
            WriteFrame(pipe_, FrameError, hello.req, payload);
            Log("handshake: hello required");
            return 0;
        }
        const uint32_t version = ReadLe32(reinterpret_cast<const uint8_t*>(hello.payload.data()));
        if (version != kProtoVersion) {
            const std::string payload = ErrorPayload("version_mismatch", "unsupported protocol version");
            WriteFrame(pipe_, FrameError, hello.req, payload);
            Log("handshake: version mismatch");
            return 0;
        }
        uint8_t welcome[8];
        WriteLe32(welcome, kProtoVersion);
        WriteLe32(welcome + 4, kMaxFrameSize);
        if (!WriteFrame(pipe_, FrameWelcome, 0, std::string_view(reinterpret_cast<const char*>(welcome), sizeof(welcome))))
            return 1;
        out_ = std::make_shared<OutQueue>(pipe_);
        writer_ = std::thread([queue = out_] { queue->WriterLoop(); });
        while (true) {
            Frame frame;
            if (!ReadFrame(pipe_, frame)) break;
            Dispatch(frame);
        }
        out_->Stop();
        if (writer_.joinable()) writer_.join();
        return 0;
    }

private:
    void Log(const std::string& text) { LogToFile(logPath_, text); }

    bool SendFrame(uint32_t type, uint32_t req, std::string_view payload) {
        return out_ && out_->Enqueue(type, req, payload);
    }
    bool SendError(uint32_t req, std::string_view code, std::string_view message) {
        return SendFrame(FrameError, req, ErrorPayload(code, message));
    }

    std::shared_ptr<RequestState> AddRequest(uint32_t req) {
        auto state = std::make_shared<RequestState>(req);
        std::lock_guard lock(mu_);
        requests_[req] = state;
        return state;
    }
    void RemoveRequest(uint32_t req, const std::shared_ptr<RequestState>& state) {
        std::lock_guard lock(mu_);
        const auto it = requests_.find(req);
        if (it != requests_.end() && it->second == state) requests_.erase(it);
    }
    bool SendRequestFrame(const std::shared_ptr<RequestState>& state, uint32_t type, uint32_t req,
                          std::string_view payload, bool final) {
        std::lock_guard lock(state->mu);
        if (state->finished) return false;
        if (final) state->finished = true;
        return SendFrame(type, req, payload);
    }
    void SendRequestError(const std::shared_ptr<RequestState>& state, uint32_t req, std::string_view code,
                          std::string_view message) {
        std::lock_guard lock(state->mu);
        if (state->finished) return;
        state->finished = true;
        SendFrame(FrameError, req, ErrorPayload(code, message));
    }

    void Dispatch(const Frame& frame) {
        switch (frame.type) {
        case FrameConnect: HandleConnect(frame.req, frame.payload); break;
        case FrameList: HandleList(frame.req, frame.payload); break;
        case FrameOpenRead: HandleOpenRead(frame.req, frame.payload); break;
        case FrameReadCredit: HandleReadCredit(frame.req, frame.payload); break;
        case FrameOpenWrite: HandleOpenWrite(frame.req, frame.payload); break;
        case FrameWriteChunk: HandleWriteChunk(frame); break;
        case FrameCloseStream: HandleCloseStream(frame.req); break;
        case FrameCancel: HandleCancel(frame.payload); break;
        case FrameDisconnect: HandleDisconnect(frame.req, frame.payload); break;
        case FrameGitHubList: HandleGitHubList(frame.req, frame.payload); break;
        case FrameGitHubDownload: HandleGitHubDownload(frame.req, frame.payload); break;
        case FrameHello: SendError(frame.req, "handshake", "already initialized"); break;
        default: SendError(frame.req, "unknown_frame", "unknown frame type"); break;
        }
    }

    std::shared_ptr<Connection> GetConnection(uint32_t id) {
        std::lock_guard lock(mu_);
        const auto it = conns_.find(id);
        return it == conns_.end() ? nullptr : it->second;
    }

    static std::string SessionError(LIBSSH2_SESSION* session) {
        if (!session) return "SSH 未连接";
        char* message = nullptr;
        int length = 0;
        const int rc = libssh2_session_last_error(session, &message, &length, 0);
        if (message && length > 0) return std::string(message, static_cast<size_t>(length));
        if (rc == 0) return "SSH 认证或连接失败";
        return "SSH 错误 " + std::to_string(rc);
    }

    static std::string SftpError(LIBSSH2_SESSION* session, LIBSSH2_SFTP* sftp) {
        if (sftp) {
            const unsigned long code = libssh2_sftp_last_error(sftp);
            if (code) return "SFTP 错误 " + std::to_string(code);
        }
        return SessionError(session);
    }

    static bool ReadLocalFile(const std::string& path, std::string& out, std::string& error) {
        const std::wstring wide = WideFromUtf8(path);
        HANDLE file = CreateFileW(wide.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            error = "无法读取私钥文件";
            return false;
        }
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(file, &size) || size.QuadPart < 0 || size.QuadPart > (16 << 20)) {
            CloseHandle(file);
            error = "私钥文件大小无效";
            return false;
        }
        out.resize(static_cast<size_t>(size.QuadPart));
        bool ok = out.empty() || ReadAll(file, out.data(), out.size());
        CloseHandle(file);
        if (!ok) error = "无法读取私钥文件";
        return ok;
    }

    static SOCKET ConnectSocket(const std::string& host, int port, const std::shared_ptr<RequestState>& state,
                                std::string& error) {
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_protocol = IPPROTO_TCP;
        addrinfo* result = nullptr;
        const std::string portText = std::to_string(port);
        if (getaddrinfo(host.c_str(), portText.c_str(), &hints, &result) != 0 || !result) {
            error = "无法解析主机名";
            return INVALID_SOCKET;
        }
        SOCKET chosen = INVALID_SOCKET;
        std::string lastError = "连接失败";
        const ULONGLONG deadline = GetTickCount64() + 15000;
        for (addrinfo* ai = result; ai; ai = ai->ai_next) {
            SOCKET sock = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
            if (sock == INVALID_SOCKET) continue;
            u_long nonblocking = 1;
            ioctlsocket(sock, FIONBIO, &nonblocking);
            const int rc = connect(sock, ai->ai_addr, static_cast<int>(ai->ai_addrlen));
            if (rc == SOCKET_ERROR && WSAGetLastError() != WSAEWOULDBLOCK) {
                lastError = "连接失败：" + std::to_string(WSAGetLastError());
                closesocket(sock);
                continue;
            }
            bool connected = rc == 0;
            while (!connected) {
                if (state->IsCancelled()) {
                    error = "cancelled";
                    closesocket(sock);
                    freeaddrinfo(result);
                    return INVALID_SOCKET;
                }
                const ULONGLONG now = GetTickCount64();
                if (now >= deadline) {
                    lastError = "连接超时";
                    break;
                }
                fd_set writeSet;
                fd_set errorSet;
                FD_ZERO(&writeSet);
                FD_ZERO(&errorSet);
                FD_SET(sock, &writeSet);
                FD_SET(sock, &errorSet);
                timeval tv{};
                tv.tv_sec = 0;
                tv.tv_usec = 100000;
                const int selected = select(0, nullptr, &writeSet, &errorSet, &tv);
                if (selected > 0) {
                    if (FD_ISSET(sock, &writeSet) && !FD_ISSET(sock, &errorSet)) {
                        int soError = 0;
                        int len = sizeof(soError);
                        getsockopt(sock, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&soError), &len);
                        if (soError == 0) connected = true;
                        else lastError = "连接失败：" + std::to_string(soError);
                    } else {
                        int soError = 0;
                        int len = sizeof(soError);
                        getsockopt(sock, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&soError), &len);
                        lastError = "连接失败：" + std::to_string(soError ? soError : WSAGetLastError());
                    }
                    break;
                }
                if (selected < 0) {
                    lastError = "连接失败：" + std::to_string(WSAGetLastError());
                    break;
                }
            }
            if (connected) {
                nonblocking = 0;
                ioctlsocket(sock, FIONBIO, &nonblocking);
                chosen = sock;
                break;
            }
            closesocket(sock);
        }
        freeaddrinfo(result);
        if (chosen == INVALID_SOCKET) error = lastError;
        return chosen;
    }

    void HandleConnect(uint32_t req, const std::string& payload) {
        Json json;
        if (!ParseJson(payload, json) || json.type != Json::Type::Object) {
            SendError(req, "bad_request", "invalid request");
            return;
        }
        const std::string host = json.StringOf("host");
        const std::string user = json.StringOf("user");
        const std::string password = json.StringOf("password");
        const std::string keyPath = json.StringOf("keyPath");
        const std::string passphrase = json.StringOf("passphrase");
        int port = static_cast<int>(json.NumberOf("port", 22));
        if (port <= 0 || port > 65535) port = 22;
        if (host.empty() || user.empty()) {
            SendError(req, "bad_request", "host and user are required");
            return;
        }
        if (password.empty() && keyPath.empty()) {
            SendError(req, "connect_failed", "no authentication method");
            return;
        }
        auto state = AddRequest(req);
        auto self = shared_from_this();
        std::thread([self, state, req, host, port, user, password, keyPath, passphrase] {
            self->RunConnect(state, req, host, port, user, password, keyPath, passphrase);
        }).detach();
    }

    void RunConnect(const std::shared_ptr<RequestState>& state, uint32_t req, std::string host, int port,
                    std::string user, std::string password, std::string keyPath, std::string passphrase) {
        if (state->IsCancelled()) {
            RemoveRequest(req, state);
            return;
        }
        std::string keyData;
        if (!keyPath.empty()) {
            std::string readError;
            if (!ReadLocalFile(keyPath, keyData, readError)) {
                SendRequestError(state, req, "connect_failed", readError);
                RemoveRequest(req, state);
                return;
            }
        }
        std::string error;
        SOCKET sock = ConnectSocket(host, port, state, error);
        if (sock == INVALID_SOCKET) {
            if (state->IsCancelled()) RemoveRequest(req, state);
            else {
                SendRequestError(state, req, "connect_failed", error);
                RemoveRequest(req, state);
            }
            return;
        }
        if (state->IsCancelled()) {
            closesocket(sock);
            RemoveRequest(req, state);
            return;
        }
        LIBSSH2_SESSION* session = libssh2_session_init();
        if (!session) {
            closesocket(sock);
            SendRequestError(state, req, "connect_failed", "无法初始化 SSH 会话");
            RemoveRequest(req, state);
            return;
        }
        libssh2_session_set_blocking(session, 1);
        libssh2_session_set_timeout(session, 20000);
        auto cleanupFail = [&](const std::string& message) {
            libssh2_session_free(session);
            closesocket(sock);
            if (!state->IsCancelled()) SendRequestError(state, req, "connect_failed", message);
            RemoveRequest(req, state);
        };
        if (libssh2_session_handshake(session, static_cast<libssh2_socket_t>(sock)) != 0) {
            cleanupFail(SessionError(session));
            return;
        }
        if (state->IsCancelled()) {
            libssh2_session_free(session);
            closesocket(sock);
            RemoveRequest(req, state);
            return;
        }
        bool authenticated = false;
        std::string authError;
        if (!password.empty()) {
            if (libssh2_userauth_password(session, user.c_str(), password.c_str()) == 0) authenticated = true;
            else authError = SessionError(session);
        }
        if (!authenticated && !keyPath.empty()) {
            if (state->IsCancelled()) {
                libssh2_session_free(session);
                closesocket(sock);
                RemoveRequest(req, state);
                return;
            }
            const char* pass = passphrase.empty() ? nullptr : passphrase.c_str();
            const int authResult = libssh2_userauth_publickey_fromfile(session, user.c_str(), nullptr, keyPath.c_str(), pass);
            if (authResult == 0)
                authenticated = true;
            else if (authError.empty() || !password.empty()) authError = SessionError(session);
        }
        if (!authenticated) {
            cleanupFail(authError.empty() ? "authentication failed" : authError);
            return;
        }
        LIBSSH2_SFTP* sftp = libssh2_sftp_init(session);
        if (!sftp) {
            cleanupFail(SessionError(session));
            return;
        }
        std::string home;
        char homeBuffer[4096]{};
        const int homeLength = libssh2_sftp_realpath(sftp, ".", homeBuffer, sizeof(homeBuffer) - 1);
        if (homeLength > 0) home.assign(homeBuffer, static_cast<size_t>(std::min<int>(homeLength, sizeof(homeBuffer) - 1)));
        if (state->IsCancelled()) {
            libssh2_sftp_shutdown(sftp);
            libssh2_session_free(session);
            closesocket(sock);
            RemoveRequest(req, state);
            return;
        }
        auto conn = std::make_shared<Connection>();
        conn->id = ++nextConn_;
        conn->host = std::move(host);
        conn->port = port;
        conn->user = std::move(user);
        conn->socket = sock;
        conn->session = session;
        conn->sftp = sftp;
        {
            std::lock_guard lock(mu_);
            conns_[conn->id] = conn;
        }
        const std::string reply = "{\"connId\":" + JsonUInt(conn->id) + ",\"home\":" + JsonQuote(home) + "}";
        SendRequestFrame(state, FrameConnected, req, reply, true);
        RemoveRequest(req, state);
    }

    void HandleList(uint32_t req, const std::string& payload) {
        Json json;
        if (!ParseJson(payload, json) || json.type != Json::Type::Object) {
            SendError(req, "bad_request", "invalid request");
            return;
        }
        const uint32_t connId = static_cast<uint32_t>(json.NumberOf("connId", 0));
        std::string path = json.StringOf("path");
        if (path.empty()) path = ".";
        auto state = AddRequest(req);
        auto self = shared_from_this();
        std::thread([self, state, req, connId, path] { self->RunList(state, req, connId, path); }).detach();
    }

    void RunList(const std::shared_ptr<RequestState>& state, uint32_t req, uint32_t connId, std::string path) {
        auto conn = GetConnection(connId);
        if (!conn) {
            SendRequestError(state, req, "no_connection", "connection not found");
            RemoveRequest(req, state);
            return;
        }
        std::vector<ListEntry> entries;
        std::string error;
        {
            std::lock_guard lock(conn->mu);
            if (conn->closed || !conn->sftp) {
                error = "connection closed";
            } else {
                LIBSSH2_SFTP_HANDLE* dir = libssh2_sftp_opendir(conn->sftp, path.c_str());
                if (!dir) {
                    error = SftpError(conn->session, conn->sftp);
                } else {
                    char nameBuffer[4096];
                    LIBSSH2_SFTP_ATTRIBUTES attrs{};
                    while (true) {
                        if (state->IsCancelled()) {
                            error = "cancelled";
                            break;
                        }
                        const int length = libssh2_sftp_readdir(dir, nameBuffer, sizeof(nameBuffer), &attrs);
                        if (length == 0) break;
                        if (length < 0) {
                            error = SftpError(conn->session, conn->sftp);
                            break;
                        }
                        const std::string name(nameBuffer, static_cast<size_t>(length));
                        if (name == "." || name == ".." || name.empty()) continue;
                        ListEntry entry;
                        entry.name = name;
                        const uint32_t permissions =
                            (attrs.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) ? attrs.permissions : 0;
                        entry.mode = permissions & 0777u;
                        entry.dir = (permissions & 0170000u) == 0040000u;
                        entry.link = (permissions & 0170000u) == 0120000u;
                        entry.size = (attrs.flags & LIBSSH2_SFTP_ATTR_SIZE) ? static_cast<int64_t>(attrs.filesize) : 0;
                        entry.modTime =
                            (attrs.flags & LIBSSH2_SFTP_ATTR_ACMODTIME) ? static_cast<int64_t>(attrs.mtime) : 0;
                        entries.push_back(std::move(entry));
                    }
                    libssh2_sftp_closedir(dir);
                }
            }
        }
        if (state->IsCancelled() || error == "cancelled") {
            RemoveRequest(req, state);
            return;
        }
        if (!error.empty()) {
            SendRequestError(state, req, "list_failed", error);
            RemoveRequest(req, state);
            return;
        }
        for (size_t start = 0;; start += kListBatch) {
            if (state->IsCancelled()) {
                RemoveRequest(req, state);
                return;
            }
            if (start >= entries.size()) {
                SendRequestFrame(state, FrameListChunk, req, "{\"entries\":null,\"done\":true}", true);
                RemoveRequest(req, state);
                return;
            }
            const size_t count = std::min<size_t>(kListBatch, entries.size() - start);
            const std::string chunk = "{\"entries\":" + ListEntriesJson(entries, start, count) + ",\"done\":false}";
            if (!SendRequestFrame(state, FrameListChunk, req, chunk, false)) {
                RemoveRequest(req, state);
                return;
            }
        }
    }

    void HandleOpenRead(uint32_t streamId, const std::string& payload) {
        Json json;
        if (!ParseJson(payload, json) || json.type != Json::Type::Object) {
            SendError(streamId, "bad_request", "invalid request");
            return;
        }
        const uint32_t connId = static_cast<uint32_t>(json.NumberOf("connId", 0));
        const std::string path = json.StringOf("path");
        auto conn = GetConnection(connId);
        if (!conn) {
            SendError(streamId, "no_connection", "connection not found");
            return;
        }
        LIBSSH2_SFTP_HANDLE* handle = nullptr;
        int64_t size = 0;
        std::string error;
        {
            std::lock_guard lock(conn->mu);
            if (conn->closed || !conn->sftp) {
                error = "connection closed";
            } else {
                handle = libssh2_sftp_open(conn->sftp, path.c_str(), LIBSSH2_FXF_READ, 0);
                if (!handle) error = SftpError(conn->session, conn->sftp);
                else {
                    LIBSSH2_SFTP_ATTRIBUTES attrs{};
                    if (libssh2_sftp_stat(conn->sftp, path.c_str(), &attrs) == 0 &&
                        (attrs.flags & LIBSSH2_SFTP_ATTR_SIZE))
                        size = static_cast<int64_t>(attrs.filesize);
                }
            }
        }
        if (!handle) {
            SendError(streamId, "open_failed", error.empty() ? "open failed" : error);
            return;
        }
        auto stream = std::make_shared<ReadStream>();
        stream->id = streamId;
        stream->conn = conn;
        stream->handle = handle;
        stream->credits = static_cast<int>(kInitialCredits);
        {
            std::lock_guard lock(mu_);
            if (readers_.find(streamId) != readers_.end()) {
                std::lock_guard connLock(conn->mu);
                if (!conn->closed) libssh2_sftp_close(handle);
                SendError(streamId, "duplicate_stream", "stream id in use");
                return;
            }
            readers_[streamId] = stream;
        }
        SendFrame(FrameOpenReadReply, streamId, "{\"size\":" + JsonInt(size) + "}");
        auto self = shared_from_this();
        std::thread([self, stream] { self->RunReadStream(stream); }).detach();
    }

    void RunReadStream(const std::shared_ptr<ReadStream>& stream) {
        std::vector<char> buffer(kChunkSize);
        while (true) {
            {
                std::unique_lock lock(stream->mu);
                stream->cv.wait(lock, [&] { return stream->stopped || stream->credits > 0; });
                if (stream->stopped) break;
                --stream->credits;
            }
            ssize_t count = 0;
            bool closed = false;
            int sftpError = 0;
            {
                std::lock_guard lock(stream->conn->mu);
                if (stream->conn->closed || !stream->conn->sftp) closed = true;
                else {
                    count = libssh2_sftp_read(stream->handle, buffer.data(), buffer.size());
                    if (count < 0) sftpError = static_cast<int>(libssh2_sftp_last_error(stream->conn->sftp));
                }
            }
            if (closed) break;
            {
                std::lock_guard lock(stream->mu);
                if (stream->stopped) break;
            }
            if (count > 0) {
                std::string payload;
                payload.reserve(1 + static_cast<size_t>(count));
                payload.push_back(0);
                payload.append(buffer.data(), static_cast<size_t>(count));
                SendFrame(FrameReadChunk, stream->id, payload);
                continue;
            }
            if (count == 0) {
                std::string payload(1, '\1');
                SendFrame(FrameReadChunk, stream->id, payload);
                break;
            }
            SendError(stream->id, "read_failed", "SFTP 读取失败：" + std::to_string(sftpError));
            break;
        }
        FinishReadStream(stream);
    }

    void FinishReadStream(const std::shared_ptr<ReadStream>& stream) {
        {
            std::lock_guard lock(mu_);
            const auto it = readers_.find(stream->id);
            if (it != readers_.end() && it->second == stream) readers_.erase(it);
        }
        LIBSSH2_SFTP_HANDLE* handle = nullptr;
        {
            std::lock_guard lock(stream->conn->mu);
            if (!stream->conn->closed) {
                handle = stream->handle;
                stream->handle = nullptr;
            }
        }
        if (handle) {
            std::lock_guard lock(stream->conn->mu);
            if (!stream->conn->closed) libssh2_sftp_close(handle);
        }
    }

    void HandleReadCredit(uint32_t streamId, const std::string& payload) {
        if (payload.size() != 4) return;
        const uint32_t credit = ReadLe32(reinterpret_cast<const uint8_t*>(payload.data()));
        std::shared_ptr<ReadStream> stream;
        {
            std::lock_guard lock(mu_);
            const auto it = readers_.find(streamId);
            if (it != readers_.end()) stream = it->second;
        }
        if (!stream) return;
        {
            std::lock_guard lock(stream->mu);
            if (stream->stopped) return;
            const uint32_t add = std::min<uint32_t>(credit, kMaxCredits);
            stream->credits = std::min<int>(static_cast<int>(kMaxCredits), stream->credits + static_cast<int>(add));
        }
        stream->cv.notify_all();
    }

    void HandleOpenWrite(uint32_t streamId, const std::string& payload) {
        Json json;
        if (!ParseJson(payload, json) || json.type != Json::Type::Object) {
            SendError(streamId, "bad_request", "invalid request");
            return;
        }
        const uint32_t connId = static_cast<uint32_t>(json.NumberOf("connId", 0));
        const std::string path = json.StringOf("path");
        auto conn = GetConnection(connId);
        if (!conn) {
            SendError(streamId, "no_connection", "connection not found");
            return;
        }
        LIBSSH2_SFTP_HANDLE* handle = nullptr;
        std::string error;
        {
            std::lock_guard lock(conn->mu);
            if (conn->closed || !conn->sftp) error = "connection closed";
            else {
                handle = libssh2_sftp_open(conn->sftp, path.c_str(),
                                           LIBSSH2_FXF_WRITE | LIBSSH2_FXF_CREAT | LIBSSH2_FXF_TRUNC, 0644);
                if (!handle) error = SftpError(conn->session, conn->sftp);
            }
        }
        if (!handle) {
            SendError(streamId, "open_failed", error.empty() ? "open failed" : error);
            return;
        }
        auto stream = std::make_shared<WriteStream>();
        stream->id = streamId;
        stream->conn = conn;
        stream->handle = handle;
        {
            std::lock_guard lock(mu_);
            if (writers_.find(streamId) != writers_.end()) {
                std::lock_guard connLock(conn->mu);
                if (!conn->closed) libssh2_sftp_close(handle);
                SendError(streamId, "duplicate_stream", "stream id in use");
                return;
            }
            writers_[streamId] = stream;
        }
        SendFrame(FrameOpenWriteReply, streamId, "{}");
        uint8_t credit[4];
        WriteLe32(credit, 1);
        for (uint32_t i = 0; i < kInitialCredits; ++i)
            SendFrame(FrameWriteCredit, streamId, std::string_view(reinterpret_cast<const char*>(credit), 4));
        auto self = shared_from_this();
        std::thread([self, stream] { self->RunWriteStream(stream); }).detach();
    }

    void RunWriteStream(const std::shared_ptr<WriteStream>& stream) {
        while (true) {
            WriteChunk chunk;
            {
                std::unique_lock lock(stream->mu);
                stream->cv.wait(lock, [&] { return stream->stopped || !stream->queue.empty(); });
                if (stream->stopped) break;
                chunk = std::move(stream->queue.front());
                stream->queue.pop_front();
                lock.unlock();
                stream->cv.notify_all();
            }
            if (!chunk.data.empty()) {
                bool failed = false;
                std::string error;
                {
                    std::lock_guard lock(stream->conn->mu);
                    if (stream->conn->closed || !stream->conn->sftp) {
                        failed = true;
                        error = "connection closed";
                    } else {
                        size_t offset = 0;
                        while (offset < chunk.data.size()) {
                            const ssize_t written = libssh2_sftp_write(
                                stream->handle, chunk.data.data() + offset, chunk.data.size() - offset);
                            if (written <= 0) {
                                failed = true;
                                error = SftpError(stream->conn->session, stream->conn->sftp);
                                break;
                            }
                            offset += static_cast<size_t>(written);
                        }
                    }
                }
                if (failed) {
                    SendFrame(FrameStreamClosed, stream->id, "{\"error\":" + JsonQuote(error) + "}");
                    FinishWriteStream(stream);
                    return;
                }
            }
            {
                std::lock_guard lock(stream->mu);
                if (stream->stopped) break;
            }
            if (chunk.flags & 1) {
                LIBSSH2_SFTP_HANDLE* handle = nullptr;
                bool closed = false;
                std::string error;
                {
                    std::lock_guard lock(stream->conn->mu);
                    if (stream->conn->closed) closed = true;
                    else {
                        handle = stream->handle;
                        stream->handle = nullptr;
                    }
                }
                if (closed) break;
                if (handle) {
                    std::lock_guard lock(stream->conn->mu);
                    if (!stream->conn->closed) {
                        if (libssh2_sftp_close(handle) != 0) error = SftpError(stream->conn->session, stream->conn->sftp);
                    }
                    stream->handleClosed = true;
                }
                if (error.empty()) SendFrame(FrameStreamClosed, stream->id, "{}");
                else SendFrame(FrameStreamClosed, stream->id, "{\"error\":" + JsonQuote(error) + "}");
                FinishWriteStream(stream);
                return;
            }
            std::lock_guard lock(stream->mu);
            if (stream->stopped) break;
            uint8_t credit[4];
            WriteLe32(credit, 1);
            SendFrame(FrameWriteCredit, stream->id, std::string_view(reinterpret_cast<const char*>(credit), 4));
        }
        FinishWriteStream(stream);
    }

    void FinishWriteStream(const std::shared_ptr<WriteStream>& stream) {
        {
            std::lock_guard lock(mu_);
            const auto it = writers_.find(stream->id);
            if (it != writers_.end() && it->second == stream) writers_.erase(it);
        }
        LIBSSH2_SFTP_HANDLE* handle = nullptr;
        {
            std::lock_guard lock(stream->mu);
            if (stream->stopped || !stream->handleClosed) {
                std::lock_guard connLock(stream->conn->mu);
                if (!stream->conn->closed) {
                    handle = stream->handle;
                    stream->handle = nullptr;
                }
                stream->handleClosed = true;
            }
        }
        if (handle) {
            std::lock_guard lock(stream->conn->mu);
            if (!stream->conn->closed) libssh2_sftp_close(handle);
        }
    }

    void HandleWriteChunk(const Frame& frame) {
        if (frame.payload.empty()) {
            SendError(frame.req, "bad_request", "empty chunk");
            return;
        }
        std::shared_ptr<WriteStream> stream;
        {
            std::lock_guard lock(mu_);
            const auto it = writers_.find(frame.req);
            if (it != writers_.end()) stream = it->second;
        }
        if (!stream) {
            SendError(frame.req, "no_stream", "write stream closed");
            return;
        }
        WriteChunk chunk;
        chunk.flags = static_cast<uint8_t>(frame.payload[0]);
        chunk.data = frame.payload.substr(1);
        {
            std::unique_lock lock(stream->mu);
            stream->cv.wait(lock, [&] { return stream->stopped || stream->queue.size() < kInitialCredits; });
            if (stream->stopped) return;
            stream->queue.push_back(std::move(chunk));
        }
        stream->cv.notify_all();
    }

    void HandleCloseStream(uint32_t streamId) {
        std::shared_ptr<ReadStream> reader;
        std::shared_ptr<WriteStream> writer;
        {
            std::lock_guard lock(mu_);
            const auto rit = readers_.find(streamId);
            if (rit != readers_.end()) {
                reader = rit->second;
                readers_.erase(rit);
            }
            const auto wit = writers_.find(streamId);
            if (wit != writers_.end()) {
                writer = wit->second;
                writers_.erase(wit);
            }
        }
        if (reader) {
            {
                std::lock_guard lock(reader->mu);
                reader->stopped = true;
            }
            reader->cv.notify_all();
        }
        if (writer) {
            {
                std::lock_guard lock(writer->mu);
                writer->stopped = true;
                writer->queue.clear();
            }
            writer->cv.notify_all();
        }
        SendFrame(FrameStreamClosed, streamId, "{}");
    }

    void HandleCancel(const std::string& payload) {
        Json json;
        if (!ParseJson(payload, json) || json.type != Json::Type::Object) return;
        const uint32_t reqId = static_cast<uint32_t>(json.NumberOf("reqId", 0));
        std::shared_ptr<RequestState> state;
        {
            std::lock_guard lock(mu_);
            const auto it = requests_.find(reqId);
            if (it != requests_.end()) state = it->second;
        }
        if (!state) return;
        std::shared_ptr<HttpCancel> httpCancel;
        {
            std::lock_guard lock(state->mu);
            if (state->finished) return;
            state->finished = true;
            state->cancelled = true;
            httpCancel = state->httpCancel;
            SendFrame(FrameError, reqId, ErrorPayload("cancelled", "cancelled"));
        }
        if (httpCancel) httpCancel->Cancel();
    }

    void HandleDisconnect(uint32_t req, const std::string& payload) {
        Json json;
        if (!ParseJson(payload, json) || json.type != Json::Type::Object) return;
        const uint32_t connId = static_cast<uint32_t>(json.NumberOf("connId", 0));
        DropConnection(connId);
        SendFrame(FrameDisconnected, req, "{\"connId\":" + JsonUInt(connId) + "}");
    }

    void DropConnection(uint32_t connId) {
        std::shared_ptr<Connection> conn;
        std::vector<std::shared_ptr<ReadStream>> readers;
        std::vector<std::shared_ptr<WriteStream>> writers;
        {
            std::lock_guard lock(mu_);
            const auto it = conns_.find(connId);
            if (it != conns_.end()) {
                conn = it->second;
                conns_.erase(it);
            }
            for (auto rit = readers_.begin(); rit != readers_.end();) {
                if (rit->second->conn->id == connId) {
                    readers.push_back(rit->second);
                    rit = readers_.erase(rit);
                } else ++rit;
            }
            for (auto wit = writers_.begin(); wit != writers_.end();) {
                if (wit->second->conn->id == connId) {
                    writers.push_back(wit->second);
                    wit = writers_.erase(wit);
                } else ++wit;
            }
        }
        for (const auto& reader : readers) {
            {
                std::lock_guard lock(reader->mu);
                reader->stopped = true;
            }
            reader->cv.notify_all();
        }
        for (const auto& writer : writers) {
            {
                std::lock_guard lock(writer->mu);
                writer->stopped = true;
                writer->queue.clear();
            }
            writer->cv.notify_all();
        }
        if (!conn) return;
        std::lock_guard lock(conn->mu);
        if (conn->closed) return;
        conn->closed = true;
        if (conn->sftp) {
            libssh2_sftp_shutdown(conn->sftp);
            conn->sftp = nullptr;
        }
        if (conn->session) {
            libssh2_session_disconnect(conn->session, "bye");
            libssh2_session_free(conn->session);
            conn->session = nullptr;
        }
        if (conn->socket != INVALID_SOCKET) {
            closesocket(conn->socket);
            conn->socket = INVALID_SOCKET;
        }
    }

    void HandleGitHubList(uint32_t req, const std::string& payload) {
        Json json;
        if (!ParseJson(payload, json) || json.type != Json::Type::Object ||
            json.StringOf("location").empty()) {
            SendError(req, "bad_request", "GitHub location is required");
            return;
        }
        const std::string location = json.StringOf("location");
        auto state = AddRequest(req);
        auto httpCancel = std::make_shared<HttpCancel>();
        {
            std::lock_guard lock(state->mu);
            state->httpCancel = httpCancel;
        }
        auto self = shared_from_this();
        std::thread([self, state, httpCancel, req, location] {
            GitHubListReply reply;
            std::string error;
            bool cancelled = false;
            const bool ok = GitHubList(location, httpCancel, 35000, reply, error, cancelled);
            if (!ok) {
                if (cancelled || state->IsCancelled())
                    self->SendRequestError(state, req, "cancelled", "cancelled");
                else self->SendRequestError(state, req, "github_list_failed", error);
                self->RemoveRequest(req, state);
                return;
            }
            for (size_t start = 0;; start += kListBatch) {
                if (state->IsCancelled()) {
                    self->RemoveRequest(req, state);
                    return;
                }
                if (start >= reply.entries.size()) {
                    std::string chunk = "{\"path\":" + JsonQuote(reply.path) + ",\"entries\":[]";
                    chunk += ",\"detail\":" + JsonQuote(reply.detail);
                    chunk += ",\"done\":true";
                    chunk += std::string(",\"truncated\":") + (reply.truncated ? "true" : "false");
                    if (reply.hasPreview) chunk += ",\"preview\":" + GitHubPreviewJson(reply.preview);
                    chunk.push_back('}');
                    if (chunk.size() > kMaxFrameSize) {
                        self->SendRequestError(state, req, "github_list_failed", "GitHub：响应过大");
                    } else {
                        self->SendRequestFrame(state, FrameGitHubListChunk, req, chunk, true);
                    }
                    self->RemoveRequest(req, state);
                    return;
                }
                const size_t count = std::min<size_t>(kListBatch, reply.entries.size() - start);
                std::string chunk = "{\"path\":" + JsonQuote(reply.path) + ",\"entries\":" +
                                    ListEntriesJson(reply.entries, start, count) + ",\"detail\":" +
                                    JsonQuote(reply.detail) + ",\"done\":false,\"truncated\":" +
                                    (reply.truncated ? "true" : "false") + "}";
                if (chunk.size() > kMaxFrameSize) {
                    self->SendRequestError(state, req, "github_list_failed", "GitHub：响应过大");
                    self->RemoveRequest(req, state);
                    return;
                }
                if (!self->SendRequestFrame(state, FrameGitHubListChunk, req, chunk, false)) {
                    self->RemoveRequest(req, state);
                    return;
                }
            }
        }).detach();
    }

    void HandleGitHubDownload(uint32_t req, const std::string& payload) {
        Json json;
        if (!ParseJson(payload, json) || json.type != Json::Type::Object ||
            json.StringOf("location").empty()) {
            SendError(req, "bad_request", "GitHub location is required");
            return;
        }
        const std::string location = json.StringOf("location");
        auto state = AddRequest(req);
        auto httpCancel = std::make_shared<HttpCancel>();
        {
            std::lock_guard lock(state->mu);
            state->httpCancel = httpCancel;
        }
        auto self = shared_from_this();
        std::thread([self, state, httpCancel, req, location] {
            std::string error;
            bool cancelled = false;
            bool lastFrameSent = false;
            const bool ok = GitHubDownload(
                location, httpCancel, 120000,
                [&](std::string_view chunk) {
                    const bool eof = !chunk.empty() && (static_cast<uint8_t>(chunk[0]) & 1) != 0;
                    if (!self->SendRequestFrame(state, FrameGitHubDownloadChunk, req, chunk, eof)) return false;
                    if (eof) lastFrameSent = true;
                    return true;
                },
                error, cancelled);
            if (!ok) {
                if (!lastFrameSent) {
                    if (cancelled || state->IsCancelled())
                        self->SendRequestError(state, req, "cancelled", "cancelled");
                    else self->SendRequestError(state, req, "github_download_failed", error);
                }
            }
            self->RemoveRequest(req, state);
        }).detach();
    }

    HANDLE pipe_ = nullptr;
    std::string logPath_;
    std::shared_ptr<OutQueue> out_;
    std::thread writer_;
    std::mutex mu_;
    std::unordered_map<uint32_t, std::shared_ptr<RequestState>> requests_;
    std::unordered_map<uint32_t, std::shared_ptr<Connection>> conns_;
    std::unordered_map<uint32_t, std::shared_ptr<ReadStream>> readers_;
    std::unordered_map<uint32_t, std::shared_ptr<WriteStream>> writers_;
    std::atomic<uint32_t> nextConn_{0};
};

bool CurrentUserSddl(std::wstring& sddl, std::string& error) {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        error = "OpenProcessToken failed";
        return false;
    }
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    std::vector<uint8_t> buffer(size);
    if (size == 0 || !GetTokenInformation(token, TokenUser, buffer.data(), size, &size)) {
        CloseHandle(token);
        error = "GetTokenInformation failed";
        return false;
    }
    CloseHandle(token);
    auto* user = reinterpret_cast<TOKEN_USER*>(buffer.data());
    LPWSTR sid = nullptr;
    if (!ConvertSidToStringSidW(user->User.Sid, &sid)) {
        error = "ConvertSidToStringSidW failed";
        return false;
    }
    sddl = L"D:P(A;;GA;;;";
    sddl += sid;
    sddl += L")";
    LocalFree(sid);
    return true;
}

std::once_flag gLibsshInit;

}  // namespace

int RunSidecar(const std::string& pipeName, const std::string& logPath) {
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 1;
    std::call_once(gLibsshInit, [] { libssh2_init(0); });

    std::wstring sddl;
    std::string error;
    if (!CurrentUserSddl(sddl, error)) {
        LogToFile(logPath, "SDDL: " + error);
        WSACleanup();
        return 3;
    }
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &descriptor, nullptr)) {
        LogToFile(logPath, "security descriptor failed");
        WSACleanup();
        return 3;
    }
    SECURITY_ATTRIBUTES attributes{};
    attributes.nLength = sizeof(attributes);
    attributes.lpSecurityDescriptor = descriptor;
    attributes.bInheritHandle = FALSE;
    const std::wstring fullName = L"\\\\.\\pipe\\" + WideFromUtf8(pipeName);
    HANDLE pipe = CreateNamedPipeW(
        fullName.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE | FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, 1, 128 << 10, 128 << 10, 0, &attributes);
    LocalFree(descriptor);
    if (pipe == INVALID_HANDLE_VALUE) {
        LogToFile(logPath, "CreateNamedPipe failed: " + std::to_string(GetLastError()));
        WSACleanup();
        return 4;
    }
    OVERLAPPED connectOverlapped{};
    connectOverlapped.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    bool connected = connectOverlapped.hEvent && ConnectNamedPipe(pipe, &connectOverlapped);
    DWORD connectError = connected ? ERROR_SUCCESS : GetLastError();
    if (!connected && connectOverlapped.hEvent) {
        if (connectError == ERROR_PIPE_CONNECTED) {
            connected = true;
        } else if (connectError == ERROR_IO_PENDING) {
            DWORD dummy = 0;
            connected = WaitIo(pipe, connectOverlapped, dummy);
            if (!connected) connectError = GetLastError();
        }
    }
    if (connectOverlapped.hEvent) CloseHandle(connectOverlapped.hEvent);
    if (!connected) {
        LogToFile(logPath, "ConnectNamedPipe failed: " + std::to_string(connectError));
        CloseHandle(pipe);
        WSACleanup();
        return 5;
    }
    auto server = std::make_shared<SidecarServer>(pipe, logPath);
    const int result = server->Serve();
    CloseHandle(pipe);
    WSACleanup();
    return result;
}

}  // namespace filedeck::sidecar
