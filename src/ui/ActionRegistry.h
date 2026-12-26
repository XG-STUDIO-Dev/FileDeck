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
};

class ActionRegistry {
public:
    explicit ActionRegistry(std::initializer_list<Action> actions) : actions_(actions) {}

    const Action& Get(std::string_view id) const {
        for (const auto& action : actions_) if (action.id == id) return action;
        throw std::out_of_range("Unknown FileDeck action");
    }
    const std::vector<Action>& All() const { return actions_; }
    bool Enabled(std::string_view id) const {
        for (const auto& action : actions_) if (action.id == id) return action.enabled && action.enabled();
        return false;
    }

    bool HandleKey(int key) const {
        if (key <= 0) return false;
        for (const auto& action : actions_) {
            if (key == action.key) return Invoke(action);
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
