#pragma once

#include "StandMotion.h"

#include <array>
#include <cmath>
#include <format>
#include <string>
#include <string_view>

namespace leviskull::standprobe {

// The marker is private to the synthetic rider and is distinct from the mask pack markers.
inline constexpr std::int32_t kFrameMark = 1 << 22;

[[nodiscard]] inline std::int32_t frameMark(std::int32_t pose, std::int32_t hurt, float heading) {
    const auto angle = static_cast<std::int32_t>(std::lround(heading * 10.0F)) + 1800;
    return kFrameMark + angle * 512 + hurt * 16 + (pose + 1);
}

// Install exactly one runtime track. Metadata changes its inputs without restarting the client's clock.
[[nodiscard]] inline std::string framePoseExpression() {
    auto code = std::format("t.m=q.mark_variant-{0};t.m<0?{{return 0;}};"
                            "t.pose=math.mod(t.m,16);"
                            "t.pose!=(v.esk_pose??0)?{{"
                            "t.init=(v.esk_pose??0)==0;v.esk_phase=t.init?1:0;v.esk_pose=t.pose;",
                            kFrameMark);
    for (std::size_t axis = 0; axis < 5; ++axis) {
        code += std::format("v.esk_to{}=", axis);
        for (std::int32_t i = 0; i < static_cast<std::int32_t>(motion::kPoseCount); ++i) {
            // The built-in table has no body pitch.
            const auto&      a = motion::preset(i)->angles;
            const std::array targets{a.body[1], a.body[2], a.head[0], a.head[1], a.head[2]};
            if (targets[axis] != 0.0) {
                code += std::format("t.pose=={}?{:.5f}:", i + 1, targets[axis]);
            }
        }
        code += std::format("0;v.esk_from{0}=t.init?v.esk_to{0}:v.esk_live{0};", axis);
    }
    code += "}:{v.esk_phase=math.min(1,v.esk_phase+q.delta_time*10);};";
    for (std::size_t i = 0; i < 5; ++i) {
        code += std::format("v.esk_live{0}=math.lerprotate(v.esk_from{0},v.esk_to{0},v.esk_phase);", i);
    }
    code += "t.hurt=math.mod(math.floor(t.m/16),32);"
            "t.w=(math.floor(t.m/512)-1800)*0.1+3*math.sin(120*math.max(t.hurt-q.frame_alpha,0));"
            "t.cb=math.cos(v.esk_live0);t.sb=math.sin(v.esk_live0);"
            "t.cz=math.cos(v.esk_live1);t.sz=math.sin(v.esk_live1);"
            "t.cp=math.cos(v.esk_live2);t.sp=math.sin(v.esk_live2);"
            "t.cy=math.cos(v.esk_live3);t.sy=math.sin(v.esk_live3);"
            "t.cr=math.cos(v.esk_live4);t.sr=math.sin(v.esk_live4);"
            "t.cw=math.cos(t.w);t.sw=math.sin(t.w);";

    // Rotate each head basis column by body Y, then body Z, then the calibrated/impact yaw.
    constexpr std::string_view parent = "t.u=t.cb*t.x+t.sb*t.z;t.z=t.cb*t.z-t.sb*t.x;"
                                        "t.x=t.cz*t.u-t.sz*t.y;t.y=t.sz*t.u+t.cz*t.y;"
                                        "t.u=t.cw*t.x+t.sw*t.z;t.z=t.cw*t.z-t.sw*t.x;t.x=t.u;";
    code += "t.x=t.cr*t.cy;t.y=t.sr*t.cy;t.z=-t.sy;";
    code += parent;
    code += "t.r00=t.x;t.r10=t.y;t.r20=t.z;"
            "t.x=-t.sr*t.cp+t.cr*t.sy*t.sp;t.y=t.cr*t.cp+t.sr*t.sy*t.sp;t.z=t.cy*t.sp;";
    code += parent;
    code += "t.r11=t.y;t.r21=t.z;"
            "t.x=t.sr*t.sp+t.cr*t.sy*t.cp;t.y=-t.cr*t.sp+t.sr*t.sy*t.cp;t.z=t.cy*t.cp;";
    code += parent;
    code += "t.h=math.sqrt(t.r00*t.r00+t.r10*t.r10);"
            "v.head_rotation_x=t.h>0.00001?math.atan2(t.r21,t.z):math.atan2(-t.y,t.r11);"
            "v.head_rotation_y=math.atan2(-t.r20,t.h);"
            "v.head_rotation_z=t.h>0.00001?math.atan2(t.r10,t.r00):0;"
            "v.head_position_x=0;v.head_position_y=0;v.head_position_z=0;return 0;";
    return code;
}

} // namespace leviskull::standprobe
