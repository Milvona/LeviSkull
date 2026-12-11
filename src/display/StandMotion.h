#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace leviskull::standprobe::motion {

using Vec3  = std::array<double, 3>;
using Basis = std::array<Vec3, 3>; // Row-major, column vectors.
inline constexpr Basis       kIdentity{{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
inline constexpr std::size_t kPoseCount    = 13;
inline constexpr double      kBlendSeconds = 0.1;

struct JointAngles {
    Vec3 body{};
    Vec3 head{};

    bool operator==(const JointAngles&) const = default;
};

struct Preset {
    std::string_view animation;
    JointAngles      angles;
};

[[nodiscard]] const Preset*               preset(std::int32_t index) noexcept;
[[nodiscard]] std::optional<std::int32_t> presetIndex(std::string_view animation) noexcept;

// Reference controller for the vanilla local Euler tracks. Seconds are relative to a common time origin.
// An initial snapshot settles immediately; a subsequent change blends from the current sample.
class PoseBlend {
public:
    bool                                      update(std::int32_t index, double seconds);
    [[nodiscard]] std::optional<JointAngles>  sample(double seconds) const;
    [[nodiscard]] std::optional<std::int32_t> target() const noexcept { return mIndex; }

private:
    std::optional<std::int32_t> mIndex;
    JointAngles                 mFrom{}, mTo{};
    double                      mStart = 0;
    std::optional<double>       mLastInput;
};

struct RootFrame {
    Vec3   position; // World block units.
    Basis  orientation;
    double scale;
};

struct HeadFrame {
    Vec3   pivot; // World block units, independent of either geometry's fit offset.
    Basis  orientation;
    double scale;
};

[[nodiscard]] std::optional<double> wiggleYaw(double remaining_hurt_ticks, double frame_alpha);
// root.orientation is a calibrated model-to-world basis, not a raw MoveActor yaw/pitch.
[[nodiscard]] std::optional<HeadFrame> headFrame(const RootFrame& root, const JointAngles& angles, double wiggle_yaw);
// Inverse of the reference model's X/Y/Z composition. Retains roll for the diagnostic clip.
[[nodiscard]] Vec3 headEuler(const Basis& orientation);

} // namespace leviskull::standprobe::motion
