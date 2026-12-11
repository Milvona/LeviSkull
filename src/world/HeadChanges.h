#pragma once

#include "BlockRoundCache.h"

#include <limits>
#include <map>

namespace leviskull {

class HeadChanges {
public:
    void set(int dimension, BlockPos pos, bool expectHead, std::optional<Head> placement = {}) {
        auto& change      = mChanges[Key{dimension, chunkPosition(pos), pos}];
        change.expectHead = expectHead;
        change.placement  = std::move(placement);
    }

    [[nodiscard]] bool empty() const noexcept { return mChanges.empty(); }
    void               clear() noexcept { mChanges.clear(); }

    template <typename ReadBlock, typename Rows, typename Index>
    void commitDimension(int dimension, const std::string& dimensionKey, ReadBlock read, Rows& rows, Index& index) {
        constexpr int low   = std::numeric_limits<int>::min();
        auto          begin = mChanges.lower_bound({dimension, {low, low}, {low, low, low}});
        while (begin != mChanges.end() && begin->first.dimension == dimension) {
            const auto chunk          = begin->first.chunk;
            const bool hadRows        = index.contains(dimensionKey, chunk);
            bool       placed         = false;
            bool       needsOccupancy = false;
            bool       invalidated    = false;
            const auto dirty          = [&] {
                if (!invalidated) {
                    index.invalidate(dimensionKey, chunk);
                    invalidated = true;
                }
            };

            auto end = begin;
            for (; end != mChanges.end() && end->first.dimension == dimension && end->first.chunk == chunk; ++end) {
                const auto& pos    = end->first.pos;
                auto&       change = end->second;
                needsOccupancy |= change.needsOccupancy;
                const auto block = read(pos);
                if (block == BlockKind::Unloaded || (block == BlockKind::Head) != change.expectHead) {
                    continue;
                }
                if (change.placement) {
                    const bool newIndex = !hadRows && !placed;
                    if (newIndex) {
                        index.load(dimensionKey, chunk);
                    }
                    try {
                        rows.setHead(dimensionKey, pos, *change.placement);
                    } catch (...) {
                        if (newIndex) {
                            index.unload(dimensionKey, chunk);
                        }
                        throw;
                    }
                    dirty();
                    placed = true;
                } else if (hadRows) {
                    rows.eraseHead(dimensionKey, pos);
                    dirty();
                    change.needsOccupancy = true;
                    needsOccupancy        = true;
                }
            }

            // Each position appears once. A successful placement guarantees a surviving row;
            // otherwise only a batch that erased rows can make an indexed chunk empty.
            if (needsOccupancy && !placed && !rows.hasHeads(dimensionKey, chunk)) {
                index.unload(dimensionKey, chunk);
            }
            // Keep the current group queued if a statement fails; its writes are idempotent.
            begin = mChanges.erase(begin, end);
        }
    }

private:
    struct Key {
        int      dimension;
        ChunkPos chunk;
        BlockPos pos;

        auto operator<=>(const Key&) const = default;
    };

    struct Change {
        bool                expectHead = false;
        std::optional<Head> placement;
        bool                needsOccupancy = false; // A prior erase succeeded even if its reconciliation failed.
    };

    std::map<Key, Change> mChanges;
};

} // namespace leviskull
