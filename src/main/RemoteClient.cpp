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

#include "main/RemoteClient.h"
#include "main/FileOperations.h"
#include "main/GitHubPath.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string_view>
#include <thread>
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

std::string Utf8(const std::wstring& text) {
    if (text.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring Wide(const std::string& bytes) {
    if (bytes.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, bytes.data(), static_cast<int>(bytes.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, bytes.data(), static_cast<int>(bytes.size()), out.data(), n);
    return out;
}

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

bool WriteAll(HANDLE pipe, const void* data, size_t size) {
    const auto* p = static_cast<const uint8_t*>(data);
    OVERLAPPED op{};
    op.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!op.hEvent) return false;
    while (size) {
        DWORD wrote = 0;
        if (!WriteFile(pipe, p, static_cast<DWORD>(size), &wrote, &op)) {
            if (GetLastError() != ERROR_IO_PENDING || !GetOverlappedResult(pipe, &op, &wrote, TRUE)) break;
        }
        if (!wrote) break;
        p += wrote;
        size -= wrote;
    }
    CloseHandle(op.hEvent);
    return size == 0;
}

struct RawFrame {
    uint32_t type = 0;
    uint32_t req = 0;
    std::string payload;
};

bool WriteRaw(HANDLE pipe, uint32_t type, uint32_t req, const std::string& payload) {
    if (payload.size() > kMaxFrame) return false;
    std::vector<uint8_t> header;
    header.reserve(12);
    PutU32(header, static_cast<uint32_t>(payload.size()));
    PutU32(header, type);
    PutU32(header, req);
    if (!WriteAll(pipe, header.data(), header.size())) return false;
    return payload.empty() || WriteAll(pipe, payload.data(), payload.size());
}

bool ReadAll(HANDLE pipe, void* data, size_t size, HANDLE cancel, uint32_t ticket) {
    auto* p = static_cast<uint8_t*>(data);
    OVERLAPPED op{};
    op.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!op.hEvent) return false;
    while (size) {
        DWORD got = 0;
        if (!ReadFile(pipe, p, static_cast<DWORD>(size), &got, &op)) {
            if (GetLastError() != ERROR_IO_PENDING) break;
            // 保持读请求，取消帧也由后台线程发送，随后读完当前请求的结束帧。
            HANDLE events[]{op.hEvent, cancel};
            if (cancel && WaitForMultipleObjects(2, events, FALSE, INFINITE) == WAIT_OBJECT_0 + 1) {
                if (!WriteRaw(pipe, frameCancel, ticket, "{\"reqId\":" + std::to_string(ticket) + "}"))
                    CancelIoEx(pipe, &op);
            }
            if (!GetOverlappedResult(pipe, &op, &got, TRUE)) break;
        }
        if (!got) break;
        p += got;
        size -= got;
    }
    CloseHandle(op.hEvent);
    return size == 0;
}

bool ReadRaw(HANDLE pipe, RawFrame& out, HANDLE cancel = nullptr, uint32_t ticket = 0) {
    uint8_t header[12];
    if (!ReadAll(pipe, header, sizeof(header), cancel, ticket)) return false;
    const uint32_t size = GetU32(header);
    if (size > kMaxFrame) return false;
    out.type = GetU32(header + 4);
    out.req = GetU32(header + 8);
    out.payload.resize(size);
    return !size || ReadAll(pipe, out.payload.data(), size, cancel, ticket);
}

uint64_t UnixToFileTime(int64_t seconds) {
    if (seconds <= 0) return 0;
    constexpr int64_t kEpoch = 11644473600LL;
    const int64_t ticks = (seconds + kEpoch) * 10000000LL;
    return ticks > 0 ? static_cast<uint64_t>(ticks) : 0;
}

std::wstring DefaultSidecarPath() {
    wchar_t env[MAX_PATH * 4];
    const DWORD n = GetEnvironmentVariableW(L"FILEDECK_SIDECAR", env, static_cast<DWORD>(std::size(env)));
    if (n > 0 && n < std::size(env)) return env;
    wchar_t exe[MAX_PATH * 4];
    const DWORD len = GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
    if (!len || len >= std::size(exe)) return {};
    const wchar_t* slash = wcsrchr(exe, L'\\');
    if (!slash) return {};
    return std::wstring(exe, slash - exe + 1) + L"filedeck-sidecar.exe";
}

std::wstring QuoteArg(const std::wstring& value) {
    std::wstring out = L"\"";
    size_t slashes = 0;
    for (const wchar_t ch : value) {
        if (ch == L'\\') { ++slashes; continue; }
        if (ch == L'"') {
            out.append(slashes * 2 + 1, L'\\');
            out.push_back(L'"');
            slashes = 0;
            continue;
        }
        out.append(slashes, L'\\');
        slashes = 0;
        out.push_back(ch);
    }
    out.append(slashes * 2, L'\\');
    out.push_back(L'"');
    return out;
}

struct Command {
    enum Kind { Connect, List, GitHubList, GitHubDownload, Disconnect, Warmup, Stop } kind = Stop;
    uint32_t req = 0;
    uint64_t ticket = 0;
    uint32_t connId = 0;
    int port = 22;
    std::wstring host, user, password, target, remotePath, displayPath, destination;
};

}

