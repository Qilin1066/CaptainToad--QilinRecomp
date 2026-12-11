// Stands in for the code the lifter makes from the game's main and sdk (two
// modules with empty tables), so the game's program can be linked without
// it: CI builds this to show that the player kit's archive and its system
// libraries are complete. Started without --game, the program stops with
// its usage.
#include <nx/module.h>

extern const nx::ModuleInfo nx_module_main = {"main", NX_BASE, 0, 0, 0, 0, 0, 0, 0, 0, nullptr, 0, nullptr, 0, nullptr, 0,
                                              nullptr, 0, nullptr, 0, 0};
extern const nx::ModuleInfo nx_module_sdk = {"sdk", NX_BASE + 0x10000000ull, 0, 0, 0, 0, 0, 0, 0, 0, nullptr, 0, nullptr, 0, nullptr, 0,
                                             nullptr, 0, nullptr, 0, 0};
