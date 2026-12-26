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
#include <bit>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <limits>
#include <string>

#include "pipeline_key.hpp"
#include "pipeline_store.hpp"
#include "replayer.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/file.hpp"

namespace nx::render::detail {

using qilin::host::check;

namespace {

constexpr VkDeviceSize kChunk = VkDeviceSize{8} << 20;
constexpr VkBufferUsageFlags kUploadUsage =
    VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
    VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT |
    VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT;
constexpr uint32_t kDummyBinding = 16;  // vertex binding of the zero buffer: inputs no attribute feeds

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

}  // namespace

// ---- state --------------------------------------------------------------------------------------------------------

void Replayer::state(const Command& c) {
    DrawState& d = draw_;
    auto stage = [](Stage s) { return std::min<size_t>(size_t(s), 5); };
    std::visit(
        Overloaded{
            [&](const BindProgram& b) { d.program = b.program; },
            [&](const BindUniformBuffer& b) {
                if (b.index < 18) d.uniforms[stage(b.stage)][b.index] = {b.memory, b.size};
            },
            [&](const BindStorageBuffer& b) {
                if (b.index >= 16) return;
                const size_t s = stage(b.stage);
                auto& bound = d.storage[s][b.index];
                if (bound.memory == b.memory && bound.size == b.size) return;
                bound = {b.memory, b.size};
                cur_->storage_uniforms[s] = {};
            },
            [&](const UpdateUniformBuffer& u) {
                if (!u.memory || u.data.empty()) return;
                std::memcpy(u.memory, u.data.data(), u.data.size());
                // Later draws copy again what overlaps the update (the rest stays as copied).
                const uint8_t *lo = u.memory, *hi = u.memory + u.data.size();
                const std::less<const uint8_t*> before;
                std::erase_if(cur_->copied, [&](const auto& e) {
                    const Slice& slice = e.second;
                    return before(slice.source, hi) && before(lo, slice.source + slice.size);
                });
            },
            [&](const SetTexturePool& p) { d.texture_pool = p.pool; },
            [&](const SetSamplerPool& p) { d.sampler_pool = p.pool; },
            [&](const BindTexture& b) {
                if (b.index >= 32) return;
                const size_t s = stage(b.stage);
                auto& bound = d.textures[s][b.index];
                if (bound == b.handle) return;
                bound = b.handle;
                cur_->texture_uniforms[s] = {};
            },
            [&](const BindImage& b) {
                if (b.index < 8) d.images[stage(b.stage)][b.index] = b.handle;
            },
            [&](const BindVertexBuffer& b) {
                if (b.index < 16) d.vertex_buffers[b.index] = {b.memory, b.size};
            },
            [&](const SetVertexAttribs& a) { d.attribs = a.attribs; },
            [&](const SetVertexStreams& s) { d.streams = s.streams; },
            [&](const SetBlend& b) {
                if (b.target < 8) d.blend[b.target] = b;
            },
            [&](const SetColorState& s) { d.color = s; },
            [&](const SetChannelMasks& m) { d.masks = m; },
            [&](const SetDepthStencil& s) { d.depth_stencil = s; },
            [&](const SetPolygon& s) { d.polygon = s; },
            [&](const SetMultisample& s) { d.multisample = s; },
            [&](const SetBlendColor& s) { d.blend_color = s; },
            [&](const SetDepthBias& s) { d.depth_bias = s; },
            [&](const SetStencilValues& s) { d.stencil = s; },
            [&](const SetLineWidth& s) { d.line_width = s.width; },
            [&](const SetPointSize& s) { d.point_size = s.size; },
            [&](const SetDepthRange& s) { d.depth_range = s; },
            [&](const SetPrimitiveRestart& s) { d.restart = s; },
            [&](const SetDepthClamp& s) { d.depth_clamp = s.enable; },
            [&](const SetRasterizerDiscard& s) { d.rasterizer_discard = s.enable; },
            [&](const SetAlphaRef& s) { d.alpha_ref = s.ref; },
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
                    draw(dr.topology, ld<uint32_t>(a), ld<uint32_t>(a + 4), ld<uint32_t>(a + 8), ld<uint32_t>(a + 12),
                         nullptr, 0, 0);
                }
            },
            [&](const DrawIndexedIndirect& dr) {
                const uint32_t size = dr.index_type == 0 ? 1 : dr.index_type == 1 ? 2 : 4;
                for (uint32_t k = 0; dr.args && dr.indices && k < dr.draws; ++k) {
                    const uint8_t* a = dr.args + uint64_t(k) * dr.stride;
                    const uint64_t first = ld<uint32_t>(a + 8);
                    if (first * size >= dr.size) continue;
                    const uint32_t count = uint32_t(std::min<uint64_t>(ld<uint32_t>(a), (dr.size - first * size) / size));
                    draw(dr.topology, count, ld<uint32_t>(a + 4), 0, ld<uint32_t>(a + 16), dr.indices + first * size,
                         dr.index_type, ld<int32_t>(a + 12));
                }
            },
            [&](const Dispatch& dp) { dispatch(dp.x, dp.y, dp.z); },
            [&](const DispatchIndirect& dp) {
                if (dp.args) dispatch(ld<uint32_t>(dp.args), ld<uint32_t>(dp.args + 4), ld<uint32_t>(dp.args + 8));
            },
            [&](const Barrier&) {
                end_pass();
                memory_barrier();
            },
            [](const auto&) {},  // (the commands renderer.cpp replays)
        },
        c);
}

