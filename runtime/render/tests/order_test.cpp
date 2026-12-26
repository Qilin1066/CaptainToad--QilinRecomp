// The replay against itself: random command lists, each replayed as one list and then again with every command in a list
// of its own that the GPU has finished with before the next begins. The first way merges passes and barriers, clears at a
// pass's start, keeps descriptor sets and copies of targets; the second can do none of it. The texels must be the same. And
// once more whole, with the driver out of memory at every few of the calls that need some: still the same. Simpler lists
// (quads on whole pixels, no blending, one target) are also compared with the texels a few lines of plain code work out.
// Arguments: a seed to start at and how many. Exit 77 (skipped) where there's no Vulkan 1.3 device.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <utility>
#include <vector>

#include "nx/render/pipelines.hpp"
#include "nx/render/render.hpp"
#include "qilin/host/display.hpp"
#include "qilin/host/vulkan.hpp"
#include "vk_count.hpp"

namespace {

#include "test_spv.inc"

using namespace nx::render;

constexpr uint32_t kSize = 32, kTextures = 6, kQuads = 24, kCommands = 48, kSeeds = 30, kUploads = 3;
constexpr size_t kLook = 13;  // steps at a plain scene's end that show its stencil
constexpr uint32_t kRgba8 = 0x25, kSnorm = 0x26, kSrgb = 0x38, kDepth32f = 0x34, kDepthStencil = 0x36, kRgba32f = 0x2e;
constexpr TextureId kFirst = 0x100, kDepth = 0x200, kStencil = 0x201, kBack = 0x300, kUploaded = 0x400;
constexpr ProgramId kFlat = 1, kTextured = 2;
constexpr uint64_t kPool = 1, kSamplers = 2;

struct Shape {
    uint32_t levels, layers;
};
constexpr std::array<Shape, kTextures> kShapes{{{1, 1}, {1, 1}, {3, 1}, {1, 1}, {1, 3}, {2, 2}}};

const nx::gpu::UniformBuffer kTint[] = {{0, 22, 3, 0}};
const nx::gpu::TextureBinding kTex[] = {{2, 256, nx::gpu::kSampler2D, 0, 0xFFFFFFFFu, 8, 1, 0}};

alignas(4) const uint8_t kIndices8[] = {0, 1, 2, 0, 2, 3};
alignas(4) const uint16_t kIndices16[] = {0, 1, 2, 3, 4, 5, 6, 7};
const uint32_t kIndirect[] = {4, 1, 4, 0, 4, 2, 12, 0};

bool vulkan_13_device() {
    if (volkInitialize() != VK_SUCCESS || volkGetInstanceVersion() < VK_API_VERSION_1_3) return false;
    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
    VkInstance inst = VK_NULL_HANDLE;
    if (vkCreateInstance(&ici, nullptr, &inst) != VK_SUCCESS) return false;
    volkLoadInstance(inst);
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(inst, &n, nullptr);
    std::vector<VkPhysicalDevice> devs(n);
    vkEnumeratePhysicalDevices(inst, &n, devs.data());
    const bool ok = std::ranges::any_of(devs, [](VkPhysicalDevice d) {
        VkPhysicalDeviceProperties p{};
        vkGetPhysicalDeviceProperties(d, &p);
        return p.apiVersion >= VK_API_VERSION_1_3;
    });
    vkDestroyInstance(inst, nullptr);
    return ok;
}

void run(std::span<const Command> commands) {
    auto l = std::make_shared<CommandList>();
    l->commands.assign(commands.begin(), commands.end());
    const std::shared_ptr<const CommandList> lists[] = {l};
    submit(lists);
}

void done() {
    pump();
    finish();
}

class Random {
public:
    explicit Random(uint32_t seed) : engine_(seed) {}
    uint32_t below(uint32_t n) { return engine_() % n; }  // (the same numbers on every standard library)
    bool one_in(uint32_t n) { return below(n) == 0; }
    float unit() { return float(below(256)) / 255.0f; }

private:
    std::mt19937 engine_;
};

// The driver out of memory, now and then: every call that may say so, one in `rate` of them (0: never).
struct Refusals {
    uint32_t rate = 0, refused = 0;
    bool last = false;  // (never twice in a row: the renderer sleeps before its third try)
    std::minstd_rand random;
    bool now() {
        last = rate && !last && random() % rate == 0;
        refused += last;
        return last;
    }
} refusals;

template <auto* Entry>
struct Refusing;
template <class... A, VkResult(VKAPI_PTR** Entry)(A...)>
struct Refusing<Entry> {
    static inline VkResult(VKAPI_PTR* real)(A...) = nullptr;
    static VKAPI_ATTR VkResult VKAPI_CALL call(A... a) {
        return refusals.now() ? VK_ERROR_OUT_OF_DEVICE_MEMORY : real(a...);
    }
    static void set() { real = std::exchange(*Entry, call); }
};

// A command, or what a game does between its lists: a texture made (again) or its texels written anew.
struct Step {
    enum Kind : uint8_t { command, create, written } kind = command;
    Command what = Barrier{};
    TextureId texture = 0;
};

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324)  // Scene is padded for tint's alignment: that's what alignas asks for
#endif
struct Scene {
    std::vector<float> vertices;
    alignas(16) std::array<float, 4> tint{1, 1, 1, 1};
#ifdef _MSC_VER
#pragma warning(pop)
#endif
    std::vector<Command> start;
    std::vector<Step> steps;
};

