#pragma once

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace leviskull {

using ActorId                                = std::int64_t;
using ActorUuid                              = std::array<std::uint8_t, 16>;
inline constexpr float kPlacedHeadScale      = 1.08F;
inline constexpr float kAnimatedPersonaScale = 0.002F;

struct BlockPos {
    int x;
    int y;
    int z;

    auto operator<=>(const BlockPos&) const = default;
};

struct ChunkPos {
    int x;
    int z;

    auto operator<=>(const ChunkPos&) const = default;
};

[[nodiscard]] constexpr ChunkPos chunkPosition(BlockPos pos) noexcept {
    return {pos.x >> 4, pos.z >> 4};
}

struct Point {
    float x;
    float y;
    float z;
};

struct Facing {
    float yaw;
    int   dx;
    int   dz;

    bool operator==(const Facing&) const = default;
};

struct Head {
    std::string skin_key;
    Facing      facing;

    bool operator==(const Head&) const = default;
};

using HeadPlacement = std::pair<BlockPos, Head>;
using ChunkHeads    = std::vector<HeadPlacement>;

// Borrows the queued placement for a synchronous write. A null placement removes the row.
struct HeadEdit {
    BlockPos    pos;
    const Head* placement;
};

[[nodiscard]] Facing    headFacing(float player_yaw, int dx, int dz);
[[nodiscard]] Point     modelPosition(BlockPos pos, Facing facing);
[[nodiscard]] Point     personaPosition(BlockPos pos, Facing facing);
[[nodiscard]] Point     animatedPersonaPosition(BlockPos pos, Facing facing);
[[nodiscard]] ActorUuid randomActorUuid();

} // namespace leviskull
