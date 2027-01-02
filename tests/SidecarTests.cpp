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

#include "sidecar/SidecarJson.h"
#include "sidecar/SidecarProtocol.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace filedeck::sidecar;

void Check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

std::string Utf8(const std::wstring& wide) { return Utf8FromWide(wide); }
std::wstring Wide(const std::string& utf8) { return WideFromUtf8(utf8); }

struct Frame {
    uint32_t type = 0;
    uint32_t req = 0;
    std::string payload;
};

uint32_t Le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

void PutLe32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
}

std::string Base64Encode(const std::string& data) {
    static constexpr char table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((data.size() + 2) / 3 * 4);
    size_t i = 0;
    while (i + 3 <= data.size()) {
        const uint32_t v = (static_cast<uint8_t>(data[i]) << 16) | (static_cast<uint8_t>(data[i + 1]) << 8) |
                           static_cast<uint8_t>(data[i + 2]);
        out.push_back(table[(v >> 18) & 63]);
        out.push_back(table[(v >> 12) & 63]);
        out.push_back(table[(v >> 6) & 63]);
        out.push_back(table[v & 63]);
        i += 3;
    }
    if (i + 1 == data.size()) {
        const uint32_t v = static_cast<uint8_t>(data[i]) << 16;
        out.push_back(table[(v >> 18) & 63]);
        out.push_back(table[(v >> 12) & 63]);
        out += "==";
    } else if (i + 2 == data.size()) {
        const uint32_t v = (static_cast<uint8_t>(data[i]) << 16) | (static_cast<uint8_t>(data[i + 1]) << 8);
        out.push_back(table[(v >> 18) & 63]);
        out.push_back(table[(v >> 12) & 63]);
        out.push_back(table[(v >> 6) & 63]);
        out.push_back('=');
    }
    return out;
}

class PipeClient {
public:
    ~PipeClient() { Close(); }
    bool Connect(const std::string& name, int timeoutMs) {
        const std::wstring path = L"\\\\.\\pipe\\" + Wide(name);
        const ULONGLONG deadline = GetTickCount64() + timeoutMs;
        while (GetTickCount64() < deadline) {
            pipe_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            if (pipe_ != INVALID_HANDLE_VALUE) return true;
            if (GetLastError() == ERROR_PIPE_BUSY) WaitNamedPipeW(path.c_str(), 100);
            else Sleep(10);
        }
        return false;
    }
    void Close() {
        if (pipe_ != INVALID_HANDLE_VALUE) {
            CloseHandle(pipe_);
            pipe_ = INVALID_HANDLE_VALUE;
        }
    }
    bool Send(uint32_t type, uint32_t req, std::string_view payload) {
        if (payload.size() > kMaxFrameSize) return false;
        uint8_t header[12];
        PutLe32(header, static_cast<uint32_t>(payload.size()));
        PutLe32(header + 4, type);
        PutLe32(header + 8, req);
        return Write(header, sizeof(header)) && (payload.empty() || Write(payload.data(), payload.size()));
    }
    bool Recv(Frame& frame, int timeoutMs) {
        uint8_t header[12];
        if (!ReadExact(header, sizeof(header), timeoutMs)) return false;
        const uint32_t size = Le32(header);
        if (size > kMaxFrameSize) return false;
        frame.type = Le32(header + 4);
        frame.req = Le32(header + 8);
        frame.payload.resize(size);
        return size == 0 || ReadExact(frame.payload.data(), size, timeoutMs);
    }

private:
    bool Write(const void* data, size_t size) {
        const auto* bytes = static_cast<const uint8_t*>(data);
        while (size > 0) {
            DWORD written = 0;
            if (!WriteFile(pipe_, bytes, static_cast<DWORD>(size), &written, nullptr) || written == 0) return false;
            bytes += written;
            size -= written;
        }
        return true;
    }
    bool ReadExact(void* data, size_t size, int timeoutMs) {
        auto* bytes = static_cast<uint8_t*>(data);
        const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(timeoutMs);
        while (size > 0) {
            DWORD available = 0;
            if (!PeekNamedPipe(pipe_, nullptr, 0, nullptr, &available, nullptr)) return false;
            if (available == 0) {
                if (GetTickCount64() >= deadline) return false;
                Sleep(2);
                continue;
            }
            DWORD read = 0;
            const DWORD want = static_cast<DWORD>(std::min<size_t>(size, available));
            if (!ReadFile(pipe_, bytes, want, &read, nullptr) || read == 0) return false;
            bytes += read;
            size -= read;
        }
        return true;
    }
    HANDLE pipe_ = INVALID_HANDLE_VALUE;
};

