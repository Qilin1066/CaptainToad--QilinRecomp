// A script played as the game's controllers (player.hpp).
#include "nx/replay/player.hpp"

#include <algorithm>

namespace nx::replay {

using qilin::host::MotionReading;
using qilin::host::PadState;

namespace {
constexpr float kGravity = 9.80665f;  // (hid's from_host, inverted)
constexpr float kTwoPi = 6.28318530717958647692f;
constexpr float kStickButton = 0.5f;   // the host's left stick counts as the D-pad past half way
constexpr uint64_t kKeepFrames = 600;  // inputs kept after they end (for take_motion's catching up)
constexpr uint64_t kMaxReadings = 60;  // a take_motion at most

uint64_t frame_offset(uint64_t base, uint64_t offset) {
    return offset > UINT64_MAX - base ? UINT64_MAX : base + offset;
}
}  // namespace

uint32_t host_buttons(uint32_t sw, bool by_position) {
    using namespace qilin::host;
    uint32_t b = 0;
    // Face buttons: the Switch's A is on the right, B at the bottom, X at the top, Y on the left.
    if (sw & kSwA) b |= by_position ? kPadB : kPadA;
    if (sw & kSwB) b |= by_position ? kPadA : kPadB;
    if (sw & kSwX) b |= by_position ? kPadY : kPadX;
    if (sw & kSwY) b |= by_position ? kPadX : kPadY;
    if (sw & kSwL) b |= kPadLB;
    if (sw & kSwR) b |= kPadRB;
    if (sw & kSwZL) b |= kPadLT;
    if (sw & kSwZR) b |= kPadRT;
    if (sw & kSwPlus) b |= kPadStart;
    if (sw & kSwMinus) b |= kPadBack;
    if (sw & kSwUp) b |= kPadUp;
    if (sw & kSwDown) b |= kPadDown;
    if (sw & kSwLeft) b |= kPadLeft;
    if (sw & kSwRight) b |= kPadRight;
    if (sw & kSwLStick) b |= kPadL3;
    if (sw & kSwRStick) b |= kPadR3;
    return b;
}

void touch_to_screen(int32_t px, int32_t py, float& x, float& y) {
    // The middle of the pixel, so hid::touch_point's rounding down gives the pixel back.
    x = (float(px) + 0.5f) / float(kTouchWidth) * 2.0f - 1.0f;
    y = 1.0f - (float(py) + 0.5f) / float(kTouchHeight) * 2.0f;
}

MotionReading to_host(const float accel[3], const float gyro[3], uint64_t ns) {
    MotionReading r;
    r.ns = ns;
    r.accel[0] = -accel[0] * kGravity;
    r.accel[1] = -accel[2] * kGravity;
    r.accel[2] = accel[1] * kGravity;
    r.gyro[0] = gyro[0] * kTwoPi;
    r.gyro[1] = gyro[2] * kTwoPi;
    r.gyro[2] = -gyro[1] * kTwoPi;
    return r;
}

Player::Player(Script script, bool by_position) : script_(std::move(script)), by_position_(by_position) {
    for (const Line& l : script_.lines) {
        if ((l.action == Action::kGyro || l.action == Action::kAccel) && l.player >= 0 && l.player < kMaxPlayers)
            motion_players_[l.player] = true;
        if (l.when.kind == When::Kind::kHash) ++pending_hashes_;
    }
    const std::lock_guard l(lock_);
    resolve();
}

bool Player::start_next() {
    const Line& line = script_.lines[next_];
    uint64_t start = 0;
    switch (line.when.kind) {
        case When::Kind::kFrame: start = std::max(line.when.frames, prev_start_); break;
        case When::Kind::kAfter: start = frame_offset(prev_start_, line.when.frames); break;
        case When::Kind::kMark: {
            if (prev_start_ > frame_) return false;  // looked for from the line before's start on
            auto it = std::find_if(marks_.begin(), marks_.end(), [&](const auto& m) {
                return m.first >= prev_start_ && m.second == line.when.mark;
            });
            if (it == marks_.end()) return false;
            start = frame_offset(it->first, line.when.frames);
            marks_.erase(it);  // (a mark starts one line)
            break;
        }
        case When::Kind::kHash: {
            if (prev_start_ > frame_) return false;
            auto it = hashes_.lower_bound(prev_start_);
            while (it != hashes_.end() && it->second != line.when.hash) ++it;
            if (it == hashes_.end()) return false;
            start = frame_offset(it->first, line.when.frames);
            hashes_.erase(it);  // (a picture starts one line; a still screen's next frame the next)
            if (--pending_hashes_ == 0) hashes_.clear();
            break;
        }
    }
    start = std::max(start, prev_start_);
    switch (line.action) {
        case Action::kShot: shots_.emplace(std::max(start, shot_floor_), line.name); break;  // (not a picture taken)
        case Action::kEnd:
            if (!end_ || start < *end_) end_ = start;
            break;
        case Action::kConnect:
        case Action::kDisconnect:
            connections_.push_back({start, {line.player, line.action == Action::kConnect}});
            break;
        default: active_.push_back({&line, start}); break;
    }
    prev_start_ = start;
    ++next_;
    return true;
}

void Player::resolve() {
    while (next_ < script_.lines.size() && start_next()) {
    }
    // What no line can wait for any more: before the line before's start.
    hashes_.erase(hashes_.begin(), hashes_.lower_bound(prev_start_));
    std::erase_if(marks_, [&](const auto& m) { return m.first < prev_start_; });
}

bool Player::live(const Active& a, uint64_t frame) const { return a.start <= frame && frame - a.start < a.line->hold; }

PadState Player::pad_at(int player, uint64_t frame) const {
    using namespace qilin::host;
    PadState s;
    uint32_t sw = 0;
    for (const Active& a : active_) {  // (in the script's order: a later stick line wins)
        if (a.line->player != player || !live(a, frame)) continue;
        switch (a.line->action) {
            case Action::kButtons: sw |= a.line->buttons; break;
            case Action::kLeftStick: s.left_x = a.line->value[0], s.left_y = a.line->value[1]; break;
            case Action::kRightStick: s.right_x = a.line->value[0], s.right_y = a.line->value[1]; break;
            default: break;
        }
    }
    s.buttons = host_buttons(sw, by_position_);
    if (sw & kSwZL) s.left_trigger = 1;
    if (sw & kSwZR) s.right_trigger = 1;
    // The left stick past half way presses the D-pad, as the host's pad layer reports it.
    if (s.left_x < -kStickButton) s.stick_buttons |= kPadLeft;
    if (s.left_x > kStickButton) s.stick_buttons |= kPadRight;
    if (s.left_y > kStickButton) s.stick_buttons |= kPadUp;
    if (s.left_y < -kStickButton) s.stick_buttons |= kPadDown;
    s.stick_buttons &= ~s.buttons;  // (pressed by the D-pad itself: not the stick's alone)
    s.buttons |= s.stick_buttons;
    s.motion = player >= 0 && player < kMaxPlayers && motion_players_[player];
    return s;
}

void Player::motion_at(int player, uint64_t frame, float accel[3], float gyro[3]) const {
    accel[0] = 0, accel[1] = 0, accel[2] = -1;  // lying still, face up
    gyro[0] = gyro[1] = gyro[2] = 0;
    for (const Active& a : active_) {
        if (a.line->player != player || !live(a, frame)) continue;
        if (a.line->action == Action::kAccel) std::copy_n(a.line->value, 3, accel);
        if (a.line->action == Action::kGyro) std::copy_n(a.line->value, 3, gyro);
    }
}

PadState Player::pad(int player) const {
    const std::lock_guard l(lock_);
    return pad_at(player, frame_);
}

bool Player::touch(float& x, float& y) const {
    const std::lock_guard l(lock_);
    const Line* touching = nullptr;
    for (const Active& a : active_)
        if (a.line->action == Action::kTouch && live(a, frame_)) touching = a.line;
    if (!touching) return false;
    touch_to_screen(touching->touch_x, touching->touch_y, x, y);
    return true;
}

std::vector<MotionReading> Player::take_motion(int player) {
    const std::lock_guard l(lock_);
    std::vector<MotionReading> out;
    if (player < 0 || player >= kMaxPlayers || !motion_players_[player]) return out;
    uint64_t next = motion_started_[player] ? motion_next_[player] : frame_;
    motion_started_[player] = true;
    if (next > frame_) return out;
    next = std::max(next, frame_ + 1 - std::min(frame_ + 1, kMaxReadings));
    for (uint64_t f = next; f <= frame_; ++f) {
        float accel[3], gyro[3];
        motion_at(player, f, accel, gyro);
        out.push_back(to_host(accel, gyro, f * 1'000'000'000ull / kFramesPerSecond));
    }
    motion_next_[player] = frame_ + 1;
    return out;
}

bool Player::connected(int player) const {
    const std::lock_guard l(lock_);
    bool on = player == 0;
    for (const auto& [at, change] : connections_)
        if (at <= frame_ && change.first == player) on = change.second;
    return on;
}

void Player::on_present() {
    const std::lock_guard l(lock_);
    ++frame_;
    std::erase_if(active_, [&](const Active& a) { return a.start <= frame_ && frame_ - a.start > a.line->hold + kKeepFrames; });
    resolve();
}

void Player::mark(std::string_view name) {
    const std::lock_guard l(lock_);
    if (next_ == script_.lines.size()) return;
    marks_.emplace_back(frame_, std::string(name));
    shot_floor_ = std::max(shot_floor_, frame_ + 1);  // (this frame's picture was taken at its present)
    resolve();
}

void Player::picture_hash(uint64_t frame, uint64_t hash) {
    const std::lock_guard l(lock_);
    if (!pending_hashes_) return;
    hashes_[frame] = hash;
    shot_floor_ = std::max(shot_floor_, frame + 1);
    resolve();
}

uint64_t Player::frame() const {
    const std::lock_guard l(lock_);
    return frame_;
}

bool Player::wants_hashes() const {
    const std::lock_guard l(lock_);
    return pending_hashes_ != 0;
}

std::optional<uint64_t> Player::end_frame() const {
    const std::lock_guard l(lock_);
    return end_;
}

std::vector<std::string> Player::shots(uint64_t frame) const {
    const std::lock_guard l(lock_);
    std::vector<std::string> out;
    for (auto [it, last] = shots_.equal_range(frame); it != last; ++it) out.push_back(it->second);
    return out;
}

size_t Player::waiting() const {
    const std::lock_guard l(lock_);
    return script_.lines.size() - next_;
}

}  // namespace nx::replay
