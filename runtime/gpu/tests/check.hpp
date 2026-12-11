// The tests' one assertion: report and count, keep going. main() returns check_result().
#pragma once

#include <cstdio>

namespace test {
inline int failures = 0;
inline int check_result() {
    if (failures) std::fprintf(stderr, "%d check(s) failed\n", failures);
    else std::printf("all checks passed\n");
    return failures ? 1 : 0;
}
}  // namespace test

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            std::fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #cond); \
            ++test::failures;                                                          \
        }                                                                              \
    } while (0)
