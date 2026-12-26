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
constexpr uint64_t kMaxReadings = 60;  // a take_motion at most

uint64_t frame_offset(uint64_t base, uint64_t offset) {
    return offset > UINT64_MAX - base ? UINT64_MAX : base + offset;
}

uint64_t motion_time(uint64_t frame) {
    constexpr uint64_t ns_per_second = 1'000'000'000;
    const uint64_t seconds = frame / kFramesPerSecond;
    if (seconds > UINT64_MAX / ns_per_second) return UINT64_MAX;
    return frame_offset(seconds * ns_per_second, frame % kFramesPerSecond * ns_per_second / kFramesPerSecond);
}

uint64_t oldest_motion_frame(uint64_t frame) {
    return frame - std::min(frame, kMaxReadings - 1);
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
        if (l.when.kind == When::Kind::kHash) {
            ++pending_hashes_;
            ++hash_waits_[l.when.hash].remaining;
        }
        if (l.when.kind == When::Kind::kMark) ++mark_waits_[l.when.mark].remaining;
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
            const auto wait = mark_waits_.find(line.when.mark);
            auto& frames = wait->second.frames;
            frames.erase(frames.begin(), std::lower_bound(frames.begin(), frames.end(), prev_start_));
            if (frames.empty()) return false;
            start = frame_offset(frames.front(), line.when.frames);
            frames.pop_front();  // a mark starts one line
            if (--wait->second.remaining == 0) mark_waits_.erase(wait);
            break;
        }
        case When::Kind::kHash: {
            if (prev_start_ > frame_) return false;
            const auto wait = hash_waits_.find(line.when.hash);
            auto& frames = wait->second.frames;
            const auto match = frames.lower_bound(prev_start_);
            if (match == frames.end()) return false;
            start = frame_offset(*match, line.when.frames);
            hashes_.erase(*match);
            frames.erase(match);  // a picture starts one line
            if (--wait->second.remaining == 0) {
                for (const uint64_t frame : frames) hashes_.erase(frame);
                hash_waits_.erase(wait);
            }
            --pending_hashes_;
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
            if (line.player >= 0 && line.player < kMaxPlayers)
                connections_[line.player].emplace_back(start, line.action == Action::kConnect);
            break;
        default: scheduled_.push_back({&line, start}); break;
    }
    prev_start_ = start;
    ++next_;
    return true;
}

void Player::resolve() {
    while (next_ < script_.lines.size() && start_next()) {
    }
    while (!scheduled_.empty() && scheduled_.front().start <= frame_) {
        const Active input = scheduled_.front();
        scheduled_.pop_front();
        const Line& line = *input.line;
        if (line.action == Action::kTouch) {
            if (live(input, frame_)) touches_.push_back(input);
        } else if (line.action == Action::kControl || line.action == Action::kMouse) {
            if (live(input, frame_)) controls_.push_back(input);
        } else if (line.player >= 0 && line.player < kMaxPlayers) {
            if (line.action == Action::kGyro || line.action == Action::kAccel) {
                const uint64_t oldest = oldest_motion_frame(frame_);
                if (input.start > oldest || live(input, oldest)) motions_[line.player].push_back(input);
            } else if (live(input, frame_)) {
                pads_[line.player].push_back(input);
                pad_cache_[line.player].reset();
            }
        }
    }
    // What no line can wait for any more: before the line before's start.
    const auto stale = hashes_.lower_bound(prev_start_);
    for (auto it = hashes_.begin(); it != stale; ++it) hash_waits_.at(it->second).frames.erase(it->first);
    hashes_.erase(hashes_.begin(), stale);
}

bool Player::live(const Active& a, uint64_t frame) const { return a.start <= frame && frame - a.start < a.line->hold; }

