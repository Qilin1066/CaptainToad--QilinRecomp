#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include <nx/runtime.h>

namespace stub {
struct Call {
    std::string name;
    uint64_t x0, x1, x2;
};
std::map<std::string, nx::HleFn>& registry();
std::vector<Call>& calls();
uint64_t& tick();  // what nx::system_tick() says
}  // namespace stub
