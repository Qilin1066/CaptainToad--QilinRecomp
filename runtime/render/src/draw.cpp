// Draw state, resource bindings, draws and dispatches (render.hpp's draw commands).
//
// Buffers the draws read (uniform, storage, vertex, index) are guest memory: each is copied, as the replay reaches the
// draw, into the frame's upload memory, once per frame for the same range (an inline uniform update writes guest
// memory and starts the copies afresh). What the shaders write (storage buffers, image buffers) goes back into guest
// memory once the frame's GPU work is done, before finish() returns for it.
//
// Bindings follow the translated programs' layout (runtime/gpu/README.md): per stage, c[0] is the driver's bank
// (storage buffer addresses, built here), c[1] the program's constant data, c[2] the bound texture handles (word
// 8 + 2n for binding n), c[3 + n] the game's uniform buffer n; set 0 binding 0, shared by every stage, is the
// translator's support buffer. A texture handle is a texture pool index (low 20 bits) and a sampler pool index (the
// 12 above). What a draw binds that the game didn't is a stand-in of zeros.
#include <algorithm>
#include <cmath>
#include <bit>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <limits>
#include <new>
#include <span>
#include <string>

#include "cover.hpp"
#include "pipeline_key.hpp"
#include "pipeline_store.hpp"
#include "recording.hpp"
#include "replayer.hpp"
#include "write_lines.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/file.hpp"

namespace nx::render::detail {

using qilin::host::check;

namespace {

// The end of a chunk nothing is put into: a uniform descriptor's range may go on past its slice (bind_uniform_set).
constexpr VkDeviceSize kUniformRange = VkDeviceSize{64} << 10, kChunkUsed = kChunk - kUniformRange;
// What a frame has of the card's own memory for constants (card_copy; the courses need 0.4 to 0.8 MiB), and the most
// one of them may be: with larger ones the card gained nothing more.
constexpr VkDeviceSize kCard = VkDeviceSize{2} << 20, kCardMost = 4096;
constexpr uint32_t kDummyBinding = 16;  // vertex binding of the zero buffer: inputs no attribute feeds
constexpr VkDeviceSize kMostFetched = VkDeviceSize{256} << 20;  // of vertices or indices made for one draw

void expand_instance_stream(uint8_t* out, const uint8_t* source, uint64_t available, uint64_t stride,
                            uint32_t first, uint64_t end, uint32_t divisor) {
    const uint64_t have = available / stride, prefix = std::min<uint64_t>(first, have);
    std::memcpy(out, source, prefix * stride);
    uint64_t at = prefix;
    if (prefix == first) {
        for (uint64_t element = first; at < end && element < have; ++element) {
            const uint64_t repeat = std::min<uint64_t>(divisor, end - at);
            uint8_t* const run = out + at * stride;
            std::memcpy(run, source + element * stride, stride);
            for (uint64_t filled = 1; filled < repeat;) {
                const uint64_t extra = std::min(filled, repeat - filled);
                std::memcpy(run + filled * stride, run, extra * stride);
                filled += extra;
            }
            at += repeat;
        }
    }
    std::memset(out + at * stride, 0, (end - at) * stride);
}

VkCompareOp compare(uint32_t f) { return f >= 1 && f <= 8 ? VkCompareOp(f - 1) : VK_COMPARE_OP_ALWAYS; }

VkStencilOp stencil_op(uint32_t op) {
    switch (op) {
        case 2: return VK_STENCIL_OP_ZERO;
        case 3: return VK_STENCIL_OP_REPLACE;
        case 4: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
        case 5: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
        case 6: return VK_STENCIL_OP_INVERT;
        case 7: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
        case 8: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
        default: return VK_STENCIL_OP_KEEP;
    }
}

uint32_t stencil_write_faces(const SetStencilValues& stencil) {
    return uint32_t((stencil.front.write_mask & 0xFF) != 0) | uint32_t((stencil.back.write_mask & 0xFF) != 0) << 1;
}

void update_depth_stencil_plan(DrawState& draw) {
    const auto& ds = draw.depth_stencil;
    auto& plan = draw.depth_stencil_plan;
    plan.depth_compare = compare(ds.depth_func);
    bool stencil_writes = false;
    for (unsigned f = 0; f < 2; ++f) {
        const StencilFace& face = f ? ds.back : ds.front;
        const uint32_t mask = f ? draw.stencil.back.write_mask : draw.stencil.front.write_mask;
        auto& ops = plan.stencil_ops[f];
        ops[0] = mask & 0xFF ? stencil_op(face.fail) : VK_STENCIL_OP_KEEP;
        ops[1] = mask & 0xFF ? stencil_op(face.pass) : VK_STENCIL_OP_KEEP;
        ops[2] = mask & 0xFF ? stencil_op(face.depth_fail) : VK_STENCIL_OP_KEEP;
        ops[3] = compare(face.func);
        stencil_writes |= ops[0] != VK_STENCIL_OP_KEEP || ops[1] != VK_STENCIL_OP_KEEP || ops[2] != VK_STENCIL_OP_KEEP;
    }
    plan.writes = (ds.depth_test && ds.depth_write) || (ds.stencil_test && stencil_writes);
}

VkCullModeFlags cull_mode(uint32_t c) {
    switch (c) {
        case 1: return VK_CULL_MODE_FRONT_BIT;
        case 2: return VK_CULL_MODE_BACK_BIT;
        case 3: return VK_CULL_MODE_FRONT_AND_BACK;
        default: return VK_CULL_MODE_NONE;
    }
}

enum class Convert { none, quads, line_loop };

// NVNdrawPrimitive as Vulkan's, and what the indices need for it. False: not drawn (patches).
bool topology(uint32_t nvn, VkPrimitiveTopology& t, Convert& convert) {
    convert = Convert::none;
    switch (nvn) {
        case 0: t = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; return true;
        case 1: t = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; return true;
        case 2: t = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP, convert = Convert::line_loop; return true;
        case 3: t = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; return true;
        case 4: t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; return true;
        case 5: t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; return true;
        case 6: t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN; return true;
        case 7: t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, convert = Convert::quads; return true;
        case 8: t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; return true;  // a quad strip's vertices in strip order
        case 9: t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN; return true;    // a convex polygon
        case 10: t = VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY; return true;
        case 11: t = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY; return true;
        case 12: t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY; return true;
        case 13: t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY; return true;
        default: return false;
    }
}

bool is_strip(VkPrimitiveTopology t) {
    return t == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP || t == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP ||
           t == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN || t == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY ||
           t == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY;
}

template <class T>
T ld(const uint8_t* p) {
    T v;
    std::memcpy(&v, p, sizeof v);
    return v;
}

// The channels a colour format has, r, g, b and a from bit 0.
uint32_t channels_of(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R8_UNORM: case VK_FORMAT_R16_SFLOAT: case VK_FORMAT_R32_SFLOAT: return 1;
        case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R16G16_SFLOAT: return 3;
        case VK_FORMAT_B10G11R11_UFLOAT_PACK32: return 7;
        default: return 0xF;
    }
}

}  // namespace

// The members of a pipeline's description that are draw state (all but the targets' formats and samples).
static void describe_state(PipelineDesc& desc, const DrawState& s, VkPrimitiveTopology vt, bool minus_w) {
    desc.topology = uint32_t(vt);
    desc.polygon_mode = s.polygon.mode;
    desc.alpha_to_coverage = s.multisample.alpha_to_coverage;
    desc.minus_w = minus_w;
    desc.logic_op_enable = s.color.logic_op_enable, desc.logic_op = s.color.logic_op;
    desc.blend_enable = s.color.blend_enable;
    desc.masks = s.masks.masks;
    for (uint32_t k = 0; k < 8; ++k) {
        const SetBlend& b = s.blend[k];
        desc.blend[k] = {b.src_rgb, b.dst_rgb, b.src_alpha, b.dst_alpha, b.eq_rgb, b.eq_alpha};
    }
    desc.depth_clamp = s.depth_clamp;
    desc.instanced = 0;
    for (uint32_t l = 0; l < 32; ++l) {
        desc.attribs[l] = {};
        if (l >= s.attribs.size()) continue;
        const VertexAttrib& a = s.attribs[l];
        desc.attribs[l] = {a.nvn_format, a.stream, a.offset};
        if (a.stream < 16 && a.stream < s.streams.size() && s.streams[a.stream].divisor)
            desc.instanced |= 1u << a.stream;
    }
}

// Whether a draw needs the fragment shader that tests its alpha and writes its own depth (spirv_patch.hpp, 4.): an alpha test
// that isn't ALWAYS or, where the shader writes the depth it was given, several samples a pixel (each with a depth of its own
// but for the write). A depth offset is in gl_FragCoord.z already, written or not.
static bool draw_tests_late(const ProgramTemplate& t, const DrawState& s, uint32_t samples) {
    return (t.own_depth && samples > 1) ||
           (t.alpha_tested && s.alpha_test);
}

// A draw found no pipeline and is about to wait for it. A new part of a course comes with several of them at once,
// and built one after the other, each as its draw is reached, their times add up in one frame. So the rest of the
// submitted commands are gone through for the pipelines they will want, and the workers build those meanwhile.
// Nothing is drawn or changed here: a state guessed wrong is one built for nothing, never a wrong picture.
void Replayer::look_ahead() {
    if (!ahead_.work || ahead_.done) return;
    ahead_.done = true;
    const CostScope cost(*this, kCostPipeline);
    DrawState d = draw_;
    SetRenderTargets targets = targets_;
    const bool minus_w = inbox().depth_mode.load(std::memory_order_relaxed) == 0;
    PipelineDesc desc;
    TargetFormats formats;
    bool target_changed = true, changed = true;
    const auto take_targets = [&] {
        for (uint32_t& format : desc.color_nvn) format = 0;
        desc.depth_nvn = 0;
        desc.samples = PipelineDesc{}.samples;
        const auto take = [&](TextureId id, uint32_t view_format, uint32_t& out) {
            const auto t = id ? textures().find(id) : textures().end();
            if (t == textures().end()) return;
            out = view_format ? view_format : t->second.desc.nvn_format;
            desc.samples = t->second.gpu ? uint32_t(t->second.gpu.samples) : std::max(t->second.desc.samples, 1u);
        };
        for (size_t k = 0; k < std::min<size_t>(targets.colors.size(), 8); ++k)
            take(targets.colors[k], targets.views[k].nvn_format, desc.color_nvn[k]);
        take(targets.depth, 0, desc.depth_nvn);
        formats = predict_targets(desc, gpu_);
    };
    uint32_t topology_before = ~0u;
    const auto draws = [&](uint32_t nvn_topology) {
        if (!changed && !target_changed && nvn_topology == topology_before) return;
        VkPrimitiveTopology vt;
        Convert convert;
        if (!topology(nvn_topology, vt, convert)) return;
        const auto it = programs_.find(d.program);
        if (it == programs_.end()) return;
        Program& p = it->second;
        if (!p.made && presents_seen_ >= p.retry_at) make_program(p);
        const nx::gpu::ShaderInfo* vs = p.shared ? p.stage(Stage::vertex) : nullptr;
        const nx::gpu::ShaderInfo* fs = p.shared ? p.stage(Stage::fragment) : nullptr;
        if (!p.valid || p.compute || !vs) return;
        if (target_changed) take_targets();
        target_changed = changed = false;
        topology_before = nvn_topology;
        describe_state(desc, d, vt, minus_w);
        desc.late_tests = draw_tests_late(*p.shared, d, uint32_t(formats.samples));
        const KeyResult made =
            make_key(desc, formats, p.shared->content.lo, p.shared->content.hi, vs->input_mask, fs ? fs->fragment_output_map : 0, gpu_);
        PipelineKey key = canonical(made.key, dyn_.caps());
        key.late_tests = uint16_t(desc.late_tests);
        store_->expect(*p.shared, key);
    };
    const auto look = [&](const Command& c) {
        std::visit(Overloaded{
                       [&](const Boxed<SetRenderTargets>& t) { targets = *t, target_changed = true; },
                       [&](const BindProgram& b) { d.program = b.program, changed = true; },
                       [&](const Boxed<SetVertexAttribs>& a) { d.attribs = a->attribs, changed = true; },
                       [&](const Boxed<SetVertexStreams>& s) { d.streams = s->streams, changed = true; },
                       [&](const SetBlend& b) {
                           if (b.target < 8) d.blend[b.target] = b, changed = true;
                       },
                       [&](const SetColorState& s) { d.color = s, d.update_alpha_test(), changed = true; },
                       [&](const SetChannelMasks& m) { d.masks = m, changed = true; },
                       [&](const SetPolygon& s) { d.polygon = s, changed = true; },
                       [&](const SetMultisample& s) { d.multisample = s, changed = true; },
                       [&](const SetDepthClamp& s) { d.depth_clamp = s.enable, changed = true; },
                       [&](const SetAlphaRef& s) { d.alpha_ref = s.ref, d.update_alpha_test(); },
                       [&](const Draw& dr) { draws(dr.topology); },
                       [&](const DrawIndexed& dr) { draws(dr.topology); },
                       [&](const DrawIndirect& dr) { draws(dr.topology); },
                       [&](const Boxed<DrawIndexedIndirect>& dr) { draws(dr->topology); },
                       [&](const auto&) {},
                   },
                   c);
    };
    const auto& stretches = ahead_.work->stretches;
    for (size_t s = ahead_.stretch; s < stretches.size(); ++s)
        for (size_t k = s == ahead_.stretch ? ahead_.command + 1 : 0; k < stretches[s].size(); ++k) look(stretches[s][k]);
}

// ---- state --------------------------------------------------------------------------------------------------------

namespace {

uint64_t mixed_all(uint64_t h, std::initializer_list<uint32_t> values) {
    for (const uint32_t v : values) h = mixed(h, v);
    return h;
}
// The hash of a part of a pipeline's state, by its members (some have padding).
uint64_t state_hash(uint32_t part, const SetBlend& b) {
    return mixed_all(part, {b.src_rgb, b.dst_rgb, b.src_alpha, b.dst_alpha, b.eq_rgb, b.eq_alpha});
}
uint64_t state_hash(uint32_t part, const SetColorState& s) {
    return mixed_all(part, {s.blend_enable, s.logic_op_enable, s.logic_op, s.alpha_func});
}
uint64_t state_hash(uint32_t part, const SetChannelMasks& m) { return mixed(part, m.masks); }
uint64_t state_hash(uint32_t part, const SetPolygon& s) {
    return mixed_all(part, {s.cull, s.front_face, s.mode, s.offset_enables});
}
uint64_t state_hash(uint32_t part, const SetMultisample& s) { return mixed_all(part, {s.samples, s.alpha_to_coverage}); }
uint64_t state_hash(uint32_t part, bool on) { return mixed(part, on); }
uint64_t state_hash(uint32_t part, const std::vector<VertexAttrib>& attribs) {
    uint64_t h = mixed(part, attribs.size());
    for (const VertexAttrib& a : attribs) h = mixed(mixed(h, uint64_t(a.nvn_format) << 32 | a.stream), a.offset);
    return h;
}
uint64_t state_hash(uint32_t part, const std::vector<VertexStream>& streams) {
    uint64_t h = mixed(part, streams.size());
    for (const VertexStream& s : streams) h = mixed(h, uint64_t(s.stride) << 32 | s.divisor);
    return h;
}

}  // namespace

void Replayer::update_polygon_plan() {
    const SetPolygon& p = draw_.polygon;
    polygon_cull_ = no_cull_ ? VkCullModeFlags(VK_CULL_MODE_NONE) : cull_mode(p.cull);
    polygon_front_ = p.front_face == 1 ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    // The offset bit follows the effective mode, including a fallback to filled polygons.
    const bool has_mode = p.mode == 0 ? gpu_.point_polygons : p.mode == 1 && gpu_.fill_mode_non_solid;
    const unsigned offset_bit = has_mode ? p.mode : 2u;
    polygon_bias_ = (p.offset_enables >> offset_bit & 1) != 0;
    if (stats_on_) ++stats_[kPolygonPlans];
}

void Replayer::update_depth_bias_plan() {
    depth_bias_plan_ = depth_bias_units(draw_.depth_bias.units, depth_bias_guest_bits_, depth_bias_guest_bits_ != 0,
                                       dyn_.caps().bias_unorm);
    if (stats_on_) ++stats_[kDepthBiasPlans];
}

void Replayer::update_line_width() {
    device_line_width_ = gpu_.wide_lines ? std::clamp(draw_.line_width, 1.0f, gpu_.max_line_width) : 1.0f;
}