// `plain`: only what Model knows.
Scene scene(uint32_t seed, bool plain = false) {
    Random r(seed);
    Scene s;
    // (Even steps of the target's 32: whole pixels in a viewport half as wide, too.)
    const auto place = [&] { return plain ? float(r.below(17)) / 8 - 1 : r.unit() * 2 - 1; };
    for (uint32_t q = 0; q < kQuads; ++q) {
        const float x0 = q % 4 ? place() : -1, y0 = q % 4 ? place() : -1;
        const float x1 = q % 4 ? place() : 1, y1 = q % 4 ? place() : 1, z = r.unit();
        const float c[4] = {r.unit(), r.unit(), r.unit(), r.unit()};
        const float xs[4] = {x0, x1, x1, x0}, ys[4] = {y0, y0, y1, y1};
        for (int k = 0; k < 4; ++k) s.vertices.insert(s.vertices.end(), {xs[k], ys[k], z, 1, c[0], c[1], c[2], c[3]});
    }
    const Rect whole{0, 0, kSize, kSize};
    const auto rect = [&](uint32_t size) {
        const int32_t x = int32_t(r.below(size)), y = int32_t(r.below(size));
        return Rect{x, y, 1 + r.below(size - uint32_t(x)), 1 + r.below(size - uint32_t(y))};
    };
    const auto targets = [&] {
        SetRenderTargets t;
        const uint32_t n = r.one_in(3) && !plain ? 2 : 1;
        const uint32_t first = r.below(kTextures);
        for (uint32_t k = 0; k < n; ++k) {
            const uint32_t at = (first + k) % kTextures;
            t.colors.push_back(kFirst + at);
            t.views[k] = {r.below(kShapes[at].levels), r.below(kShapes[at].layers),
                          r.one_in(4) && !plain ? kSrgb : r.one_in(8) ? kSnorm : 0};
        }
        if (!r.one_in(3)) t.depth = r.one_in(2) ? kDepth : kStencil;
        return t;
    };
    // Everything as it is at the start, whatever the scene before left.
    for (uint32_t t = 0; t < kTextures; ++t)
        for (uint32_t l = 0; l < kShapes[t].levels; ++l) {
            ClearTexture c;
            c.texture = kFirst + t, c.level = l, c.layers = kShapes[t].layers, c.rect = whole;
            const float v[4] = {r.unit(), r.unit(), r.unit(), r.unit()};
            std::memcpy(c.value, v, sizeof v);
            s.start.push_back(c);
        }
    s.start.insert(s.start.end(), {SetRenderTargets{{}, kDepth, {}}, SetScissor{whole}, ClearDepthStencil{1, true, 0, 0},
                                   SetRenderTargets{{}, kStencil, {}}, ClearDepthStencil{1, true, 0, 0xFF},
                                   SetRenderTargets{{kFirst}, kDepth, {}}, SetViewport{0, 0, kSize, kSize}, SetDepthStencil{},
                                   SetStencilValues{}, SetColorState{}, SetBlend{}, BindProgram{kFlat}, SetTexturePool{kPool},
                                   SetSamplerPool{kSamplers}, BindTexture{nx::gpu::Stage::fragment, 0, 1},
                                   SetVertexAttribs{{{kRgba32f, 0, 0}, {kRgba32f, 0, 16}}}, SetVertexStreams{{{32, 0}}}});
    const auto add = [&](const Command& c) { s.steps.push_back({Step::command, c, 0}); };
    while (s.steps.size() < kCommands) {
        switch (r.below(18)) {
            case 0: add(targets()); break;
            case 1: add(SetScissor{r.one_in(2) ? whole : rect(kSize)}); break;
            case 2:
                add(r.one_in(3) ? SetViewport{0, 0, r.one_in(4) ? 0.0f : float(kSize / 2), kSize}
                                                 : SetViewport{0, 0, kSize, kSize});
                break;
            case 3: {
                SetDepthStencil d;
                d.depth_test = !r.one_in(4), d.depth_write = r.one_in(2), d.depth_func = uint8_t(1 + r.below(8));
                d.stencil_test = r.one_in(2);
                for (StencilFace* f : {&d.front, &d.back})
                    f->fail = uint8_t(1 + r.below(8)), f->depth_fail = uint8_t(1 + r.below(8)), f->pass = uint8_t(1 + r.below(8)),
                    f->func = uint8_t(1 + r.below(8));
                if (r.one_in(3)) d.front = d.back = StencilFace{};
                add(d);
                break;
            }
            case 4: {
                SetStencilValues v;
                for (StencilValues* f : {&v.front, &v.back})
                    f->ref = r.below(4), f->value_mask = r.below(4), f->write_mask = r.one_in(3) ? 0 : 0xFF;
                add(v);
                break;
            }
            case 5:
                if (plain) break;
                add(SetColorState{r.below(4)});
                add(SetBlend{r.below(2), 5, 6, 2, 1, 1, 1});
                break;
            case 6: add(ClearColor{r.below(2), {r.unit(), r.unit(), r.unit(), r.unit()}, r.one_in(3) ? r.below(16) : 0xF}); break;
            case 7: add(ClearDepthStencil{r.unit(), !r.one_in(4), r.below(4), r.one_in(2) ? 0xFFu : r.below(4)}); break;
            case 8:  // (a target made again is zeros, a texture its memory's texels)
                s.steps.push_back({r.one_in(3) ? Step::create : Step::written, Barrier{},
                                   r.one_in(3) ? kFirst + r.below(kTextures) : kUploaded + r.below(kUploads)});
                break;
            case 9: {
                add(BindProgram{kFlat});
                const uint32_t q = r.below(kQuads - 1);
                switch (plain ? r.below(2) : r.below(4)) {
                    case 0: add(DrawIndexed{4, 0, sizeof kIndices8, kIndices8, int32_t(q * 4), 6, 0, 1}); break;
                    case 1: add(DrawIndexed{7, 1, sizeof kIndices16, reinterpret_cast<const uint8_t*>(kIndices16), int32_t(q * 4), 8, 0, 1}); break;
                    case 2: add(Draw{2, q * 4, 4, 0, 1}); break;
                    default: add(DrawIndirect{7, reinterpret_cast<const uint8_t*>(kIndirect), 2, 16}); break;
                }
                break;
            }
            case 15:
            case 16:
                add(BindProgram{kFlat});
                add(Draw{7, r.below(kQuads) * 4, 4, 0, 1});
                break;
            case 10:
            case 11:
            case 12:
                add(BindTexture{nx::gpu::Stage::fragment, 0, plain ? r.below(2) * 2 * kTextures + r.below(kTextures)
                                                                            : r.below(3 * kTextures + 2 + kUploads) | r.below(4) << 20});
                add(BindProgram{kTextured});
                add(Draw{7, r.below(kQuads) * 4, 4, 0, 1});
                break;
            case 13: {
                const uint32_t from = r.below(kTextures), to = r.below(kTextures);
                if (from == to) break;  // (texels over themselves have no order)
                const uint32_t sl = r.below(kShapes[from].levels), dl = r.below(kShapes[to].levels);
                const uint32_t size = kSize >> std::max(sl, dl);
                Rect a = r.one_in(2) ? Rect{0, 0, size, size} : rect(size);
                const Rect b{int32_t(r.below(size - a.w + 1)), int32_t(r.below(size - a.h + 1)), a.w, a.h};
                add(CopyTexture{kFirst + from, kFirst + to, sl, dl, a, b, r.below(kShapes[from].layers), 1,
                                                 r.below(kShapes[to].layers), 1, 0});
                break;
            }
            default: {
                const uint32_t at = r.below(kTextures);
                ClearTexture c;
                c.texture = kFirst + at, c.level = r.below(kShapes[at].levels), c.layer = r.below(kShapes[at].layers);
                c.rect = r.one_in(2) ? whole : rect(kSize >> c.level);
                const float v[4] = {r.unit(), r.unit(), r.unit(), r.unit()};
                std::memcpy(c.value, v, sizeof v);
                c.mask = r.one_in(3) ? 1 + r.below(15) : 0xF;
                add(c);
                break;
            }
        }
    }
    if (plain) {  // what the stencil's two lowest bits came to, seen: one whole quad's colour for each value
        SetDepthStencil d;
        d.depth_test = false, d.stencil_test = true;
        d.front = d.back = StencilFace{1, 1, 1, 3};
        for (const Command& c : {Command{SetRenderTargets{{kFirst}, kStencil, {}}}, Command{SetViewport{0, 0, kSize, kSize}}, Command{SetScissor{whole}},
                                 Command{BindProgram{kFlat}}, Command{d}})
            add(c);
        for (uint32_t v = 0; v < 4; ++v) {
            SetStencilValues values;
            values.front = values.back = {v, 3, 0};
            add(values);
            add(Draw{7, v * 16, 4, 0, 1});
        }
    }
    return s;
}

