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

#include "main/GitHubPath.h"
#include "main/FileOperations.h"

#include <windows.h>

#include <cwctype>
#include <filesystem>

namespace filedeck {
namespace {

std::string Utf8(std::wstring_view text) {
    if (text.empty()) return {};
    const auto size = static_cast<int>(text.size());
    const int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), size, nullptr, 0, nullptr, nullptr);
    std::string bytes(n, '\0');
    if (n) WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), size, bytes.data(), n, nullptr, nullptr);
    return bytes;
}

std::wstring Encode(std::wstring_view text) {
    constexpr wchar_t hex[] = L"0123456789ABCDEF";
    std::wstring out;
    for (unsigned char ch : Utf8(text)) {
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
            (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.' || ch == '~') {
            out.push_back(ch);
        } else {
            out.push_back(L'%');
            out.push_back(hex[ch >> 4]);
            out.push_back(hex[ch & 15]);
        }
    }
    return out;
}

int Hex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::wstring Decode(std::wstring_view text) {
    auto bytes = Utf8(text);
    size_t n = 0;
    for (size_t i = 0; i < bytes.size(); ++i) {
        if (bytes[i] != '%') {
            bytes[n++] = bytes[i];
            continue;
        }
        if (i + 2 >= bytes.size()) return {};
        const int hi = Hex(bytes[i + 1]), lo = Hex(bytes[i + 2]);
        if (hi < 0 || lo < 0) return {};
        bytes[n++] = static_cast<char>(hi * 16 + lo);
        i += 2;
    }
    const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), static_cast<int>(n), nullptr, 0);
    std::wstring out(size, L'\0');
    if (size) MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), static_cast<int>(n), out.data(), size);
    if (out.find(L'\0') != out.npos || out == L"." || out == L"..") return {};
    return out;
}

std::wstring_view TakePart(std::wstring_view& path) {
    const auto slash = path.find(L'/');
    const auto part = path.substr(0, slash);
    path.remove_prefix(slash == path.npos ? path.size() : slash + 1);
    return part;
}

bool ParseParts(std::wstring_view path, GitHubLocation& out) {
    const auto valid = [](std::wstring_view name) {
        return !name.empty() && name.find_first_not_of(L"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.") == name.npos;
    };
    if (!valid(out.owner) || !valid(out.repo)) return false;
    while (!path.empty()) {
        const auto part = Decode(TakePart(path));
        if (part.empty() || part.find(L'/') != part.npos) return false;
        if (!out.path.empty()) out.path += L'/';
        out.path += part;
    }
    return true;
}

} // namespace

std::wstring MakeGitHubPath(std::wstring_view owner, std::wstring_view repo, std::wstring_view ref,
                            std::wstring_view path) {
    std::wstring out = L"github://" + Encode(owner) + L"/" + Encode(repo);
    if (!ref.empty()) out += L"@" + Encode(ref);
    while (!path.empty()) {
        const auto part = TakePart(path);
        if (!part.empty()) out += L"/" + Encode(part);
    }
    return out;
}

bool ParseGitHubPath(std::wstring_view value, GitHubLocation& out) {
    if (!IsGitHubPath(value)) return false;
    value.remove_prefix(9);
    out = {};
    out.owner = Decode(TakePart(value));
    const auto repo = TakePart(value);
    const auto at = repo.find(L'@');
    out.repo = Decode(repo.substr(0, at));
    if (at != repo.npos) {
        out.ref = Decode(repo.substr(at + 1));
        if (out.ref.empty()) return false;
    }
    return ParseParts(value, out);
}

std::optional<std::wstring> ParseGitHubInput(std::wstring_view value) {
    while (!value.empty() && std::iswspace(value.front())) value.remove_prefix(1);
    while (!value.empty() && std::iswspace(value.back())) value.remove_suffix(1);
    GitHubLocation location;
    if (IsGitHubPath(value)) {
        if (!ParseGitHubPath(value, location)) return std::nullopt;
    } else {
        constexpr std::wstring_view https = L"https://github.com/", http = L"http://github.com/";
        if (value.starts_with(https)) value.remove_prefix(https.size());
        else if (value.starts_with(http)) value.remove_prefix(http.size());
        value = value.substr(0, value.find_first_of(L"?#"));
        location.owner = Decode(TakePart(value));
        location.repo = Decode(TakePart(value));
        if (!value.empty()) {
            const auto kind = TakePart(value);
            if (kind != L"tree" && kind != L"blob") return std::nullopt;
            location.ref = Decode(TakePart(value));
            if (location.ref.empty() || (kind == L"blob" && value.empty())) return std::nullopt;
        }
        if (!ParseParts(value, location)) return std::nullopt;
    }
    return MakeGitHubPath(location.owner, location.repo, location.ref, location.path);
}

std::wstring GitHubJoin(std::wstring_view base, std::wstring_view name) {
    // API 返回的文件名是原文，不能再对其中的 %xx 做一次解码。
    return std::wstring(base) + (base.ends_with(L'/') ? L"" : L"/") + Encode(name);
}

std::wstring GitHubLeaf(std::wstring_view value) {
    GitHubLocation location;
    if (!ParseGitHubPath(value, location)) return {};
    const auto slash = location.path.find_last_of(L'/');
    return slash == location.path.npos ? location.path : location.path.substr(slash + 1);
}

std::vector<std::wstring> GitHubPathParts(std::wstring_view value) {
    GitHubLocation location;
    if (!ParseGitHubPath(value, location)) return {};
    std::wstring_view path = location.path;
    std::vector<std::wstring> parts;
    while (!path.empty()) parts.emplace_back(TakePart(path));
    return parts;
}

bool IsGitHubPath(std::wstring_view value) {
    return value.starts_with(L"github://");
}

std::wstring DefaultCloneDirectory() {
    std::wstring profile(GetEnvironmentVariableW(L"USERPROFILE", nullptr, 0), L'\0');
    const auto n = GetEnvironmentVariableW(L"USERPROFILE", profile.data(), static_cast<DWORD>(profile.size()));
    if (!n || n >= profile.size()) return {};
    profile.resize(n);
    return (std::filesystem::path(profile) / L"FileDeck" / L"GitHub" / L"Clone").wstring();
}

std::wstring CloneRepositoryName(std::wstring_view input) {
    while (!input.empty() && std::iswspace(input.front())) input.remove_prefix(1);
    // 接受 GitHub 复制出的 SSH 地址，但克隆始终走固定的公开 HTTPS 端点。
    for (std::wstring_view prefix : {L"git@github.com:", L"ssh://git@github.com/", L"github.com/"}) {
        if (input.starts_with(prefix)) {
            input.remove_prefix(prefix.size());
            break;
        }
    }
    const auto path = ParseGitHubInput(input);
    GitHubLocation location;
    if (!path || !ParseGitHubPath(*path, location)) return {};
    const auto hasSuffix = [&] {
        return location.repo.size() >= 4 && _wcsicmp(location.repo.c_str() + location.repo.size() - 4, L".git") == 0;
    };
    if (hasSuffix()) location.repo.resize(location.repo.size() - 4);
    if (!IsValidFileName(location.repo) || hasSuffix() ||
        location.owner.size() > 39 || location.repo.size() > 100 ||
        location.owner.find_first_of(L"._") != location.owner.npos ||
        location.owner.front() == L'-' || location.owner.back() == L'-') return {};
    return location.owner + L"/" + location.repo;
}

} // namespace filedeck
