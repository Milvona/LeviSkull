#include "SceneBlocks.h"

#include "Native.h"
#include "appearance/SkinKey.h"
#include "display/FramePose.h"

#include "mc/deps/nbt/CompoundTag.h"
#include "mc/deps/nbt/StringTag.h"
#include "mc/world/level/BlockSource.h"
#include "mc/world/level/ChunkBlockPos.h"
#include "mc/world/level/block/Block.h"
#include "mc/world/level/block/VanillaStates.h"
#include "mc/world/level/block/actor/ItemFrameBlockActor.h"
#include "mc/world/level/chunk/LevelChunk.h"

#include <limits>

namespace leviskull::native {
namespace {

[[nodiscard]] bool ready(const LevelChunk* chunk) {
    return chunk && chunk->mLoadState.get().load(std::memory_order_acquire) == ChunkState::Loaded;
}

[[nodiscard]] std::string_view frameItem(BlockActor* actor, bool glow) {
    if (!actor || actor->getType() != (glow ? BlockActorType::GlowItemFrame : BlockActorType::ItemFrame)) {
        return {};
    }
    const auto& item = static_cast<const ItemFrameBlockActor&>(*actor).mItem.get();
    if (!item.mUserData || item.isNull() || item.getTypeName() != "minecraft:player_head") {
        return {};
    }
    const auto* tag = item.mUserData->get(kSkinTag);
    if (!tag || tag->getId() != Tag::Type::String) {
        return {};
    }
    const auto& key = static_cast<const StringTag&>(*tag);
    return {key.data(), key.size()};
}

[[nodiscard]] BlockSnapshot snapshot(const BlockSource& region, BlockPos pos) {
    const auto minY = region.getMinHeight();
    if (pos.y < minY || pos.y >= region.getMaxHeight() || pos.y - minY > std::numeric_limits<short>::max()) {
        return {};
    }
    const ::BlockPos world{pos.x, pos.y, pos.z};
    auto*            chunk = region.getChunkAt(world);
    if (!ready(chunk)) {
        return {};
    }
    // Read the block and its actor directly from the same resident chunk, not via another source lookup.
    const ChunkBlockPos local(world, minY);
    const auto&         block = chunk->getBlock(local);
    const auto&         name  = block.getTypeName();
    if (name == "minecraft:player_head") {
        return {BlockKind::Head};
    }
    const bool glow = name == "minecraft:glow_frame";
    if (!glow && name != "minecraft:frame") {
        return {BlockKind::Other};
    }
    const auto facing = block.getState<int>(VanillaStates::FacingDirection());
    const auto face   = facing && *facing >= 0 && *facing < leviskull::frame::kFaces ? *facing : -1;
    return BlockSnapshot::frame(glow, face, frameItem(chunk->getBlockEntity(local), glow));
}

} // namespace

bool chunkReady(const BlockSource& region, BlockPos pos) {
    return ready(region.getChunkAt(::BlockPos{pos.x, pos.y, pos.z}));
}

void SceneBlocks::invalidate(int dimension, BlockPos pos) noexcept {
    if (onSceneThread()) {
        mCache.invalidate(dimension, pos);
    } else {
        // Only the logical thread touches the cache. A foreign notification invalidates it on the next read.
        mForeignChanges.store(true, std::memory_order_release);
    }
}

void SceneBlocks::applyForeignInvalidations() noexcept {
    if (mForeignChanges.load(std::memory_order_acquire) && mForeignChanges.exchange(false, std::memory_order_acq_rel)) {
        mCache.invalidateAll();
    }
}

void SceneBlocks::noteFrameUpdate(int dimension, BlockPos pos, bool glow, std::string_view key) noexcept {
    mCache.noteFrameUpdate(dimension, pos, glow, key);
}

void SceneBlocks::clear() noexcept {
    mCache.clear();
    mForeignChanges.store(false, std::memory_order_release);
}

BlockKind SceneBlocks::kind(const BlockSource& region, int dimension, BlockPos pos) {
    applyForeignInvalidations();
    return mCache.read(
        dimension,
        pos,
        [&](BlockPos at) { return snapshot(region, at); },
        [](const auto& state) { return state.kind; });
}

FrameInspection
SceneBlocks::frame(const BlockSource& region, int dimension, BlockPos pos, bool glow, std::string_view key) {
    applyForeignInvalidations();
    return mCache.read(
        dimension,
        pos,
        [&](BlockPos at) { return snapshot(region, at); },
        [&](const auto& state) { return state.inspectFrame(glow, key); });
}

} // namespace leviskull::native
