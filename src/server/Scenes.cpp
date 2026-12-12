#include "Plugin.h"
#include "ServerMessages.h"
#include "appearance/Appearance.h"
#include "display/Spawn.h"
#include "display/StandProbe.h"
#include "protocol/FrameWire.h"
#include "protocol/Packets.h"

#include "ll/api/event/player/PlayerPlaceBlockEvent.h"
#include "ll/api/event/world/BlockChangedEvent.h"
#include "ll/api/io/Logger.h"
#include "ll/api/service/Bedrock.h"
#include "mc/server/ServerLevel.h"
#include "mc/world/item/ItemStack.h"
#include "mc/world/level/dimension/Dimension.h"

#include <utility>
#include <variant>

namespace leviskull {

namespace msg = messages;
using native::send;

static constexpr auto kPackHandshakeLifetime = std::chrono::seconds(90);

static bool primary(const Player& player) {
    return player.getClientSubId() == SubClientId::PrimaryClient;
}

void LeviSkull::onNetwork(const NetworkIdentifier& address, const native::Observation& event) {
    if (event.id != protocol::PacketId::ResourcePackStack) {
        mWearAudience.observe(address, event);
        return;
    }
    const std::scoped_lock lock(mPackMutex);
    const auto             now = Clock::now();
    std::erase_if(mHeadMaskConnections, [&](const auto& entry) { return entry.second <= now; });
    mHeadMaskConnections.erase(address);
    if (event.head_mask && mHeadMaskConnections.size() < 1024) {
        mHeadMaskConnections.emplace(address, now + kPackHandshakeLifetime);
    }
}

bool LeviSkull::takeHeadMask(const Player& player) {
    const std::scoped_lock lock(mPackMutex);
    auto                   connection = mHeadMaskConnections.extract(player.getNetworkIdentifier());
    return !connection.empty() && connection.mapped() > Clock::now();
}

void LeviSkull::expireStandConnections() {
    for (auto it = mStandConnections.begin(); it != mStandConnections.end();) {
        if (!it->second.joined && mTicks - it->second.seen > 200) {
            mStands.forget(it->second.token);
            it = mStandConnections.erase(it);
        } else {
            ++it;
        }
    }
}

void LeviSkull::joinDisplays(const Player& player) {
    if (!primary(player)) {
        return;
    }
    mFrames.join(player);
    const auto& address = player.getNetworkIdentifier();
    auto        it      = mStandConnections.find(address);
    if (it == mStandConnections.end() && mStandConnections.size() < 256) {
        it = mStandConnections.try_emplace(address, StandConnection{mNextStandClient++, mTicks, true}).first;
    }
    if (it != mStandConnections.end()) {
        it->second.joined = true;
        mStands.join(it->second.token);
    }
}

void LeviSkull::forgetDisplays(const Player& player) {
    if (!primary(player)) {
        return;
    }
    mFrames.forget(player);
    if (auto node = mStandConnections.extract(player.getNetworkIdentifier()); !node.empty()) {
        mStands.forget(node.mapped().token);
    }
}

std::optional<std::string>
LeviSkull::onScenePacket(const NetworkIdentifier& address, const Player* player, int id, std::string_view body) {
    std::optional<std::string> stand;
    if (StandDisplay::acceptsPacket(id) && !StandDisplay::sendingSynthetic()) {
        auto it = mStandConnections.find(address);
        if (it == mStandConnections.end() && mStandConnections.size() < 256
            && (id == standprobe::AddActor || id == standprobe::MobArmorEquipment || id == standprobe::SetActorData)) {
            // Preserve equipment or metadata that arrives before birth/PlayerJoin.
            it = mStandConnections.try_emplace(address, StandConnection{mNextStandClient++, mTicks, false}).first;
        }
        if (it != mStandConnections.end()) {
            static const StandDisplay::Send sendStand   = native::sendCurrent;
            auto                            observation = mStands.observe(it->second.token, id, body, sendStand);
            if (observation.seen) {
                it->second.seen = mTicks;
            }
            stand = std::move(observation.replacement);
        }
    }
    if (player
        && (id == protocol::kFrameBlockActorPacketId || id == protocol::kFrameSubChunkPacketId
            || id == protocol::kFrameLevelChunkPacketId || id == standprobe::ChangeDimension)) {
        if (auto frame = mFrames.observe(*player, address, id, body)) {
            return frame;
        }
    }
    return stand;
}

void LeviSkull::indexStandPlayers(std::span<Player* const> players, StandAudience audience) {
    for (const auto* player : players) {
        if (!primary(*player)) {
            continue;
        }
        if (const auto it = mStandConnections.find(player->getNetworkIdentifier()); it != mStandConnections.end()) {
            const auto id = it->second.token;
            if (audience == StandAudience::Due && !mStands.needsClient(id)) {
                continue;
            }
            if (mStandPlayers.try_emplace(id, player).second) {
                mStandClientIds.push_back(id);
            }
        }
    }
}

void LeviSkull::sendToStandPlayer(StandClientId id, const protocol::Packet& packet) const {
    if (const auto it = mStandPlayers.find(id); it != mStandPlayers.end()) {
        send(*it->second, packet);
    }
}

void LeviSkull::refreshDisplays(TickPlayers& audience) {
    if (mTicks % 40 == 0) {
        expireStandConnections();
    }
    const bool hasStands = mStands.needsClients();
    const bool hasFrames = mFrames.needsPlayers();
    const auto players   = hasStands || hasFrames ? audience.get() : std::span<Player* const>{};
    const auto load      = [this](std::string_view key) { return mSkins.animated(*mStore, key); };
    try {
        if (hasStands) {
            indexStandPlayers(players, StandAudience::Due);
        }
        mStands.refresh(mStandClientIds, load, mNextActor, [this](StandClientId id, const protocol::Packet& packet) {
            sendToStandPlayer(id, packet);
        });
    } catch (const std::exception& error) {
        logger().warn("LeviSkull armor-stand display refresh: {}", error.what());
    }
    mStandPlayers.clear();
    mStandClientIds.clear();
    try {
        mFrames.refresh(players, load, mNextActor);
    } catch (const std::exception& error) {
        logger().warn("LeviSkull item-frame display refresh: {}", error.what());
    }
}

void LeviSkull::clearDisplays() {
    const auto players = onlinePlayers();
    try {
        // Sleeping stands still own client-side actors and may be hiding vanilla equipment.
        indexStandPlayers(players, StandAudience::All);
        mStands.clear([this](StandClientId id, const protocol::Packet& packet) { sendToStandPlayer(id, packet); });
    } catch (const std::exception& error) {
        logger().warn("LeviSkull armor-stand display cleanup: {}", error.what());
    }
    mStandPlayers.clear();
    mStandClientIds.clear();
    try {
        mFrames.clear(players);
    } catch (const std::exception& error) {
        logger().warn("LeviSkull item-frame display cleanup: {}", error.what());
    }
    mStandConnections.clear();
}

const std::string& LeviSkull::dimensionKey(Dimension& dimension) {
    const int id = dimension.getDimensionId();
    if (const auto it = mDimensions.find(id); it != mDimensions.end()) {
        return it->second;
    }
    return mDimensions.emplace(id, ll::service::getLevel()->getLevelId() + ':' + dimension.mTypeId.get()).first->second;
}

void LeviSkull::onPlace(ll::event::PlayerPlacedBlockEvent& event) {
    if (!native::headBlock(event.placedBlock())) {
        return;
    }
    const auto&    player = event.self();
    const auto&    block  = event.pos();
    const BlockPos pos{block.x, block.y, block.z};
    const auto [dx, dz] = native::headWallSide(event.placedBlock());
    std::optional<Head> placement;
    if (auto key = native::skullKey(player.getSelectedItem()); key && mStore->hasSkin(*key)) {
        placement = Head{std::move(*key), headFacing(player.getRotation().y, dx, dz)};
    }
    mPending.set(player.getDimensionId(), pos, true, std::move(placement));
}

void LeviSkull::onBlockChanged(ll::event::BlockChangedEvent& event) {
    const auto&    block = event.pos();
    const BlockPos pos{block.x, block.y, block.z};
    const int      dimension = event.blockSource().getDimensionId();
    mSceneBlocks.invalidate(dimension, pos);
    if (event.layer() != 0) {
        return;
    }
    if (!native::headBlock(event.previousBlock()) || native::headBlock(event.newBlock())) {
        return;
    }
    mPending.set(dimension, pos, false);
}

void LeviSkull::commitPending() {
    if (mPending.empty()) {
        return;
    }
    const auto world = ll::service::getLevel();
    if (!world) {
        return;
    }
    bool complete = true;
    world->forEachDimension([&](Dimension& dimension) {
        const int   dim    = dimension.getDimensionId();
        const auto& name   = dimensionKey(dimension);
        const auto& region = dimension.getBlockSourceFromMainChunkSource();
        complete           = mPending.commitDimension(
            dim, name, [&](BlockPos pos) { return mSceneBlocks.kind(region, dim, pos); }, *mStore, mChunks);
        return complete && !mPending.empty();
    });
    if (complete) {
        mPending.clear();
    }
}

static void removeHeadActor(const Player& viewer, const HeadActor& actor) {
    for (const auto& packet : protocol::despawnAvatar(actor.uuid, actor.id)) {
        send(viewer, packet);
    }
}

void LeviSkull::clearView(const Player& viewer, Viewer& state) {
    state.view.clear([&viewer](const HeadActor& actor) { removeHeadActor(viewer, actor); });
}

void LeviSkull::refreshViewer(const Player& player, Viewer& state, protocol::SpawnBatch& batch) {
    auto&     dimension = player.getDimension();
    const int dim       = dimension.getDimensionId();
    state.dimension     = dim;
    const auto& region  = dimension.getBlockSourceFromMainChunkSource();
    const auto& name    = dimensionKey(dimension);
    auto        center  = native::feet(player);
    center.x -= 0.5F;
    center.z -= 0.5F;
    const auto nearby = mChunks.nearby(
        name,
        center,
        kRadius,
        NearbyHeads::Capacity,
        [&](ChunkPos chunk) { return mStore->loadChunk(name, chunk); },
        [&](BlockPos pos, const Head&) { return mSceneBlocks.kind(region, dim, pos) == BlockKind::Head; },
        mFrame);
    state.view.refresh(
        nearby,
        mNextActor,
        mFrame,
        1,
        [&](ActorId actor, BlockPos pos, const Head& head) -> std::optional<HeadActor> {
            if (mSceneBlocks.kind(region, dim, pos) != BlockKind::Head) {
                return std::nullopt;
            }
            const auto skin = mSkins.get(*mStore, head.skin_key, state.head_mask);
            if (!skin) {
                return std::nullopt;
            }
            const auto uuid = randomActorUuid();
            const auto emit = [&](const protocol::Packet& packet) { send(player, packet); };
            if (const auto* model = std::get_if<HeadModel>(skin.get())) {
                const auto packets = protocol::spawnModel(uuid,
                                                          actor,
                                                          modelPosition(pos, head.facing),
                                                          head.facing.yaw,
                                                          head.skin_key,
                                                          *model,
                                                          protocol::kSkinEngineVersion);
                sendSpawn(uuid, actor, packets[0], packets[1], emit);
                return HeadActor{actor, mFrame + 2, uuid};
            }
            const auto* persona = std::get_if<PersonaVisual>(skin.get());
            const bool  masked  = persona && state.head_mask;
            const auto& wire    = persona ? persona->wire : std::get<ClassicVisual>(*skin).wire;
            const auto  mode    = masked ? protocol::PersonaPlacement::Masked : protocol::PersonaPlacement::Animated;
            const auto  add     = protocol::addPlacedPersona(uuid, actor, pos, head.facing, mode);
            sendSpawn(uuid, actor, batch.list(uuid, actor, {skin, &wire}), add, emit);
            const auto reveal = mFrame + kPersonaHeadRevealFrames;
            return HeadActor{actor, reveal, uuid, masked ? 0 : reveal + 2};
        },
        [&](ActorId actor) { send(player, protocol::reveal(actor)); },
        [&](const HeadActor& actor) { removeHeadActor(player, actor); },
        [&](ActorId actor) {
            for (const auto& packet : protocol::animatePersonaHead(actor)) {
                send(player, packet);
            }
        });
}

} // namespace leviskull
