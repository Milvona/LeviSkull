#pragma once

#include "world/Head.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace leviskull {

struct WearPose {
    Point origin;
    float pitch;
    float yaw;
};

[[nodiscard]] inline std::optional<WearPose> wearPose(Point feet, float pitch, float yaw) {
    if (!std::isfinite(feet.x) || !std::isfinite(feet.y) || !std::isfinite(feet.z) || !std::isfinite(pitch)
        || !std::isfinite(yaw)) {
        return std::nullopt;
    }
    feet.y += 1.5F; // Standing neck pivot; this is not the wire height offset.
    return WearPose{feet, std::clamp(pitch, -90.0F, 90.0F), std::remainder(yaw, 360.0F)};
}

[[nodiscard]] inline float distanceSquared(Point a, Point b) {
    const auto x = a.x - b.x, y = a.y - b.y, z = a.z - b.z;
    return x * x + y * y + z * z;
}

[[nodiscard]] inline bool wearPoseChanged(const WearPose& a, const WearPose& b) {
    constexpr float position = 1.0F / 256.0F;
    constexpr float angle    = 0.25F;
    return distanceSquared(a.origin, b.origin) >= position * position || std::abs(a.pitch - b.pitch) >= angle
           || std::abs(std::remainder(a.yaw - b.yaw, 360.0F)) >= angle;
}

// Network notifications only mark known players dirty. Inventory is read on the main thread.
class EquipmentChanges {
public:
    using Ids = std::unordered_set<std::uint64_t>;

    void watch(std::uint64_t id) {
        mWatched.insert(id);
        mDirty.insert(id);
    }

    void forget(std::uint64_t id) {
        mWatched.erase(id);
        mDirty.erase(id);
    }

    void mark(std::uint64_t id) {
        if (mWatched.contains(id)) {
            mDirty.insert(id);
        }
    }

    // Swap with an already-cleared buffer so the consumer can clear IDs outside the network lock.
    void swapPending(Ids& empty) noexcept {
        if (!mDirty.empty()) {
            mDirty.swap(empty);
        }
    }

private:
    Ids mWatched, mDirty;
};

class HelmetWear {
public:
    template <typename Load> void update(std::optional<std::string> key, std::uint64_t& sequence, Load load) {
        if (key == mKey && (!key || mVisual)) {
            return;
        }
        reset();
        if (key) {
            mVisual = load(*key);
            mKey    = std::move(key);
            if (mVisual) {
                mRevision = ++sequence;
            }
        }
    }

    void reset() {
        mKey.reset();
        mVisual.reset();
        mRevision = 0;
    }

    [[nodiscard]] const std::shared_ptr<const std::string>& visual() const noexcept { return mVisual; }
    [[nodiscard]] std::uint64_t                             revision() const noexcept { return mRevision; }

private:
    std::optional<std::string>         mKey;
    std::shared_ptr<const std::string> mVisual;
    std::uint64_t                      mRevision = 0;
};

struct WearTarget {
    std::uint64_t                      revision;
    WearPose                           pose;
    std::shared_ptr<const std::string> skin;
};

// Sources own the skin for the tick. Borrow only from the completed, immutable source list;
// selecting eight owners for every viewer must not take eight shared ownership references.
class WearTargets {
public:
    using Entry                           = std::pair<std::uint64_t, const WearTarget*>;
    static constexpr std::size_t Capacity = 8;

    void add(std::uint64_t, const WearTarget&&) = delete;
    void add(std::uint64_t owner, const WearTarget& target) noexcept {
        if (full()) {
            return;
        }
        const auto list = entries();
        const auto slot = std::ranges::lower_bound(list, owner, std::ranges::less{}, &Entry::first);
        if (slot != list.end() && slot->first == owner) {
            return;
        }
        const auto  position  = slot - list.begin();
        auto* const insertion = mEntries.data() + position;
        auto* const end       = mEntries.data() + mSize;
        std::move_backward(insertion, end, end + 1);
        *insertion = {owner, &target};
        ++mSize;
    }

    [[nodiscard]] std::span<const Entry> entries() const noexcept { return {mEntries.data(), mSize}; }
    [[nodiscard]] bool                   full() const noexcept { return mSize == mEntries.size(); }
    [[nodiscard]] const WearTarget*      find(std::uint64_t owner) const noexcept {
        const auto list = entries();
        const auto it   = std::ranges::lower_bound(list, owner, std::ranges::less{}, &Entry::first);
        return it != list.end() && it->first == owner ? it->second : nullptr;
    }

private:
    std::array<Entry, Capacity> mEntries{};
    std::size_t                 mSize = 0;
};

