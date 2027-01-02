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

#include "sidecar/SidecarHttp.h"
#include "sidecar/SidecarJson.h"

#include <algorithm>
#include <cctype>
#include <cwctype>
#include <vector>

namespace filedeck::sidecar {

void HttpCancel::Cancel() {
    HINTERNET handle = nullptr;
    {
        std::lock_guard lock(mu);
        cancelled = true;
        handle = request;
        request = nullptr;
    }
    if (handle) WinHttpCloseHandle(handle);
}

bool HttpCancel::IsCancelled() {
    std::lock_guard lock(mu);
    return cancelled;
}

bool HttpCancel::Attach(HINTERNET handle) {
    std::lock_guard lock(mu);
    if (cancelled) {
        WinHttpCloseHandle(handle);
        return false;
    }
    request = handle;
    return true;
}

void HttpCancel::Detach() {
    HINTERNET handle = nullptr;
    {
        std::lock_guard lock(mu);
        handle = request;
        request = nullptr;
    }
    if (handle) WinHttpCloseHandle(handle);
}

std::string FormatWinHttpError(DWORD code) {
    return "WinHTTP 错误 " + std::to_string(code);
}

HttpResponse::~HttpResponse() { Close(); }

HttpResponse::HttpResponse(HttpResponse&& other) noexcept {
    *this = std::move(other);
}

HttpResponse& HttpResponse::operator=(HttpResponse&& other) noexcept {
    if (this == &other) return *this;
    Close();
    session_ = other.session_;
    connect_ = other.connect_;
    request_ = other.request_;
    cancel_ = std::move(other.cancel_);
    status_ = other.status_;
    contentLength_ = other.contentLength_;
    bytesRead_ = other.bytesRead_;
    error_ = std::move(other.error_);
    cancelled_ = other.cancelled_;
    headers_ = std::move(other.headers_);
    other.session_ = nullptr;
    other.connect_ = nullptr;
    other.request_ = nullptr;
    other.status_ = 0;
    other.contentLength_ = UINT64_MAX;
    other.bytesRead_ = 0;
    return *this;
}

void HttpResponse::Close() {
    request_ = nullptr;
    if (cancel_) cancel_->Detach();
    if (connect_) {
        WinHttpCloseHandle(connect_);
        connect_ = nullptr;
    }
    if (session_) {
        WinHttpCloseHandle(session_);
        session_ = nullptr;
    }
    if (cancel_) cancel_.reset();
}

static bool IsLoopbackHost(std::wstring_view host) {
    std::wstring lower(host);
    std::transform(lower.begin(), lower.end(), lower.begin(), [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
    return lower == L"127.0.0.1" || lower == L"localhost" || lower == L"::1";
}

bool HttpResponse::Open(const std::string& url, const std::string& accept, int timeoutMs,
                        const std::shared_ptr<HttpCancel>& cancel) {
    Close();
    error_.clear();
    cancelled_ = false;
    status_ = 0;
    contentLength_ = UINT64_MAX;
    bytesRead_ = 0;
    headers_.clear();
    cancel_ = cancel;
    if (!cancel_ || cancel_->IsCancelled()) {
        cancelled_ = true;
        error_ = "cancelled";
        return false;
    }

    const std::wstring wideUrl = WideFromUtf8(url);
    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof(parts);
    wchar_t host[1024]{};
    wchar_t path[8192]{};
    wchar_t extra[4096]{};
    parts.lpszHostName = host;
    parts.dwHostNameLength = static_cast<DWORD>(std::size(host));
    parts.lpszUrlPath = path;
    parts.dwUrlPathLength = static_cast<DWORD>(std::size(path));
    parts.lpszExtraInfo = extra;
    parts.dwExtraInfoLength = static_cast<DWORD>(std::size(extra));
    if (!WinHttpCrackUrl(wideUrl.c_str(), static_cast<DWORD>(wideUrl.size()), 0, &parts)) {
        error_ = FormatWinHttpError(GetLastError());
        return false;
    }
    std::wstring target(path, parts.dwUrlPathLength);
    if (parts.dwExtraInfoLength) target.append(extra, parts.dwExtraInfoLength);
    const bool secure = parts.nScheme == INTERNET_SCHEME_HTTPS;
    const DWORD accessType = IsLoopbackHost(std::wstring_view(host, parts.dwHostNameLength))
                                 ? WINHTTP_ACCESS_TYPE_NO_PROXY
                                 : WINHTTP_ACCESS_TYPE_DEFAULT_PROXY;
    session_ = WinHttpOpen(L"XGStudio-Anvil-FileDeck", accessType, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session_) {
        error_ = FormatWinHttpError(GetLastError());
        return false;
    }
    WinHttpSetTimeouts(session_, 15000, 15000, timeoutMs, timeoutMs);
    connect_ = WinHttpConnect(session_, std::wstring(host, parts.dwHostNameLength).c_str(), parts.nPort, 0);
    if (!connect_) {
        error_ = FormatWinHttpError(GetLastError());
        return false;
    }
    if (cancel_->IsCancelled()) {
        cancelled_ = true;
        error_ = "cancelled";
        return false;
    }
    HINTERNET request = WinHttpOpenRequest(connect_, L"GET", target.c_str(), nullptr, WINHTTP_NO_REFERER,
                                           WINHTTP_DEFAULT_ACCEPT_TYPES, secure ? WINHTTP_FLAG_SECURE : 0);
    if (!request) {
        error_ = FormatWinHttpError(GetLastError());
        return false;
    }
    if (!cancel_->Attach(request)) {
        cancelled_ = true;
        error_ = "cancelled";
        return false;
    }
    request_ = request;
    std::wstring headers = L"Accept: ";
    headers += WideFromUtf8(accept);
    headers += L"\r\nUser-Agent: XGStudio-Anvil-FileDeck\r\n";
    BOOL sent = WinHttpSendRequest(request, headers.c_str(), static_cast<DWORD>(-1), WINHTTP_NO_REQUEST_DATA, 0, 0, 0);
    if (sent) sent = WinHttpReceiveResponse(request, nullptr);
    if (!sent) {
        const DWORD code = GetLastError();
        if (cancel_->IsCancelled() || code == ERROR_WINHTTP_OPERATION_CANCELLED || code == ERROR_WINHTTP_TIMEOUT &&
                                                                                        cancel_->IsCancelled()) {
            cancelled_ = true;
            error_ = "cancelled";
        } else {
            error_ = FormatWinHttpError(code);
        }
        return false;
    }
    DWORD status = 0;
    DWORD statusSize = sizeof(status);
    if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                             &status, &statusSize, WINHTTP_NO_HEADER_INDEX)) {
        error_ = FormatWinHttpError(GetLastError());
        return false;
    }
    status_ = static_cast<int>(status);
    DWORD headerSize = 0;
    WinHttpQueryHeaders(request, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, nullptr, &headerSize,
                        WINHTTP_NO_HEADER_INDEX);
    if (headerSize > 0) {
        std::wstring raw(headerSize / sizeof(wchar_t), L'\0');
        if (WinHttpQueryHeaders(request, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, raw.data(),
                                &headerSize, WINHTTP_NO_HEADER_INDEX)) {
            raw.resize(headerSize / sizeof(wchar_t));
            size_t start = 0;
            while (start < raw.size()) {
                size_t end = raw.find(L"\r\n", start);
                if (end == std::wstring::npos) end = raw.size();
                const std::wstring line = raw.substr(start, end - start);
                const size_t colon = line.find(L':');
                if (colon != std::wstring::npos) {
                    std::wstring key = line.substr(0, colon);
                    std::wstring value = line.substr(colon + 1);
                    std::transform(key.begin(), key.end(), key.begin(),
                                   [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
                    while (!value.empty() && (value.front() == L' ' || value.front() == L'\t')) value.erase(value.begin());
                    while (!value.empty() && (value.back() == L' ' || value.back() == L'\t')) value.pop_back();
                    headers_[Utf8FromWide(key)] = Utf8FromWide(value);
                }
                start = end + 2;
            }
        }
    }
    const auto lengthIt = headers_.find("content-length");
    if (lengthIt != headers_.end()) {
        try {
            const auto parsed = std::stoull(lengthIt->second);
            contentLength_ = parsed;
        } catch (...) {
            contentLength_ = UINT64_MAX;
        }
    }
    return true;
}

HttpReadStatus HttpResponse::Read(char* buffer, size_t capacity, size_t& got) {
    got = 0;
    if (!error_.empty()) return HttpReadStatus::Error;
    if (cancelled_ || (cancel_ && cancel_->IsCancelled())) {
        cancelled_ = true;
        error_ = "cancelled";
        return HttpReadStatus::Cancelled;
    }
    DWORD available = 0;
    if (!WinHttpQueryDataAvailable(request_, &available)) {
        const DWORD code = GetLastError();
        if ((cancel_ && cancel_->IsCancelled()) || code == ERROR_WINHTTP_OPERATION_CANCELLED) {
            cancelled_ = true;
            error_ = "cancelled";
            return HttpReadStatus::Cancelled;
        }
        error_ = FormatWinHttpError(code);
        return HttpReadStatus::Error;
    }
    if (available == 0) {
        if (contentLength_ != UINT64_MAX && bytesRead_ < contentLength_) {
            error_ = "响应传输不完整";
            return HttpReadStatus::Error;
        }
        return HttpReadStatus::Eof;
    }
    const DWORD want = static_cast<DWORD>(std::min<size_t>(capacity, available));
    DWORD read = 0;
    if (!WinHttpReadData(request_, buffer, want, &read)) {
        const DWORD code = GetLastError();
        if ((cancel_ && cancel_->IsCancelled()) || code == ERROR_WINHTTP_OPERATION_CANCELLED) {
            cancelled_ = true;
            error_ = "cancelled";
            return HttpReadStatus::Cancelled;
        }
        error_ = FormatWinHttpError(code);
        return HttpReadStatus::Error;
    }
    if (read == 0) {
        if (contentLength_ != UINT64_MAX && bytesRead_ < contentLength_) {
            error_ = "响应传输不完整";
            return HttpReadStatus::Error;
        }
        return HttpReadStatus::Eof;
    }
    got = read;
    bytesRead_ += read;
    return HttpReadStatus::Data;
}

std::string HttpResponse::Header(std::string_view name) const {
    std::string key(name);
    std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const auto it = headers_.find(key);
    return it == headers_.end() ? std::string() : it->second;
}

}  // namespace filedeck::sidecar