void Replayer::state(const Command& c) {
    DrawState& d = draw_;
    auto stage = [](Stage s) { return std::min<size_t>(size_t(s), 5); };
    // State a pipeline is made of: the next draw's key is another only if it has changed.
    const auto keyed = [this](uint32_t part, auto& held, const auto& set) {
        if (held == set) return false;
        held = set;
        key_part(part, state_hash(part, set));
        return true;
    };
    std::visit(
        Overloaded{
            [&](const BindProgram& b) { d.program = b.program; },
            [&](const BindUniformBuffer& b) { bind_uniform(b); },
            [&](const BindStorageBuffer& b) {
                if (b.index >= 16) return;
                const size_t s = stage(b.stage);
                auto& bound = d.storage[s][b.index];
                if (!bound.bind(b.memory, b.size)) return;
                cur_->storage_uniforms[s] = {};
                uniform_binding_changed(s, 0);
            },
            [&](const Boxed<UpdateUniformBuffer>& boxed) {
                const UpdateUniformBuffer& u = *boxed;
                if (!u.memory || u.data.empty()) return;
                std::memcpy(u.memory, u.data.data(), u.data.size());
                // Later draws copy again what overlaps the update (the rest stays as copied).
                if (cur_->copied.forget(u.memory, u.memory + u.data.size(),
                                        stats_on_ ? &stats_[kGuestCopyEntriesSkipped] : nullptr))
                    ++copies_epoch_;
            },
            [&](const SetTexturePool& p) {
                if (std::exchange(d.texture_pool, p.pool) != p.pool) texture_binding_program_ = 0;
            },
            [&](const SetSamplerPool& p) {
                if (std::exchange(d.sampler_pool, p.pool) != p.pool) texture_binding_program_ = 0;
            },
            [&](const BindTexture& b) {
                if (b.index >= 32) return;
                const size_t s = stage(b.stage);
                auto& bound = d.textures[s][b.index];
                if (bound == b.handle) return;
                bound = b.handle;
                if (cached_texture_slots_[s] & (1u << b.index)) texture_binding_program_ = 0;
                cur_->texture_uniforms[s] = {};
                uniform_binding_changed(s, 2);
            },
            [&](const BindImage& b) {
                const size_t s = stage(b.stage);
                if (b.index < 8 && std::exchange(d.images[s][b.index], b.handle) != b.handle &&
                    (cached_image_slots_[s] & (1u << b.index)))
                    texture_binding_program_ = 0;
            },
            [&](const BindVertexBuffer& b) {
                if (b.index < 16 && d.vertex_buffers[b.index].bind(b.memory, b.size)) ++vertex_bindings_epoch_;
            },
            [&](const Boxed<SetVertexAttribs>& a) { keyed(kPartAttribs, d.attribs, a->attribs); },
            [&](const Boxed<SetVertexStreams>& s) {
                if (!keyed(kPartStreams, d.streams, s->streams)) return;
                ++vertex_bindings_epoch_;
                d.vertex_fetch_limits.fill(uint32_t(kMostFetched));
                for (size_t i = 0; i < std::min(d.streams.size(), d.vertex_fetch_limits.size()); ++i)
                    d.vertex_fetch_limits[i] = uint32_t(kMostFetched / std::max(d.streams[i].stride, 1u));
            },
            [&](const SetBlend& b) {
                if (b.target < 8) keyed(kPartBlend + b.target, d.blend[b.target], b);
            },
            [&](const SetColorState& s) {
                const bool test_changed = d.color.alpha_func != s.alpha_func;
                keyed(kPartColor, d.color, s);
                if (!test_changed) return;
                d.update_alpha_test();
                if (stats_on_) ++stats_[kAlphaTestPlans];
            },
            [&](const SetChannelMasks& m) { keyed(kPartMasks, d.masks, m); },
            [&](const SetDepthStencil& s) {
                if (d.depth_stencil == s) return;
                d.depth_stencil = s;
                update_depth_stencil_plan(d);
                if (stats_on_) ++stats_[kDepthStencilPlans];
            },
            [&](const SetPolygon& s) {
                if (d.polygon == s) return;
                keyed(kPartPolygon, d.polygon, s);
                update_polygon_plan();
            },
            [&](const SetMultisample& s) { keyed(kPartMultisample, d.multisample, s); },
            [&](const SetBlendColor& s) { d.blend_color = s; },
            [&](const SetDepthBias& s) {
                const bool units_changed = std::bit_cast<uint32_t>(d.depth_bias.units) != std::bit_cast<uint32_t>(s.units);
                d.depth_bias = s;
                if (units_changed) update_depth_bias_plan();
            },
            [&](const SetStencilValues& s) {
                const bool writes_changed = stencil_write_faces(d.stencil) != stencil_write_faces(s);
                d.stencil = s;
                if (writes_changed) {
                    update_depth_stencil_plan(d);
                    if (stats_on_) ++stats_[kDepthStencilPlans];
                }
            },
            [&](const SetLineWidth& s) {
                if (std::bit_cast<uint32_t>(d.line_width) == std::bit_cast<uint32_t>(s.width)) return;
                d.line_width = s.width;
                update_line_width();
            },
            [&](const SetPointSize& s) { d.point_size = s.size; },
            [&](const SetDepthRange& s) {
                if (std::memcmp(&d.depth_range, &s, sizeof s) == 0) return;
                d.depth_range = s;
                viewport_cache_.valid = false;
            },
            [&](const SetPrimitiveRestart& s) { d.restart = s; },
            [&](const SetDepthClamp& s) { keyed(kPartClamp, d.depth_clamp, s.enable); },
            [&](const SetRasterizerDiscard& s) { d.rasterizer_discard = s.enable; },
            [&](const SetAlphaRef& s) {
                if (std::bit_cast<uint32_t>(d.alpha_ref) == std::bit_cast<uint32_t>(s.ref)) return;
                d.alpha_ref = s.ref;
                d.update_alpha_test();
                if (stats_on_) ++stats_[kAlphaTestPlans];
            },
            [&](const Draw& dr) {
                draw(dr.topology, dr.count, dr.instances, dr.first, dr.first_instance, nullptr, 0, 0);
            },
            [&](const DrawIndexed& dr) {
                const uint32_t size = dr.index_type == 0 ? 1 : dr.index_type == 1 ? 2 : 4;
                const uint32_t count = uint32_t(std::min<uint64_t>(dr.count, dr.size / size));
                if (dr.indices)
                    draw(dr.topology, count, dr.instances, 0, dr.first_instance, dr.indices, dr.index_type,
                         dr.base_vertex);
            },
            [&](const DrawIndirect& dr) {
                for (uint32_t k = 0; dr.args && k < dr.draws; ++k) {
                    const uint8_t* a = dr.args + uint64_t(k) * dr.stride;
                    if (recorder_) reads_guest(a, 16);
                    draw(dr.topology, ld<uint32_t>(a), ld<uint32_t>(a + 4), ld<uint32_t>(a + 8), ld<uint32_t>(a + 12),
                         nullptr, 0, 0);
                }
            },
            [&](const Boxed<DrawIndexedIndirect>& boxed) {
                const DrawIndexedIndirect& dr = *boxed;
                const uint32_t size = dr.index_type == 0 ? 1 : dr.index_type == 1 ? 2 : 4;
                for (uint32_t k = 0; dr.args && dr.indices && k < dr.draws; ++k) {
                    const uint8_t* a = dr.args + uint64_t(k) * dr.stride;
                    if (recorder_) reads_guest(a, 20);
                    const uint64_t first = ld<uint32_t>(a + 8);
                    if (first * size >= dr.size) continue;
                    const uint32_t count = uint32_t(std::min<uint64_t>(ld<uint32_t>(a), (dr.size - first * size) / size));
                    draw(dr.topology, count, ld<uint32_t>(a + 4), 0, ld<uint32_t>(a + 16), dr.indices + first * size,
                         dr.index_type, ld<int32_t>(a + 12));
                }
            },
            [&](const Dispatch& dp) { dispatch(dp.x, dp.y, dp.z); },
            [&](const DispatchIndirect& dp) {
                if (recorder_ && dp.args) reads_guest(dp.args, 12);
                if (dp.args) dispatch(ld<uint32_t>(dp.args), ld<uint32_t>(dp.args + 4), ld<uint32_t>(dp.args + 8));
            },
            [&](const Barrier&) {
                // Images change hands by their own barriers (Replayer::barrier): this one is for memory that shaders
                // stored to. With nothing stored, ending the pass here would only make the GPU load it again.
                if (!stores_pending_) return;
                end_pass();
                memory_barrier();
            },
            [&](const Boxed<SetRenderTargets>& t) {
                // A pass under way ends with the first draw or clear into other targets, not before: the game often
                // sets others and comes back without having drawn.
                if (*t == targets_) {
                    ++stats_[kTargetsRepeated];
                    return;
                }
                if (!pass_begun_ && pass_open_) end_pass();
                if (pass_begun_ && !pass_left_) pass_targets_ = targets_;
                pass_left_ = pass_begun_ && *t != pass_targets_;
                set_targets(*t);
            },
            [&](const ClearColor& cc) { clear_color(cc); },
            [&](const ClearDepthStencil& cd) { clear_depth_stencil(cd); },
            [&](const Boxed<SceneCapture>& s) { capture_scene(*s); },
            [&](const SceneDepth& s) { set_scene_depth(s.texture); },
            [&](const SetViewport& v) {
                if (viewport_set_ && std::memcmp(&viewport_, &v, sizeof v) == 0) return;
                viewport_ = v;
                viewport_set_ = true;
                viewport_cache_.valid = false;
            },
            [&](const SetScissor& s) {
                if (s.rect == scissor_) return;
                scissor_ = s.rect;
                scissor_cache_.valid = false;
            },
            [&](const Boxed<CopyTexture>& cp) { copy(*cp); },
            [&](const Boxed<ClearTexture>& ct) { clear_texture(*ct); },
        },
        c);
}

void Replayer::memory_barrier() {
    stores_pending_ = false;
    auto mb = vk<VkMemoryBarrier2>(VK_STRUCTURE_TYPE_MEMORY_BARRIER_2);
    mb.srcStageMask = mb.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    mb.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    auto d = vk<VkDependencyInfo>(VK_STRUCTURE_TYPE_DEPENDENCY_INFO);
    d.memoryBarrierCount = 1;
    d.pMemoryBarriers = &mb;
    vkCmdPipelineBarrier2(cur_->cmd, &d);
}

// A rectangle of the current targets in the game's coordinates, as Vulkan's (flipped for a lower-left window origin),
// within the targets.
VkRect2D Replayer::scissor_rect(bool lower_left) {
    const VkExtent2D extent = pass_area_.extent;
    VkExtent2D source{};
    if (fsr3_redirect_ && !targets_.colors.empty() && targets_.colors[0] == fsr3_redirect_ &&
        scissor_.w <= fsr3_original_.width && scissor_.h <= fsr3_original_.height)
        source = {fsr3_original_.width, fsr3_original_.height};
    const auto same_extent = [](VkExtent2D a, VkExtent2D b) { return a.width == b.width && a.height == b.height; };
    auto& cached = scissor_cache_;
    if (cached.valid && cached.lower_left == lower_left && same_extent(cached.extent, extent) && same_extent(cached.source, source)) {
        if (stats_on_) ++stats_[kScissorRectsReused];
        return cached.rect;
    }

    auto [x, y, w, h] = scissor_;
    const int64_t width = extent.width, height = extent.height;
    if (source.width && source.height) {
        const int64_t source_w = source.width, source_h = source.height;
        const int64_t x1 = (int64_t(x) + w) * width / source_w, y1 = (int64_t(y) + h) * height / source_h;
        x = int32_t(int64_t(x) * width / source_w);
        y = int32_t(int64_t(y) * height / source_h);
        w = uint32_t(x1 - x);
        h = uint32_t(y1 - y);
    }
    int64_t y0 = y;
    if (lower_left) y0 = height - (int64_t(y) + h);
    const int64_t x0c = std::max<int64_t>(x, 0), y0c = std::max<int64_t>(y0, 0);
    const int64_t x1 = std::min<int64_t>(int64_t(x) + w, width), y1 = std::min<int64_t>(y0 + h, height);
    cached = {extent, source, {}, lower_left, true};
    if (x1 > x0c && y1 > y0c)
        cached.rect = {{int32_t(x0c), int32_t(y0c)}, {uint32_t(x1 - x0c), uint32_t(y1 - y0c)}};
    return cached.rect;
}

VkViewport Replayer::draw_viewport(bool lower_left) {
    const VkExtent2D extent = pass_area_.extent;
    const float width = float(extent.width), height = float(extent.height);
    VkExtent2D source{};
    if (fsr3_redirect_ && !targets_.colors.empty() && targets_.colors[0] == fsr3_redirect_ &&
        (viewport_set_ ? viewport_.w : width) <= float(fsr3_original_.width) &&
        (viewport_set_ ? viewport_.h : height) <= float(fsr3_original_.height))
        source = {fsr3_original_.width, fsr3_original_.height};

    auto& cached = viewport_cache_;
    if (cached.valid && cached.lower_left == lower_left && cached.extent.width == extent.width &&
        cached.extent.height == extent.height && cached.source.width == source.width && cached.source.height == source.height) {
        if (stats_on_) ++stats_[kViewportsReused];
        return cached.viewport;
    }

    SetViewport v = viewport_set_ ? viewport_ : SetViewport{0, 0, width, height};
    if (source.width && source.height) {
        const float sx = width / float(source.width), sy = height / float(source.height);
        v = {v.x * sx, v.y * sy, v.w * sx, v.h * sy};
    }
    // Both NVN origins have +y up in clip space. The Vulkan viewport flips
    // which edge its rectangle starts at without changing the game's winding.
    const VkViewport viewport{v.x, lower_left ? height - v.y : v.y + v.h, v.w, -v.h,
                              std::clamp(draw_.depth_range.near_z, 0.0f, 1.0f), std::clamp(draw_.depth_range.far_z, 0.0f, 1.0f)};
    cached = {extent, source, viewport, lower_left, true};
    return viewport;
}

// ---- upload memory and descriptor sets ----------------------------------------------------------------------------

Slice Replayer::upload_memory(VkDeviceSize size, VkDeviceSize align, bool* host_cached) {
    Frame& f = *cur_;
    const auto slice = [&](const PoolBuffer& buffer, VkDeviceSize offset) {
        if (host_cached) *host_cached = (gpu_.memory.memoryTypes[buffer.memory.type].propertyFlags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != 0;
        return Slice{buffer.buffer, offset, size, static_cast<uint8_t*>(buffer.mapped) + offset, nullptr};
    };
    // Grow the owning vector before taking a spare or creating a Vulkan buffer.
    const auto acquire = [](std::vector<PoolBuffer>& buffers, auto&& make) {
        buffers.emplace_back();
        try {
            buffers.back() = make();
        } catch (...) {
            buffers.pop_back();
            throw;
        }
    };
    // Whole 16-byte units: a descriptor's range is the slice's size rounded up to 16 (write_buffer), which must stay
    // within the buffer (VUID-VkDescriptorBufferInfo-range-00342) at a chunk's end or in a buffer of its own.
    size = std::max<VkDeviceSize>((size + 15) / 16 * 16, 16);
    if (size > kChunk / 2) {
        acquire(f.big, [&] {
            PoolBuffer ready;
            if (size <= kChunk && f.big_spare.empty() && memory_ahead_->take(ready)) return ready;
            return spare_buffer(f.big_spare, size, kUploadUsage);
        });
        return slice(f.big.back(), 0);
    }
    for (;;) {
        if (f.chunk == f.chunks.size()) {
            acquire(f.chunks, [&] {
                PoolBuffer ready;
                return memory_ahead_->take(ready) ? ready : host_buffer(kChunk, kUploadUsage);
            });
        }
        const VkDeviceSize next = f.chunk_used + align - 1;
        const VkDeviceSize at = std::has_single_bit(align) ? next & ~(align - 1) : next / align * align;
        if (at + size <= kChunkUsed) {
            f.chunk_used = at + size;
            return slice(f.chunks[f.chunk], at);
        }
        ++f.chunk, f.chunk_used = 0;
    }
}

// Constants a draw reads from the computer's memory it waits for, one trip across the bus after the other: every seventh
// or eighth of the graphics card's milliseconds at 720p. Written by the CPU they go across the bus as well, but nine of
// ten bytes are what the same place held the last time (the draws come in the same order): those aren't written again.
Slice Replayer::card_copy(const uint8_t* bytes, VkDeviceSize size, VkDeviceSize align) {
    Frame& f = *cur_;
    align = std::max<VkDeviceSize>(align, kLine);
    if (card_memory_ && std::has_single_bit(align)) {
        if (!f.card) {
            card_memory_ = memory_->card_type() != UINT32_MAX && memory_->card_buffer(kCard, kUploadUsage, f.card) == VK_SUCCESS;
            if (card_memory_) f.card_held = std::make_unique<uint8_t[]>(size_t(kCard)), std::memset(f.card.mapped, 0, size_t(kCard));
        }
        const VkDeviceSize at = (f.card_used + align - 1) & ~(align - 1), whole = lines(std::max<VkDeviceSize>(size, 1));
        if (card_memory_ && at + whole <= kCard - kUniformRange) {
            f.card_used = at + whole;
            const Slice s{f.card.buffer, at, size, static_cast<uint8_t*>(f.card.mapped) + at, nullptr};
            write_lines(s.data, f.card_held.get() + at, bytes, size_t(size));
            return s;
        }
    }
    Slice s = upload_memory(size, align);
    std::memcpy(s.data, bytes, size_t(size));
    s.size = size;
    return s;
}

Slice Replayer::copy_guest(const uint8_t* memory, uint64_t size, bool ours, bool written) {
    const CostScope cost(*this, kCostGuest);
    if (recorder_) [[unlikely]] reads_guest(memory, size);
    if (const Slice* found = cur_->copied.find(memory, size); found && (found->data || !ours) && !(written && found->buffer == cur_->card.buffer)) {
        Slice s = *found;
        s.size = size;
        return s;
    }
    auto* const probes_reused = stats_on_ ? &stats_[kGuestCopyProbesReused] : nullptr;
    // Reap overlapping writes before checking the page stamps on a kept copy.
    if (pending_buffer_writes_) wait_for_guest_writes(memory, size);
    if (!ours) {
        if (const Slice kept = kept_copy(memory, size); kept.buffer) {
            if (cur_->copied.add(kept, probes_reused)) ++copies_epoch_;
            return kept;
        }
    }
    Slice s;
    if (size <= kCardMost && !written) {
        s = card_copy(memory, size, guest_copy_alignment_);
    } else {
        s = upload_memory(size, guest_copy_alignment_);
        std::memcpy(s.data, memory, size);
    }
    s.size = size;
    s.source = memory;
    // A bind can hold the earlier slice. Revalidate it if the table now prefers another copy.
    if (cur_->copied.add(s, probes_reused)) ++copies_epoch_;
    return s;
}

void Replayer::wait_for_guest_writes(const uint8_t* memory, uint64_t size) {
    const auto start = reinterpret_cast<uintptr_t>(memory);
    // Find the newest overlapping submission. Reap through it in queue order
    // so that later unrelated work can remain in flight.
    for (size_t offset = frames_.size(); offset > 0; --offset) {
        const size_t slot = (next_frame_ + offset - 1) % frames_.size();
        if (!(pending_buffer_writes_ & (1u << slot))) continue;
        const Frame& frame = frames_[slot];
        if (!frame.write_back_pages.may_touch(start, size)) {
            if (stats_on_) stats_[kPendingWriteScansSkipped] += frame.write_backs.size();
            continue;
        }
        if (std::ranges::any_of(frame.write_backs, [&](const Frame::WriteBack& w) {
                const auto at = reinterpret_cast<uintptr_t>(w.guest);
                return at <= start ? start - at < w.size : at - start < size;
            })) {
            reap_finished(&frame);
            return;
        }
    }
}

void Replayer::write_back(const Slice& copy) {
    if (!copy.source || !copy.data || !copy.size) return;
    auto& frame = *cur_;
    auto& writes = frame.write_backs;
    auto& indices = frame.write_back_indices;
    const auto extend = [&](Frame::WriteBack& w) {
        stores_pending_ = true;
        if (copy.size <= w.size) return;
        w.size = copy.size;
        frame.write_back_pages.mark(reinterpret_cast<uintptr_t>(w.guest), w.size);
    };
    if (!writes.empty() && writes.back().data == copy.data) return extend(writes.back());
    if (indices.empty()) {
        for (auto& w : writes)
            if (w.data == copy.data) return extend(w);
    } else if (const auto it = indices.find(copy.data); it != indices.end()) {
        if (stats_on_) ++stats_[kWriteBackIndexHits];
        return extend(writes[it->second]);
    }
    const size_t index = writes.size();
    writes.push_back({const_cast<uint8_t*>(copy.source), copy.data, copy.size});
    stores_pending_ = true;
    frame.write_back_pages.mark(reinterpret_cast<uintptr_t>(copy.source), copy.size);
    // The list owns the writes in commit order. If its optional index cannot grow,
    // keep scanning the list for the rest of this frame.
    try {
        if (!indices.empty()) indices.emplace(copy.data, index);
        else if (index == 8)
            for (size_t i = 0; i < writes.size(); ++i) indices.emplace(writes[i].data, i);
    } catch (const std::bad_alloc&) {
        indices.clear();
    }
}

Slice Replayer::zeros() const { return {dummy_buffer_.buffer, 0, 0x10000, nullptr, nullptr}; }

namespace {

// A set from the pool (null: the pool is used up, or there is no memory for it: another pool may do).
VkDescriptorSet set_from(VkDevice device, VkDescriptorPool pool, VkDescriptorSetLayout layout) {
    auto ai = vk<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
    ai.descriptorPool = pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &layout;
    VkDescriptorSet set = VK_NULL_HANDLE;
    const VkResult r = vkAllocateDescriptorSets(device, &ai, &set);
    if (r == VK_SUCCESS) return set;
    if (r != VK_ERROR_OUT_OF_POOL_MEMORY && r != VK_ERROR_FRAGMENTED_POOL && !qilin::host::out_of_memory(r))
        check(r, "vkAllocateDescriptorSets");
    return VK_NULL_HANDLE;
}

}  // namespace

void Replayer::append_pool(std::vector<VkDescriptorPool>& pools, uint32_t sets, std::span<const VkDescriptorPoolSize> sizes) {
    auto ci = vk<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
    ci.maxSets = sets;
    ci.poolSizeCount = uint32_t(sizes.size());
    ci.pPoolSizes = sizes.data();
    // Allocate space for the handle before the driver creates a pool.
    pools.push_back(VK_NULL_HANDLE);
    try {
        VkDescriptorPool pool = VK_NULL_HANDLE;
        with_room([&] { return vkCreateDescriptorPool(gpu_.device, &ci, nullptr, &pool); }, "vkCreateDescriptorPool");
        pools.back() = pool;
    } catch (...) {
        pools.pop_back();
        throw;
    }
}

// The sets that name something destroyed: out, and their places free for others.
void SetCache::sweep() {
    if (gone.empty()) return;
    std::ranges::sort(gone);
    const auto is_gone = [&](uint64_t handle, VkObjectType type) {
        return handle && std::ranges::binary_search(gone, std::pair{handle, type});
    };
    std::erase_if(entries, [&](const auto& item) {
        const Entry& e = item.second;
        const bool named = std::ranges::any_of(e.bindings, [&](const ResourceBinding& b) {
            switch (b.type) {
                case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
                    return is_gone(b.a, VK_OBJECT_TYPE_SAMPLER) || is_gone(b.b, VK_OBJECT_TYPE_IMAGE_VIEW);
                case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
                case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
                    return is_gone(b.b, VK_OBJECT_TYPE_IMAGE_VIEW);
                case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
                case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
                    return is_gone(b.a, VK_OBJECT_TYPE_BUFFER_VIEW);
                default:
                    return is_gone(b.a, VK_OBJECT_TYPE_BUFFER);
            }
        });
        if (named && e.set) spare[e.layout].push_back(e.set);
        return named;
    });
    gone.clear();
}

VkDescriptorSet Replayer::allocate_set(VkDescriptorSetLayout layout) {
    static constexpr VkDescriptorPoolSize kSizes[] = {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 8192},         {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2048},
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 4096},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 8192}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1024},
        {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 512},    {VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, 512},
        {VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 64}};
    Frame& f = *cur_;
    f.pool_used = true;
    for (int fresh = 0;; ++f.pool) {
        if (f.pool == f.pools.size()) append_pool(f.pools, 2048, kSizes), ++fresh;
        if (const VkDescriptorSet set = set_from(gpu_.device, f.pools[f.pool], layout)) return set;
        if (fresh == 1) make_room();
        else if (fresh > 2) check(VK_ERROR_OUT_OF_HOST_MEMORY, "vkAllocateDescriptorSets");  // (ends the game, saying so)
    }
}

