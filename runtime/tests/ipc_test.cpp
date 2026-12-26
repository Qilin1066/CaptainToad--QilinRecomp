#include "ipc.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

#include "nx/runtime.h"

namespace nx {
namespace {
std::map<uint32_t, std::shared_ptr<KObject>> handles;
uint32_t next_handle = 1;
}

uint32_t handle_add(std::shared_ptr<KObject> object) {
    const uint32_t handle = next_handle++;
    handles.emplace(handle, std::move(object));
    return handle;
}

std::shared_ptr<KObject> handle_get(uint32_t handle) {
    const auto it = handles.find(handle);
    return it == handles.end() ? nullptr : it->second;
}

void handle_close(uint32_t handle) { handles.erase(handle); }
void log(const char*, ...) {}
void stub_hit(const char*, std::string_view) {}
bool stub_report_enabled() { return false; }
uint64_t kernel_alloc(uint64_t, uint64_t) { return 0; }
bool commit(uint64_t, uint64_t) { return false; }
void vm_set(uint64_t, uint64_t, uint32_t, uint32_t) {}
bool g_trace = false;

namespace {
// Requests at random, each written word by word after the message format's description, to a service that notes what
// reached it: every descriptor, handle and argument must arrive as it was sent, wherever the message's parts end up.
int random_requests() {
    uint32_t seed = 20261225;
    const auto next = [&](uint32_t below) {
        seed ^= seed << 13, seed ^= seed >> 17, seed ^= seed << 5;
        return seed % below;
    };
    struct Seen {
        std::vector<Buffer> x, a, b, c;
        std::vector<uint32_t> copy, move;
        std::vector<uint8_t> in;
        uint64_t pid = 0;
        int calls = 0;
    } seen;
    register_service("random", [&seen] {
        auto service = std::make_shared<Service>("random");
        service->cmds[77] = [&seen](IpcCtx& context) {
            seen = {context.x, context.a, context.b, context.c, context.in_copy, context.in_move,
                    {context.in, context.in + context.in_size}, context.pid, seen.calls + 1};
            context.push<uint32_t>(0x600D);
            return 0u;
        };
        return service;
    });
    const auto same = [](const std::vector<Buffer>& l, const std::vector<Buffer>& r) {
        return std::equal(l.begin(), l.end(), r.begin(), r.end(),
                          [](const Buffer& p, const Buffer& q) { return p.addr == q.addr && p.size == q.size; });
    };
    uint64_t handle = 0;
    if (ipc_connect("random", &handle)) return 1;
    CPU cpu{};
    for (int round = 0; round < 20000; ++round) {
        alignas(16) std::array<uint32_t, 192> words{};
        const size_t shift = next(4);  // (the message needn't start on 16 bytes; its raw data is aligned by address)
        uint32_t* const w = words.data() + shift;
        const size_t capacity = (words.size() - shift) * 4;
        std::vector<Buffer> x(next(4)), a(next(4)), b(next(4)), c(next(5));
        const std::vector<uint32_t> copy(next(3), 0x100 + next(99)), move(next(3), 0x200 + next(99));
        const bool pid = next(2);
        const uint64_t who = pid ? uint64_t(next(1u << 30)) << 20 | next(1u << 20) : 0;
        const auto address = [&] { return uint64_t(next(128)) << 32 | next(0xFFFFFFFF); };
        size_t p = 2;
        if (pid || !copy.empty() || !move.empty()) {
            w[p++] = uint32_t(pid) | uint32_t(copy.size()) << 1 | uint32_t(move.size()) << 5;
            if (pid) w[p++] = uint32_t(who), w[p++] = uint32_t(who >> 32);
            for (const uint32_t h : copy) w[p++] = h;
            for (const uint32_t h : move) w[p++] = h;
        }
        const bool special = p > 2;
        for (Buffer& d : x) {
            d = {address(), next(0x10000)};
            w[p++] = next(64) | uint32_t(d.addr >> 36 & 7) << 6 | uint32_t(d.addr >> 32 & 15) << 12 | uint32_t(d.size) << 16;
            w[p++] = uint32_t(d.addr);
        }
        for (auto* const list : {&a, &b})
            for (Buffer& d : *list) {
                d = {address(), uint64_t(next(16)) << 32 | next(0xFFFFFFFF)};
                w[p++] = uint32_t(d.size), w[p++] = uint32_t(d.addr);
                w[p++] = next(4) | uint32_t(d.addr >> 36 & 7) << 2 | uint32_t(d.size >> 32) << 24 | uint32_t(d.addr >> 32 & 15) << 28;
            }
        const size_t raw = p, pad = (0 - (reinterpret_cast<uintptr_t>(w + p) / 4)) & 3;
        std::vector<uint8_t> in(4 * next(12));
        for (uint8_t& v : in) v = uint8_t(next(256));
        w[p + pad] = 0x49434653, w[p + pad + 2] = 77;
        if (!in.empty()) std::memcpy(w + p + pad + 4, in.data(), in.size());
        // (16 bytes of padding in all, before and after, are always counted)
        const size_t data = 4 + 4 + in.size() / 4;
        p += data;
        for (Buffer& d : c) {
            d = {address() & 0xFFFFFFFFFFFFull, next(0x10000)};
            w[p++] = uint32_t(d.addr), w[p++] = uint32_t(d.addr >> 32) | uint32_t(d.size) << 16;
        }
        w[0] = 4 | uint32_t(x.size()) << 16 | uint32_t(a.size()) << 20 | uint32_t(b.size()) << 24;
        w[1] = uint32_t(data) | (c.empty() ? 0u : uint32_t(c.size() + (c.size() == 1 ? 1 : 2))) << 10 | uint32_t(special) << 31;
        const int before = seen.calls;
        const uint32_t result = ipc_request(cpu, uint32_t(handle), reinterpret_cast<uint64_t>(w), capacity);
        if (result || seen.calls != before + 1 || !same(seen.x, x) || !same(seen.a, a) || !same(seen.b, b) ||
            !same(seen.c, c) || seen.copy != copy || seen.move != move || seen.pid != who || seen.in != in) {
            std::printf("random request %d (result %x, raw data at word %zu) didn't arrive as sent\n", round, result, raw);
            return 1;
        }
        // The answer: SFCO on 16 bytes, no error, the value.
        const size_t out = 2 + ((0 - (reinterpret_cast<uintptr_t>(w + 2) / 4)) & 3);
        if (w[out] != 0x4F434653 || w[out + 2] || w[out + 4] != 0x600D) return 1;
    }
    return 0;
}
}  // namespace
}

