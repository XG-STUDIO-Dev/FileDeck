// Copyright 2026 XGstudio
// SPDX-License-Identifier: Apache-2.0
//
// POSIX Unix-domain-socket client for the Go remote sidecar.

#include "main/RemoteClient.h"
#include "main/FileOperations.h"
#include "main/GitHubPath.h"

#include "linux/Compat.h"
#include "linux/Platform.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <mutex>
#include <poll.h>
#include <signal.h>
#include <string_view>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace filedeck {
namespace {

constexpr uint32_t kProtoVersion = 1;
constexpr uint32_t kMaxFrame = 1 << 20;

enum FrameType : uint32_t {
    frameHello = 1,
    frameWelcome = 2,
    frameConnect = 3,
    frameConnected = 4,
    frameList = 5,
    frameListChunk = 6,
    frameOpenRead = 7,
    frameReadChunk = 9,
    frameReadCredit = 10,
    frameWriteCredit = 14,
    frameCloseStream = 15,
    frameStreamClosed = 16,
    frameCancel = 17,
    frameDisconnect = 18,
    frameDisconnected = 19,
    frameError = 20,
    frameGitHubList = 21,
    frameGitHubListChunk = 22,
    frameGitHubDownload = 23,
    frameGitHubDownloadChunk = 24,
};

std::string Utf8(const std::wstring& text) { return platform::ToUtf8(text); }
std::wstring Wide(const std::string& bytes) { return platform::FromUtf8(bytes); }

void AppendUtf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) out.push_back(static_cast<char>(cp));
    else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

struct Json {
    enum Type { Null, Bool, Number, String, Array, Object } type = Null;
    bool boolean = false;
    double number = 0;
    std::string text;
    std::vector<Json> items;
    std::vector<std::pair<std::string, Json>> fields;

    const Json* Find(std::string_view key) const {
        if (type != Object) return nullptr;
        for (const auto& [name, value] : fields) if (name == key) return &value;
        return nullptr;
    }
    std::string StringOf(std::string_view key) const {
        const auto* v = Find(key);
        return v && v->type == String ? v->text : std::string();
    }
    double NumberOf(std::string_view key, double fallback = 0) const {
        const auto* v = Find(key);
        return v && v->type == Number ? v->number : fallback;
    }
    bool BoolOf(std::string_view key) const {
        const auto* v = Find(key);
        return v && v->type == Bool && v->boolean;
    }
};