VkDescriptorSet Replayer::kept_set(VkDescriptorSetLayout layout, const std::vector<ResourceBinding>& bindings) {
    static constexpr VkDescriptorPoolSize kSizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 4096},
                                                      {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4096},
                                                      {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 256},
                                                      {VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 64}};
    SetCache& c = set_cache_;
    c.sweep();
    uint64_t h = std::bit_cast<uint64_t>(layout);
    for (const ResourceBinding& b : bindings)
        h = mixed(mixed(mixed(h, uint64_t(b.binding) << 32 | b.element), b.a), b.b ^ std::rotl(b.c, 32));
    const auto existing = c.entries.find(h);
    const bool missing = existing == c.entries.end();
    if (!missing && existing->second.set && existing->second.layout == layout && existing->second.bindings == bindings)
        return existing->second.set;
    if (missing && c.entries.size() >= SetCache::kMost) {
        // The commands recorded so far may use them: gone with this frame, the newest there is.
        cur_->retired_pools.insert(cur_->retired_pools.end(), c.pools.begin(), c.pools.end());
        c.pools.clear();
        c.entries.clear();
        c.spare.clear();
    }
    SetCache::Entry& e = missing ? c.entries.try_emplace(h).first->second : existing->second;
    e.set = VK_NULL_HANDLE;
    e.bindings = bindings;
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (const auto s = c.spare.find(layout); s != c.spare.end() && !s->second.empty()) {
        set = s->second.back();
        s->second.pop_back();
    }
    if (!set && !c.pools.empty()) set = set_from(gpu_.device, c.pools.back(), layout);
    if (!set) {
        append_pool(c.pools, 1024, kSizes);
        set = set_from(gpu_.device, c.pools.back(), layout);
        if (!set) {
            c.entries.erase(h);
            const VkDescriptorSet transient = allocate_set(layout);
            write_set(transient, bindings);
            return transient;
        }
    }
    write_set(set, bindings);
    e.layout = layout;
    e.set = set;
    return set;
}

void Replayer::write_set(VkDescriptorSet set, const std::vector<ResourceBinding>& bindings) {
    // (Reserved: the writes point into them.)
    descriptor_writes_.clear(), descriptor_buffers_.clear(), descriptor_images_.clear(), descriptor_views_.clear();
    descriptor_buffers_.reserve(bindings.size()), descriptor_images_.reserve(bindings.size());
    descriptor_views_.reserve(bindings.size());
    for (const ResourceBinding& b : bindings) {
        VkWriteDescriptorSet* start = nullptr;
        VkWriteDescriptorSet* previous = descriptor_writes_.empty() ? nullptr : &descriptor_writes_.back();
        // Keep gaps, rewrites of the same element, and changes of binding or type
        // in order. Only a consecutive run in a single array shares a write.
        if (previous && previous->dstBinding == b.binding && previous->descriptorType == b.type &&
            uint64_t(previous->dstArrayElement) + previous->descriptorCount == b.element) {
            ++previous->descriptorCount;
        } else {
            start = &descriptor_writes_.emplace_back(vk<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET));
            start->dstSet = set;
            start->dstBinding = b.binding;
            start->dstArrayElement = b.element;
            start->descriptorCount = 1;
            start->descriptorType = b.type;
        }
        switch (b.type) {
            case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
            case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
            case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER: {
                const auto& info = descriptor_buffers_.emplace_back(VkDescriptorBufferInfo{std::bit_cast<VkBuffer>(b.a), b.b, b.c});
                if (start) start->pBufferInfo = &info;
                break;
            }
            case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
            case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER: {
                const auto& view = descriptor_views_.emplace_back(std::bit_cast<VkBufferView>(b.a));
                if (start) start->pTexelBufferView = &view;
                break;
            }
            default: {
                const auto& info = descriptor_images_.emplace_back(VkDescriptorImageInfo{
                    std::bit_cast<VkSampler>(b.a), std::bit_cast<VkImageView>(b.b), VkImageLayout(b.c)});
                if (start) start->pImageInfo = &info;
                break;
            }
        }
    }
    if (!descriptor_writes_.empty())
        vkUpdateDescriptorSets(gpu_.device, uint32_t(descriptor_writes_.size()), descriptor_writes_.data(), 0, nullptr);
}

// ---- resources ----------------------------------------------------------------------------------------------------

uint64_t Replayer::TextureHandles::read(uint32_t element) const {
    if (element >= count) return 0;
    return bound ? bound[element] : ld<uint32_t>(uniform + size_t(element) * sizeof(uint32_t));
}

// Select a binding's available handles once. Missing words, including a truncated array's tail, read as zero.
Replayer::TextureHandles Replayer::texture_handles(Program::HandleLocation location, uint32_t elements, bool image) const {
    if (location.kind == Program::HandleLocation::bound) {
        const std::span<const uint64_t> all = image ? std::span<const uint64_t>(draw_.images[location.stage])
                                                    : std::span<const uint64_t>(draw_.textures[location.stage]);
        if (location.first >= all.size()) return {};
        return {all.data() + location.first, nullptr, uint32_t(std::min<size_t>(elements, all.size() - location.first))};
    }
    if (location.kind == Program::HandleLocation::uniform) {
        const DrawState::Buffer& b = draw_.uniforms[location.stage][location.slot];
        const uint64_t at = uint64_t(location.first) * sizeof(uint32_t);
        if (!b.memory || at >= b.size) return {};
        const auto count = uint32_t(std::min<uint64_t>(elements, (b.size - at) / sizeof(uint32_t)));
        if (!count) return {};
        const uint8_t* const first = b.memory + at;
        if (recorder_) [[unlikely]] recorder_->reads(first, uint64_t(count) * sizeof(uint32_t));
        return {nullptr, first, count};
    }
    return {};
}

void Replayer::resolve_textures(const Program& p, std::vector<TexUse>& uses) {
    if (p.texture_uses.empty()) {
        uses.clear();
        return;
    }
    const bool cacheable = p.only_bound_handles && p.generation != 0;
    const bool same = cacheable && texture_binding_program_ == p.generation;
    if (same && !cached_texture_bindings_.empty()) {
        uses = cached_texture_bindings_;
        if (stats_on_) stats_[kTextureBindingsReused] += uses.size();
        return;
    }
    if (!same) {
        cached_texture_bindings_.clear();
        texture_binding_program_ = cacheable ? p.generation : 0;
        if (cacheable) cached_texture_slots_.fill(0), cached_image_slots_.fill(0);
    }
    uses.clear();
    const auto select = [&](auto& pools, auto& selected, uint64_t id) {
        const bool cached = selected.id == id;
        if (stats_on_) ++stats_[cached ? kPoolReused : kPoolLookups];
        if (!cached) {
            const auto pool = pools.find(id);
            selected = {id, pool == pools.end() ? nullptr : &pool->second};
        }
        return selected.entries;
    };
    auto* const pool = select(texture_pools_, selected_texture_pool_, draw_.texture_pool);
    auto* const spool = p.sampled_images ? select(sampler_pools_, selected_sampler_pool_, draw_.sampler_pool) : nullptr;
    for (const Program::TextureUse& binding : p.texture_uses) {
        const auto& tb = *binding.binding;
        const TextureHandles handles = texture_handles(binding.handle, binding.elements, binding.storage);
        if (cacheable && handles.bound && handles.count) {
            // The available bound range is clipped to 32 texture slots or 8 image slots.
            auto& slots = binding.storage ? cached_image_slots_ : cached_texture_slots_;
            slots[binding.handle.stage] |= uint32_t((uint64_t{1} << handles.count) - 1) << binding.handle.first;
        }
        if (stats_on_) {
            ++stats_[kTextureHandleRangesUsed];
            if (handles.uniform) stats_[kUniformTextureHandlesRead] += handles.count;
        }
        for (uint32_t e = 0; e < binding.elements; ++e) {
            TexUse u;
            u.set = tb.set, u.binding = tb.binding, u.element = e;
            u.sampler_type = tb.sampler_type, u.storage = binding.storage, u.flags = tb.flags;
            u.vertex = binding.vertex, u.buffer = binding.buffer;
            u.descriptor = binding.descriptor;
            const uint64_t h = handles.read(e);
            const uint32_t ti = uint32_t(h & 0xFFFFF);
            if (pool && ti < pool->size()) {
                PoolEntry& entry = (*pool)[ti];
                u.id = entry.texture;
                u.view = entry.view;
                u.entry = &entry;
            }
            if (!binding.storage && !binding.buffer && spool) {
                const uint32_t si = uint32_t(h >> 20 & 0xFFF);
                if (si < spool->size()) u.sampler = &(*spool)[si];
            }
            uses.push_back(u);
        }
    }
    // Save only a recurring binding. One-off bindings do not pay for the snapshot.
    if (same) cached_texture_bindings_ = uses;
}

bool Replayer::is_target(TextureId id) const {
    if (!id) return false;
    if (id == targets_.depth) return true;
    return std::find(targets_.colors.begin(), targets_.colors.end(), id) != targets_.colors.end();
}

namespace {
int32_t attachment_location(const SetRenderTargets& targets, TextureId id) {
    if (!id) return kNotTarget;
    const auto end = targets.colors.end();
    const auto colour = std::find(targets.colors.begin(), end, id);
    if (colour == end) return targets.depth == id ? kDepthOnlyTarget : kNotTarget;
    if (targets.depth == id || std::find(colour + 1, end, id) != end) return kAliasedTarget;
    return int32_t(colour - targets.colors.begin());
}
}  // namespace

int32_t Replayer::target_location(const TexUse& use) {
    if (!use.entry) return attachment_location(targets_, use.id);
    PoolEntry& entry = *use.entry;
    if (entry.target_epoch == targets_epoch_) {
        if (stats_on_) {
            ++stats_[kTargetChecksReused];
            if (entry.target_location != kNotTarget) ++stats_[kTargetLocationsReused];
        }
    } else {
        if (stats_on_) ++stats_[kTargetChecks];
        entry.target_location = attachment_location(targets_, use.id);
        entry.target_epoch = targets_epoch_;
    }
    return entry.target_location;
}

bool Replayer::in_pass(TextureId id) const {
    return id && (is_target(id) ||
                  (pass_left_ && (id == pass_targets_.depth || std::ranges::find(pass_targets_.colors, id) != pass_targets_.colors.end())));
}

// A binding's texture: found once a pool entry, not once a draw.
Texture* Replayer::find_texture(const TexUse& u) {
    const auto look = [&]() -> Texture* {
        const auto it = textures().find(u.id);
        return it == textures().end() ? nullptr : &it->second;
    };
    if (!u.entry) return look();
    if (u.entry->found_at != textures_epoch_) u.entry->found = look(), u.entry->found_at = textures_epoch_;
    return u.entry->found;
}

// A draw sampling one of its own targets (the console reads the target's contents as they were before the draw):
// a copy of the target made now, kept per target for the next such draw. Outside a pass.
Texture* Replayer::feedback_copy(TextureId id, Texture& source) {
    static int failed = 0;
    GpuImage& src = source.gpu;
    Texture& copy = feedback_copies_[id];
    GpuImage& dst = copy.gpu;
    bool made = false;
    if (!dst || dst.format != src.format || dst.width != src.width || dst.height != src.height ||
        dst.depth != src.depth || dst.layers != src.layers || dst.levels != src.levels || dst.samples != src.samples) {
        retire(dst);
        const TextureDesc& d = source.desc;
        // (The image's own size, not the game's: FSR 3's upscaled scene stands in for a smaller one.)
        dst = make_image(src.format, src.aspect, d.dim, src.width, src.height, d.depth, src.levels, uint32_t(src.samples),
                         false, src.open);
        if (!dst || dst.levels != src.levels || dst.layers != src.layers || dst.depth != src.depth) {
            note(failed, 5, "texture %llx: no copy for a draw that samples it as a target: a stand-in instead",
                 static_cast<unsigned long long>(id));
            retire(dst);
            return nullptr;
        }
        made = true;
    }
    copy.desc = source.desc, copy.format = source.format, copy.drawn = true, copy.used = recorded_;
    // Only the levels written since the last copy: a blur goes down and up a chain of levels, each read from the
    // others' picture, and copied all of them at every step.
    const uint32_t changed = made || copy.copied_from != src.serial ? ~0u : src.changed_levels;
    copy.copied_from = src.serial, src.changed_levels = 0;
    if (changed) {
        copy_levels(src, dst, changed);
        ++stats_[kCopies];
    }
    return &copy;
}

// The caller has checked that this is a unique colour attachment.
Texture* Replayer::turn_over(const TexUse& u, Texture& source) {
    const TextureId id = u.id;
    if (source.desc.window || (u.view.nvn_format && u.view.nvn_format != source.desc.nvn_format)) return nullptr;
    GpuImage& now = source.gpu;
    if (now.levels != 1 || now.layers != 1 || now.type != VK_IMAGE_TYPE_2D || now.samples != VK_SAMPLE_COUNT_1_BIT ||
        now.held.aspects || now.aspect != VK_IMAGE_ASPECT_COLOR_BIT)
        return nullptr;
    Texture& other = feedback_copies_[id];
    const auto alike = [&] {
        const GpuImage& b = other.gpu;
        return b && b.format == now.format && b.type == now.type && b.width == now.width && b.height == now.height && b.levels == 1 &&
               b.layers == 1 && b.samples == now.samples && b.usage == now.usage && b.flags == now.flags && b.open == now.open;
    };
    if (!alike()) {
        retire(other.gpu);
        other.gpu = make_image(now.format, now.aspect, source.desc.dim, now.width, now.height, source.desc.depth, 1, 1, true, now.open);
        if (!alike()) return nullptr;  // (feedback_copy() makes of it what it can)
    }
    other.desc = source.desc, other.format = source.format, other.drawn = true, other.used = recorded_;
    std::swap(now, other.gpu);
    now.changed_levels = other.gpu.changed_levels = ~0u;
    other.copied_from = 0;
    owed_ = id, owed_shown_ = false;
    return &other;
}

void Replayer::settle() {
    const TextureId id = std::exchange(owed_, 0);
    if (!id) return;
    const auto t = textures().find(id);
    const auto copy = feedback_copies_.find(id);
    GpuImage* const from = owed_shown_ ? &shown_[lent_from_] : copy == feedback_copies_.end() ? nullptr : &copy->second.gpu;
    if (t == textures().end() || !from || !t->second.gpu || !*from) return;
    copy_levels(*from, t->second.gpu, 1);
    if (!owed_shown_) queue_barrier(*from, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);  // (the picture shown stays as the display has it)
    queue_barrier(t->second.gpu, VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL);
    flush_barriers();
    ++stats_[kCopies];
}

std::optional<TextureView> Replayer::other_levels(const TexUse& u, const Program& p, const Texture& source, uint32_t slot) {
    if (u.vertex || !u.sampler || !p.shared || !p.shared->samples_only) return std::nullopt;
    const GpuImage& img = source.gpu;
    if (img.levels < 2 || img.layers != 1 || img.type != VK_IMAGE_TYPE_2D || img.samples != VK_SAMPLE_COUNT_1_BIT || img.held.aspects ||
        img.aspect != VK_IMAGE_ASPECT_COLOR_BIT || img.vertex_read || (u.view.nvn_format && u.view.nvn_format != source.desc.nvn_format))
        return std::nullopt;
    if (stats_on_) ++stats_[kFeedbackSlotScansSkipped];
    const uint32_t drawn = targets_.views[slot].level;
    // One level, whatever the shader asks for.
    const int8_t lod = u.sampler->feedback_lod;
    if (lod < 0) return std::nullopt;
    if (stats_on_) ++stats_[kFixedFeedbackLodsUsed];
    const uint32_t there = u.view.levels ? std::min(u.view.levels, img.levels - std::min(u.view.base_level, img.levels)) : img.levels - std::min(u.view.base_level, img.levels);
    if (uint32_t(lod) >= there || drawn >= img.levels) return std::nullopt;
    const uint32_t read = u.view.base_level + uint32_t(lod);
    if (read == drawn) return std::nullopt;
    TextureView v = u.view;
    if (read < drawn && v.base_level < drawn) v.levels = std::min(there, drawn - v.base_level);
    else if (read > drawn && v.base_level <= drawn) v.base_level = read, v.levels = 1;  // (a level beyond the last is the last)
    return v;
}

namespace {
// Whether a stencil face changes the stencil: an operation other than KEEP, into bits that are written.
bool writes_stencil(const StencilFace& face, uint32_t write_mask) {
    const auto keeps = [](uint32_t op) { return stencil_op(op) == VK_STENCIL_OP_KEEP; };
    return (write_mask & 0xFF) && !(keeps(face.fail) && keeps(face.pass) && keeps(face.depth_fail));
}
}  // namespace

static bool writes_depth_stencil(const SetDepthStencil& ds, const SetStencilValues& stencil) {
    return (ds.depth_test && ds.depth_write) ||
           (ds.stencil_test && (writes_stencil(ds.front, stencil.front.write_mask) || writes_stencil(ds.back, stencil.back.write_mask)));
}

bool Replayer::writes_depth_stencil() const { return draw_.depth_stencil_plan.writes; }

const nx::gpu::ShaderInfo* Replayer::fragment_stage(ProgramId id) const {
    const auto it = programs_.find(id);
    return it == programs_.end() ? nullptr : it->second.stage(Stage::fragment);
}

uint32_t Replayer::used_by_draw(const Program& program) {
    if (stats_on_) ++stats_[kTileProgramLookupsSkipped];
    const auto* fs = gpu_.independent_blend ? program.stage(Stage::fragment) : nullptr;
    return attachment_writes(draw_.masks.masks, fs ? fs->fragment_output_map : 0, pass_format_slots_, gpu_.independent_blend) |
           (writes_depth_stencil() ? kDepthWritten : 0) |
           (draw_.depth_stencil.depth_test || draw_.depth_stencil.stencil_test ? kDepthTested : 0);
}

// What of `all` the pass about to begin uses: the submitted commands gone through from the one being replayed to the first
// draw or clear into other targets. (Lights and particles are tested against a depth that nothing in their pass writes, the
// sky is drawn into one of the scene's four targets; a GPU that draws in tiles stored the others again each time.) Unknown,
// as at the submission's end: all. What turns out used after all ends the pass before that draw or clear (draw(),
// clear_color(), clear_depth_stencil()): a pass more, no more.
uint32_t Replayer::used_ahead(uint32_t all) {
    if (!ahead_.work) return all;
    SetDepthStencil ds = draw_.depth_stencil;
    SetStencilValues stencil = draw_.stencil;
    uint32_t masks = draw_.masks.masks;
    ProgramId program = draw_.program;
    std::optional<ProgramId> inspected_program;
    uint32_t outputs = 0;
    std::optional<uint32_t> color_writes;
    const uint32_t colors = all & 0xFF;
    uint32_t depth = (writes_depth_stencil() ? kDepthWritten : 0) | (ds.depth_test || ds.stencil_test ? kDepthTested : 0);
    const auto update_depth = [&] {
        depth = (detail::writes_depth_stencil(ds, stencil) ? kDepthWritten : 0) | (ds.depth_test || ds.stencil_test ? kDepthTested : 0);
    };
    bool away = false;  // other targets are set
    bool between = false;  // the first one alone: what is drawn so reads another in place, and the pass goes on
    bool over = false;
    uint32_t used = 0;
    const auto use = [&](uint32_t what) {
        if (between) return;
        if (away) over = true;
        else used |= what;
    };
    const auto drawn = [&] {
        if (between || away || !(colors & ~used)) {
            if (stats_on_) ++stats_[kTileColorPlansSkipped];
            use(depth);
            return;
        }
        if (!color_writes) {
            if (gpu_.independent_blend && inspected_program != program) {
                const auto* fs = fragment_stage(program);
                outputs = fs ? fs->fragment_output_map : 0;
                inspected_program = program;
            }
            color_writes = attachment_writes(masks, outputs, pass_format_slots_, gpu_.independent_blend);
        } else if (stats_on_) {
            ++stats_[kTileColorPlansReused];
        }
        use(*color_writes | depth);
    };
    const auto look = [&](const Command& c) {
        std::visit(Overloaded{
                       [&](const SetDepthStencil& s) {
                           if (ds == s) return;
                           ds = s;
                           update_depth();
                       },
                       [&](const SetStencilValues& s) {
                           if (stencil_write_faces(stencil) == stencil_write_faces(s)) return;
                           stencil = s;
                           update_depth();
                       },
                       [&](const SetChannelMasks& s) {
                           if (s.masks == masks) return;
                           masks = s.masks;
                           color_writes.reset();
                       },
                       [&](const BindProgram& b) {
                           if (b.program == program) return;
                           program = b.program;
                           if (gpu_.independent_blend) color_writes.reset();
                       },
                       [&](const Boxed<SetRenderTargets>& t) {
                           away = *t != targets_;
                           between = away && pass_local_ != kNoSlot && t->colors.size() == 1 && !t->depth && t->colors[0] == targets_.colors[0];
                       },
                       [&](const Draw&) { drawn(); },
                       [&](const DrawIndexed&) { drawn(); },
                       [&](const DrawIndirect&) { drawn(); },
                       [&](const Boxed<DrawIndexedIndirect>&) { drawn(); },
                       [&](const ClearDepthStencil&) { use(kDepthWritten | kDepthTested); },
                       [&](const ClearColor& cc) { use(cc.index < 8 ? 1u << cc.index : 0); },
                       [&](const Boxed<CopyTexture>&) { over = true; },
                       [&](const Boxed<ClearTexture>&) { over = true; },
                       [&](const auto&) {},
                   },
                   c);
    };
    const auto& stretches = ahead_.work->stretches;
    for (size_t s = ahead_.stretch; s < stretches.size(); ++s)
        for (size_t k = s == ahead_.stretch ? ahead_.command : 0; k < stretches[s].size(); ++k) {
            look(stretches[s][k]);
            if (over || (all & ~used) == 0) return used;
        }
    return all;
}

