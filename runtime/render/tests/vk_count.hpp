#pragma once
// For the tests and tools: what the renderer asks of Vulkan, counted by calls of its own put in front of volk's entry points
// (the game's build knows nothing of this). What a frame's GPU work is made of, passes, targets loaded and stored, barriers,
// copies, doesn't vary with what else the computer does, as its time does.
//
// watch(): once a device is there. counts(): what the calling thread asked for since reset(). (Other threads make
// pipelines: nothing they do is counted.) With TOAD_VK_STATISTICS=1 before the device is made: also what the shaders ran for.
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "qilin/host/vulkan.hpp"

namespace vk_count {

// Before what reads it is made.
inline void set_environment(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

// Where the thread was held by the driver.
enum Held : uint32_t { kPipelines, kShaders, kMemory, kImages, kViews, kBuffers, kDescriptors, kFences, kSubmits, kHeldCount };
inline constexpr const char* kHeldNames[] = {"pipelines", "shader modules", "memory", "images",       "views",
                                             "buffers",   "descriptors",    "waits for the GPU", "submissions"};

struct Attachments {
    uint64_t loaded = 0, cleared = 0, stored = 0, passes = 0;  // times
    uint64_t loaded_bytes = 0, stored_bytes = 0;
    Attachments& operator+=(const Attachments& o) {
        loaded += o.loaded, cleared += o.cleared, stored += o.stored, passes += o.passes;
        loaded_bytes += o.loaded_bytes, stored_bytes += o.stored_bytes;
        return *this;
    }
};

struct Counts {
    uint64_t passes = 0, empty_passes = 0, draws = 0, dispatches = 0;
    uint64_t barriers = 0, image_barriers = 0;
    uint64_t pipeline_binds = 0, set_binds = 0, descriptor_writes = 0, states = 0;
    uint64_t copies = 0, copied_bytes = 0;  // (of a copy to or from a buffer, the image's side)
    uint64_t vertices = 0, fragments = 0, computed = 0;  // shader invocations
    std::map<VkFormat, Attachments> targets;
    std::array<uint64_t, kHeldCount> held{};  // calls
    std::array<double, kHeldCount> held_ms{};
    uint64_t allocated_bytes = 0;
    uint64_t unstored = 0, lost_writes = 0;  // passes whose depth isn't stored; draws and clears that wrote what theirs doesn't store,
                                             // or tested a depth it didn't load
    uint64_t unstored_colors = 0, hidden = 0;  // colour targets a pass doesn't store; not loaded because hidden by what is drawn
    Attachments all_targets() const {
        Attachments a;
        for (const auto& [_, t] : targets) a += t;
        return a;
    }
};

namespace detail {

inline thread_local Counts* mine = nullptr;  // the counting thread's
inline Counts now;
inline uint64_t draws_at_begin = 0;
// The depth and stencil state last set (all of it is dynamic), and whether the pass leaves out storing them.
struct DepthState {
    bool unstored = false, test = false, write = false, stencil = false;
    bool changes[2]{};          // front, back: an operation other than KEEP
    uint32_t mask[2]{};
    bool writes() const { return (test && write) || (stencil && ((changes[0] && mask[0]) || (changes[1] && mask[1]))); }
};
inline DepthState depth_state;
inline uint32_t colors_unstored = 0;  // of the pass going on, a bit each
inline bool masks_told = false, depth_unloaded = false;
// Of the pass going on: draws that blend or leave channels alone in one of its targets (those need what was there).
inline uint32_t blend_on = 0, masks[8]{15, 15, 15, 15, 15, 15, 15, 15}, blended_draws = 0, pass_colors = 0;
inline void drew(Counts& c) {
    ++c.draws, c.lost_writes += depth_state.unstored && depth_state.writes();
    c.lost_writes += depth_unloaded && (depth_state.test || depth_state.stencil);
    if (masks_told)
        for (uint32_t k = 0; k < 8; ++k) c.lost_writes += (colors_unstored >> k & 1) && masks[k];
    bool blends = false;
    for (uint32_t k = 0; k < std::min(pass_colors, 8u); ++k) blends = blends || (blend_on >> k & 1) || masks[k] != 15;
    blended_draws += blends;
}

struct Image {
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkExtent3D extent{};
    uint32_t samples = 1;
    VkImageUsageFlags usage = 0;
    VkImageCreateFlags flags = 0;
    uint32_t number = 0;
    uint32_t levels = 1, layers = 1;
};
struct View {
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t samples = 1;
    VkImage image = VK_NULL_HANDLE;
    uint32_t level = 0, layer = 0;
};
inline std::mutex mutex;
inline std::map<VkImage, Image> images;
inline std::map<VkImageView, View> views;

// trace(true): the passes one by one, and what is done to their targets between them, as lines of text. A pass's line ends
// with a query's answer, put in when the GPU is done: shaded pixels, and those that came through the depth test.
inline bool tracing = false;
inline VkQueryPool trace_queries[2]{};  // shader invocations, samples passed
inline constexpr uint32_t kTraced = 4096;
struct Traced {
    std::string text;
    uint32_t query = UINT32_MAX;
};
inline std::vector<Traced> traced;
inline uint32_t traced_passes = 0;
inline std::string name_of(VkImage image) {
    const std::lock_guard lock(mutex);
    const auto it = images.find(image);
    if (it == images.end()) return "?";
    const Image& i = it->second;
    return std::to_string(i.number) + ":f" + std::to_string(int(i.format)) + ":" + std::to_string(i.extent.width) + "x" +
           std::to_string(i.extent.height) + "x" + std::to_string(std::max(i.extent.depth, i.layers)) + ":l" + std::to_string(i.levels) +
           ":s" + std::to_string(i.samples) + ":u" + std::to_string(i.usage) + ":c" + std::to_string(i.flags);
}
inline void trace(std::string line) { if (tracing) traced.push_back({std::move(line), UINT32_MAX}); }

inline uint64_t texel_bits(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R8_UNORM: case VK_FORMAT_R8_SNORM: case VK_FORMAT_R8_UINT: case VK_FORMAT_S8_UINT: return 8;
        case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R8G8_SNORM: case VK_FORMAT_R16_SFLOAT: case VK_FORMAT_R16_UNORM:
        case VK_FORMAT_D16_UNORM: case VK_FORMAT_R5G6B5_UNORM_PACK16: case VK_FORMAT_B5G6R5_UNORM_PACK16: return 16;
        case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R16G16B16A16_UNORM: case VK_FORMAT_R32G32_SFLOAT:
        case VK_FORMAT_D32_SFLOAT_S8_UINT: return 64;
        case VK_FORMAT_R32G32B32A32_SFLOAT: return 128;
        case VK_FORMAT_BC1_RGB_UNORM_BLOCK: case VK_FORMAT_BC1_RGB_SRGB_BLOCK: case VK_FORMAT_BC1_RGBA_UNORM_BLOCK:
        case VK_FORMAT_BC1_RGBA_SRGB_BLOCK: case VK_FORMAT_BC4_UNORM_BLOCK: case VK_FORMAT_BC4_SNORM_BLOCK: return 4;
        case VK_FORMAT_BC2_UNORM_BLOCK: case VK_FORMAT_BC2_SRGB_BLOCK: case VK_FORMAT_BC3_UNORM_BLOCK: case VK_FORMAT_BC3_SRGB_BLOCK:
        case VK_FORMAT_BC5_UNORM_BLOCK: case VK_FORMAT_BC5_SNORM_BLOCK: case VK_FORMAT_BC6H_UFLOAT_BLOCK:
        case VK_FORMAT_BC6H_SFLOAT_BLOCK: case VK_FORMAT_BC7_UNORM_BLOCK: case VK_FORMAT_BC7_SRGB_BLOCK: return 8;
        default: return 32;
    }
}

inline uint64_t image_bytes(VkImage image, const VkExtent3D& e, uint32_t layers) {
    const std::lock_guard lock(mutex);
    const auto it = images.find(image);
    return it == images.end() ? 0 : uint64_t(e.width) * e.height * e.depth * std::max(layers, 1u) * texel_bits(it->second.format) / 8;
}

// How long the counting thread is in a call.
class Timer {
public:
    explicit Timer(Held what) : what_(what), from_(mine ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{}) {}
    ~Timer() {
        if (!mine) return;
        ++mine->held[what_];
        mine->held_ms[what_] += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from_).count();
    }
    Timer(const Timer&) = delete;
    Timer& operator=(const Timer&) = delete;

private:
    Held what_;
    std::chrono::steady_clock::time_point from_;
};

template <auto* Entry, Held What>
struct Timed;
template <class R, class... A, R(VKAPI_PTR** Entry)(A...), Held What>
struct Timed<Entry, What> {
    static inline R(VKAPI_PTR* real)(A...) = nullptr;
    static VKAPI_ATTR R VKAPI_CALL call(A... a) {
        const Timer t(What);
        return real(a...);
    }
    static void set() { if (!real) real = std::exchange(*Entry, call); }
};

// `Tell` is a function object's type: called with the call's arguments before it.
template <auto* Entry, class Tell>
struct Told;
template <class... A, void(VKAPI_PTR** Entry)(A...), class Tell>
struct Told<Entry, Tell> {
    static inline void(VKAPI_PTR* real)(A...) = nullptr;
    static VKAPI_ATTR void VKAPI_CALL call(A... a) {
        if (mine) Tell{}(*mine, a...);
        real(a...);
    }
    static void set() { if (!real) real = std::exchange(*Entry, call); }
};
template <auto* Entry, class Tell>
void tell(Tell) { Told<Entry, Tell>::set(); }

inline void attachment(Counts& c, const VkRenderingAttachmentInfo* a, const VkExtent2D& area, uint32_t layers) {
    if (!a || !a->imageView) return;
    View v;
    {
        const std::lock_guard lock(mutex);
        if (const auto it = views.find(a->imageView); it != views.end()) v = it->second;
    }
    Attachments& t = c.targets[v.format];
    const uint64_t bytes = uint64_t(area.width) * area.height * std::max(layers, 1u) * v.samples * texel_bits(v.format) / 8;
    ++t.passes;
    if (a->loadOp == VK_ATTACHMENT_LOAD_OP_LOAD) ++t.loaded, t.loaded_bytes += bytes;
    if (a->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR) ++t.cleared;
    if (a->storeOp == VK_ATTACHMENT_STORE_OP_STORE) ++t.stored, t.stored_bytes += bytes;
}

// What shaders ran for: a query over each command buffer, read when that is begun again, or by counts().
inline VkDevice device = VK_NULL_HANDLE;
inline VkQueryPool queries = VK_NULL_HANDLE;
inline constexpr uint32_t kQueries = 64;
inline std::map<VkCommandBuffer, std::pair<uint32_t, bool>> asked;  // its query, and whether an answer is due

inline void collect(std::pair<uint32_t, bool>& q) {
    if (!std::exchange(q.second, false) || !mine) return;
    uint64_t v[3]{};
    if (vkGetQueryPoolResults(device, queries, q.first, 1, sizeof v, v, sizeof v, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS)
        mine->vertices += v[0], mine->fragments += v[1], mine->computed += v[2];
}

inline PFN_vkBeginCommandBuffer real_begin = nullptr;
inline PFN_vkEndCommandBuffer real_end = nullptr;
inline VKAPI_ATTR VkResult VKAPI_CALL begin(VkCommandBuffer cmd, const VkCommandBufferBeginInfo* info) {
    const VkResult r = real_begin(cmd, info);
    if (r != VK_SUCCESS || !queries || !mine || tracing) return r;
    auto it = asked.find(cmd);
    if (it == asked.end()) {
        if (asked.size() == kQueries) return r;
        it = asked.emplace(cmd, std::pair{uint32_t(asked.size()), false}).first;
    }
    collect(it->second);
    vkCmdResetQueryPool(cmd, queries, it->second.first, 1);
    vkCmdBeginQuery(cmd, queries, it->second.first, 0);
    return r;
}
inline VKAPI_ATTR VkResult VKAPI_CALL end(VkCommandBuffer cmd) {
    if (const auto it = asked.find(cmd); queries && mine && !tracing && it != asked.end()) vkCmdEndQuery(cmd, queries, it->second.first), it->second.second = true;
    return real_end(cmd);
}

inline PFN_vkCreateImage real_image = nullptr;
inline VKAPI_ATTR VkResult VKAPI_CALL image(VkDevice d, const VkImageCreateInfo* ci, const VkAllocationCallbacks* a, VkImage* out) {
    const Timer t(kImages);
    const VkResult r = real_image(d, ci, a, out);
    if (r == VK_SUCCESS) {
        const std::lock_guard lock(mutex);
        static uint32_t number = 0;
        images[*out] = {ci->format, ci->extent, uint32_t(ci->samples), ci->usage, ci->flags, ++number, ci->mipLevels, ci->arrayLayers};
    }
    return r;
}
inline PFN_vkCreateImageView real_view = nullptr;
inline VKAPI_ATTR VkResult VKAPI_CALL view(VkDevice d, const VkImageViewCreateInfo* ci, const VkAllocationCallbacks* a, VkImageView* out) {
    const Timer t(kViews);
    const VkResult r = real_view(d, ci, a, out);
    if (r == VK_SUCCESS) {
        const std::lock_guard lock(mutex);
        const auto it = images.find(ci->image);
        views[*out] = {ci->format, it == images.end() ? 1 : it->second.samples, ci->image,
                       ci->subresourceRange.baseMipLevel, ci->subresourceRange.baseArrayLayer};
    }
    return r;
}
inline PFN_vkAllocateMemory real_memory = nullptr;
inline VKAPI_ATTR VkResult VKAPI_CALL memory(VkDevice d, const VkMemoryAllocateInfo* ai, const VkAllocationCallbacks* a, VkDeviceMemory* out) {
    const Timer t(kMemory);
    if (mine) mine->allocated_bytes += ai->allocationSize;
    return real_memory(d, ai, a, out);
}

inline void trace_begin(VkCommandBuffer cmd, const VkRenderingInfo* ri) {
    if (!tracing || traced_passes >= kTraced) return;
    Traced t;
    t.query = traced_passes++;
    const auto one = [&](const char* what, const VkRenderingAttachmentInfo* a) {
        if (!a || !a->imageView) return;
        View v;
        {
            const std::lock_guard lock(mutex);
            if (const auto it = views.find(a->imageView); it != views.end()) v = it->second;
        }
        t.text += std::string(" ") + what + "=" + name_of(v.image) + "@" + std::to_string(v.level) + "." + std::to_string(v.layer) + ":" +
                  (a->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR ? "clear" : a->loadOp == VK_ATTACHMENT_LOAD_OP_LOAD ? "load" : "none") + ":" +
                  (a->storeOp == VK_ATTACHMENT_STORE_OP_STORE ? "store" : "none");
    };
    t.text = "pass " + std::to_string(ri->renderArea.extent.width) + "x" + std::to_string(ri->renderArea.extent.height);
    for (uint32_t k = 0; k < ri->colorAttachmentCount; ++k) one("c", &ri->pColorAttachments[k]);
    one("d", ri->pDepthAttachment);
    traced.push_back(std::move(t));
    for (uint32_t k = 0; k < 2; ++k)
        vkCmdResetQueryPool(cmd, trace_queries[k], traced.back().query, 1),
            vkCmdBeginQuery(cmd, trace_queries[k], traced.back().query, 0);  // (exact counts where the driver gives them anyway: it is no test)
}

template <auto* Entry>
struct State {
    void operator()(Counts& c, auto&&...) const { ++c.states; }
    static void set() { Told<Entry, State>::set(); }
};

}  // namespace detail

// A target whose contents don't matter to the pass is given ones that show: a card of its own leaves them as they were, and
// a pixel the pass doesn't cover after all would pass for a drawn one.
inline PFN_vkCmdBeginRendering begin_rendering = nullptr;
inline VKAPI_ATTR void VKAPI_CALL begin_pass(VkCommandBuffer cmd, const VkRenderingInfo* ri) {
    std::array<VkRenderingAttachmentInfo, 8> colors{};
    VkRenderingInfo to = *ri;
    if (detail::mine && ri->colorAttachmentCount && ri->colorAttachmentCount <= colors.size()) {
        std::copy_n(ri->pColorAttachments, ri->colorAttachmentCount, colors.begin());
        for (VkRenderingAttachmentInfo& a : colors)
            if (a.imageView && a.loadOp == VK_ATTACHMENT_LOAD_OP_DONT_CARE)
                a.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, a.clearValue.color = {{1.0f, 0.0f, 1.0f, 0.5f}}, ++detail::mine->hidden;
        to.pColorAttachments = colors.data();
    }
    begin_rendering(cmd, &to);
}
// The end of a pass, after the driver has it (the queries begin and end outside of it).
inline PFN_vkCmdEndRendering end_rendering = nullptr;
inline VKAPI_ATTR void VKAPI_CALL end_pass(VkCommandBuffer cmd) {
    using namespace detail;
    end_rendering(cmd);
    if (!mine || !tracing || traced.empty()) return;
    for (size_t k = traced.size(); k-- > 0;) {
        if (traced[k].query == UINT32_MAX) continue;
        for (const VkQueryPool pool : trace_queries) vkCmdEndQuery(cmd, pool, traced[k].query);
        traced[k].text += " draws=" + std::to_string(mine->draws - draws_at_begin) + " blended=" + std::to_string(blended_draws);
        break;
    }
}
// Once the device is there and watched: from now on every pass, until trace_end() has the lines (the GPU done with all).
inline bool trace_start(bool on) {
    using namespace detail;
    if (on && !trace_queries[0])
        for (uint32_t k = 0; k < 2; ++k) {
            VkQueryPoolCreateInfo ci{};
            ci.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
            ci.queryType = k ? VK_QUERY_TYPE_OCCLUSION : VK_QUERY_TYPE_PIPELINE_STATISTICS;
            ci.queryCount = kTraced;
            if (!k) ci.pipelineStatistics = VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT;
            if (vkCreateQueryPool(device, &ci, nullptr, &trace_queries[k]) != VK_SUCCESS) return false;
        }
    traced.clear(), traced_passes = 0;
    return tracing = on;
}
inline std::vector<std::string> trace_end() {
    using namespace detail;
    tracing = false;
    std::vector<std::string> lines;
    for (Traced& t : traced) {
        if (t.query != UINT32_MAX) {
            uint64_t v[2]{};
            for (uint32_t k = 0; k < 2; ++k)
                vkGetQueryPoolResults(device, trace_queries[k], t.query, 1, sizeof v[k], &v[k], sizeof v[k], VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
            t.text += " shaded=" + std::to_string(v[0]) + " passed=" + std::to_string(v[1]);
        }
        lines.push_back(std::move(t.text));
    }
    for (VkQueryPool& p : trace_queries) vkDestroyQueryPool(device, std::exchange(p, VK_NULL_HANDLE), nullptr);
    traced.clear();
    return lines;
}

// This thread's from now on.
inline void watch(VkDevice device, bool statistics = false) {
    using namespace detail;
    mine = &now;
    detail::device = device;
    if (statistics && !queries) {
        VkQueryPoolCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
        ci.queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS;
        ci.queryCount = kQueries;
        ci.pipelineStatistics = VK_QUERY_PIPELINE_STATISTIC_VERTEX_SHADER_INVOCATIONS_BIT |
                                VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT |
                                VK_QUERY_PIPELINE_STATISTIC_COMPUTE_SHADER_INVOCATIONS_BIT;
        if (vkCreateQueryPool(device, &ci, nullptr, &queries) != VK_SUCCESS) queries = VK_NULL_HANDLE;
    }
    if (real_begin) return;
    real_begin = std::exchange(vkBeginCommandBuffer, begin), real_end = std::exchange(vkEndCommandBuffer, end);
    real_image = std::exchange(vkCreateImage, image), real_view = std::exchange(vkCreateImageView, view);
    real_memory = std::exchange(vkAllocateMemory, memory);
    Timed<&vkMapMemory, kMemory>::set();
    Timed<&vkFreeMemory, kMemory>::set();
    Timed<&vkBindImageMemory, kImages>::set();
    Timed<&vkDestroyImage, kImages>::set();
    Timed<&vkDestroyImageView, kViews>::set();
    Timed<&vkCreateBuffer, kBuffers>::set();
    Timed<&vkDestroyBuffer, kBuffers>::set();
    Timed<&vkCreateGraphicsPipelines, kPipelines>::set();
    Timed<&vkCreateComputePipelines, kPipelines>::set();
    Timed<&vkCreateShaderModule, kShaders>::set();
    Timed<&vkCreateDescriptorPool, kDescriptors>::set();
    Timed<&vkAllocateDescriptorSets, kDescriptors>::set();
    Timed<&vkWaitForFences, kFences>::set();
    Timed<&vkDeviceWaitIdle, kFences>::set();
    Timed<&vkQueueSubmit2, kSubmits>::set();
    tell<&vkUpdateDescriptorSets>([](Counts& c, VkDevice, uint32_t n, const VkWriteDescriptorSet* w, uint32_t copies, const VkCopyDescriptorSet*) {
        for (uint32_t k = 0; k < n; ++k) c.descriptor_writes += w[k].descriptorCount;
        c.descriptor_writes += copies;
    });
    begin_rendering = std::exchange(vkCmdBeginRendering, begin_pass);
    tell<&vkCmdBeginRendering>([](Counts& c, VkCommandBuffer cmd, const VkRenderingInfo* ri) {
        trace_begin(cmd, ri);
        ++c.passes;
        draws_at_begin = c.draws, blended_draws = 0, pass_colors = ri->colorAttachmentCount;
        for (uint32_t k = 0; k < ri->colorAttachmentCount; ++k) attachment(c, &ri->pColorAttachments[k], ri->renderArea.extent, ri->layerCount);
        attachment(c, ri->pDepthAttachment, ri->renderArea.extent, ri->layerCount);
        const auto unstored = [](const VkRenderingAttachmentInfo* a) { return a && a->imageView && a->storeOp != VK_ATTACHMENT_STORE_OP_STORE; };
        depth_state.unstored = unstored(ri->pDepthAttachment) || unstored(ri->pStencilAttachment);
        c.unstored += depth_state.unstored;
        depth_unloaded = ri->pDepthAttachment && ri->pDepthAttachment->imageView && ri->pDepthAttachment->loadOp == VK_ATTACHMENT_LOAD_OP_NONE_KHR;
        colors_unstored = 0;
        for (uint32_t k = 0; k < std::min(ri->colorAttachmentCount, 8u); ++k)
            if (unstored(&ri->pColorAttachments[k])) colors_unstored |= 1u << k, ++c.unstored_colors;
        // (Depth and stencil of one image are one store: counted once, as its format's texels.)
        if (ri->pStencilAttachment && (!ri->pDepthAttachment || ri->pDepthAttachment->imageView != ri->pStencilAttachment->imageView))
            attachment(c, ri->pStencilAttachment, ri->renderArea.extent, ri->layerCount);
    });
    end_rendering = std::exchange(vkCmdEndRendering, end_pass);
    tell<&vkCmdEndRendering>([](Counts& c, VkCommandBuffer) { c.empty_passes += c.draws == draws_at_begin; });
    tell<&vkCmdDraw>([](Counts& c, auto&&...) { drew(c); });
    tell<&vkCmdDrawIndexed>([](Counts& c, auto&&...) { drew(c); });
    tell<&vkCmdClearAttachments>([](Counts& c, VkCommandBuffer, uint32_t n, const VkClearAttachment* a, uint32_t, const VkClearRect*) {
        for (uint32_t k = 0; k < n; ++k)
            c.lost_writes += a[k].aspectMask != VK_IMAGE_ASPECT_COLOR_BIT ? depth_state.unstored : colors_unstored >> a[k].colorAttachment & 1;
    });
    tell<&vkCmdSetDepthTestEnable>([](Counts& c, VkCommandBuffer, VkBool32 on) { ++c.states, depth_state.test = on; });
    tell<&vkCmdSetDepthWriteEnable>([](Counts& c, VkCommandBuffer, VkBool32 on) { ++c.states, depth_state.write = on; });
    tell<&vkCmdSetStencilTestEnable>([](Counts& c, VkCommandBuffer, VkBool32 on) { ++c.states, depth_state.stencil = on; });
    tell<&vkCmdSetStencilWriteMask>([](Counts& c, VkCommandBuffer, VkStencilFaceFlags faces, uint32_t mask) {
        ++c.states;
        for (uint32_t f = 0; f < 2; ++f)
            if (faces >> f & 1) depth_state.mask[f] = mask & 0xFF;
    });
    tell<&vkCmdSetStencilOp>([](Counts& c, VkCommandBuffer, VkStencilFaceFlags faces, VkStencilOp fail, VkStencilOp pass, VkStencilOp depth_fail, VkCompareOp) {
        ++c.states;
        for (uint32_t f = 0; f < 2; ++f)
            if (faces >> f & 1) depth_state.changes[f] = fail != VK_STENCIL_OP_KEEP || pass != VK_STENCIL_OP_KEEP || depth_fail != VK_STENCIL_OP_KEEP;
    });
    tell<&vkCmdSetColorBlendEnableEXT>([](Counts& c, VkCommandBuffer, uint32_t first, uint32_t n, const VkBool32* on) {
        ++c.states;
        for (uint32_t k = 0; k < n; ++k) blend_on = (blend_on & ~(1u << (first + k))) | (on[k] ? 1u : 0u) << (first + k);
    });
    tell<&vkCmdSetColorWriteMaskEXT>([](Counts& c, VkCommandBuffer, uint32_t first, uint32_t n, const VkColorComponentFlags* mask) {
        ++c.states;
        masks_told = true;
        for (uint32_t k = 0; k < n && first + k < 8; ++k) masks[first + k] = mask[k];
    });
    tell<&vkCmdDispatch>([](Counts& c, auto&&...) { ++c.dispatches; });
    tell<&vkCmdPipelineBarrier2>([](Counts& c, VkCommandBuffer, const VkDependencyInfo* d) {
        ++c.barriers, c.image_barriers += d->imageMemoryBarrierCount;
        if (tracing)
            for (uint32_t k = 0; k < d->imageMemoryBarrierCount; ++k) {
                const VkImageMemoryBarrier2& b = d->pImageMemoryBarriers[k];
                trace("to " + name_of(b.image) + " layout " + std::to_string(int(b.oldLayout)) + ">" + std::to_string(int(b.newLayout)));
            }
    });
    tell<&vkCmdBindPipeline>([](Counts& c, auto&&...) { ++c.pipeline_binds; });
    tell<&vkCmdBindDescriptorSets>([](Counts& c, auto&&...) { ++c.set_binds; });
    tell<&vkCmdCopyImage>([](Counts& c, VkCommandBuffer, VkImage from, VkImageLayout, VkImage to, VkImageLayout, uint32_t n, const VkImageCopy* r) {
        ++c.copies;
        if (tracing) trace("copy " + name_of(from) + " to " + name_of(to));
        for (uint32_t k = 0; k < n; ++k) c.copied_bytes += image_bytes(from, r[k].extent, r[k].srcSubresource.layerCount);
    });
    tell<&vkCmdCopyBufferToImage>([](Counts& c, VkCommandBuffer, VkBuffer, VkImage to, VkImageLayout, uint32_t n, const VkBufferImageCopy* r) {
        ++c.copies;
        for (uint32_t k = 0; k < n; ++k) c.copied_bytes += image_bytes(to, r[k].imageExtent, r[k].imageSubresource.layerCount);
    });
    tell<&vkCmdCopyImageToBuffer>([](Counts& c, VkCommandBuffer, VkImage from, VkImageLayout, VkBuffer, uint32_t n, const VkBufferImageCopy* r) {
        ++c.copies;
        for (uint32_t k = 0; k < n; ++k) c.copied_bytes += image_bytes(from, r[k].imageExtent, r[k].imageSubresource.layerCount);
    });
    tell<&vkCmdBlitImage>([](Counts& c, VkCommandBuffer, VkImage, VkImageLayout, VkImage to, VkImageLayout, uint32_t n, const VkImageBlit* r, VkFilter) {
        ++c.copies;
        for (uint32_t k = 0; k < n; ++k) {
            const auto side = [&](int32_t VkOffset3D::*at) { return uint32_t(std::abs(r[k].dstOffsets[1].*at - r[k].dstOffsets[0].*at)); };
            c.copied_bytes += image_bytes(to, {side(&VkOffset3D::x), side(&VkOffset3D::y), side(&VkOffset3D::z)}, r[k].dstSubresource.layerCount);
        }
    });
    State<&vkCmdSetViewport>::set(), State<&vkCmdSetScissor>::set(), State<&vkCmdSetCullMode>::set();
    State<&vkCmdSetDepthCompareOp>::set(), State<&vkCmdSetPrimitiveTopology>::set();
    State<&vkCmdBindVertexBuffers2>::set(), State<&vkCmdBindIndexBuffer>::set(), State<&vkCmdPushConstants>::set();
}

inline void reset() { detail::now = {}; }
// `finished`: the GPU is done with all of it, so the shaders' counts are complete.
inline const Counts& counts(bool finished = false) {
    if (finished && detail::queries)
        for (auto& [_, q] : detail::asked) detail::collect(q);
    return detail::now;
}
// Before the device goes.
inline void unwatch() {
    if (detail::queries) vkDestroyQueryPool(detail::device, std::exchange(detail::queries, VK_NULL_HANDLE), nullptr);
    detail::asked.clear();
    detail::mine = nullptr;
}

}  // namespace vk_count
