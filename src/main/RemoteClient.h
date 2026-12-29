#pragma once

#include "main/LocalDirectory.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace filedeck {

struct RemoteConnection {
    uint32_t id = 0;   // 0 表示一次失败的连接事件
    int port = 22;
    std::wstring host;
    std::wstring user;
    std::wstring home;
    std::wstring target;   // user@host[:port]
    std::wstring error;
};

struct RemoteListResult {
    uint64_t ticket = 0;
    uint32_t connId = 0;
    std::wstring path;
    std::vector<Row> rows;
    std::shared_ptr<const FilePreview> preview;
    std::wstring detail;
    std::wstring error;
    bool cancelled = false;
    bool complete = false;
};

struct GitHubDownloadResult {
    uint64_t ticket = 0;
    std::wstring source;
    std::wstring destination;
    std::wstring error;
    bool complete = false;
};

// 与 Go sidecar 的命名管道客户端：后台线程阻塞读写，UI 线程只入队和取结果。
class RemoteClient {
public:
    explicit RemoteClient(std::function<void()> notify);
    ~RemoteClient();
    RemoteClient(const RemoteClient&) = delete;
    RemoteClient& operator=(const RemoteClient&) = delete;

    bool Ready() const;
    bool WaitReady(int timeoutMs) const;
    std::wstring LastError() const;

    uint32_t Connect(const std::wstring& host, int port, const std::wstring& user, const std::wstring& password);
    void Disconnect(uint32_t connId);
    uint64_t List(uint32_t connId, const std::wstring& remotePath, const std::wstring& displayPath);
    void CancelList(uint64_t ticket);
    uint64_t GitHubList(const std::wstring& path);
    uint64_t GitHubDownload(const std::wstring& path, const std::wstring& directory);

    std::vector<RemoteConnection> Connections() const;
    std::vector<RemoteConnection> TakeEvents();
    std::vector<RemoteListResult> TakeListings();
    std::vector<GitHubDownloadResult> TakeGitHubDownloads();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}
