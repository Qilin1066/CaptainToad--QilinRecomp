// nx/game/native.h. What is here gives what the game's own gives, to the last bit: the same operations on
// floats in the same order (the build never fuses a multiplication with an addition: -ffp-contract=off), and what an
// unordered comparison does kept. Guest memory is host memory (nx/cpu.h).
#include "nx/game/native.h"

#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <utility>
#include <vector>

#include "nx/runtime.h"

namespace nx::game::native {

namespace {

// ---- the sensors ---------------------------------------------------------------------------------------------------

// al::HitSensorDirector::executeHitCheckGroup(SensorHitGroup*, SensorHitGroup*) const: `hit(a, b)` for each sensor that
// is told of another, in the game's order. A group: how many (+4), their array (+8). A sensor: its kind (+8), its place
// (+0xc), its radius (+0x18), its keeper's host (+0x40). What is told changes none of them.
constexpr uint64_t kSensorKind = 8, kSensorPlace = 0xc, kSensorHost = 0x40;
bool is_noticed(uint64_t sensor) { return (ld<uint32_t>(sensor + kSensorKind) | 2) != 2; }

template <class Hit>
void hit_check(uint64_t first, uint64_t second, Hit&& hit) {
    const int32_t firsts = ld<int32_t>(first + 4), seconds = ld<int32_t>(second + 4);
    if (firsts < 1 || seconds < 1) return;
    const uint64_t a_array = ld<uint64_t>(first + 8), b_array = ld<uint64_t>(second + 8);
    const auto pair = [&](uint64_t a, uint64_t b) {
        if (ld<uint64_t>(a + kSensorHost) == ld<uint64_t>(b + kSensorHost)) return;
        if (is_noticed(b)) hit(a, b);
        if (is_noticed(a)) hit(b, a);
    };
    // The second group's places side by side, eight to a step.
    constexpr int32_t kMost = 256;
    if (firsts < 2 || seconds > kMost) {
        for (int32_t i = 0; i < firsts; ++i) {
            const uint64_t a = ld<uint64_t>(a_array + 8 * uint64_t(i));
            std::array<float, 4> p;
            std::memcpy(p.data(), reinterpret_cast<const void*>(a + kSensorPlace), 16);
            for (int32_t j = 0; j < seconds; ++j) {
                const uint64_t b = ld<uint64_t>(b_array + 8 * uint64_t(j));
                std::array<float, 4> q;
                std::memcpy(q.data(), reinterpret_cast<const void*>(b + kSensorPlace), 16);
                const float x = p[0] - q[0], y = p[1] - q[1], z = p[2] - q[2], r = p[3] + q[3];
                if (!((x * x + y * y) + z * z >= r * r)) pair(a, b);  // (not a number: a hit, as the game has it)
            }
        }
        return;
    }
    std::array<float, kMost> xs, ys, zs, rs;
    for (int32_t j = 0; j < seconds; ++j) {
        std::array<float, 4> q;
        std::memcpy(q.data(), reinterpret_cast<const void*>(ld<uint64_t>(b_array + 8 * uint64_t(j)) + kSensorPlace), 16);
        xs[size_t(j)] = q[0], ys[size_t(j)] = q[1], zs[size_t(j)] = q[2], rs[size_t(j)] = q[3];
    }
    const size_t filled = (size_t(seconds) + 7) & ~size_t(7);
    for (size_t j = size_t(seconds); j < filled; ++j) xs[j] = ys[j] = zs[j] = rs[j] = 0;
    for (int32_t i = 0; i < firsts; ++i) {
        const uint64_t a = ld<uint64_t>(a_array + 8 * uint64_t(i));
        std::array<float, 4> p;
        std::memcpy(p.data(), reinterpret_cast<const void*>(a + kSensorPlace), 16);
        for (size_t j = 0; j < filled; j += 8) {
            uint32_t any = 0;
            std::array<uint32_t, 8> close;
            for (size_t k = 0; k < 8; ++k) {
                const float x = p[0] - xs[j + k], y = p[1] - ys[j + k], z = p[2] - zs[j + k], r = p[3] + rs[j + k];
                close[k] = !((x * x + y * y) + z * z >= r * r);
            }
            for (size_t k = 0; k < 8; ++k) any |= close[k];
            if (any) [[unlikely]]
                for (size_t k = 0; k < 8 && j + k < size_t(seconds); ++k)
                    if (close[k]) pair(a, ld<uint64_t>(b_array + 8 * (j + k)));
        }
    }
}

// al::HitSensor::addHitSensor(HitSensor*): into its array (+0x20) while there is room (+0x1c, how many so far +0x1e)
constexpr uint64_t kHitsMost = 0x1c, kHits = 0x1e, kHitArray = 0x20;
void hit_check_group(CPU& c) {
    hit_check(c.x[1], c.x[2], [](uint64_t a, uint64_t b) {
        const uint16_t n = ld<uint16_t>(a + kHits);
        if (n >= ld<uint16_t>(a + kHitsMost)) return;
        st<uint64_t>(ld<uint64_t>(a + kHitArray) + 8 * uint64_t(n), b);
        st<uint16_t>(a + kHits, uint16_t(n + 1));
    });
}

// ---- checking ---------------------------------------------------------------------------------------------------------

enum Which : size_t { kHitCheckGroup, kCount };
std::array<Fn, kCount> g_original{};
std::atomic<uint64_t> g_calls{0}, g_different{0};

void report(size_t which, uint64_t ours, uint64_t game) {
    const uint64_t n = g_different.fetch_add(1, std::memory_order_relaxed);
    if (n < 50)
        log("native: main+%#x gave %#llx, the game's own %#llx", functions()[which].offset, static_cast<unsigned long long>(ours),
            static_cast<unsigned long long>(game));
}

// The sensors' hits: ours only written down, the game's own done; then each sensor told of has just those.
void check_hits(CPU& c) {
    struct Told {
        uint64_t sensor, other;
        uint16_t at;
    };
    std::vector<Told> told;
    std::vector<std::pair<uint64_t, uint16_t>> counts;
    const auto count_of = [&](uint64_t s) -> uint16_t& {
        for (auto& [sensor, n] : counts)
            if (sensor == s) return n;
        return counts.emplace_back(s, ld<uint16_t>(s + kHits)).second;
    };
    const uint64_t groups[2] = {c.x[1], c.x[2]};
    for (const uint64_t g : groups)
        for (int32_t k = 0; k < ld<int32_t>(g + 4); ++k) count_of(ld<uint64_t>(ld<uint64_t>(g + 8) + 8 * uint64_t(k)));
    hit_check(groups[0], groups[1], [&](uint64_t a, uint64_t b) {
        uint16_t& n = count_of(a);
        if (n < ld<uint16_t>(a + kHitsMost)) told.push_back({a, b, n++});
    });
    g_original[kHitCheckGroup](c);
    g_calls.fetch_add(1, std::memory_order_relaxed);
    for (const auto& [sensor, n] : counts)
        if (n != ld<uint16_t>(sensor + kHits)) return report(kHitCheckGroup, n, ld<uint16_t>(sensor + kHits));
    for (const Told& t : told)
        if (const uint64_t has = ld<uint64_t>(ld<uint64_t>(t.sensor + kHitArray) + 8 * uint64_t(t.at)); has != t.other)
            return report(kHitCheckGroup, t.other, has);
}

constexpr std::array<Function, kCount> kFunctions = {{
    {"_ZNK2al17HitSensorDirector20executeHitCheckGroupEPNS_14SensorHitGroupES2_", 0x3095b0, {0xa9bb67fa, 0xa9015ff8},
     hit_check_group, check_hits},
}};

}  // namespace

Mode mode() {
    static const Mode m = [] {
        const char* e = std::getenv("TOAD_NATIVE");
        const std::string_view v = e ? e : "";
        if (v == "off" || v == "0") return Mode::Off;
        return v == "check" ? Mode::Check : Mode::On;
    }();
    return m;
}

std::span<const Function> functions() { return kFunctions; }
void set_original(size_t index, Fn fn) { g_original[index] = fn; }
Checked checked() { return {g_calls.load(std::memory_order_relaxed), g_different.load(std::memory_order_relaxed)}; }

}  // namespace nx::game::native
