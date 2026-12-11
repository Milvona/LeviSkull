#include "Head.h"

#include <algorithm>
#include <cmath>

namespace leviskull {

Facing headFacing(const float player_yaw, const int dx, const int dz) {
    if (dx == 0 && (dz == 1 || dz == -1)) {
        return {dz == 1 ? 0.0F : 180.0F, dx, dz};
    }
    if (dz == 0 && (dx == 1 || dx == -1)) {
        return {dx == 1 ? 270.0F : 90.0F, dx, dz};
    }
    constexpr float step    = 22.5F;
    const float     snapped = std::floor(player_yaw / step + 0.5F) * step + 180.0F;
    const float     wrapped = std::fmod(snapped, 360.0F);
    return {wrapped < 0.0F ? wrapped + 360.0F : wrapped, 0, 0};
}

Point modelPosition(const BlockPos pos, const Facing facing) {
    constexpr float center     = 0.5F;
    constexpr float wall_inset = 0.24F;
    constexpr float wall_lift  = 0.25F;
    // AddPlayer uses the model origin here. The eye offset belongs to MovePlayer.
    constexpr float floor_inset  = 0.01F;
    const bool      wall_mounted = facing.dx != 0 || facing.dz != 0;
    return {
        static_cast<float>(pos.x) + center - wall_inset * static_cast<float>(facing.dx),
        static_cast<float>(pos.y) - floor_inset + (wall_mounted ? wall_lift : 0.0F),
        static_cast<float>(pos.z) + center - wall_inset * static_cast<float>(facing.dz),
    };
}

Point personaPosition(BlockPos pos, Facing facing) {
    auto origin = modelPosition(pos, facing);
    // The pack aligns the visible head. Do not sink the actor into the support block's darkness.
    origin.y = std::max(origin.y, static_cast<float>(pos.y) + 1.0F / 64.0F);
    return origin;
}

Point animatedPersonaPosition(BlockPos pos, Facing facing) {
    constexpr float wall_inset = 0.25F;
    constexpr float wall_lift  = 15.0F / 64.0F;
    const bool      wall       = facing.dx != 0 || facing.dz != 0;
    return {static_cast<float>(pos.x) + 0.5F - wall_inset * static_cast<float>(facing.dx),
            static_cast<float>(pos.y) + (wall ? wall_lift : 0.0F),
            static_cast<float>(pos.z) + 0.5F - wall_inset * static_cast<float>(facing.dz)};
}

} // namespace leviskull
