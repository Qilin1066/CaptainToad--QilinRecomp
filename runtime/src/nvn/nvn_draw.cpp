// NVN command buffers, the draw side: programs, resources, state objects, fixed-function state, draws and compute,
// recorded as nx::render commands. GPU addresses become host pointers here; NVN values cross as they are.
//
// State objects are the SDK driver's structs: read through its getters while recording (the game reuses them right
// after binding), and kept per thread by their raw bytes so a state seen before costs no driver calls.
//
// Signatures (x0 is the NVNcommandBuffer*; floats in s0, s1, s2):
//   BindProgram(cmd, program, stageBits)                    BindUniformBuffer / BindStorageBuffer(cmd, stage, index,
//   BindTexture / BindImage(cmd, stage, index, handle)        address, size)
//   Bind{UniformBuffers,StorageBuffers}[Deferred](cmd, stage, first, count, const NVNbufferRange* {address, size})
//   Bind{Textures,Images}[Deferred](cmd, stage, first, count, const handle*)
//   BindVertexBuffer(cmd, index, address, size)             BindVertexBuffers(cmd, first, count, const NVNbufferRange*)
//   BindVertexAttribState(cmd, count, const state*) (4 bytes each), BindVertexStreamState (8 bytes each)
//   Bind{Blend,Color,ChannelMask,DepthStencil,Polygon,Multisample}State(cmd, const state*)
//   UpdateUniformBuffer(cmd, address, size, offset, dataSize, const void* data)
//   SetStencil{Ref,ValueMask,Mask}(cmd, NVNface faces (1 front, 2 back, 3 both), int value)
//   SetPolygonOffsetClamp(cmd, factor, units, clamp)        SetDepthRange(cmd, near, far)
//   SetDepthRanges(cmd, first, count, const float* {near, far})   SetPrimitiveRestart(cmd, enable, index)
//   DrawArrays(cmd, mode, first, count)                     DrawArraysInstanced(..., baseInstance, instances)
//   DrawElements(cmd, mode, indexType, count, indexAddress) DrawElementsBaseVertex(..., baseVertex)
//   DrawElementsInstanced(..., baseVertex, baseInstance, instances)
//   DrawArraysIndirect(cmd, mode, indirectAddress)          DrawElementsIndirect(cmd, mode, indexType, indexAddress,
//   DispatchCompute(cmd, x, y, z)                             indirectAddress)
//   DispatchComputeIndirect(cmd, address)                   Barrier(cmd, int bits)
// The Deferred binds read their arrays when recorded, like the others.
#include <algorithm>
#include <array>
#include <atomic>
#include <map>
#include <optional>
#include <vector>

#include "command_buffer.hpp"
#include "objects.hpp"

