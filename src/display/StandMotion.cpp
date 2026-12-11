#include "StandMotion.h"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace leviskull::standprobe::motion {
namespace {

// Pinned Mojang bedrock-samples v1.26.60.5: pose controller resolves IDs to clips.
// Numerals are the body/head offsets in model space; other joints cannot move the head.
constexpr std::array<Preset, kPoseCount> kPresets{{
    {"animation.armor_stand.default_pose", {{0, 0, 0}, {0, 0, 0}}},
    {"animation.armor_stand.no_pose", {{0, 0, 0}, {0, 0, 0}}},
    {"animation.armor_stand.solemn_pose", {{0, 0, 2}, {15, 0, 0}}},
    {"animation.armor_stand.athena_pose", {{0, 0, 2}, {-5, 0, 0}}},
    {"animation.armor_stand.brandish_pose", {{0, 0, -2}, {-15, 0, 0}}},
    {"animation.armor_stand.honor_pose", {{0, 0, 0}, {-15, 0, 0}}},
    {"animation.armor_stand.entertain_pose", {{0, 0, 0}, {-15, 0, 0}}},
    {"animation.armor_stand.salute_pose", {{0, 0, 0}, {0, 0, 0}}},
    {"animation.armor_stand.riposte_pose", {{0, 0, 0}, {16, 20, 0}}},
    {"animation.armor_stand.zombie_pose", {{0, 0, 0}, {-10, 0, -5}}},
    {"animation.armor_stand.cancan_a_pose", {{0, 22, 0}, {-5, 18, 0}}},
    {"animation.armor_stand.cancan_b_pose", {{0, -18, 0}, {-10, -20, 0}}},
    {"animation.armor_stand.hero_pose", {{0, 8, 0}, {-4, 67, 0}}},
}};

// The default model has baseplate at the origin, waist unanimated, and body/head at the
// same pivot. The other vanilla controller for heavy_core animates rightitem only.
constexpr Vec3 kNeck{0, 24.0 / 16.0, 0};

Vec3 blend(const Vec3& from, const Vec3& to, double weight) {
    Vec3 out{};
    for (std::size_t i = 0; i < out.size(); ++i) {
        out[i] = from[i] + std::remainder(to[i] - from[i], 360.0) * weight;
    }
    return out;
}

Basis multiply(const Basis& a, const Basis& b) {
    Basis result{};
    for (std::size_t row = 0; row < result.size(); ++row) {
        for (std::size_t col = 0; col < result[row].size(); ++col) {
            for (std::size_t axis = 0; axis < 3; ++axis) {
                result[row][col] += a[row][axis] * b[axis][col];
            }
        }
    }
    return result;
}

Vec3 rotate(const Basis& transform, const Vec3& point) {
    Vec3 result{};
    for (std::size_t row = 0; row < result.size(); ++row) {
        for (std::size_t axis = 0; axis < point.size(); ++axis) {
            result[row] += transform[row][axis] * point[axis];
        }
    }
    return result;
}

double radians(double degrees) {
    return std::remainder(degrees, 360.0) * std::numbers::pi / 180.0;
}

Basis euler(const Vec3& angles) {
    const auto  x = radians(angles[0]), y = radians(angles[1]), z = radians(angles[2]);
    const auto  cx = std::cos(x), cy = std::cos(y), cz = std::cos(z);
    const auto  sx = std::sin(x), sy = std::sin(y), sz = std::sin(z);
    const Basis rx{{{1, 0, 0}, {0, cx, -sx}, {0, sx, cx}}};
    const Basis ry{{{cy, 0, sy}, {0, 1, 0}, {-sy, 0, cy}}};
    const Basis rz{{{cz, -sz, 0}, {sz, cz, 0}, {0, 0, 1}}};
    return multiply(rz, multiply(ry, rx)); // X, then Y, then Z in model space.
}

bool finite(const Vec3& vector) {
    return std::ranges::all_of(vector, [](double n) { return std::isfinite(n); });
}

} // namespace

const Preset* preset(std::int32_t index) noexcept {
    return index >= 0 && static_cast<std::size_t>(index) < kPresets.size() ? &kPresets[static_cast<std::size_t>(index)]
                                                                           : nullptr;
}

std::optional<std::int32_t> presetIndex(std::string_view animation) noexcept {
    const auto found = std::ranges::find(kPresets, animation, &Preset::animation);
    if (found == kPresets.end()) {
        return std::nullopt;
    }
    return static_cast<std::int32_t>(found - kPresets.begin());
}

bool PoseBlend::update(std::int32_t index, double seconds) {
    if (!std::isfinite(seconds) || (mLastInput && seconds < *mLastInput)) {
        return false;
    }
    mLastInput         = seconds;
    const auto* target = preset(index);
    if (!target) {
        mIndex.reset();
        return false;
    }
    if (mIndex != index) {
        mFrom  = sample(seconds).value_or(target->angles);
        mTo    = target->angles;
        mStart = seconds;
        mIndex = index;
    }
    return true;
}

std::optional<JointAngles> PoseBlend::sample(double seconds) const {
    if (!mIndex || !std::isfinite(seconds)) {
        return std::nullopt;
    }
    const double weight = std::clamp((seconds - mStart) / kBlendSeconds, 0.0, 1.0);
    if (weight == 1.0) {
        return mTo;
    }
    return JointAngles{blend(mFrom.body, mTo.body, weight), blend(mFrom.head, mTo.head, weight)};
}

std::optional<double> wiggleYaw(double remaining_hurt_ticks, double frame_alpha) {
    if (!std::isfinite(remaining_hurt_ticks) || !std::isfinite(frame_alpha) || frame_alpha < 0 || frame_alpha > 1) {
        return std::nullopt;
    }
    const double time = remaining_hurt_ticks - frame_alpha;
    if (time <= 0) {
        return 0.0;
    }
    // The phase period is exactly three ticks. The network hurt cue does not supply 'time'.
    return 3.0 * std::sin(radians(std::remainder(time, 3.0) * 120.0));
}

std::optional<HeadFrame> headFrame(const RootFrame& root, const JointAngles& angles, double wiggle_yaw) {
    if (!std::isfinite(root.scale) || root.scale <= 0 || !std::isfinite(wiggle_yaw) || !finite(root.position)
        || !finite(angles.body) || !finite(angles.head) || !std::ranges::all_of(root.orientation, finite)) {
        return std::nullopt;
    }

    const auto base  = multiply(root.orientation, euler({0, wiggle_yaw, 0}));
    auto       pivot = rotate(base, kNeck);
    for (std::size_t i = 0; i < pivot.size(); ++i) {
        pivot[i] = root.position[i] + pivot[i] * root.scale;
    }
    const auto orientation = multiply(base, multiply(euler(angles.body), euler(angles.head)));
    return finite(pivot) && std::ranges::all_of(orientation, finite)
               ? std::optional(HeadFrame{pivot, orientation, root.scale})
               : std::nullopt;
}

Vec3 headEuler(const Basis& m) {
    constexpr double degrees    = 180.0 / std::numbers::pi;
    const double     horizontal = std::hypot(m[0][0], m[1][0]);
    const double     pitch      = horizontal > 1e-9 ? std::atan2(m[2][1], m[2][2]) : std::atan2(-m[1][2], m[1][1]);
    const double     yaw        = std::atan2(-m[2][0], horizontal);
    const double     roll       = horizontal > 1e-9 ? std::atan2(m[1][0], m[0][0]) : 0.0;
    return {pitch * degrees, yaw * degrees, roll * degrees};
}

} // namespace leviskull::standprobe::motion
