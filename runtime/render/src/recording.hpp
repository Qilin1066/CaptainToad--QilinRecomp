#pragma once
// A recording of what the renderer replays: some frames' work (command lists, textures, programs, pools) with the guest
// memory it read, in one file (recorder.cpp writes it, tests/replay_bench.cpp plays it without the game).
//
// TOAD_RENDER_RECORD=<file>@<present>:<frames>[:<MiB at most>]: written from that present on. The file holds parts of the
// game (its textures, meshes and shaders): it is for the machine it was made on, never to be passed on.
//
// The file: a Head, then events (a byte, its kind, and what it says). Commands and descriptions are stored as this build
// lays them out: the head's `layout` tells one build's file from another's. Memory is stored by pages, each content once.
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "replayer.hpp"

namespace nx::render::detail {

inline constexpr uint64_t kRecordedPage = 4096;

struct RecordingHead {
    char magic[8] = {'T', 'O', 'A', 'D', 'R', 'E', 'C', '1'};
    uint32_t layout = 0;
    uint32_t window_origin = 0, depth_mode = 0;
    float anisotropy = 1;
    uint64_t keep_from = 0, keep_to = 0;
};
// Another where a recorded structure changes its size.
constexpr uint32_t recording_layout() {
    uint32_t h = 1;
    for (const size_t n : {sizeof(Command), std::variant_size_v<Command>, sizeof(TextureDesc), sizeof(TextureView), sizeof(SamplerDesc),
                           sizeof(SetRenderTargets), sizeof(CopyTexture), sizeof(ClearTexture), sizeof(SceneCapture),
                           sizeof(DrawIndexedIndirect), sizeof(VertexAttrib), sizeof(VertexStream), sizeof(nx::gpu::TextureBinding),
                           sizeof(nx::gpu::StorageBuffer), sizeof(nx::gpu::UniformBuffer), sizeof(void*)})
        h = h * 16777619u ^ uint32_t(n);
    return h;
}

enum class Recorded : uint8_t {
    page,       // address, then its bytes: the next content
    page_again, // address, the number of a content that was there before
    shader,     // the next shader's description
    stretch,    // the next stretch of commands
    resolved,   // a GPU address and the memory it stands for
    create, destroy, written, program, texture_entry, sampler_entry,
    submit,     // the numbers of its stretches
    present,    // a frame's end
    playing,    // what came before is the state the frames start with
};

// Bytes in the file's order.
class RecordWriter {
public:
    std::vector<uint8_t> bytes;
    template <class T>
    void put(const T& v) {
        static_assert(std::is_trivially_copyable_v<T>);
        raw(&v, sizeof v);
    }
    template <class T>
    void list(const T* data, size_t n) {
        put(uint32_t(n));
        raw(data, n * sizeof(T));
    }
    void raw(const void* data, size_t n) {
        const auto* p = static_cast<const uint8_t*>(data);
        bytes.insert(bytes.end(), p, p + n);
    }
};
class RecordReader {
public:
    RecordReader(const uint8_t* at, const uint8_t* end) : at_(at), end_(end) {}
    bool good() const { return good_; }
    bool more() const { return good_ && at_ != end_; }
    template <class T>
    T get() {
        T v{};
        if (const uint8_t* p = raw(sizeof v)) std::memcpy(&v, p, sizeof v);
        return v;
    }
    template <class T>
    std::vector<T> list() {
        const size_t n = get<uint32_t>();
        std::vector<T> v;
        if (const uint8_t* p = raw(n * sizeof(T)); p && n) v.resize(n), std::memcpy(v.data(), p, n * sizeof(T));
        return v;
    }
    const uint8_t* raw(size_t n) {
        if (!good_ || size_t(end_ - at_) < n) return good_ = false, nullptr;
        const uint8_t* const p = at_;
        at_ += n;
        return p;
    }

private:
    const uint8_t *at_, *end_;
    bool good_ = true;
};

template <class T>
inline constexpr bool kBoxed = false;
template <class T>
inline constexpr bool kBoxed<Boxed<T>> = true;

inline void put_command(RecordWriter& out, const Command& c) {
    out.put(uint8_t(c.index()));
    std::visit(
        [&](const auto& v) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, Boxed<UpdateUniformBuffer>>) out.put(v->memory), out.list(v->data.data(), v->data.size());
            else if constexpr (std::is_same_v<T, Boxed<SetVertexAttribs>>) out.list(v->attribs.data(), v->attribs.size());
            else if constexpr (std::is_same_v<T, Boxed<SetVertexStreams>>) out.list(v->streams.data(), v->streams.size());
            else if constexpr (kBoxed<T>) out.put(*v);
            else out.put(v);
        },
        c);
}

