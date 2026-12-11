// Interface between tools/bench/bench_main.cpp and the files tools/bench/lift_bench.py writes (gen_<module>.cpp):
// each lifted function in its plain and its optimised form, and the module they come from.
#pragma once

#include <cstddef>
#include <cstdint>

#include <nx/cpu.h>

namespace bench {

struct Fn {
    uint64_t off;  // module offset
    nx::Fn plain;
    nx::Fn opt;
    const char* name;
    const char* recipe;  // how the micro-benchmark builds its inputs (bench_main.cpp)
};

struct Module {
    const char* name;
    uint64_t base;
    const Fn* fns;
    size_t count;
    const char* options;  // the optimised variant's recomp options
    bool flags_exact;     // NZCV is compared (it is not kept across returns with --flags-locals)
};

// What a call to a function that was not lifted does: changes what a callee may change, from its arguments.
void stub(nx::CPU& c, uint64_t target);

struct Register {
    explicit Register(const Module& m);
};

}  // namespace bench
