// The game's nn::nfp imports: one NFC reader (the first player's controller) that never finds an amiibo. The
// game can look for one, and the player can only cancel; nothing is ever read or written.
#include <cstring>

#include <nx/runtime.h>

#include "state.hpp"

namespace nx::hid::detail {

namespace {

constexpr const char* kCreateSystemEvent = "_ZN2nn2os17CreateSystemEventEPNS0_15SystemEventTypeENS0_14EventClearModeEb";
constexpr uint32_t kAutoClear = 1;

struct Nfp {
    bool initialized = false;
    NfpDeviceState state = NfpDeviceState::Initialized;
};
Nfp g_nfp;

// The reader's handle: {npad id, 0}. Only the first player's.
bool our_device(uint64_t handle_ref) {
    return handle_ref && ld<uint32_t>(handle_ref) == first_player_id();
}

// An event the game waits on, never signalled: made by the game's own nn::os.
void make_event(CPU& c, uint64_t event) {
    if (!event) return;
    c.x[0] = event;
    c.x[1] = kAutoClear;
    c.x[2] = 0;  // not shared with another process
    call(c, hle_address(kCreateSystemEvent));
}

void Initialize(CPU& c) {
    std::lock_guard lk(lock());
    g_nfp.initialized = true;
    g_nfp.state = NfpDeviceState::Initialized;
    c.x[0] = kResultSuccess;
}
void Finalize(CPU& c) {
    std::lock_guard lk(lock());
    g_nfp = Nfp{};
    c.x[0] = kResultSuccess;
}
void ListDevices(CPU& c) {  // (DeviceHandle* out, int* count, int max) -> Result
    std::lock_guard lk(lock());
    const uint64_t out = c.x[0], count = c.x[1];
    const int max = int(c.x[2]);
    if (!out || !count || max < 1) {
        c.x[0] = kResultNfpInvalidArgument;
        return;
    }
    st<uint32_t>(out, first_player_id());
    st<uint32_t>(out + 4, 0);
    st<int32_t>(count, 1);
    c.x[0] = kResultSuccess;
}
void AttachAvailabilityChangeEvent(CPU& c) {  // (SystemEventType*)
    make_event(c, c.x[0]);
    c.x[0] = kResultSuccess;
}
void AttachEvent(CPU& c) {  // AttachActivateEvent / AttachDeactivateEvent(SystemEventType*, const DeviceHandle&) -> Result
    const uint64_t event = c.x[0];
    bool ours;
    {
        std::lock_guard lk(lock());
        ours = our_device(c.x[1]);
    }
    if (!ours) {
        c.x[0] = kResultNfpDeviceNotFound;
        return;
    }
    make_event(c, event);
    c.x[0] = kResultSuccess;
}
void StartDetection(CPU& c) {
    std::lock_guard lk(lock());
    if (!our_device(c.x[0])) {
        c.x[0] = kResultNfpDeviceNotFound;
        return;
    }
    g_nfp.state = NfpDeviceState::SearchingForTag;
    c.x[0] = kResultSuccess;
}
void StopDetection(CPU& c) {
    std::lock_guard lk(lock());
    if (!our_device(c.x[0])) {
        c.x[0] = kResultNfpDeviceNotFound;
        return;
    }
    g_nfp.state = NfpDeviceState::Initialized;
    c.x[0] = kResultSuccess;
}
void GetDeviceState(CPU& c) {  // (const DeviceHandle&) -> DeviceState
    std::lock_guard lk(lock());
    c.x[0] = uint32_t(!g_nfp.initialized ? NfpDeviceState::Unavailable
                      : our_device(c.x[0]) ? g_nfp.state
                                           : NfpDeviceState::Unavailable);
}
void GetNpadId(CPU& c) {  // (NpadIdType* out, const DeviceHandle&) -> Result
    std::lock_guard lk(lock());
    if (!c.x[0] || !our_device(c.x[1])) {
        c.x[0] = kResultNfpDeviceNotFound;
        return;
    }
    st<uint32_t>(c.x[0], first_player_id());
    c.x[0] = kResultSuccess;
}
// Mount, Unmount, GetTagInfo, GetModelInfo: there's never a tag.
void NoTag(CPU& c) { c.x[0] = kResultNfpWrongDeviceState; }

}  // namespace

void reset_nfp() { g_nfp = Nfp{}; }

}  // namespace nx::hid::detail

namespace nx {

using namespace hid::detail;

NX_HLE("_ZN2nn3nfp10InitializeEv", Initialize);
NX_HLE("_ZN2nn3nfp8FinalizeEv", Finalize);
NX_HLE("_ZN2nn3nfp11ListDevicesEPNS0_12DeviceHandleEPii", ListDevices);
NX_HLE("_ZN2nn3nfp29AttachAvailabilityChangeEventEPNS_2os15SystemEventTypeE", AttachAvailabilityChangeEvent);
NX_HLE("_ZN2nn3nfp19AttachActivateEventEPNS_2os15SystemEventTypeERKNS0_12DeviceHandleE", AttachEvent);
NX_HLE("_ZN2nn3nfp21AttachDeactivateEventEPNS_2os15SystemEventTypeERKNS0_12DeviceHandleE", AttachEvent);
NX_HLE("_ZN2nn3nfp14StartDetectionERKNS0_12DeviceHandleE", StartDetection);
NX_HLE("_ZN2nn3nfp13StopDetectionERKNS0_12DeviceHandleE", StopDetection);
NX_HLE("_ZN2nn3nfp14GetDeviceStateERKNS0_12DeviceHandleE", GetDeviceState);
NX_HLE("_ZN2nn3nfp9GetNpadIdEPjRKNS0_12DeviceHandleE", GetNpadId);
NX_HLE("_ZN2nn3nfp5MountERKNS0_12DeviceHandleENS0_9ModelTypeENS0_11MountTargetE", NoTag);
NX_HLE("_ZN2nn3nfp7UnmountERKNS0_12DeviceHandleE", NoTag);
NX_HLE("_ZN2nn3nfp10GetTagInfoEPNS0_7TagInfoERKNS0_12DeviceHandleE", NoTag);
NX_HLE("_ZN2nn3nfp12GetModelInfoEPNS0_9ModelInfoERKNS0_12DeviceHandleE", NoTag);

}  // namespace nx