// What a plain scene's commands come to, worked out texel by texel.
class Model {
public:
    explicit Model(const Scene& s) : scene_(s) {
        for (uint32_t t = 0; t < kTextures; ++t) clear_all(t);
        for (const Command& c : s.start) std::visit([&](const auto& x) { apply(x); }, c);
        for (const Step& step : s.steps) {
            if (step.kind == Step::command) std::visit([&](const auto& x) { apply(x); }, step.what);
            else if (step.kind == Step::create && step.texture < kFirst + kTextures) clear_all(uint32_t(step.texture - kFirst));
        }
    }
    // As texels() reads them, but for the depth textures' green, blue and alpha.
    bool same(const std::vector<uint8_t>& seen) const {
        size_t at = 0;
        const auto near = [](int a, int b) { return std::abs(a - b) <= 2; };
        for (uint32_t t = 0; t < kTextures; ++t)
            for (uint32_t level = 0; level < kShapes[t].levels; ++level)
                for (uint32_t layer = 0; layer < kShapes[t].layers; ++layer, at += kBytes)
                    for (uint32_t y = 0; y < kSize >> level; ++y)
                        for (uint32_t x = 0; x < (kSize >> level) * 4; ++x)
                            if (!near(seen[at + y * kSize * 4 + x], texel(t, level, layer, x / 4, y)[x % 4])) return false;
        for (const Depth& d : depth_) {
            for (uint32_t y = 0; y < kSize; ++y)
                for (uint32_t x = 0; x < kSize; ++x)
                    if (!near(seen[at + (y * kSize + x) * 4], int(d.depth[y * kSize + x / 2] * 255 + 0.5f))) return false;
            at += kBytes;
        }
        return true;
    }

private:
    static constexpr size_t kBytes = size_t(kSize) * kSize * 4;
    using Texel = std::array<uint8_t, 4>;
    struct Depth {
        std::array<float, kSize * kSize> depth{};
        std::array<uint8_t, kSize * kSize> stencil{};
    };
    const Scene& scene_;
    std::array<std::array<std::array<std::array<Texel, kSize * kSize>, 3>, 3>, kTextures> colour_{};
    std::array<Depth, 2> depth_{};
    SetRenderTargets targets_;
    SetViewport view_;
    Rect scissor_;
    SetDepthStencil state_;
    SetStencilValues values_;
    bool textured_ = false;
    uint32_t sampled_ = 0;