template <typename Address> struct WearClient {
    std::uint64_t id;
    Address       address;
    int           dimension;
    Point         feet;
};

template <typename Address> struct ActiveWear {
    WearClient<Address> client;
    WearTarget          target;
};

template <typename Address> class WearSources {
public:
    void add(ActiveWear<Address> source) {
        const int  dimension = source.client.dimension;
        const auto index     = find(dimension);
        if (index < mUsed) {
            mBuckets[index].owners.push_back(std::move(source));
            return;
        }
        if (mUsed == mBuckets.size()) {
            mBuckets.emplace_back();
        }
        auto& bucket     = mBuckets[mUsed];
        bucket.dimension = dimension;
        bucket.owners.push_back(std::move(source));
        ++mUsed;
    }

    [[nodiscard]] bool empty() const noexcept { return mUsed == 0; }

    [[nodiscard]] std::span<const ActiveWear<Address>> inDimension(int dimension) const noexcept {
        const auto index = find(dimension);
        return index < mUsed ? std::span<const ActiveWear<Address>>(mBuckets[index].owners)
                             : std::span<const ActiveWear<Address>>{};
    }

    void clear() noexcept {
        for (auto& bucket : std::span(mBuckets).first(mUsed)) {
            bucket.owners.clear();
        }
        mUsed = 0;
    }

private:
    struct Bucket {
        int                              dimension = 0;
        std::vector<ActiveWear<Address>> owners;
    };

    [[nodiscard]] std::size_t find(int dimension) const noexcept {
        // Only the live prefix participates; reusing buckets keeps their allocations between ticks.
        for (std::size_t i = 0; i < mUsed; ++i) {
            if (mBuckets[i].dimension == dimension) {
                return i;
            }
        }
        return mUsed;
    }

    std::vector<Bucket> mBuckets;
    std::size_t         mUsed = 0;
};

template <typename Address, typename Known>
[[nodiscard]] WearTargets selectWearTargets(const WearClient<Address>&           viewer,
                                            std::span<const ActiveWear<Address>> active,
                                            float                                radiusSquared,
                                            const Known&                         known) {
    WearTargets result;
    for (const auto& [owner, target] : active) {
        if (owner.id == viewer.id || owner.dimension != viewer.dimension
            || !(distanceSquared(viewer.feet, owner.feet) <= radiusSquared) || !known.contains(owner.id)
            || owner.address == viewer.address) {
            continue;
        }
        result.add(owner.id, target);
        if (result.full()) {
            break;
        }
    }
    return result;
}

struct WearActor {
    ActorUuid uuid;
    ActorId   id;
};

class WearView {
public:
    [[nodiscard]] bool empty() const noexcept { return mShown.empty(); }

    template <typename Spawn, typename Move, typename Reveal, typename Animate, typename Remove>
    void refresh(std::uint64_t      viewer,
                 const WearTargets& targets,
                 ActorId&           next,
                 std::uint64_t      tick,
                 Spawn              spawn,
                 Move               move,
                 Reveal             reveal,
                 Animate            animate,
                 Remove             remove) {
        for (auto it = mShown.begin(); it != mShown.end();) {
            auto&      entry = it->second;
            const auto found = targets.find(it->first);
            if (it->first == viewer || !found || found->revision != entry.revision
                || distanceSquared(found->pose.origin, entry.sent.origin) > 64.0F) {
                remove(entry.actor);
                it = mShown.erase(it);
                continue;
            }
            const auto& pose = found->pose;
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
        for (const auto& [owner, target] : targets.entries()) {
            if (owner == viewer || mShown.contains(owner)) {
                continue;
            }
            const auto actor = spawn(next++, *target);
            mShown.emplace(owner, Entry{actor, target->revision, tick, target->pose});
            break; // Spread large PlayerList skin loads across ticks per observer.
        }
    }

    template <typename Remove> void clear(Remove remove) {
        for (const auto& [owner, entry] : mShown) {
            remove(entry.actor);
        }
        mShown.clear();
    }

private:
    struct Entry {
        WearActor     actor;
        std::uint64_t revision, born;
        WearPose      sent;
        bool          revealed = false;
        bool          animated = false;
    };
    std::map<std::uint64_t, Entry> mShown;
};

} // namespace leviskull
