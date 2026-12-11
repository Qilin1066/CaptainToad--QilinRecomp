// Interface between tools/tests/cpu_semantics_main.cpp and the file tools/tests/cpu_semantics_test.py writes: each
// instruction form lifted alone, plain and with the lifter's optimisations.
#pragma once

#include <cstddef>
#include <cstdint>

#include <nx/cpu.h>

namespace sem {

struct Form {
    uint32_t words[16];  // the form, then (after a flag-setting form) a CSET of every condition
    int nwords;
    const char* text;
    nx::Fn plain;
    nx::Fn opt;
    int base;            // the address register, pointed at a buffer (-1: none)
    int index;           // a register offset or post-index register, given small values (-1: none)
    uint32_t xin, vin;   // the registers the form reads, printed for a difference
    bool flags_kept;     // NZCV survives the optimised variant's return (no --flags-locals)
};

extern const Form forms[];
extern const size_t count;

}  // namespace sem
