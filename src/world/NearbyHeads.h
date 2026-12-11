#pragma once

#include "Head.h"

#include <span>

namespace leviskull {

// A refresh borrows the nearest rows from the chunk cache; only spawned actors own a copy.
class NearbyHeads {
public:
    static constexpr std::size_t Capacity = 16;

    void add(const HeadPlacement& placement) {
        if (mSize < mEntries.size()) {
            mEntries[mSize++] = &placement;
        }
    }
    void add(HeadPlacement&&)       = delete;
    void add(const HeadPlacement&&) = delete;

    [[nodiscard]] std::size_t                           size() const noexcept { return mSize; }
    [[nodiscard]] bool                                  empty() const noexcept { return mSize == 0; }
    [[nodiscard]] std::span<const HeadPlacement* const> entries() const noexcept { return {mEntries.data(), mSize}; }
    [[nodiscard]] const Head*                           find(BlockPos pos) const noexcept {
        for (const auto* entry : entries()) {
            if (entry->first == pos) {
                return &entry->second;
            }
        }
        return nullptr;
    }

private:
    std::array<const HeadPlacement*, Capacity> mEntries{};
    std::size_t                                mSize = 0;
};

} // namespace leviskull