bool Replayer::PositionSource::read(uint32_t n, std::array<float, kMost>& to) const {
    const int64_t vertex = !indices          ? int64_t(first) + n
                           : index_size == 2 ? int64_t(base_vertex) + ld<uint16_t>(indices + size_t{2} * n)
                                             : int64_t(base_vertex) + ld<uint32_t>(indices + size_t{4} * n);
    if (vertex < 0 || vertex > UINT32_MAX) return false;
    for (uint32_t k = 0; k < count; ++k) {
        const Input& in = inputs[k];
        const uint64_t from = uint64_t(vertex) * in.stride;
        if (!in.memory) to[k] = in.value;
        else if (from + 4 <= in.size) to[k] = ld<float>(in.memory + from);
        else if (!indices && from >= in.size) to[k] = 0;  // (draw() gives such a stream zeros behind its end)
        else return false;
    }
    return true;
}

// What the program's position code (cover.hpp) works on for this draw. False: not to be told without the GPU.
bool Replayer::position_reader(Program& p, const DrawKeyResult& state, uint32_t first, const uint8_t* indices, uint32_t index_size,
                               int32_t base_vertex, PositionSource& r, const PositionCode* other) {
    const PipelineKey& key = state.made.key;
    const ShaderStage* const stage = p.stage_binding(Stage::vertex);
    if (!stage) return false;
    const nx::gpu::ShaderInfo* const vs = stage->info;
    if (!other && !p.position) p.position = std::make_shared<PositionCode>(vs->code().words);
    const PositionCode& code = other ? *other : *p.position;
    if (!code.known() || code.uniforms().size() > r.uniforms.size() || code.inputs().size() > r.inputs.size()) return false;
    for (size_t k = 0; k < code.uniforms().size(); ++k) {
        const PositionCode::Uniform& u = code.uniforms()[k];
        const auto b = std::ranges::find_if(vs->uniform_buffers, [&](const auto& x) { return x.set == u.set && x.binding == u.binding; });
        if (b == vs->uniform_buffers.end()) return false;
        const uint8_t* memory = nullptr;
        uint64_t size = 0;
        if (b->slot == 1 && stage->code) memory = stage->code + vs->constant_offset, size = vs->constant_size;
        else if (b->slot >= 3 && b->slot < 21) memory = draw_.uniforms[size_t(Stage::vertex)][b->slot - 3].memory, size = draw_.uniforms[size_t(Stage::vertex)][b->slot - 3].size;
        if (!memory || uint64_t(u.offset) + 4 > size) return false;
        if (recorder_) [[unlikely]] reads_guest(memory + u.offset, 4);
        r.uniforms[k] = ld<float>(memory + u.offset);
    }
    r.count = uint32_t(code.inputs().size());
    for (uint32_t k = 0; k < r.count; ++k) {
        const PositionCode::Input& in = code.inputs()[k];
        const PipelineKey::Attrib& a = key.attribs[in.location];
        const uint32_t components = a.format == VK_FORMAT_R32G32_SFLOAT ? 2 : a.format == VK_FORMAT_R32G32B32_SFLOAT ? 3
                                    : a.format == VK_FORMAT_R32G32B32A32_SFLOAT ? 4 : 0;
        if (!components || a.binding >= 16 || (key.binding_rates >> a.binding & 1) || a.binding >= draw_.streams.size()) return false;
        PositionSource::Input& to = r.inputs[k];
        if (in.component >= components) {
            to = {nullptr, 0, 0, in.component == 3 ? 1.0f : 0.0f};
            continue;
        }
        const DrawState::Buffer& b = draw_.vertex_buffers[a.binding];
        const uint64_t offset = a.offset + size_t{4} * in.component;
        if (!b.memory) return false;
        if (offset >= b.size) {
            if (indices) return false;
            to = {};  // a direct draw uses zeros past the end of a stream
            continue;
        }
        to = {b.memory + offset, draw_.streams[a.binding].stride, b.size - offset, 0};
    }
    r.first = first, r.indices = indices, r.index_size = index_size, r.base_vertex = base_vertex;
    return true;
}

void Replayer::drop_hidden_loads(Program& p, const DrawKeyResult& state, uint32_t count, uint32_t first, const uint8_t* indices,
                                 uint32_t index_size, int32_t base_vertex) {
    constexpr uint32_t kMost = 18;  // (two triangles; the lighting's quad is given 18 vertices, of which it has six)
    if (pass_begun_ || count < 3 || count > kMost || pass_samples_ != VK_SAMPLE_COUNT_1_BIT || pass_volume_) return;
    const DynamicValues& v = state.values;
    const PipelineKey& key = state.made.key;
    if (v.topology != VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST || v.discard || v.depth_test || v.stencil_test || key.alpha_to_coverage ||
        key.logic_op_enable || key.polygon_mode != uint32_t(VK_POLYGON_MODE_FILL) || state.cache_key.late_tests || p.shared->discards)
        return;
    if (v.scissor.offset.x || v.scissor.offset.y || v.scissor.extent.width < pass_area_.extent.width ||
        v.scissor.extent.height < pass_area_.extent.height)
        return;
    const nx::gpu::ShaderInfo *vs = p.stage(Stage::vertex), *fs = p.stage(Stage::fragment);
    if (!vs || !fs || p.stages.size() != 2 || vs->clip_distances) return;
    uint32_t hidden = 0;
    const uint32_t occupied_colors = pass_format_slots_ & 0xFF;
    if (stats_on_) stats_[kHiddenLoadSlotsSkipped] += pass_used_ - std::popcount(occupied_colors);
    for (uint32_t remaining = occupied_colors; remaining; remaining &= remaining - 1) {
        const auto k = static_cast<uint32_t>(std::countr_zero(remaining));
        if (pass_color_[k].loadOp != VK_ATTACHMENT_LOAD_OP_LOAD || key.blend[k].enable) continue;
        const uint32_t channels = channels_of(pass_formats_[k]);
        if ((key.blend[k].mask & fs->fragment_output_map >> (4 * k) & channels) == channels) hidden |= 1u << k;
    }
    if (!hidden) return;

    std::array<std::array<float, 4>, kMost> at;
    PositionSource from;
    if (!position_reader(p, state, first, indices, index_size, base_vertex, from)) return;
    std::array<float, PositionSource::kMost> inputs{};
    for (uint32_t n = 0; n < count; ++n) {
        if (!from.read(n, inputs)) return;
        at[n] = p.position->run(inputs, from.uniforms);
    }
    if (!covers({at.data(), count - count % 3}, v.viewport, pass_area_.extent.width, pass_area_.extent.height,
                state.cache_key.minus_w, v.cull, VkFrontFace(v.front_face)))
        return;
    if (stats_on_) stats_[kHiddenLoadSlotsSkipped] += pass_used_ - std::popcount(hidden);
    for (uint32_t remaining = hidden; remaining; remaining &= remaining - 1) {
        const auto k = static_cast<uint32_t>(std::countr_zero(remaining));
        pass_color_[k].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        if (owed_ && k < targets_.colors.size() && targets_.colors[k] == owed_ && pass_extents_[k].width == pass_area_.extent.width &&
            pass_extents_[k].height == pass_area_.extent.height)
            owed_ = 0;
    }
}

// Whether the draw that is being replayed may be the last of the frame, which only puts a picture on the window texture: by
// what is quick to tell.
bool Replayer::may_put_off(std::span<const TexUse> uses) const {
    if (!inbox().one_step.load(std::memory_order_relaxed) || !putting_off_ || recorder_ || copy_presents_ || trace_on_ || !dumps_.empty() || !input_dumps_.empty() || !ahead_.work || uses.size() != 1) return false;
    const auto& stretches = ahead_.work->stretches;
    if (ahead_.stretch + 1 != stretches.size() || ahead_.command + 1 != stretches[ahead_.stretch].size()) return false;
    const Command& c = stretches[ahead_.stretch][ahead_.command];
    if (!std::holds_alternative<Draw>(c) && !std::holds_alternative<DrawIndexed>(c)) return false;
    if (targets_.colors.size() != 1 || !targets_.colors[0] || targets_.depth || targets_.views[0].level || targets_.views[0].layer) return false;
    const TexUse& u = uses[0];
    if (!u.id || u.id == targets_.colors[0] || u.storage || u.buffer || u.vertex || !u.sampler) return false;
    const auto window = textures().find(targets_.colors[0]);
    return window != textures().end() && window->second.desc.window && window->second.gpu && shows_directly(window->second, u.id);
}

// The draw is known to cover its target (drop_hidden_loads). True: it is left to the display.
bool Replayer::put_off(Program& p, const DrawKeyResult& state, const TexUse& u, uint32_t count, uint32_t first, const uint8_t* indices,
                       uint32_t index_size, int32_t base_vertex) {
    const nx::gpu::ShaderInfo *vs = p.stage(Stage::vertex), *fs = p.stage(Stage::fragment);
    if (!vs || !fs) return false;
    if (!p.copy) {
        p.copy = std::make_shared<Program::Copy>();
        if (const auto copy = plain_copy(fs->code().words)) {
            p.copy->set = copy->set, p.copy->binding = copy->binding;
            auto at = std::make_unique<PositionCode>(vs->code().words, copy->location);
            if (at->known()) p.copy->at = std::move(at);
        }
    }
    if (!p.copy->at || draw_.alpha_test) return false;
    // A picture of one level, all of it, its colours as they are, between its texels where it is enlarged.
    const auto it = textures().find(u.id);
    if (it == textures().end()) return false;
    const Texture& t = it->second;
    const GpuImage& img = t.gpu;
    if (!img || t.dirty || !t.drawn || t.desc.window || img.levels != 1 || img.layers != 1 || img.type != VK_IMAGE_TYPE_2D ||
        img.samples != VK_SAMPLE_COUNT_1_BIT || img.aspect != VK_IMAGE_ASPECT_COLOR_BIT || img.held.aspects || !img.view ||
        !(img.usage & VK_IMAGE_USAGE_SAMPLED_BIT) || u.view.base_level || u.view.base_layer ||
        (u.view.nvn_format && u.view.nvn_format != t.desc.nvn_format) || numeric_of(img.format) != Numeric::float_ || t.format.decode)
        return false;
    // (One that is copied back to the game's memory as the frame is handed over, copy_back_targets(), has to be there.)
    if (t.desc.cpu_visible && uint64_t{t.desc.width} * t.desc.height * t.format.bytes <= kCpuVisibleMaxBytes) return false;
    for (uint32_t k = 0; k < 3; ++k)
        if (u.view.swizzle[k] != 2 + k) return false;  // (2: red)
    const SamplerDesc& s = u.sampler->desc;
    const auto to_edge = [](uint32_t wrap) { return wrap == 0 || wrap == 7; };
    if (!to_edge(s.wrap_s) || !to_edge(s.wrap_t) || s.compare_mode || s.reduction || s.mag_filter != 1 || !(s.min_filter & 1)) return false;
    const VkFormat written = pass_formats_[0];
    const bool srgb = written == VK_FORMAT_R8G8B8A8_SRGB || written == VK_FORMAT_B8G8R8A8_SRGB;
    if (!srgb && written != VK_FORMAT_R8G8B8A8_UNORM && written != VK_FORMAT_B8G8R8A8_UNORM) return false;
    // Every vertex at its own place of the picture, all as far away.
    const VkViewport& v = state.values.viewport;
    const float width = float(pass_area_.extent.width), height = float(pass_area_.extent.height);
    if (v.x != 0 || v.width != width || v.y != (v.height < 0 ? height : 0.0f) || std::abs(v.height) != height) return false;
    PositionSource from;
    if (!position_reader(p, state, first, indices, index_size, base_vertex, from, p.copy->at.get())) return false;
    std::array<float, PositionSource::kMost> inputs{};
    float w = 0;
    for (uint32_t n = 0; n < count; ++n) {
        if (!from.read(n, inputs)) return false;
        const std::array<float, 4> at = p.copy->at->run(inputs, from.uniforms);
        const std::array<float, 2> place = p.copy->at->beside();
        if (!n) w = at[3];
        if (!(w > 0) || at[3] != w) return false;
        const float x = 0.5f + at[0] / w / 2, y = 0.5f + (v.height < 0 ? -at[1] : at[1]) / w / 2;
        if (!(std::abs(place[0] - x) <= 1e-6f) || !(std::abs(place[1] - y) <= 1e-6f)) return false;
    }
    put_off_ = PutOff{ahead_.work->stretches[ahead_.stretch][ahead_.command], targets_.colors[0], u.id, srgb};
    end_pass();  // (opened, not begun)
    return true;
}

void Replayer::draw_put_off() {
    const Command c = std::exchange(put_off_, std::nullopt)->draw;
    putting_off_ = false;
    state(c);  // (nothing has been set since)
    putting_off_ = true;
}

