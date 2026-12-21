// The NVN device: nvnDeviceGetInteger's answers and the device's own procs.
#include <iterator>
#include <utility>

#include "nvn.hpp"

namespace nx::nvn {

namespace {

// nvnDeviceGetInteger(const NVNdevice*, NVNdeviceInfo pname, int* value): the limits and alignments the driver
// reports. "Provisional" values are fields the real driver fills in its device struct at initialization.
constexpr std::pair<uint32_t, int32_t> kDeviceInfo[] = {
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

static_assert([] {
    for (size_t i = 0; i < std::size(kDeviceInfo); ++i)
        if (kDeviceInfo[i].first != i) return false;
    return true;
}());

void device_get_integer(CPU& c) {
    const uint32_t pname = uint32_t(c.x[1]);
    const bool known = pname < std::size(kDeviceInfo);
    if (!known) log("nvn: nvnDeviceGetInteger(%u) unknown -> 0 (lr %s)", pname, describe(c.x[30]).c_str());
    if (c.x[2]) st<int32_t>(c.x[2], known ? kDeviceInfo[pname].second : 0);
}
NX_HLE("nvnDeviceGetInteger", device_get_integer);

// NVNboolean nvnDeviceInitialize(NVNdevice*, const NVNdeviceBuilder*): the host is the device.
void device_initialize(CPU& c) { c.x[0] = 1; }
NX_HLE("nvnDeviceInitialize", device_initialize);

// GPU timestamps (NVNcounterData's second word) count at 614.4 MHz: nanoseconds * 384 / 625. The system tick counts
// at 19.2 MHz: nanoseconds * 12 / 625.
uint64_t ticks_to_ns(uint64_t ticks, uint64_t per_625ns) {
    const uint64_t whole = ticks / per_625ns;
    const uint64_t fractional = ticks % per_625ns * 625 / per_625ns;
    return whole > (UINT64_MAX - fractional) / 625 ? UINT64_MAX : whole * 625 + fractional;
}

// uint64_t (const NVNdevice*): the GPU's time now.
void device_current_timestamp(CPU& c) { c.x[0] = ticks_to_ns(system_tick(), 12); }
NX_HLE("nvnDeviceGetCurrentTimestampInNanoseconds", device_current_timestamp);

// uint64_t (const NVNdevice*, const NVNcounterData*): a reported timestamp in nanoseconds.
void device_timestamp(CPU& c) { c.x[0] = c.x[1] ? ticks_to_ns(ld<uint64_t>(c.x[1] + 8), 384) : 0; }
NX_HLE("nvnDeviceGetTimestampInNanoseconds", device_timestamp);

// Fast-clear values only speed clears up on the console; Z-cull storage only saves the GPU work: none here (agl
// sizes its Z-cull buffers by this and saves into them with SaveZCullData, which does nothing).
void device_nothing(CPU&) {}
NX_HLE("nvnDeviceRegisterFastClearColor", device_nothing);
NX_HLE("nvnDeviceRegisterFastClearColori", device_nothing);
NX_HLE("nvnDeviceRegisterFastClearColorui", device_nothing);
NX_HLE("nvnDeviceRegisterFastClearDepth", device_nothing);
void zcull_storage_size(CPU& c) { c.x[0] = 0; }  // size_t (const NVNtexture*)
NX_HLE("nvnTextureGetZCullStorageSize", zcull_storage_size);

}  // namespace

}  // namespace nx::nvn
