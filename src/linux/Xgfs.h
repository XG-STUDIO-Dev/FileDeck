// Copyright 2026 XGstudio
// SPDX-License-Identifier: Apache-2.0
//
// Linux replacement for the subset of XGStudio Core xgfs used by FileDeck.

#pragma once

#include "linux/Platform.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace xgfs {

namespace detail {
namespace fs = std::filesystem;
inline fs::path P(std::wstring_view path) { return fs::path(filedeck::platform::PathBytes(path)); }
inline std::wstring W(const fs::path& path) { return filedeck::platform::PathFromBytes(path.string()); }
}

inline bool ReadFile(const std::wstring& path, std::string& out) {
    std::ifstream file(detail::P(path), std::ios::binary);
    if (!file) return false;
    out.assign((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    return true;
}

inline bool WriteFile(const std::wstring& path, std::string_view data) {
    std::ofstream file(detail::P(path), std::ios::binary | std::ios::trunc);
    if (!file) return false;
    file.write(data.data(), static_cast<std::streamsize>(data.size()));
    return static_cast<bool>(file);
}

inline bool WriteFileAtomic(const std::wstring& path, std::string_view data) {
    const auto target = detail::P(path);
    std::error_code ec;
    const auto dir = target.parent_path();
    if (!dir.empty()) std::filesystem::create_directories(dir, ec);
    const std::string tmp = target.string() + ".tmp." + std::to_string(::getpid());
    {
        std::ofstream file(tmp, std::ios::binary | std::ios::trunc);
        if (!file) return false;
        file.write(data.data(), static_cast<std::streamsize>(data.size()));
        if (!file) { std::filesystem::remove(tmp, ec); return false; }
    }
    std::filesystem::rename(tmp, target, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    return true;
}

inline bool EnsureDir(const std::wstring& path) {
    if (path.empty()) return false;
    std::error_code ec;
    std::filesystem::create_directories(detail::P(path), ec);
    return !ec || std::filesystem::is_directory(detail::P(path), ec);
}

inline bool Exists(const std::wstring& path) {
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(detail::P(path), ec);
    return !ec && status.type() != std::filesystem::file_type::not_found;
}

inline bool IsDir(const std::wstring& path) {
    std::error_code ec;
    return std::filesystem::is_directory(detail::P(path), ec);
}

inline bool Remove(const std::wstring& path, bool recursive) {
    std::error_code ec;
    if (recursive) std::filesystem::remove_all(detail::P(path), ec);
    else std::filesystem::remove(detail::P(path), ec);
    return !ec;
}

inline std::wstring Join(const std::wstring& base, const std::wstring& name) {
    return filedeck::platform::JoinPath(base, name);
}

inline std::wstring Parent(const std::wstring& path) {
    return filedeck::platform::ParentPath(path);
}

inline std::wstring FileName(const std::wstring& path) {
    return filedeck::platform::LeafPath(path);
}

inline std::wstring Normalize(const std::wstring& path) {
    return filedeck::platform::NormalizePath(path);
}

inline std::wstring LongPath(const std::wstring& path) { return path; }

inline bool CreateTempDir(const std::wstring& base, std::wstring& out) {
    std::string pattern = detail::P(base).string() + "/.filedeck-XXXXXX";
    std::vector<char> buffer(pattern.begin(), pattern.end());
    buffer.push_back('\0');
    const char* made = ::mkdtemp(buffer.data());
    if (!made) return false;
    out = filedeck::platform::PathFromBytes(made);
    return true;
}

inline bool DiskSpace(const std::wstring& root, uint64_t& freeBytes, uint64_t& totalBytes) {
    struct statvfs vfs{};
    if (::statvfs(detail::P(root).c_str(), &vfs) != 0) return false;
    freeBytes = static_cast<uint64_t>(vfs.f_bavail) * vfs.f_frsize;
    totalBytes = static_cast<uint64_t>(vfs.f_blocks) * vfs.f_frsize;
    return true;
}

} // namespace xgfs
