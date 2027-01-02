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

#include "sidecar/SidecarJson.h"

#include <cstdint>
#include <string>

namespace filedeck::sidecar {

constexpr uint32_t kProtoVersion = 1;
constexpr uint32_t kMaxFrameSize = 1u << 20;
constexpr uint32_t kChunkSize = 256u << 10;
constexpr uint32_t kInitialCredits = 4;
constexpr uint32_t kMaxCredits = kInitialCredits * 2;
constexpr uint32_t kListBatch = 256;

enum FrameType : uint32_t {
    FrameHello = 1,
    FrameWelcome = 2,
    FrameConnect = 3,
    FrameConnected = 4,
    FrameList = 5,
    FrameListChunk = 6,
    FrameOpenRead = 7,
    FrameOpenReadReply = 8,
    FrameReadChunk = 9,
    FrameReadCredit = 10,
    FrameOpenWrite = 11,
    FrameOpenWriteReply = 12,
    FrameWriteChunk = 13,
    FrameWriteCredit = 14,
    FrameCloseStream = 15,
    FrameStreamClosed = 16,
    FrameCancel = 17,
    FrameDisconnect = 18,
    FrameDisconnected = 19,
    FrameError = 20,
    FrameGitHubList = 21,
    FrameGitHubListChunk = 22,
    FrameGitHubDownload = 23,
    FrameGitHubDownloadChunk = 24,
};

struct ListEntry {
    std::string name;
    int64_t size = 0;
    uint32_t mode = 0;
    int64_t modTime = 0;
    bool dir = false;
    bool link = false;
};

inline std::string ListEntryJson(const ListEntry& entry) {
    return "{\"name\":" + JsonQuote(entry.name) + ",\"size\":" + JsonInt(entry.size) +
           ",\"mode\":" + JsonUInt(entry.mode) + ",\"modTime\":" + JsonInt(entry.modTime) +
           ",\"dir\":" + (entry.dir ? "true" : "false") + ",\"link\":" + (entry.link ? "true" : "false") + "}";
}

inline std::string ListEntriesJson(const std::vector<ListEntry>& entries, size_t start, size_t count) {
    std::string out = "[";
    for (size_t i = 0; i < count; ++i) {
        if (i) out.push_back(',');
        out += ListEntryJson(entries[start + i]);
    }
    out.push_back(']');
    return out;
}

}  // namespace filedeck::sidecar