class JsonReader {
public:
    explicit JsonReader(const std::string& source) : s_(source) {}
    bool Parse(Json& out) {
        Skip();
        if (!Value(out)) return false;
        Skip();
        return i_ == s_.size();
    }

private:
    void Skip() {
        while (i_ < s_.size() && (s_[i_] == ' ' || s_[i_] == '\t' || s_[i_] == '\r' || s_[i_] == '\n')) ++i_;
    }
    bool Value(Json& out) {
        Skip();
        if (i_ >= s_.size()) return false;
        const char c = s_[i_];
        if (c == '{') return Object(out);
        if (c == '[') return Array(out);
        if (c == '"') { out.type = Json::String; return String(out.text); }
        if (c == 't' && s_.compare(i_, 4, "true") == 0) { i_ += 4; out.type = Json::Bool; out.boolean = true; return true; }
        if (c == 'f' && s_.compare(i_, 5, "false") == 0) { i_ += 5; out.type = Json::Bool; out.boolean = false; return true; }
        if (c == 'n' && s_.compare(i_, 4, "null") == 0) { i_ += 4; out.type = Json::Null; return true; }
        return Number(out);
    }
    bool Number(Json& out) {
        const char* begin = s_.c_str() + i_;
        char* end = nullptr;
        const double value = std::strtod(begin, &end);
        if (end == begin) return false;
        i_ += static_cast<size_t>(end - begin);
        out.type = Json::Number;
        out.number = value;
        return true;
    }
    bool String(std::string& out) {
        if (i_ >= s_.size() || s_[i_] != '"') return false;
        ++i_;
        out.clear();
        while (i_ < s_.size()) {
            const char c = s_[i_++];
            if (c == '"') return true;
            if (c != '\\') { out.push_back(c); continue; }
            if (i_ >= s_.size()) return false;
            const char esc = s_[i_++];
            switch (esc) {
            case '"': out.push_back('"'); break;
            case '\\': out.push_back('\\'); break;
            case '/': out.push_back('/'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            case 'u': {
                if (i_ + 4 > s_.size()) return false;
                uint32_t cp = 0;
                for (int k = 0; k < 4; ++k) {
                    const char h = s_[i_++];
                    cp <<= 4;
                    if (h >= '0' && h <= '9') cp |= static_cast<uint32_t>(h - '0');
                    else if (h >= 'a' && h <= 'f') cp |= static_cast<uint32_t>(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') cp |= static_cast<uint32_t>(h - 'A' + 10);
                    else return false;
                }
                if (cp >= 0xD800 && cp <= 0xDBFF && i_ + 6 <= s_.size() && s_[i_] == '\\' && s_[i_ + 1] == 'u') {
                    uint32_t low = 0;
                    bool ok = true;
                    for (int k = 0; k < 4; ++k) {
                        const char h = s_[i_ + 2 + k];
                        low <<= 4;
                        if (h >= '0' && h <= '9') low |= static_cast<uint32_t>(h - '0');
                        else if (h >= 'a' && h <= 'f') low |= static_cast<uint32_t>(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') low |= static_cast<uint32_t>(h - 'A' + 10);
                        else { ok = false; break; }
                    }
                    if (ok && low >= 0xDC00 && low <= 0xDFFF) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                        i_ += 6;
                    }
                }
                AppendUtf8(out, cp);
                break;
            }
            default: return false;
            }
        }
        return false;
    }
    bool Array(Json& out) {
        ++i_;
        out.type = Json::Array;
        Skip();
        if (i_ < s_.size() && s_[i_] == ']') { ++i_; return true; }
        while (true) {
            Json item;
            if (!Value(item)) return false;
            out.items.push_back(std::move(item));
            Skip();
            if (i_ >= s_.size()) return false;
            if (s_[i_] == ',') { ++i_; continue; }
            if (s_[i_] == ']') { ++i_; return true; }
            return false;
        }
    }
    bool Object(Json& out) {
        ++i_;
        out.type = Json::Object;
        Skip();
        if (i_ < s_.size() && s_[i_] == '}') { ++i_; return true; }
        while (true) {
            Skip();
            std::string key;
            if (!String(key)) return false;
            Skip();
            if (i_ >= s_.size() || s_[i_] != ':') return false;
            ++i_;
            Json value;
            if (!Value(value)) return false;
            out.fields.emplace_back(std::move(key), std::move(value));
            Skip();
            if (i_ >= s_.size()) return false;
            if (s_[i_] == ',') { ++i_; continue; }
            if (s_[i_] == '}') { ++i_; return true; }
            return false;
        }
    }

    const std::string& s_;
    size_t i_ = 0;
};

std::string Quote(const std::wstring& text) {
    const std::string bytes = Utf8(text);
    std::string out = "\"";
    for (const unsigned char c : bytes) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                static const char* hex = "0123456789abcdef";
                out += "\\u00";
                out.push_back(hex[c >> 4]);
                out.push_back(hex[c & 0xF]);
            } else {
                out.push_back(static_cast<char>(c));
            }
        }
    }
    out.push_back('"');
    return out;
}

void PutU32(std::vector<uint8_t>& out, uint32_t value) {
    out.push_back(static_cast<uint8_t>(value));
    out.push_back(static_cast<uint8_t>(value >> 8));
    out.push_back(static_cast<uint8_t>(value >> 16));
    out.push_back(static_cast<uint8_t>(value >> 24));
}

uint32_t GetU32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