struct SidecarProcess {
    PROCESS_INFORMATION info{};
    std::string pipeName;
    std::string logPath;
    bool started = false;

    ~SidecarProcess() { Stop(); }

    bool Start(const std::string& exe, const std::string& name) {
        pipeName = name;
        wchar_t tempPath[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tempPath);
        logPath = Utf8(std::wstring(tempPath) + L"filedeck-sidecar-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                       std::to_wstring(GetTickCount64()) + L".log");
        std::wstring command = L"\"" + Wide(exe) + L"\" --pipe " + Wide(pipeName) + L" --log " + Wide(logPath);
        std::vector<wchar_t> mutableCommand(command.begin(), command.end());
        mutableCommand.push_back(L'\0');
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        if (!CreateProcessW(nullptr, mutableCommand.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
                            &startup, &info))
            return false;
        started = true;
        return true;
    }

    bool WaitExit(DWORD timeoutMs, DWORD* exitCode = nullptr) {
        if (!started) return true;
        const DWORD wait = WaitForSingleObject(info.hProcess, timeoutMs);
        if (wait == WAIT_TIMEOUT) return false;
        if (exitCode) GetExitCodeProcess(info.hProcess, exitCode);
        return true;
    }

    void Stop() {
        if (!started) return;
        if (WaitForSingleObject(info.hProcess, 1500) == WAIT_TIMEOUT) {
            TerminateProcess(info.hProcess, 99);
            WaitForSingleObject(info.hProcess, 2000);
        }
        CloseHandle(info.hThread);
        CloseHandle(info.hProcess);
        started = false;
        CloseHandle(info.hThread);
        CloseHandle(info.hProcess);
        started = false;
        if (!logPath.empty()) DeleteFileW(Wide(logPath).c_str());
    }
};

struct HttpRequest {
    std::string method;
    std::string target;
    std::string path;
    std::string query;
    std::map<std::string, std::string> headers;