void Replayer::memory_barrier() {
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
VkRect2D Replayer::target_rect(int32_t x, int32_t y, uint32_t w, uint32_t h) const {
    const int64_t width = pass_area_.extent.width, height = pass_area_.extent.height;
    if (fsr3_redirect_ && !targets_.colors.empty() && targets_.colors[0] == fsr3_redirect_ &&
        w <= fsr3_original_.width && h <= fsr3_original_.height) {
        const int64_t source_w = fsr3_original_.width, source_h = fsr3_original_.height;
        const int64_t x1 = (int64_t(x) + w) * width / source_w, y1 = (int64_t(y) + h) * height / source_h;
        x = int32_t(int64_t(x) * width / source_w);
        y = int32_t(int64_t(y) * height / source_h);
        w = uint32_t(x1 - x);
        h = uint32_t(y1 - y);
    }
    int64_t y0 = y;
    if (inbox().window_origin.load(std::memory_order_relaxed) == 0) y0 = height - (int64_t(y) + h);
    const int64_t x0c = std::max<int64_t>(x, 0), y0c = std::max<int64_t>(y0, 0);
    const int64_t x1 = std::min<int64_t>(int64_t(x) + w, width), y1 = std::min<int64_t>(y0 + h, height);
    if (x1 <= x0c || y1 <= y0c) return {};
    return {{int32_t(x0c), int32_t(y0c)}, {uint32_t(x1 - x0c), uint32_t(y1 - y0c)}};
}

// ---- upload memory and descriptor sets ----------------------------------------------------------------------------

Slice Replayer::upload_memory(VkDeviceSize size, VkDeviceSize align) {
    Frame& f = *cur_;
    // Whole 16-byte units: a descriptor's range is the slice's size rounded up to 16 (write_buffer), which must stay
    // within the buffer (VUID-VkDescriptorBufferInfo-range-00342) at a chunk's end or in a buffer of its own.
    size = std::max<VkDeviceSize>((size + 15) / 16 * 16, 16);
    if (size > kChunk / 2) {
        f.big.push_back(spare_buffer(f.big_spare, size, kUploadUsage));
        const PoolBuffer& b = f.big.back();
        return {b.buffer, 0, size, static_cast<uint8_t*>(b.mapped), nullptr};
    }
    for (;;) {
        if (f.chunk == f.chunks.size()) f.chunks.push_back(host_buffer(kChunk, kUploadUsage));
        const VkDeviceSize next = f.chunk_used + align - 1;
        const VkDeviceSize at = std::has_single_bit(align) ? next & ~(align - 1) : next / align * align;
        if (at + size <= kChunk) {
            f.chunk_used = at + size;
            const PoolBuffer& b = f.chunks[f.chunk];
            return {b.buffer, at, size, static_cast<uint8_t*>(b.mapped) + at, nullptr};
        }
        ++f.chunk, f.chunk_used = 0;
    }
}

Slice Replayer::copy_guest(const uint8_t* memory, uint64_t size) {
    const CostScope cost(*this, kCostGuest);
    const uint64_t key = uint64_t(reinterpret_cast<uintptr_t>(memory)) * 31 ^ size;
    if (auto it = cur_->copied.find(key); it != cur_->copied.end() && it->second.source == memory &&
                                          it->second.size >= size)
        return it->second;
    Slice s = upload_memory(size, guest_copy_alignment_);
    std::memcpy(s.data, memory, size);
    s.size = size;
    s.source = memory;
    cur_->copied[key] = s;
    return s;
}

void Replayer::write_back(const Slice& copy) {
    if (!copy.source || !copy.data) return;
    for (const Frame::WriteBack& w : cur_->write_backs)
        if (w.data == copy.data) return;
    cur_->write_backs.push_back({const_cast<uint8_t*>(copy.source), copy.data, copy.size});  // (guest memory)
}

Slice Replayer::zeros() const { return {dummy_buffer_.buffer, 0, 0x10000, nullptr, nullptr}; }

VkDescriptorSet Replayer::allocate_set(VkDescriptorSetLayout layout) {
    Frame& f = *cur_;
    for (;;) {
        if (f.pool == f.pools.size()) {
            const VkDescriptorPoolSize sizes[] = {
                {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 8192},       {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2048},
                {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 8192}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1024},
                {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 512},  {VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, 512}};
            auto ci = vk<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
            ci.maxSets = 2048;
            ci.poolSizeCount = uint32_t(std::size(sizes));
            ci.pPoolSizes = sizes;
            VkDescriptorPool pool = VK_NULL_HANDLE;
            check(vkCreateDescriptorPool(gpu_.device, &ci, nullptr, &pool), "vkCreateDescriptorPool");
            f.pools.push_back(pool);
        }
        auto ai = vk<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
        ai.descriptorPool = f.pools[f.pool];
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &layout;
        VkDescriptorSet set = VK_NULL_HANDLE;
        const VkResult r = vkAllocateDescriptorSets(gpu_.device, &ai, &set);
        if (r == VK_SUCCESS) return set;
        if (r != VK_ERROR_OUT_OF_POOL_MEMORY && r != VK_ERROR_FRAGMENTED_POOL) check(r, "vkAllocateDescriptorSets");
        ++f.pool;
    }
}

// ---- resources ----------------------------------------------------------------------------------------------------

// The handle a texture or image binding reads: from the bound handles (c[2]) or the game's uniform buffer.
uint64_t Replayer::handle(Stage s, uint32_t bank, uint32_t word, uint32_t element, bool image) const {
    const size_t st = std::min<size_t>(size_t(s), 5);
    if (bank == 0xFFFFFFFF) bank = 2;  // the translator's "bound texture" slot (-1): the bound handles, c[2]
    if (bank == 2) {
        const uint32_t n = (word >= 8 ? (word - 8) / 2 : 0) + element;
        if (image) return n < 8 ? draw_.images[st][n] : 0;
        return n < 32 ? draw_.textures[st][n] : 0;
    }
    if (bank >= 3 && bank - 3 < 18) {
        const DrawState::Buffer& b = draw_.uniforms[st][bank - 3];
        const uint64_t at = (uint64_t(word) + element) * 4;
        if (b.memory && at + 4 <= b.size) return ld<uint32_t>(b.memory + at);
    }
    return 0;
}

void Replayer::resolve_textures(const Program& p, std::vector<TexUse>& uses) {
    uses.clear();
    const auto pool = texture_pools_.find(draw_.texture_pool);
    const auto spool = sampler_pools_.find(draw_.sampler_pool);
    for (const ShaderStage& st : p.stages) {
        const nx::gpu::ShaderInfo& info = *st.info;
        for (int pass = 0; pass < 2; ++pass) {
            const bool storage = pass == 1;
            for (const nx::gpu::TextureBinding& tb : storage ? info.images : info.textures)
                for (uint32_t e = 0; e < std::max(tb.array_length, 1u); ++e) {
                    TexUse u;
                    u.set = tb.set, u.binding = tb.binding, u.element = e;
                    u.sampler_type = tb.sampler_type, u.storage = storage, u.flags = tb.flags;
                    u.buffer = (tb.sampler_type & nx::gpu::kSamplerDimMask) == nx::gpu::kSamplerBuffer;
                    const uint64_t h = handle(info.stage, tb.handle_bank, tb.handle_word, e, storage);
                    const uint32_t ti = uint32_t(h & 0xFFFFF), si = uint32_t(h >> 20 & 0xFFF);
                    if (pool != texture_pools_.end() && ti < pool->second.size()) {
                        u.id = pool->second[ti].texture;
                        u.view = pool->second[ti].view;
                    }
                    if (spool != sampler_pools_.end() && si < spool->second.size()) u.sampler = &spool->second[si];
                    uses.push_back(u);
                }
        }
    }
}

