#include "ipc.h"

#include <array>
#include <cstdio>
#include <map>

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
}

int main() {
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