int main() {
    if (nx::random_requests()) return 9;
    constexpr uint32_t sfci = 0x49434653, sfco = 0x4f434653;
    nx::CPU cpu{};
    alignas(16) std::array<uint32_t, 64> words{};
    const auto request = [&](uint32_t handle, size_t capacity) {
        return nx::ipc_request(cpu, handle, reinterpret_cast<uint64_t>(words.data()), capacity);
    };
    nx::register_service("fixture", [] {
        auto service = std::make_shared<nx::Service>("fixture");
        service->cmds[3] = [](nx::IpcCtx& context) {
            context.push<uint32_t>(context.arg<uint32_t>(0) + 1);
            return 0u;
        };
        return service;
    });
    uint64_t sm = 0;
    if (nx::ipc_connect("sm:", &sm)) return 1;
    words[0] = 17;
    words[1] = 2;
    std::memcpy(words.data() + 2, "fixture", 8);
    if (request(uint32_t(sm), sizeof words) || words[2] != 32 || words[4] != 0) return 2;
    const uint32_t service = words[3];

    words.fill(0);
    words[0] = 19;
    words[1] = 1;
    words[2] = 7;
    words[4] = 1234;
    if (request(service, 16) || words[3] != 8 || words[4] != 1234) return 3;

    // A command the service doesn't have: sf's UnknownCommandId, not success.
    words.fill(0);
    words[0] = 16 + 9;
    if (request(service, 16) || words[2] != (10u | (221u << 9))) return 7;
    // A named port that isn't there: NotFound.
    uint64_t missing = 0;
    if (nx::ipc_connect("nosuch", &missing) != 0xF201) return 8;

    words.fill(0);
    words[0] = 5;
    words[1] = 8;
    words[4] = sfci;
    if (request(service, sizeof words) || words[4] != sfco || words[8] == 0) return 4;
    const uint32_t object = words[8];

    words.fill(0);
    words[0] = 4;
    words[1] = 15;
    words[4] = 1 | (20u << 16);
    words[5] = object;
    words[8] = sfci;
    words[10] = 3;
    words[12] = 42;
    if (request(service, sizeof words) || words[8] != sfco || words[12] != 43) return 5;

    words.fill(0);
    words[0] = 15;
    if (request(service, 8) || nx::handle_get(service)) return 6;
    std::puts("TIPC, CMIF and domain responses, unknown commands and ports passed");
}
