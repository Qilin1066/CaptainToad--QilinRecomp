// Writes a recording (recording.hpp).
#include <cstdlib>

#include "qilin/path.hpp"
#include "qilin/rt/options.hpp"
#include "recording.hpp"

namespace nx::render::detail {

namespace {
// Two halves made apart: a chance match among some millions of pages would play the wrong bytes.
uint64_t content_hash(const uint8_t* p, size_t n) {
    uint64_t a = 0x9E3779B97F4A7C15ull ^ n, b = 0xC2B2AE3D27D4EB4Full;
    for (size_t k = 0; k + 8 <= n; k += 8) {
        uint64_t v;
        std::memcpy(&v, p + k, 8);
        a = mixed(a, v), b = (b ^ v) * 0x100000001B3ull + (b >> 29);
    }
    for (size_t k = n / 8 * 8; k < n; ++k) a = mixed(a, p[k]);
    return a ^ (b * 0x9E3779B97F4A7C15ull);
}
}  // namespace

std::unique_ptr<Recorder> Recorder::asked() {
    const char* raw = std::getenv("TOAD_RENDER_RECORD");
    if (!raw || !*raw) return nullptr;
    namespace rt = qilin::rt;
    std::string_view text(raw);
    auto r = std::unique_ptr<Recorder>(new Recorder);
    const auto at = text.rfind('@');
    if (at != text.npos && at) {
        r->path_ = std::string(text.substr(0, at));
        std::string_view rest = text.substr(at + 1);
        uint64_t* const places[] = {&r->from_, &r->frames_, &r->limit_};
        for (uint64_t* place : places) {
            const auto colon = rest.find(':');
            *place = rt::parse_integer<uint64_t>(rest.substr(0, colon)).value_or(0);
            if (colon == rest.npos) break;
            rest.remove_prefix(colon + 1);
        }
    }
    if (r->path_.empty() || !r->from_ || !r->frames_) {
        qilin::host::note("render: TOAD_RENDER_RECORD=%s: not <file>@<present>:<frames>[:<MiB>], nothing is recorded", raw);
        return nullptr;
    }
    r->limit_ = (r->limit_ ? r->limit_ : 900) << 20;
    return r;
}

Recorder::~Recorder() { finish("the renderer ended"); }

void Recorder::flush() {
    for (RecordWriter* part : {&memory_, &item_}) {
        if (file_ && !part->bytes.empty() && std::fwrite(part->bytes.data(), 1, part->bytes.size(), file_) != part->bytes.size())
            return finish("the file can't be written");
        written_ += part->bytes.size();
        part->bytes.clear();
    }
}

void Recorder::finish(const char* why) {
    if (!file_) return;
    std::fclose(std::exchange(file_, nullptr));
    on_ = false, done_ = true;
    qilin::host::note("render: %llu frames recorded, %llu MiB (%s)", static_cast<unsigned long long>(seen_),
                      static_cast<unsigned long long>(written_ >> 20), why);
}

void Recorder::reads(const void* memory, uint64_t size) {
    if (!on_ || !memory || !size) return;
    const auto from = reinterpret_cast<uintptr_t>(memory) / kRecordedPage * kRecordedPage;
    for (uint64_t at = from; at < reinterpret_cast<uintptr_t>(memory) + size; at += kRecordedPage) {
        const auto* const bytes = reinterpret_cast<const uint8_t*>(uintptr_t(at));
        const uint64_t hash = content_hash(bytes, kRecordedPage);
        const auto [page, first] = pages_.try_emplace(at, hash);
        if (!first && page->second == hash) continue;
        page->second = hash;
        const auto [content, fresh] = contents_.try_emplace(hash, uint32_t(contents_.size()));
        memory_.put(fresh ? Recorded::page : Recorded::page_again);
        memory_.put(at);
        if (fresh) memory_.raw(bytes, kRecordedPage);
        else memory_.put(content->second);
    }
}

void Recorder::resolved(uint64_t gpu_address, const uint8_t* memory) {
    if (!on_) return;
    const auto [it, first] = resolved_.try_emplace(gpu_address, memory);
    if (!first && it->second == memory) return;
    it->second = memory;
    memory_.put(Recorded::resolved), memory_.put(gpu_address), memory_.put(memory);
}

void Recorder::program(uint64_t id, const std::vector<ShaderStage>& stages) {
    RecordWriter w;
    w.put(Recorded::program), w.put(id), w.put(uint32_t(stages.size()));
    for (const ShaderStage& s : stages) {
        uint32_t number = ~0u;
        if (s.info) {
            const auto [it, fresh] = shaders_.try_emplace(s.info, uint32_t(shaders_.size()));
            if (fresh) memory_.put(Recorded::shader), put_shader(memory_, *s.info);
            number = it->second;
        }
        w.put(number), w.put(s.code);
    }
    item_.raw(w.bytes.data(), w.bytes.size());
}

void Recorder::stretch(std::span<const Command> commands, RecordWriter& numbers) {
    RecordWriter w;
    for (const Command& c : commands) put_command(w, c);
    // (Padding within commands may differ between equal ones: stored twice then, no harm.)
    const auto [it, fresh] = stretches_.try_emplace(content_hash(w.bytes.data(), w.bytes.size()), uint32_t(stretches_.size()));
    if (fresh) memory_.put(Recorded::stretch), memory_.put(uint32_t(commands.size())), memory_.raw(w.bytes.data(), w.bytes.size());
    numbers.put(it->second);
}

// What the renderer holds as the recording starts, as the work and commands that would bring it there.
void Recorder::start(const Replayer& r) {
    file_ = std::fopen(path_.c_str(), "wb");
    if (!file_) {
        qilin::host::note("render: can't write the recording %s", path_.c_str());
        done_ = true;
        return;
    }
    on_ = true;
    RecordingHead head;
    head.layout = recording_layout();
    head.window_origin = inbox().window_origin.load(), head.depth_mode = inbox().depth_mode.load();
    head.anisotropy = inbox().anisotropy.load();
    head.keep_from = r.kept_.from, head.keep_to = r.kept_.to;
    item_.put(head);
    flush();
    for (const auto& [id, t] : textures()) item_.put(Recorded::create), item_.put(id), item_.put(t.desc);
    for (const auto& [id, p] : r.programs_) program(id, p.stages);
    for (const auto& [id, pool] : r.texture_pools_)
        for (uint32_t k = 0; k < pool.size(); ++k)
            if (pool[k].texture) item_.put(Recorded::texture_entry), item_.put(id), item_.put(k), item_.put(pool[k].texture), item_.put(pool[k].view);
    for (const auto& [id, pool] : r.sampler_pools_)
        for (uint32_t k = 0; k < pool.size(); ++k) item_.put(Recorded::sampler_entry), item_.put(id), item_.put(k), item_.put(pool[k].desc);
    const DrawState& d = r.draw_;
    CommandList l;
    auto& c = l.commands;
    for (uint32_t s = 0; s < 6; ++s) {
        for (uint32_t k = 0; k < 18; ++k) c.push_back(BindUniformBuffer{Stage(s), k, d.uniforms[s][k].memory, d.uniforms[s][k].size});
        for (uint32_t k = 0; k < 16; ++k)
            c.push_back(BindStorageBuffer{Stage(s), k, const_cast<uint8_t*>(d.storage[s][k].memory), d.storage[s][k].size});
        for (uint32_t k = 0; k < 32; ++k) c.push_back(BindTexture{Stage(s), k, d.textures[s][k]});
        for (uint32_t k = 0; k < 8; ++k) c.push_back(BindImage{Stage(s), k, d.images[s][k]});
    }
    for (uint32_t k = 0; k < 16; ++k) c.push_back(BindVertexBuffer{k, d.vertex_buffers[k].memory, d.vertex_buffers[k].size});
    for (uint32_t k = 0; k < 8; ++k) {
        SetBlend b = d.blend[k];
        b.target = k;
        c.push_back(b);
    }
    c.insert(c.end(), {BindProgram{d.program}, SetTexturePool{d.texture_pool}, SetSamplerPool{d.sampler_pool}, d.color, d.masks,
                       d.depth_stencil, d.polygon, d.multisample, d.blend_color, d.depth_bias, d.stencil, SetLineWidth{d.line_width},
                       SetPointSize{d.point_size}, d.depth_range, d.restart, SetDepthClamp{d.depth_clamp},
                       SetRasterizerDiscard{d.rasterizer_discard}, SetAlphaRef{d.alpha_ref}, SetScissor{r.scissor_}});
    if (r.viewport_set_) c.push_back(r.viewport_);
    c.push_back(l.keep(SetVertexAttribs{d.attribs}));
    c.push_back(l.keep(SetVertexStreams{d.streams}));
    c.push_back(l.keep(SetRenderTargets(r.targets_)));
    RecordWriter numbers;
    stretch(c, numbers);
    item_.put(Recorded::submit), item_.put(uint32_t{1}), item_.raw(numbers.bytes.data(), numbers.bytes.size());
    item_.put(Recorded::playing);
    flush();
    qilin::host::note("render: recording %llu frames into %s", static_cast<unsigned long long>(frames_), path_.c_str());
}

void Recorder::before(const Replayer& r, const Work&) {
    if (!on_) return;
    used_since_ = r.recorded_;
}

// Textures' texels, of those the item's commands used for the first time since they were made or written.
void Recorder::texture_memory() {
    for (const auto& [id, t] : textures()) {
        if (t.used < used_since_ || !t.desc.memory || t.desc.render_target || t.desc.window || !t.uploadable) continue;
        const auto [it, fresh] = textures_.try_emplace(id, reinterpret_cast<uintptr_t>(t.desc.memory));
        if (fresh) reads(t.desc.memory, t.desc.storage_size);
    }
}

void Recorder::after(const Replayer& r, const Work& w) {
    if (!on_) {
        if (!done_ && std::holds_alternative<PresentWork>(w) && r.presents_seen_ >= from_) start(r);
        return;
    }
    const auto put = [&](Recorded kind, const auto&... values) { item_.put(kind), (item_.put(values), ...); };
    bool frame = false;
    std::visit(Overloaded{
                   [&](const CreateWork& c) { textures_.erase(c.id), put(Recorded::create, c.id, c.desc); },
                   [&](const DestroyWork& d) { textures_.erase(d.id), put(Recorded::destroy, d.id); },
                   [&](const WrittenWork& wr) { textures_.erase(wr.id), put(Recorded::written, wr.id); },
                   [&](const SubmitWork& s) {
                       texture_memory();
                       RecordWriter numbers;
                       for (const auto& commands : s.stretches) stretch(commands, numbers);
                       put(Recorded::submit, uint32_t(s.stretches.size()));
                       item_.raw(numbers.bytes.data(), numbers.bytes.size());
                   },
                   [&](const ProgramWork& p) { program(p.id, p.stages); },
                   [&](const DestroyProgramWork&) {},  // (replayed as a program without stages, which was recorded)
                   [&](const TextureEntryWork& e) { put(Recorded::texture_entry, e.pool, e.index, e.texture, e.view); },
                   [&](const SamplerEntryWork& e) { put(Recorded::sampler_entry, e.pool, e.index, e.sampler); },
                   [&](const PresentWork& p) { put(Recorded::present, p.id, p.crop), frame = true; },
               },
               w);
    flush();
    if (!frame || !on_) return;
    if (++seen_ >= frames_) finish("all of them");
    else if (written_ >= limit_) finish("as large as it may get");
}

}  // namespace nx::render::detail