bool Replayer::is_target(TextureId id) const {
    if (!id) return false;
    if (id == targets_.depth) return true;
    return std::find(targets_.colors.begin(), targets_.colors.end(), id) != targets_.colors.end();
}

// A draw sampling one of its own targets (the console reads the target's contents as they were before the draw):
// a copy of the target made now, kept per target for the next such draw. Outside a pass.
Texture* Replayer::feedback_copy(TextureId id) {
    static int failed = 0;
    Texture* t = use(id);
    if (!t || !t->gpu) return nullptr;
    GpuImage& src = t->gpu;
    Texture& copy = feedback_copies_[id];
    GpuImage& dst = copy.gpu;
    if (!dst || dst.format != src.format || dst.width != src.width || dst.height != src.height ||
        dst.depth != src.depth || dst.layers != src.layers || dst.levels != src.levels || dst.samples != src.samples) {
        retire(dst);
        const TextureDesc& d = t->desc;
        dst = make_image(src.format, src.aspect, d.dim, d.width, d.height, d.depth, src.levels, uint32_t(src.samples),
                         false);
        if (!dst || dst.levels != src.levels || dst.layers != src.layers || dst.depth != src.depth) {
            note(failed, 5, "texture %llx: no copy for a draw that samples it as a target: a stand-in instead",
                 static_cast<unsigned long long>(id));
            retire(dst);
            return nullptr;
        }
    }
    copy.desc = t->desc, copy.format = t->format, copy.drawn = true;
    barrier(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    barrier(dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    // A uint32_t image extent has at most 32 mip levels.
    std::array<VkImageCopy, std::numeric_limits<uint32_t>::digits> regions;
    for (uint32_t l = 0; l < src.levels; ++l) {
        VkImageCopy& r = regions[l];
        r = {};
        r.srcSubresource = r.dstSubresource = {src.aspect, l, 0, src.layers};
        r.extent = {std::max(src.width >> l, 1u), std::max(src.height >> l, 1u), std::max(src.depth >> l, 1u)};
    }
    vkCmdCopyImage(cur_->cmd, src.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst.image,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, src.levels, regions.data());
    ++stats_[kCopies];
    return &copy;
}

// Textures made, uploaded and in the layout the draw reads them in: outside a pass, so this may end the open one.
void Replayer::prepare_textures(std::vector<TexUse>& uses) {
    TextureId copied[9]{};  // this draw's targets copied (each once a draw)
    uint32_t ncopied = 0;
    for (TexUse& u : uses) {
        if (!u.id || u.buffer) continue;
        if (is_target(u.id) && u.storage) {  // written and read as a target in one draw: not replayed
            static int feedback = 0;
            note(feedback, 5, "a draw writes one of its own render targets as an image: a stand-in instead");
            u.id = 0;
            continue;
        }
        if (is_target(u.id)) {
            end_pass();
            Texture* c = nullptr;
            if (std::find(copied, copied + ncopied, u.id) != copied + ncopied) {
                c = &feedback_copies_[u.id];
            } else if ((c = feedback_copy(u.id)) && ncopied < 9) {
                copied[ncopied++] = u.id;
            }
            if (!c || !c->gpu) {
                u.id = 0;
                continue;
            }
            barrier(c->gpu, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            u.view_handle = sample_view(*c, u.view, u.sampler_type, false);
            u.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            continue;
        }
        const VkImageLayout want = u.storage ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        auto it = textures().find(u.id);
        Texture* t = it == textures().end() ? nullptr : &it->second;
        if (!t || !t->gpu || t->dirty || t->gpu.layout != want) {
            end_pass();
            t = use(u.id);
            if (t) barrier(t->gpu, want);
        }
        if (!t) {
            u.id = 0;
            continue;
        }
        u.view_handle = sample_view(*t, u.view, u.sampler_type, u.storage);
        if (u.storage) t->drawn = true, mark_written(u.id, *t);
        u.layout = want;
    }
}

Slice Replayer::uniform_slice(const Program& p, const ShaderStage& st, uint32_t slot) {
    const nx::gpu::ShaderInfo& info = *st.info;
    const size_t s = std::min<size_t>(size_t(info.stage), 5);
    switch (slot) {
        case 0: {  // the driver's bank: where the storage buffers' addresses would be
            const uint32_t base = p.compute ? 0x310 : 0x110 + 0x100 * uint32_t(info.stage);
            auto& cached = cur_->storage_uniforms[s];
            if (cached.slice.buffer && cached.base == base) return cached.slice;
            Slice b = upload_memory(0x800, gpu_.properties.limits.minUniformBufferOffsetAlignment);
            std::memset(b.data, 0, 0x800);
            for (uint32_t n = 0; n < 16; ++n) {
                const uint32_t at = base + 0x10 * n;
                if (at + 12 > 0x800) break;
                const auto addr = uint64_t(reinterpret_cast<uintptr_t>(draw_.storage[s][n].memory));
                const auto size = uint32_t(draw_.storage[s][n].size);
                std::memcpy(b.data + at, &addr, 8);
                std::memcpy(b.data + at + 8, &size, 4);
            }
            cached = {base, b};
            return b;
        }
        case 1:  // the program's constant data
            if (st.code && info.constant_size) return copy_guest(st.code + info.constant_offset, info.constant_size);
            return zeros();
        case 2: {  // the bound texture handles
            Slice& cached = cur_->texture_uniforms[s];
            if (cached.buffer) return cached;
            cached = upload_memory(0x200, gpu_.properties.limits.minUniformBufferOffsetAlignment);
            std::memset(cached.data, 0, 0x200);
            const auto& handles = draw_.textures[s];
            std::memcpy(cached.data + 8 * sizeof(uint32_t), handles.data(), handles.size() * sizeof(uint64_t));
            return cached;
        }
        default: {
            const DrawState::Buffer& u = draw_.uniforms[s][std::min<uint32_t>(slot - 3, 17)];
            if (!u.memory || !u.size || slot - 3 >= 18) return zeros();
            return copy_guest(u.memory, std::min<uint64_t>(u.size, gpu_.properties.limits.maxUniformBufferRange));
        }
    }
}

Slice Replayer::storage_slice(const Program& p, const nx::gpu::ShaderInfo& info, const nx::gpu::StorageBuffer& sb) {
    static int unresolved = 0;
    const size_t s = std::min<size_t>(size_t(info.stage), 5);
    const uint8_t* memory = nullptr;
    uint64_t size = 0;
    if (sb.address_bank == 0) {
        const uint32_t base = p.compute ? 0x310 : 0x110 + 0x100 * uint32_t(info.stage);
        if (sb.address_offset >= base && (sb.address_offset - base) / 0x10 < 16) {
            const DrawState::Buffer& b = draw_.storage[s][(sb.address_offset - base) / 0x10];
            memory = b.memory, size = b.size;
        } else if (p.compute && sb.address_offset >= 0x210 && sb.address_offset < 0x310) {
            // A compute program reading memory through a uniform block's address: that block, as storage.
            const uint32_t n = (sb.address_offset - 0x210) / 0x10;
            if (n < 18) memory = draw_.uniforms[s][n].memory, size = draw_.uniforms[s][n].size;
        }
    } else if (sb.address_bank >= 3 && sb.address_bank - 3 < 18) {
        const DrawState::Buffer& u = draw_.uniforms[s][sb.address_bank - 3];
        if (u.memory && uint64_t(sb.address_offset) + 12 <= u.size) {
            const auto gpu_address = ld<uint64_t>(u.memory + sb.address_offset);
            size = ld<uint32_t>(u.memory + sb.address_offset + 8);
            const auto resolve = inbox().resolve.load();
            memory = resolve ? resolve(gpu_address) : nullptr;
            if (!memory) note(unresolved, 5, "a storage buffer at GPU address %llx: not resolved",
                              static_cast<unsigned long long>(gpu_address));
        }
    }
    // Only the part reachable through the Vulkan descriptor can be read or written by this dispatch or draw.
    size = std::min<uint64_t>(size, gpu_.properties.limits.maxStorageBufferRange);
    if (!memory || !size) return zeros();
    const Slice copy = copy_guest(memory, size);
    if (sb.flags & 1) write_back(copy);
    return copy;
}

void Replayer::bind_resources(Program& p, VkPipelineBindPoint point, const std::vector<TexUse>& uses,
                              const Slice& support) {
    const CostScope cost(*this, kCostBind);
    auto& batch = point == VK_PIPELINE_BIND_POINT_GRAPHICS ? cur_->graphics_descriptors : cur_->compute_descriptors;
    auto& bindings = descriptor_bindings_;
    for (auto& set : bindings) set.clear();
    auto write_buffer = [&](uint32_t set, uint32_t binding, VkDescriptorType type, const Slice& sl, VkDeviceSize max) {
        if (set >= p.sets.size() || p.sets[set].empty()) return;
        const VkDeviceSize range = std::max<VkDeviceSize>(std::min<VkDeviceSize>((sl.size + 15) / 16 * 16, max), 16);
        bindings[set].push_back({binding, 0, type, ResourceBinding::Buffer{{sl.buffer, sl.offset, range}}});
    };
    const VkDeviceSize max_ubo = gpu_.properties.limits.maxUniformBufferRange;
    write_buffer(0, 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, support, max_ubo);  // the support buffer, every stage's
    for (const ShaderStage& st : p.stages) {
        const nx::gpu::ShaderInfo& info = *st.info;
        for (const auto& u : info.uniform_buffers)
            write_buffer(u.set, u.binding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, uniform_slice(p, st, u.slot), max_ubo);
        for (const auto& b : info.storage_buffers)
            write_buffer(b.set, b.binding, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, storage_slice(p, info, b),
                         gpu_.properties.limits.maxStorageBufferRange);
    }
    for (const TexUse& u : uses) {
        if (u.set >= p.sets.size() || p.sets[u.set].empty()) continue;
        if (u.buffer) {
            const auto type = u.storage ? VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
            bindings[u.set].push_back({u.binding, u.element, type, texel_view(u)});
        } else {
            VkImageView view = u.id ? u.view_handle : VK_NULL_HANDLE;
            VkImageLayout layout = u.layout;
            if (!view) view = dummy_view(u.sampler_type, u.storage), layout = VK_IMAGE_LAYOUT_GENERAL;
            const VkSampler samp = u.storage ? VK_NULL_HANDLE : (u.sampler ? sampler(*u.sampler) : dummy_sampler_);
            const auto type = u.storage ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            bindings[u.set].push_back({u.binding, u.element, type, ResourceBinding::Image{{samp, view, layout}}});
        }
    }

    // Writes are immutable once recorded. Changed bindings get fresh sets so earlier draws keep their inputs.
    if (batch.program_generation != p.generation) {
        batch.program_generation = p.generation;
        batch.sets = {};
        batch.bound = false;
    }
    auto& writes = descriptor_writes_;
    writes.clear();
    uint32_t changed_sets = 0;
    for (uint32_t s = 0; s < batch.sets.size(); ++s) {
        if (p.sets[s].empty() || (batch.sets[s] && batch.bindings[s] == bindings[s])) continue;
        batch.sets[s] = allocate_set(p.set_layouts[s]);
        batch.bindings[s].swap(bindings[s]);
        changed_sets |= 1u << s;
        for (const ResourceBinding& b : batch.bindings[s]) {
            auto w = vk<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
            w.dstSet = batch.sets[s];
            w.dstBinding = b.binding;
            w.dstArrayElement = b.element;
            w.descriptorCount = 1;
            w.descriptorType = b.type;
            if (const auto* buffer = std::get_if<ResourceBinding::Buffer>(&b.resource))
                w.pBufferInfo = &buffer->info;
            else if (const auto* image = std::get_if<ResourceBinding::Image>(&b.resource))
                w.pImageInfo = &image->info;
            else
                w.pTexelBufferView = &std::get<VkBufferView>(b.resource);
            writes.push_back(w);
        }
    }
    if (!writes.empty()) vkUpdateDescriptorSets(gpu_.device, uint32_t(writes.size()), writes.data(), 0, nullptr);
    const auto& sets = batch.sets;
    // Rebinding through the same pipeline layout leaves its other sets bound.
    const uint32_t to_bind = batch.bound ? changed_sets : (1u << sets.size()) - 1u;
    const auto needs_bind = [&](uint32_t s) { return sets[s] && (to_bind >> s & 1u); };
    for (uint32_t s = 0; s < sets.size();) {
        if (!needs_bind(s)) {
            ++s;
            continue;
        }
        const uint32_t first = s++;
        while (s < sets.size() && needs_bind(s)) ++s;
        vkCmdBindDescriptorSets(cur_->cmd, point, p.layout, first, s - first, &sets[first], 0, nullptr);
    }
    batch.bound = true;
}

// A buffer texture (Dim::Buffer: its texels at `memory`, `width` of them) as a view of its copy in the format the
// pool entry gives (else its own). An image buffer is written back.
VkBufferView Replayer::texel_view(const TexUse& u) {
    static int odd = 0;
    const VkBufferView stand_in = u.storage ? dummy_storage_texel_ : dummy_texel_;
    auto it = u.id ? textures().find(u.id) : textures().end();
    if (it == textures().end()) return stand_in;
    const TextureDesc& d = it->second.desc;
    if (d.dim != Dim::Buffer || !d.memory) {
        note(odd, 5, "a buffer texture binding with a texture that isn't a buffer one: zeros bound");
        return stand_in;
    }
    const HostFormat f = host_format(u.view.nvn_format ? u.view.nvn_format : d.nvn_format);
    const VkFormatProperties& fp = format_properties(gpu_.physical, f.vk);
    const VkFormatFeatureFlags need =
        u.storage ? VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT : VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT;
    if (!f.vk || !f.bytes || f.block_width != 1 || !(fp.bufferFeatures & need)) {
        note(odd, 5, "buffer texture format 0x%x: the device can't read it as one", d.nvn_format);
        return stand_in;
    }
    uint64_t size = std::min<uint64_t>(uint64_t(d.width) * f.bytes, d.storage_size ? d.storage_size : UINT64_MAX);
    size = std::min<uint64_t>(size, uint64_t(gpu_.properties.limits.maxTexelBufferElements) * f.bytes);
    size -= size % f.bytes;
    if (!size) return stand_in;
    const Slice s = copy_guest(d.memory, size);
    if (u.storage) write_back(s);
    const auto key = std::pair{reinterpret_cast<uintptr_t>(s.data), f.vk};
    auto [view, inserted] = cur_->buffer_views.try_emplace(key, VK_NULL_HANDLE);
    if (!inserted) return view->second;
    auto ci = vk<VkBufferViewCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO);
    ci.buffer = s.buffer;
    ci.format = f.vk;
    ci.offset = s.offset;
    ci.range = size;
    check(vkCreateBufferView(gpu_.device, &ci, nullptr, &view->second), "vkCreateBufferView");
    return view->second;
}

// The translator's support buffer for a viewport of w x h.
Slice Replayer::support_buffer(float w, float h, uint32_t alpha_test) {
    const std::array key{std::bit_cast<uint32_t>(w), std::bit_cast<uint32_t>(h), alpha_test};
    if (cur_->support.buffer && cur_->support_key == key) return cur_->support;

    static const auto defaults = nx::gpu::support_buffer_defaults();
    Slice s = upload_memory(nx::gpu::kSupportBufferSize, gpu_.properties.limits.minUniformBufferOffsetAlignment);
    std::memcpy(s.data, defaults.data(), defaults.size());
    std::memcpy(s.data + nx::gpu::kSupportAlphaTest, &alpha_test, sizeof alpha_test);
    const float inverse[4] = {2.0f / w, 2.0f / h, 1.0f, 0.0f}, size[4] = {w, h, 1.0f, 0.0f};
    std::memcpy(s.data + nx::gpu::kSupportViewportInverse, inverse, sizeof inverse);
    std::memcpy(s.data + nx::gpu::kSupportViewportSize, size, sizeof size);
    s.size = nx::gpu::kSupportBufferSize;
    cur_->support_key = key;
    cur_->support = s;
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
        std::fprintf(stderr, "render mark: %llx cleared to magenta before a draw\n", static_cast<unsigned long long>(id));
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
    std::fprintf(stderr, "render trace @%llu: %s into %llx\n",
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
                    const uint64_t h = handle(in.stage, tb.handle_bank, tb.handle_word, 0, false);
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
                        const SamplerDesc& sd = spool->second[sampler_index];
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
                if (!trace_directory_.empty() && !in.spirv.empty() && dumped_stages_.insert(stage_key).second) {
                    char filename[48];
                    std::snprintf(filename, sizeof filename, "%llx_stage%u.spv",
                                  static_cast<unsigned long long>(draw_.program), uint32_t(in.stage));
                    const auto path = trace_directory_ / filename;
                    const std::string_view bytes(reinterpret_cast<const char*>(in.spirv.data()), in.spirv.size_bytes());
                    if (!qilin::rt::write_file_atomically(path, bytes))
                        std::fprintf(stderr, "render trace: can't write %s\n", qilin::utf8_path(path).c_str());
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
        if (pass_has_[k]) line += " " + std::to_string(k) + ":" + std::to_string(int(pass_formats_[k]));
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
    std::fprintf(stderr, "%s\n", line.c_str());
}

const char* Replayer::draw_body(uint32_t nvn_topology, uint32_t count, uint32_t instances, uint32_t first, uint32_t first_instance,
                    const uint8_t* indices, uint32_t index_type, int32_t base_vertex) {
    static int skipped = 0, attribs_missing = 0, modes = 0;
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
    for (const ShaderStage& st : p->stages) {
        const bool fragment = st.info->stage == Stage::fragment;
        if (fragment ? gpu_.fragment_stores : gpu_.vertex_stores) continue;
        bool stores = false;
        for (const auto& sb : st.info->storage_buffers) stores = stores || (sb.flags & 1);
        for (const auto& im : st.info->images) stores = stores || (im.flags & (1u << 10));
        if (stores) {
            note(skipped, 10, "a draw whose shaders store to memory, on a device that can't outside compute: skipped");
            return (++stats_[kUnsupportedStage], "UnsupportedStage");
        }
    }
    const nx::gpu::ShaderInfo* vs = p->stage(Stage::vertex);
    if (!vs) return (++stats_[kNoVertexStage], "NoVertexStage");
    VkPrimitiveTopology vt;
    Convert convert;
    if (!topology(nvn_topology, vt, convert)) {
        note(skipped, 10, "a draw of NVN primitive %u: skipped", nvn_topology);
        return (++stats_[kUnsupportedStage], "UnsupportedStage");
    }
    const bool minus_w = inbox().depth_mode.load(std::memory_order_relaxed) == 0;

    auto& uses = resolved_textures_;
    resolve_textures(*p, uses);
    prepare_textures(uses);
    if (!begin_pass()) return (++stats_[kNoTargets], "NoTargets");

    // The viewport (whole targets when the game set none) and the scissor.
    const float tw = float(pass_area_.extent.width), th = float(pass_area_.extent.height);
    SetViewport v = viewport_set_ ? viewport_ : SetViewport{0, 0, tw, th};
    if (fsr3_redirect_ && !targets_.colors.empty() && targets_.colors[0] == fsr3_redirect_ &&
        v.w <= float(fsr3_original_.width) && v.h <= float(fsr3_original_.height)) {
        const float sx = tw / float(fsr3_original_.width), sy = th / float(fsr3_original_.height);
        v = {v.x * sx, v.y * sy, v.w * sx, v.h * sy};
    }
    if (v.w <= 0 || v.h <= 0) return (++stats_[kEmptyViewport], "EmptyViewport");
    VkViewport vp{v.x, v.y, v.w, v.h, std::clamp(draw_.depth_range.near_z, 0.0f, 1.0f),
                  std::clamp(draw_.depth_range.far_z, 0.0f, 1.0f)};
    // NVN's clip space has +y up in both window origins: y = +1 is the top of the picture, which is row 0 of the
    // texture (the display shows row 0 at the top). Vulkan's +y is down, so the viewport is flipped in both; a lower-
    // left origin also measures the viewport's y from the bottom. (The flip keeps the facing as NVN's: front_face maps
    // directly.)
    if (inbox().window_origin.load(std::memory_order_relaxed) == 0) vp.y = th - v.y, vp.height = -v.h;
    else vp.y = v.y + v.h, vp.height = -v.h;
    if (jittered_depth_ && targets_.depth == jittered_depth_ && draw_.depth_stencil.depth_test) {
        vp.x += jitter_x_;
        vp.y += jitter_y_;
    }
    const VkRect2D scissor = target_rect(scissor_.x, scissor_.y, scissor_.w, scissor_.h);
    if (!scissor.extent.width || !scissor.extent.height) return (++stats_[kEmptyScissor], "EmptyScissor");

    // The pipeline: the draw's state as the game set it (pipeline_key.hpp), as this device builds it, less what it
    // sets per draw.
    PipelineDesc desc;
    for (uint32_t k = 0; k < 8; ++k) desc.color_nvn[k] = pass_has_[k] ? pass_nvn_[k] : 0;
    desc.depth_nvn = pass_has_[8] ? pass_nvn_[8] : 0;
    desc.samples = uint32_t(pass_samples_);
    desc.topology = uint32_t(vt);
    desc.polygon_mode = draw_.polygon.mode;
    desc.alpha_to_coverage = draw_.multisample.alpha_to_coverage;
    desc.minus_w = minus_w;
    desc.logic_op_enable = draw_.color.logic_op_enable, desc.logic_op = draw_.color.logic_op;
    desc.blend_enable = draw_.color.blend_enable;
    desc.masks = draw_.masks.masks;
    for (uint32_t k = 0; k < 8; ++k) {
        const SetBlend& b = draw_.blend[k];
        desc.blend[k] = {b.src_rgb, b.dst_rgb, b.src_alpha, b.dst_alpha, b.eq_rgb, b.eq_alpha};
    }
    desc.depth_clamp = draw_.depth_clamp;
    for (uint32_t l = 0; l < 32 && l < draw_.attribs.size(); ++l) {
        const VertexAttrib& a = draw_.attribs[l];
        desc.attribs[l] = {a.nvn_format, a.stream, a.offset};
        if (a.stream < 16 && a.stream < draw_.streams.size() && draw_.streams[a.stream].divisor)
            desc.instanced |= 1u << a.stream;
    }
    TargetFormats targets;
    for (size_t k = 0; k < 9; ++k) targets.formats[k] = pass_formats_[k], targets.has[k] = pass_has_[k];
    targets.samples = pass_samples_;
    const KeyResult made = make_key(desc, targets, p->shared->content.lo, p->shared->content.hi, vs->input_mask, gpu_);
    if (made.filled) note(modes, 3, "point and line polygon modes on a device without them: drawn filled");
    if (draw_.depth_clamp && !gpu_.depth_clamp) {
        static int no_clamp = 0;
        note(no_clamp, 1, "depth clamp: the device has none; those draws clip at near and far");
    }
    if (made.bad_format) note(attribs_missing, 10, "vertex attribute format 0x%x: the device can't read it", made.bad_format);
    const uint32_t streams = made.streams;
    const bool dummy = made.dummy;
    const PipelineKey key = canonical(made.key, dyn_.caps());
    if (store_->recording()) store_->note_draw(*p->shared, desc);
    bool building = false;
    // A draw into a 3D texture's slices (a colour grading volume, made once as a course starts) waits for its
    // pipeline: skipped, or drawn with a stand-in's blending, it would leave the volume black for the whole course.
    const VkPipeline pipeline = graphics_pipeline(*p, key, building, pass_volume_);
    if (!pipeline && building) return (++stats_[kPipelineBuilding], "PipelineBuilding");
    if (!pipeline) return (++stats_[kNoPipeline], "NoPipeline");
    ++stats_[kDrawn];
    const VkCommandBuffer cmd = cur_->cmd;
    bind_pipeline(VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    // The alpha test (the fragment programs that have it read the word; 0 is ALWAYS, no test).
    const uint32_t alpha_test = nx::gpu::alpha_test_word(draw_.color.alpha_func, draw_.alpha_ref);
    bind_resources(*p, VK_PIPELINE_BIND_POINT_GRAPHICS, uses, support_buffer(v.w, v.h, alpha_test));

    // Dynamic state: only what changed since the last draw in this command buffer (dynamic_state.hpp).
    const StencilValues& sf = draw_.stencil.front;
    const StencilValues& sb = draw_.stencil.back;
    const SetDepthStencil& ds = draw_.depth_stencil;
    const bool depth = pass_has_[8];
    DynamicValues dv;
    dv.viewport = vp;
    dv.scissor = scissor;
    dv.line_width = gpu_.wide_lines ? std::clamp(draw_.line_width, 1.0f, gpu_.max_line_width) : 1.0f;
    // (A clamp needs the device's depthBiasClamp: without it 0, no clamp, the only valid value.)
    // The constant in the console's depth steps, where its 24-bit depth is a float attachment here too
    // (depth_bias_units; forced UNORM steps where the device has VK_EXT_depth_bias_control).
    const bool float_depth = depth && (pass_formats_[8] == VK_FORMAT_D32_SFLOAT || pass_formats_[8] == VK_FORMAT_D32_SFLOAT_S8_UINT);
    const uint32_t guest_bits = depth ? unorm_depth_bits(pass_nvn_[8]) : 0;
    const DepthBiasUnits bias = depth_bias_units(draw_.depth_bias.units, guest_bits, float_depth, dyn_.caps().bias_unorm);
    if (float_depth && guest_bits && !dyn_.caps().bias_unorm && !bias_fallback_told_ && draw_.depth_bias.units != 0) {
        bias_fallback_told_ = true;
        std::fprintf(stderr, "render: the depth buffer is a float one here and the device has no "
                             "VK_EXT_depth_bias_control: polygon offset is smaller than the console's nearer the camera\n");
    }
    dv.bias_constant = bias.constant, dv.bias_unorm = bias.force_unorm;
    dv.bias_clamp = gpu_.depth_bias_clamp ? draw_.depth_bias.clamp : 0.0f;
    dv.bias_slope = draw_.depth_bias.factor;
    std::memcpy(dv.blend_constants, draw_.blend_color.rgba, sizeof dv.blend_constants);
    dv.compare_mask[0] = sf.value_mask, dv.compare_mask[1] = sb.value_mask;
    dv.write_mask[0] = sf.write_mask, dv.write_mask[1] = sb.write_mask;
    dv.reference[0] = sf.ref, dv.reference[1] = sb.ref;
    dv.cull = no_cull_ ? VkCullModeFlags(VK_CULL_MODE_NONE) : cull_mode(draw_.polygon.cull);
    dv.front_face = draw_.polygon.front_face == 1 ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    dv.topology = vt;
    // Every translated vertex shader writes PointSize 1 (the shader pack's: built without the program point size),
    // so NVN's SetPointSize isn't applied: said once if the game draws points of another size.
    if (vt == VK_PRIMITIVE_TOPOLOGY_POINT_LIST && draw_.point_size != 1.0f && !point_size_told_) {
        point_size_told_ = true;
        std::fprintf(stderr, "render: points of size %g drawn 1 pixel wide (the shaders write their size)\n",
                     double(draw_.point_size));
    }
    dv.depth_test = depth && ds.depth_test;
    dv.depth_write = depth && ds.depth_test && ds.depth_write;
    dv.depth_compare = compare(ds.depth_func);
    dv.bounds_test = VK_FALSE;
    dv.stencil_test = depth && ds.stencil_test;
    for (int f = 0; f < 2; ++f) {
        const StencilFace& face = f ? ds.back : ds.front;
        dv.stencil_op[f][0] = stencil_op(face.fail), dv.stencil_op[f][1] = stencil_op(face.pass);
        dv.stencil_op[f][2] = stencil_op(face.depth_fail), dv.stencil_op[f][3] = compare(face.func);
    }
    // NVN enables the offset per polygon mode (bit 0 point, 1 line, 2 fill): the one the polygons are drawn in.
    // Only the fill bit was read, so a line or point mode's offset was never applied (and a fill-only one was).
    const bool has_mode = draw_.polygon.mode == 0 ? gpu_.point_polygons : draw_.polygon.mode == 1 && gpu_.fill_mode_non_solid;
    const unsigned offset_bit = has_mode ? draw_.polygon.mode : 2u;
    dv.bias_enable = (draw_.polygon.offset_enables >> offset_bit & 1) != 0;
    dv.discard = draw_.rasterizer_discard;
    const bool restart = draw_.restart.enable && is_strip(vt);
    dv.restart = restart;
    dynamic_from_key(made.key, dv);
    for (uint32_t s = 0; s < 16; ++s)
        if (streams >> s & 1) dv.strides[s] = s < draw_.streams.size() ? draw_.streams[s].stride : 0;
    const uint32_t recorded = dyn_.apply(cmd, dv);
    store_->count_dynamic(recorded, dyn_.commands() - recorded);

    // Vertex buffers.
    for (uint32_t s = 0; s < 16; ++s) {
        if (!(streams >> s & 1)) continue;
        const DrawState::Buffer& b = draw_.vertex_buffers[s];
        const VkDeviceSize stride = s < draw_.streams.size() ? draw_.streams[s].stride : 0;
        const uint32_t divisor = s < draw_.streams.size() ? draw_.streams[s].divisor : 0;
        Slice sl = zeros();
        if (b.memory && b.size && divisor > 1 && stride) {
            // Per n instances: the stream repeated, element first_instance + i / n at first_instance + i.
            const uint64_t have = b.size / stride, total = uint64_t(first_instance) + instances;
            sl = upload_memory(total * stride, 16);
            for (uint64_t i = 0; i < total; ++i) {
                const uint64_t from = i < first_instance ? i : first_instance + (i - first_instance) / divisor;
                if (from < have) std::memcpy(sl.data + i * stride, b.memory + from * stride, stride);
                else std::memset(sl.data + i * stride, 0, stride);
            }
        } else if (b.memory && b.size) {
            const VkDeviceSize end = (VkDeviceSize(first) + count) * stride;
            if (!indices && !divisor && end > b.size) {
                // The lighting quad requests 18 vertices from a six-vertex stream.
                // Zero-fill the excess fetches so they cannot read the next upload.
                sl = upload_memory(end, 16);
                std::memcpy(sl.data, b.memory, b.size);
                std::memset(sl.data + b.size, 0, end - b.size);
            } else {
                sl = copy_guest(b.memory, b.size);
            }
        }
        vkCmdBindVertexBuffers2(cmd, s, 1, &sl.buffer, &sl.offset, nullptr, &stride);
    }
    if (dummy) {
        const Slice z = zeros();
        const VkDeviceSize stride = 0;
        vkCmdBindVertexBuffers2(cmd, kDummyBinding, 1, &z.buffer, &z.offset, nullptr, &stride);
    }

    // Indices: the game's as they are where Vulkan takes them, else rewritten as 32-bit ones.
    const uint32_t isize = index_type == 0 ? 1 : index_type == 1 ? 2 : 4;
    const uint32_t all_ones = isize == 2 ? 0xFFFF : 0xFFFFFFFF;
    if (!indices && convert == Convert::none) {
        vkCmdDraw(cmd, count, instances, first, first_instance);
        return "drawn";
    }
    if (indices && convert == Convert::none && isize != 1 && (!restart || draw_.restart.index == all_ones)) {
        const Slice sl = copy_guest(indices, uint64_t(count) * isize);
        vkCmdBindIndexBuffer(cmd, sl.buffer, sl.offset, isize == 2 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
        vkCmdDrawIndexed(cmd, count, instances, 0, base_vertex, first_instance);
        return "drawn";
    }
    const uint64_t converted = convert == Convert::quads ? uint64_t(count / 4) * 6
                                                         : uint64_t(count) + (convert == Convert::line_loop);
    if (!converted || converted > UINT32_MAX) return "nothing";
    const Slice sl = upload_memory(converted * sizeof(uint32_t), alignof(uint32_t));
    const auto index = [&](uint32_t k) -> uint32_t {
        if (!indices) return first + k;
        const uint8_t* source = indices + uint64_t(k) * isize;
        const uint32_t i = isize == 1 ? *source : isize == 2 ? ld<uint16_t>(source) : ld<uint32_t>(source);
        return restart && i == draw_.restart.index ? UINT32_MAX : i;
    };
    uint8_t* out = sl.data;
    const auto emit = [&](uint32_t i) {
        std::memcpy(out, &i, sizeof i);
        out += sizeof i;
    };
    if (convert == Convert::quads) {
        for (uint32_t q = 0; q < count / 4; ++q) {
            const uint32_t a = index(4 * q), b = index(4 * q + 1), c = index(4 * q + 2), d = index(4 * q + 3);
            emit(a), emit(b), emit(c), emit(a), emit(c), emit(d);
        }
    } else {
        for (uint32_t k = 0; k < count; ++k) emit(index(k));
        if (convert == Convert::line_loop) emit(index(0));
    }
    vkCmdBindIndexBuffer(cmd, sl.buffer, sl.offset, VK_INDEX_TYPE_UINT32);
    vkCmdDrawIndexed(cmd, static_cast<uint32_t>(converted), instances, 0, indices ? base_vertex : 0, first_instance);
    return "drawn";
}

void Replayer::dispatch(uint32_t x, uint32_t y, uint32_t z) {
    if (!x || !y || !z) return;
    Program* p = program(draw_.program);
    if (!p || !p->valid || !p->compute) return;
    end_pass();
    auto& uses = resolved_textures_;
    resolve_textures(*p, uses);
    prepare_textures(uses);
    const VkPipeline pipeline = compute_pipeline(*p);
    if (!pipeline) return;
    bind_pipeline(VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    bind_resources(*p, VK_PIPELINE_BIND_POINT_COMPUTE, uses, support_buffer(1, 1));
    vkCmdDispatch(cur_->cmd, x, y, z);
    ++stats_[kDispatches];
    memory_barrier();
}

// A colour clear of some channels only: a triangle over the target with that write mask, in a pass of its own.
void Replayer::masked_clear(uint32_t index, const float rgba[4], uint32_t mask) {
    if (index >= targets_.colors.size() || index >= 8 || !targets_.colors[index]) return;
    end_pass();
    Texture* t = use(targets_.colors[index]);
    if (!t || !(t->gpu.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) return;
    GpuImage& img = t->gpu;
    const TargetExtent at = target_view(*t, targets_.views[index]);
    if (!at.view) return;
    pass_area_ = {{0, 0}, {at.width, at.height}};
    const VkRect2D rect = target_rect(scissor_.x, scissor_.y, scissor_.w, scissor_.h);
    if (!rect.extent.width || !rect.extent.height) return;
    const HostFormat format = host_format(at.nvn_format);
    const Numeric numeric = at.format == format.vk ? format.numeric : Numeric::float_;
    barrier(img, VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL);
    t->drawn = true;
    mark_written(targets_.colors[index], *t);
    trace_event("masked clear", targets_.colors[index]);
    draw_clear(at.view, at.format, img.samples, numeric, {at.width, at.height}, rect, rgba, mask);
}

void Replayer::draw_clear(VkImageView view, VkFormat format, VkSampleCountFlagBits samples, Numeric numeric,
                          VkExtent2D extent, VkRect2D rect, const float rgba[4], uint32_t mask) {
    const std::array<uint32_t, 4> key{uint32_t(format), mask, uint32_t(samples), uint32_t(numeric)};
    VkPipeline& pipeline = clear_pipelines_[key];
    if (!pipeline)
        pipeline = clear_pipeline_for(gpu_, clear_layout_, clear_vs_, clear_fs_[size_t(numeric)], format, mask,
                                      samples, store_->cache());
    if (!pipeline) return;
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
    const VkViewport vp{0, 0, float(extent.width), float(extent.height), 0, 1};
    vkCmdSetViewport(cmd, 0, 1, &vp);
    vkCmdSetScissor(cmd, 0, 1, &rect);
    vkCmdPushConstants(cmd, clear_layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, rgba);
    vkCmdDraw(cmd, 3, 1, 0, 0);
    vkCmdEndRendering(cmd);
}

VkImageView Replayer::level_view(GpuImage& img, uint32_t level, uint32_t layer, VkFormat format) {
    if (format == VK_FORMAT_UNDEFINED) format = img.format;
    // Texture levels fit in five bits. The highest bit distinguishes attachment views from sampled views.
    const uint64_t key = (uint64_t{1} << 63) | uint64_t(format) << 37 | uint64_t(level) << 32 | layer;
    if (auto it = img.views.find(key); it != img.views.end()) return it->second;
    auto ci = vk<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
    auto usage = vk<VkImageViewUsageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO);
    if (format != img.format) {
        // The underlying UNORM image may allow storage writes. An sRGB attachment view only needs attachment usage.
        usage.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        ci.pNext = &usage;
    }
    ci.image = img.image;
    ci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ci.format = format;
    ci.subresourceRange = {img.aspect, level, 1, layer, 1};  // (a depth target's: depth and stencil)
    VkImageView v = VK_NULL_HANDLE;
    if (vkCreateImageView(gpu_.device, &ci, nullptr, &v) != VK_SUCCESS) v = VK_NULL_HANDLE;
    img.views[key] = v;
    return v;
}

// A region of a texture level cleared: the whole of each layer's level by a transfer clear, a part (or some
// channels) by the clear triangle on a view of that level and layer.
void Replayer::clear_texture(const ClearTexture& c) {
    static int odd = 0;
    if (!(c.mask & 0xF) || !c.layers) return;
    end_pass();
    Texture* t = use(c.texture);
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
    ++stats_[kClears];
    t->drawn = true;
    if (c.level == 0 && c.layer == 0) mark_written(c.texture, *t);
    trace_event("clear texture", c.texture);
    if (whole) {
        VkClearColorValue v;
        std::memcpy(v.uint32, c.value, sizeof c.value);  // (the image's numeric type reads the words)
        barrier(img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, c.level, 1, c.layer, layers};
        vkCmdClearColorImage(cur_->cmd, img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &range);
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
    for (uint32_t l = 0; l < layers; ++l)
        if (const VkImageView view = level_view(img, c.level, c.layer + l))
            draw_clear(view, img.format, img.samples, numeric, {lw, lh}, rect, rgba, c.mask & 0xF);
}

}  // namespace nx::render::detail