bool WriteAll(int fd, const void* data, size_t size) {
    const auto* p = static_cast<const uint8_t*>(data);
    while (size) {
        const ssize_t n = ::send(fd, p, size, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        p += n;
        size -= static_cast<size_t>(n);
    }
    return true;
}

struct RawFrame {
    uint32_t type = 0;
    uint32_t req = 0;
    std::string payload;
};

bool WriteRaw(int fd, uint32_t type, uint32_t req, const std::string& payload) {
    if (payload.size() > kMaxFrame) return false;
    std::vector<uint8_t> header;
    header.reserve(12);
    PutU32(header, static_cast<uint32_t>(payload.size()));
    PutU32(header, type);
    PutU32(header, req);
    if (!WriteAll(fd, header.data(), header.size())) return false;
    return payload.empty() || WriteAll(fd, payload.data(), payload.size());
}

void DrainFd(int fd) {
    char buffer[64];
    while (::read(fd, buffer, sizeof(buffer)) > 0) {}
}

bool ReadAll(int fd, void* data, size_t size, int cancelFd, const std::function<bool()>& onCancel) {
    auto* p = static_cast<uint8_t*>(data);
    while (size) {
        if (cancelFd >= 0) {
            pollfd pfds[2]{{fd, POLLIN, 0}, {cancelFd, POLLIN, 0}};
            for (;;) {
                const int ready = ::poll(pfds, 2, -1);
                if (ready < 0) {
                    if (errno == EINTR) continue;
                    return false;
                }
                if (pfds[1].revents & POLLIN) {
                    DrainFd(cancelFd);
                    if (onCancel) onCancel();
                }
                if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) break;
            }
        }
        const ssize_t got = ::recv(fd, p, size, 0);
        if (got < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (got == 0) return false;
        p += got;
        size -= static_cast<size_t>(got);
    }
    return true;
}

bool ReadRaw(int fd, RawFrame& out, int cancelFd = -1, const std::function<bool()>& onCancel = {}) {
    uint8_t header[12];
    if (!ReadAll(fd, header, sizeof(header), cancelFd, onCancel)) return false;
    const uint32_t size = GetU32(header);
    if (size > kMaxFrame) return false;
    out.type = GetU32(header + 4);
    out.req = GetU32(header + 8);
    out.payload.resize(size);
    return !size || ReadAll(fd, out.payload.data(), size, cancelFd, onCancel);
}

std::wstring DefaultSidecarPath() {
    if (const char* env = std::getenv("FILEDECK_SIDECAR"); env && *env) return platform::FromUtf8(env);
    char buffer[4096];
    const ssize_t len = ::readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
    if (len <= 0) return {};
    buffer[len] = '\0';
    std::string exe(buffer, static_cast<size_t>(len));
    const auto slash = exe.find_last_of('/');
    const std::string dir = slash == std::string::npos ? std::string(".") : exe.substr(0, slash);
    return platform::FromUtf8(dir + "/filedeck-sidecar");
}

struct Command {
    enum Kind { Connect, List, GitHubList, GitHubDownload, Disconnect, Stop } kind = Stop;
    uint32_t req = 0;
    uint64_t ticket = 0;
    uint32_t connId = 0;
    int port = 22;
    std::wstring host, user, password, target, remotePath, displayPath, destination;
};

}

struct RemoteClient::Impl {
    explicit Impl(std::function<void()> callback) : notify(std::move(callback)) {
        if (::pipe2(cancelPipe, O_NONBLOCK | O_CLOEXEC) != 0) {
            cancelPipe[0] = cancelPipe[1] = -1;
        }
        worker = std::thread([this] { Run(); });
    }

    ~Impl() {
        {
            std::lock_guard lock(cmdMutex);
            Command stop;
            stop.kind = Command::Stop;
            commands.push_back(std::move(stop));
            stopping = true;
        }
        cmdCv.notify_all();
        {
            std::lock_guard lock(writeMutex);
            if (pipeFd >= 0) ::shutdown(pipeFd, SHUT_RDWR);
        }
        {
            std::lock_guard lock(processMutex);
            if (childPid > 0) ::kill(childPid, SIGTERM);
        }
        if (worker.joinable()) worker.join();
        CloseHandles();
        if (cancelPipe[0] >= 0) ::close(cancelPipe[0]);
        if (cancelPipe[1] >= 0) ::close(cancelPipe[1]);
        cancelPipe[0] = cancelPipe[1] = -1;
    }

    bool Ready() const { return ready.load(); }

    uint32_t Connect(const std::wstring& host, int port, const std::wstring& user, const std::wstring& password) {
        Command cmd;
        cmd.kind = Command::Connect;
        cmd.host = host;
        cmd.port = port <= 0 || port > 65535 ? 22 : port;
        cmd.user = user;
        cmd.password = password;
        cmd.target = user + L"@" + host + (cmd.port != 22 ? L":" + std::to_wstring(cmd.port) : L"");
        std::lock_guard lock(cmdMutex);
        cmd.req = ++controlSeq;
        commands.push_back(std::move(cmd));
        cmdCv.notify_all();
        return controlSeq;
    }

    void Disconnect(uint32_t connId) {
        Command cmd;
        cmd.kind = Command::Disconnect;
        cmd.connId = connId;
        std::lock_guard lock(cmdMutex);
        commands.push_back(std::move(cmd));
        cmdCv.notify_all();
    }

    uint64_t List(uint32_t connId, const std::wstring& remotePath, const std::wstring& displayPath) {
        Command cmd;
        cmd.kind = Command::List;
        cmd.connId = connId;
        cmd.remotePath = remotePath.empty() ? L"." : remotePath;
        cmd.displayPath = displayPath;
        const uint64_t ticket = ++listSeq;
        cmd.ticket = ticket;
        std::lock_guard lock(cmdMutex);
        commands.push_back(std::move(cmd));
        cmdCv.notify_all();
        return ticket;
    }

    void CancelList(uint64_t ticket) {
        if (!ticket) return;
        std::lock_guard lock(cmdMutex);
        std::erase_if(commands, [ticket](const Command& cmd) {
            return cmd.ticket == ticket && (cmd.kind == Command::List || cmd.kind == Command::GitHubList);
        });
        if (activeList == ticket && cancelPipe[1] >= 0) {
            const char byte = 1;
            (void)!::write(cancelPipe[1], &byte, 1);
        }
    }