struct RemoteClient::Impl {
    explicit Impl(std::function<void()> callback) : notify(std::move(callback)) {}

    void EnsureWorker() {
        std::call_once(workerOnce, [this] { worker = std::thread([this] { Run(); }); });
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
            std::lock_guard lock(processMutex);
            if (process) TerminateProcess(process, 0);
        }
        if (worker.joinable()) worker.join();
        if (cancelEvent) CloseHandle(cancelEvent);
    }

    bool Ready() const { return ready.load(); }

    void Warmup() {
        if (ready) return;
        EnsureWorker();
        Command cmd;
        cmd.kind = Command::Warmup;
        std::lock_guard lock(cmdMutex);
        commands.push_back(std::move(cmd));
        cmdCv.notify_all();
    }

    uint32_t Connect(const std::wstring& host, int port, const std::wstring& user, const std::wstring& password) {
        EnsureWorker();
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
        EnsureWorker();
        Command cmd;
        cmd.kind = Command::Disconnect;
        cmd.connId = connId;
        std::lock_guard lock(cmdMutex);
        commands.push_back(std::move(cmd));
        cmdCv.notify_all();
    }

    uint64_t List(uint32_t connId, const std::wstring& remotePath, const std::wstring& displayPath) {
        EnsureWorker();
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
        if (activeList == ticket && cancelEvent) SetEvent(cancelEvent);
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
        if (!pipe || pipe == INVALID_HANDLE_VALUE || !pipeReady) return false;
        return WriteRaw(pipe, type, req, payload);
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
        if (exe.empty() || GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) {
            SetError(L"找不到 filedeck-sidecar.exe");
            return false;
        }
        static std::atomic<uint32_t> counter{0};
        pipeName = L"FileDeckSidecar-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                   std::to_wstring(GetTickCount64()) + L"-" + std::to_wstring(++counter);
        std::wstring command = QuoteArg(exe) + L" --pipe " + QuoteArg(pipeName);
        std::vector<wchar_t> mutableCommand(command.begin(), command.end());
        mutableCommand.push_back(L'\0');
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(exe.c_str(), mutableCommand.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                            nullptr, nullptr, &si, &pi)) {
            SetError(L"无法启动远程 sidecar，错误 " + std::to_wstring(GetLastError()));
            return false;
        }
        {
            std::lock_guard lock(processMutex);
            process = pi.hProcess;
        }
        CloseHandle(pi.hThread);
        const std::wstring full = L"\\\\.\\pipe\\" + pipeName;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        while (std::chrono::steady_clock::now() < deadline) {
            const HANDLE handle = CreateFileW(full.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                              FILE_FLAG_OVERLAPPED, nullptr);
            if (handle != INVALID_HANDLE_VALUE) {
                {
                    std::lock_guard lock(writeMutex);
                    pipe = handle;
                    pipeReady = true;
                }
                break;
            }
            if (WaitForSingleObject(pi.hProcess, 10) != WAIT_TIMEOUT) break;
        }
        if (pipe == INVALID_HANDLE_VALUE || !pipe) {
            SetError(L"无法连接远程 sidecar 管道");
            return false;
        }
        std::vector<uint8_t> hello;
        PutU32(hello, kProtoVersion);
        PutU32(hello, kMaxFrame);
        if (!Send(frameHello, 0, std::string(hello.begin(), hello.end()))) {
            SetError(L"远程 sidecar 握手写入失败");
            return false;
        }
        RawFrame reply;
        if (!ReadRaw(pipe, reply) || reply.type != frameWelcome || reply.payload.size() != 8 ||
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
            if (!ReadRaw(pipe, frame)) {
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
        while (true) {
            RawFrame frame;
            if (!ReadRaw(pipe, frame, cancelEvent, static_cast<uint32_t>(cmd.ticket))) {
                result.error = L"远程 sidecar 连接已断开";
                PushListing(std::move(result));
                return;
            }
            if (frame.req != static_cast<uint32_t>(cmd.ticket)) continue;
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
                        entry->modified = UnixToFileTime(static_cast<int64_t>(item.NumberOf("modTime")));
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
            result.error = L"此文件名无法保存在 Windows 上";
            PushGitHubDownload(std::move(result));
            return;
        }
        std::error_code ec;
        const std::filesystem::path directory(cmd.destination);
        if (!std::filesystem::is_directory(directory, ec)) {
            result.error = L"本地目标目录不可用";
            PushGitHubDownload(std::move(result));
            return;
        }
        const auto final = directory / leaf;
        if (std::filesystem::exists(final, ec)) {
            result.error = L"目标文件已存在：" + final.wstring();
            PushGitHubDownload(std::move(result));
            return;
        }
        const auto part = directory / (L".filedeck-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                                       std::to_wstring(cmd.ticket) + L".part");
        HANDLE output = CreateFileW(part.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (output == INVALID_HANDLE_VALUE) {
            result.error = L"无法创建本地目标文件";
            PushGitHubDownload(std::move(result));
            return;
        }
        auto cleanup = [&] {
            if (output != INVALID_HANDLE_VALUE) CloseHandle(output);
            std::filesystem::remove(part, ec);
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
        while (true) {
            RawFrame frame;
            if (!ReadRaw(pipe, frame)) {
                cleanup();
                result.error = L"远程 sidecar 连接已断开";
                PushGitHubDownload(std::move(result));
                return;
            }
            if (frame.req != static_cast<uint32_t>(cmd.ticket)) continue;
            if (frame.type == frameGitHubDownloadChunk) {
                if (frame.payload.empty()) {
                    cleanup();
                    result.error = L"GitHub 下载数据块为空";
                    PushGitHubDownload(std::move(result));
                    return;
                }
                const auto size = static_cast<DWORD>(frame.payload.size() - 1);
                DWORD written = 0;
                if (size && (!WriteFile(output, frame.payload.data() + 1, size, &written, nullptr) || written != size)) {
                    Send(frameCancel, frame.req, "{\"reqId\":" + std::to_string(frame.req) + "}");
                    cleanup();
                    result.error = L"写入本地文件失败";
                    PushGitHubDownload(std::move(result));
                    return;
                }
                if ((static_cast<unsigned char>(frame.payload.front()) & 1) != 0) {
                    const bool flushed = FlushFileBuffers(output) != FALSE;
                    CloseHandle(output);
                    output = INVALID_HANDLE_VALUE;
                    if (!flushed || !MoveFileW(part.c_str(), final.c_str())) {
                        cleanup();
                        result.error = L"完成下载时无法写入目标文件";
                        PushGitHubDownload(std::move(result));
                        return;
                    }
                    result.destination = final.wstring();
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
                    if (!ReadRaw(pipe, frame)) break;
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
        bool startAttempted = false;
        bool startOk = false;
        const auto ensureStarted = [&]() {
            if (startOk) return true;
            if (startAttempted) return false;
            startAttempted = true;
            startOk = StartSidecar();
            if (!startOk) CloseHandles();
            return startOk;
        };
        while (true) {
            Command cmd;
            {
                std::unique_lock lock(cmdMutex);
                cmdCv.wait(lock, [this] { return stopping || !commands.empty(); });
                if (stopping) break;
                cmd = std::move(commands.front());
                commands.pop_front();
                activeList = cmd.kind == Command::List || cmd.kind == Command::GitHubList ? cmd.ticket : 0;
                if (cancelEvent) ResetEvent(cancelEvent);
            }
            switch (cmd.kind) {
            case Command::Stop: return;
            case Command::Warmup: ensureStarted(); break;
            case Command::Connect:
                ensureStarted();
                HandleConnect(cmd);
                break;
            case Command::List:
            case Command::GitHubList:
                ensureStarted();
                HandleList(cmd);
                break;
            case Command::GitHubDownload:
                ensureStarted();
                HandleGitHubDownload(cmd);
                break;
            case Command::Disconnect: HandleDisconnect(cmd); break;
            }
        }
        CloseHandles();
    }

    void CloseHandles() {
        {
            std::lock_guard lock(writeMutex);
            pipeReady = false;
            if (pipe && pipe != INVALID_HANDLE_VALUE) CloseHandle(pipe);
            pipe = nullptr;
        }
        std::lock_guard lock(processMutex);
        if (process) {
            if (WaitForSingleObject(process, 1500) != WAIT_OBJECT_0) TerminateProcess(process, 0);
            CloseHandle(process);
            process = nullptr;
        }
    }

    std::function<void()> notify;
    HANDLE pipe = nullptr;
    HANDLE process = nullptr;
    mutable std::mutex writeMutex;
    std::mutex processMutex;
    bool pipeReady = false;
    std::wstring pipeName;

    std::thread worker;
    std::once_flag workerOnce;
    std::mutex cmdMutex;
    std::condition_variable cmdCv;
    std::deque<Command> commands;
    HANDLE cancelEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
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
    impl_->Warmup();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(0, timeoutMs));
    while (std::chrono::steady_clock::now() < deadline) {
        if (Ready()) return true;
        if (!LastError().empty()) return false;
        Sleep(10);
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
    impl_->EnsureWorker();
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
    impl_->EnsureWorker();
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