// Textures made, uploaded and in the layout the draw reads them in: outside a pass, so this may end the begun one.
void Replayer::prepare_textures(const Program& program, std::vector<TexUse>& uses, bool compute) {
    if (owed_) [[unlikely]] settle();
    split_targets_ = 0;
    struct CopiedTarget { TextureId id; Texture* copy; };
    CopiedTarget copied[9];  // a target's copy is valid until this draw writes to it
    uint32_t ncopied = 0;
    bool depth_in_place = false;
    // An image made open for one use of it is another image: the views the draw's earlier uses have are of the old one.
    const auto fit = [&](Texture& t, const TexUse& u, bool entries) {
        if (!t.gpu) return;
        const uint64_t before = t.gpu.serial;
        if (t.gpu.open || (u.entry && u.entry->image_views[u.storage].image == before)) {
            if (stats_on_) ++stats_[kViewFitsSkipped];
            return;
        }
        fit_view(t, u);
        if (t.gpu.serial == before) return;
        for (TexUse& earlier : uses) {
            if (&earlier == &u) break;
            if (earlier.id != u.id || earlier.buffer || !earlier.view_handle) continue;
            TexUse again = earlier;
            if (!entries) again.entry = nullptr;
            earlier.view_handle = sample_view(t, again);
        }
    };
    for (TexUse& u : uses) {
        if (!u.id || u.buffer) continue;
        // A dispatch runs outside graphics rendering. Its graphics target bindings are idle.
        const int32_t attachment = compute ? kNotTarget : target_location(u);
        if (attachment != kNotTarget && u.storage) {
            static int feedback = 0;
            note(feedback, 5, "a draw binds one of its own render targets as a storage image: a stand-in instead");
            u.id = 0;
            continue;
        }
        // The depth it is tested against and doesn't write (soft particles, water): read in place.
        if (attachment == kDepthOnlyTarget && !writes_depth_stencil()) {
            if (!pass_open_ || pass_left_ || !pass_depth_read_) end_pass();
            Texture* t = use_target(u.id);
            if (t && t->gpu && (t->gpu.usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
                if (t->gpu.layout != VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL) queue_barrier(t->gpu, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL);
                pass_depth_read_ = depth_in_place = true;
                u.view_handle = sample_view(*t, u);
                if (u.view_handle) t->note_gpu_read(presents_seen_ + 1);
                u.layout = VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL;
                continue;
            }
        }
        if (attachment != kNotTarget) {
            end_pass();
            if (stats_on_) ++stats_[kFeedbackProgramLookupsSkipped];
            if (stats_on_ && u.entry && u.entry->found_at == textures_epoch_) ++stats_[kFeedbackPoolSourcesReused];
            Texture* const source = use(u.id, find_texture(u));
            if (!source || !source->gpu) {
                u.id = 0;
                continue;
            }
            if (const auto mip = attachment >= 0 ? other_levels(u, program, *source, uint32_t(attachment)) : std::nullopt) {
                if (stats_on_) ++stats_[kFeedbackMipLookupsSkipped];
                if (const VkImageView handle = sample_view(*source, *mip, u.sampler_type, false)) {
                    source->note_gpu_read(presents_seen_ + 1);
                    if (stats_on_) ++stats_[kFeedbackSlotScansSkipped];
                    split_targets_ |= 1u << uint32_t(attachment);
                    u.view_handle = handle;
                    u.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                    continue;
                }
            }
            Texture* c = nullptr;
            const auto existing = std::ranges::find(copied, copied + ncopied, u.id, &CopiedTarget::id);
            if (existing != copied + ncopied) {
                c = existing->copy;
                if (stats_on_) ++stats_[kSameDrawFeedbackCopiesReused];
            } else {
                if (attachment >= 0 && ncopied < std::size(copied) && !owed_) c = turn_over(u, *source);
                if (!c) c = feedback_copy(u.id, *source);
                if (c && ncopied < std::size(copied)) copied[ncopied++] = {u.id, c};
            }
            if (!c || !c->gpu) {
                u.id = 0;
                continue;
            }
            TexUse of_copy = u;
            of_copy.entry = nullptr;  // (the target's)
            if (!c->gpu.open) {
                u.entry = nullptr;
                fit(*c, u, false);
            }
            const auto readable = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            if (c->gpu.layout != readable || (u.vertex && !c->gpu.vertex_reads))
                queue_barrier(c->gpu, readable, u.vertex);
            u.view_handle = sample_view(*c, of_copy);
            if (u.view_handle) source->note_gpu_read(presents_seen_ + 1);
            u.layout = readable;
            continue;
        }
        const VkImageLayout want = u.storage ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        Texture* t = find_texture(u);
        const bool made = t && t->gpu;
        if (made) {
            t->used = recorded_;
            t->gpu.early = 0;
            // A fitted sampled view of this image can go straight into the descriptor. The read still
            // counts for recovery, and a vertex read must have the matching visibility barrier.
            if (!u.storage && u.entry && !t->dirty && t->gpu.layout == want && (!u.vertex || t->gpu.vertex_reads)) {
                const auto& view = u.entry->image_views[0];
                if (view.made && view.matches(t->gpu.serial, u.sampler_type)) {
                    u.view_handle = view.made;
                    u.layout = want;
                    t->note_gpu_read(presents_seen_ + 1);
                    if (stats_on_) ++stats_[kReadySampledViews], ++stats_[kViewFitsSkipped];
                    continue;
                }
            }
            fit(*t, u, true);
        }
        const bool readable = t && t->gpu && !t->dirty && t->gpu.layout == want &&
                              (u.storage || !u.vertex || t->gpu.vertex_reads);
        if (!readable) {
            if (made && pass_begun_ && !t->dirty && !u.storage &&
                (t->gpu.layout == VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL || t->gpu.layout == VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ_KHR))
                learn_read_hint(u.id, *t);
            outside_pass();
            if (stats_on_) ++stats_[kTextureLookupsReused];
            t = use(u.id, t);
            if (t && !made) fit(*t, u, true);
            if (t) queue_barrier(t->gpu, want, u.vertex);
        }
        if (!t) {
            u.id = 0;
            continue;
        }
        u.view_handle = sample_view(*t, u);
        if (u.view_handle) {
            if (u.storage && (u.flags & nx::gpu::kImageStore)) {
                const uint32_t level = std::min(u.view.base_level, t->gpu.levels - 1);
                const auto [layer, layers] = texture_view_layers(t->gpu, u.view, u.sampler_type);
                note_target_write(*t, level, layer, layers);
                if (!level && !layer) mark_written(u.id, *t);
                stores_pending_ = true;
            } else {
                t->note_gpu_read(presents_seen_ + 1);
            }
        }
        u.layout = want;
    }
    // (A pass ended for another texture, after the depth was found to be read in place, forgot that.)
    if (depth_in_place) pass_depth_read_ = true;
}

Slice Replayer::uniform_slice(const Program& p, const ShaderStage& st, uint32_t slot, uint32_t reach) {
    const nx::gpu::ShaderInfo& info = *st.info;
    const size_t s = std::min<size_t>(size_t(info.stage), 5);
    const auto prefix = [reach](uint32_t full) { return (std::clamp(reach, 16u, full) + 15) & ~15u; };
    switch (slot) {
        case 0: {  // the driver's bank: where the storage buffers' addresses would be
            const uint32_t base = p.compute ? 0x310 : 0x110 + 0x100 * uint32_t(info.stage);
            auto& cached = cur_->storage_uniforms[s];
            std::array<uint8_t, 0x800> bank;
            const uint32_t size = prefix(uint32_t(bank.size()));
            if (cached.slice.buffer && cached.base == base && cached.slice.size >= size) return cached.slice;
            std::fill_n(bank.data(), size, uint8_t{0});
            for (uint32_t n = 0; n < 16; ++n) {
                const uint32_t at = base + 0x10 * n;
                if (at + 12 > size) break;
                const auto addr = uint64_t(reinterpret_cast<uintptr_t>(draw_.storage[s][n].memory));
                const auto bytes = uint32_t(draw_.storage[s][n].size);
                std::memcpy(bank.data() + at, &addr, 8);
                std::memcpy(bank.data() + at + 8, &bytes, 4);
            }
            const Slice b = card_copy(bank.data(), size, gpu_.properties.limits.minUniformBufferOffsetAlignment);
            if (stats_on_) stats_[kGeneratedUniformBytesSkipped] += bank.size() - size;
            cached = {base, b};
            return b;
        }
        case 1: {  // the program's constant data
            if (!st.code || !info.constant_size) return zeros();
            const uint8_t* const memory = st.code + info.constant_offset;
            auto& cached = cur_->shader_constants[s];
            if (!recorder_ && cached.epoch == copies_epoch_ && cached.memory == memory && cached.slice.size == info.constant_size) {
                if (stats_on_) ++stats_[kShaderConstantCopiesReused];
                return cached.slice;
            }
            const Slice slice = copy_guest(memory, info.constant_size, true);
            cached = {memory, copies_epoch_, slice};
            return slice;
        }
        case 2: {  // the bound texture handles
            Slice& cached = cur_->texture_uniforms[s];
            std::array<uint8_t, 0x200> bank;
            const uint32_t size = prefix(uint32_t(bank.size()));
            if (cached.buffer && cached.size >= size) return cached;
            std::fill_n(bank.data(), size, uint8_t{0});
            constexpr uint32_t offset = 8 * sizeof(uint32_t);
            const auto& handles = draw_.textures[s];
            if (size > offset) std::memcpy(bank.data() + offset, handles.data(), std::min<size_t>(size - offset, sizeof handles));
            cached = card_copy(bank.data(), size, gpu_.properties.limits.minUniformBufferOffsetAlignment);
            if (stats_on_) stats_[kGeneratedUniformBytesSkipped] += bank.size() - size;
            return cached;
        }
        default: {
            if (slot - 3 >= 18) return zeros();
            auto& u = draw_.uniforms[s][slot - 3];
            if (!u.memory || !u.size) return zeros();
            // (What the shader reads of it: the game binds one of 64 KiB, writes a few words into it a score of times a
            // frame, and every copy was of the whole.)
            const uint64_t want = std::min<uint64_t>({u.size, gpu_.properties.limits.maxUniformBufferRange, std::max(reach, 16u)});
            if (u.epoch == copies_epoch_ && u.copy.size >= want) return u.copy;
            u.copy = copy_guest(u.memory, want);
            u.epoch = copies_epoch_;
            return u.copy;
        }
    }
}

Program::StorageLocation Program::StorageLocation::decode(Stage stage, bool compute, const nx::gpu::StorageBuffer& sb) {
    const auto s = uint8_t(std::min<size_t>(size_t(stage), 5));
    const bool writes = (sb.flags & 1) != 0;
    if (sb.address_bank == 0) {
        const uint32_t base = compute ? 0x310 : 0x110 + 0x100 * uint32_t(stage);
        if (sb.address_offset >= base && (sb.address_offset - base) / 0x10 < 16)
            return {0, s, uint8_t((sb.address_offset - base) / 0x10), bound, writes};
        // A compute program can read the bound uniform block itself as storage.
        if (compute && sb.address_offset >= 0x210 && sb.address_offset < 0x310)
            return {0, s, uint8_t((sb.address_offset - 0x210) / 0x10), uniform, writes};
    } else if (sb.address_bank >= 3 && sb.address_bank - 3 < 18) {
        return {sb.address_offset, s, uint8_t(sb.address_bank - 3), indirect, writes};
    }
    return {};
}

Slice Replayer::storage_slice(Program::StorageLocation location) {
    using Location = Program::StorageLocation;
    if (stats_on_) ++stats_[kStorageLocationsUsed];
    const uint64_t limit = gpu_.properties.limits.maxStorageBufferRange;
    DrawState::Buffer source;
    DrawState::CachedBuffer* cache = nullptr;
    switch (location.kind) {
        case Location::missing: return zeros();
        case Location::bound:
            cache = &draw_.storage[location.stage][location.slot];
            source = *cache;
            break;
        case Location::uniform:
            source = draw_.uniforms[location.stage][location.slot];
            break;
        case Location::indirect: {
            const auto& u = draw_.uniforms[location.stage][location.slot];
            if (!u.memory || uint64_t(location.offset) + 12 > u.size) return zeros();
            const uint8_t* const address = u.memory + location.offset;
            if (recorder_) reads_guest(address, 12);
            const auto gpu_address = ld<uint64_t>(address);
            const auto size = ld<uint32_t>(address + 8);
            const auto resolve = inbox().resolve.load();
            source = {resolve ? resolve(gpu_address) : nullptr, size};
            if (recorder_) recorder_->resolved(gpu_address, source.memory);
            if (!source.memory) {
                static int unresolved = 0;
                note(unresolved, 5, "a storage buffer at GPU address %llx: not resolved", static_cast<unsigned long long>(gpu_address));
            }
            break;
        }
    }
    // Only the part reachable through the Vulkan descriptor can be read or written by this dispatch or draw.
    const uint64_t size = std::min(source.size, limit);
    if (!source.memory || !size) return zeros();
    if (cache && !location.writes && !recorder_) {
        if (cache->epoch == copies_epoch_ && cache->copy.size == size) {
            if (stats_on_) ++stats_[kReadOnlyStorageCopiesReused];
            return cache->copy;
        }
        cache->copy = copy_guest(source.memory, size);
        cache->epoch = copies_epoch_;
        return cache->copy;
    }
    const Slice copy = copy_guest(source.memory, size, location.writes, location.writes);
    if (location.writes) write_back(copy);
    return copy;
}

namespace {
// A uniform or storage buffer descriptor's range over a slice.
VkDeviceSize range_of(const Slice& sl, VkDeviceSize max) {
    return std::max<VkDeviceSize>(std::min<VkDeviceSize>((sl.size + 15) / 16 * 16, max), 16);
}
}  // namespace

// A set of uniform buffers alone: from one draw to the next mostly the same buffers, at other offsets. Whether it has
// to be bound again.
bool Replayer::bind_uniform_set(Program& p, uint32_t set, const Slice& support, DescriptorBatch& batch) {
    const auto& places = p.uniform_places[set];
    auto& held = batch.bindings[set];
    auto& offsets = batch.offsets[set];
    auto& previous = batch.uniform_states[set];
    bool same = batch.sets[set] && batch.set_layouts[set] == p.set_layouts[set] && held.size() == places.size();
    const bool reusable = !recorder_ && p.generation != 0;
    const auto& inputs = p.uniform_inputs[set];
    DescriptorBatch::UniformState current{};
    size_t resolve_count = places.size();
    if (reusable) {
        current = {p.generation, inputs.guest_copies ? copies_epoch_ : 0, inputs.slots.empty() ? 0 : uniform_bindings_epoch_};
        if (set == 0) {
            current.support = support.buffer;
            current.support_offset = support.offset;
            current.support_size = support.size;
        }
        if (same && previous.generation == current.generation && previous.copies == current.copies) {
            // If no binding reached by this set was touched since it was resolved, all of its guest slices still apply.
            const bool unrelated = previous.bindings != current.bindings;
            if (!unrelated || std::ranges::none_of(inputs.slots, [&](uint8_t slot) {
                    return uniform_versions_[slot] > previous.bindings;
                })) {
                if (previous.support == current.support && previous.support_offset == current.support_offset &&
                    previous.support_size == current.support_size) {
                    previous.bindings = current.bindings;
                    if (stats_on_) {
                        ++stats_[kUniformSetsReused];
                        if (unrelated) ++stats_[kUniformSetsAfterUnrelatedBind];
                    }
                    return false;
                }
                if (!places.empty() && places.front().stage == Program::kSupport) {
                    resolve_count = 1;
                    if (stats_on_) stats_[kUniformPlacesKeptWithNewSupport] += places.size() - resolve_count;
                }
            }
        }
    }
    bool moved = !same;
    held.resize(places.size());
    offsets.resize(places.size());
    const VkDeviceSize max = gpu_.properties.limits.maxUniformBufferRange;
    const VkDeviceSize common = std::min(kUniformRange, max);
    for (size_t k = 0; k < resolve_count; ++k) {
        const Program::UniformPlace& at = places[k];
        const Slice sl = at.stage == Program::kSupport ? support : uniform_slice(p, p.stages[at.stage], at.slot, at.reach);
        // Where the shader can't read past the slice, the same range for all in a chunk: from draw to draw only the
        // offsets change. Else the slice's own, past which it reads nothing.
        const bool within = sl.data && at.reach <= std::min(sl.size, common);
        const ResourceBinding now{at.binding, 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 0,
                                  std::bit_cast<uint64_t>(sl.buffer), 0, within ? common : range_of(sl, max)};
        if (!same || held[k] != now) held[k] = now, same = false;
        if (const auto offset = uint32_t(sl.offset); offsets[k] != offset) offsets[k] = offset, moved = true;
    }
    // Resolving a later uniform can replace an earlier guest slice in the table.
    // Only keep the stamp if the guest-copy generation stayed stable.
    previous = reusable && (!inputs.guest_copies || current.copies == copies_epoch_)
                   ? current : DescriptorBatch::UniformState{};
    if (same) return moved;
    batch.sets[set] = kept_set(p.set_layouts[set], held);
    batch.set_layouts[set] = p.set_layouts[set];
    return true;
}

void Replayer::bind_resources(Program& p, VkPipelineBindPoint point, const std::vector<TexUse>& uses,
                              const Slice& support) {
    const CostScope cost(*this, kCostBind);
    auto& batch = point == VK_PIPELINE_BIND_POINT_GRAPHICS ? cur_->graphics_descriptors : cur_->compute_descriptors;
    auto& bindings = descriptor_bindings_;
    const uint32_t retired = std::exchange(batch.used_sets, p.used_sets) & ~p.used_sets;
    for (uint32_t remaining = retired; remaining; remaining &= remaining - 1) {
        const auto s = uint32_t(std::countr_zero(remaining));
        batch.sets[s] = VK_NULL_HANDLE;
        batch.set_layouts[s] = VK_NULL_HANDLE;
    }
    for (uint32_t remaining = p.used_sets; remaining; remaining &= remaining - 1)
        bindings[std::countr_zero(remaining)].clear();
    if (stats_on_) stats_[kInactiveDescriptorSlotsSkipped] += bindings.size() - std::popcount(p.used_sets | retired);
    auto write_buffer = [&](uint32_t set, uint32_t binding, VkDescriptorType type, const Slice& sl, VkDeviceSize max) {
        if (!p.uses_set(set)) return;
        bindings[set].push_back({binding, 0, type, 0, std::bit_cast<uint64_t>(sl.buffer), sl.offset, range_of(sl, max)});
    };
    const VkDeviceSize max_ubo = gpu_.properties.limits.maxUniformBufferRange;
    const auto by_offsets = [&](uint32_t set) { return set < 4 && p.set_kinds[set] == SetKind::offsets; };
    if (!by_offsets(0)) write_buffer(0, 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, support, max_ubo);  // the support buffer, every stage's
    for (const Program::BufferPlace& at : p.buffer_places) {
        const ShaderStage& st = p.stages[at.stage];
        if (at.storage) {
            write_buffer(at.set, at.binding, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, storage_slice(*at.storage),
                         gpu_.properties.limits.maxStorageBufferRange);
        } else {
            write_buffer(at.set, at.binding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, uniform_slice(p, st, at.slot, at.reach), max_ubo);
        }
    }
    std::optional<float> anisotropy;
    const bool can_raise_anisotropy = gpu_.max_anisotropy > 1.0f;
    const auto sampler_for = [&](SamplerEntry& entry) {
        if (stats_on_) ++stats_[kSamplerPoolUses];
        float relevant = 1.0f;
        if (can_raise_anisotropy && entry.can_override) {
            if (!anisotropy) {
                anisotropy = inbox().anisotropy.load(std::memory_order_relaxed);
                if (stats_on_) ++stats_[kSamplerOverrideReads];
            }
            relevant = *anisotropy;
        }
        if (entry.made && entry.stamp == sampler_stamp_ && entry.override_used == relevant) {
            if (stats_on_) ++stats_[kSamplerEntryHits];
            return entry.made;
        }
        entry.made = sampler(entry.desc, relevant);
        entry.stamp = sampler_stamp_;  // a sampler creation can advance the eviction stamp
        entry.override_used = relevant;
        return entry.made;
    };
    for (const TexUse& u : uses) {
        if (!p.uses_set(u.set)) continue;
        const auto type = VkDescriptorType(u.descriptor);
        if (stats_on_) ++stats_[kTextureDescriptorPlansUsed];
        if (u.buffer) {
            bindings[u.set].push_back({u.binding, u.element, type, 0, std::bit_cast<uint64_t>(texel_view(u)), 0, 0});
        } else {
            VkImageView view = u.id ? u.view_handle : VK_NULL_HANDLE;
            VkImageLayout layout = u.layout;
            if (!view) view = dummy_view(u.sampler_type, u.storage), layout = VK_IMAGE_LAYOUT_GENERAL;
            const VkSampler samp = type != VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ? VK_NULL_HANDLE
                                   : u.sampler ? sampler_for(*u.sampler) : dummy_sampler_;
            bindings[u.set].push_back({u.binding, u.element, type, 0, std::bit_cast<uint64_t>(samp), std::bit_cast<uint64_t>(view), uint64_t(layout)});
        }
    }

    // A set is never written again once commands may use it: what changed gets another, kept from before or new.
    uint32_t to_bind = 0;
    for (uint32_t remaining = p.used_sets; remaining; remaining &= remaining - 1) {
        const auto s = uint32_t(std::countr_zero(remaining));
        std::vector<ResourceBinding>& now = bindings[s];
        if (by_offsets(s)) {
            if (bind_uniform_set(p, s, support, batch)) to_bind |= 1u << s;
            continue;
        }
        if (batch.sets[s] && batch.set_layouts[s] == p.set_layouts[s] && batch.bindings[s] == now) continue;
        if (p.set_kinds[s] == SetKind::frame) write_set(batch.sets[s] = allocate_set(p.set_layouts[s]), now);
        else batch.sets[s] = kept_set(p.set_layouts[s], now);
        batch.set_layouts[s] = p.set_layouts[s];
        batch.bindings[s].swap(now);
        batch.uniform_states[s] = {};
        to_bind |= 1u << s;
    }
    // Rebinding through the same pipeline layout leaves its other sets bound.
    if (std::exchange(batch.layout, p.layout) != p.layout) to_bind = p.used_sets;
    if (!to_bind) {
        if (stats_on_) ++stats_[kDescriptorBindSkips];
        return;
    }
    if (stats_on_) stats_[kDescriptorBindSlotsSkipped] += batch.sets.size() - std::popcount(to_bind);
    // Each live set above already has an allocation. A gap in the mask breaks the Vulkan bind.
    for (uint32_t remaining = to_bind; remaining;) {
        const auto first = uint32_t(std::countr_zero(remaining));
        const auto count = uint32_t(std::countr_one(remaining >> first));
        remaining &= ~(((1u << count) - 1u) << first);
        // One dynamic set can pass its offsets directly. Only a bind spanning
        // multiple dynamic sets needs an ordered copy of their offsets.
        std::span<const uint32_t> offsets;
        auto& combined_offsets = descriptor_offsets_;
        bool combined = false;
        for (uint32_t s = first; s < first + count; ++s) {
            if (p.set_kinds[s] != SetKind::offsets || batch.offsets[s].empty()) continue;
            const auto& next = batch.offsets[s];
            if (offsets.empty()) {
                offsets = next;
                continue;
            }
            if (!combined) {
                combined_offsets.assign(offsets.begin(), offsets.end());
                combined = true;
            }
            combined_offsets.insert(combined_offsets.end(), next.begin(), next.end());
        }
        if (combined) offsets = combined_offsets;
        else if (stats_on_) stats_[kDescriptorOffsetsReused] += offsets.size();
        vkCmdBindDescriptorSets(cur_->cmd, point, p.layout, first, count, &batch.sets[first], uint32_t(offsets.size()),
                                offsets.data());
    }
}

// A buffer texture (Dim::Buffer: its texels at `memory`, `width` of them) as a view of its copy in the format the
// pool entry gives (else its own). Writes through an image buffer are copied back.
VkBufferView Replayer::texel_view(const TexUse& u) {
    static int odd = 0;
    const VkBufferView stand_in = u.storage ? dummy_storage_texel_ : dummy_texel_;
    Texture* const t = u.id ? find_texture(u) : nullptr;
    if (!t) return stand_in;
    const TextureDesc& d = t->desc;
    if (d.dim != Dim::Buffer || !d.memory) {
        note(odd, 5, "a buffer texture binding with a texture that isn't a buffer one: zeros bound");
        return stand_in;
    }
    const uint32_t nvn = u.view.nvn_format ? u.view.nvn_format : d.nvn_format;
    auto& plan = t->texel;
    if (!plan.size || plan.nvn_format != nvn) {
        const HostFormat f = host_format(nvn);
        if (!f.vk || !f.bytes || f.block_width != 1) {
            note(odd, 5, "buffer texture format 0x%x: the device can't read it as one", d.nvn_format);
            return stand_in;
        }
        const auto features = format_properties(gpu_.physical, f.vk).bufferFeatures;
        uint64_t size = std::min<uint64_t>(uint64_t(d.width) * f.bytes, d.storage_size ? d.storage_size : UINT64_MAX);
        size = std::min<uint64_t>(size, uint64_t(gpu_.properties.limits.maxTexelBufferElements) * f.bytes);
        plan = {size - size % f.bytes, nvn, f.vk, features};
    } else if (stats_on_) {
        ++stats_[kTexelPlansReused];
    }
    const VkFormatFeatureFlags need =
        u.storage ? VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT : VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT;
    if (!(plan.features & need)) {
        note(odd, 5, "buffer texture format 0x%x: the device can't read it as one", d.nvn_format);
        return stand_in;
    }
    const uint64_t size = plan.size;
    if (!size) return stand_in;
    // Storage bindings share writable staging so a read-only binding can alias a writable one.
    const Slice s = copy_guest(d.memory, size, true, u.storage);
    const std::tuple<uintptr_t, uint64_t, VkFormat> key{reinterpret_cast<uintptr_t>(s.data), size, plan.format};
    auto& views = cur_->buffer_views;
    auto [view, inserted] = views.try_emplace(key, VK_NULL_HANDLE);
    if (inserted) {
        auto ci = vk<VkBufferViewCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO);
        ci.buffer = s.buffer;
        ci.format = plan.format;
        ci.offset = s.offset;
        ci.range = size;
        try {
            VkBufferView made = VK_NULL_HANDLE;
            with_room([&] { return vkCreateBufferView(gpu_.device, &ci, nullptr, &made); }, "vkCreateBufferView");
            view->second = made;
        } catch (...) {
            views.erase(view);
            throw;
        }
    }
    if (u.storage && (u.flags & nx::gpu::kImageStore)) write_back(s);
    return view->second;
}

