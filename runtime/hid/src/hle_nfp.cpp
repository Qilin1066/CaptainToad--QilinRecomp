// The game's nn::nfp imports: one NFC reader that never finds an amiibo. The game can look for one, and the player
// can only cancel; nothing is ever read or written. The calls keep the console's rules: before Initialize (or after
// Finalize) they answer NfcDisabled, a search starts only from Initialized (or TagRemoved), and the reader is the
// first player's controller that has one (a Pro Controller, the console, a pair or a right Joy-Con; a left Joy-Con
// alone has none, so in the two-player mode the reader is the other player's right Joy-Con).
#include <cstring>

#include <nx/runtime.h>

#include "state.hpp"

namespace nx::hid::detail {

namespace {

constexpr const char* kCreateSystemEvent = "_ZN2nn2os17CreateSystemEventEPNS0_15SystemEventTypeENS0_14EventClearModeEb";
constexpr uint32_t kAutoClear = 1;
constexpr uint32_t kNoReader = 0xffffffffu;
constexpr uint32_t kNfcStyles = kStyleFullKey | kStyleHandheld | kStyleJoyDual | kStyleJoyRight;

struct Reader {
    uint32_t id = kNoReader;
    int host = -1;
    bool operator==(const Reader&) const = default;
};

struct Nfp {
    bool initialized = false;
    Reader reader;
    NfpDeviceState state = NfpDeviceState::Initialized;
};
Nfp g_nfp;

Reader find_reader() {
    for (int player = 0; player < kPlayers; ++player) {
        const int slot = slot_of_player(player);
        if (slot >= 0 && (npad_style(slot) & kNfcStyles) != 0) return {slot_id(slot), host_of(player)};
    }
    return {};
}

// A search belongs to its current reader, including when a different controller takes over the same Npad ID.
uint32_t reader_id() {
    const Reader reader = find_reader();
    if (reader != g_nfp.reader) {
        g_nfp.reader = reader;
        g_nfp.state = NfpDeviceState::Initialized;
    }
    return reader.id;
}

// The reader's handle: {npad id, 0}.
bool our_device(uint64_t handle_ref) {
    const uint32_t id = reader_id();
    return handle_ref && id != kNoReader && ld<uint32_t>(handle_ref) == id;
}

// The result for a call on a device: NfcDisabled before Initialize, DeviceNotFound for any other handle, else success.
uint32_t device_check(uint64_t handle_ref) {
    if (!g_nfp.initialized) return kResultNfpNfcDisabled;
    return our_device(handle_ref) ? kResultSuccess : kResultNfpDeviceNotFound;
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
    if (!g_nfp.initialized) {
        c.x[0] = kResultNfpNfcDisabled;
        return;
    }
    if (!out || !count || max < 1) {
        c.x[0] = kResultNfpInvalidArgument;
        return;
    }
    const uint32_t id = reader_id();
    if (id == kNoReader) {
        st<int32_t>(count, 0);
        c.x[0] = kResultNfpDeviceNotFound;
        return;
    }
    st<uint32_t>(out, id);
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
    uint32_t r;
    {
        std::lock_guard lk(lock());
        r = device_check(c.x[1]);
    }
    if (r != kResultSuccess) {
        c.x[0] = r;
        return;
    }
    make_event(c, event);
    c.x[0] = kResultSuccess;
}
void StartDetection(CPU& c) {  // from Initialized or TagRemoved only (a second start while searching is refused)
    std::lock_guard lk(lock());
    if (const uint32_t r = device_check(c.x[0]); r != kResultSuccess) {
        c.x[0] = r;
        return;
    }
    if (g_nfp.state != NfpDeviceState::Initialized && g_nfp.state != NfpDeviceState::TagRemoved) {
        c.x[0] = kResultNfpWrongDeviceState;
        return;
    }
    g_nfp.state = NfpDeviceState::SearchingForTag;
    c.x[0] = kResultSuccess;
}
void StopDetection(CPU& c) {  // back to Initialized from any search state (already there: nothing to do)
    std::lock_guard lk(lock());
    if (const uint32_t r = device_check(c.x[0]); r != kResultSuccess) {
        c.x[0] = r;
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
    if (const uint32_t r = device_check(c.x[1]); r != kResultSuccess || !c.x[0]) {
        c.x[0] = r != kResultSuccess ? r : kResultNfpInvalidArgument;
        return;
    }
    st<uint32_t>(c.x[0], ld<uint32_t>(c.x[1]));
    c.x[0] = kResultSuccess;
}
// Mount, Unmount, GetTagInfo, GetModelInfo (the handle is the first argument, or the second after an output):
// there's never a tag.
template <int HandleArg>
void NoTag(CPU& c) {
    std::lock_guard lk(lock());
    const uint32_t r = device_check(c.x[HandleArg]);
    c.x[0] = r != kResultSuccess ? r : kResultNfpWrongDeviceState;
}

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
NX_HLE("_ZN2nn3nfp5MountERKNS0_12DeviceHandleENS0_9ModelTypeENS0_11MountTargetE", NoTag<0>);
NX_HLE("_ZN2nn3nfp7UnmountERKNS0_12DeviceHandleE", NoTag<0>);
NX_HLE("_ZN2nn3nfp10GetTagInfoEPNS0_7TagInfoERKNS0_12DeviceHandleE", NoTag<1>);
NX_HLE("_ZN2nn3nfp12GetModelInfoEPNS0_9ModelInfoERKNS0_12DeviceHandleE", NoTag<1>);

}  // namespace nx