    std::wstring LastError() const {
        std::lock_guard lock(errorMutex);
        return lastError;
    }

    void SetError(const std::wstring& text) {
        {
            std::lock_guard lock(errorMutex);
            lastError = text;
        }
        ready = false;
    }

    bool Send(uint32_t type, uint32_t req, const std::string& payload) {
        std::lock_guard lock(writeMutex);
        if (pipeFd < 0 || !pipeReady) return false;
        return WriteRaw(pipeFd, type, req, payload);
    }

    void PushEvent(RemoteConnection event, bool addConnection) {
        {
            std::lock_guard lock(resultMutex);
            if (addConnection) connections.push_back(event);
            events.push_back(std::move(event));
        }
        if (notify) notify();
    }

    void PushListing(RemoteListResult result) {
        {
            std::lock_guard lock(resultMutex);
            listings.push_back(std::move(result));
        }
        if (notify) notify();
    }

    void PushGitHubDownload(GitHubDownloadResult result) {
        {
            std::lock_guard lock(resultMutex);
            githubDownloads.push_back(std::move(result));
        }
        if (notify) notify();
    }

    bool StartSidecar() {
        const std::wstring exe = DefaultSidecarPath();
        const std::string exeBytes = platform::PathBytes(exe);
        if (exe.empty() || ::access(exeBytes.c_str(), X_OK) != 0) {
            SetError(L"找不到 filedeck-sidecar");
            return false;
        }
        static std::atomic<uint32_t> counter{0};
        const char* runtime = std::getenv("XDG_RUNTIME_DIR");
        std::string dir = (runtime && *runtime) ? runtime : "/tmp";
        std::string socketPath = dir + "/filedeck-sidecar-" + std::to_string(::getpid()) + "-" +
                                 std::to_string(++counter) + ".sock";
        ::unlink(socketPath.c_str());

        const std::string logPath = [] {
            if (const char* log = std::getenv("FILEDECK_SIDECAR_LOG"); log && *log) return std::string(log);
            return std::string();
        }();

        const pid_t pid = ::fork();
        if (pid < 0) {
            SetError(L"无法启动远程 sidecar");
            return false;
        }
        if (pid == 0) {
            ::setsid();
            const int devnull = ::open("/dev/null", O_RDWR);
            if (devnull >= 0) {
                ::dup2(devnull, STDIN_FILENO);
                if (logPath.empty()) {
                    ::dup2(devnull, STDOUT_FILENO);
                    ::dup2(devnull, STDERR_FILENO);
                } else {
                    // Keep stderr for the log when requested.
                    ::dup2(devnull, STDOUT_FILENO);
                }
                if (devnull > STDERR_FILENO) ::close(devnull);
            }
            std::vector<std::string> args;
            args.push_back(exeBytes);
            args.push_back("-socket");
            args.push_back(socketPath);
            if (!logPath.empty()) {
                args.push_back("-log");
                args.push_back(logPath);
            }
            std::vector<char*> argv;
            argv.reserve(args.size() + 1);
            for (auto& arg : args) argv.push_back(arg.data());
            argv.push_back(nullptr);
            ::execv(exeBytes.c_str(), argv.data());
            ::_exit(127);
        }
        {
            std::lock_guard lock(processMutex);
            childPid = pid;
        }
        this->socketPath = socketPath;

        int fd = -1;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        while (std::chrono::steady_clock::now() < deadline) {
            fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
            if (fd < 0) break;
            sockaddr_un addr{};
            addr.sun_family = AF_UNIX;
            if (socketPath.size() < sizeof(addr.sun_path)) {
                std::memcpy(addr.sun_path, socketPath.c_str(), socketPath.size() + 1);
                if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) break;
            }
            ::close(fd);
            fd = -1;
            int status = 0;
            if (::waitpid(pid, &status, WNOHANG) == pid) {
                std::lock_guard lock(processMutex);
                childPid = -1;
                break;
            }
            ::usleep(10000);
        }
        if (fd < 0) {
            SetError(L"无法连接远程 sidecar");
            return false;
        }
        {
            std::lock_guard lock(writeMutex);
            pipeFd = fd;
            pipeReady = true;
        }
        std::vector<uint8_t> hello;
        PutU32(hello, kProtoVersion);
        PutU32(hello, kMaxFrame);
        if (!Send(frameHello, 0, std::string(hello.begin(), hello.end()))) {
            SetError(L"远程 sidecar 握手写入失败");
            return false;
        }
        RawFrame reply;
        if (!ReadRaw(fd, reply) || reply.type != frameWelcome || reply.payload.size() != 8 ||
            GetU32(reinterpret_cast<const uint8_t*>(reply.payload.data())) != kProtoVersion) {
            SetError(L"远程 sidecar 握手失败");
            return false;
        }
        ready = true;
        return true;
    }

    void HandleConnect(const Command& cmd) {
        if (!ready) {
            RemoteConnection event;
            event.target = cmd.target;
            event.error = LastError().empty() ? L"远程 sidecar 未就绪" : LastError();
            PushEvent(std::move(event), false);
            return;
        }
        const std::string payload = "{\"host\":" + Quote(cmd.host) + ",\"port\":" + std::to_string(cmd.port) +
                                    ",\"user\":" + Quote(cmd.user) + ",\"password\":" + Quote(cmd.password) + "}";
        if (!Send(frameConnect, cmd.req, payload)) {
            RemoteConnection event;
            event.target = cmd.target;
            event.error = L"远程连接请求发送失败";
            PushEvent(std::move(event), false);
            return;
        }
        while (true) {
            RawFrame frame;
            if (!ReadRaw(pipeFd, frame)) {
                RemoteConnection event;
                event.target = cmd.target;
                event.error = L"远程 sidecar 连接已断开";
                PushEvent(std::move(event), false);
                return;
            }
            if (frame.req != cmd.req) continue;
            if (frame.type == frameConnected) {
                Json json;
                if (!JsonReader(frame.payload).Parse(json)) {
                    RemoteConnection event;
                    event.target = cmd.target;
                    event.error = L"连接响应无法解析";
                    PushEvent(std::move(event), false);
                    return;
                }
                RemoteConnection event;
                event.id = static_cast<uint32_t>(json.NumberOf("connId"));
                event.port = cmd.port;
                event.host = cmd.host;
                event.user = cmd.user;
                event.home = Wide(json.StringOf("home"));
                event.target = cmd.target;
                PushEvent(std::move(event), true);
                return;
            }
            if (frame.type == frameError) {
                Json json;
                JsonReader(frame.payload).Parse(json);
                RemoteConnection event;
                event.target = cmd.target;
                std::wstring message = Wide(json.StringOf("message"));
                if (message.empty()) message = Wide(json.StringOf("code"));
                event.error = message.empty() ? L"连接失败" : message;
                PushEvent(std::move(event), false);
                return;
            }
        }
    }

    void HandleList(const Command& cmd) {
        const bool github = cmd.kind == Command::GitHubList;
        RemoteListResult result;
        result.ticket = cmd.ticket;
        result.connId = cmd.connId;
        result.path = cmd.displayPath;
        if (!ready) {
            result.error = LastError().empty() ? L"远程 sidecar 未就绪" : LastError();
            PushListing(std::move(result));
            return;
        }
        const auto payload = github ? "{\"location\":" + Quote(cmd.remotePath) + "}" :
            "{\"connId\":" + std::to_string(cmd.connId) + ",\"path\":" + Quote(cmd.remotePath) + "}";
        if (!Send(github ? frameGitHubList : frameList, static_cast<uint32_t>(cmd.ticket), payload)) {
            result.error = L"远程列表请求发送失败";
            PushListing(std::move(result));
            return;
        }
        const uint32_t ticket32 = static_cast<uint32_t>(cmd.ticket);
        const auto onCancel = [this, ticket32] {
            return Send(frameCancel, ticket32, "{\"reqId\":" + std::to_string(ticket32) + "}");
        };
        while (true) {
            RawFrame frame;
            if (!ReadRaw(pipeFd, frame, cancelPipe[0], onCancel)) {
                result.error = L"远程 sidecar 连接已断开";
                PushListing(std::move(result));
                return;
            }
            if (frame.req != ticket32) continue;
            if (frame.type == (github ? frameGitHubListChunk : frameListChunk)) {
                Json json;
                if (!JsonReader(frame.payload).Parse(json)) {
                    result.error = L"远程响应无法解析";
                    PushListing(std::move(result));
                    return;
                }
                if (github) {
                    const auto path = Wide(json.StringOf("path"));
                    GitHubLocation location;
                    if (!ParseGitHubPath(path, location)) {
                        result.error = L"GitHub 响应路径无效";
                        PushListing(std::move(result));
                        return;
                    }
                    result.path = path;
                    result.detail = Wide(json.StringOf("detail"));
                    if (json.BoolOf("truncated")) result.detail = L"已达 1000 项上限，目录可能不完整    " + result.detail;
                }
                if (const auto* file = json.Find("preview"); github && file && file->type == Json::Object) {
                    auto preview = std::make_shared<FilePreview>();
                    preview->text = Wide(file->StringOf("text"));
                    preview->notice = Wide(file->StringOf("notice"));
                    preview->size = static_cast<uint64_t>(std::max(0.0, file->NumberOf("size")));
                    preview->downloadable = file->BoolOf("downloadable");
                    preview->truncated = file->BoolOf("truncated");
                    result.preview = std::move(preview);
                }
                if (const auto* entries = json.Find("entries"); entries && entries->type == Json::Array) {
                    for (const auto& item : entries->items) {
                        auto entry = std::make_shared<Entry>();
                        entry->name = Wide(item.StringOf("name"));
                        if (entry->name.empty()) continue;
                        entry->size = static_cast<uint64_t>(std::max(0.0, item.NumberOf("size")));
                        entry->directory = item.BoolOf("dir");
                        entry->modified = platform::UnixTimeToFileTime(
                            static_cast<time_t>(static_cast<int64_t>(item.NumberOf("modTime"))), 0);
                        entry->attributes = entry->directory ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
                        if (item.BoolOf("link")) entry->attributes |= FILE_ATTRIBUTE_REPARSE_POINT;
                        result.rows.push_back(std::move(entry));
                    }
                }
                result.complete = json.BoolOf("done");
                if (result.complete) {
                    PushListing(std::move(result));
                    return;
                }
                continue;
            }
            if (frame.type == frameError) {
                Json json;
                JsonReader(frame.payload).Parse(json);
                const std::string code = json.StringOf("code");
                if (code == "cancelled") result.cancelled = true;
                else {
                    std::wstring message = Wide(json.StringOf("message"));
                    result.error = message.empty() ? L"无法读取远程位置" : github ? message : L"无法读取远程目录：" + message;
                }
                PushListing(std::move(result));
                return;
            }
        }
    }

    void HandleGitHubDownload(const Command& cmd) {
        GitHubDownloadResult result;
        result.ticket = cmd.ticket;
        result.source = cmd.remotePath;
        const auto leaf = GitHubLeaf(cmd.remotePath);
        if (!IsValidFileName(leaf)) {
            result.error = L"此文件名无法保存在本地";
            PushGitHubDownload(std::move(result));
            return;
        }
        std::error_code ec;
        const std::string directory = platform::PathBytes(cmd.destination);
        if (!std::filesystem::is_directory(std::filesystem::path(directory), ec)) {
            result.error = L"本地目标目录不可用";
            PushGitHubDownload(std::move(result));
            return;
        }
        const std::string finalPath = directory + "/" + platform::PathBytes(leaf);
        if (std::filesystem::exists(std::filesystem::path(finalPath), ec)) {
            result.error = L"目标文件已存在：" + platform::FromUtf8(finalPath);
            PushGitHubDownload(std::move(result));
            return;
        }
        const std::string partPath = directory + "/.filedeck-" + std::to_string(::getpid()) + "-" +
                                     std::to_string(cmd.ticket) + ".part";
        const int output = ::open(partPath.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
        if (output < 0) {
            result.error = L"无法创建本地目标文件";
            PushGitHubDownload(std::move(result));
            return;
        }
        int outFd = output;
        auto cleanup = [&] {
            if (outFd >= 0) ::close(outFd);
            outFd = -1;
            std::filesystem::remove(std::filesystem::path(partPath), ec);
        };
        if (!ready) {
            cleanup();
            result.error = LastError().empty() ? L"远程 sidecar 未就绪" : LastError();
            PushGitHubDownload(std::move(result));
            return;
        }
        const std::string payload = "{\"location\":" + Quote(cmd.remotePath) + "}";
        if (!Send(frameGitHubDownload, static_cast<uint32_t>(cmd.ticket), payload)) {
            cleanup();
            result.error = L"GitHub 下载请求发送失败";
            PushGitHubDownload(std::move(result));
            return;
        }
        const uint32_t ticket32 = static_cast<uint32_t>(cmd.ticket);
        while (true) {
            RawFrame frame;
            if (!ReadRaw(pipeFd, frame)) {
                cleanup();
                result.error = L"远程 sidecar 连接已断开";
                PushGitHubDownload(std::move(result));
                return;
            }
            if (frame.req != ticket32) continue;
            if (frame.type == frameGitHubDownloadChunk) {
                if (frame.payload.empty()) {
                    cleanup();
                    result.error = L"GitHub 下载数据块为空";
                    PushGitHubDownload(std::move(result));
                    return;
                }
                size_t remaining = frame.payload.size() - 1;
                const uint8_t* ptr = reinterpret_cast<const uint8_t*>(frame.payload.data() + 1);
                bool ok = true;
                while (remaining && ok) {
                    const ssize_t n = ::write(outFd, ptr, remaining);
                    if (n < 0) {
                        if (errno == EINTR) continue;
                        ok = false;
                        break;
                    }
                    ptr += n;
                    remaining -= static_cast<size_t>(n);
                }
                if (!ok) {
                    Send(frameCancel, frame.req, "{\"reqId\":" + std::to_string(frame.req) + "}");
                    cleanup();
                    result.error = L"写入本地文件失败";
                    PushGitHubDownload(std::move(result));
                    return;
                }
                if ((static_cast<unsigned char>(frame.payload.front()) & 1) != 0) {
                    const bool synced = ::fsync(outFd) == 0;
                    ::close(outFd);
                    outFd = -1;
                    if (!synced || ::rename(partPath.c_str(), finalPath.c_str()) != 0) {
                        cleanup();
                        result.error = L"完成下载时无法写入目标文件";
                        PushGitHubDownload(std::move(result));
                        return;
                    }
                    result.destination = platform::FromUtf8(finalPath);
                    result.complete = true;
                    PushGitHubDownload(std::move(result));
                    return;
                }
                continue;
            }
            if (frame.type == frameError) {
                Json json;
                JsonReader(frame.payload).Parse(json);
                cleanup();
                result.error = Wide(json.StringOf("message"));
                if (result.error.empty()) result.error = L"GitHub 下载失败";
                PushGitHubDownload(std::move(result));
                return;
            }
        }
    }

    void HandleDisconnect(const Command& cmd) {
        if (ready) {
            const std::string payload = "{\"connId\":" + std::to_string(cmd.connId) + "}";
            uint32_t req = 0;
            {
                std::lock_guard lock(cmdMutex);
                req = ++controlSeq;
            }
            if (Send(frameDisconnect, req, payload)) {
                while (true) {
                    RawFrame frame;
                    if (!ReadRaw(pipeFd, frame)) break;
                    if (frame.req == req && (frame.type == frameDisconnected || frame.type == frameError)) break;
                }
            }
        }
        {
            std::lock_guard lock(resultMutex);
            std::erase_if(connections, [&](const RemoteConnection& c) { return c.id == cmd.connId; });
        }
        if (notify) notify();
    }

    void FailPending() {
        const std::wstring message = LastError().empty() ? L"远程 sidecar 未就绪" : LastError();
        while (true) {
            Command cmd;
            {
                std::unique_lock lock(cmdMutex);
                cmdCv.wait(lock, [this] { return stopping || !commands.empty(); });
                if (stopping && commands.empty()) return;
                cmd = std::move(commands.front());
                commands.pop_front();
            }
            if (cmd.kind == Command::Stop) return;
            if (cmd.kind == Command::Connect) {
                RemoteConnection event;
                event.target = cmd.target;
                event.error = message;
                PushEvent(std::move(event), false);
            } else if (cmd.kind == Command::List || cmd.kind == Command::GitHubList) {
                RemoteListResult result;
                result.ticket = cmd.ticket;
                result.connId = cmd.connId;
                result.path = cmd.displayPath;
                result.error = message;
                PushListing(std::move(result));
            } else if (cmd.kind == Command::GitHubDownload) {
                GitHubDownloadResult result;
                result.ticket = cmd.ticket;
                result.source = cmd.remotePath;
                result.error = message;
                PushGitHubDownload(std::move(result));
            }
        }
    }

    void Run() {
        if (!StartSidecar()) {
            FailPending();
            CloseHandles();
            return;
        }
        while (true) {
            Command cmd;
            {
                std::unique_lock lock(cmdMutex);
                cmdCv.wait(lock, [this] { return stopping || !commands.empty(); });
                if (stopping) break;
                cmd = std::move(commands.front());
                commands.pop_front();
                activeList = cmd.kind == Command::List || cmd.kind == Command::GitHubList ? cmd.ticket : 0;
                if (cancelPipe[0] >= 0) DrainFd(cancelPipe[0]);
            }
            switch (cmd.kind) {
            case Command::Stop: return;
            case Command::Connect: HandleConnect(cmd); break;
            case Command::List:
            case Command::GitHubList: HandleList(cmd); break;
            case Command::GitHubDownload: HandleGitHubDownload(cmd); break;
            case Command::Disconnect: HandleDisconnect(cmd); break;
            }
        }
        CloseHandles();
    }

    void CloseHandles() {
        {
            std::lock_guard lock(writeMutex);
            pipeReady = false;
            if (pipeFd >= 0) ::close(pipeFd);
            pipeFd = -1;
        }
        if (!socketPath.empty()) {
            ::unlink(socketPath.c_str());
            socketPath.clear();
        }
        pid_t pid = -1;
        {
            std::lock_guard lock(processMutex);
            pid = childPid;
            childPid = -1;
        }
        if (pid > 0) {
            int status = 0;
            bool exited = false;
            for (int i = 0; i < 150; ++i) {
                if (::waitpid(pid, &status, WNOHANG) == pid) { exited = true; break; }
                ::usleep(10000);
            }
            if (!exited) {
                ::kill(pid, SIGTERM);
                for (int i = 0; i < 100; ++i) {
                    if (::waitpid(pid, &status, WNOHANG) == pid) { exited = true; break; }
                    ::usleep(10000);
                }
            }
            if (!exited) {
                ::kill(pid, SIGKILL);
                ::waitpid(pid, &status, 0);
            }
        }
    }

    std::function<void()> notify;
    int pipeFd = -1;
    pid_t childPid = -1;
    std::string socketPath;
    mutable std::mutex writeMutex;
    std::mutex processMutex;
    bool pipeReady = false;

    std::thread worker;
    std::mutex cmdMutex;
    std::condition_variable cmdCv;
    std::deque<Command> commands;
    int cancelPipe[2] = {-1, -1};
    uint64_t activeList = 0;
    bool stopping = false;
    uint32_t controlSeq = 0;
    std::atomic<uint64_t> listSeq{0};

    std::atomic<bool> ready{false};
    mutable std::mutex errorMutex;
    std::wstring lastError;

    mutable std::mutex resultMutex;
    std::vector<RemoteConnection> connections;
    std::vector<RemoteConnection> events;
    std::vector<RemoteListResult> listings;
    std::vector<GitHubDownloadResult> githubDownloads;
};

