#include "Plugin.h"
#include "ServerMessages.h"
#include "appearance/SkinKey.h"
#include "display/Spawn.h"
#include "protocol/Packets.h"

#include "ll/api/io/Logger.h"
#include "mc/legacy/ActorRuntimeID.h"
#include "mc/world/item/ItemStack.h"

#include <utility>

namespace leviskull {

namespace msg = messages;
using native::send;

static constexpr std::uint64_t kWearReconcileTicks = 20;

void LeviSkull::readHelmet(const Player& player, HelmetWear& state) {
    auto key = native::skullKey(player.getArmor(SharedTypes::Legacy::ArmorSlot::Head));
    if (key && !canAnimateSkin(*key)) {
        key.reset();
    }
    state.update(std::move(key), mWearRevision, [&](std::string_view id) { return mSkins.animated(*mStore, id); });
}

void LeviSkull::removeWear(const Player& player, const WearActor& actor) {
    for (const auto& packet : protocol::despawnAvatar(actor.uuid, actor.id)) {
        send(player, packet);
    }
}

void LeviSkull::clearWear(const Player& player, Viewer& state) {
    state.wear.clear([&](const WearActor& actor) { removeWear(player, actor); });
}

void LeviSkull::refreshWear(TickPlayers& audience) {
    ++mWearTick;
    const bool reconcile = mTicks % kWearReconcileTicks == 0;
    mWearAudience.takeEquipmentChanges(mWearDirty);
    if (!reconcile && mWearDirty.empty() && !mHadWorn) {
        return;
    }
    const bool previously_worn = std::exchange(mHadWorn, false);
    try {
        const auto players = audience.get();
        mActiveWear.clear();
        for (const auto* owner : players) {
            const auto it = mViewers.find(owner->getUuid());
            if (it == mViewers.end() || !owner->isAlive()) {
                continue;
            }
            const auto runtime = owner->getRuntimeID().rawID;
            auto&      helmet  = it->second.helmet;
            if (reconcile || mWearDirty.contains(runtime)) {
                readHelmet(*owner, helmet);
            }
            if (!helmet.visual()) {
                continue;
            }
            mHadWorn = true;
            if (it->second.ready_frame > mFrame || owner->isSneaking() || owner->isGliding() || owner->isFlying()
                || owner->isInWater() || owner->isSpectator()) {
                continue;
            }
            const auto& address  = owner->getNetworkIdentifier();
            const auto  feet     = native::feet(*owner);
            const auto& rotation = owner->getRotation();
            const auto  pose     = wearPose(feet, rotation.x, rotation.y);
            if (pose) {
                mActiveWear.add({{runtime, address, static_cast<int>(owner->getDimensionId()), feet},
                                 {helmet.revision(), *pose, helmet.visual()}});
            }
        }
        if (!previously_worn && !mHadWorn) {
            return;
        }
        protocol::SpawnBatch batch;
        for (const auto* viewer : players) {
            const auto it = mViewers.find(viewer->getUuid());
            if (it == mViewers.end() || it->second.ready_frame > mFrame) {
                continue;
            }
            const auto dimension = mActiveWear.empty() ? 0 : static_cast<int>(viewer->getDimensionId());
            const auto sources   = mActiveWear.inDimension(dimension);
            if (sources.empty() && it->second.wear.empty()) {
                continue;
            }
            const auto viewer_id = viewer->getRuntimeID().rawID;
            const auto targets =
                sources.empty() ? WearTargets{}
                                : mWearAudience.select(
                                      {viewer_id, viewer->getNetworkIdentifier(), dimension, native::feet(*viewer)},
                                      sources,
                                      kRadius * kRadius);
            it->second.wear.refresh(
                viewer_id,
                targets,
                mNextActor,
                mWearTick,
                [&](ActorId id, const WearTarget& target) {
                    const WearActor actor{randomActorUuid(), id};
                    const auto      add = protocol::addWornPersona(actor.uuid, id, target.pose);
                    sendSpawn(actor.uuid,
                              id,
                              batch.list(actor.uuid, id, target.skin),
                              add,
                              [&](const protocol::Packet& packet) { send(*viewer, packet); });
                    return actor;
                },
                [&](ActorId id, const WearPose& pose) { send(*viewer, protocol::moveWornPersona(id, pose)); },
                [&](ActorId id) { send(*viewer, protocol::reveal(id)); },
                [&](ActorId id) {
                    for (const auto& packet : protocol::animatePersonaHead(id)) {
                        send(*viewer, packet);
                    }
                },
                [&](const WearActor& actor) { removeWear(*viewer, actor); });
        }
    } catch (const std::exception& error) {
        mHadWorn = true;
        logger().error("{}", msg::kRefreshWearFailed.get(serverLanguage(), error.what()));
    }
    mActiveWear.clear();
}

} // namespace leviskull
