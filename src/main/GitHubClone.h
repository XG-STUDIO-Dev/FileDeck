#pragma once

#include <functional>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

namespace filedeck {

struct CloneRequest {
    std::wstring repository;
    std::wstring directory;
    bool mirrors = true;
};

struct CloneUpdate {
    std::wstring message;
    std::wstring path;
    bool finished = false;
    bool unverified = false;
    std::wstring measurements;
    int percent = -1;
};

using CloneReport = std::function<void(CloneUpdate)>;
void CloneGitHub(const CloneRequest& request, std::stop_token stop, const CloneReport& report);

class CloneTask {
public:
    void Start(CloneRequest request, std::function<void()> notify);
    void Cancel() { worker_.request_stop(); }
    std::optional<CloneUpdate> Take();

private:
    std::mutex mutex_;
    std::optional<CloneUpdate> latest_;
    std::jthread worker_;
};

namespace clone_detail {
struct Source {
    std::wstring label;
    std::string url;
};
// 测试可替换传输端点；生产入口只从仓库名生成固定的 HTTPS 地址。
CloneUpdate CloneFromSources(const CloneRequest& request, const std::vector<Source>& sources,
                             std::stop_token stop, const CloneReport& report);
}

}
