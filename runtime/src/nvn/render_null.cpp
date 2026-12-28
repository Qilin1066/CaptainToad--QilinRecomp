// The renderer when the build has none (no host layer): textures, programs, pool entries and command lists are
// dropped, presents counted.
#include <atomic>

#include <nx/render/pipelines.hpp>
#include <nx/render/render.hpp>

namespace nx::render {

namespace {
std::atomic<uint64_t> g_presented{0};
}

void create_texture(TextureId, const TextureDesc&) {}
void replace_texture_backings(std::span<const TextureCreation>) {}
void memory_leaving(uint64_t, uint64_t) {}
void memory_leaving(std::span<MemoryRange>) {}
void destroy_texture(TextureId) {}
void texture_written(TextureId) {}
void textures_written(std::span<const TextureId>) {}
void create_program(ProgramId, std::span<const ShaderStage>) {}
void destroy_program(ProgramId) {}
void register_texture(uint64_t, uint32_t, TextureId, const TextureView&) {}
void register_sampler(uint64_t, uint32_t, const SamplerDesc&) {}
void set_address_resolver(const uint8_t* (*)(uint64_t)) {}
void set_window_origin(uint32_t) {}
void set_depth_mode(uint32_t) {}
void submit(std::span<const std::shared_ptr<const CommandList>>) {}
void submit(std::vector<std::shared_ptr<const CommandList>>&&) {}
void present(TextureId, uint64_t, Rect) { ++g_presented; }
void set_present_at_flip(bool) {}
void flipped(uint64_t) {}
void finish() {}
uint64_t fence() { return 0; }
void finish_to(uint64_t) {}
uint64_t presented() { return g_presented.load(); }
PresentStatus last_present() { return {presented(), false}; }
Screenshot screenshot() { return {}; }
void break_timing_interval() {}
void attach(qilin::host::Display&, std::string_view) {}
void pump() {}
void set_frames_ahead(uint32_t) {}
void pump_wait(uint32_t) {}
void set_keep_buffers(const void*, const void*) {}
uint64_t kept_buffers() { return 0; }
void set_anisotropy(float) {}
void set_read_in_place(bool) {}
void set_one_step(bool) {}
void use_shader_pack(const nx::gpu::ShaderPack*) {}
void set_pipeline_options(const PipelineOptions&) {}

}  // namespace nx::render
