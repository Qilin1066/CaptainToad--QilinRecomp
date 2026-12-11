// The NVN device: nvnDeviceGetInteger's answers and the device's own procs.
#include <map>

#include "nvn.hpp"

namespace nx::nvn {

namespace {

// nvnDeviceGetInteger(const NVNdevice*, NVNdeviceInfo pname, int* value): the limits and alignments the driver
// reports. "Provisional" values are fields the real driver fills in its device struct at initialization.
const std::map<uint32_t, int32_t> kDeviceInfo = {
    {0, 0x35},   // API major: the game requires 53
    {1, 0x139},  // API minor: the game requires 312 or later
    {2, 0xe},
    {3, 0x10000},
    {4, 0x100},
    {5, 0x8},
    {6, 0x10},
    {7, 0x4},
    {8, 0x10},
    {9, 0x20},
    {10, 0x10},
    {11, 0x4},
    {12, 0x4},
    {13, 0x4},
    {14, 0x10},
    {15, 0x20},
    {16, 0x20},
    {17, 0x100},
    {18, 0x100},
    {19, 0x4},
    {20, 0x8},
    {21, 0x200},
    {22, 0x100},
    {23, 0x2},  // provisional: the driver reads [dev+0xb4]
    {24, 0x1000},  // provisional: the driver reads [dev+0xb4]*[dev+0xac]
    {25, 0x1000},
    {26, 0x20000},
    {27, 0x10},
    {28, 0x600},
    {29, 0x400},
    {30, 0x40},
    {31, 0x600},
    {32, 0xffff},
    {33, 0xffff},
    {34, 0xffff},
    {35, 0x8},
    {36, 0x100000},
    {37, 0x1000},
    {38, 0x10},
    {39, 0x1000},
    {40, 0x1},
    {41, 0x1},
    {42, 0x1},
    {43, 0x40000},  // provisional: the driver reads [dev+0x20]<<10
    {44, 0xf},
    {45, 0x0},  // provisional: the driver reads [dev+0x3c]
    // The GPU code versions shader binaries may have: major max, major min, minor max, minor min. Shaders are
    // translated here, so every version this major has is taken.
    {46, 0x1},
    {47, 0x1},
    {48, 0xff},
    {49, 0x0},
    {50, 0x1},
    {51, 0x8},
    {52, 0x8},
    {53, 0x4},
    {54, 0x20},
    {55, 0x800},  // provisional: the driver reads [dev+0xac]
    {56, 0x0},  // provisional: the driver reads [dev+0x44]
    {57, 0x80},
    {58, 0x0},  // provisional: the driver reads [dev+0xc8]
    {59, 0x1},  // provisional: the driver reads !byte[dev+0x1b1d]
    {60, 0x4},
    {61, 0x0},  // provisional: the driver reads [dev+0x28]
    {62, 0x0},  // provisional: the driver reads [dev+0x40]
    {63, 0x0},  // provisional: the driver reads [dev+0x2c]
    {64, 0x0},  // provisional: the driver reads [dev+0x30]
    {65, 0x0},  // provisional: the driver reads [dev+0x34]
    {66, 0x1},
    {67, 0x1},
    {68, 0x1},
    {69, 0x1},
    {70, 0x5},
    {71, 0x1},
    {72, 0x1},
    {73, 0x1},
    {74, 0x1},
    {75, 0x1},
    {76, 0x1},
    {77, 0x10},
    {78, 0x400},
    {79, 0x20},
    {80, 0x1000},
    {81, 0x10000},
    {82, 0x10000},
    {83, 0x100},
    {84, 0x4000},
    {85, 0x40000},
    {86, 0x1000},
    {87, 0x1},
    {88, 0x4},
    {89, 0x2},
    {90, 0x0},
    {91, 0x1000},
    {92, 0x4000},
    {93, 0x1000},
    {94, 0x80},
    {95, 0x20},
    {96, 0xffff},
    {97, 0x1},
    {98, 0x0},  // provisional: the driver reads [dev+0xbc]
};

void device_get_integer(CPU& c) {
    const uint32_t pname = uint32_t(c.x[1]);
    auto it = kDeviceInfo.find(pname);
    if (it == kDeviceInfo.end()) log("nvn: nvnDeviceGetInteger(%u) unknown -> 0 (lr %s)", pname, describe(c.x[30]).c_str());
    if (c.x[2]) st<int32_t>(c.x[2], it == kDeviceInfo.end() ? 0 : it->second);
}
NX_HLE("nvnDeviceGetInteger", device_get_integer);

// GPU timestamps count at 614.4 MHz (the system tick's 19.2 MHz times 32): a nanosecond is 384/625 of a tick.
constexpr uint64_t ticks_to_ns(uint64_t ticks) { return ticks / 384 * 625 + ticks % 384 * 625 / 384; }

// uint64_t (const NVNdevice*): now, on the system tick's clock (a replay's fixed one under TOAD_REPLAY).
void device_current_timestamp(CPU& c) { c.x[0] = ticks_to_ns(system_tick() * 32); }
NX_HLE("nvnDeviceGetCurrentTimestampInNanoseconds", device_current_timestamp);

// uint64_t (const NVNdevice*, const NVNcounterData*): a counter report's timestamp (its second word, GPU ticks).
void device_timestamp(CPU& c) { c.x[0] = c.x[1] ? ticks_to_ns(ld<uint64_t>(c.x[1] + 8)) : 0; }
NX_HLE("nvnDeviceGetTimestampInNanoseconds", device_timestamp);

}  // namespace

}  // namespace nx::nvn