PadState Player::build_pad(int player) const {
    using namespace qilin::host;
    PadState s;
    uint32_t sw = 0;
    for (const Active& a : pads_[player]) {  // in script order: a later stick line wins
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
    s.motion = motion_players_[player];
    return s;
}

void Player::motion_at(int player, uint64_t frame, float accel[3], float gyro[3]) const {
    accel[0] = 0, accel[1] = 0, accel[2] = -1;  // lying still, face up
    gyro[0] = gyro[1] = gyro[2] = 0;
    const auto& inputs = motions_[player];
    const auto end = std::upper_bound(inputs.begin(), inputs.end(), frame,
                                      [](uint64_t target, const Active& a) { return target < a.start; });
    bool have_accel = false, have_gyro = false;
    for (auto it = end; it != inputs.begin() && !(have_accel && have_gyro);) {
        const Active& a = *--it;
        if (!live(a, frame)) continue;
        if (a.line->action == Action::kAccel && !have_accel) {
            std::copy_n(a.line->value, 3, accel);
            have_accel = true;
        } else if (a.line->action == Action::kGyro && !have_gyro) {
            std::copy_n(a.line->value, 3, gyro);
            have_gyro = true;
        }
    }
}

PadState Player::pad(int player) const {
    const std::lock_guard l(lock_);
    if (player < 0 || player >= kMaxPlayers) return {};
    auto& pad = pad_cache_[player];
    if (!pad) pad = build_pad(player);
    return *pad;
}

bool Player::touch(float& x, float& y) const {
    const std::lock_guard l(lock_);
    if (touches_.empty()) return false;
    const Line* touching = touches_.back().line;
    touch_to_screen(touching->touch_x, touching->touch_y, x, y);
    return true;
}

std::vector<MotionReading> Player::take_motion(int player) {
    std::vector<MotionReading> out;
    drain_motion(player, out);
    return out;
}

void Player::drain_motion(int player, std::vector<MotionReading>& out) {
    const std::lock_guard l(lock_);
    out.clear();
    if (player < 0 || player >= kMaxPlayers || !motion_players_[player]) return;
    auto& last = motion_read_[player];
    if (last && *last >= frame_) return;
    const uint64_t oldest = oldest_motion_frame(frame_);
    const uint64_t next = last ? std::max(oldest, *last + 1) : frame_;
    out.reserve(static_cast<size_t>(frame_ - next + 1));
    for (uint64_t f = next;; ++f) {
        float accel[3], gyro[3];
        motion_at(player, f, accel, gyro);
        out.push_back(to_host(accel, gyro, motion_time(f)));
        if (f == frame_) break;
    }
    last = frame_;
}

bool Player::connected(int player) const {
    const std::lock_guard l(lock_);
    if (player < 0 || player >= kMaxPlayers) return false;
    const auto& changes = connections_[player];
    const auto next = std::upper_bound(changes.begin(), changes.end(), frame_,
                                      [](uint64_t frame, const auto& change) { return frame < change.first; });
    return next == changes.begin() ? player == 0 : (next - 1)->second;
}

void Player::on_present() {
    const std::lock_guard l(lock_);
    frame_ = frame_offset(frame_, 1);
    const auto expired = [&](const Active& a) { return !live(a, frame_); };
    std::erase_if(touches_, expired);
    std::erase_if(controls_, expired);
    const uint64_t oldest = oldest_motion_frame(frame_);
    for (size_t i = 0; i < pads_.size(); ++i) {
        if (std::erase_if(pads_[i], expired)) pad_cache_[i].reset();
        std::erase_if(motions_[i], [&](const Active& a) { return a.start <= oldest && !live(a, oldest); });
    }
    resolve();
}

void Player::mark(std::string_view name) {
    const std::lock_guard l(lock_);
    if (next_ == script_.lines.size()) return;
    if (const auto wait = mark_waits_.find(name); wait != mark_waits_.end() && frame_ >= prev_start_)
        wait->second.frames.push_back(frame_);
    shot_floor_ = std::max(shot_floor_, frame_offset(frame_, 1));  // this frame's picture was taken at its present
    resolve();
}

void Player::picture_hash(uint64_t frame, uint64_t hash) {
    const std::lock_guard l(lock_);
    if (!pending_hashes_) return;
    if (const auto previous = hashes_.find(frame); previous != hashes_.end()) {
        hash_waits_.at(previous->second).frames.erase(frame);
        hashes_.erase(previous);
    }
    if (const auto wait = hash_waits_.find(hash); wait != hash_waits_.end()) {
        hashes_.emplace(frame, hash);
        wait->second.frames.insert(frame);
    }
    shot_floor_ = std::max(shot_floor_, frame_offset(frame, 1));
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

bool Player::has_shot(uint64_t frame) const {
    const std::lock_guard l(lock_);
    return shots_.contains(frame);
}

bool Player::control_held(std::string_view name) const {
    const std::lock_guard l(lock_);
    return std::ranges::any_of(controls_, [name](const Active& a) { return a.line->name == name; });
}

bool Player::mouse_motion(float& dx, float& dy) const {
    const std::lock_guard l(lock_);
    dx = dy = 0;
    for (const Active& a : controls_)
        if (a.line->action == Action::kMouse) dx += a.line->value[0], dy += a.line->value[1];
    return dx != 0 || dy != 0;
}

size_t Player::waiting() const {
    const std::lock_guard l(lock_);
    return script_.lines.size() - next_;
}

}  // namespace nx::replay
