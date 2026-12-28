// NVN programs: the shader stages a program is made of, handed to the renderer. A stage is NVNshaderData
// {NVNbufferAddress data (the code's GPU address); const void* control (the compiler's control section, host
// memory)}, 16 bytes; SetShadersExt's NVNshaderDataExt starts the same and is 0x18 bytes. Each stage's SPIR-V is
// looked up in the shader pack the installer made (<game>/shaders.pack) by the key of its code block.
#include <filesystem>
#include <optional>
#include <set>
#include <string>

#include <nx/render/pipelines.hpp>
#include <qilin/path.hpp>

#include "../process.hpp"
#include "objects.hpp"

namespace nx::nvn {

namespace {

struct Program : Object {};

#if TOAD_GPU
// Opened at the first program; null when the pack is missing (logged once).
const gpu::ShaderPack* shader_pack() {
    static std::once_flag once;
    static std::optional<gpu::ShaderPack> pack;
    std::call_once(once, [] {
        const std::filesystem::path path = shader_pack_path(process());
        const std::filesystem::path data = qilin::native_path(process().data);
        if (auto opened = gpu::ShaderPack::open(path, data.empty() ? data : data / "pipelines" / "shaders.index",
                                                render::hash_stage)) {
            pack = std::move(*opened);
            log("nvn: shader pack %s: %zu programs", qilin::utf8_path(path).c_str(), pack->size());
            render::use_shader_pack(&*pack);  // the pipelines recorded last time, built from it ahead of the game
        } else {
            log("nvn: no shader pack at %s (%s): draws draw nothing", qilin::utf8_path(path).c_str(),
                opened.error().c_str());
        }
    });
    return pack ? &*pack : nullptr;
}

// A stage the pack does not have: logged once per key.
void missing(uint64_t program, const std::optional<gpu::ShaderKey>& lookup, gpu::ShaderError error) {
    static std::mutex lock;
    static std::set<std::string> seen;
    const std::string key = lookup ? gpu::to_hex(*lookup) : std::string("(no code key)");
    {
        std::lock_guard lk(lock);
        if (!seen.insert(key).second) return;
    }
    log("nvn: program %llx: shader %s: %s", static_cast<unsigned long long>(program), key.c_str(),
        gpu::to_string(error));
}
#endif

void ProgramInitialize(CPU& c) {  // NVNboolean (NVNprogram*, NVNdevice*)
    make<Program>(c.x[0]);
    c.x[0] = 1;
}

void ProgramFinalize(CPU& c) {
    if (get<Program>(c.x[0])) render::destroy_program(c.x[0]);
    destroy(c.x[0]);
}

// NVNboolean (NVNprogram*, int count, const NVNshaderData* / const NVNshaderDataExt* stages)
void set_shaders(CPU& c, uint64_t stride) {
    const uint64_t program = c.x[0];
    std::vector<render::ShaderStage> stages;
    for (uint32_t k = 0; k < uint32_t(c.x[1]) && c.x[2]; k++) {
        const uint64_t entry = c.x[2] + stride * k;
        uint64_t available = 0;
        const auto* code = reinterpret_cast<const uint8_t*>(gpu_host(ld<uint64_t>(entry), &available));
        [[maybe_unused]] const auto* control = reinterpret_cast<const uint8_t*>(ld<uint64_t>(entry + 8));
        render::ShaderStage stage{nullptr, code};
#if TOAD_GPU
        if (code && control)
            if (const gpu::ShaderPack* pack = shader_pack()) {
                std::optional<gpu::ShaderKey> key;
                if (auto info = gpu::translate_shader(*pack, {control, gpu::kControlSectionMin}, {code, size_t(available)}, &key))
                    stage.info = *info;
                else
                    missing(program, key, info.error());
            }
#endif
        stages.push_back(stage);
    }
    uint32_t translated = 0;
    for (const render::ShaderStage& s : stages) translated += s.info != nullptr;
    stat_program(uint32_t(stages.size()), translated);
    if (get<Program>(program)) render::create_program(program, stages);
    c.x[0] = 1;
}

void ProgramSetShaders(CPU& c) { set_shaders(c, 16); }
void ProgramSetShadersExt(CPU& c) { set_shaders(c, 0x18); }

void ProgramSetDebugLabel(CPU&) {}

}  // namespace

NX_HLE("nvnProgramInitialize", ProgramInitialize);
NX_HLE("nvnProgramFinalize", ProgramFinalize);
NX_HLE("nvnProgramSetShaders", ProgramSetShaders);
NX_HLE("nvnProgramSetShadersExt", ProgramSetShadersExt);
NX_HLE("nvnProgramSetDebugLabel", ProgramSetDebugLabel);

void preload_shaders() {
#if TOAD_GPU
    shader_pack();
#endif
}

}  // namespace nx::nvn