    std::string Header(const std::string& name) const {
        const auto it = headers.find(name);
        return it == headers.end() ? std::string() : it->second;
    }
    std::string Query(const std::string& name) const {
        size_t start = 0;
        while (start <= query.size()) {
            const size_t amp = query.find('&', start);
            const size_t end = amp == std::string::npos ? query.size() : amp;
            const std::string part = query.substr(start, end - start);
            const size_t eq = part.find('=');
            if ((eq == std::string::npos ? part : part.substr(0, eq)) == name)
                return eq == std::string::npos ? std::string() : part.substr(eq + 1);
            if (amp == std::string::npos) break;
            start = amp + 1;
        }
        return {};
    }
};

struct HttpResponseSpec {
    int status = 200;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
};

std::string PercentDecodePath(const std::string& raw) {
    std::string out;
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '%' && i + 2 < raw.size()) {
            const int hi = HexValue(raw[i + 1]);
            const int lo = HexValue(raw[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(raw[i]);
    }
    return out;
}

class MockGitHubServer {
public:
    static constexpr const char* Sha = "0123456789abcdef0123456789abcdef01234567";

    MockGitHubServer() {
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);
        listen_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listen_ == INVALID_SOCKET) throw std::runtime_error("mock listen socket");
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (bind(listen_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR)
            throw std::runtime_error("mock bind");
        if (listen(listen_, 16) == SOCKET_ERROR) throw std::runtime_error("mock listen");
        int len = sizeof(addr);
        getsockname(listen_, reinterpret_cast<sockaddr*>(&addr), &len);
        port_ = ntohs(addr.sin_port);
        large_.assign(128u * 1024 - 1, 'a');
        large_ += "文档";
        invalidUtf8_.assign(128u * 1024 + 1, '\x80');
        thread_ = std::thread([this] { AcceptLoop(); });
    }
    ~MockGitHubServer() {
        stop_ = true;
        closesocket(listen_);
        if (thread_.joinable()) thread_.join();
    }
    int port() const { return port_; }
    std::atomic<int> errors{0};
    std::atomic<bool> pendingSeen{false};

private:
    void AcceptLoop() {
        while (!stop_) {
            fd_set readSet;
            FD_ZERO(&readSet);
            FD_SET(listen_, &readSet);
            timeval tv{};
            tv.tv_sec = 0;
            tv.tv_usec = 50000;
            const int selected = select(0, &readSet, nullptr, nullptr, &tv);
            if (selected <= 0) continue;
            SOCKET client = accept(listen_, nullptr, nullptr);
            if (client == INVALID_SOCKET) continue;
            HandleConnection(client);
            closesocket(client);
        }
    }

    static bool SendAll(SOCKET sock, const std::string& data) {
        size_t offset = 0;
        while (offset < data.size()) {
            const int sent = send(sock, data.data() + offset, static_cast<int>(data.size() - offset), 0);
            if (sent <= 0) return false;
            offset += static_cast<size_t>(sent);
        }
        return true;
    }

    void HandleConnection(SOCKET client) {
        std::string raw;
        char buffer[4096];
        while (raw.find("\r\n\r\n") == std::string::npos && raw.size() < (64u << 10)) {
            const int got = recv(client, buffer, sizeof(buffer), 0);
            if (got <= 0) return;
            raw.append(buffer, static_cast<size_t>(got));
        }
        const size_t headerEnd = raw.find("\r\n\r\n");
        if (headerEnd == std::string::npos) return;
        const std::string head = raw.substr(0, headerEnd);
        HttpRequest request;
        const size_t lineEnd = head.find("\r\n");
        const std::string requestLine = head.substr(0, lineEnd);
        const size_t sp1 = requestLine.find(' ');
        const size_t sp2 = requestLine.find(' ', sp1 + 1);
        request.method = requestLine.substr(0, sp1);
        request.target = requestLine.substr(sp1 + 1, sp2 - sp1 - 1);
        const size_t question = request.target.find('?');
        const std::string rawPath = request.target.substr(0, question);
        request.path = PercentDecodePath(rawPath);
        request.query = question == std::string::npos ? std::string() : request.target.substr(question + 1);
        size_t lineStart = lineEnd == std::string::npos ? head.size() : lineEnd + 2;
        while (lineStart < head.size()) {
            const size_t next = head.find("\r\n", lineStart);
            const size_t end = next == std::string::npos ? head.size() : next;
            const std::string line = head.substr(lineStart, end - lineStart);
            const size_t colon = line.find(':');
            if (colon != std::string::npos) {
                std::string key = line.substr(0, colon);
                std::transform(key.begin(), key.end(), key.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                std::string value = line.substr(colon + 1);
                while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.erase(value.begin());
                while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.pop_back();
                request.headers[key] = value;
            }
            if (next == std::string::npos) break;
            lineStart = next + 2;
        }
        const HttpResponseSpec response = Handle(request, client);
        if (stop_) return;
        std::string header = "HTTP/1.1 " + std::to_string(response.status) + " OK\r\n";
        bool hasLength = false;
        bool hasConnection = false;
        for (const auto& [key, value] : response.headers) {
            if (_stricmp(key.c_str(), "Content-Length") == 0) hasLength = true;
            if (_stricmp(key.c_str(), "Connection") == 0) hasConnection = true;
            header += key + ": " + value + "\r\n";
        }
        if (!hasLength) header += "Content-Length: " + std::to_string(response.body.size()) + "\r\n";
        if (!hasConnection) header += "Connection: close\r\n";
        header += "\r\n";
        if (SendAll(client, header) && !response.body.empty()) SendAll(client, response.body);
    }

    std::string Base64Json(const std::string& data, size_t size) const {
        return "{\"type\":\"file\",\"size\":" + std::to_string(size) +
               ",\"encoding\":\"base64\",\"content\":\"" + Base64Encode(data) + "\"}";
    }

    HttpResponseSpec JsonBody(const std::string& body) {
        HttpResponseSpec response;
        response.headers.push_back({"Content-Type", "application/json"});
        response.body = body;
        return response;
    }

    HttpResponseSpec Handle(const HttpRequest& request, SOCKET client) {
        using std::string;
        const string path = request.path;
        const string accept = request.Header("accept");
        if (path.find("/contents") != string::npos && request.Query("ref") != Sha) {
            ++errors;
        }
        if (path == "/repos/acme/demo") return JsonBody("{\"default_branch\":\"main\"}");
        if (path == "/repos/acme/demo/commits/main") {
            if (accept != "application/vnd.github.sha") ++errors;
            HttpResponseSpec response;
            response.body = string(Sha) + "\n";
            return response;
        }
        if (path == "/repos/acme/demo/commits/feature/main") {
            if (accept != "application/vnd.github.sha") ++errors;
            HttpResponseSpec response;
            response.body = Sha;
            return response;
        }
        if (path == "/repos/acme/demo/contents") {
            if (accept != "application/vnd.github.object+json") ++errors;
            return JsonBody("{\"type\":\"dir\",\"entries\":[{\"name\":\"src\",\"type\":\"dir\",\"size\":0},"
                            "{\"name\":\"README.md\",\"type\":\"file\",\"size\":12}]}");
        }
        if (path == "/repos/acme/demo/contents/src") {
            return JsonBody("[{\"name\":\"main.go\",\"type\":\"file\",\"size\":17}]");
        }
        if (path == "/repos/acme/demo/contents/src/main.go") {
            if (accept.find("raw") != string::npos) {
                HttpResponseSpec response;
                response.body = "hello from GitHub";
                return response;
            }
            return JsonBody(Base64Json("hello from GitHub", 17));
        }
        if (path.find("/repos/acme/demo/contents/") == 0) {
            const string rest = path.substr(string("/repos/acme/demo/contents/").size());
            if (rest == "中é%20#.md") {
                const string data = "\xEF\xBB\xBF" "中文\r\n# README";
                return JsonBody(Base64Json(data, data.size()));
            }
            if (rest == "empty") return JsonBody("{\"type\":\"file\",\"size\":0}");
            if (rest == "binary") return JsonBody("{\"type\":\"file\",\"size\":2,\"encoding\":\"base64\",\"content\":\"AAA=\"}");
            if (rest == "invalid-utf8") return JsonBody(Base64Json(invalidUtf8_, 128u * 1024 + 1));
            if (rest == "link") return JsonBody("{\"type\":\"symlink\",\"size\":12}");
            if (rest == "large") {
                if (accept.find("raw") != string::npos) {
                    HttpResponseSpec response;
                    response.body = large_;
                    return response;
                }
                return JsonBody("{\"type\":\"file\",\"size\":" + std::to_string(large_.size()) +
                                ",\"encoding\":\"none\"}");
            }
            if (rest == "limited") {
                HttpResponseSpec response;
                response.status = 403;
                response.headers.push_back({"X-RateLimit-Remaining", "0"});
                response.headers.push_back({"X-RateLimit-Reset", std::to_string(time(nullptr) + 60)});
                return response;
            }
            if (rest == "interrupted") {
                HttpResponseSpec response;
                response.headers.push_back({"Content-Length", "256"});
                response.body = "short";
                return response;
            }
            if (rest == "pointer") {
                HttpResponseSpec response;
                response.body = "version https://git-lfs.github.com/spec/v1\n";
                return response;
            }
            if (rest == "pending") {
                pendingSeen = true;
                for (int i = 0; i < 100 && !stop_; ++i) {
                    fd_set readSet;
                    FD_ZERO(&readSet);
                    FD_SET(client, &readSet);
                    timeval tv{};
                    tv.tv_usec = 50000;
                    if (select(0, &readSet, nullptr, nullptr, &tv) > 0) {
                        char c;
                        if (recv(client, &c, 1, MSG_PEEK) <= 0) break;
                    }
                }
                return HttpResponseSpec{};
            }
            if (rest == "README") return JsonBody(Base64Json("ok", 2));
        }
        if (path == "/repos/acme/many/contents") {
            std::string body = "[";
            for (int i = 0; i < 1000; ++i) {
                if (i) body.push_back(',');
                body += "{\"name\":\"file" + std::to_string(i) + "\",\"type\":\"file\",\"size\":0}";
            }
            body.push_back(']');
            return JsonBody(body);
        }
        HttpResponseSpec response;
        response.status = 404;
        response.body = "{\"message\":\"Not Found\"}";
        return response;
    }

    SOCKET listen_ = INVALID_SOCKET;
    int port_ = 0;
    std::atomic<bool> stop_{false};
    std::thread thread_;
    std::string large_;
    std::string invalidUtf8_;
};

uint32_t NextReq(PipeClient& client, SidecarProcess& process, SidecarProcess* = nullptr) {
    static uint32_t req = 10;
    (void)client;
    (void)process;
    return ++req;
}

void TestCliExitCodes(const std::string& exe) {
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION info{};
    std::wstring command = L"\"" + Wide(exe) + L"\"";
    std::vector<wchar_t> mutableCommand(command.begin(), command.end());
    mutableCommand.push_back(L'\0');
    Check(CreateProcessW(nullptr, mutableCommand.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
                         &startup, &info),
          "launch sidecar without pipe");
    WaitForSingleObject(info.hProcess, 5000);
    DWORD code = 0;
    GetExitCodeProcess(info.hProcess, &code);
    CloseHandle(info.hThread);
    CloseHandle(info.hProcess);
    Check(code == 2, "missing --pipe exits with 2");
}

void TestHandshake(const std::string& exe) {
    {
        SidecarProcess process;
        Check(process.Start(exe, "filedeck-test-hello-" + std::to_string(GetCurrentProcessId()) + "-" +
                                     std::to_string(GetTickCount64())),
              "start sidecar for handshake");
        PipeClient client;
        Check(client.Connect(process.pipeName, 5000), "connect sidecar pipe");
        std::string hello(8, '\0');
        uint8_t version[8];
        PutLe32(version, 2);
        PutLe32(version + 4, 1 << 20);
        Check(client.Send(FrameHello, 7, std::string_view(reinterpret_cast<char*>(version), 8)), "send bad hello");
        Frame frame;
        Check(client.Recv(frame, 3000), "recv handshake error");
        Check(frame.type == FrameError && frame.req == 7, "handshake error frame");
        Json json;
        Check(ParseJson(frame.payload, json), "handshake error json");
        Check(json.StringOf("code") == "version_mismatch", "version mismatch code");
        client.Close();
        Check(process.WaitExit(3000), "sidecar exits after handshake failure");
    }
    {
        SidecarProcess process;
        Check(process.Start(exe, "filedeck-test-badhello-" + std::to_string(GetCurrentProcessId()) + "-" +
                                     std::to_string(GetTickCount64())),
              "start sidecar for bad hello");
        PipeClient client;
        Check(client.Connect(process.pipeName, 5000), "connect sidecar pipe again");
        Check(client.Send(FrameList, 9, "{}"), "send non-hello frame");
        Frame frame;
        Check(client.Recv(frame, 3000), "recv bad hello error");
        Json json;
        Check(frame.type == FrameError && ParseJson(frame.payload, json) && json.StringOf("code") == "handshake",
              "hello required error");
        client.Close();
        Check(process.WaitExit(3000), "sidecar exits after bad hello");
    }
}

void ConnectProcess(const std::string& exe, SidecarProcess& process, PipeClient& client) {
    Check(process.Start(exe, "filedeck-test-gh-" + std::to_string(GetCurrentProcessId()) + "-" +
                                std::to_string(GetTickCount64())),
          "start sidecar");
    Check(client.Connect(process.pipeName, 5000), "connect pipe");
    uint8_t hello[8];
    PutLe32(hello, kProtoVersion);
    PutLe32(hello + 4, kMaxFrameSize);
    Check(client.Send(FrameHello, 1, std::string_view(reinterpret_cast<char*>(hello), 8)), "send hello");
    Frame welcome;
    Check(client.Recv(welcome, 3000) && welcome.type == FrameWelcome && welcome.payload.size() == 8,
          "welcome frame");
    Check(Le32(reinterpret_cast<const uint8_t*>(welcome.payload.data())) == kProtoVersion, "welcome version");
}

Frame SendGitHubListAndReadUntilDone(PipeClient& client, uint32_t req, const std::string& location,
                                     std::vector<Json>* entries, Json* finalObject) {
    const std::string payload = "{\"location\":" + JsonQuote(location) + "}";
    Check(client.Send(FrameGitHubList, req, payload), "send github list");
    for (;;) {
        Frame frame;
        Check(client.Recv(frame, 5000), "recv github chunk");
        Check(frame.req == req, "github reply req");
        if (frame.type == FrameError) return frame;
        Check(frame.type == FrameGitHubListChunk, "github chunk type");
        Json json;
        Check(ParseJson(frame.payload, json) && json.type == Json::Type::Object, "github chunk json");
        if (entries) {
            if (const auto* items = json.Find("entries"); items && items->type == Json::Type::Array) {
                for (const auto& item : items->items) {
                    entries->push_back(item);
                    Check(item.Find("dir") != nullptr, "github entry fields");
                }
            }
        }
        if (json.BoolOf("done")) {
            if (finalObject) *finalObject = json;
            return frame;
        }
    }
}

void TestGitHub(const std::string& exe) {
    MockGitHubServer server;
    _putenv_s("FILEDECK_GITHUB_API", ("http://127.0.0.1:" + std::to_string(server.port())).c_str());
    SidecarProcess process;
    PipeClient client;
    ConnectProcess(exe, process, client);

    uint32_t req = 100;
    std::vector<Json> entries;
    Json final;
    Frame result = SendGitHubListAndReadUntilDone(client, ++req, "github://acme/demo", &entries, &final);
    Check(result.type == FrameGitHubListChunk && entries.size() == 2 && final.StringOf("detail").find("acme/demo") !=
                                                                        std::string::npos &&
              final.StringOf("path") == std::string("github://acme/demo@") + MockGitHubServer::Sha &&
              !final.BoolOf("truncated") && final.Find("preview") == nullptr,
          "github root list");
    entries.clear();
    result = SendGitHubListAndReadUntilDone(client, ++req,
                                            std::string("github://acme/demo@") + MockGitHubServer::Sha + "/src",
                                            &entries, &final);
    Check(entries.size() == 1 && entries[0].StringOf("name") == "main.go", "github subdir list");
    entries.clear();
    result = SendGitHubListAndReadUntilDone(client, ++req,
                                            std::string("github://acme/demo@") + MockGitHubServer::Sha + "/src/main.go",
                                            &entries, &final);
    const Json* preview = final.Find("preview");
    Check(preview && preview->StringOf("text") == "hello from GitHub" && preview->BoolOf("downloadable") &&
              !preview->BoolOf("truncated"),
          "github base64 preview");

    // Feature ref resolves through commits; escaped path round-trips to decoded path.
    entries.clear();
    result = SendGitHubListAndReadUntilDone(
        client, ++req, "github://acme/demo@feature%2Fmain/%E4%B8%AD%C3%A9%2520%23.md", &entries, &final);
    preview = final.Find("preview");
    Check(preview && preview->StringOf("text") == "中文\r\n# README", "github escaped path preview");

    auto previewFor = [&](const std::string& suffix) -> Json {
        std::vector<Json> unused;
        Json f;
        const std::string location = std::string("github://acme/demo@") + MockGitHubServer::Sha + suffix;
        const Frame r = SendGitHubListAndReadUntilDone(client, ++req, location, &unused, &f);
        Check(r.type == FrameGitHubListChunk, "preview request ok");
        const Json* p = f.Find("preview");
        Check(p != nullptr, "preview present");
        return *p;
    };
    const std::string shaRoot = std::string("github://acme/demo@") + MockGitHubServer::Sha;
    Json p = previewFor("/empty");
    Check(!p.StringOf("notice").empty(), "empty preview notice");
    p = previewFor("/binary");
    Check(!p.StringOf("notice").empty(), "binary preview notice");
    p = previewFor("/invalid-utf8");
    Check(!p.StringOf("notice").empty(), "invalid utf8 preview notice");
    p = previewFor("/link");
    Check(!p.BoolOf("downloadable") && !p.StringOf("notice").empty(), "symlink preview");
    p = previewFor("/large");
    Check(p.BoolOf("truncated") && p.BoolOf("downloadable"), "large preview truncated");
    std::string expectedLarge(128u * 1024 - 1, 'a');
    Check(p.StringOf("text") == expectedLarge, "large preview UTF-8 boundary");

    auto listError = [&](const std::string& location) -> std::string {
        const std::vector<Json> unused;
        Frame r = SendGitHubListAndReadUntilDone(client, ++req, location, nullptr, nullptr);
        Check(r.type == FrameError, "expected list error");
        Json json;
        Check(ParseJson(r.payload, json), "list error json");
        return json.StringOf("message");
    };
    Check(listError(shaRoot + "/limited").find("限流") != std::string::npos, "rate limit message");
    Check(listError(shaRoot + "/missing").find("未找到") != std::string::npos, "missing message");
    Check(listError("github://foo@bar/repo").find("路径") != std::string::npos, "invalid location");
    Check(listError(shaRoot + "/%2e%2e").find("路径") != std::string::npos, "invalid path segment");

    // Download success.
    {
        const std::string payload = "{\"location\":" + JsonQuote(shaRoot + "/src/main.go") + "}";
        Check(client.Send(FrameGitHubDownload, ++req, payload), "send github download");
        std::string data;
        bool eof = false;
        while (!eof) {
            Frame frame;
            Check(client.Recv(frame, 5000), "recv github download chunk");
            Check(frame.req == req && frame.type == FrameGitHubDownloadChunk && !frame.payload.empty(),
                  "github download frame");
            const uint8_t flags = static_cast<uint8_t>(frame.payload[0]);
            data.append(frame.payload.data() + 1, frame.payload.size() - 1);
            eof = (flags & 1) != 0;
        }
        Check(data == "hello from GitHub", "github download bytes");
    }
    auto downloadError = [&](const std::string& suffix) -> std::string {
        const std::string payload = "{\"location\":" + JsonQuote(shaRoot + suffix) + "}";
        const uint32_t dlReq = ++req;
        Check(client.Send(FrameGitHubDownload, dlReq, payload), "send failing github download");
        for (;;) {
            Frame frame;
            Check(client.Recv(frame, 5000), "recv failing download");
            Check(frame.req == dlReq, "download error req");
            if (frame.type == FrameError) {
                Json json;
                Check(ParseJson(frame.payload, json), "download error json");
                return json.StringOf("message");
            }
            Check(frame.type == FrameGitHubDownloadChunk, "download chunk");
            Check(frame.payload.empty() || (static_cast<uint8_t>(frame.payload[0]) & 1) == 0,
                  "interrupted download must not report EOF");
        }
    };
    Check(downloadError("/interrupted").find("GitHub") != std::string::npos, "interrupted download fails");
    Check(downloadError("/pointer").find("LFS") != std::string::npos, "LFS pointer rejected");

    // 1000 entries, batches bounded, truncation warning.
    {
        std::vector<Json> many;
        Frame r = SendGitHubListAndReadUntilDone(client, ++req,
                                                 std::string("github://acme/many@") + MockGitHubServer::Sha, &many,
                                                 &final);
        Check(r.type == FrameGitHubListChunk && many.size() == 1000 && final.BoolOf("truncated"),
              "github 1000 entries truncation");
    }

    // Pending request cancellation.
    {
        server.pendingSeen = false;
        const uint32_t cancelReq = ++req;
        const std::string payload = "{\"location\":" + JsonQuote(shaRoot + "/pending") + "}";
        Check(client.Send(FrameGitHubList, cancelReq, payload), "send pending github list");
        for (int i = 0; i < 300 && !server.pendingSeen; ++i) Sleep(10);
        Check(server.pendingSeen, "pending request reached server");
        const uint32_t cancelFrameReq = ++req;
        Check(client.Send(FrameCancel, cancelFrameReq,
                          "{\"reqId\":" + std::to_string(cancelReq) + "}"),
              "send cancel");
        Frame frame;
        Check(client.Recv(frame, 3000), "recv cancel error");
        Check(frame.req == cancelReq && frame.type == FrameError, "cancel error frame");
        Json json;
        Check(ParseJson(frame.payload, json) && json.StringOf("code") == "cancelled", "cancel error code");
    }

    // Unknown frame.
    {
        Check(client.Send(9999, ++req, "{}"), "send unknown frame");
        Frame frame;
        Check(client.Recv(frame, 3000) && frame.type == FrameError, "unknown frame error");
        Json json;
        Check(ParseJson(frame.payload, json) && json.StringOf("code") == "unknown_frame", "unknown frame code");
    }

    Check(server.errors.load() == 0, "mock server header/ref checks");
    client.Close();
    Check(process.WaitExit(5000), "sidecar exits after client close");
    _putenv_s("FILEDECK_GITHUB_API", "");
}

void TestSftpLive(const std::string& exe) {
    const char* portText = std::getenv("FILEDECK_SFTP_TEST_PORT");
    const char* keyPath = std::getenv("FILEDECK_SFTP_TEST_KEY");
    const char* rootPath = std::getenv("FILEDECK_SFTP_TEST_ROOT");
    if (!portText || !*portText || !keyPath || !*keyPath || !rootPath || !*rootPath) return;
    const char* userText = std::getenv("FILEDECK_SFTP_TEST_USER");
    const std::string user = userText && *userText ? userText : "Administrator";

    SidecarProcess process;
    PipeClient client;
    ConnectProcess(exe, process, client);

    uint32_t req = 500;
    const std::string connectPayload =
        "{\"host\":\"127.0.0.1\",\"port\":" + std::to_string(std::atoi(portText)) + ",\"user\":" +
        JsonQuote(user) + ",\"password\":\"\",\"keyPath\":" + JsonQuote(keyPath) + ",\"passphrase\":\"\"}";
    Check(client.Send(FrameConnect, ++req, connectPayload), "send sftp connect");
    Frame frame;
    Check(client.Recv(frame, 15000), "recv sftp connected");
    Check(frame.type == FrameConnected && frame.req == req, "sftp connected frame");
    Json connected;
    Check(ParseJson(frame.payload, connected), "sftp connected json");
    const uint32_t connId = static_cast<uint32_t>(connected.NumberOf("connId", 0));
    Check(connId != 0 && !connected.StringOf("home").empty(), "sftp connection fields");

    const std::string root = rootPath;
    Check(client.Send(FrameList, ++req, "{\"connId\":" + std::to_string(connId) + ",\"path\":" + JsonQuote(root) + "}"),
          "send sftp list");
    std::vector<std::string> names;
    bool sawSubDir = false;
    bool sawHello = false;
    for (;;) {
        Check(client.Recv(frame, 5000) && frame.req == req, "recv sftp list chunk");
        Check(frame.type == FrameListChunk, "sftp list chunk type");
        Json chunk;
        Check(ParseJson(frame.payload, chunk), "sftp list chunk json");
        if (const auto* entries = chunk.Find("entries"); entries && entries->type == Json::Type::Array) {
            for (const auto& entry : entries->items) {
                const std::string name = entry.StringOf("name");
                names.push_back(name);
                if (name == "sub") sawSubDir = entry.BoolOf("dir");
                if (name == "hello.txt") sawHello = true;
            }
        }
        if (chunk.BoolOf("done")) break;
    }
    Check(sawHello && sawSubDir, "sftp list entries");

    const uint32_t readStream = 700;
    Check(client.Send(FrameOpenRead, readStream,
                      "{\"connId\":" + std::to_string(connId) + ",\"path\":" + JsonQuote(root + "/hello.txt") + "}"),
          "send sftp open read");
    Check(client.Recv(frame, 5000) && frame.type == FrameOpenReadReply && frame.req == readStream,
          "sftp open read reply");
    std::string content;
    for (;;) {
        Check(client.Recv(frame, 5000) && frame.req == readStream, "recv sftp read chunk");
        Check(frame.type == FrameReadChunk, "sftp read chunk type");
        Check(!frame.payload.empty(), "sftp read chunk flags");
        const bool eof = (static_cast<uint8_t>(frame.payload[0]) & 1) != 0;
        content.append(frame.payload.substr(1));
        if (eof) break;
        uint8_t credit[4];
        PutLe32(credit, 1);
        Check(client.Send(FrameReadCredit, readStream, std::string_view(reinterpret_cast<char*>(credit), 4)),
              "send sftp read credit");
    }
    Check(content == "hello sftp sidecar", "sftp read content");

    const uint32_t writeStream = 701;
    const std::string writtenPath = root + "/sidecar-written.txt";
    Check(client.Send(FrameOpenWrite, writeStream,
                      "{\"connId\":" + std::to_string(connId) + ",\"path\":" + JsonQuote(writtenPath) + "}"),
          "send sftp open write");
    Check(client.Recv(frame, 5000) && frame.type == FrameOpenWriteReply && frame.req == writeStream,
          "sftp open write reply");
    for (uint32_t i = 0; i < kInitialCredits; ++i) {
        Check(client.Recv(frame, 5000) && frame.type == FrameWriteCredit && frame.req == writeStream,
              "sftp initial write credit");
    }
    const std::string written = "written by sidecar";
    Check(client.Send(FrameWriteChunk, writeStream, std::string(1, '\0') + written), "send sftp write chunk");
    Check(client.Send(FrameWriteChunk, writeStream, std::string(1, '\1')), "send sftp write eof");
    bool writeClosed = false;
    for (;;) {
        Check(client.Recv(frame, 5000) && frame.req == writeStream, "recv sftp write result");
        if (frame.type == FrameWriteCredit) continue;
        Check(frame.type == FrameStreamClosed, "sftp write closed");
        Json closed;
        Check(ParseJson(frame.payload, closed) && closed.StringOf("error").empty(), "sftp write error");
        writeClosed = true;
        break;
    }
    Check(writeClosed, "sftp write complete");

    Check(client.Send(FrameDisconnect, ++req, "{\"connId\":" + std::to_string(connId) + "}"), "send sftp disconnect");
    Check(client.Recv(frame, 5000) && frame.type == FrameDisconnected && frame.req == req, "sftp disconnected");
    client.Close();
    Check(process.WaitExit(5000), "sidecar exits after sftp test");
    HANDLE writtenFile = CreateFileW(Wide(writtenPath).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                     FILE_ATTRIBUTE_NORMAL, nullptr);
    Check(writtenFile != INVALID_HANDLE_VALUE, "sftp written file exists");
    char writtenData[64]{};
    DWORD writtenRead = 0;
    const BOOL writeReadOk = ReadFile(writtenFile, writtenData, sizeof(writtenData), &writtenRead, nullptr);
    CloseHandle(writtenFile);
    Check(writeReadOk && writtenRead == written.size() &&
              std::memcmp(writtenData, written.data(), written.size()) == 0,
          "sftp written content");
}

}  // namespace

int main(int argc, char** argv) {
    try {
        Check(argc >= 2, "sidecar executable argument required");
        WSADATA wsa{};
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) throw std::runtime_error("WSAStartup failed");
        const std::string exe = argv[1];
        TestCliExitCodes(exe);
        TestHandshake(exe);
        TestGitHub(exe);
        TestSftpLive(exe);
        WSACleanup();
        std::puts("sidecar tests passed");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "sidecar tests failed: %s\n", e.what());
        return 1;
    }
}
