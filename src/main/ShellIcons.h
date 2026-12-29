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

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace filedeck {

struct ShellIconImage {
    int width = 0;
    int height = 0;
    size_t pixelHash = 0;
    std::vector<uint8_t> bgra;   // 预乘 BGRA，AddImagePixels 直接用
};

struct ShellIconKey {
    enum class Source { Item, FileType, FolderType };
    Source source;
    std::wstring name;
    bool smallIcon;

    bool operator==(const ShellIconKey&) const = default;
    struct Hash {
        size_t operator()(const ShellIconKey& key) const {
            const auto variant = static_cast<size_t>(key.source) * 2 + key.smallIcon;
            return std::hash<std::wstring>{}(key.name) ^ variant;
        }
    };

    // 非本地条目传空目录，只查询系统类型关联。
    static ShellIconKey ForEntry(std::wstring_view parent, std::wstring_view name, bool directory, bool smallIcon);
};

// 后台 STA 线程查询 Shell，带 LRU 和失败缓存。UI 线程只 Get，绝不阻塞。
class ShellIcons {
public:
    explicit ShellIcons(std::function<void()> notify, size_t capacity = 512);
    ~ShellIcons();
    ShellIcons(const ShellIcons&) = delete;
    ShellIcons& operator=(const ShellIcons&) = delete;

    // 命中返回图标；失败缓存返回空且不重复请求；未命中入队并返回空。
    std::shared_ptr<const ShellIconImage> Get(const ShellIconKey& key);

private:
    struct Entry {
        std::shared_ptr<const ShellIconImage> image;   // 空表示取图标失败
        std::list<ShellIconKey>::iterator order;
    };

    void Run();
    void StoreLocked(const ShellIconKey& key, std::shared_ptr<const ShellIconImage> image);

    std::function<void()> notify_;
    size_t capacity_;
    std::mutex mutex_;
    std::condition_variable wake_;
    bool stopping_ = false;
    std::unordered_map<ShellIconKey, Entry, ShellIconKey::Hash> cache_;
    std::list<ShellIconKey> order_;
    std::unordered_set<ShellIconKey, ShellIconKey::Hash> pending_;
    std::deque<ShellIconKey> queue_;
    std::thread worker_;
};

}
