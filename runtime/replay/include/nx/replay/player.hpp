// A script played as the game's controllers: nn::hid's PadSource (runtime/hid), frame by frame.
//
// Frames are the game's presents: on_present() moves to the next (frame 0 is before the first). The game's polls in
// between see the inputs active at that frame. Marks (the core's or the engine hooks' names for where the game is)
// and the hashes of the pictures shown move scripts that wait for them on.
#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "nx/hid/hid.hpp"
#include "nx/replay/script.hpp"

namespace nx::replay {

// A script's buttons as the host pad's (qilin::host::PadButton). `by_position`: nn::hid reads the pad's face
// buttons by position (hid::Config), so the Switch's A, on the right, is the pad's right button.
uint32_t host_buttons(uint32_t switch_buttons, bool by_position);
// A touch screen pixel as a screen point (-1 to 1, y up) that hid::touch_point turns back into that pixel.
void touch_to_screen(int32_t px, int32_t py, float& x, float& y);
// A motion sample in the Switch's units and axes (G, turns a second) as the host reading hid::from_host takes.
qilin::host::MotionReading to_host(const float accel[3], const float gyro[3], uint64_t ns);

class Player final : public nx::hid::PadSource {
public:
    explicit Player(Script script, bool by_position = true);

    // ---- nx::hid::PadSource (any thread) ----
    qilin::host::PadState pad(int player) const override;
    bool touch(float& x, float& y) const override;
    void rumble(int, float, float) override {}
    // One reading a frame, since the last call (only for players whose script moves the sensors).
    std::vector<qilin::host::MotionReading> take_motion(int player) override;
    void drain_motion(int player, std::vector<qilin::host::MotionReading>& out) override;
    bool connected(int player) const override;
    bool mouse(float&, float&, bool&, bool&) const override { return false; }
    bool focused() const override { return true; }

    // ---- the frames ----
    void on_present();                               // the game presented: the next frame
    void mark(std::string_view name);                // the game reached a named point (this frame)
    void picture_hash(uint64_t frame, uint64_t hash);  // the picture of `frame` was shown and hashed
    uint64_t frame() const;

    // Whether a line waits for a picture's hash (so every frame's picture must be hashed).
    bool wants_hashes() const;
    // The frame the script ends at, once its "end" line has been resolved.
    std::optional<uint64_t> end_frame() const;
    // The script's shots at that frame (names; "" for one named by frame). A shot that a hash starts at +0 is the
    // next frame's: that frame's picture is taken by then.
    std::vector<std::string> shots(uint64_t frame) const;
    bool has_shot(uint64_t frame) const;
    // Whether the script holds that control of the program's (kControls) at this frame.
    bool control_held(std::string_view name) const;
    // How far the script moves the mouse in this frame, in counts. False: not at all.
    bool mouse_motion(float& dx, float& dy) const;
    // Lines not started yet (a script that ends early waited for something that never came).
    size_t waiting() const;

private:
    struct Active {
        const Line* line;
        uint64_t start;
    };
    struct HashWait {
        size_t remaining = 0;
        std::set<uint64_t> frames;
    };
    struct MarkWait {
        size_t remaining = 0;
        std::deque<uint64_t> frames;
    };
    void resolve();     // (lock held) start every line whose time has come
    bool start_next();  // (lock held) the next line, if its time has come
    bool live(const Active& a, uint64_t frame) const;
    qilin::host::PadState build_pad(int player) const;
    void motion_at(int player, uint64_t frame, float accel[3], float gyro[3]) const;

    Script script_;
    bool by_position_;
    size_t pending_hashes_ = 0;
    mutable std::mutex lock_;
    uint64_t frame_ = 0;
    size_t next_ = 0;         // the first line not started
    uint64_t prev_start_ = 0;  // when the line before it started
    std::deque<Active> scheduled_;  // known start times after the current frame
    std::array<std::vector<Active>, kMaxPlayers> pads_, motions_;
    std::vector<Active> touches_, controls_;
    mutable std::array<std::optional<qilin::host::PadState>, kMaxPlayers> pad_cache_;
    std::map<std::string, MarkWait, std::less<>> mark_waits_;
    std::map<uint64_t, uint64_t> hashes_;                  // matching frame -> its picture's hash
    std::map<uint64_t, HashWait> hash_waits_;               // wanted hash -> possible matching frames
    std::multimap<uint64_t, std::string> shots_;
    std::array<std::vector<std::pair<uint64_t, bool>>, kMaxPlayers> connections_;  // per player: (frame, on)
    std::optional<uint64_t> end_;
    uint64_t shot_floor_ = 0;  // the first frame whose picture isn't taken yet (as far as hashes tell)
    bool motion_players_[kMaxPlayers]{};
    std::array<std::optional<uint64_t>, kMaxPlayers> motion_read_;  // last frame read for each player
};

}  // namespace nx::replay