// The translator's support buffer for a viewport of w x h.
Slice Replayer::support_buffer(float w, float h, uint32_t alpha_test) {
    const std::array key{std::bit_cast<uint32_t>(w), std::bit_cast<uint32_t>(h), alpha_test};
    Frame& f = *cur_;
    const auto match = [&](const Frame::Support& entry) { return entry.slice.buffer && entry.key == key; };
    if (match(f.support[f.support_last])) return f.support[f.support_last].slice;
    for (size_t i = 0; i < f.support.size(); ++i) {
        if (!match(f.support[i])) continue;
        f.support_last = i;
        ++stats_[kSupportReused];
        return f.support[i].slice;
    }

    static const auto defaults = nx::gpu::support_buffer_defaults();
    auto bytes = defaults;
    std::memcpy(bytes.data() + nx::gpu::kSupportAlphaTest, &alpha_test, sizeof alpha_test);
    const float inverse[4] = {2.0f / w, 2.0f / h, 1.0f, 0.0f}, size[4] = {w, h, 1.0f, 0.0f};
    std::memcpy(bytes.data() + nx::gpu::kSupportViewportInverse, inverse, sizeof inverse);
    std::memcpy(bytes.data() + nx::gpu::kSupportViewportSize, size, sizeof size);
    const Slice s = card_copy(bytes.data(), bytes.size(), gpu_.properties.limits.minUniformBufferOffsetAlignment);
    ++stats_[kSupportUploads];
    f.support[f.support_next] = {key, s};
    f.support_last = f.support_next;
    f.support_next = (f.support_next + 1) % f.support.size();
    return s;
}

// ---- draws --------------------------------------------------------------------------------------------------------

// TOAD_RENDER_TRACE=1: the state of draws into a window texture (the composite the player sees), and what became
// of them, for the first few and those at power-of-two presents. TOAD_RENDER_WATCH=<id>,<id> (hex): the same for
// draws into those textures (up to 64 a present, at the first presents and power-of-two ones).
// TOAD_RENDER_MARK=<id>,...: those textures cleared to magenta before the first draw into them after each present,
// to tell a draw that writes nothing (magenta stays) from one that writes zeros.
void Replayer::mark_targets() {
    for (TextureId id : targets_.colors) {
        if (!id || std::find(mark_.begin(), mark_.end(), id) == mark_.end()) continue;
        if (std::find(marked_.begin(), marked_.end(), id) != marked_.end()) continue;
        marked_.push_back(id);
        const auto t = textures().find(id);
        if (t == textures().end()) continue;
        ClearTexture c;
        c.texture = id;
        c.rect = {0, 0, t->second.desc.width, t->second.desc.height};
        const float magenta[4] = {1, 0, 1, 1};
        std::memcpy(c.value, magenta, sizeof c.value);
        clear_texture(c);
        qilin::host::note("render mark: %llx cleared to magenta before a draw", static_cast<unsigned long long>(id));
    }
}

bool Replayer::watched_targets() const {
    if (watch_.empty()) return false;
    for (TextureId id : targets_.colors)
        if (id && std::find(watch_.begin(), watch_.end(), id) != watch_.end()) return true;
    return targets_.depth && std::find(watch_.begin(), watch_.end(), targets_.depth) != watch_.end();
}

bool Replayer::watch_budget() {
    const uint64_t presents = inbox().presents.load(std::memory_order_relaxed);
    if (presents != watch_present_) watch_present_ = presents, watch_lines_ = 0;
    if (presents > 2 && (presents & (presents - 1)) != 0) return false;
    return watch_lines_++ < 64;
}

std::string Replayer::describe_targets() const {
    std::string s;
    char buf[160];
    auto one = [&](const char* what, TextureId id) {
        const auto t = textures().find(id);
        if (t == textures().end()) {
            std::snprintf(buf, sizeof buf, " %s %llx (unknown)", what, static_cast<unsigned long long>(id));
        } else {
            const Texture& x = t->second;
            std::snprintf(buf, sizeof buf, " %s %llx nvn %#x %ux%u vk %d samples %u", what,
                          static_cast<unsigned long long>(id), x.desc.nvn_format, x.desc.width, x.desc.height,
                          int(x.gpu.format), uint32_t(x.gpu.samples));
        }
        s += buf;
    };
    for (size_t k = 0; k < targets_.colors.size(); ++k)
        if (targets_.colors[k]) one(("colour" + std::to_string(k)).c_str(), targets_.colors[k]);
    if (targets_.depth) one("depth", targets_.depth);
    return s;
}

void Replayer::trace_event(const char* what, TextureId target) {
    if (!trace_on_ || watch_.empty() || std::find(watch_.begin(), watch_.end(), target) == watch_.end()) return;
    if (!watch_budget()) return;
    qilin::host::note("render trace @%llu: %s into %llx",
                 static_cast<unsigned long long>(inbox().presents.load(std::memory_order_relaxed)), what,
                 static_cast<unsigned long long>(target));
}
void Replayer::draw(uint32_t nvn_topology, uint32_t count, uint32_t instances, uint32_t first, uint32_t first_instance,
                    const uint8_t* indices, uint32_t index_type, int32_t base_vertex) {
    if (!mark_.empty()) mark_targets();
    const char* outcome =
        draw_body(nvn_topology, count, instances, first, first_instance, indices, index_type, base_vertex);
    const bool dumped = !input_dumps_.empty() && outcome[0] == 'd' && dump_inputs(outcome);
    if ((!trace_on_ && !dumped) || targets_.colors.empty() || !targets_.colors[0]) return;
    if (outcome[0] == 'd')  // drawn: counted against its targets, for the present trace
        for (TextureId id : targets_.colors)
            if (auto t = textures().find(id); id && t != textures().end()) ++t->second.draws;
    auto t = textures().find(targets_.colors[0]);
    const bool window = t != textures().end() && t->second.desc.window;
    const uint64_t presents = inbox().presents.load(std::memory_order_relaxed);
    if (dumped) {
        // (traced whatever the budget)
    } else if (window) {
        if (traced_ >= 8 && (presents & (presents - 1)) != 0) return;
        if (traced_ >= 8 && presents == traced_present_) return;
        ++traced_, traced_present_ = presents;
    } else if (!watched_targets() || !watch_budget()) {
        return;
    }
    std::string line = "render trace @" + std::to_string(presents) + ": " + (window ? "window draw " : "draw ") +
                       outcome + ";" + describe_targets();
    char buf[256];
    std::snprintf(buf, sizeof buf, "; program %llx topology %u count %u instances %u first %u index type %u base %d",
                  static_cast<unsigned long long>(draw_.program), nvn_topology, count, instances, first,
                  indices ? index_type : 99u, base_vertex);
    line += buf;
    if (const auto pr = programs_.find(draw_.program); pr != programs_.end()) {
        std::snprintf(buf, sizeof buf, " (stages %zu valid %d", pr->second.stages.size(), int(pr->second.valid));
        line += buf;
        for (const ShaderStage& st : pr->second.stages)
            if (st.info) {
                const nx::gpu::ShaderInfo& in = *st.info;
                const size_t si = std::min<size_t>(size_t(in.stage), 5);
                std::snprintf(buf, sizeof buf, " stage%u inputs %x outputs %x fragment map %x ubos %zu tex %zu",
                              uint32_t(in.stage), in.input_mask, in.output_mask, in.fragment_output_map,
                              in.uniform_buffers.size(), in.textures.size());
                line += buf;
                for (const auto& u : in.uniform_buffers) {  // what the bank holds: its first words, as floats
                    const uint8_t* data = nullptr;
                    uint64_t size = 0;
                    if (u.slot == 1 && st.code) data = st.code + in.constant_offset, size = in.constant_size;
                    if (u.slot >= 3 && u.slot - 3 < 18)
                        data = draw_.uniforms[si][u.slot - 3].memory, size = draw_.uniforms[si][u.slot - 3].size;
                    std::snprintf(buf, sizeof buf, " [c%u at %u: %s size %llu", u.slot, u.binding,
                                  u.slot == 0 || u.slot == 2 ? "made here" : data ? "bound" : "UNBOUND",
                                  static_cast<unsigned long long>(size));
                    line += buf;
                    for (uint64_t w = 0; data && w < (dumped ? 256u : 20u) && (w + 1) * 4 <= size; ++w) {
                        std::snprintf(buf, sizeof buf, " %g", double(ld<float>(data + 4 * w)));
                        line += buf;
                    }
                    line += "]";
                }
                for (const auto& tb : in.textures) {
                    const auto loc = Program::HandleLocation::decode(in.stage, tb.handle_bank, tb.handle_word);
                    const uint64_t h = texture_handles(loc, 1, false).read(0);
                    const uint32_t ti = uint32_t(h & 0xFFFFF);
                    TextureId id = 0;
                    if (auto pool = texture_pools_.find(draw_.texture_pool);
                        pool != texture_pools_.end() && ti < pool->second.size())
                        id = pool->second[ti].texture;
                    const auto tex = id ? textures().find(id) : textures().end();
                    const uint32_t sampler_index = uint32_t(h >> 20 & 0xFFF);
                    const auto spool = sampler_pools_.find(draw_.sampler_pool);
                    const bool sampler_found = spool != sampler_pools_.end() && sampler_index < spool->second.size();
                    std::snprintf(buf, sizeof buf,
                                  " [texture c%u word %u type %x: handle %llx -> %llx %s, vk %d layout %d; sampler %x %s",
                                  tb.handle_bank, tb.handle_word, tb.sampler_type, static_cast<unsigned long long>(h),
                                  static_cast<unsigned long long>(id),
                                  tex == textures().end() ? "unknown"
                                  : tex->second.drawn     ? "drawn"
                                  : tex->second.gpu       ? "made"
                                                          : "not made",
                                  tex == textures().end() ? -1 : int(tex->second.gpu.format),
                                  tex == textures().end() ? -1 : int(tex->second.gpu.layout), sampler_index,
                                  sampler_found ? "found" : "missing (the dummy)");
                    line += buf;
                    if (sampler_found) {
                        const SamplerDesc& sd = spool->second[sampler_index].desc;
                        std::snprintf(buf, sizeof buf,
                                      " (filters %u/%u wrap %u %u %u compare %u/%u reduction %u lod %g..%g bias %g aniso %g)",
                                      sd.min_filter, sd.mag_filter, sd.wrap_s, sd.wrap_t, sd.wrap_r, sd.compare_mode,
                                      sd.compare_func, sd.reduction, double(sd.min_lod), double(sd.max_lod),
                                      double(sd.lod_bias), double(sd.max_anisotropy));
                        line += buf;
                    }
                    line += "]";
                }
                const auto stage_key = std::pair(draw_.program, uint32_t(in.stage));
                if (!trace_directory_.empty() && dumped_stages_.insert(stage_key).second) {
                    char filename[48];
                    std::snprintf(filename, sizeof filename, "%llx_stage%u.spv",
                                  static_cast<unsigned long long>(draw_.program), uint32_t(in.stage));
                    const auto path = trace_directory_ / filename;
                    const auto code = in.code();
                    const std::string_view bytes(reinterpret_cast<const char*>(code.words.data()), code.words.size_bytes());
                    if (!bytes.empty() && !qilin::rt::write_file_atomically(path, bytes))
                        qilin::host::note("render trace: can't write %s", qilin::utf8_path(path).c_str());
                }
            } else {
                line += " (missing stage)";
            }
        line += ")";
    }
    std::snprintf(buf, sizeof buf,
                  "; cull %u front %u mode %u offsets %x; depth test %d write %d func %u stencil %d; samples %u a2c %d%s",
                  draw_.polygon.cull, draw_.polygon.front_face, draw_.polygon.mode, draw_.polygon.offset_enables,
                  int(draw_.depth_stencil.depth_test), int(draw_.depth_stencil.depth_write),
                  draw_.depth_stencil.depth_func, int(draw_.depth_stencil.stencil_test), draw_.multisample.samples,
                  int(draw_.multisample.alpha_to_coverage), no_cull_ ? " (TOAD_RENDER_NO_CULL)" : "");
    line += buf;
    std::snprintf(buf, sizeof buf, "; masks %x blend %x targets", draw_.masks.masks, draw_.color.blend_enable);
    line += buf;
    for (uint32_t k = 0; k < 9; ++k)
        if (pass_format_slots_ >> k & 1) line += " " + std::to_string(k) + ":" + std::to_string(int(pass_formats_[k]));
    std::snprintf(buf, sizeof buf, "; viewport %s%g,%g %gx%g scissor %d,%d %ux%u area %ux%u origin %u depth mode %u clip %d",
                  viewport_set_ ? "" : "(unset) ", double(viewport_.x), double(viewport_.y), double(viewport_.w),
                  double(viewport_.h), scissor_.x, scissor_.y, scissor_.w, scissor_.h, pass_area_.extent.width,
                  pass_area_.extent.height, inbox().window_origin.load(), inbox().depth_mode.load(),
                  int(gpu_.depth_clip_control));
    line += buf;
    for (size_t l = 0; l < draw_.attribs.size(); ++l) {
        const VertexAttrib& a = draw_.attribs[l];
        if (!a.nvn_format) continue;
        const VertexStream s = a.stream < draw_.streams.size() ? draw_.streams[a.stream] : VertexStream{};
        const DrawState::Buffer& b = a.stream < 16 ? draw_.vertex_buffers[a.stream] : DrawState::Buffer{};
        std::snprintf(buf, sizeof buf, "; attrib %zu format %x stream %u offset %u stride %u divisor %u buffer %s size %llu",
                      l, a.nvn_format, a.stream, a.offset, s.stride, s.divisor, b.memory ? "set" : "null",
                      static_cast<unsigned long long>(b.size));
        line += buf;
        if (b.memory && b.size >= uint64_t(a.offset) + 16) {  // the first vertices' first words, as floats
            line += " [";
            for (uint32_t v = 0; v < (dumped ? 16u : 4u) && uint64_t(v) * s.stride + a.offset + 8 <= b.size; ++v) {
                const uint8_t* e = b.memory + uint64_t(v) * s.stride + a.offset;
                std::snprintf(buf, sizeof buf, "%s(%g %g)", v ? " " : "", double(ld<float>(e)), double(ld<float>(e + 4)));
                line += buf;
                if (!s.stride) break;
            }
            line += "]";
        }
    }
    if (indices && index_type == 1) {
        line += "; indices";
        for (uint32_t k = 0; k < std::min(count, dumped ? 48u : 6u); ++k)
            line += " " + std::to_string(ld<uint16_t>(indices + 2 * k));
    }
    qilin::host::note("%s", line.c_str());
}

DrawKeyResult* DrawStateCache::find(const Key& key, LookupCounts* counts) {
    const auto first = entries_.begin(), end = entries_.end();
    const auto match = std::find_if(first, end, [&](const auto& d) { return d->cache_key == key; });
    if (match == end) {
        if (counts) *counts = {entries_.size(), entries_.size()};
        return nullptr;
    }
    auto* const result = match->get();
    if (counts) *counts = {size_t(match - first) + 1, size_t(result->insertion_index) + 1};
    if (match != first) std::iter_swap(first, match);
    return result;
}

DrawKeyResult& DrawStateCache::insert(const Key& key, uint64_t* evictions) {
    auto fresh = std::make_shared<DrawKeyResult>();
    auto* const result = fresh.get();
    result->cache_key = key;
    if (entries_.size() == kCapacity) {
        // Keep the front of the search order hot. Among the remaining states, prefer
        // the earliest insertion. Make the replacement in place so the old head
        // remains in the protected prefix after the new entry takes its place.
        auto first_cold = entries_.begin() + 4;
        const auto victim = std::min_element(first_cold, entries_.end(), [](const auto& a, const auto& b) {
            return a->insertion_index < b->insertion_index;
        });
        const auto oldest = (*victim)->insertion_index;
        for (const auto& entry : entries_)
            entry->insertion_index -= uint8_t(entry->insertion_index > oldest);
        result->insertion_index = uint8_t(kCapacity - 1);
        std::move_backward(entries_.begin(), victim, victim + 1);
        entries_.front() = std::move(fresh);
        if (evictions) ++*evictions;
    } else {
        result->insertion_index = uint8_t(entries_.size());
        entries_.push_back(std::move(fresh));
        std::swap(entries_.front(), entries_.back());
    }
    return *result;
}

// The state set now, for a draw of the program into the open pass: found among those it was drawn in, or worked out.
DrawKeyResult& Replayer::drawn_state(Program& p, VkPrimitiveTopology vt, bool minus_w) {
    const bool late = draw_tests_late(*p.shared, draw_, uint32_t(pass_samples_));
    const DrawStateCache::Key cache_key{state_sum_, vt, minus_w, late};
    if (stats_on_) {
        DrawStateCache::LookupCounts counts;
        auto* const cached = p.drawn.find(cache_key, &counts);
        stats_[kDrawStateChecks] += counts.checks;
        stats_[kDrawStateChecksInInsertionOrder] += counts.insertion_checks;
        if (cached) return *cached;
    } else if (auto* cached = p.drawn.find(cache_key)) {
        return *cached;
    }
    static int attribs_missing = 0, modes = 0;
    PipelineDesc desc;
    std::copy_n(pass_nvn_.begin(), std::size(desc.color_nvn), desc.color_nvn);
    desc.depth_nvn = pass_nvn_[8];
    desc.samples = uint32_t(pass_samples_);
    describe_state(desc, draw_, vt, minus_w);
    desc.late_tests = late;
    const TargetFormats targets{pass_formats_, pass_format_slots_, pass_samples_};
    auto* const found = &p.drawn.insert(cache_key, stats_on_ ? &stats_[kDrawStateEvictions] : nullptr);
    // Without memory for the rest, no half-made state is found by the next draw.
    struct Unfinished {
        DrawStateCache* cache;
        ~Unfinished() {
            if (cache) cache->clear();
        }
    } unfinished{&p.drawn};
    found->id = ++draw_ids_;
    const nx::gpu::ShaderInfo *const vs = p.stage(Stage::vertex), *const fs = p.stage(Stage::fragment);
    const uint32_t vertex_inputs = vs ? vs->input_mask : 0;
    found->made = make_key(desc, targets, p.shared->content.lo, p.shared->content.hi, vertex_inputs, fs ? fs->fragment_output_map : 0, gpu_);
    const KeyResult& made = found->made;
    if (fs)
        for (uint32_t k = 0; k < 8; ++k)
            if (made.key.blend[k].mask) found->color_writes |= 1u << k;
    if (made.filled) note(modes, 3, "point and line polygon modes on a device without them: drawn filled");
    if (draw_.depth_clamp && !gpu_.depth_clamp) {
        static int no_clamp = 0;
        note(no_clamp, 1, "depth clamp: the device has none; those draws clip at near and far");
    }
    if (made.bad_format) note(attribs_missing, 10, "vertex attribute format 0x%x: the device can't read it", made.bad_format);
    if (store_->recording()) store_->note_draw(*p.shared, desc);
    found->key = canonical(made.key, dyn_.caps());
    found->key.late_tests = late;
    store_->note_drawn(*p.shared, desc, found->key);
    // What of the dynamic state the key holds: the same until it changes (strides too: they are part of the state).
    const DynamicCaps& caps = dyn_.caps();
    dynamic_from_key(made.key, caps, targets.slots, vertex_inputs, found->values);
    if (caps.vertex_input) {
        for (uint32_t remaining = made.streams; remaining; remaining &= remaining - 1) {
            const auto s = static_cast<uint32_t>(std::countr_zero(remaining));
            if (s < draw_.streams.size()) found->values.strides[s] = draw_.streams[s].stride;
        }
    }
    if (stats_on_) {
        if (!caps.blend) stats_[kBakedBlendSlotsSkipped] += std::bit_width(targets.slots & 0xFFu);
        stats_[kDynamicAttribSlotsSkipped] += 32 - (caps.vertex_input ? std::popcount(vertex_inputs) : 0);
    }
    unfinished.cache = nullptr;
    return *found;
}

