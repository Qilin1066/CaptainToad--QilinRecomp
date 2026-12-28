// The game's vibration imports: device handles and values, and the SDK's node graph (mixers, file players,
// writers, targets and the connections between them), kept here and run by VibrationNode::Update. The game's
// objects get the SDK's layout so what it may read inline is right; their virtual functions (destructors and the
// sample callback) point back here.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <vector>

#include <nx/guest_buffer.hpp>
#include <nx/runtime.h>

#include "nx/hid/vibration.hpp"
#include "state.hpp"

namespace nx::hid::detail {

namespace {

namespace L = layout;

enum class Kind { Mixer, Target, Writer, Player, Other };

struct Node {
    Kind kind = Kind::Other;
    VibrationMixMode mode = VibrationMixMode::MaxAmplitudePerSubband;
    VibrationValue current = kVibrationNeutral;
    std::vector<uint64_t> inputs;  // connections into it
    bool has_handle = false;
    uint32_t handle = 0;
    std::unique_ptr<VibrationFilePlayer> player;
    bool scheduled = false;
};

struct Connection {
    uint64_t source = 0, destination = 0;
    VibrationModulation modulation = kModulationIdentity;
};

struct Graph {
    std::map<uint64_t, Node> nodes;
    std::vector<uint64_t> order;  // as they were made: the order an update visits them
    std::map<uint64_t, Connection> connections;
    std::vector<std::pair<uint64_t, Node*>> schedule;
    bool schedule_dirty = true;
    std::vector<VibrationValue> mix_inputs;
    std::vector<std::pair<uint32_t, VibrationValue>> sends;
    // Each player's two sides' last value (low and high amplitude), and what the host was last told.
    std::array<std::array<VibrationValue, 2>, kPlayers> sides{};
    std::array<uint8_t, kPlayers> style{};  // the controller style those were for
    std::array<std::array<float, 2>, kPlayers> told{};
    // The host place each player's value went to (-1: none, rumble off or no controller).
    std::array<int, kPlayers> told_host = [] {
        std::array<int, kPlayers> a;
        a.fill(-1);
        return a;
    }();
    std::array<uint64_t, 6> vtables{};
};
Graph g_graph;

void put_value(uint64_t a, const VibrationValue& v) { std::memcpy(reinterpret_cast<void*>(a), &v, sizeof v); }
VibrationValue get_value(uint64_t a) {
    VibrationValue v;
    std::memcpy(&v, reinterpret_cast<const void*>(a), sizeof v);
    return v;
}

// ---- The host's motors ---------------------------------------------------------------------------------------

float motor_amplitude(float amplitude) {
    return std::isfinite(amplitude) ? std::clamp(amplitude, 0.0f, 1.0f) : 0.0f;
}

void vibrate(uint32_t handle, const VibrationValue& v) {
    if (!cfg().rumble) return;
    const DeviceHandle h = unpack(handle);
    if (h.style_index < kIndexFullKey || h.style_index > kIndexJoyRight || h.device > 1) return;
    if (style_index(npad_style(h.player)) != h.style_index) return;
    const int player = player_of_slot(h.player);
    if (player < 0 || player >= kPlayers) return;
    auto& sides = g_graph.sides[size_t(player)];
    // Held another way now (docked, undocked, one Joy-Con sideways): the side the new way doesn't have, or the game
    // won't send for again, would keep its last value and the controller rumbling.
    if (uint8_t& style = g_graph.style[size_t(player)]; style != h.style_index) style = uint8_t(h.style_index), sides = {};
    sides[h.device] = v;
    const float lo = std::max(motor_amplitude(sides[0].amplitude_low), motor_amplitude(sides[1].amplitude_low));
    const float hi = std::max(motor_amplitude(sides[0].amplitude_high), motor_amplitude(sides[1].amplitude_high));
    auto& told = g_graph.told[size_t(player)];
    int& told_host = g_graph.told_host[size_t(player)];
    const int host = source() ? host_of(player) : -1;
    if (told_host == host && told[0] == lo && told[1] == hi) return;
    // Where the last value went, stopped when it goes elsewhere now (rumble turned off, a controller connected that
    // takes the player over): the host renews a place's last value, which ran on with nothing to end it.
    if (told_host >= 0 && told_host != host && source()) source()->rumble(told_host, 0.0f, 0.0f);
    told = {lo, hi};
    told_host = host;
    if (host >= 0) source()->rumble(host, lo, hi);
}

// ---- Objects -------------------------------------------------------------------------------------------------

enum VtableIndex { kVtMixer, kVtTarget, kVtWriter, kVtPlayer, kVtConnection, kVtOther };
struct VtableNames { const char* d1; const char* d0; const char* sample; };
constexpr VtableNames kVtableNames[] = {
    {"_ZN2nn3hid14VibrationMixerD1Ev", "_ZN2nn3hid14VibrationMixerD0Ev",
     "_ZN2nn3hid14VibrationMixer20OnNextSampleRequiredEPNS0_14VibrationValueEPNS_4util13IntrusiveListINS0_23VibrationNodeConnectionENS4_27IntrusiveListBaseNodeTraitsIS6_S6_EEEE"},
    {"_ZN2nn3hid15VibrationTargetD1Ev", "_ZN2nn3hid15VibrationTargetD0Ev",
     "_ZN2nn3hid15VibrationTarget20OnNextSampleRequiredEPNS0_14VibrationValueEPNS_4util13IntrusiveListINS0_23VibrationNodeConnectionENS4_27IntrusiveListBaseNodeTraitsIS6_S6_EEEE"},
    {"_ZN2nn3hid15VibrationWriterD1Ev", "_ZN2nn3hid15VibrationWriterD0Ev",
     "_ZN2nn3hid15VibrationWriter20OnNextSampleRequiredEPNS0_14VibrationValueEPNS_4util13IntrusiveListINS0_23VibrationNodeConnectionENS4_27IntrusiveListBaseNodeTraitsIS6_S6_EEEE"},
    {"_ZN2nn3hid15VibrationPlayerD1Ev", "_ZN2nn3hid15VibrationPlayerD0Ev",
     "_ZN2nn3hid15VibrationPlayer20OnNextSampleRequiredEPNS0_14VibrationValueEPNS_4util13IntrusiveListINS0_23VibrationNodeConnectionENS4_27IntrusiveListBaseNodeTraitsIS6_S6_EEEE"},
    {"_ZN2nn3hid23VibrationNodeConnectionD1Ev", "_ZN2nn3hid23VibrationNodeConnectionD0Ev", nullptr},
    {"_ZN2nn3hid13VibrationNodeD1Ev", "_ZN2nn3hid13VibrationNodeD0Ev", nullptr},
};

// A class's virtual table in guest memory, its entries this library's functions: {0, 0, D1, D0, sample}.
uint64_t vtable(VtableIndex index) {
    uint64_t& vt = g_graph.vtables[size_t(index)];
    if (!vt) {
        const VtableNames& n = kVtableNames[index];
        const uint64_t at = kernel_alloc(0x28, 0x10);
        if (!at) return 0;
        st<uint64_t>(at, 0);
        st<uint64_t>(at + 8, 0);
        st<uint64_t>(at + 0x10, hle_address(n.d1));
        st<uint64_t>(at + 0x18, hle_address(n.d0));
        st<uint64_t>(at + 0x20, n.sample ? hle_address(n.sample) : 0);
        vt = at + 0x10;
    }
    return vt;
}

void disconnect(uint64_t conn_addr);

void forget_node(uint64_t a) {
    const auto node = g_graph.nodes.find(a);
    if (node == g_graph.nodes.end()) return;
    std::vector<uint64_t> gone;
    for (const auto& [addr, conn] : g_graph.connections)
        if (conn.source == a || conn.destination == a) gone.push_back(addr);
    for (uint64_t conn : gone) disconnect(conn);
    // A target destroyed while its motor runs: stopped, as UnsetHandle does (its side's last value kept the
    // controller rumbling, re-sent every poll).
    if (node->second.has_handle) vibrate(node->second.handle, kVibrationNeutral);
    g_graph.nodes.erase(node);
    std::erase(g_graph.order, a);
    g_graph.schedule_dirty = true;
}

void forget_connection(uint64_t a) {
    disconnect(a);
    g_graph.connections.erase(a);
}

Node& make_node(uint64_t a, Kind kind, VtableIndex vt) {
    forget_node(a);  // made again where an old one (or a connection) was
    forget_connection(a);
    st<uint64_t>(a + L::kVtable, vtable(vt));
    st<uint64_t>(a + L::kNodeLink, a + L::kNodeLink);
    st<uint64_t>(a + L::kNodeLink + 8, a + L::kNodeLink);
    put_value(a + L::kNodeCurrent, kVibrationNeutral);
    st<uint64_t>(a + L::kNodeInputs, a + L::kNodeInputs);
    st<uint64_t>(a + L::kNodeInputs + 8, a + L::kNodeInputs);
    st<uint8_t>(a + L::kNodeSample, 0);
    Node& n = g_graph.nodes[a];
    n = Node{};
    n.kind = kind;
    g_graph.order.push_back(a);
    g_graph.schedule_dirty = true;
    return n;
}

// A node the game made some other way (or before this library knew it): taken as it is.
Node& node_at(uint64_t a) {
    auto it = g_graph.nodes.find(a);
    if (it != g_graph.nodes.end()) return it->second;
    Node& n = g_graph.nodes[a];
    n.current = get_value(a + L::kNodeCurrent);
    g_graph.order.push_back(a);
    g_graph.schedule_dirty = true;
    return n;
}

void set_current(uint64_t a, Node& n, const VibrationValue& v) {
    n.current = v;
    put_value(a + L::kNodeCurrent, v);
}

void disconnect(uint64_t conn_addr) {
    auto it = g_graph.connections.find(conn_addr);
    if (it == g_graph.connections.end()) return;
    Connection& conn = it->second;
    if (auto dst = g_graph.nodes.find(conn.destination); dst != g_graph.nodes.end()) std::erase(dst->second.inputs, conn_addr);
    if (conn.destination) g_graph.schedule_dirty = true;
    conn.source = conn.destination = 0;
    st<uint64_t>(conn_addr + L::kConnectionSource, 0);
    st<uint64_t>(conn_addr + L::kConnectionDestination, 0);
}

void connect(uint64_t conn_addr, uint64_t src, uint64_t dst) {
    disconnect(conn_addr);
    if (!src || !dst) return;
    node_at(src);
    Node& d = node_at(dst);
    Connection& conn = g_graph.connections[conn_addr];
    conn.source = src;
    conn.destination = dst;
    d.inputs.push_back(conn_addr);
    g_graph.schedule_dirty = true;
    st<uint64_t>(conn_addr + L::kConnectionSource, src);
    st<uint64_t>(conn_addr + L::kConnectionDestination, dst);
}

void make_connection(uint64_t a) {
    forget_node(a);
    disconnect(a);
    st<uint64_t>(a + L::kVtable, vtable(kVtConnection));
    st<uint64_t>(a + L::kConnectionLink, a + L::kConnectionLink);
    st<uint64_t>(a + L::kConnectionLink + 8, a + L::kConnectionLink);
    st<uint64_t>(a + L::kConnectionSource, 0);
    st<uint64_t>(a + L::kConnectionDestination, 0);
    std::memcpy(reinterpret_cast<void*>(a + L::kConnectionModulation), &kModulationIdentity, sizeof kModulationIdentity);
    g_graph.connections[a] = Connection{};
}

// ---- Running the graph -----------------------------------------------------------------------------------------

// A node's next value from its inputs' current ones (`v` holds its own current value).
void compute(uint64_t address, Node& n, VibrationValue& v) {
    if (n.kind == Kind::Mixer || (n.kind == Kind::Target && n.has_handle)) {
        auto& inputs = g_graph.mix_inputs;
        inputs.clear();
        for (uint64_t c : n.inputs) {
            const auto conn = g_graph.connections.find(c);
            if (conn == g_graph.connections.end()) continue;
            const auto src = g_graph.nodes.find(conn->second.source);
            if (src != g_graph.nodes.end()) inputs.push_back(modulate(src->second.current, conn->second.modulation));
        }
        v = mix(n.mode, inputs);
    } else if (n.kind == Kind::Player && n.player) {
        const bool playing = n.player->playing();
        v = n.player->next(v);
        if (playing != n.player->playing()) {
            st<uint8_t>(address + L::kPlayerPlaying, n.player->playing());
        }
    }
}

// Follow inputs first in connection order. Mark a node when entering it so a
// feedback edge still reads the value from the previous update.
void rebuild_schedule() {
    auto& nodes = g_graph.nodes;
    auto& schedule = g_graph.schedule;
    schedule.clear();
    schedule.reserve(nodes.size());
    for (auto& entry : nodes) entry.second.scheduled = false;
    struct Visit {
        uint64_t address;
        Node* node;
        size_t next_input = 0;
    };
    std::vector<Visit> visits;
    const auto push = [&](uint64_t address) {
        const auto it = nodes.find(address);
        if (it == nodes.end() || it->second.scheduled) return;
        it->second.scheduled = true;
        visits.push_back({address, &it->second});
    };
    for (uint64_t address : g_graph.order) {
        push(address);
        while (!visits.empty()) {
            Visit& visit = visits.back();
            if (visit.next_input == visit.node->inputs.size()) {
                schedule.emplace_back(visit.address, visit.node);
                visits.pop_back();
            } else {
                const auto conn = g_graph.connections.find(visit.node->inputs[visit.next_input++]);
                if (conn != g_graph.connections.end()) push(conn->second.source);
            }
        }
    }
    g_graph.schedule_dirty = false;
}

// ---- The functions -----------------------------------------------------------------------------------------------

void Update(CPU& c) {  // static VibrationNode::Update()
    std::lock_guard lk(lock());
    if (g_graph.schedule_dirty) rebuild_schedule();
    auto& sends = g_graph.sends;
    sends.clear();
    for (const auto& [address, node] : g_graph.schedule) {
        VibrationValue v = node->current;
        compute(address, *node, v);
        set_current(address, *node, v);
        if (node->kind == Kind::Target && node->has_handle) sends.emplace_back(node->handle, v);
    }
    for (const auto& [handle, v] : sends) vibrate(handle, v);
    c.x[0] = 0;
}

void MixerC1(CPU& c) {
    std::lock_guard lk(lock());
    make_node(c.x[0], Kind::Mixer, kVtMixer);
    st<uint32_t>(c.x[0] + L::kMixerMode, uint32_t(VibrationMixMode::MaxAmplitudePerSubband));
}
void TargetC1(CPU& c) {
    std::lock_guard lk(lock());
    make_node(c.x[0], Kind::Target, kVtTarget);
    st<uint32_t>(c.x[0] + L::kMixerMode, uint32_t(VibrationMixMode::MaxAmplitudePerSubband));
    st<uint8_t>(c.x[0] + L::kTargetHasHandle, 0);
    st<uint32_t>(c.x[0] + L::kTargetHandle, 0);
}
void TargetC1Handle(CPU& c) {  // VibrationTarget(const VibrationDeviceHandle&)
    const uint64_t handle_ref = c.x[1];
    TargetC1(c);
    std::lock_guard lk(lock());
    if (!handle_ref) return;
    Node& n = g_graph.nodes[c.x[0]];
    n.has_handle = true;
    n.handle = ld<uint32_t>(handle_ref);
    st<uint8_t>(c.x[0] + L::kTargetHasHandle, 1);
    st<uint32_t>(c.x[0] + L::kTargetHandle, n.handle);
}
void WriterC1(CPU& c) {
    std::lock_guard lk(lock());
    make_node(c.x[0], Kind::Writer, kVtWriter);
}
void PlayerC1(CPU& c) {
    std::lock_guard lk(lock());
    Node& n = make_node(c.x[0], Kind::Player, kVtPlayer);
    n.player = std::make_unique<VibrationFilePlayer>();
    std::memset(reinterpret_cast<void*>(c.x[0] + L::kNodeSample + 1), 0, L::kPlayerSize - L::kNodeSample - 1);
}
void ConnectionC1(CPU& c) {
    std::lock_guard lk(lock());
    make_connection(c.x[0]);
}
void ConnectionC1Nodes(CPU& c) {  // VibrationNodeConnection(VibrationNode* source, VibrationNode* destination)
    std::lock_guard lk(lock());
    make_connection(c.x[0]);
    connect(c.x[0], c.x[1], c.x[2]);
}

// Destructors (through the virtual tables above): D0 also frees the object, as the guest's operator delete.
void NodeD1(CPU& c) {
    std::lock_guard lk(lock());
    forget_node(c.x[0]);
}
void ConnectionD1(CPU& c) {
    std::lock_guard lk(lock());
    forget_connection(c.x[0]);
}
void free_object(CPU& c, uint64_t a) {
    static const uint64_t del = find_symbol("_ZdlPv");
    if (!del) return;
    c.x[0] = a;
    call(c, del);
}
void NodeD0(CPU& c) {
    const uint64_t a = c.x[0];
    NodeD1(c);
    free_object(c, a);
}
void ConnectionD0(CPU& c) {
    const uint64_t a = c.x[0];
    ConnectionD1(c);
    free_object(c, a);
}
// OnNextSampleRequired(VibrationValue* value, ConnectionList*): this node's next value from its inputs as they are.
void OnNextSampleRequired(CPU& c) {
    std::lock_guard lk(lock());
    if (!c.x[1]) return;
    VibrationValue v = get_value(c.x[1]);
    compute(c.x[0], node_at(c.x[0]), v);
    put_value(c.x[1], v);
}

void SetModulationTo(CPU& c) {  // VibrationNode::SetModulationTo(const VibrationNode* destination, const VibrationModulation&)
    std::lock_guard lk(lock());
    if (!c.x[2]) return;
    VibrationModulation m;
    std::memcpy(&m, reinterpret_cast<const void*>(c.x[2]), sizeof m);
    for (auto& [addr, conn] : g_graph.connections) {
        if (conn.source != c.x[0] || conn.destination != c.x[1]) continue;
        conn.modulation = m;
        std::memcpy(reinterpret_cast<void*>(addr + L::kConnectionModulation), &m, sizeof m);
    }
}
void SetMixMode(CPU& c) {
    std::lock_guard lk(lock());
    const uint32_t mode = uint32_t(c.x[1]);
    node_at(c.x[0]).mode = mode <= 3 ? VibrationMixMode(mode) : VibrationMixMode::MaxAmplitudePerSubband;
    st<uint32_t>(c.x[0] + L::kMixerMode, mode);
}

void Connect(CPU& c) {
    std::lock_guard lk(lock());
    if (!g_graph.connections.contains(c.x[0])) g_graph.connections[c.x[0]] = Connection{};
    connect(c.x[0], c.x[1], c.x[2]);
}
void Disconnect(CPU& c) {
    std::lock_guard lk(lock());
    disconnect(c.x[0]);
}
void GetDestination(CPU& c) {
    std::lock_guard lk(lock());
    auto it = g_graph.connections.find(c.x[0]);
    c.x[0] = it == g_graph.connections.end() ? 0 : it->second.destination;
}
void GetModulation(CPU& c) {  // returned in s0..s3
    std::lock_guard lk(lock());
    auto it = g_graph.connections.find(c.x[0]);
    const VibrationModulation m = it == g_graph.connections.end() ? kModulationIdentity : it->second.modulation;
    const float f[4] = {m.gain_low, m.frequency_ratio_low, m.gain_high, m.frequency_ratio_high};
    for (int k = 0; k < 4; ++k) {
        c.v[k] = V128{};
        c.v[k].f32[0] = f[k];
    }
}

void WriterWrite(CPU& c) {  // VibrationWriter::Write(const VibrationValue&)
    std::lock_guard lk(lock());
    if (c.x[1]) set_current(c.x[0], node_at(c.x[0]), get_value(c.x[1]));
}

// The player's state where the SDK keeps it, for whatever reads it inline.
void mirror_player(uint64_t a, const VibrationFilePlayer& p) {
    st<uint8_t>(a + L::kPlayerPlaying - 1, p.loaded());
    st<uint8_t>(a + L::kPlayerPlaying, p.playing());
    std::memcpy(reinterpret_cast<void*>(a + L::kPlayerFileInfo), &p.info(), sizeof(VibrationFileInfo));
}
VibrationFilePlayer* player_at(uint64_t a) {
    Node& n = node_at(a);
    if (!n.player) {
        n.kind = Kind::Player;
        n.player = std::make_unique<VibrationFilePlayer>();
    }
    return n.player.get();
}
constexpr uint32_t kResultBadVibrationFile = result(kHidModule, 141);

void PlayerLoad(CPU& c) {  // Load(const void* file, size_t size) -> Result
    std::lock_guard lk(lock());
    const uint64_t a = c.x[0];
    VibrationFilePlayer* p = player_at(a);
    const auto data = reinterpret_cast<const uint8_t*>(c.x[1]);
    const bool ok = p->load(data ? std::span(data, size_t(c.x[2])) : std::span<const uint8_t>{});
    set_current(a, node_at(a), kVibrationNeutral);
    mirror_player(a, *p);
    c.x[0] = ok ? kResultSuccess : kResultBadVibrationFile;
}
void PlayerPlay(CPU& c) {
    std::lock_guard lk(lock());
    VibrationFilePlayer* p = player_at(c.x[0]);
    p->play();
    mirror_player(c.x[0], *p);
}
void PlayerStop(CPU& c) {
    std::lock_guard lk(lock());
    VibrationFilePlayer* p = player_at(c.x[0]);
    if (!p->loaded()) return;
    p->stop();
    set_current(c.x[0], node_at(c.x[0]), kVibrationNeutral);
    mirror_player(c.x[0], *p);
}
void PlayerSetLoop(CPU& c) {
    std::lock_guard lk(lock());
    player_at(c.x[0])->set_loop((c.x[1] & 1) != 0);
}
void PlayerSetCurrentPosition(CPU& c) {
    std::lock_guard lk(lock());
    VibrationFilePlayer* p = player_at(c.x[0]);
    const int position = int(int32_t(uint32_t(c.x[1])));
    p->set_position(position);
    if (p->loaded() && p->playing()) set_current(c.x[0], node_at(c.x[0]), p->at(position));
}
void PlayerIsPlaying(CPU& c) {
    std::lock_guard lk(lock());
    c.x[0] = player_at(c.x[0])->playing();
}
void PlayerGetFileInfo(CPU& c) {  // VibrationFileInfo by value, through x8
    std::lock_guard lk(lock());
    const VibrationFileInfo info = player_at(c.x[0])->info();
    if (c.x[8]) std::memcpy(reinterpret_cast<void*>(c.x[8]), &info, sizeof info);
    c.x[0] = c.x[8];
}

void TargetSetHandle(CPU& c) {  // SetVibrationDeviceHandle(const VibrationDeviceHandle&)
    std::lock_guard lk(lock());
    if (!c.x[1]) return;
    Node& n = node_at(c.x[0]);
    n.kind = Kind::Target;
    const uint32_t handle = ld<uint32_t>(c.x[1]);
    if (n.has_handle && n.handle != handle) vibrate(n.handle, kVibrationNeutral);  // (the motor it leaves stops)
    n.has_handle = true;
    n.handle = handle;
    st<uint8_t>(c.x[0] + L::kTargetHasHandle, 1);
    st<uint32_t>(c.x[0] + L::kTargetHandle, n.handle);
}
void TargetUnsetHandle(CPU& c) {
    std::lock_guard lk(lock());
    Node& n = node_at(c.x[0]);
    if (n.has_handle) vibrate(n.handle, kVibrationNeutral);
    n.has_handle = false;
    st<uint8_t>(c.x[0] + L::kTargetHasHandle, 0);
}
void TargetIsHandleSet(CPU& c) {
    std::lock_guard lk(lock());
    c.x[0] = node_at(c.x[0]).has_handle;
}

// (VibrationDeviceHandle* out, int count, const NpadIdType&, NpadStyleSet) -> int: a left and a right motor, or
// a single Joy-Con's one.
void GetVibrationDeviceHandles(CPU& c) {
    const uint64_t out = c.x[0];
    const int count = int(c.x[1]);
    const int slot = id_slot(guest_buffer_fits(c.x[2], sizeof(uint32_t)) ? ld<uint32_t>(c.x[2]) : ~0u);
    const uint32_t style = uint32_t(c.x[3]);
    const uint8_t index = style_index(style);
    uint8_t dev[2] = {0, 1};
    int n = 2;
    if (style == kStyleJoyLeft || style == kStyleJoyRight) {
        dev[0] = style == kStyleJoyRight ? 1 : 0;
        n = 1;
    }
    n = std::min(n, count);
    if (!index || n < 1 || slot < 0 || !guest_buffer_fits(out, uint64_t(n) * sizeof(uint32_t))) {
        c.x[0] = 0;
        return;
    }
    for (int k = 0; k < n; ++k) st<uint32_t>(out + 4 * uint64_t(k), pack({index, uint8_t(slot), dev[k], 0}));
    c.x[0] = uint64_t(n);
}
void SendVibrationValue(CPU& c) {  // (const VibrationDeviceHandle&, const VibrationValue&)
    std::lock_guard lk(lock());
    if (guest_buffer_fits(c.x[0], sizeof(uint32_t)) && guest_buffer_fits(c.x[1], sizeof(VibrationValue)))
        vibrate(ld<uint32_t>(c.x[0]), get_value(c.x[1]));
}
void InitializeVibrationDevice(CPU& c) { c.x[0] = 0; }

}  // namespace

void stop_player_vibration(int player) {
    if (player < 0 || player >= kPlayers) return;
    const size_t index = size_t(player);
    const int host = g_graph.told_host[index];
    if (auto* pads = source(); pads && host >= 0) pads->rumble(host, 0.0f, 0.0f);
    g_graph.told_host[index] = -1;
    g_graph.told[index] = {};
    g_graph.sides[index] = {};
}

void stop_stale_vibration() {
    for (int player = 0; player < kPlayers; ++player) {
        const size_t index = size_t(player);
        if (g_graph.told_host[index] >= 0 && g_graph.style[index] != style_index(npad_style(slot_of_player(player))))
            stop_player_vibration(player);
    }
}

void stop_vibration() {
    for (int player = 0; player < kPlayers; ++player) stop_player_vibration(player);
}

void reset_vibration() {
    stop_vibration();
    const auto vtables = g_graph.vtables;  // guest memory, kept
    g_graph = Graph{};
    g_graph.vtables = vtables;
}

}  // namespace nx::hid::detail

