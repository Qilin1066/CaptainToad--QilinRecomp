// nn::vi (the display and the game's layer) and nv:: (graphics driver setup), answered on the host. The layer's
// "native window" is what the game hands to NVN's window builder; the NVN layer turns it into the host's window.
// The display's vsync is a kernel event a host thread signals at the guest's rate (nx::pacing: the console's 60 Hz,
// or the player's frame cap), on a drift-free schedule; under a replay whose threads take turns (guest_sched.h), the
// scheduler signals it on the guest's clock.
#include <atomic>
#include <memory>
#include <mutex>

#include <nx/pacing/pacing.hpp>
#include <nx/runtime.h>

#include "kernel.h"
#include "platform.hpp"
#include "guest_sched.h"

namespace nx {

namespace {

// Opaque values: the game passes them back, never reads through them.
constexpr uint64_t kDisplay = 0x00D15B1A;
constexpr uint64_t kLayer = 0x000014E2;
constexpr uint64_t kNativeWindow = 0x0000317D;

void vi_ok(CPU& c) { c.x[0] = 0; }
NX_HLE("_ZN2nn2vi10InitializeEv", vi_ok);
NX_HLE("_ZN2nn2vi19SetLayerScalingModeEPNS0_5LayerENS0_11ScalingModeE", vi_ok);

void open_default_display(CPU& c) {
    st<uint64_t>(c.x[0], kDisplay);
    c.x[0] = 0;
}
NX_HLE("_ZN2nn2vi18OpenDefaultDisplayEPPNS0_7DisplayE", open_default_display);

void create_layer(CPU& c) {
    st<uint64_t>(c.x[0], kLayer);
    c.x[0] = 0;
}
NX_HLE("_ZN2nn2vi11CreateLayerEPPNS0_5LayerEPNS0_7DisplayE", create_layer);

void get_native_window(CPU& c) {
    st<uint64_t>(c.x[0], kNativeWindow);
    c.x[0] = 0;
}
NX_HLE("_ZN2nn2vi15GetNativeWindowEPPvPNS0_5LayerE", get_native_window);

void nv_nothing(CPU&) {}
NX_HLE("_ZN2nv18InitializeGraphicsEPvm", nv_nothing);
NX_HLE("_ZN2nv20SetGraphicsAllocatorEPFPvmmS0_EPFvS0_S0_EPFS0_S0_mS0_ES0_", nv_nothing);
NX_HLE("_ZN2nv28SetGraphicsDevtoolsAllocatorEPFPvmmS0_EPFvS0_S0_EPFS0_S0_mS0_ES0_", nv_nothing);

std::shared_ptr<EventState> g_vsync = std::make_shared<EventState>();

void vsync_thread(void*) {
    plat::set_thread_name("vsync");
    plat::game_thread();  // (its ticks are the game's clock)
    pacing::run_vsync([](void*) { signal_event(*g_vsync); }, nullptr);  // ticks missed while held up are skipped
}

// GetDisplayVsyncEvent(os::SystemEventType*, Display*): the game gets the event as an nn::os SystemEvent
// (AttachSystemEvent with our handles, auto clear: each wait takes one vsync).
void get_display_vsync_event(CPU& c) {
    auto r = std::make_shared<KEvent>(), w = std::make_shared<KEvent>();
    r->state = w->state = g_vsync;
    const uint32_t hr = handle_add(r), hw = handle_add(w);
    const uint64_t attach = find_symbol("_ZN2nn2os17AttachSystemEventEPNS0_15SystemEventTypeEjbjbNS0_14EventClearModeE");
    if (!attach) fatal("nn::os::AttachSystemEvent not found");
    uint64_t saved[31];
    for (int k = 0; k < 31; k++) saved[k] = c.x[k];
    c.x[1] = hr, c.x[2] = 1, c.x[3] = hw, c.x[4] = 1, c.x[5] = 1;  // x0: the SystemEventType; 1: AutoClear
    call(c, attach);
    for (int k = 0; k < 31; k++) c.x[k] = saved[k];
    static std::once_flag once;
    std::call_once(once, [] {
        if (sched::on())  // a replay: each 60th of a second of the guest's time
            sched::set_vsync([] { signal_event(*g_vsync); });
        else
            plat::start_thread(vsync_thread, nullptr, 1u << 20);
    });
    c.x[0] = 0;
}
NX_HLE("_ZN2nn2vi20GetDisplayVsyncEventEPNS_2os15SystemEventTypeEPNS0_7DisplayE", get_display_vsync_event);

// nn::os::CreateSystemEvent(SystemEventType*, EventClearMode, bool interProcess): the sdk does not export it. A new
// kernel event, attached as AttachSystemEvent would (both handles managed by the event).
void create_system_event(CPU& c) {
    auto state = std::make_shared<EventState>();
    auto r = std::make_shared<KEvent>(), w = std::make_shared<KEvent>();
    r->state = w->state = state;
    const uint32_t hr = handle_add(r), hw = handle_add(w);
    const uint64_t attach = find_symbol("_ZN2nn2os17AttachSystemEventEPNS0_15SystemEventTypeEjbjbNS0_14EventClearModeE");
    if (!attach) fatal("nn::os::AttachSystemEvent not found");
    uint64_t saved[31];
    for (int k = 0; k < 31; k++) saved[k] = c.x[k];
    const uint64_t clear_mode = c.x[1];
    c.x[1] = hr, c.x[2] = 1, c.x[3] = hw, c.x[4] = 1, c.x[5] = clear_mode;
    call(c, attach);
    for (int k = 0; k < 31; k++) c.x[k] = saved[k];
    c.x[0] = 0;
}
NX_HLE("_ZN2nn2os17CreateSystemEventEPNS0_15SystemEventTypeENS0_14EventClearModeEb", create_system_event);

}  // namespace

}  // namespace nx