    Texel& texel(uint32_t t, uint32_t level, uint32_t layer, uint32_t x, uint32_t y) { return colour_[t][level][layer][y * kSize + x]; }
    const Texel& texel(uint32_t t, uint32_t level, uint32_t layer, uint32_t x, uint32_t y) const { return colour_[t][level][layer][y * kSize + x]; }
    void clear_all(uint32_t t) {
        for (auto& level : colour_[t])
            for (auto& layer : level) layer.fill(Texel{});
    }
    static Texel stored(const std::array<float, 4>& v, uint32_t format) {
        Texel out;
        for (size_t k = 0; k < 4; ++k)
            out[k] = format == kSnorm ? uint8_t(int(std::lround(std::clamp(v[k], -1.0f, 1.0f) * 127.0f)))
                                      : uint8_t(std::clamp(v[k], 0.0f, 1.0f) * 255.0f + 0.5f);
        return out;
    }
    static void put(Texel& to, const Texel& from, uint32_t mask) {
        for (size_t k = 0; k < 4; ++k)
            if (mask >> k & 1) to[k] = from[k];
    }
    static bool compares(uint32_t func, float a, float b) {  // NVN: NEVER 1, LESS, EQUAL, LEQUAL, GREATER, NOTEQUAL, GEQUAL, ALWAYS
        const uint32_t which = a < b ? 1 : a == b ? 2 : 4;
        return ((func - 1) & which) != 0;
    }
    static uint8_t changed(uint32_t op, uint8_t old, uint32_t ref) {
        switch (op) {
            case 2: return 0;
            case 3: return uint8_t(ref);
            case 4: return old == 255 ? old : uint8_t(old + 1);
            case 5: return old ? uint8_t(old - 1) : old;
            case 6: return uint8_t(~old);
            case 7: return uint8_t(old + 1);
            case 8: return uint8_t(old - 1);
            default: return old;
        }
    }
    // The pixels of `f(x, y)` a pass touches: the target's, within the scissor.
    template <class F>
    void each(F f) const {
        const uint32_t size = targets_.colors.empty() ? kSize : kSize >> targets_.views[0].level;
        for (uint32_t y = uint32_t(scissor_.y); y < std::min(size, uint32_t(scissor_.y) + scissor_.h); ++y)
            for (uint32_t x = uint32_t(scissor_.x); x < std::min(size, uint32_t(scissor_.x) + scissor_.w); ++x) f(x, y);
    }
    Texel* target(uint32_t x, uint32_t y) {
        return targets_.colors.empty() ? nullptr
                                       : &texel(uint32_t(targets_.colors[0] - kFirst), targets_.views[0].level, targets_.views[0].layer, x, y);
    }
    Depth* depth() { return targets_.depth ? &depth_[targets_.depth - kDepth] : nullptr; }

