// Copyright 2026 XGstudio
// SPDX-License-Identifier: Apache-2.0

#include "main/FileDrag.h"

#include "linux/Platform.h"

#include <filesystem>
#include <string>

namespace filedeck {
namespace {

// Linux paths carry no trailing separator except for "/"; normalize before
// comparing so "/a/b/" and "/a/b" are treated as the same directory.
std::string Clean(const std::string& bytes) {
    std::string text = bytes;
    while (text.size() > 1 && text.back() == '/') text.pop_back();
    return text;
}

} // namespace

bool ValidTransfer(const std::vector<std::wstring>& paths, std::wstring_view directory) {
    if (paths.empty() || directory.empty()) return false;
    const auto dir = std::filesystem::path(Clean(platform::PathBytes(directory))).lexically_normal();
    if (!dir.is_absolute()) return false;
    for (const auto& path : paths) {
        if (path.empty()) return false;
        const auto source = std::filesystem::path(Clean(platform::PathBytes(path))).lexically_normal();
        if (!source.is_absolute() || source == source.root_path()) return false;
        if (source == dir) return false;
        // Dropping an item onto the directory that already holds it is a no-op,
        // matching the Windows provider.
        if (source.parent_path() == dir) return false;
        auto it = dir.begin();
        bool inside = true;
        for (auto s = source.begin(); s != source.end(); ++s, ++it) {
            if (it == dir.end() || *s != *it) { inside = false; break; }
        }
        if (inside) return false;
    }
    return true;
}

} // namespace filedeck
