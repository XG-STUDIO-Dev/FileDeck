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

#include "sidecar/SidecarGitHub.h"
#include "sidecar/SidecarJson.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <string_view>

namespace filedeck::sidecar {

namespace {

constexpr size_t kPreviewLimit = 128u << 10;
constexpr size_t kMaxContents = 16u << 20;
constexpr std::string_view kLfsHeader = "version https://git-lfs.github.com/spec/v1";

std::string ApiBase() {
    char* value = nullptr;
    size_t length = 0;
    if (_dupenv_s(&value, &length, "FILEDECK_GITHUB_API") == 0 && value && *value) {
        std::string base = TrimAscii(value);
        std::free(value);
        while (!base.empty() && base.back() == '/') base.pop_back();
        if (!base.empty()) return base;
    }
    return "https://api.github.com";
}

bool DecodePart(std::string_view raw, std::string& part) {
    if (!PercentDecode(raw, part)) return false;
    if (part.empty() || part == "." || part == ".." || !ValidUtf8(part) ||
        part.find('\0') != std::string::npos)
        return false;
    return true;
}

bool ContainsForbiddenRepoChar(std::string_view value) {
    return value.find_first_of("/\\?#@:") != std::string_view::npos;
}

std::string GitHubRepoUrl(const GitHubLocation& location, std::string_view suffix) {
    std::string url = ApiBase() + "/repos/" + PercentEncode(location.owner) + "/" + PercentEncode(location.repo);
    if (!suffix.empty()) {
        while (!suffix.empty() && suffix.front() == '/') suffix.remove_prefix(1);
        url += "/";
        url += suffix;
    }
    return url;
}

std::string GitHubPathUrl(const GitHubLocation& location) {
    std::string url = GitHubRepoUrl(location, "contents");
    size_t start = 0;
    while (start <= location.path.size()) {
        const size_t slash = location.path.find('/', start);
        const size_t end = slash == std::string::npos ? location.path.size() : slash;
        if (end > start) url += "/" + PercentEncode(std::string_view(location.path).substr(start, end - start));
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    return url;
}

std::string DurationText(int64_t seconds) {
    if (seconds <= 0) return "0s";
    const int64_t h = seconds / 3600;
    const int64_t m = (seconds % 3600) / 60;
    const int64_t s = seconds % 60;
    std::string out;
    if (h > 0) out += std::to_string(h) + "h";
    if (h > 0 || m > 0) out += std::to_string(m) + "m";
    out += std::to_string(s) + "s";
    return out;
}

bool OpenGitHubRequest(const std::string& url, const std::string& accept, int timeoutMs,
                       const std::shared_ptr<HttpCancel>& cancel, HttpResponse& response, std::string& error,
                       bool& cancelled) {
    if (!response.Open(url, accept, timeoutMs, cancel)) {
        if (response.error() == "cancelled" || (cancel && cancel->IsCancelled())) {
            cancelled = true;
            error = "cancelled";
        } else {
            error = "GitHub：" + response.error();
        }
        return false;
    }
    if (response.status() >= 200 && response.status() < 300) return true;
    std::string body;
    char buffer[4096];
    while (body.size() < (64u << 10)) {
        size_t got = 0;
        const auto status = response.Read(buffer, std::min<size_t>(sizeof(buffer), (64u << 10) - body.size()), got);
        if (status == HttpReadStatus::Data) {
            body.append(buffer, got);
            continue;
        }
        if (status == HttpReadStatus::Cancelled) {
            cancelled = true;
            error = "cancelled";
            return false;
        }
        break;
    }
    std::string message;
    Json parsed;
    if (ParseJson(body, parsed) && parsed.type == Json::Type::Object) message = parsed.StringOf("message");
    if (message.empty()) message = TrimAscii(body);
    if (message.empty()) message = std::to_string(response.status());
    if (response.status() == 404) message = "未找到公开仓库、版本或路径，请检查地址";
    if (response.status() == 429 ||
        (response.status() == 403 && response.Header("X-RateLimit-Remaining") == "0")) {
        const std::string reset = response.Header("X-RateLimit-Reset");
        bool haveReset = false;
        long long unixSeconds = 0;
        try {
            if (!reset.empty()) {
                size_t used = 0;
                unixSeconds = std::stoll(reset, &used);
                haveReset = used == reset.size();
            }
        } catch (...) {
            haveReset = false;
        }
        if (haveReset) {
            const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
            int64_t wait = static_cast<int64_t>(unixSeconds) - static_cast<int64_t>(now);
            if (wait < 0) wait = 0;
            message = "API 已限流，请约 " + DurationText(wait) + " 后重试";
        } else {
            message = "API 已限流，请稍后重试";
        }
    }
    error = "GitHub：" + message;
    cancelled = false;
    return false;
}

enum class BodyStatus { Ok, Error, Cancelled, TooLarge };

BodyStatus ReadBody(HttpResponse& response, size_t limit, std::string& out, std::string& error, bool& cancelled) {
    out.clear();
    char buffer[64 * 1024];
    while (true) {
        size_t got = 0;
        const auto status = response.Read(buffer, sizeof(buffer), got);
        if (status == HttpReadStatus::Data) {
            if (out.size() + got > limit) return BodyStatus::TooLarge;
            out.append(buffer, got);
            continue;
        }
        if (status == HttpReadStatus::Eof) return BodyStatus::Ok;
        if (status == HttpReadStatus::Cancelled) {
            cancelled = true;
            error = "cancelled";
            return BodyStatus::Cancelled;
        }
        error = "GitHub：" + (response.error().empty() ? "响应读取失败" : response.error());
        return BodyStatus::Error;
    }
}

bool ResolveLocation(GitHubLocation& location, const std::shared_ptr<HttpCancel>& cancel, int timeoutMs,
                     std::string& error, bool& cancelled) {
    if (IsHex40(location.ref)) return true;
    if (location.ref.empty()) {
        HttpResponse response;
        if (!OpenGitHubRequest(GitHubRepoUrl(location, ""), "application/vnd.github+json", timeoutMs, cancel,
                               response, error, cancelled))
            return false;
        std::string body;
        const auto status = ReadBody(response, 1u << 20, body, error, cancelled);
        if (status != BodyStatus::Ok) {
            if (status == BodyStatus::TooLarge) error = "GitHub：响应过大";
            return false;
        }
        Json parsed;
        if (!ParseJson(body, parsed) || parsed.type != Json::Type::Object) {
            error = "GitHub：内容响应无法解析";
            return false;
        }
        location.ref = parsed.StringOf("default_branch");
        if (location.ref.empty()) {
            error = "GitHub：找不到默认分支";
            return false;
        }
    }
    HttpResponse response;
    if (!OpenGitHubRequest(GitHubRepoUrl(location, "commits/" + PercentEncode(location.ref)),
                           "application/vnd.github.sha", timeoutMs, cancel, response, error, cancelled))
        return false;
    std::string body;
    const auto status = ReadBody(response, 256, body, error, cancelled);
    if (status != BodyStatus::Ok) {
        if (status == BodyStatus::TooLarge) error = "GitHub：找不到所选版本";
        return false;
    }
    const std::string sha = TrimAscii(body);
    if (!IsHex40(sha)) {
        error = "GitHub：找不到所选版本";
        return false;
    }
    location.ref = sha;
    return true;
}

bool FilePreview(const GitHubLocation& location, const Json& file, const std::shared_ptr<HttpCancel>& cancel,
                 int timeoutMs, GitHubPreview& preview, std::string& error, bool& cancelled) {
    preview = {};
    preview.size = static_cast<int64_t>(file.NumberOf("size", 0));
    const std::string type = file.StringOf("type");
    const std::string submodule = file.StringOf("submodule_git_url");
    if (type == "symlink" || type == "submodule" || !submodule.empty()) {
        preview.notice = "暂不支持符号链接或子模块";
        return true;
    }
    if (type != "file" || location.path.empty() || preview.size < 0) {
        error = "GitHub：文件响应无效";
        return false;
    }
    preview.downloadable = true;
    if (preview.size == 0) {
        preview.notice = "此文件为空";
        return true;
    }
    std::string data;
    const std::string encoding = file.StringOf("encoding");
    if (encoding == "base64") {
        const std::string content = file.StringOf("content");
        if (!Base64Decode(content, data)) {
            error = "GitHub：文件内容无法解码";
            return false;
        }
    } else if (encoding == "none") {
        HttpResponse response;
        const std::string url = GitHubPathUrl(location) + "?ref=" + PercentEncode(location.ref);
        if (!OpenGitHubRequest(url, "application/vnd.github.raw+json", timeoutMs, cancel, response, error, cancelled))
            return false;
        char buffer[64 * 1024];
        while (data.size() <= kPreviewLimit) {
            size_t got = 0;
            const auto status = response.Read(buffer, std::min<size_t>(sizeof(buffer), kPreviewLimit + 1 - data.size()), got);
            if (status == HttpReadStatus::Data) {
                data.append(buffer, got);
                continue;
            }
            if (status == HttpReadStatus::Eof) break;
            if (status == HttpReadStatus::Cancelled) {
                cancelled = true;
                error = "cancelled";
                return false;
            }
            error = "GitHub：" + response.error();
            return false;
        }
    } else {
        error = "GitHub：无法解析文件编码";
        return false;
    }
    const size_t need = static_cast<size_t>(
        std::min<int64_t>(preview.size, static_cast<int64_t>(kPreviewLimit + 1)));
    if (data.size() < need) {
        error = "GitHub：文件传输不完整";
        return false;
    }
    if (data.size() > kPreviewLimit) {
        preview.truncated = true;
        data.resize(kPreviewLimit);
        size_t start = data.size() - 1;
        const size_t floor = data.size() >= 4 ? data.size() - 4 : 0;
        while (start > floor && !RuneStart(static_cast<unsigned char>(data[start]))) --start;
        if (!RuneComplete(data, start)) data.resize(start);
    }
    if (data.size() >= 3 && static_cast<unsigned char>(data[0]) == 0xEF &&
        static_cast<unsigned char>(data[1]) == 0xBB && static_cast<unsigned char>(data[2]) == 0xBF)
        data.erase(0, 3);
    if (!ValidUtf8(data) || data.find('\0') != std::string::npos) {
        preview.notice = "二进制或非 UTF-8 文件，请下载后查看";
    } else if (data.compare(0, kLfsHeader.size(), kLfsHeader.data(), kLfsHeader.size()) == 0) {
        preview.notice = "Git LFS 指针，暂不支持下载原文件";
        preview.downloadable = false;
    } else {
        preview.text = std::move(data);
    }
    return true;
}

}  // namespace

bool ParseGitHubLocation(const std::string& value, GitHubLocation& out) {
    out = {};
    if (value.rfind("github://", 0) != 0) return false;
    std::string_view rest = std::string_view(value).substr(9);
    const size_t slash = rest.find('/');
    const std::string_view ownerPart = rest.substr(0, slash);
    rest = slash == std::string_view::npos ? std::string_view() : rest.substr(slash + 1);
    const size_t repoSlash = rest.find('/');
    const std::string_view repoWithRef = rest.substr(0, repoSlash);
    const std::string_view pathPart = repoSlash == std::string_view::npos ? std::string_view() : rest.substr(repoSlash + 1);
    const size_t at = repoWithRef.find('@');
    const std::string_view repoPart = repoWithRef.substr(0, at);
    const bool hasRef = at != std::string_view::npos;
    const std::string_view rawRef = hasRef ? repoWithRef.substr(at + 1) : std::string_view();
    if (!DecodePart(ownerPart, out.owner) || !DecodePart(repoPart, out.repo) ||
        ContainsForbiddenRepoChar(out.owner + out.repo))
        return false;
    if (hasRef && !DecodePart(rawRef, out.ref)) return false;
    size_t start = 0;
    while (start <= pathPart.size()) {
        const size_t next = pathPart.find('/', start);
        const size_t end = next == std::string_view::npos ? pathPart.size() : next;
        const std::string_view raw = pathPart.substr(start, end - start);
        if (!raw.empty()) {
            std::string part;
            if (!DecodePart(raw, part) || part.find('/') != std::string::npos) {
                out = {};
                return false;
            }
            if (!out.path.empty()) out.path.push_back('/');
            out.path += part;
        }
        if (next == std::string_view::npos) break;
        start = next + 1;
    }
    return true;
}

std::string MakeGitHubLocation(const GitHubLocation& location) {
    std::string out = "github://" + PercentEncode(location.owner) + "/" + PercentEncode(location.repo);
    if (!location.ref.empty()) out += "@" + PercentEncode(location.ref);
    size_t start = 0;
    while (start <= location.path.size()) {
        const size_t slash = location.path.find('/', start);
        const size_t end = slash == std::string::npos ? location.path.size() : slash;
        if (end > start)
            out += "/" + PercentEncode(std::string_view(location.path).substr(start, end - start));
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    return out;
}

std::string GitHubPreviewJson(const GitHubPreview& preview) {
    std::string out = "{\"size\":" + JsonInt(preview.size);
    if (!preview.text.empty()) out += ",\"text\":" + JsonQuote(preview.text);
    if (!preview.notice.empty()) out += ",\"notice\":" + JsonQuote(preview.notice);
    out += std::string(",\"downloadable\":") + (preview.downloadable ? "true" : "false");
    if (preview.truncated) out += ",\"truncated\":true";
    out.push_back('}');
    return out;
}

bool GitHubList(const std::string& value, const std::shared_ptr<HttpCancel>& cancel, int timeoutMs,
                GitHubListReply& out, std::string& error, bool& cancelled) {
    out = {};
    error.clear();
    cancelled = false;
    GitHubLocation location;
    if (!ParseGitHubLocation(value, location)) {
        error = "GitHub：路径格式无效";
        return false;
    }
    if (!ResolveLocation(location, cancel, timeoutMs, error, cancelled)) return false;
    HttpResponse response;
    const std::string url = GitHubPathUrl(location) + "?ref=" + PercentEncode(location.ref);
    if (!OpenGitHubRequest(url, "application/vnd.github.object+json", timeoutMs, cancel, response, error, cancelled))
        return false;
    std::string body;
    const auto status = ReadBody(response, kMaxContents, body, error, cancelled);
    if (status != BodyStatus::Ok) {
        if (status == BodyStatus::TooLarge) error = "GitHub：目录响应过大";
        return false;
    }
    out.path = MakeGitHubLocation(location);
    out.detail = "GitHub 只读 · " + location.owner + "/" + location.repo + " · " + location.ref.substr(0, 7);
    const std::string trimmed = TrimAscii(body);
    const std::vector<Json>* entries = nullptr;
    Json document;
    if (!trimmed.empty() && trimmed[0] == '{') {
        if (!ParseJson(trimmed, document) || document.type != Json::Type::Object) {
            error = "GitHub：内容响应无法解析";
            return false;
        }
        const Json* entriesValue = document.Find("entries");
        const bool hasEntriesArray = entriesValue && entriesValue->type == Json::Type::Array;
        const std::string type = document.StringOf("type");
        if (type != "dir" && !hasEntriesArray) {
            out.hasPreview = true;
            return FilePreview(location, document, cancel, timeoutMs, out.preview, error, cancelled);
        }
        if (!hasEntriesArray) {
            error = "GitHub：目录响应无法解析";
            return false;
        }
        entries = &entriesValue->items;
    } else {
        if (!ParseJson(trimmed, document) || document.type != Json::Type::Array) {
            error = "GitHub：目录响应无法解析";
            return false;
        }
        entries = &document.items;
    }
    if (!entries) {
        error = "GitHub：目录响应无法解析";
        return false;
    }
    out.truncated = entries->size() >= 1000;
    out.entries.reserve(entries->size());
    for (const auto& entry : *entries) {
        if (entry.type != Json::Type::Object) continue;
        const std::string name = entry.StringOf("name");
        if (name.empty() || name == "." || name == ".." || name.find('/') != std::string::npos ||
            name.find('\0') != std::string::npos)
            continue;
        const std::string type = entry.StringOf("type");
        ListEntry item;
        item.name = name;
        item.size = static_cast<int64_t>(entry.NumberOf("size", 0));
        item.dir = type == "dir";
        item.link = type == "symlink" || type == "submodule" || !entry.StringOf("submodule_git_url").empty();
        out.entries.push_back(std::move(item));
    }
    return true;
}

bool GitHubDownload(const std::string& value, const std::shared_ptr<HttpCancel>& cancel, int timeoutMs,
                    const std::function<bool(std::string_view)>& send, std::string& error, bool& cancelled) {
    error.clear();
    cancelled = false;
    GitHubLocation location;
    if (!ParseGitHubLocation(value, location)) {
        error = "GitHub：路径格式无效";
        return false;
    }
    if (location.path.empty()) {
        error = "GitHub：仓库根目录不能下载";
        return false;
    }
    if (!ResolveLocation(location, cancel, timeoutMs, error, cancelled)) return false;
    HttpResponse response;
    const std::string url = GitHubPathUrl(location) + "?ref=" + PercentEncode(location.ref);
    if (!OpenGitHubRequest(url, "application/vnd.github.raw+json", timeoutMs, cancel, response, error, cancelled))
        return false;
    std::string prefix;
    char buffer[kChunkSize];
    while (prefix.size() < kLfsHeader.size()) {
        size_t got = 0;
        const auto status = response.Read(buffer, kLfsHeader.size() - prefix.size(), got);
        if (status == HttpReadStatus::Data) {
            prefix.append(buffer, got);
            continue;
        }
        if (status == HttpReadStatus::Eof) break;
        if (status == HttpReadStatus::Cancelled) {
            cancelled = true;
            error = "cancelled";
            return false;
        }
        error = "GitHub：" + response.error();
        return false;
    }
    if (prefix.size() >= kLfsHeader.size() &&
        prefix.compare(0, kLfsHeader.size(), kLfsHeader.data(), kLfsHeader.size()) == 0) {
        error = "GitHub：暂不支持下载 Git LFS 指针";
        return false;
    }
    auto sendData = [&](uint8_t flags, std::string_view data) {
        std::string payload;
        payload.reserve(1 + data.size());
        payload.push_back(static_cast<char>(flags));
        payload.append(data);
        return send(payload);
    };
    if (!prefix.empty() && !sendData(0, prefix)) {
        cancelled = true;
        error = "cancelled";
        return false;
    }
    while (true) {
        size_t got = 0;
        const auto status = response.Read(buffer, sizeof(buffer), got);
        if (status == HttpReadStatus::Data) {
            if (!sendData(0, std::string_view(buffer, got))) {
                cancelled = true;
                error = "cancelled";
                return false;
            }
            continue;
        }
        if (status == HttpReadStatus::Eof) {
            if (!sendData(1, {})) {
                cancelled = true;
                error = "cancelled";
                return false;
            }
            return true;
        }
        if (status == HttpReadStatus::Cancelled) {
            cancelled = true;
            error = "cancelled";
            return false;
        }
        error = "GitHub：" + response.error();
        return false;
    }
}

}  // namespace filedeck::sidecar
