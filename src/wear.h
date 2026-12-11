#pragma once

#include "head.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>

namespace leviskull {

struct WearPose {
    Point origin;
    float pitch;
    float yaw;
};

[[nodiscard]] inline std::optional<WearPose> wearPose(Point feet, float pitch, float yaw)
{
    if (!std::isfinite(feet.x) || !std::isfinite(feet.y) || !std::isfinite(feet.z) || !std::isfinite(pitch) ||
        !std::isfinite(yaw)) {
        return std::nullopt;
    }
    feet.y += 1.5F;  // Standing neck pivot; this is not the wire height offset.
    return WearPose{feet, std::clamp(pitch, -90.0F, 90.0F), std::remainder(yaw, 360.0F)};
}

[[nodiscard]] inline float distanceSquared(Point a, Point b)
{
    const auto x = a.x - b.x, y = a.y - b.y, z = a.z - b.z;
    return x * x + y * y + z * z;
}

[[nodiscard]] inline bool wearPoseChanged(const WearPose &a, const WearPose &b)
{
    constexpr float position = 1.0F / 256.0F;
    constexpr float angle = 0.25F;
    return distanceSquared(a.origin, b.origin) >= position * position ||
           std::abs(a.pitch - b.pitch) >= angle || std::abs(std::remainder(a.yaw - b.yaw, 360.0F)) >= angle;
}

[[nodiscard]] constexpr bool otherWearClient(std::uint64_t viewer, std::uint64_t owner, bool same_connection)
{
    return viewer != owner && !same_connection;
}

// Network notifications only mark known players dirty. Inventory is read on the main thread.
class EquipmentChanges {
  public:
    using Ids = std::unordered_set<std::uint64_t>;

    void watch(std::uint64_t id)
    {
        watched_.insert(id);
        dirty_.insert(id);
    }

    void forget(std::uint64_t id)
    {
        watched_.erase(id);
        dirty_.erase(id);
    }

    void mark(std::uint64_t id)
    {
        if (watched_.contains(id)) {
            dirty_.insert(id);
        }
    }

    [[nodiscard]] Ids take()
    {
        return std::exchange(dirty_, {});
    }

  private:
    Ids watched_, dirty_;
};

class HelmetWear {
  public:
    template <typename Load> void update(std::optional<std::string> key, std::uint64_t &sequence, Load load)
    {
        if (key == key_ && (!key || visual_)) {
            return;
        }
        reset();
        if (key) {
            visual_ = load(*key);
            key_ = std::move(key);
            if (visual_) {
                revision_ = ++sequence;
            }
        }
    }

    void reset()
    {
        key_.reset();
        visual_.reset();
        revision_ = 0;
    }

    [[nodiscard]] const std::shared_ptr<const std::string> &visual() const noexcept
    {
        return visual_;
    }
    [[nodiscard]] std::uint64_t revision() const noexcept
    {
        return revision_;
    }

  private:
    std::optional<std::string> key_;
    std::shared_ptr<const std::string> visual_;
    std::uint64_t revision_ = 0;
};

struct WearTarget {
    std::uint64_t revision;
    WearPose pose;
    std::string_view skin;
};

using WearTargets =
    std::map<std::uint64_t, WearTarget>;  // The real wearer's runtime ID is only a lookup key.

struct WearActor {
    ActorUuid uuid;
    ActorId id;
};

class WearView {
  public:
    template <typename Spawn, typename Move, typename Reveal, typename Animate, typename Remove>
    void refresh(std::uint64_t viewer, const WearTargets &targets, ActorId &next, std::uint64_t tick,
                 Spawn spawn, Move move, Reveal reveal, Animate animate, Remove remove)
    {
        for (auto it = shown_.begin(); it != shown_.end();) {
            auto &entry = it->second;
            const auto found = targets.find(it->first);
            if (it->first == viewer || found == targets.end() || found->second.revision != entry.revision ||
                distanceSquared(found->second.pose.origin, entry.sent.origin) > 64.0F) {
                remove(entry.actor);
                it = shown_.erase(it);
                continue;
            }
            const auto &pose = found->second.pose;
            if (wearPoseChanged(entry.sent, pose)) {
                move(entry.actor.id, pose);
                entry.sent = pose;
            }
            if (!entry.revealed && tick >= entry.born + 20) {
                reveal(entry.actor.id);
                entry.revealed = true;
            }
            if (!entry.animated && tick >= entry.born + 30) {
                animate(entry.actor.id);
                entry.animated = true;
            }
            ++it;
        }
        for (const auto &[owner, target] : targets) {
            if (owner == viewer || shown_.contains(owner)) {
                continue;
            }
            const auto actor = spawn(next++, target);
            shown_.emplace(owner, Entry{actor, target.revision, tick, target.pose});
            break;  // Spread large PlayerList skin loads across ticks per observer.
        }
    }

    template <typename Remove> void clear(Remove remove)
    {
        for (const auto &[owner, entry] : shown_) {
            remove(entry.actor);
        }
        shown_.clear();
    }

  private:
    struct Entry {
        WearActor actor;
        std::uint64_t revision, born;
        WearPose sent;
        bool revealed = false;
        bool animated = false;
    };
    std::map<std::uint64_t, Entry> shown_;
};

}  // namespace leviskull