// The next command, appended to `list` (which keeps what it names).
inline bool get_command(RecordReader& in, CommandList& list) {
    const size_t kind = in.get<uint8_t>();
    const auto one = [&]<size_t I>() {
        using T = std::variant_alternative_t<I, Command>;
        if constexpr (std::is_same_v<T, Boxed<UpdateUniformBuffer>>) {
            UpdateUniformBuffer u;
            u.memory = in.get<uint8_t*>(), u.data = in.list<uint8_t>();
            list.commands.push_back(list.keep(std::move(u)));
        } else if constexpr (std::is_same_v<T, Boxed<SetVertexAttribs>>) {
            list.commands.push_back(list.keep(SetVertexAttribs{in.list<VertexAttrib>()}));
        } else if constexpr (std::is_same_v<T, Boxed<SetVertexStreams>>) {
            list.commands.push_back(list.keep(SetVertexStreams{in.list<VertexStream>()}));
        } else if constexpr (kBoxed<T>) {
            list.commands.push_back(list.keep(in.get<std::decay_t<decltype(*std::declval<T>())>>()));
        } else {
            list.commands.push_back(in.get<T>());
        }
    };
    return [&]<size_t... I>(std::index_sequence<I...>) {
        return ((I == kind && (one.template operator()<I>(), true)) || ...);
    }(std::make_index_sequence<std::variant_size_v<Command>>{}) && in.good();
}

// A shader's description with what it points to.
struct RecordedShader {
    nx::gpu::ShaderInfo info;
    std::vector<nx::gpu::UniformBuffer> uniforms;
    std::vector<nx::gpu::StorageBuffer> storage;
    std::vector<nx::gpu::TextureBinding> textures, images;
    std::vector<uint32_t> spirv;
};
template <class F>
void shader_numbers(nx::gpu::ShaderInfo& i, F f) {
    f(i.stage), f(i.flags), f(i.local_size), f(i.shared_memory), f(i.fragment_output_map), f(i.clip_distances), f(i.input_mask);
    f(i.output_mask), f(i.input_types), f(i.output_types), f(i.constant_offset), f(i.constant_size);
}
inline void put_shader(RecordWriter& out, const nx::gpu::ShaderInfo& given) {
    nx::gpu::ShaderInfo i = given;
    shader_numbers(i, [&](const auto& v) { out.put(v); });
    out.list(i.uniform_buffers.data(), i.uniform_buffers.size());
    out.list(i.storage_buffers.data(), i.storage_buffers.size());
    out.list(i.textures.data(), i.textures.size());
    out.list(i.images.data(), i.images.size());
    const auto code = given.code();
    out.list(code.words.data(), code.words.size());
}
inline std::unique_ptr<RecordedShader> get_shader(RecordReader& in) {
    auto s = std::make_unique<RecordedShader>();
    shader_numbers(s->info, [&](auto& v) { v = in.get<std::decay_t<decltype(v)>>(); });
    s->uniforms = in.list<nx::gpu::UniformBuffer>(), s->storage = in.list<nx::gpu::StorageBuffer>();
    s->textures = in.list<nx::gpu::TextureBinding>(), s->images = in.list<nx::gpu::TextureBinding>();
    s->spirv = in.list<uint32_t>();
    s->info.uniform_buffers = s->uniforms, s->info.storage_buffers = s->storage;
    s->info.textures = s->textures, s->info.images = s->images, s->info.spirv = s->spirv;
    return s;
}

// Writes the file while the renderer replays (on the main thread).
class Recorder {
public:
    // From the environment; null: nothing asked for.
    static std::unique_ptr<Recorder> asked();
    ~Recorder();
    // Around the replay of one item of work.
    void before(const Replayer& r, const Work& w);
    void after(const Replayer& r, const Work& w);
    // The renderer is about to read guest memory.
    void reads(const void* memory, uint64_t size);
    void resolved(uint64_t gpu_address, const uint8_t* memory);
    bool done() const { return done_; }

private:
    void start(const Replayer& r);
    void texture_memory();
    void program(uint64_t id, const std::vector<ShaderStage>& stages);
    void stretch(std::span<const Command> commands, RecordWriter& numbers);
    void flush();
    void finish(const char* why);

    std::string path_;
    uint64_t from_ = 0, frames_ = 0, limit_ = 0, written_ = 0, seen_ = 0;
    std::FILE* file_ = nullptr;
    bool on_ = false, done_ = false;
    RecordWriter memory_, item_;  // the memory an item needs goes into the file ahead of it
    std::unordered_map<uint64_t, uint64_t> pages_;     // an address, its content's hash as last written
    std::unordered_map<uint64_t, uint32_t> contents_;  // a content's hash, its number
    std::unordered_map<uint64_t, uint32_t> stretches_;
    std::unordered_map<const void*, uint32_t> shaders_;
    std::unordered_map<TextureId, uint64_t> textures_;  // recorded, by the memory they had
    std::unordered_map<uint64_t, const uint8_t*> resolved_;
    uint64_t used_since_ = 0;
};

}  // namespace nx::render::detail