namespace nx::nvn {

namespace {

// ---- helpers ----------------------------------------------------------------------------------------------------

// A driver getter, or `fallback` when the driver has none.
uint64_t getter(CPU& c, const char* name, std::initializer_list<uint64_t> args, uint64_t fallback = 0) {
    const uint64_t fn = literal_proc(c, name);
    return fn ? guest_call(c, fn, args) : fallback;
}

uint8_t* host(uint64_t gpu, uint64_t* available = nullptr, uint64_t limit = UINT64_MAX) {
    return gpu ? reinterpret_cast<uint8_t*>(gpu_host(gpu, available, limit)) : nullptr;
}

// NVNshaderStage: VERTEX 0, FRAGMENT 1, GEOMETRY 2, TESS_CONTROL 3, TESS_EVALUATION 4, COMPUTE 5.
render::Stage stage_of(uint64_t nvn) {
    switch (uint32_t(nvn)) {
    case 1: return render::Stage::fragment;
    case 2: return render::Stage::geometry;
    case 3: return render::Stage::tess_control;
    case 4: return render::Stage::tess_eval;
    case 5: return render::Stage::compute;
    default: return render::Stage::vertex;
    }
}

uint32_t index_bytes(uint64_t type) { return type == 0 ? 1 : type == 1 ? 2 : 4; }  // NVNindexType

float sreg(CPU& c, int k) { return c.v[k].f32[0]; }

// Decoded state objects by their raw bytes, per thread: a game has a few dozen of a kind. Two places for each, and what
// finds neither is read through the driver again (into the one not used last).
template <class Raw, class T>
struct StateCache {
    struct Entry {
        Raw raw{};
        bool known = false;
        T value;
    };
    struct Pair {
        std::array<Entry, 2> of;
        uint32_t last = 0;
    };
    std::array<Pair, 32> pairs;
    template <class Decode>
    const T& get(uint64_t state, Decode&& decode) {
        const Raw raw = ld<Raw>(state);
        Pair& p = pairs[(uint64_t(raw) * 0x9e3779b97f4a7c15ull) >> 59];
        for (uint32_t k = 0; k < 2; ++k)
            if (Entry& e = p.of[k]; e.raw == raw && e.known) return p.last = k, e.value;
        const T made = decode();
        p.last ^= 1;
        p.of[p.last] = {raw, true, made};
        return p.of[p.last].value;
    }
};

constexpr uint32_t kMaxVertexStates = 32;

// A command made of a row of state objects, by their raw bytes, per thread: a game binds the same few vertex layouts
// over and over, and the command made for one is given again (made once and kept for good: render::Boxed).
template <class Raw, class Command>
struct RowCache {
    struct Entry {
        std::array<Raw, kMaxVertexStates> raw{};
        uint32_t count = 0;
        std::optional<render::Boxed<Command>> command;
    };
    std::array<Entry, 64> entries;                              // the last ones, looked at first
    std::map<std::vector<Raw>, render::Boxed<Command>> all;
    template <class Make>
    const render::Boxed<Command>& get(uint64_t states, uint32_t count, Make&& make) {
        const auto raw = [states](uint32_t k) { return ld<Raw>(states + k * sizeof(Raw)); };
        uint64_t h = count;
        for (uint32_t k = 0; k < count; ++k) h = (h ^ raw(k)) * 0x9e3779b97f4a7c15ull, h ^= h >> 32;
        Entry& e = entries[h % entries.size()];
        bool same = e.command && e.count == count;
        for (uint32_t k = 0; k < count && same; ++k) same = e.raw[k] == raw(k);
        if (!same) [[unlikely]] {
            std::vector<Raw> row(count);
            for (uint32_t k = 0; k < count; ++k) row[k] = raw(k);
            auto it = all.find(row);
            if (it == all.end()) it = all.emplace(row, render::Boxed<Command>(make())).first;
            e.command.emplace(it->second);
            std::copy(row.begin(), row.end(), e.raw.begin());
            e.count = count;
        }
        return *e.command;
    }
};

// ---- programs and resources -------------------------------------------------------------------------------------

void BindProgram(CPU& c) { record(c.x[0], render::BindProgram{c.x[1]}); }

void bind_uniform(uint64_t cmd, uint64_t stage, uint32_t index, uint64_t address, uint64_t size) {
    uint64_t available = 0;
    const auto* memory = host(address, &available, size);
    record(cmd, render::BindUniformBuffer{stage_of(stage), index, memory, available});
}

void bind_storage(uint64_t cmd, uint64_t stage, uint32_t index, uint64_t address, uint64_t size) {
    uint64_t available = 0;
    auto* memory = host(address, &available, size);
    record(cmd, render::BindStorageBuffer{stage_of(stage), index, memory, available});
}

void BindUniformBuffer(CPU& c) { bind_uniform(c.x[0], c.x[1], uint32_t(c.x[2]), c.x[3], c.x[4]); }
void BindStorageBuffer(CPU& c) { bind_storage(c.x[0], c.x[1], uint32_t(c.x[2]), c.x[3], c.x[4]); }

template <bool Storage>
void BindBuffers(CPU& c) {
    if (!c.x[4]) return;
    for (uint32_t k = 0; k < uint32_t(c.x[3]); k++) {
        const uint64_t range = c.x[4] + 16 * k;
        (Storage ? bind_storage : bind_uniform)(c.x[0], c.x[1], uint32_t(c.x[2]) + k, ld<uint64_t>(range),
                                                ld<uint64_t>(range + 8));
    }
}

// The data is copied now (the game's is often on its stack) and written at its place in the replay.
void UpdateUniformBuffer(CPU& c) {
    const uint64_t buffer = c.x[1], buffer_size = c.x[2], offset = c.x[3], size = c.x[4], data = c.x[5];
    if (!data || !size || offset >= buffer_size || size > buffer_size - offset) return;
    render::UpdateUniformBuffer u;
    uint64_t available = 0;
    uint8_t* const backing = host(buffer, &available, offset + size);
    if (!backing || offset >= available || size > available - offset) return;
    u.memory = backing + offset;
    const auto* p = reinterpret_cast<const uint8_t*>(data);
    u.data.assign(p, p + size);
    record(c.x[0], std::move(u));
}

void SetTexturePool(CPU& c) { record(c.x[0], render::SetTexturePool{c.x[1]}); }
void SetSamplerPool(CPU& c) { record(c.x[0], render::SetSamplerPool{c.x[1]}); }

void BindTexture(CPU& c) { record(c.x[0], render::BindTexture{stage_of(c.x[1]), uint32_t(c.x[2]), c.x[3]}); }
void BindImage(CPU& c) { record(c.x[0], render::BindImage{stage_of(c.x[1]), uint32_t(c.x[2]), c.x[3]}); }

template <class Bind>
void BindHandles(CPU& c) {
    if (!c.x[4]) return;
    for (uint32_t k = 0; k < uint32_t(c.x[3]); k++)
        record(c.x[0], Bind{stage_of(c.x[1]), uint32_t(c.x[2]) + k, ld<uint64_t>(c.x[4] + 8 * k)});
}

// ---- vertex input -----------------------------------------------------------------------------------------------

void bind_vertex(uint64_t cmd, uint32_t index, uint64_t address, uint64_t size) {
    uint64_t available = 0;
    const auto* memory = host(address, &available, size);
    record(cmd, render::BindVertexBuffer{index, memory, available});
}

void BindVertexBuffer(CPU& c) {
    bind_vertex(c.x[0], uint32_t(c.x[1]), c.x[2], c.x[3]);
}

void BindVertexBuffers(CPU& c) {
    if (!c.x[3]) return;
    for (uint32_t k = 0; k < uint32_t(c.x[2]); k++) {
        const uint64_t range = c.x[3] + 16 * k;
        bind_vertex(c.x[0], uint32_t(c.x[1]) + k, ld<uint64_t>(range), ld<uint64_t>(range + 8));
    }
}


void BindVertexAttribState(CPU& c) {
    thread_local StateCache<uint32_t, render::VertexAttrib> cache;
    thread_local RowCache<uint32_t, render::SetVertexAttribs> rows;
    const uint64_t states = c.x[2];
    const uint32_t count = states ? std::min<uint32_t>(uint32_t(c.x[1]), kMaxVertexStates) : 0;
    record(c.x[0], rows.get(states, count, [&] {
        render::SetVertexAttribs attribs;
        for (uint32_t k = 0; k < count; k++) {
            const uint64_t state = states + 4 * k;
            attribs.attribs.push_back(cache.get(state, [&] {
                const uint64_t tmp = scratch(16);
                st<uint32_t>(tmp, 0), st<uint64_t>(tmp + 8, 0);
                getter(c, "nvnVertexAttribStateGetFormat", {state, tmp, tmp + 8});  // (state, NVNformat*, ptrdiff_t*)
                const uint32_t format = ld<uint32_t>(tmp), offset = uint32_t(ld<uint64_t>(tmp + 8));
                const uint32_t stream = uint32_t(getter(c, "nvnVertexAttribStateGetStreamIndex", {state}));
                return render::VertexAttrib{format, stream, offset};
            }));
        }
        return attribs;
    }));
}
void BindVertexStreamState(CPU& c) {
    thread_local StateCache<uint64_t, render::VertexStream> cache;
    thread_local RowCache<uint64_t, render::SetVertexStreams> rows;
    const uint64_t states = c.x[2];
    const uint32_t count = states ? std::min<uint32_t>(uint32_t(c.x[1]), kMaxVertexStates) : 0;
    record(c.x[0], rows.get(states, count, [&] {
        render::SetVertexStreams streams;
        for (uint32_t k = 0; k < count; k++) {
            const uint64_t state = states + 8 * k;
            streams.streams.push_back(cache.get(state, [&] {
                return render::VertexStream{uint32_t(getter(c, "nvnVertexStreamStateGetStride", {state})),
                                            uint32_t(getter(c, "nvnVertexStreamStateGetDivisor", {state}))};
            }));
        }
        return streams;
    }));
}

// ---- state objects ----------------------------------------------------------------------------------------------

void BindBlendState(CPU& c) {
    const uint64_t state = c.x[1];
    if (!state) return;
    thread_local StateCache<uint64_t, render::SetBlend> cache;
    record(c.x[0], cache.get(state, [&] {
        render::SetBlend b;
        const uint64_t tmp = scratch(16);
        b.target = uint32_t(getter(c, "nvnBlendStateGetBlendTarget", {state}));
        const uint32_t funcs[4]{b.src_rgb, b.dst_rgb, b.src_alpha, b.dst_alpha};
        for (int k = 0; k < 4; k++) st<uint32_t>(tmp + 4 * k, funcs[k]);
        getter(c, "nvnBlendStateGetBlendFunc", {state, tmp, tmp + 4, tmp + 8, tmp + 12});
        b.src_rgb = ld<uint32_t>(tmp), b.dst_rgb = ld<uint32_t>(tmp + 4), b.src_alpha = ld<uint32_t>(tmp + 8),
        b.dst_alpha = ld<uint32_t>(tmp + 12);
        st<uint32_t>(tmp, b.eq_rgb), st<uint32_t>(tmp + 4, b.eq_alpha);
        getter(c, "nvnBlendStateGetBlendEquation", {state, tmp, tmp + 4});
        b.eq_rgb = ld<uint32_t>(tmp), b.eq_alpha = ld<uint32_t>(tmp + 4);
        return b;
    }));
}

constexpr uint32_t kTargets = 8, kLogicOpCopy = 3;

void BindColorState(CPU& c) {
    const uint64_t state = c.x[1];
    if (!state) return;
    thread_local StateCache<uint32_t, render::SetColorState> cache;
    record(c.x[0], cache.get(state, [&] {
        render::SetColorState s;
        for (uint32_t k = 0; k < kTargets; k++)
            if (getter(c, "nvnColorStateGetBlendEnable", {state, k}) & 1) s.blend_enable |= 1u << k;
        s.logic_op = uint32_t(getter(c, "nvnColorStateGetLogicOp", {state}, kLogicOpCopy));
        s.logic_op_enable = s.logic_op != kLogicOpCopy;
        // NVNalphaFunc (ALWAYS 8): the translated fragment shaders test target 0's alpha against SetAlphaRef's value
        // through the support buffer (runtime/gpu/README.md).
        s.alpha_func = uint32_t(getter(c, "nvnColorStateGetAlphaTest", {state}, 8));
        return s;
    }));
}

void BindChannelMaskState(CPU& c) {
    const uint64_t state = c.x[1];
    if (!state) return;
    thread_local StateCache<uint32_t, render::SetChannelMasks> cache;
    record(c.x[0], cache.get(state, [&] {
        render::SetChannelMasks m{0};
        const uint64_t tmp = scratch(16);
        for (uint32_t k = 0; k < kTargets; k++) {
            for (int ch = 0; ch < 4; ch++) st<uint32_t>(tmp + 4 * ch, 1);
            getter(c, "nvnChannelMaskStateGetChannelMask", {state, k, tmp, tmp + 4, tmp + 8, tmp + 12});
            for (uint32_t ch = 0; ch < 4; ch++)
                if (ld<uint8_t>(tmp + 4 * ch) & 1) m.masks |= 1u << (4 * k + ch);
        }
        return m;
    }));
}

void BindDepthStencilState(CPU& c) {
    const uint64_t state = c.x[1];
    if (!state) return;
    thread_local StateCache<uint64_t, render::SetDepthStencil> cache;
    record(c.x[0], cache.get(state, [&] {
        render::SetDepthStencil d;
        const uint64_t tmp = scratch(16);
        d.depth_test = getter(c, "nvnDepthStencilStateGetDepthTestEnable", {state}) & 1;
        d.depth_write = getter(c, "nvnDepthStencilStateGetDepthWriteEnable", {state}, 1) & 1;
        d.depth_func = uint8_t(getter(c, "nvnDepthStencilStateGetDepthFunc", {state}, d.depth_func));
        d.stencil_test = getter(c, "nvnDepthStencilStateGetStencilTestEnable", {state}) & 1;
        for (uint64_t face : {1, 2}) {  // NVNface FRONT 1, BACK 2
            render::StencilFace& f = face == 1 ? d.front : d.back;
            f.func = uint8_t(getter(c, "nvnDepthStencilStateGetStencilFunc", {state, face}, f.func));
            for (int k = 0; k < 3; k++) st<uint32_t>(tmp + 4 * k, 1);
            getter(c, "nvnDepthStencilStateGetStencilOp", {state, face, tmp, tmp + 4, tmp + 8});
            f.fail = uint8_t(ld<uint32_t>(tmp)), f.depth_fail = uint8_t(ld<uint32_t>(tmp + 4));
            f.pass = uint8_t(ld<uint32_t>(tmp + 8));
        }
        return d;
    }));
}

void BindPolygonState(CPU& c) {
    const uint64_t state = c.x[1];
    if (!state) return;
    thread_local StateCache<uint32_t, render::SetPolygon> cache;
    record(c.x[0], cache.get(state, [&] {
        render::SetPolygon p;
        p.cull = uint32_t(getter(c, "nvnPolygonStateGetCullFace", {state}, p.cull));
        p.front_face = uint32_t(getter(c, "nvnPolygonStateGetFrontFace", {state}, p.front_face));
        p.mode = uint32_t(getter(c, "nvnPolygonStateGetPolygonMode", {state}, p.mode));
        p.offset_enables = uint32_t(getter(c, "nvnPolygonStateGetPolygonOffsetEnables", {state}));
        return p;
    }));
}

// Larger than the others and bound rarely: read each time.
void BindMultisampleState(CPU& c) {
    const uint64_t state = c.x[1];
    if (!state) return;
    render::SetMultisample m;
    m.samples = std::max<uint32_t>(1, uint32_t(getter(c, "nvnMultisampleStateGetSamples", {state}, 1)));
    m.alpha_to_coverage = getter(c, "nvnMultisampleStateGetAlphaToCoverageEnable", {state}) & 1;
    record(c.x[0], m);
}

// ---- fixed-function values --------------------------------------------------------------------------------------

void SetBlendColor(CPU& c) {  // (cmd, const float* rgba)
    render::SetBlendColor b;
    if (c.x[1])
        for (int k = 0; k < 4; k++) b.rgba[k] = ld<float>(c.x[1] + 4 * k);
    record(c.x[0], b);
}

void SetPolygonOffsetClamp(CPU& c) { record(c.x[0], render::SetDepthBias{sreg(c, 0), sreg(c, 1), sreg(c, 2)}); }

template <uint32_t render::StencilValues::* Field>
void SetStencil(CPU& c) {
    record_stencil(c.x[0], uint32_t(c.x[1]) & 3, Field, uint32_t(c.x[2]) & 0xFF);  // stencil buffers are 8 bits
}

void SetLineWidth(CPU& c) { record(c.x[0], render::SetLineWidth{sreg(c, 0)}); }
void SetPointSize(CPU& c) { record(c.x[0], render::SetPointSize{sreg(c, 0)}); }
void SetDepthRange(CPU& c) { record(c.x[0], render::SetDepthRange{sreg(c, 0), sreg(c, 1)}); }

void SetDepthRanges(CPU& c) {  // range 0 only, like the viewports
    if (int32_t(c.x[1]) == 0 && int32_t(c.x[2]) > 0 && c.x[3])  // (int first: x1's upper half isn't it)
        record(c.x[0], render::SetDepthRange{ld<float>(c.x[3]), ld<float>(c.x[3] + 4)});
}

void SetPrimitiveRestart(CPU& c) {
    record(c.x[0], render::SetPrimitiveRestart{(c.x[1] & 1) != 0, uint32_t(c.x[2])});
}

// ---- draws and compute ------------------------------------------------------------------------------------------

void DrawArrays(CPU& c) {
    record(c.x[0], render::Draw{uint32_t(c.x[1]), uint32_t(c.x[2]), uint32_t(c.x[3]), 0, 1});
}

void DrawArraysInstanced(CPU& c) {
    record(c.x[0], render::Draw{uint32_t(c.x[1]), uint32_t(c.x[2]), uint32_t(c.x[3]), uint32_t(c.x[4]),
                                uint32_t(c.x[5])});
}

void draw_elements(CPU& c, int32_t base_vertex, uint32_t first_instance, uint32_t instances) {
    render::DrawIndexed d;
    d.topology = uint16_t(std::min<uint32_t>(uint32_t(c.x[1]), 0xFFFF));
    d.index_type = uint16_t(std::min<uint32_t>(uint32_t(c.x[2]), 0xFFFF));
    d.count = uint32_t(c.x[3]);
    const uint64_t size = uint64_t(d.count) * index_bytes(c.x[2]);
    uint64_t available = 0;
    d.indices = host(c.x[4], &available, size);
    d.size = uint32_t(size);
    d.base_vertex = base_vertex, d.first_instance = first_instance, d.instances = instances;
    if (d.indices && size <= available && size == d.size) record(c.x[0], d);
}

void DrawElements(CPU& c) { draw_elements(c, 0, 0, 1); }
void DrawElementsBaseVertex(CPU& c) { draw_elements(c, int32_t(c.x[5]), 0, 1); }
void DrawElementsInstanced(CPU& c) { draw_elements(c, int32_t(c.x[5]), uint32_t(c.x[6]), uint32_t(c.x[7])); }

void DrawArraysIndirect(CPU& c) {
    uint64_t available = 0;
    const uint8_t* args = host(c.x[2], &available, 16);
    if (available >= 16) record(c.x[0], render::DrawIndirect{uint32_t(c.x[1]), args, 1, 16});
}

void DrawElementsIndirect(CPU& c) {
    render::DrawIndexedIndirect d;
    d.topology = uint32_t(c.x[1]), d.index_type = uint32_t(c.x[2]);
    d.indices = host(c.x[3], &d.size);
    uint64_t available = 0;
    d.args = host(c.x[4], &available, 20);
    if (d.indices && available >= 20) record(c.x[0], d);
}

void DispatchCompute(CPU& c) {
    record(c.x[0], render::Dispatch{uint32_t(c.x[1]), uint32_t(c.x[2]), uint32_t(c.x[3])});
}

void DispatchComputeIndirect(CPU& c) {
    uint64_t available = 0;
    const uint8_t* args = host(c.x[1], &available, 12);
    if (available >= 12) record(c.x[0], render::DispatchIndirect{args});
}

void Barrier(CPU& c) { record(c.x[0], render::Barrier{uint32_t(c.x[1])}); }

void SetDepthClamp(CPU& c) { record(c.x[0], render::SetDepthClamp{(c.x[1] & 1) != 0}); }  // (cmd, NVNboolean)
void SetRasterizerDiscard(CPU& c) { record(c.x[0], render::SetRasterizerDiscard{(c.x[1] & 1) != 0}); }
void SetAlphaRef(CPU& c) { record(c.x[0], render::SetAlphaRef{sreg(c, 0)}); }  // (cmd, float)

// Calls with nothing to do here by design: debug groups and markers, memory callbacks (command memory never runs
// out), tiled caching, discards, Z-cull save/restore, shader scratch memory (the host's shaders need none).
void harmless(CPU&) {}

// (cmd, NVNcounterType, GPU address of a 16-byte NVNcounterData): written when the list is submitted (nvn_queue.cpp's
// write_counters); before, nothing was written and sead's and agl's GPU meters read whatever the memory held.
void ReportCounter(CPU& c) {
    uint64_t available = 0;
    uint8_t* data = host(c.x[2], &available, 16);
    if (data && available >= 16) record_counter(c.x[0], render::CounterReport{uint32_t(c.x[1]), data});
}

// Calls dropped that the console would act on: the state the renderer does not model (depth bounds, sample mask,
// conditional rendering). Counted by the stub report.
void nothing(CPU&) { stub_hit("nvn-noop", hle_current_name()); }

// The same, counted only when the value asks for what is dropped (the defaults are what the renderer does anyway).
template <bool (*Matters)(const CPU&)>
void dropped(CPU& c) {
    if (Matters(c)) stub_hit("nvn-noop", hle_current_name());
}
bool enabled(const CPU& c) { return (c.x[1] & 1) != 0; }
bool disabled(const CPU& c) { return (c.x[1] & 1) == 0; }       // (cmd, NVNboolean enable, ...)
bool not_all_samples(const CPU& c) { return uint32_t(c.x[1]) != 0xFFFFFFFFu; }  // SetSampleMask(cmd, int mask)

// ---- device modes -----------------------------------------------------------------------------------------------

std::atomic<uint32_t> g_window_origin{0}, g_depth_mode{0};

void DeviceSetWindowOriginMode(CPU& c) {  // (NVNdevice*, NVNwindowOriginMode)
    g_window_origin = uint32_t(c.x[1]);
    render::set_window_origin(g_window_origin);
}
void DeviceGetWindowOriginMode(CPU& c) { c.x[0] = g_window_origin; }

void DeviceSetDepthMode(CPU& c) {  // (NVNdevice*, NVNdepthMode)
    g_depth_mode = uint32_t(c.x[1]);
    render::set_depth_mode(g_depth_mode);
}
void DeviceGetDepthMode(CPU& c) { c.x[0] = g_depth_mode; }

}  // namespace

NX_HLE("nvnCommandBufferBindProgram", BindProgram);
NX_HLE("nvnCommandBufferBindUniformBuffer", BindUniformBuffer);
NX_HLE("nvnCommandBufferBindUniformBuffers", BindBuffers<false>);
NX_HLE("nvnCommandBufferBindUniformBuffersDeferred", BindBuffers<false>);
NX_HLE("nvnCommandBufferBindStorageBuffer", BindStorageBuffer);
NX_HLE("nvnCommandBufferBindStorageBuffers", BindBuffers<true>);
NX_HLE("nvnCommandBufferBindStorageBuffersDeferred", BindBuffers<true>);
NX_HLE("nvnCommandBufferUpdateUniformBuffer", UpdateUniformBuffer);
NX_HLE("nvnCommandBufferSetTexturePool", SetTexturePool);
NX_HLE("nvnCommandBufferSetSamplerPool", SetSamplerPool);
NX_HLE("nvnCommandBufferBindTexture", BindTexture);
NX_HLE("nvnCommandBufferBindTextures", BindHandles<render::BindTexture>);
NX_HLE("nvnCommandBufferBindTexturesDeferred", BindHandles<render::BindTexture>);
NX_HLE("nvnCommandBufferBindImage", BindImage);
NX_HLE("nvnCommandBufferBindImages", BindHandles<render::BindImage>);
NX_HLE("nvnCommandBufferBindImagesDeferred", BindHandles<render::BindImage>);
NX_HLE("nvnCommandBufferBindVertexBuffer", BindVertexBuffer);
NX_HLE("nvnCommandBufferBindVertexBuffers", BindVertexBuffers);
NX_HLE("nvnCommandBufferBindVertexAttribState", BindVertexAttribState);
NX_HLE("nvnCommandBufferBindVertexStreamState", BindVertexStreamState);
NX_HLE("nvnCommandBufferBindBlendState", BindBlendState);
NX_HLE("nvnCommandBufferBindColorState", BindColorState);
NX_HLE("nvnCommandBufferBindChannelMaskState", BindChannelMaskState);
NX_HLE("nvnCommandBufferBindDepthStencilState", BindDepthStencilState);
NX_HLE("nvnCommandBufferBindPolygonState", BindPolygonState);
NX_HLE("nvnCommandBufferBindMultisampleState", BindMultisampleState);
NX_HLE("nvnCommandBufferSetBlendColor", SetBlendColor);
NX_HLE("nvnCommandBufferSetPolygonOffsetClamp", SetPolygonOffsetClamp);
NX_HLE("nvnCommandBufferSetStencilRef", SetStencil<&render::StencilValues::ref>);
NX_HLE("nvnCommandBufferSetStencilValueMask", SetStencil<&render::StencilValues::value_mask>);
NX_HLE("nvnCommandBufferSetStencilMask", SetStencil<&render::StencilValues::write_mask>);
NX_HLE("nvnCommandBufferSetLineWidth", SetLineWidth);
NX_HLE("nvnCommandBufferSetPointSize", SetPointSize);
NX_HLE("nvnCommandBufferSetDepthRange", SetDepthRange);
NX_HLE("nvnCommandBufferSetDepthRanges", SetDepthRanges);
NX_HLE("nvnCommandBufferSetPrimitiveRestart", SetPrimitiveRestart);
NX_HLE("nvnCommandBufferDrawArrays", DrawArrays);
NX_HLE("nvnCommandBufferDrawArraysInstanced", DrawArraysInstanced);
NX_HLE("nvnCommandBufferDrawElements", DrawElements);
NX_HLE("nvnCommandBufferDrawElementsBaseVertex", DrawElementsBaseVertex);
NX_HLE("nvnCommandBufferDrawElementsInstanced", DrawElementsInstanced);
NX_HLE("nvnCommandBufferDrawArraysIndirect", DrawArraysIndirect);
NX_HLE("nvnCommandBufferDrawElementsIndirect", DrawElementsIndirect);
NX_HLE("nvnCommandBufferDispatchCompute", DispatchCompute);
NX_HLE("nvnCommandBufferDispatchComputeIndirect", DispatchComputeIndirect);
NX_HLE("nvnCommandBufferBarrier", Barrier);
NX_HLE("nvnCommandBufferReportCounter", ReportCounter);
NX_HLE("nvnCommandBufferResetCounter", harmless);
NX_HLE("nvnCommandBufferSetDepthBounds", dropped<enabled>);
NX_HLE("nvnCommandBufferSetDepthClamp", SetDepthClamp);
NX_HLE("nvnCommandBufferSetRasterizerDiscard", SetRasterizerDiscard);
NX_HLE("nvnCommandBufferSetRenderEnable", dropped<disabled>);
NX_HLE("nvnCommandBufferSetRenderEnableConditional", nothing);
NX_HLE("nvnCommandBufferSetShaderScratchMemory", harmless);
NX_HLE("nvnCommandBufferSetMemoryCallback", harmless);
NX_HLE("nvnCommandBufferSetMemoryCallbackData", harmless);
NX_HLE("nvnCommandBufferSetCommandMemoryCallbackEnabled", harmless);
NX_HLE("nvnCommandBufferSetAlphaRef", SetAlphaRef);
NX_HLE("nvnCommandBufferSetSampleMask", dropped<not_all_samples>);
NX_HLE("nvnCommandBufferSetTiledCacheAction", harmless);
NX_HLE("nvnCommandBufferSetTiledCacheTileSize", harmless);
NX_HLE("nvnCommandBufferSaveZCullData", harmless);
NX_HLE("nvnCommandBufferRestoreZCullData", harmless);
NX_HLE("nvnCommandBufferDiscardColor", harmless);
NX_HLE("nvnCommandBufferDiscardDepthStencil", harmless);
NX_HLE("nvnCommandBufferInsertDebugMarker", harmless);
NX_HLE("nvnCommandBufferInsertDebugMarkerStatic", harmless);
NX_HLE("nvnCommandBufferInsertDebugMarkerDynamic", harmless);
NX_HLE("nvnCommandBufferPushDebugGroup", harmless);
NX_HLE("nvnCommandBufferPushDebugGroupStatic", harmless);
NX_HLE("nvnCommandBufferPushDebugGroupDynamic", harmless);
NX_HLE("nvnCommandBufferPopDebugGroup", harmless);
NX_HLE("nvnCommandBufferPopDebugGroupId", harmless);
NX_HLE("nvnDeviceSetWindowOriginMode", DeviceSetWindowOriginMode);
NX_HLE("nvnDeviceGetWindowOriginMode", DeviceGetWindowOriginMode);
NX_HLE("nvnDeviceSetDepthMode", DeviceSetDepthMode);
NX_HLE("nvnDeviceGetDepthMode", DeviceGetDepthMode);

}  // namespace nx::nvn
