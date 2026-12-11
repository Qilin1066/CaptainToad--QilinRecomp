// The ASTC compute decoder's SPIR-V (shaders/astc_decode.comp, compiled by tools/gpu/gen_spirv.py).
#include "nx/gpu/astc_gpu.hpp"

namespace nx::gpu {

namespace {
constexpr uint32_t kAstcDecodeSpirv[] = {
#include "astc_decode_spv.inc"
};
}  // namespace

std::span<const uint32_t> astc_decode_spirv() { return kAstcDecodeSpirv; }

}  // namespace nx::gpu