Program::InPlace* Replayer::in_place_variant(Program& p, uint32_t attachment) {
    if (p.in_place && p.in_place->attachment == attachment &&
        (!p.in_place->retry_at || presents_seen_ < p.in_place->retry_at)) return p.in_place.get();
    try {
        p.in_place = std::make_shared<Program::InPlace>();
    } catch (const std::bad_alloc&) {
        return nullptr;
    }
    Program::InPlace& to = *p.in_place;
    to.attachment = attachment;
    const nx::gpu::ShaderInfo *vs = p.stage(Stage::vertex), *fs = p.stage(Stage::fragment);
    if (p.stages.size() != 2 || !vs || !fs || !fs->fragment_output_map || fs->fragment_output_map > 0xF) return &to;
    constexpr uint64_t kRetryDelay = 60;  // avoid reopening an unavailable shader pack every draw
    try {
        bool retry = false;
        const PipelineStore::InPlace* const variant = store_->in_place(*fs, attachment, retry);
        if (retry) to.retry_at = presents_seen_ + kRetryDelay;
        if (!variant) return &to;
        const CheckedCode vertex = checked_code(*vs);
        if (vertex.state == CheckedCode::State::unreadable) to.retry_at = presents_seen_ + kRetryDelay;
        if (vertex.state != CheckedCode::State::good || !own_pixel(vertex.code.words, variant->read.location)) return &to;
        const auto b = std::ranges::find_if(fs->uniform_buffers, [&](const auto& x) { return x.set == variant->read.uniform_set && x.binding == variant->read.uniform_binding; });
        if (b == fs->uniform_buffers.end() || b->slot < 3 || b->slot >= 21) return &to;
        to.offset_slot = b->slot - 3;
        std::ranges::copy(variant->read.offsets, to.offsets);
        to.channels = variant->read.channels;
        auto stages = p.stages;
        for (ShaderStage& s : stages)
            if (s.info->stage == Stage::fragment) s.info = &variant->info;
        auto program = std::make_unique<Program>();
        program->set_stages(std::move(stages));
        to.program = std::move(program);
    } catch (const std::bad_alloc&) {
        to.retry_at = presents_seen_ + kRetryDelay;
    }
    return &to;
}

bool Replayer::in_front(Program& p, const DrawKeyResult& state, uint32_t count, uint32_t first, const uint8_t* indices, uint32_t index_type, int32_t base_vertex) {
    PositionSource from;
    if (count > 4096 || index_type == 0 || !position_reader(p, state, first, indices, index_type == 1 ? 2 : 4, base_vertex, from)) return false;
    // The depth is even in what the vertices bring along (own_pixel() saw to that): worked out for none and one of each, the
    // rest is a sum. In front by more than the sum can be wrong.
    PositionCode& code = *p.position;
    std::array<float, PositionSource::kMost> inputs{}, by{};
    const float base = code.run(inputs, from.uniforms)[3];
    for (uint32_t k = 0; k < from.count; ++k) {
        inputs[k] = 1;
        by[k] = code.run(inputs, from.uniforms)[3] - base;
        inputs[k] = 0;
    }
    for (uint32_t n = 0; n < count; ++n) {
        if (!from.read(n, inputs)) return false;
        float w = base, terms = std::abs(base);
        for (uint32_t k = 0; k < from.count; ++k) w += by[k] * inputs[k], terms += std::abs(by[k] * inputs[k]);
        if (!(w > 1e-4f * terms)) return false;
    }
    return true;
}

Program* Replayer::reads_in_place(Program& p, std::vector<TexUse>& uses, VkPrimitiveTopology vt, bool minus_w, uint32_t count,
                                  uint32_t first, const uint8_t* indices, uint32_t index_type, int32_t base_vertex) {
    if (!tiles_ || !gpu_.local_read || !gpu_.independent_blend || !pass_left_ || !pass_begun_ || uses.size() != 1) return nullptr;
    if (vt != VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST || pass_samples_ != VK_SAMPLE_COUNT_1_BIT || pass_volume_ || pass_depth_read_) return nullptr;
    // The first target alone, as the pass has it.
    if (targets_.colors.size() != 1 || targets_.depth || !targets_.colors[0] || targets_.colors[0] != pass_targets_.colors[0] ||
        targets_.views[0] != pass_targets_.views[0] || fsr3_redirect_ == targets_.colors[0])
        return nullptr;
    // Its one texture another target of the pass, texel by texel.
    TexUse& u = uses[0];
    if (u.storage || u.buffer || u.vertex || !u.sampler) return nullptr;
    const int32_t attachment = attachment_location(pass_targets_, u.id);
    if (attachment <= 0) return nullptr;
    if (stats_on_) ++stats_[kFeedbackSlotScansSkipped];
    const auto slot = uint32_t(attachment);
    if (slot >= 8 || !(pass_format_slots_ >> slot & 1) || pass_targets_.views[slot] != TargetView{}) return nullptr;
    Texture* const t = find_texture(u);
    const SamplerDesc& s = u.sampler->desc;
    if (!t || t->gpu.levels != 1 || t->gpu.layers != 1 || u.view.base_level || u.view.base_layer ||
        (u.view.nvn_format && u.view.nvn_format != t->desc.nvn_format) || s.mag_filter || (s.min_filter & 1) || s.compare_mode || s.reduction)
        return nullptr;
    const auto whole = [&](const VkExtent2D& e) { return e.width == pass_area_.extent.width && e.height == pass_area_.extent.height; };
    if (!whole(pass_extents_[0]) || !whole(pass_extents_[slot])) return nullptr;
    if (viewport_set_ && (viewport_.x != 0 || viewport_.y != 0 || viewport_.w != float(pass_area_.extent.width) || viewport_.h != float(pass_area_.extent.height)))
        return nullptr;
    Program::InPlace* const variant = in_place_variant(p, slot);
    if (!variant || !variant->program) return nullptr;
    for (uint32_t k = 0; k < 4; ++k)
        if ((variant->channels >> k & 1) && u.view.swizzle[k] != 2 + k) return nullptr;  // (2: red)
    const DrawState::Buffer& moved = draw_.uniforms[size_t(Stage::fragment)][variant->offset_slot];
    for (const uint32_t at : variant->offsets) {
        if (!moved.memory || uint64_t(at) + 4 > moved.size) return nullptr;
        if (recorder_) [[unlikely]] reads_guest(moved.memory + at, 4);
        if (ld<float>(moved.memory + at) != 0) return nullptr;
    }
    if (pass_local_ != slot) {  // the next time
        const uint64_t pass = targets_key(pass_targets_);
        std::erase_if(local_targets_, [&](const LocalTarget& l) { return l.pass == pass; });
        if (local_targets_.size() >= 32) local_targets_.clear();  // (targets that come and go)
        local_targets_.push_back({pass, slot});
        return nullptr;
    }
    Program& own = *variant->program;
    if (!own.made && presents_seen_ >= own.retry_at) make_program(own);
    if (!own.made || !own.valid || !own.shared) return nullptr;
    // (Its states are told apart by the targets set, and these are the pass's.)
    if (variant->formats != pass_formats_ || variant->slots != pass_format_slots_) {
        own.drawn.clear();
        variant->formats = pass_formats_;
        variant->slots = pass_format_slots_;
    }
    const DrawKeyResult& state = drawn_state(own, vt, minus_w);
    if (!state.entry && !store_->ready(*own.shared, state.key)) return nullptr;
    if (state.entry && (state.entry->state.load(std::memory_order_acquire) != 2 || !state.entry->pipeline)) return nullptr;
    if (!in_front(own, state, count, first, indices, index_type, base_vertex)) return nullptr;
    t->note_gpu_read(presents_seen_ + 1);
    u.descriptor = VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
    u.view_handle = pass_color_[slot].imageView;
    u.layout = VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ_KHR;
    if (!pass_reading_) turn_local(true);
    return &own;
}

void Replayer::bind_draw_vertices(uint32_t streams, bool dummy, uint64_t vertices, uint32_t first_instance,
                                  uint32_t instances) {
    const uint64_t instance_end = uint64_t(first_instance) + instances;
    const Frame::VertexBindings bindings{vertex_bindings_epoch_, copies_epoch_, vertices, instance_end, streams, dummy};
    bool reusable = !recorder_;
    if (reusable && cur_->direct_vertices == bindings) {
        if (stats_on_) ++stats_[kVertexSetupsReused];
        return;
    }
    const VkCommandBuffer cmd = cur_->cmd;
    // Vertex buffers: those that changed, neighbours in one call.
    std::array<VkBuffer, 17> vb;
    std::array<VkDeviceSize, 17> vb_offset, vb_stride, vb_size;
    uint32_t vb_first = 0, vb_count = 0;
    const auto bind_streams = [&] {
        if (vb_count) vkCmdBindVertexBuffers2(cmd, vb_first, vb_count, vb.data(), vb_offset.data(), vb_size.data(), vb_stride.data());
        vb_count = 0;
    };
    // (With its size: an index past a stream's end fetches nothing, not what lies next to the copy.)
    const auto bind_stream = [&](uint32_t binding, const Slice& sl, VkDeviceSize stride) {
        const Frame::BoundBuffer want{sl.buffer, sl.offset, stride, sl.size};
        if (cur_->vertex_buffers[binding] == want) return;
        cur_->vertex_buffers[binding] = want;
        if (vb_count && vb_first + vb_count != binding) bind_streams();
        if (!vb_count) vb_first = binding;
        vb[vb_count] = sl.buffer, vb_offset[vb_count] = sl.offset, vb_stride[vb_count] = stride;
        vb_size[vb_count] = sl.size;
        ++vb_count;
    };
    for (uint32_t remaining = streams & 0xFFFFu; remaining; remaining &= remaining - 1) {
        const auto s = uint32_t(std::countr_zero(remaining));
        auto& b = draw_.vertex_buffers[s];
        const VkDeviceSize stride = s < draw_.streams.size() ? draw_.streams[s].stride : 0;
        const uint32_t divisor = s < draw_.streams.size() ? draw_.streams[s].divisor : 0;
        Slice sl = zeros();
        if (recorder_ && b.memory && b.size) [[unlikely]] reads_guest(b.memory, b.size);
        // What the draw fetches of it (an indexed one: not known), where the game gave less: more than any stream holds
        // comes from a draw count that is no count.
        const uint64_t fetched = divisor ? instance_end : vertices;
        // The stride's limit was worked out when the stream was set.
        const bool sane = fetched <= draw_.vertex_fetch_limits[s];
        if (stats_on_) ++stats_[kVertexFetchLimitsReused];
        if (b.memory && b.size && divisor > 1 && stride && sane) {
            reusable = false;
            // Per n instances: the stream repeated, element first_instance + i / n at first_instance + i.
            sl = upload_memory(instance_end * stride, 16);
            expand_instance_stream(sl.data, b.memory, b.size, stride, first_instance, instance_end, divisor);
            if (stats_on_) stats_[kInstanceDivisionsSkipped] += instances;
        } else if (b.memory && b.size) {
            const VkDeviceSize end = sane ? fetched * stride : 0;
            if (end > b.size) {
                reusable = false;
                // The lighting quad requests 18 vertices from a six-vertex stream.
                // Zero-fill the excess fetches so they cannot read the next upload.
                auto& padded = cur_->padded_vertices;
                if (padded.prefix_size == b.size && padded.end == end && std::memcmp(padded.prefix.data(), b.memory, b.size) == 0) {
                    sl = padded.slice;
                    if (stats_on_) ++stats_[kPaddedVertexUploadsReused];
                } else {
                    sl = upload_memory(end, 16);
                    if (b.size <= padded.prefix.size()) {
                        std::memcpy(padded.prefix.data(), b.memory, b.size);
                        std::memcpy(sl.data, padded.prefix.data(), b.size);
                        padded.prefix_size = size_t(b.size);
                        padded.end = end;
                        padded.slice = sl;
                    } else {
                        std::memcpy(sl.data, b.memory, b.size);
                    }
                    std::memset(sl.data + b.size, 0, end - b.size);
                }
            } else {
                if (b.epoch != copies_epoch_) {
                    b.copy = copy_guest(b.memory, b.size);
                    b.epoch = copies_epoch_;
                } else {
                    ++stats_[kVertexCopiesReused];
                }
                sl = b.copy;
            }
        }
        bind_stream(s, sl, stride);
    }
    if (dummy) bind_stream(kDummyBinding, zeros(), 0);
    bind_streams();
    // Expanded and padded streams read live guest bytes. A new guest copy can also
    // supersede a stream visited earlier, in which case the next draw must revisit it.
    cur_->direct_vertices = reusable && bindings.copies == copies_epoch_ ? bindings : Frame::VertexBindings{};
}

