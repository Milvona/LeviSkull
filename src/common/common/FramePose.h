#pragma once

#include "Wear.h"

#include <format>

namespace leviskull::frame {

inline constexpr float kWidth = 3.0F / 8.0F;
// A head position channel uses model pixels in parent space, before the entity's scale.
inline constexpr int          kPivotPixels     = static_cast<int>(kWidth / 2 * 16 / kAnimatedPersonaScale + 0.5F);
inline constexpr std::int32_t kOrientationBase = 1 << 21;
inline constexpr int          kFaces           = 6;
inline constexpr int          kTurns           = 8;

struct Pose {
    WearPose     actor;
    Point        center;
    std::int32_t mark;
};

[[nodiscard]] constexpr std::optional<std::int32_t> orientationMark(int face, int turn) {
    if (face < 0 || face >= kFaces || turn < 0 || turn >= kTurns) {
        return std::nullopt;
    }
    return kOrientationBase + face * kTurns + turn;
}

[[nodiscard]] inline std::optional<Pose> pose(BlockPos pos, int face, int turn) {
    constexpr std::array<Point, kFaces> normal{{{0, -1, 0}, {0, 1, 0}, {0, 0, -1}, {0, 0, 1}, {-1, 0, 0}, {1, 0, 0}}};
    const auto                          mark = orientationMark(face, turn);
    if (!mark) {
        return std::nullopt;
    }
    constexpr float offset = 0.5F - 1.0F / 16.0F - kWidth / 2.0F;
    const auto      n      = normal[face];
    const Point     center{static_cast<float>(pos.x) + 0.5F - n.x * offset,
                           static_cast<float>(pos.y) + 0.5F - n.y * offset,
                           static_cast<float>(pos.z) + 0.5F - n.z * offset};

    return Pose{{center, 0, 0}, center, *mark};
}

[[nodiscard]] inline std::string orientationExpression() {
    // World Ry(-yaw)*Rx(pitch)*Rz(-roll) becomes Ry(yaw)*Rx(pitch)*Rz(roll)
    // in the stock clip's reflected channels. The fake player's own yaw stays zero.
    auto result = "t.code=q.mark_variant-" + std::to_string(kOrientationBase)
                  + ";"
                    "((t.code<0)||(t.code>=48))?{return 0;};"
                    "(t.code!=(v.esk_frame_code?? -1))?{v.esk_frame_code=t.code;"
                    "t.f=math.floor(t.code/8);t.r=45*math.mod(t.code,8);"
                    "t.p=t.f==0?90:t.f==1?-90:0;t.y=t.f==2?180:t.f==4?90:t.f==5?270:0;"
                    "t.cp=math.cos(t.p);t.sp=math.sin(t.p);t.cr=math.cos(t.r);t.sr=math.sin(t.r);"
                    "t.cy=math.cos(t.y);t.sy=math.sin(t.y);"
                    "t.a=t.cy*t.cr+t.sy*t.sp*t.sr;t.b=t.cp*t.sr;"
                    "t.h=math.sqrt(t.a*t.a+t.b*t.b);"
                    "v.head_rotation_x=t.h>0.00001?math.atan2(t.sy*t.sr+t.cy*t.sp*t.cr,t.cy*t.cp):math.atan2(t.sp,t."
                    "cp*t.cr);"
                    "v.head_rotation_y=math.atan2(t.sy*t.cr-t.cy*t.sp*t.sr,t.h);"
                    "v.head_rotation_z=t.h>0.00001?math.atan2(t.b,t.a):0;";
    // Negate the rolled up vector in the frame plane. At yaw zero the
    // 26.60 position channels map to world (+X,+Y,-Z), independently of the angle signs.
    result += std::format("v.head_position_x=-{0}*(t.f<2||t.f==3?t.sr:t.f==2?-t.sr:0);"
                          "v.head_position_y=-{0}*(t.f<2?0:t.cr);"
                          "v.head_position_z={0}*(t.f==0?t.cr:t.f==1?-t.cr:t.f==4?t.sr:t.f==5?-t.sr:0);",
                          kPivotPixels);
    result += "};return 0;";
    return result;
}

} // namespace leviskull::frame
