#pragma once

#include "world/BlockRoundCache.h"

#include <atomic>

class BlockSource;

namespace leviskull::native {

class SceneBlocks {
public:
    [[nodiscard]] BlockRoundCache::Round beginRound() noexcept { return mCache.beginRound(); }
    void                                 invalidate(int dimension, BlockPos pos) noexcept;
    void noteFrameUpdate(int dimension, BlockPos pos, bool glow, std::string_view key) noexcept;
    void clear() noexcept;

    [[nodiscard]] BlockKind kind(const BlockSource& region, int dimension, BlockPos pos);
    [[nodiscard]] FrameInspection
    frame(const BlockSource& region, int dimension, BlockPos pos, bool glow, std::string_view key);

private:
    void applyForeignInvalidations() noexcept;

    BlockRoundCache   mCache;
    std::atomic<bool> mForeignChanges = false;
};

[[nodiscard]] bool chunkReady(const BlockSource& region, BlockPos pos);

} // namespace leviskull::native
