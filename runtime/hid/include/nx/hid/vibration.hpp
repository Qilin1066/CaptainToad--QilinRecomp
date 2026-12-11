// Vibration without the game: the vibration file format, the node graph's mixing and a file player, as the SDK's
// VibrationNode family behaves (pull model: every update each node takes its inputs' current values once).
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

#include "nx/hid/types.hpp"

namespace nx::hid {

// A vibration file (.bnvib): a header (metadata size, format 3, 200 samples a second, then loop start and end and
// the loop interval when the metadata holds them), the data size and four bytes per sample.
struct VibrationFile {
    VibrationFileInfo info{};
    const uint8_t* samples = nullptr;  // sample_length * 4 bytes
};
bool parse_vibration_file(std::span<const uint8_t> file, VibrationFile& out);
VibrationValue decode_vibration_sample(const uint8_t sample[4]);

// What a node's inputs give it: each input's current value, scaled by its connection's modulation.
VibrationValue modulate(const VibrationValue& v, const VibrationModulation& m);
// A mixer's output from its (modulated) inputs; `current` is what it held before.
VibrationValue mix(VibrationMixMode mode, std::span<const VibrationValue> inputs);

// A VibrationPlayer's playback state.
class VibrationFilePlayer {
public:
    bool load(std::span<const uint8_t> file);  // stopped, at the start; false (and unloaded) if the file is bad
    void play();
    void stop();
    void set_loop(bool loop);
    void set_position(int position);
    bool loaded() const { return loaded_; }
    bool playing() const { return playing_; }
    const VibrationFileInfo& info() const { return file_.info; }
    // The next sample (one per update); `current` is the node's value before it, kept while paused.
    VibrationValue next(const VibrationValue& current);
    // The value at a position, neutral outside the file.
    VibrationValue at(int position) const;
private:
    VibrationFile file_{};
    bool loaded_ = false, playing_ = false, loop_ = false;
    int last_ = 0, position_ = 0;
    int loop_start_ = 0, loop_end_ = 0, loop_interval_ = 0;
};

}  // namespace nx::hid
