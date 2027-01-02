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

#include <functional>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace filedeck {

namespace shortcut {
inline constexpr int Ctrl = 1 << 16;
inline constexpr int Alt = 1 << 17;
inline constexpr int Shift = 1 << 18;
}

struct Action {
    std::string_view id;
    const wchar_t* title;
    unsigned glyph;
    int key;
    std::function<bool()> enabled;
    std::function<void()> run;
    bool danger = false;
};

class ActionRegistry {
public:
    explicit ActionRegistry(std::initializer_list<Action> actions) : actions_(actions) {}

    const Action& Get(std::string_view id) const {
        for (const auto& action : actions_) if (action.id == id) return action;
        throw std::out_of_range("Unknown FileDeck action");
    }
    const std::vector<Action>& All() const { return actions_; }
    void SetTitle(std::string_view id, const wchar_t* title) {
        for (auto& action : actions_) if (action.id == id) action.title = title;
    }
    bool Enabled(std::string_view id) const {
        for (const auto& action : actions_) if (action.id == id) return action.enabled && action.enabled();
        return false;
    }

    bool HandleKey(int key) const {
        if (key <= 0) return false;
        for (const auto& action : actions_) {
            if (key == action.key && Invoke(action)) return true;
        }
        return false;
    }

    static bool Invoke(const Action& action) {
        if (!action.enabled()) return false;
        action.run();
        return true;
    }

private:
    std::vector<Action> actions_;
};

}
