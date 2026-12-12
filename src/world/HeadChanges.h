#pragma once

#include "BlockRoundCache.h"

#include <cstdint>
#include <limits>
#include <map>
#include <vector>

namespace leviskull {

class HeadChanges {
public:
    void set(int dimension, BlockPos pos, bool expectHead, std::optional<Head> placement = {}) {
        auto& change      = mChanges[Key{dimension, chunkPosition(pos), pos}];
        change.expectHead = expectHead;
        change.placement  = std::move(placement);
        ++mRevision;
    }

    [[nodiscard]] bool empty() const noexcept { return mChanges.empty(); }
    void               clear() noexcept {
        mChanges.clear();
        ++mRevision;
    }

    // False means a native probe changed the queue. Leave this group and all later work for the next tick.
    template <typename ReadBlock, typename Rows, typename Index>
    [[nodiscard]] bool
    commitDimension(int dimension, const std::string& dimensionKey, ReadBlock read, Rows& rows, Index& index) {
        const auto            revision = mRevision;
        constexpr int         low      = std::numeric_limits<int>::min();
        auto                  begin    = mChanges.lower_bound({dimension, {low, low}, {low, low, low}});
        std::vector<HeadEdit> edits;
        while (begin != mChanges.end() && begin->first.dimension == dimension) {
            const auto chunk          = begin->first.chunk;
            const bool hadRows        = index.contains(dimensionKey, chunk);
            bool       placed         = false;
            bool       needsOccupancy = false;

            // Finish all native reads before taking the SQLite write lock.
            edits.clear();
            auto end = begin;
            for (; end != mChanges.end() && end->first.dimension == dimension && end->first.chunk == chunk; ++end) {
                const auto pos   = end->first.pos;
                const auto block = read(pos);
                if (revision != mRevision) {
                    return false; // A replacement may have destroyed an earlier borrowed placement.
                }
                const auto& change = end->second;
                needsOccupancy |= change.needsOccupancy;
                if (block == BlockKind::Unloaded || (block == BlockKind::Head) != change.expectHead) {
                    continue;
                }
                if (change.placement) {
                    edits.push_back({pos, &*change.placement});
                    placed = true;
                } else if (hadRows) {
                    edits.push_back({pos, nullptr});
                }
            }

            if (!edits.empty()) {
                if (!hadRows) {
                    index.load(dimensionKey, chunk);
                }
                try {
                    rows.writeHeads(dimensionKey, edits);
                } catch (...) {
                    if (!hadRows) {
                        index.unload(dimensionKey, chunk);
                    }
                    throw;
                }
                index.invalidate(dimensionKey, chunk);
                if (!placed) {
                    // Persist the need to reconcile even if the SELECT fails and the next probe is unloaded.
                    begin->second.needsOccupancy = true;
                    needsOccupancy               = true;
                }
            }
            // Each position appears once. A successful placement guarantees a surviving row;
            // otherwise only a batch that erased rows can make an indexed chunk empty.
            if (needsOccupancy && !placed && !rows.hasHeads(dimensionKey, chunk)) {
                index.unload(dimensionKey, chunk);
            }
            begin = mChanges.erase(begin, end);
        }
        return true;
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
    std::uint64_t         mRevision = 0;
};

} // namespace leviskull