    template <class T>
    void apply(const Boxed<T>& c) {
        apply(*c);
    }
    template <class T>
    void apply(const T&) {}  // (nothing in a plain scene, or its only value)
    void apply(const SetRenderTargets& c) { targets_ = c; }
    void apply(const SetViewport& c) { view_ = c; }
    void apply(const SetScissor& c) { scissor_ = c.rect; }
    void apply(const SetDepthStencil& c) { state_ = c; }
    void apply(const SetStencilValues& c) { values_ = c; }
    void apply(const BindProgram& c) { textured_ = c.program == kTextured; }
    void apply(const BindTexture& c) { sampled_ = uint32_t(c.handle); }
    void apply(const ClearColor& c) {
        if (c.index || targets_.colors.empty()) return;
        const Texel v = stored({c.rgba[0], c.rgba[1], c.rgba[2], c.rgba[3]}, targets_.views[0].nvn_format);
        each([&](uint32_t x, uint32_t y) { put(*target(x, y), v, c.mask); });
    }
    void apply(const ClearDepthStencil& c) {
        Depth* const d = depth();
        if (!d) return;
        each([&](uint32_t x, uint32_t y) {
            if (c.clear_depth) d->depth[y * kSize + x] = c.depth;
            uint8_t& s = d->stencil[y * kSize + x];
            s = uint8_t((s & ~c.stencil_mask) | (c.stencil & c.stencil_mask));
        });
    }
    void apply(const ClearTexture& c) {
        std::array<float, 4> v;
        std::memcpy(v.data(), c.value, sizeof v);
        const uint32_t size = kSize >> c.level, t = uint32_t(c.texture - kFirst);
        for (uint32_t layer = c.layer; layer < std::min(c.layer + c.layers, kShapes[t].layers); ++layer)
            for (uint32_t y = uint32_t(c.rect.y); y < std::min(size, uint32_t(c.rect.y) + c.rect.h); ++y)
                for (uint32_t x = uint32_t(c.rect.x); x < std::min(size, uint32_t(c.rect.x) + c.rect.w); ++x)
                    put(texel(t, c.level, layer, x, y), stored(v, kRgba8), c.mask);
    }
    void apply(const CopyTexture& c) {
        for (uint32_t y = 0; y < c.src_rect.h; ++y)
            for (uint32_t x = 0; x < c.src_rect.w; ++x)
                texel(uint32_t(c.dst - kFirst), c.dst_level, c.dst_z, uint32_t(c.dst_rect.x) + x, uint32_t(c.dst_rect.y) + y) =
                    texel(uint32_t(c.src - kFirst), c.src_level, c.src_z, uint32_t(c.src_rect.x) + x, uint32_t(c.src_rect.y) + y);
    }
    void apply(const Draw& c) {
        for (uint32_t q = c.first / 4; q < (c.first + c.count) / 4; ++q) quad(q);
    }
    void apply(const DrawIndexed& c) {
        for (uint32_t q = 0; q < (c.topology == 4 ? 1 : c.count / 4); ++q) quad(uint32_t(c.base_vertex) / 4 + q);
    }