const char* Replayer::draw_body(uint32_t nvn_topology, uint32_t count, uint32_t instances, uint32_t first, uint32_t first_instance,
                    const uint8_t* indices, uint32_t index_type, int32_t base_vertex) {
    static int skipped = 0;
    if (!count || !instances) return "nothing";
    ++stats_[kDraws];
    Program* p = program(draw_.program);
    if (!p) return (++stats_[kNoProgram], "NoProgram");
    if (!p->valid || p->compute) return (++stats_[kInvalidProgram], "InvalidProgram");
    if (p->modules[size_t(Stage::tess_control)] || p->modules[size_t(Stage::tess_eval)]) {
        note(skipped, 10, "a draw with tessellation shaders: skipped");
        return (++stats_[kUnsupportedStage], "UnsupportedStage");
    }
    if (p->modules[size_t(Stage::geometry)] && !gpu_.geometry_shader) {
        note(skipped, 10, "a draw with a geometry shader on a device without them: skipped");
        return (++stats_[kUnsupportedStage], "UnsupportedStage");
    }
    // Shader stores outside compute need device features (pipelines with them are invalid otherwise).
    if (p->shared->unsupported_graphics_stores) {
        note(skipped, 10, "a draw whose shaders store to memory, on a device that can't outside compute: skipped");
        return (++stats_[kUnsupportedStage], "UnsupportedStage");
    }
    const nx::gpu::ShaderInfo* vs = p->stage(Stage::vertex);
    if (!vs) return (++stats_[kNoVertexStage], "NoVertexStage");
    VkPrimitiveTopology vt;
    Convert convert;
    if (!topology(nvn_topology, vt, convert)) {
        note(skipped, 10, "a draw of NVN primitive %u: skipped", nvn_topology);
        return (++stats_[kUnsupportedStage], "UnsupportedStage");
    }
    // (Before its textures are made ready and the pass opened, which cost a pass to end and copies to be made.)
    if (viewport_set_ && !(viewport_.w > 0 && viewport_.h > 0)) return (++stats_[kEmptyViewport], "EmptyViewport");
    if (!scissor_.w || !scissor_.h) return (++stats_[kEmptyScissor], "EmptyScissor");
    const bool minus_w = inbox().depth_mode.load(std::memory_order_relaxed) == 0;

    auto& uses = resolved_textures_;
    resolve_textures(*p, uses);
    Program* const in_place = convert == Convert::none ? reads_in_place(*p, uses, vt, minus_w, count, first, indices, index_type, base_vertex) : nullptr;
    if (in_place) {
        p = in_place;  // (into the pass that is open, where nothing of what it leaves alone is written)
    } else {
        if ((pass_depth_read_ && writes_depth_stencil()) || (pass_kept_ && (pass_kept_ & used_by_draw(*p)))) end_pass();
        prepare_textures(*p, uses, false);
        if (!begin_pass()) return (++stats_[kNoTargets], "NoTargets");
    }

    // The viewport (whole targets when the game set none) and the scissor.
    const bool lower_left = inbox().window_origin.load(std::memory_order_relaxed) == 0;
    VkViewport vp = draw_viewport(lower_left);
    const float vp_height = -vp.height;
    if (vp.width <= 0 || vp_height <= 0) return (++stats_[kEmptyViewport], "EmptyViewport");
    if (jittered_depth_ && targets_.depth == jittered_depth_ && draw_.depth_stencil.depth_test) {
        vp.x += jitter_x_;
        vp.y += jitter_y_;
    }
    const VkRect2D scissor = scissor_rect(lower_left);
    if (!scissor.extent.width || !scissor.extent.height) return (++stats_[kEmptyScissor], "EmptyScissor");

    // The pipeline: the draw's state as the game set it (pipeline_key.hpp), as this device builds it, less what it
    // sets per draw.
    DrawKeyResult* const found = &drawn_state(*p, vt, minus_w);
    const KeyResult& made = found->made;
    const uint32_t streams = made.streams;
    const bool dummy = made.dummy;
    bool building = false;
    // A draw into a 3D texture's slices (a colour grading volume, made once as a course starts) waits for its
    // pipeline: skipped, or drawn with a stand-in's blending, it would leave the volume black for the whole course.
    const VkPipeline pipeline = graphics_pipeline(*p, *found, building, pass_volume_);
    if (!pipeline && building) return (++stats_[kPipelineBuilding], "PipelineBuilding");
    if (!pipeline) return (++stats_[kNoPipeline], "NoPipeline");
    // (One that stands in for the draw's own may write what its pass doesn't store.)
    const auto own = [&] {
        return found->entry && found->entry->state.load(std::memory_order_acquire) == 2 && found->entry->pipeline == pipeline;
    };
    if ((pass_kept_ & 0xFF) && !dyn_.caps().blend && !own())
        return (++stats_[kPipelineBuilding], "PipelineBuilding");
    ++stats_[kDrawn];
    const VkCommandBuffer cmd = cur_->cmd;
    bind_pipeline(VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    // The alpha test (the fragment programs that have it read the word; 0 is ALWAYS, no test).
    bind_resources(*p, VK_PIPELINE_BIND_POINT_GRAPHICS, uses, support_buffer(vp.width, vp_height, draw_.alpha_test));

    // Dynamic state: only what changed since the last draw in this command buffer (dynamic_state.hpp).
    const StencilValues& sf = draw_.stencil.front;
    const StencilValues& sb = draw_.stencil.back;
    const SetDepthStencil& ds = draw_.depth_stencil;
    const bool depth = (pass_format_slots_ & kDepthWritten) && !in_place;  // (which has none of its own)
    DynamicValues& dv = found->values;  // (every value the key doesn't hold is set here)
    dv.viewport = vp;
    dv.scissor = scissor;
    dv.line_width = device_line_width_;
    // (A clamp needs the device's depthBiasClamp: without it 0, no clamp, the only valid value.)
    // The constant in the console's depth steps, where its 24-bit depth is a float attachment here too
    // (depth_bias_units; forced UNORM steps where the device has VK_EXT_depth_bias_control).
    const DepthBiasUnits bias = depth ? depth_bias_plan_ : DepthBiasUnits{draw_.depth_bias.units};
    if (depth && stats_on_) ++stats_[kDepthBiasPlansUsed];
    if (depth && depth_bias_guest_bits_ && !bias_fallback_told_ && !bias.force_unorm && draw_.depth_bias.units != 0) {
        bias_fallback_told_ = true;
        qilin::host::note("render: the depth buffer is a float one here and the device has no "
                             "VK_EXT_depth_bias_control: polygon offset is smaller than the console's nearer the camera");
    }
    dv.bias_constant = bias.constant, dv.bias_unorm = bias.force_unorm;
    dv.bias_clamp = gpu_.depth_bias_clamp ? draw_.depth_bias.clamp : 0.0f;
    dv.bias_slope = draw_.depth_bias.factor;
    std::memcpy(dv.blend_constants, draw_.blend_color.rgba, sizeof dv.blend_constants);
    dv.compare_mask[0] = sf.value_mask, dv.compare_mask[1] = sb.value_mask;
    dv.write_mask[0] = sf.write_mask, dv.write_mask[1] = sb.write_mask;
    dv.reference[0] = sf.ref, dv.reference[1] = sb.ref;
    dv.cull = polygon_cull_;
    dv.front_face = polygon_front_;
    dv.topology = vt;
    // Every translated vertex shader writes PointSize 1 (the shader pack's: built without the program point size),
    // so NVN's SetPointSize isn't applied: said once if the game draws points of another size.
    if (vt == VK_PRIMITIVE_TOPOLOGY_POINT_LIST && draw_.point_size != 1.0f && !point_size_told_) {
        point_size_told_ = true;
        qilin::host::note("render: points of size %g drawn 1 pixel wide (the shaders write their size)",
                     double(draw_.point_size));
    }
    dv.depth_test = depth && ds.depth_test;
    dv.depth_write = depth && ds.depth_test && ds.depth_write;
    dv.depth_compare = draw_.depth_stencil_plan.depth_compare;
    dv.bounds_test = VK_FALSE;
    dv.stencil_test = depth && ds.stencil_test;
    std::memcpy(dv.stencil_op, draw_.depth_stencil_plan.stencil_ops, sizeof dv.stencil_op);
    dv.bias_enable = polygon_bias_;
    dv.discard = draw_.rasterizer_discard;
    // (An index no index of this size can be restarts nothing.)
    const uint32_t largest_index = !indices || index_type >= 2 ? UINT32_MAX : index_type == 1 ? 0xFFFFu : 0xFFu;
    const bool restart = draw_.restart.enable && is_strip(vt) && draw_.restart.index <= largest_index;
    dv.restart = restart;
    const uint32_t recorded = dyn_.apply(cmd, dv, found->id, stats_on_ ? &stats_[kStencilCommandsMerged] : nullptr,
                                        stats_on_ ? &stats_[kDynamicVertexCompareSlotsSkipped] : nullptr,
                                        stats_on_ ? &stats_[kDynamicBlendPayloadSlotsSkipped] : nullptr);
    store_->count_dynamic(recorded, dyn_.commands() - recorded);

    bind_draw_vertices(streams, dummy, indices ? 0 : uint64_t(first) + count, first_instance, instances);
    const auto bind_indices = [&](const Slice& sl, VkIndexType type) {
        const Frame::BoundBuffer want{sl.buffer, sl.offset, VkDeviceSize(type) + 1, 0};
        if (cur_->index_buffer == want) return;
        cur_->index_buffer = want;
        vkCmdBindIndexBuffer(cmd, sl.buffer, sl.offset, type);
    };

    // Indices: use the game's layout where Vulkan takes it, otherwise convert the stream.
    const uint32_t isize = index_type == 0 ? 1 : index_type == 1 ? 2 : 4;
    const uint32_t all_ones = isize == 2 ? 0xFFFF : 0xFFFFFFFF;
    const bool last = !in_place && instances == 1 && !pass_begun_ && may_put_off(uses);
    const auto left_out = [&](uint32_t from, uint32_t index_size) {
        if ((!tiles_ && !owed_ && !last) || pass_begun_ || !own()) return false;
        drop_hidden_loads(*p, *found, count, from, indices, index_size, base_vertex);
        return last && pass_color_[0].loadOp == VK_ATTACHMENT_LOAD_OP_DONT_CARE && put_off(*p, *found, uses[0], count, from, indices, index_size, base_vertex);
    };
    const auto start_draw = [&] {
        start_pass();
        if (!pass_write_pending_ || dv.discard) return;
        // A stand-in pipeline may have a different baked color mask. Treat all its color attachments conservatively.
        const uint32_t colors = dyn_.caps().blend || own() ? found->color_writes : 0xFF;
        const bool depth_write = (pass_write_pending_ & kDepthWritten) && depth && writes_depth_stencil();
        note_attachment_writes(colors | (depth_write ? kDepthWritten : 0));
    };
    if (!indices && convert == Convert::none) {
        if (left_out(first, 0)) return "put off";
        start_draw();
        vkCmdDraw(cmd, count, instances, first, first_instance);
        return "drawn";
    }
    if (indices && convert == Convert::none && isize != 1 && (!restart || draw_.restart.index == all_ones)) {
        const uint64_t bytes = uint64_t(count) * isize;
        auto& uploads = cur_->guest_indices;
        auto& epoch = cur_->guest_indices_epoch;
        if (epoch != copies_epoch_) uploads = {}, epoch = copies_epoch_;
        const auto matches = [&](const Slice& slice) { return slice.source == indices && slice.size >= bytes; };
        const Slice* slice = &uploads[0];
        bool reused = matches(*slice);
        if (!reused && matches(uploads[1])) {
            slice = &uploads[1];
            reused = true;
            if (stats_on_) ++stats_[kPreviousIndexUploadsReused];
        }
        if (!reused) {
            const Slice next = copy_guest(indices, bytes);
            uploads[1] = epoch == copies_epoch_ ? uploads[0] : Slice{};
            uploads[0] = next;
            epoch = copies_epoch_;
        } else {
            if (recorder_) [[unlikely]] reads_guest(indices, bytes);
            ++stats_[kIndexCopiesReused];
        }
        bind_indices(*slice, isize == 2 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
        if (left_out(0, isize)) return "put off";
        start_draw();
        vkCmdDrawIndexed(cmd, count, instances, 0, base_vertex, first_instance);
        return "drawn";
    }
    const bool split_loop = convert == Convert::line_loop && indices && restart;
    // Each closed segment needs two or more indices, plus a restart between segments.
    const uint64_t closures = split_loop ? (uint64_t(count) + 1) / 3 : uint64_t(convert == Convert::line_loop);
    const uint64_t converted = convert == Convert::quads ? uint64_t(count / 4) * 6 : uint64_t(count) + closures;
    if (!converted || converted > kMostFetched / sizeof(uint32_t)) return "nothing";
    // A sequential quad draw can use a prefix of the same index data. The signed
    // base vertex restores firstVertex without changing the shader's vertex index.
    constexpr size_t kCachedQuads = 64;
    if (!indices && convert == Convert::quads && converted <= kCachedQuads * 6 &&
        uint64_t(first) + count - 1 <= INT32_MAX) {
        const size_t bytes = size_t(converted) * sizeof(uint16_t);
        if (cur_->quad_indices.size < bytes) {
            static constexpr auto pattern = [] {
                std::array<uint16_t, kCachedQuads * 6> data{};
                for (size_t q = 0; q < kCachedQuads; ++q) {
                    const auto a = uint16_t(4 * q);
                    data[6 * q + 0] = a;
                    data[6 * q + 1] = uint16_t(a + 1);
                    data[6 * q + 2] = uint16_t(a + 2);
                    data[6 * q + 3] = a;
                    data[6 * q + 4] = uint16_t(a + 2);
                    data[6 * q + 5] = uint16_t(a + 3);
                }
                return data;
            }();
            cur_->quad_indices = upload_memory(bytes, alignof(uint16_t));
            std::memcpy(cur_->quad_indices.data, pattern.data(), bytes);
            cur_->quad_indices.size = bytes;
        } else {
            ++stats_[kQuadIndicesReused];
        }
        bind_indices(cur_->quad_indices, VK_INDEX_TYPE_UINT16);
        start_draw();
        vkCmdDrawIndexed(cmd, uint32_t(converted), instances, 0, int32_t(first), first_instance);
        return "drawn";
    }
    if (recorder_ && indices) [[unlikely]] reads_guest(indices, uint64_t(count) * isize);
    // Preserve a real 0xffff vertex when the game uses a different 16-bit restart marker.
    const bool compact = indices && (isize == 1 || (isize == 2 && (!restart || draw_.restart.index == all_ones)));
    const uint32_t converted_size = compact ? sizeof(uint16_t) : sizeof(uint32_t);
    const Slice sl = upload_memory(converted * converted_size, converted_size);
    const auto index = [&](uint32_t k) -> uint32_t {
        if (!indices) return first + k;
        const uint8_t* source = indices + uint64_t(k) * isize;
        const uint32_t i = isize == 1 ? *source : isize == 2 ? ld<uint16_t>(source) : ld<uint32_t>(source);
        return restart && i == draw_.restart.index ? UINT32_MAX : i;
    };
    std::array<uint8_t, 6 * sizeof(uint32_t)> few;
    // Hidden-load detection can inspect a small indexed draw from cached CPU
    // memory. Other conversions need just the upload copy.
    const bool inspect = (tiles_ || owed_) && !pass_begun_ && indices && converted <= 6 && own();
    uint8_t* const begin = inspect ? few.data() : sl.data;
    uint8_t* out = begin;
    const auto rewrite = [&]<class Index>() {
        const auto emit = [&](uint32_t i) {
            const Index value = static_cast<Index>(i);
            std::memcpy(out, &value, sizeof value);
            out += sizeof value;
        };
        if (convert == Convert::quads) {
            for (uint32_t q = 0; q < count / 4; ++q) {
                const uint32_t a = index(4 * q), b = index(4 * q + 1), c = index(4 * q + 2), d = index(4 * q + 3);
                emit(a), emit(b), emit(c), emit(a), emit(c), emit(d);
            }
        } else if (split_loop) {
            uint32_t head = 0, length = 0;
            for (uint32_t k = 0; k < count; ++k) {
                const uint32_t value = index(k);
                if (value == UINT32_MAX) {
                    if (length >= 2) emit(head);
                    length = 0;
                } else if (length++ == 0) {
                    head = value;
                }
                emit(value);
            }
            if (length >= 2) emit(head);
        } else {
            for (uint32_t k = 0; k < count; ++k) emit(index(k));
            if (convert == Convert::line_loop) emit(index(0));
        }
    };
    if (compact) {
        rewrite.operator()<uint16_t>();
    } else {
        rewrite.operator()<uint32_t>();
    }
    const auto emitted = uint32_t((out - begin) / converted_size);
    if (compact && stats_on_) stats_[kCompactIndexBytesSaved] += uint64_t(emitted) * sizeof(uint16_t);
    if (inspect) {
        std::memcpy(sl.data, few.data(), size_t(emitted) * converted_size);
        drop_hidden_loads(*p, *found, emitted, 0, few.data(), converted_size, base_vertex);
    }
    bind_indices(sl, compact ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
    start_draw();
    vkCmdDrawIndexed(cmd, emitted, instances, 0, indices ? base_vertex : 0, first_instance);
    return "drawn";
}

void Replayer::dispatch(uint32_t x, uint32_t y, uint32_t z) {
    if (!x || !y || !z) return;
    Program* p = program(draw_.program);
    if (!p || !p->valid || !p->compute) return;
    end_pass();
    auto& uses = resolved_textures_;
    resolve_textures(*p, uses);
    prepare_textures(*p, uses, true);
    flush_barriers();
    const VkPipeline pipeline = compute_pipeline(*p);
    if (!pipeline) return;
    bind_pipeline(VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    bind_resources(*p, VK_PIPELINE_BIND_POINT_COMPUTE, uses, support_buffer(1, 1));
    // The draws before it may read what it writes over (constants in the same copy of the game's memory): a card that draws in
    // tiles, or a software one, would come to them later. Images wait by their own barriers.
    if (p->shared->compute_writes_buffer) {
        auto mb = vk<VkMemoryBarrier2>(VK_STRUCTURE_TYPE_MEMORY_BARRIER_2);
        mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT, mb.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        auto d = vk<VkDependencyInfo>(VK_STRUCTURE_TYPE_DEPENDENCY_INFO);
        d.memoryBarrierCount = 1;
        d.pMemoryBarriers = &mb;
        vkCmdPipelineBarrier2(cur_->cmd, &d);
    }
    vkCmdDispatch(cur_->cmd, x, y, z);
    ++stats_[kDispatches];
    memory_barrier();
}

// A colour clear of some channels only: a triangle over the target with that write mask, in a pass of its own.
void Replayer::masked_clear(uint32_t index, const float rgba[4], uint32_t mask) {
    if (index >= targets_.colors.size() || index >= 8 || !targets_.colors[index]) return;
    if (!begin_pass() || !(pass_format_slots_ & (1u << index))) return;
    // Like a full clear, clip against the whole attachment set before switching
    // to the one-target pipeline that can write individual color channels.
    const VkRect2D rect = clear_rect();
    if (!rect.extent.width || !rect.extent.height) return;
    const VkExtent2D extent = pass_area_.extent;
    Texture& target = *pass_textures_[index];
    const VkImageView view = pass_color_[index].imageView;
    const VkFormat format = pass_formats_[index];
    const Numeric numeric = pass_color_numeric_[index];
    const uint32_t level = pass_write_levels_[index], layer = pass_write_layers_[index];
    end_pass();
    GpuImage& img = target.gpu;
    if (stats_on_) ++stats_[kClearFormatLookupsSkipped];
    barrier(img, VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL);
    if (!draw_clear(view, format, img.samples, numeric, extent, rect, rgba, mask)) return;
    note_target_write(target, level, layer, 1);
    if (!level && !layer) mark_written(targets_.colors[index], target);
    trace_event("masked clear", targets_.colors[index]);
}

// A clear of some of the stencil's bits: vkCmdClearAttachments knows no mask, so the triangle again, writing those.
// Over what the open pass covers (the smallest of its targets).
void Replayer::masked_stencil_clear(uint32_t value, uint32_t mask) {
    const VkRect2D area = pass_area_, rect = clear_rect();
    if (!rect.extent.width || !rect.extent.height) return;
    end_pass();
    Texture* t = use_target(targets_.depth);
    if (!t || !(t->gpu.usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) return;
    const TargetExtent at = target_view(*t, targets_.views[8]);
    if (!at.view) return;
    const VkFormat format = t->gpu.format;
    VkPipeline& pipeline = clear_pipelines_[{uint32_t(format), kStencilClear, uint32_t(t->gpu.samples), 0}];
    if (!pipeline)
        pipeline = clear_pipeline_for(gpu_, clear_layout_, clear_vs_, clear_fs_[0], format, kStencilClear, t->gpu.samples, store_->cache());
    if (!pipeline) return;
    barrier(t->gpu, VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL);
    note_target_write(*t, at.level, at.layer, 1);
    auto stencil = vk<VkRenderingAttachmentInfo>(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
    stencil.imageView = at.view;
    stencil.imageLayout = VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL;
    stencil.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    stencil.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    auto ri = vk<VkRenderingInfo>(VK_STRUCTURE_TYPE_RENDERING_INFO);
    ri.renderArea = area;
    ri.layerCount = 1;
    ri.pStencilAttachment = &stencil;
    const VkCommandBuffer cmd = cur_->cmd;
    vkCmdBeginRendering(cmd, &ri);
    bind_pipeline(VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    dyn_.invalidate();
    cur_->direct_vertices = {};
    cur_->vertex_buffers = {};
    const VkViewport vp{0, 0, float(area.extent.width), float(area.extent.height), 0, 1};
    vkCmdSetViewport(cmd, 0, 1, &vp);
    vkCmdSetScissor(cmd, 0, 1, &rect);
    vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, mask);
    vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, value);
    constexpr float kUnused[4] = {};
    vkCmdPushConstants(cmd, clear_layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof kUnused, kUnused);
    vkCmdDraw(cmd, 3, 1, 0, 0);
    vkCmdEndRendering(cmd);
}

bool Replayer::draw_clear(VkImageView view, VkFormat format, VkSampleCountFlagBits samples, Numeric numeric,
                          VkExtent2D extent, VkRect2D rect, const float rgba[4], uint32_t mask) {
    const std::array<uint32_t, 4> key{uint32_t(format), mask, uint32_t(samples), uint32_t(numeric)};
    VkPipeline& pipeline = clear_pipelines_[key];
    if (!pipeline)
        pipeline = clear_pipeline_for(gpu_, clear_layout_, clear_vs_, clear_fs_[size_t(numeric)], format, mask,
                                      samples, store_->cache());
    if (!pipeline) return false;
    auto ca = vk<VkRenderingAttachmentInfo>(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
    ca.imageView = view;
    ca.imageLayout = VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL;
    ca.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    auto ri = vk<VkRenderingInfo>(VK_STRUCTURE_TYPE_RENDERING_INFO);
    ri.renderArea = {{0, 0}, extent};
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    const VkCommandBuffer cmd = cur_->cmd;
    vkCmdBeginRendering(cmd, &ri);
    bind_pipeline(VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    dyn_.invalidate();  // a pipeline with its own (fewer) dynamic states: the next draw sets them all
    cur_->direct_vertices = {};
    cur_->vertex_buffers = {};  // (the strides are one of them)
    const VkViewport vp{0, 0, float(extent.width), float(extent.height), 0, 1};
    vkCmdSetViewport(cmd, 0, 1, &vp);
    vkCmdSetScissor(cmd, 0, 1, &rect);
    vkCmdPushConstants(cmd, clear_layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, rgba);
    vkCmdDraw(cmd, 3, 1, 0, 0);
    vkCmdEndRendering(cmd);
    return true;
}

VkImageView Replayer::level_view(GpuImage& img, uint32_t level, uint32_t layer, VkFormat format) {
    if (format == VK_FORMAT_UNDEFINED) format = img.format;
    // Texture levels fit in five bits. The highest bit distinguishes attachment views from sampled views.
    const uint64_t key = (uint64_t{1} << 63) | uint64_t(format) << 37 | uint64_t(level) << 32 | layer;
    if (img.last_attachment_key == key) {
        if (stats_on_) ++stats_[kAttachmentViewsReused];
        return img.last_attachment_view;
    }
    const auto hint = img.views.lower_bound(key);
    if (hint != img.views.end() && hint->first == key) {
        img.last_attachment_key = key;
        return img.last_attachment_view = hint->second;
    }
    auto ci = vk<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
    auto usage = vk<VkImageViewUsageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO);
    if (format != img.format) {
        // The underlying UNORM image may allow storage writes. An sRGB attachment view only needs attachment usage.
        usage.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        ci.pNext = &usage;
    }
    ci.image = img.image;
    ci.viewType = img.type == VK_IMAGE_TYPE_1D ? VK_IMAGE_VIEW_TYPE_1D : VK_IMAGE_VIEW_TYPE_2D;
    ci.format = format;
    ci.subresourceRange = {img.aspect, level, 1, layer, 1};  // (a depth target's: depth and stencil)
    const VkImageView v = create_cached_view(img.views, hint, key, ci, true);
    if (!v) return VK_NULL_HANDLE;
    img.last_attachment_key = key;
    return img.last_attachment_view = v;
}

// A region of a texture level cleared: the whole of each layer's level by a transfer clear, a part (or some
// channels) by the clear triangle on a view of that level and layer.
void Replayer::clear_texture(const ClearTexture& c) {
    static int odd = 0;
    if (!(c.mask & 0xF) || !c.layers) return;
    end_pass();
    Texture* t = use_target(c.texture);
    if (!t || !(t->gpu.aspect & VK_IMAGE_ASPECT_COLOR_BIT)) return;
    GpuImage& img = t->gpu;
    if (c.level >= img.levels || c.layer >= img.layers) return;
    const uint32_t lw = std::max(img.width >> c.level, 1u), lh = std::max(img.height >> c.level, 1u);
    const int64_t x0 = std::max<int64_t>(c.rect.x, 0), y0 = std::max<int64_t>(c.rect.y, 0);
    const int64_t x1 = std::min<int64_t>(int64_t(c.rect.x) + c.rect.w, lw);
    const int64_t y1 = std::min<int64_t>(int64_t(c.rect.y) + c.rect.h, lh);
    if (x1 <= x0 || y1 <= y0) return;
    const uint32_t layers = std::min(c.layers, img.layers - c.layer);
    const bool whole = x0 == 0 && y0 == 0 && x1 == lw && y1 == lh && (c.mask & 0xF) == 0xF;
    const auto wrote = [&] {
        ++stats_[kClears];
        trace_event("clear texture", c.texture);
    };
    if (whole) {
        VkClearColorValue v;
        std::memcpy(v.uint32, c.value, sizeof c.value);  // (the image's numeric type reads the words)
        if (img.held.aspects) {
            const uint32_t cleared_layers = img.type == VK_IMAGE_TYPE_3D ? std::max(img.depth >> c.level, 1u) : layers;
            discard_held_color(img, c.level, c.layer, cleared_layers);
        }
        const bool all = img.levels == 1 && layers == img.layers;
        queue_barrier(img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, false, all);
        flush_barriers();
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, c.level, 1, c.layer, layers};
        vkCmdClearColorImage(cur_->cmd, img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &range);
        note_target_write(*t, c.level, c.layer, layers);
        if (!c.level && !c.layer) mark_written(c.texture, *t);
        wrote();
        return;
    }
    if (!(img.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) || img.type != VK_IMAGE_TYPE_2D) {
        note(odd, 5, "a partial texture clear of NVN format 0x%x: not drawable here", t->desc.nvn_format);
        return;
    }
    float rgba[4];
    for (int k = 0; k < 4; ++k) {
        if (c.kind == 1) rgba[k] = float(int32_t(c.value[k]));
        else if (c.kind == 2) rgba[k] = float(c.value[k]);
        else std::memcpy(&rgba[k], &c.value[k], 4);
    }
    const Numeric numeric = img.format == t->format.vk ? t->format.numeric : Numeric::float_;
    const VkRect2D rect{{int32_t(x0), int32_t(y0)}, {uint32_t(x1 - x0), uint32_t(y1 - y0)}};
    barrier(img, VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL);
    bool cleared = false;
    for (uint32_t l = 0; l < layers; ++l) {
        const uint32_t layer = c.layer + l;
        const VkImageView view = level_view(img, c.level, layer);
        if (!view || !draw_clear(view, img.format, img.samples, numeric, {lw, lh}, rect, rgba, c.mask & 0xF)) continue;
        note_target_write(*t, c.level, layer, 1);
        if (!c.level && !layer) mark_written(c.texture, *t);
        cleared = true;
    }
    if (cleared) wrote();
}

}  // namespace nx::render::detail