namespace nx {

using namespace hid::detail;

NX_HLE("_ZN2nn3hid25GetVibrationDeviceHandlesEPNS0_21VibrationDeviceHandleEiRKjNS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE", GetVibrationDeviceHandles);
NX_HLE("_ZN2nn3hid25InitializeVibrationDeviceERKNS0_21VibrationDeviceHandleE", InitializeVibrationDevice);
NX_HLE("_ZN2nn3hid18SendVibrationValueERKNS0_21VibrationDeviceHandleERKNS0_14VibrationValueE", SendVibrationValue);
NX_HLE("_ZN2nn3hid13VibrationNode6UpdateEv", Update);
NX_HLE("_ZN2nn3hid13VibrationNode15SetModulationToEPKS1_RKNS0_19VibrationModulationE", SetModulationTo);
NX_HLE("_ZN2nn3hid14VibrationMixerC1Ev", MixerC1);
NX_HLE("_ZN2nn3hid14VibrationMixer10SetMixModeENS0_16VibrationMixModeE", SetMixMode);
NX_HLE("_ZN2nn3hid15VibrationTargetC1Ev", TargetC1);
NX_HLE("_ZN2nn3hid15VibrationTargetC1ERKNS0_21VibrationDeviceHandleE", TargetC1Handle);
NX_HLE("_ZN2nn3hid15VibrationTarget24SetVibrationDeviceHandleERKNS0_21VibrationDeviceHandleE", TargetSetHandle);
NX_HLE("_ZN2nn3hid15VibrationTarget26UnsetVibrationDeviceHandleEv", TargetUnsetHandle);
NX_HLE("_ZNK2nn3hid15VibrationTarget26IsVibrationDeviceHandleSetEv", TargetIsHandleSet);
NX_HLE("_ZN2nn3hid15VibrationWriterC1Ev", WriterC1);
NX_HLE("_ZN2nn3hid15VibrationWriter5WriteERKNS0_14VibrationValueE", WriterWrite);
NX_HLE("_ZN2nn3hid15VibrationPlayerC1Ev", PlayerC1);
NX_HLE("_ZN2nn3hid15VibrationPlayer4LoadEPKvm", PlayerLoad);
NX_HLE("_ZN2nn3hid15VibrationPlayer4PlayEv", PlayerPlay);
NX_HLE("_ZN2nn3hid15VibrationPlayer4StopEv", PlayerStop);
NX_HLE("_ZN2nn3hid15VibrationPlayer7SetLoopEb", PlayerSetLoop);
NX_HLE("_ZN2nn3hid15VibrationPlayer18SetCurrentPositionEi", PlayerSetCurrentPosition);
NX_HLE("_ZNK2nn3hid15VibrationPlayer9IsPlayingEv", PlayerIsPlaying);
NX_HLE("_ZNK2nn3hid15VibrationPlayer11GetFileInfoEv", PlayerGetFileInfo);
NX_HLE("_ZN2nn3hid23VibrationNodeConnectionC1Ev", ConnectionC1);
NX_HLE("_ZN2nn3hid23VibrationNodeConnectionC1EPNS0_13VibrationNodeES3_", ConnectionC1Nodes);
NX_HLE("_ZN2nn3hid23VibrationNodeConnection7ConnectEPNS0_13VibrationNodeES3_", Connect);
NX_HLE("_ZN2nn3hid23VibrationNodeConnection10DisconnectEv", Disconnect);
NX_HLE("_ZNK2nn3hid23VibrationNodeConnection14GetDestinationEv", GetDestination);
NX_HLE("_ZNK2nn3hid23VibrationNodeConnection13GetModulationEv", GetModulation);
// The virtual functions of the objects above (their virtual tables point here).
NX_HLE("_ZN2nn3hid14VibrationMixerD1Ev", NodeD1);
NX_HLE("_ZN2nn3hid14VibrationMixerD0Ev", NodeD0);
NX_HLE("_ZN2nn3hid15VibrationTargetD1Ev", NodeD1);
NX_HLE("_ZN2nn3hid15VibrationTargetD0Ev", NodeD0);
NX_HLE("_ZN2nn3hid15VibrationWriterD1Ev", NodeD1);
NX_HLE("_ZN2nn3hid15VibrationWriterD0Ev", NodeD0);
NX_HLE("_ZN2nn3hid15VibrationPlayerD1Ev", NodeD1);
NX_HLE("_ZN2nn3hid15VibrationPlayerD0Ev", NodeD0);
NX_HLE("_ZN2nn3hid13VibrationNodeD1Ev", NodeD1);
NX_HLE("_ZN2nn3hid13VibrationNodeD0Ev", NodeD0);
NX_HLE("_ZN2nn3hid23VibrationNodeConnectionD1Ev", ConnectionD1);
NX_HLE("_ZN2nn3hid23VibrationNodeConnectionD0Ev", ConnectionD0);
NX_HLE("_ZN2nn3hid14VibrationMixer20OnNextSampleRequiredEPNS0_14VibrationValueEPNS_4util13IntrusiveListINS0_23VibrationNodeConnectionENS4_27IntrusiveListBaseNodeTraitsIS6_S6_EEEE", OnNextSampleRequired);
NX_HLE("_ZN2nn3hid15VibrationTarget20OnNextSampleRequiredEPNS0_14VibrationValueEPNS_4util13IntrusiveListINS0_23VibrationNodeConnectionENS4_27IntrusiveListBaseNodeTraitsIS6_S6_EEEE", OnNextSampleRequired);
NX_HLE("_ZN2nn3hid15VibrationWriter20OnNextSampleRequiredEPNS0_14VibrationValueEPNS_4util13IntrusiveListINS0_23VibrationNodeConnectionENS4_27IntrusiveListBaseNodeTraitsIS6_S6_EEEE", OnNextSampleRequired);
NX_HLE("_ZN2nn3hid15VibrationPlayer20OnNextSampleRequiredEPNS0_14VibrationValueEPNS_4util13IntrusiveListINS0_23VibrationNodeConnectionENS4_27IntrusiveListBaseNodeTraitsIS6_S6_EEEE", OnNextSampleRequired);

}  // namespace nx
