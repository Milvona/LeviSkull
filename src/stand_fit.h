#pragma once

#include "stand_motion.h"
#include "stand_probe.h"
#include "wear.h"

#include <cmath>

namespace leviskull::standprobe {

inline constexpr float kNeutralFitLift = 1.0F / 32.0F;  // 26.60.05, fixed-side comparison.
inline constexpr float kStandSeatHeight = 24.0F / 16.0F;

struct FitOffset {
    float lift = kNeutralFitLift;
    float heading = 0;
};

struct FitPose {
    WearPose actor;
    motion::Vec3 channels;
    motion::Basis orientation;
};

// A diagnostic prediction, not a claim that the vanilla player animator matches the stand.
// The first fitting pass is deliberately limited to an upright, unit-scale stand.
[[nodiscard]] inline std::optional<FitPose> fitPose(const StandSample &sample,
                                                    const motion::JointAngles &angles, FitOffset offset,
                                                    bool linked = false)
{
    if (!sample.root || !sample.metadata.scale || *sample.metadata.scale != 1.0F ||
        !std::isfinite(offset.lift) || !std::isfinite(offset.heading)) {
        return std::nullopt;
    }
    const auto &root = *sample.root;
    if (root.pitch != 0 || !std::isfinite(root.yaw)) {
        return std::nullopt;
    }
    const auto frame =
        motion::headFrame({{root.position[0], root.position[1], root.position[2]}, motion::kIdentity, 1},
                          angles, linked ? offset.heading : 0.0F);
    if (!frame) {
        return std::nullopt;
    }
    return FitPose{{{static_cast<float>(frame->pivot[0]), static_cast<float>(frame->pivot[1]) + offset.lift,
                     static_cast<float>(frame->pivot[2])},
                    0,
                    std::remainder(root.yaw + (linked ? 0.0F : offset.heading), 360.0F)},
                   motion::headEuler(frame->orientation),
                   frame->orientation};
}

}  // namespace leviskull::standprobe
