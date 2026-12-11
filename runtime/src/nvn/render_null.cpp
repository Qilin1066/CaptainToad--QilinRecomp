// The renderer when the build has none (no host layer): textures and command lists are dropped, presents counted.
#include <atomic>

#include <nx/render/render.hpp>

namespace nx::render {

namespace {
std::atomic<uint64_t> g_presented{0};
}

void create_texture(TextureId, const TextureDesc&) {}
void destroy_texture(TextureId) {}
void texture_written(TextureId) {}
void submit(std::span<const std::shared_ptr<const CommandList>>) {}
void present(TextureId) { ++g_presented; }
void finish() {}
uint64_t presented() { return g_presented.load(); }
void attach(qilin::host::Display&) {}
void pump() {}

}  // namespace nx::render
