// NVN programs: the shader stages a program is made of, kept for draws. A stage is NVNshaderData {NVNbufferAddress
// data (the code's GPU address); const void* control (the compiler's control section, host memory)}.
#include "objects.hpp"

namespace nx::nvn {

namespace {

struct Program : Object {
    struct Stage {
        uint64_t data = 0, control = 0;
    };
    std::vector<Stage> stages;
    uint64_t ext = 0;  // SetShadersExt: the game's NVNshaderDataExt array, and its count
    uint32_t ext_count = 0;
};

void ProgramInitialize(CPU& c) {  // NVNboolean (NVNprogram*, NVNdevice*)
    make<Program>(c.x[0]);
    c.x[0] = 1;
}

void ProgramFinalize(CPU& c) { destroy(c.x[0]); }

// NVNboolean (NVNprogram*, int count, const NVNshaderData* stages)
void ProgramSetShaders(CPU& c) {
    if (auto* p = get<Program>(c.x[0])) {
        std::vector<Program::Stage> stages;
        for (uint32_t k = 0; k < uint32_t(c.x[1]); k++)
            stages.push_back({ld<uint64_t>(c.x[2] + 16 * k), ld<uint64_t>(c.x[2] + 16 * k + 8)});
        std::unique_lock lk(objects_lock());
        p->stages = std::move(stages);
    }
    c.x[0] = 1;
}

// NVNboolean (NVNprogram*, int count, const NVNshaderDataExt* stages): the stages with more per stage (its layout
// is read when draws need it; the stages and their count are kept as given).
void ProgramSetShadersExt(CPU& c) {
    if (auto* p = get<Program>(c.x[0])) {
        std::unique_lock lk(objects_lock());
        p->stages.clear();
        p->ext = c.x[2], p->ext_count = uint32_t(c.x[1]);
    }
    c.x[0] = 1;
}

void ProgramSetDebugLabel(CPU&) {}

}  // namespace

NX_HLE("nvnProgramInitialize", ProgramInitialize);
NX_HLE("nvnProgramFinalize", ProgramFinalize);
NX_HLE("nvnProgramSetShaders", ProgramSetShaders);
NX_HLE("nvnProgramSetShadersExt", ProgramSetShadersExt);
NX_HLE("nvnProgramSetDebugLabel", ProgramSetDebugLabel);

}  // namespace nx::nvn
