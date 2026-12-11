#pragma once

#include "world/Head.h"

#include <optional>
#include <string_view>
#include <vector>

namespace leviskull::protocol {

inline constexpr int kFrameBlockActorPacketId = 56;
inline constexpr int kFrameLevelChunkPacketId = 58;
inline constexpr int kFrameSubChunkPacketId   = 174;

struct FrameUpdate {
    BlockPos                   position;
    bool                       glow;
    std::uint8_t               turn;
    std::optional<std::string> skin_key;
    std::optional<std::string> masked_payload;
    // Chunk decoders reconstruct a standalone packet if there is no original standalone payload.
    std::string original_payload;

    [[nodiscard]] constexpr std::string_view id() const noexcept { return glow ? "GlowItemFrame" : "ItemFrame"; }
};

struct FrameNbt {
    std::size_t                consumed;
    std::optional<FrameUpdate> update;
};

struct FrameChunkCoverage {
    ChunkPos           column;
    std::optional<int> sub_y; // Omitted for a complete LevelChunk column.

    [[nodiscard]] constexpr bool contains(BlockPos pos) const noexcept {
        return chunkPosition(pos) == column && (!sub_y || (pos.y >> 4) == *sub_y);
    }
};

struct FrameChunkUpdates {
    int                             dimension;
    std::vector<FrameUpdate>        updates;
    std::vector<FrameChunkCoverage> coverage;
};

// A valid unrelated NBT root still consumes bytes, allowing callers to advance through a block-actor tail.
// For a current LeviSkull item, masked_payload is the original NBT root with only Item erased.
[[nodiscard]] std::optional<FrameNbt> decodeFrameNbt(std::string_view bytes);

// Endstone packet payloads omit the packet header. The resulting mask includes the same position prefix.
[[nodiscard]] std::optional<FrameUpdate> decodeFrameUpdate(std::string_view payload);

// 2225 chunk wire. Only renderable head frames have synthetic standalone payloads, capped at 4 KiB each.
[[nodiscard]] std::optional<FrameChunkUpdates> decodeSubChunkFrames(std::string_view payload);
[[nodiscard]] std::optional<FrameChunkUpdates> decodeLevelChunkFrames(std::string_view payload);

} // namespace leviskull::protocol