RemoteClient::RemoteClient(std::function<void()> notify) : impl_(std::make_unique<Impl>(std::move(notify))) {}
RemoteClient::~RemoteClient() = default;
bool RemoteClient::Ready() const { return impl_->Ready(); }
std::wstring RemoteClient::LastError() const { return impl_->LastError(); }

bool RemoteClient::WaitReady(int timeoutMs) const {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(0, timeoutMs));
    while (std::chrono::steady_clock::now() < deadline) {
        if (Ready()) return true;
        if (!LastError().empty()) return false;
        ::usleep(10000);
    }
    return Ready();
}

uint32_t RemoteClient::Connect(const std::wstring& host, int port, const std::wstring& user, const std::wstring& password) {
    return impl_->Connect(host, port, user, password);
}

void RemoteClient::Disconnect(uint32_t connId) { impl_->Disconnect(connId); }

uint64_t RemoteClient::List(uint32_t connId, const std::wstring& remotePath, const std::wstring& displayPath) {
    return impl_->List(connId, remotePath, displayPath);
}

void RemoteClient::CancelList(uint64_t ticket) { impl_->CancelList(ticket); }

uint64_t RemoteClient::GitHubList(const std::wstring& path) {
    Command cmd;
    cmd.kind = Command::GitHubList;
    cmd.remotePath = path;
    cmd.displayPath = path;
    const uint64_t ticket = ++impl_->listSeq;
    cmd.ticket = ticket;
    {
        std::lock_guard lock(impl_->cmdMutex);
        impl_->commands.push_back(std::move(cmd));
    }
    impl_->cmdCv.notify_all();
    return ticket;
}

