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

#pragma once

#include <windows.h>
#include <winhttp.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

namespace filedeck::sidecar {

struct HttpCancel {
    std::mutex mu;
    bool cancelled = false;
    HINTERNET request = nullptr;

    void Cancel();
    bool IsCancelled();
    bool Attach(HINTERNET handle);
    void Detach();
};

enum class HttpReadStatus { Data, Eof, Error, Cancelled };

class HttpResponse {
public:
    HttpResponse() = default;
    ~HttpResponse();
    HttpResponse(const HttpResponse&) = delete;
    HttpResponse& operator=(const HttpResponse&) = delete;
    HttpResponse(HttpResponse&& other) noexcept;
    HttpResponse& operator=(HttpResponse&& other) noexcept;

    bool Open(const std::string& url, const std::string& accept, int timeoutMs,
              const std::shared_ptr<HttpCancel>& cancel);
    HttpReadStatus Read(char* buffer, size_t capacity, size_t& got);

    bool ok() const { return error_.empty() && status_ > 0; }
    int status() const { return status_; }
    const std::string& error() const { return error_; }
    std::string Header(std::string_view name) const;

private:
    void Close();

    HINTERNET session_ = nullptr;
    HINTERNET connect_ = nullptr;
    HINTERNET request_ = nullptr;
    std::shared_ptr<HttpCancel> cancel_;
    int status_ = 0;
    uint64_t contentLength_ = UINT64_MAX;
    uint64_t bytesRead_ = 0;
    std::string error_;
    bool cancelled_ = false;
    std::unordered_map<std::string, std::string> headers_;
};

std::string FormatWinHttpError(DWORD code);

}  // namespace filedeck::sidecar