    void quad(uint32_t q) {
        const float* const v = scene_.vertices.data() + size_t(q) * 32;  // (corners 0 and 2 are opposite ones)
        const float x0 = view_.x + (v[0] + 1) / 2 * view_.w, x1 = view_.x + (v[16] + 1) / 2 * view_.w;
        const float y0 = view_.y + (1 - v[1]) / 2 * view_.h, y1 = view_.y + (1 - v[17]) / 2 * view_.h, z = v[2];
        const bool front = (v[0] < v[16]) == (v[1] < v[17]);  // counterclockwise with y up
        const StencilFace& face = front ? state_.front : state_.back;
        const StencilValues& values = front ? values_.front : values_.back;
        const uint32_t format = targets_.views[0].nvn_format;
        const auto before = textured_ ? std::make_unique<std::array<Texel, kSize * kSize>>() : nullptr;
        const uint32_t t = sampled_ % kTextures;
        if (before) *before = colour_[t][0][kShapes[t].layers - 1];  // (as it was before the draw)
        each([&](uint32_t x, uint32_t y) {
            const float px = float(x) + 0.5f, py = float(y) + 0.5f;
            if (px < std::min(x0, x1) || px > std::max(x0, x1) || py < std::min(y0, y1) || py > std::max(y0, y1)) return;
            if (Depth* const d = depth()) {
                float& old = d->depth[y * kSize + x];
                uint8_t& stencil = d->stencil[y * kSize + x];
                const bool has_stencil = targets_.depth == kStencil && state_.stencil_test;
                const auto change = [&](uint32_t op) {
                    if (!has_stencil) return;
                    const uint8_t next = changed(op, stencil, values.ref);
                    stencil = uint8_t((stencil & ~values.write_mask) | (next & values.write_mask));
                };
                if (has_stencil && !compares(face.func, float(values.ref & values.value_mask), float(stencil & values.value_mask)))
                    return change(face.fail);
                if (state_.depth_test && !compares(state_.depth_func, z, old)) return change(face.depth_fail);
                change(face.pass);
                if (state_.depth_test && state_.depth_write) old = z;
            }
            Texel* const to = target(x, y);
            if (!to) return;
            std::array<float, 4> colour{v[4], v[5], v[6], v[7]};
            if (before) {
                const Texel& from = (*before)[y * kSize + x / 2];  // (the shader samples across 64 x 32 pixels)
                for (size_t k = 0; k < 4; ++k)
                    colour[k] = sampled_ >= 2 * kTextures ? std::max(float(int8_t(from[k])) / 127.0f, -1.0f) : float(from[k]) / 255.0f;
            }
            *to = stored(colour, format);
        });
    }
};

// Every level and layer of the colour textures, and the two depth textures as a shader sees them, one under another.
std::vector<uint8_t> texels(std::vector<uint8_t>& back) {
    std::vector<uint8_t> all;
    const auto take = [&](std::vector<Command> commands) {
        std::ranges::fill(back, uint8_t{0});
        run(commands);
        done();
        all.insert(all.end(), back.begin(), back.end());
    };
    for (uint32_t t = 0; t < kTextures; ++t)
        for (uint32_t level = 0; level < kShapes[t].levels; ++level)
            for (uint32_t layer = 0; layer < kShapes[t].layers; ++layer) {
                const Rect r{0, 0, kSize >> level, kSize >> level};
                take({CopyTexture{kFirst + t, kBack, level, 0, r, r, layer, 1, 0, 1, 0}});
            }
    for (uint32_t d = 0; d < 2; ++d)
        take({SetRenderTargets{{kBack}, 0, {}}, SetViewport{0, 0, kSize, kSize}, SetScissor{{0, 0, kSize, kSize}}, SetDepthStencil{},
              SetColorState{}, BindProgram{kTextured}, BindTexture{nx::gpu::Stage::fragment, 0, 3 * kTextures + d}, Draw{7, 0, 4, 0, 1}});
    return all;
}

}  // namespace

