#pragma once

#include <algorithm>
#include <span>
#include <vector>

#include "nx/module.h"

namespace nx::detail {

// Keep the first definition at an address, matching the module's symbol order.
class FunctionSymbols {
public:
    explicit FunctionSymbols(std::span<const Symbol> symbols) {
        for (const Symbol& symbol : symbols)
            if (!symbol.imported && symbol.type == 2) entries_.push_back(&symbol);
        std::stable_sort(entries_.begin(), entries_.end(), [](const auto* left, const auto* right) {
            return left->value < right->value;
        });
        const auto duplicates = std::unique(entries_.begin(), entries_.end(), [](const auto* left, const auto* right) {
            return left->value == right->value;
        });
        entries_.erase(duplicates, entries_.end());
    }

    const Symbol* preceding(uint64_t offset) const {
        const auto next = std::ranges::upper_bound(entries_, offset, {}, &Symbol::value);
        return next == entries_.begin() ? nullptr : *(next - 1);
    }

private:
    std::vector<const Symbol*> entries_;
};

}  // namespace nx::detail
