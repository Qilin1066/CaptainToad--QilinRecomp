// nn::hid and nn::nfp as the game sees them (SDK 8.2): the values it passes and the structures it reads, laid out
// byte for byte (both sides are little endian, guest addresses are host addresses).
#pragma once

#include <cstdint>

namespace nx::hid {

// ---- Npad ids and styles -----------------------------------------------------------------------------------------

enum NpadId : uint32_t {
    kNpadNo1 = 0, kNpadNo8 = 7,
    kNpadOther = 0x10,
    kNpadHandheld = 0x20,
};

// NpadStyleTag bits (NpadStyleSet).
enum NpadStyle : uint32_t {
    kStyleFullKey = 1u << 0,   // Pro Controller
    kStyleHandheld = 1u << 1,  // Joy-Con attached to the console
    kStyleJoyDual = 1u << 2,   // two Joy-Con as one controller
    kStyleJoyLeft = 1u << 3,   // one Joy-Con (L)
    kStyleJoyRight = 1u << 4,  // one Joy-Con (R)
};

enum class NpadJoyHoldType : uint32_t { Vertical = 0, Horizontal = 1 };
enum class NpadJoyAssignmentMode : uint32_t { Dual = 0, Single = 1 };
enum class NpadJoyDeviceType : uint32_t { Left = 0, Right = 1 };

// NpadButton bits (NpadButtonSet).
enum NpadButton : uint64_t {
    kNpadA = 1ull << 0, kNpadB = 1ull << 1, kNpadX = 1ull << 2, kNpadY = 1ull << 3,
    kNpadStickL = 1ull << 4, kNpadStickR = 1ull << 5,
    kNpadL = 1ull << 6, kNpadR = 1ull << 7, kNpadZL = 1ull << 8, kNpadZR = 1ull << 9,
    kNpadPlus = 1ull << 10, kNpadMinus = 1ull << 11,
    kNpadLeft = 1ull << 12, kNpadUp = 1ull << 13, kNpadRight = 1ull << 14, kNpadDown = 1ull << 15,
    kNpadStickLLeft = 1ull << 16, kNpadStickLUp = 1ull << 17, kNpadStickLRight = 1ull << 18, kNpadStickLDown = 1ull << 19,
    kNpadStickRLeft = 1ull << 20, kNpadStickRUp = 1ull << 21, kNpadStickRRight = 1ull << 22, kNpadStickRDown = 1ull << 23,
    kNpadLeftSL = 1ull << 24, kNpadLeftSR = 1ull << 25, kNpadRightSL = 1ull << 26, kNpadRightSR = 1ull << 27,
};

// NpadAttribute bits.
enum NpadAttribute : uint32_t {
    kNpadConnected = 1u << 0, kNpadWired = 1u << 1,
    kNpadLeftConnected = 1u << 2, kNpadLeftWired = 1u << 3,
    kNpadRightConnected = 1u << 4, kNpadRightWired = 1u << 5,
};

constexpr int32_t kStickMax = 0x7FFF;  // AnalogStickMax
constexpr int kNpadStateCountMax = 16;

struct AnalogStickState { int32_t x, y; };

// NpadFullKeyState, NpadHandheldState, NpadJoyDualState, NpadJoyLeftState and NpadJoyRightState all have this layout.
struct NpadState {
    int64_t sampling_number;
    uint64_t buttons;
    AnalogStickState left, right;
    uint32_t attributes;
    uint32_t reserved;
};
static_assert(sizeof(NpadState) == 0x28);

struct DebugPadState {
    int64_t sampling_number;
    uint32_t attributes, buttons;
    AnalogStickState left, right;
};
static_assert(sizeof(DebugPadState) == 0x20);

struct NpadControllerColor { uint32_t main, sub; };  // nn::util::Color4u8 each, R G B A in memory order

// ControllerSupportArg (0x430 bytes) and its result.
constexpr uint32_t kControllerSupportArgSize = 0x430;
struct ControllerSupportResultInfo {
    int8_t player_count;
    uint8_t pad[3];
    uint32_t selected_id;
};
static_assert(sizeof(ControllerSupportResultInfo) == 8);

// ---- Touch screen ------------------------------------------------------------------------------------------------

constexpr int32_t kTouchWidth = 1280, kTouchHeight = 720;
enum TouchAttribute : uint32_t { kTouchStart = 1u << 0, kTouchEnd = 1u << 1 };

struct TouchState {
    int64_t delta_time;
    uint32_t attributes;
    uint32_t finger_id;
    int32_t x, y;
    int32_t diameter_x, diameter_y;
    int32_t rotation_angle;
    uint32_t reserved;
};
static_assert(sizeof(TouchState) == 0x28);

template <int N>
struct TouchScreenState {
    int64_t sampling_number;
    int32_t count;
    uint32_t reserved;
    TouchState touches[N];
};
static_assert(sizeof(TouchScreenState<1>) == 0x38);

// ---- Six-axis sensor ---------------------------------------------------------------------------------------------

// Acceleration in G (gravity points along -z for a controller lying face up), angular velocity in turns per
// second, angle in turns; axes: x to the controller's right, y away from the player (out of its top), z out of its
// face. direction: the controller's own x, y and z axes in the world's frame.
struct Float3 { float x, y, z; };
struct SixAxisSensorState {
    int64_t delta_time_ns;
    int64_t sampling_number;
    Float3 acceleration;
    Float3 angular_velocity;
    Float3 angle;
    Float3 direction[3];
    uint32_t attributes;  // bit 0: connected
    uint32_t reserved;
};
static_assert(sizeof(SixAxisSensorState) == 0x60);
constexpr int kSixAxisStateCountMax = 32;

// The console's own sensor, for a head: `quaternion` (x y z w) turns its axes (x right along the screen, y out of its
// top, z out of its face) into the world's (z up).
struct SevenSixAxisSensorState {
    int64_t timestamp;
    int64_t sampling_number;
    int64_t coordinate_number;
    Float3 acceleration;
    Float3 angular_velocity;
    float quaternion[4];
};
static_assert(sizeof(SevenSixAxisSensorState) == 0x40);

enum class GyroscopeZeroDriftMode : uint32_t { Loose = 0, Standard = 1, Tight = 2 };

// SixAxisSensorHandle and VibrationDeviceHandle: {style index, player index, device index, 0}.
enum StyleIndex : uint8_t { kIndexFullKey = 3, kIndexHandheld = 4, kIndexJoyDual = 5, kIndexJoyLeft = 6, kIndexJoyRight = 7 };
struct DeviceHandle {
    uint8_t style_index, player, device, reserved;
};
constexpr uint32_t pack(DeviceHandle h) {
    return uint32_t(h.style_index) | uint32_t(h.player) << 8 | uint32_t(h.device) << 16 | uint32_t(h.reserved) << 24;
}
constexpr DeviceHandle unpack(uint32_t v) {
    return {uint8_t(v), uint8_t(v >> 8), uint8_t(v >> 16), uint8_t(v >> 24)};
}

// ---- Vibration ---------------------------------------------------------------------------------------------------

struct VibrationValue {
    float amplitude_low, frequency_low, amplitude_high, frequency_high;
    friend bool operator==(const VibrationValue&, const VibrationValue&) = default;
};
static_assert(sizeof(VibrationValue) == 16);
constexpr VibrationValue kVibrationNeutral{0.0f, 160.0f, 0.0f, 320.0f};

struct VibrationModulation {
    float gain_low, frequency_ratio_low, gain_high, frequency_ratio_high;
};
constexpr VibrationModulation kModulationIdentity{1.0f, 1.0f, 1.0f, 1.0f};

enum class VibrationMixMode : uint32_t { None = 0, MaxAmplitude = 1, MaxAmplitudePerSubband = 2, AmplitudeSum = 3 };

struct VibrationFileInfo {
    uint32_t metadata_size;
    uint16_t format_id;
    uint16_t sampling_rate;
    uint32_t data_size;
    int32_t sample_length;
    int32_t is_loop;
    uint32_t loop_start, loop_end;
    int32_t loop_interval;
};
static_assert(sizeof(VibrationFileInfo) == 0x20);

// The objects the game allocates and the SDK's constructors lay out (sizes from those constructors).
namespace layout {
constexpr uint64_t kVtable = 0x00;
constexpr uint64_t kNodeLink = 0x08;       // intrusive list node, kept pointing at itself
constexpr uint64_t kNodeCurrent = 0x18;    // VibrationValue
constexpr uint64_t kNodeInputs = 0x28;     // intrusive list head, kept empty
constexpr uint64_t kNodeSample = 0x38;     // u8
constexpr uint64_t kMixerMode = 0x3c;      // VibrationMixMode
constexpr uint64_t kTargetHasHandle = 0x40;  // u8
constexpr uint64_t kTargetHandle = 0x44;     // u32
constexpr uint64_t kPlayerPlaying = 0x3a;    // u8
constexpr uint64_t kPlayerFileInfo = 0x50;   // VibrationFileInfo
constexpr uint64_t kConnectionLink = 0x08;
constexpr uint64_t kConnectionSource = 0x18;
constexpr uint64_t kConnectionDestination = 0x20;
constexpr uint64_t kConnectionModulation = 0x28;
constexpr uint64_t kNodeSize = 0x40, kMixerSize = 0x40, kTargetSize = 0x48, kWriterSize = 0x40, kPlayerSize = 0x80;
constexpr uint64_t kConnectionSize = 0x38;
}  // namespace layout

// ---- Results -----------------------------------------------------------------------------------------------------

constexpr uint32_t result(uint32_t module, uint32_t description) { return module | description << 9; }
constexpr uint32_t kResultSuccess = 0;
constexpr uint32_t kNfpModule = 115;
constexpr uint32_t kResultNfpDeviceNotFound = result(kNfpModule, 64);
constexpr uint32_t kResultNfpInvalidArgument = result(kNfpModule, 65);
constexpr uint32_t kResultNfpWrongDeviceState = result(kNfpModule, 73);
constexpr uint32_t kResultNfpNfcDisabled = result(kNfpModule, 80);  // nn::nfp not initialised
constexpr uint32_t kHidModule = 202;
constexpr uint32_t kResultNpadNotConnected = result(kHidModule, 710);
constexpr uint32_t kResultControllerSupportCanceled = result(kHidModule, 3101);

// ---- nfp ---------------------------------------------------------------------------------------------------------

enum class NfpDeviceState : uint32_t {
    Initialized = 0, SearchingForTag = 1, TagFound = 2, TagRemoved = 3, TagMounted = 4, Unavailable = 5, Finalized = 6,
};

}  // namespace nx::hid