int main(int argc, char** argv) {
    if (!vulkan_13_device()) {
        std::puts("order_test: no Vulkan 1.3 device, skipped");
        return 77;
    }
    vk_count::set_environment("TOAD_RENDER_TILES", "1");  // (as on a phone: a depth left as it was isn't stored)
    qilin::host::Display::Options options;
    options.headless = true;
    options.width = options.height = kSize;
    qilin::host::Display display(options);
    PipelineOptions pipelines;
    pipelines.missing = MissingPipeline::wait;
    pipelines.progress_bar = false;
    set_pipeline_options(pipelines);
    attach(display);
    vk_count::watch(display.gpu().device);
    set_window_origin(1);
    set_depth_mode(1);

    static const nx::gpu::ShaderInfo vs = [] {
        nx::gpu::ShaderInfo i;
        i.stage = nx::gpu::Stage::vertex, i.spirv = kFlatVert, i.input_mask = 3;
        return i;
    }();
    static const nx::gpu::ShaderInfo flat = [] {
        nx::gpu::ShaderInfo i;
        i.stage = nx::gpu::Stage::fragment, i.spirv = kFlatFrag, i.uniform_buffers = kTint, i.fragment_output_map = 0xF;
        return i;
    }();
    static const nx::gpu::ShaderInfo textured = [] {
        nx::gpu::ShaderInfo i;
        i.stage = nx::gpu::Stage::fragment, i.spirv = kTexturedFrag, i.textures = kTex, i.fragment_output_map = 0xF;
        return i;
    }();
    const ShaderStage flat_stages[] = {{&vs, nullptr}, {&flat, nullptr}}, textured_stages[] = {{&vs, nullptr}, {&textured, nullptr}};
    create_program(kFlat, flat_stages);
    create_program(kTextured, textured_stages);
    const auto target = [](uint32_t format, Shape shape) {
        TextureDesc d;
        d.nvn_format = format, d.width = d.height = kSize, d.levels = shape.levels, d.depth = shape.layers;
        d.dim = shape.layers > 1 ? Dim::D2Array : Dim::D2;
        d.render_target = true;
        return d;
    };
    // (Pool entries: each texture as it is, as sRGB and as SNORM; then the depth textures; then those with texels in memory,
    // in rows and in blocks.)
    for (uint32_t t = 0; t < kTextures; ++t) {
        create_texture(kFirst + t, target(kRgba8, kShapes[t]));
        uint32_t at = t;
        for (const uint32_t format : {kRgba8, kSrgb, kSnorm}) {
            TextureView v;
            v.nvn_format = format, v.base_layer = kShapes[t].layers - 1, v.layers = 1;
            register_texture(kPool, at, kFirst + t, v);
            at += kTextures;
        }
    }
    create_texture(kDepth, target(kDepth32f, {1, 1}));
    create_texture(kStencil, target(kDepthStencil, {1, 1}));
    register_texture(kPool, 3 * kTextures, kDepth, {});
    register_texture(kPool, 3 * kTextures + 1, kStencil, {});
    register_sampler(kSamplers, 0, SamplerDesc{});
    for (uint32_t level = 0; level < 3; ++level) {  // (one level each: a target's other levels are read in place)
        SamplerDesc one;
        one.min_filter = 2, one.min_lod = one.max_lod = float(level);
        register_sampler(kSamplers, 1 + level, one);
    }
    std::vector<uint8_t> back(size_t(kSize) * kSize * 4);
    TextureDesc visible = target(kRgba8, {1, 1});
    visible.memory = back.data(), visible.storage_size = back.size(), visible.stride = kSize * 4, visible.cpu_visible = true;
    create_texture(kBack, visible);
    std::vector<uint8_t> memory(size_t(kSize) * kSize * 4);
    std::minstd_rand noise(7);
    for (uint8_t& b : memory) b = uint8_t(noise() >> 8);
    std::array<TextureDesc, kUploads> uploaded;
    for (uint32_t t = 0; t < kUploads; ++t) {
        TextureDesc& d = uploaded[t];
        d.nvn_format = kRgba8, d.width = d.height = kSize, d.memory = memory.data(), d.storage_size = memory.size();
        if (t == 0) d.stride = kSize * 4;
        else d.block_height_log2 = t;
        create_texture(kUploaded + t, d);
        register_texture(kPool, 3 * kTextures + 2 + t, kUploaded + t, {});
    }
    const auto replay = [&](const Scene& s, bool whole) {
        std::vector<Command> together;
        const auto hand_over = [&] {
            if (!together.empty()) run(together);
            together.clear();
        };
        for (const Step& step : s.steps) {
            if (step.kind == Step::command) {
                together.push_back(step.what);
            } else {
                hand_over();
                if (step.kind == Step::written) texture_written(step.texture);
                else if (step.texture >= kUploaded) create_texture(step.texture, uploaded[step.texture - kUploaded]);
                else create_texture(step.texture, target(kRgba8, kShapes[step.texture - kFirst]));
            }
            if (!whole) hand_over(), done();
        }
        hand_over();
        done();
    };
    Refusing<&vkAllocateMemory>::set();
    Refusing<&vkCreateBuffer>::set();
    Refusing<&vkCreateImage>::set();
    Refusing<&vkCreateImageView>::set();
    Refusing<&vkCreateBufferView>::set();
    Refusing<&vkCreateSampler>::set();
    Refusing<&vkCreateDescriptorPool>::set();
    Refusing<&vkAllocateDescriptorSets>::set();

    const uint32_t from = argc > 1 ? uint32_t(std::strtoul(argv[1], nullptr, 10)) : 1;
    const uint32_t count = argc > 2 ? uint32_t(std::strtoul(argv[2], nullptr, 10)) : kSeeds;
    int failures = 0;
    bool drew = false;
    for (uint32_t seed = from; seed < from + count && failures < 5; ++seed) {
        const Scene s = scene(seed);
        std::vector<Command> start = s.start;
        start.push_back(BindVertexBuffer{0, reinterpret_cast<const uint8_t*>(s.vertices.data()), s.vertices.size() * sizeof(float)});
        start.push_back(BindUniformBuffer{nx::gpu::Stage::fragment, 0, reinterpret_cast<const uint8_t*>(s.tint.data()), sizeof s.tint});
        const auto begin = [&] {
            run(start);
            done();
        };
        begin();
        replay(s, true);
        const auto together = texels(back);
        begin();
        replay(s, false);
        const auto apart = texels(back);
        // (Everything made again, so that there is something to ask memory for.)
        for (uint32_t t = 0; t < kTextures; ++t) create_texture(kFirst + t, target(kRgba8, kShapes[t]));
        for (uint32_t t = 0; t < kUploads; ++t) create_texture(kUploaded + t, uploaded[t]);
        refusals.random.seed(seed);
        refusals.rate = 3;
        begin();
        replay(s, true);
        refusals.rate = 0;
        if (texels(back) != together) {
            std::printf("order_test: seed %u: other texels where memory runs out now and then\n", seed);
            ++failures;
        }
        const Scene simple = scene(seed, true);
        const auto first = [&] {
            std::vector<Command> commands = simple.start;
            commands.push_back(BindVertexBuffer{0, reinterpret_cast<const uint8_t*>(simple.vertices.data()), simple.vertices.size() * sizeof(float)});
            commands.push_back(BindUniformBuffer{nx::gpu::Stage::fragment, 0, reinterpret_cast<const uint8_t*>(simple.tint.data()), sizeof simple.tint});
            return commands;
        };
        run(first());
        replay(simple, true);
        if (!std::make_unique<Model>(simple)->same(texels(back))) {
            // The shortest beginning of it that isn't names the command at fault.
            // (Each beginning with the look at the stencil after it, which every plain scene ends with.)
            Scene part = simple;
            size_t length = 0;
            for (bool right = true; right && length < simple.steps.size() - kLook; ++length) {
                part.steps.assign(simple.steps.begin(), simple.steps.begin() + ptrdiff_t(length) + 1);
                part.steps.insert(part.steps.end(), simple.steps.end() - ptrdiff_t(kLook), simple.steps.end());
                run(first());
                replay(part, true);
                right = std::make_unique<Model>(part)->same(texels(back));
            }
            std::printf("order_test: seed %u: a plain scene isn't what it should be from command %zu on (kind %zu of Command)\n", seed, length,
                        length && simple.steps[length - 1].kind == Step::command ? simple.steps[length - 1].what.index() : std::variant_size_v<Command>);
            ++failures;
        }
        drew |= std::ranges::adjacent_find(together, std::not_equal_to{}) != together.end();
        if (together != apart) {
            const size_t at = size_t(std::ranges::mismatch(together, apart).in1 - together.begin());
            std::printf("order_test: seed %u: the list and its commands one at a time differ (picture %zu, byte %zu: %u, %u)\n", seed,
                        at / back.size(), at % back.size(), unsigned(together[at]), unsigned(apart[at]));
            ++failures;
        }
    }
    // (A card that stores it all the same would hide it.)
    if (const auto lost = vk_count::counts().lost_writes)
        std::printf("order_test: %llu writes of a target that their pass doesn't store\n", static_cast<unsigned long long>(lost)), ++failures;
    if (from == 1 && count == kSeeds && !vk_count::counts().unstored) std::puts("order_test: no pass left out storing its depth"), ++failures;
    if (from == 1 && count == kSeeds && !vk_count::counts().hidden) std::puts("order_test: no pass left out loading what is hidden"), ++failures;
    vk_count::unwatch();
    detach();
    if (!drew) std::puts("order_test: nothing was drawn"), ++failures;
    if (refusals.refused < count) std::printf("order_test: memory was refused %u times only\n", refusals.refused), ++failures;
    if (failures) return 1;
    std::puts("order_test: all passed");
    return 0;
}
