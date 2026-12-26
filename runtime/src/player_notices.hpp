#pragma once
// What the game's threads have to tell the player on the screen (a console dialog the game opens, a save that worked again):
// left here by any thread, shown by the host loop as a banner in the player's language.
#include <mutex>
#include <optional>
#include <string>
#include <utility>

namespace nx {

struct PlayerNotice {
    const char* text = "";  // a line of the settings' phrases (menu_phrases.inc), with {0} for `value`
    std::string value;
};

// One is kept, the last said: the banner has room for one, and what failed last is what matters.
class PlayerNotices {
public:
    void say(const char* text, std::string value = {}) {
        const std::lock_guard hold(lock_);
        last_ = PlayerNotice{text, std::move(value)};
    }
    std::optional<PlayerNotice> take() {
        const std::lock_guard hold(lock_);
        return std::exchange(last_, std::nullopt);
    }

private:
    std::mutex lock_;
    std::optional<PlayerNotice> last_;
};

inline PlayerNotices& player_notices() {
    static PlayerNotices notices;
    return notices;
}
inline void tell_player(const char* text, std::string value = {}) { player_notices().say(text, std::move(value)); }

}  // namespace nx