uint64_t RemoteClient::GitHubDownload(const std::wstring& path, const std::wstring& directory) {
    Command cmd;
    cmd.kind = Command::GitHubDownload;
    cmd.remotePath = path;
    cmd.destination = directory;
    const uint64_t ticket = ++impl_->listSeq;
    cmd.ticket = ticket;
    {
        std::lock_guard lock(impl_->cmdMutex);
        impl_->commands.push_back(std::move(cmd));
    }
    impl_->cmdCv.notify_all();
    return ticket;
}

std::vector<RemoteConnection> RemoteClient::Connections() const {
    std::lock_guard lock(impl_->resultMutex);
    return impl_->connections;
}

std::vector<RemoteConnection> RemoteClient::TakeEvents() {
    std::lock_guard lock(impl_->resultMutex);
    std::vector<RemoteConnection> out;
    out.swap(impl_->events);
    return out;
}

std::vector<RemoteListResult> RemoteClient::TakeListings() {
    std::lock_guard lock(impl_->resultMutex);
    std::vector<RemoteListResult> out;
    out.swap(impl_->listings);
    return out;
}

std::vector<GitHubDownloadResult> RemoteClient::TakeGitHubDownloads() {
    std::lock_guard lock(impl_->resultMutex);
    std::vector<GitHubDownloadResult> out;
    out.swap(impl_->githubDownloads);
    return out;
}

}
