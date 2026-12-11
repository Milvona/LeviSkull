#include "WearAudience.h"

#include "Native.h"
#include "protocol/Packets.h"

#include "mc/legacy/ActorRuntimeID.h"
#include "mc/world/actor/player/Player.h"

namespace leviskull {

void WearAudience::addPlayer(const Player& player) {
    const auto             unique  = player.getOrCreateUniqueID().rawID;
    const auto             runtime = player.getRuntimeID().rawID;
    const std::scoped_lock lock(mMutex);
    if (const auto it = mIds.find(unique); it != mIds.end() && it->second != runtime) {
        forgetRuntime(it->second);
    }
    mIds.insert_or_assign(unique, runtime);
    mEquipment.watch(runtime);
}

void WearAudience::forgetPlayer(const Player& player) {
    const auto             unique  = player.getOrCreateUniqueID().rawID;
    const auto&            address = player.getNetworkIdentifier();
    const std::scoped_lock lock(mMutex);
    if (const auto it = mIds.find(unique); it != mIds.end()) {
        forgetRuntime(it->second);
        mIds.erase(it);
    }
    mViewers.erase(address);
    mChanged.erase(address);
}

void WearAudience::observe(const NetworkIdentifier& address, const native::Observation& event) {
    using protocol::PacketId;
    constexpr std::size_t  connectionLimit = 1024;
    constexpr std::size_t  visibleLimit    = 1024;
    const std::scoped_lock lock(mMutex);
    switch (event.id) {
    case PacketId::MobArmorEquipment:
        mEquipment.mark(event.runtime);
        break;
    case PacketId::AddPlayer: {
        auto it = mViewers.find(address);
        if (it == mViewers.end() && mViewers.size() < connectionLimit) {
            it = mViewers.try_emplace(address).first;
        }
        if (it != mViewers.end() && it->second.size() < visibleLimit) {
            it->second.insert(event.runtime);
        }
        break;
    }
    case PacketId::RemoveActor: {
        const auto target = mIds.find(event.unique);
        const auto it     = mViewers.find(address);
        if (target != mIds.end() && it != mViewers.end()) {
            it->second.erase(target->second);
        }
        break;
    }
    case PacketId::ChangeDimension:
        mViewers.erase(address);
        mChanged.insert(address);
        break;
    default:
        break;
    }
}

bool WearAudience::takeDimensionChange(const NetworkIdentifier& address) {
    const std::scoped_lock lock(mMutex);
    return mChanged.erase(address) != 0;
}

void WearAudience::takeEquipmentChanges(EquipmentChanges::Ids& out) {
    out.clear();
    const std::scoped_lock lock(mMutex);
    mEquipment.swapPending(out);
}

WearTargets WearAudience::select(const WearClient<NetworkIdentifier>&           viewer,
                                 std::span<const ActiveWear<NetworkIdentifier>> active,
                                 float                                          radiusSquared) const {
    if (active.empty()) {
        return {};
    }
    // One lookup per recipient; do not call the game world or send packets under this lock.
    const std::scoped_lock lock(mMutex);
    const auto             known = mViewers.find(viewer.address);
    return known == mViewers.end() || known->second.empty()
               ? WearTargets{}
               : selectWearTargets(viewer, active, radiusSquared, known->second);
}

void WearAudience::clear() {
    const std::scoped_lock lock(mMutex);
    mViewers.clear();
    mIds.clear();
    mChanged.clear();
    mEquipment = {};
}

void WearAudience::forgetRuntime(std::uint64_t runtime) {
    mEquipment.forget(runtime);
    for (auto& [address, known] : mViewers) {
        known.erase(runtime);
    }
}

} // namespace leviskull
