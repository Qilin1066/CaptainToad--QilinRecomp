#pragma once

#include "nx/module.h"

namespace nx::detail {

// Validation for the generated tables before the runtime allocates dispatch
// slots or applies relocations. This loader's dispatch table is based at text.
inline const char* check_module_tables(const ModuleInfo& module, uint64_t mapped_size) {
    if (module.text != 0 || !module.text_size || module.text_size % 4 || module.text_size > mapped_size)
        return "unsupported module text layout";
    if ((module.func_count && !module.funcs) || (module.reloc_count && !module.relocs) ||
        (module.symbol_count && !module.symbols))
        return "module metadata is missing a table";
    for (size_t i = 0; i < module.func_count; ++i) {
        const FuncEntry& entry = module.funcs[i];
        if (entry.offset % 4 || entry.offset >= module.text_size || !entry.fn)
            return "module has an invalid dispatch entry";
    }
    for (size_t i = 0; i < module.symbol_count; ++i)
        if (!module.symbols[i].name) return "module has a symbol without a name";
    for (size_t i = 0; i < module.reloc_count; ++i) {
        const Reloc& reloc = module.relocs[i];
        const bool symbol = reloc.type == R_AARCH64_ABS64 || reloc.type == R_AARCH64_GLOB_DAT ||
                            reloc.type == R_AARCH64_JUMP_SLOT;
        if (!symbol && reloc.type != R_AARCH64_RELATIVE) continue;
        if (mapped_size < sizeof(uint64_t) || reloc.offset > mapped_size - sizeof(uint64_t))
            return "module has a relocation outside its mapped range";
        if (symbol && reloc.sym >= module.symbol_count)
            return "module has a relocation with a missing symbol";
    }
    if (module.left_out_count && !module.left_out) return "module metadata is missing a table";
    for (size_t i = 0; i < module.left_out_count; ++i)
        if (module.left_out[i] % 4 || module.left_out[i] >= module.text_size || (i && module.left_out[i] <= module.left_out[i - 1]))
            return "module has an invalid list of functions left out";
    return nullptr;
}

}  // namespace nx::detail
