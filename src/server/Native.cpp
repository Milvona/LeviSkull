#include "Native.h"

#include "appearance/Appearance.h"
#include "appearance/SkinKey.h"
#include "display/StandProbe.h"
#include "protocol/FrameWire.h"
#include "protocol/OutboundWire.h"
#include "protocol/Packets.h"

#include "ll/api/memory/Hook.h"
#include "ll/api/service/Bedrock.h"
#include "mc/deps/core/utility/BinaryStream.h"
#include "mc/deps/nbt/CompoundTag.h"
#include "mc/deps/nbt/StringTag.h"
#include "mc/deps/shared_types/persona/ArmSizeType.h"
#include "mc/legacy/ActorRuntimeID.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/NetworkSystem.h"
#include "mc/network/ServerNetworkHandler.h"
#include "mc/network/packet/BlockActorDataPacket.h"
#include "mc/network/packet/PlayerSkinPacket.h"
#include "mc/safety/RedactableString.h"
#include "mc/server/ServerPlayer.h"
#include "mc/world/actor/player/Player.h"
#include "mc/world/actor/player/PlayerListEntry.h"
#include "mc/world/actor/player/SerializedSkinImpl.h"
#include "mc/world/item/ItemStack.h"
#include "mc/world/item/NetworkItemStackDescriptor.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/block/Block.h"
#include "mc/world/level/block/VanillaStates.h"

#include <Windows.h>

#include <atomic>
#include <format>
#include <memory>
#include <mutex>
#include <stdexcept>

namespace leviskull::native {
namespace {

constexpr std::string_view kHead = "minecraft:player_head";
struct Observers {
    Observer     player;
    WireObserver scene;
};
std::atomic<std::shared_ptr<const Observers>> observers;
std::atomic<DWORD>                            scene_thread{};

struct QueuedPacket {
    std::shared_ptr<::Packet> packet;
    std::string               datagram;
};

thread_local bool                       internal_send = false;
thread_local const NetworkIdentifier*   recipient     = nullptr;
thread_local std::vector<QueuedPacket>* outgoing      = nullptr;

const SerializedSkinRef* currentSkin(const Player& player) {
    const auto& entries = player.getLevel().getPlayerList();
    if (const auto it = entries.find(player.getUuid()); it != entries.end()) {
        const auto& current = it->second.mSkin.get();
        if (current.mSkinImpl.get()) {
            return &current;
        }
    }
    return player.mSkin.get();
}

[[nodiscard]] std::shared_ptr<::Packet> decode(const protocol::Packet& wire) {
    const auto id     = static_cast<MinecraftPacketIds>(wire.id);
    auto       packet = MinecraftPackets::createPacket(id);
    if (!packet) {
        throw std::runtime_error("LeviSkull: unknown outgoing packet " + std::to_string(static_cast<int>(id)));
    }
    ReadOnlyBinaryStream stream(wire.payload, false);
    const auto           result = packet->_read(stream);
    if (!result || !stream.ensureReadCompleted()) {
        throw std::runtime_error(std::format("LeviSkull: BDS rejected outgoing packet {} after {}/{} bytes: {}",
                                             static_cast<int>(id),
                                             stream.mReadPointer,
                                             wire.payload.size(),
                                             result ? "unconsumed or invalid bytes" : result.error().code().message()));
    }
    return packet;
}

bool observes(int id) noexcept {
    switch (id) {
    case 7:
    case 12:
    case 13:
    case 14:
    case 18:
    case 32:
    case 39:
    case 56:
    case 58:
    case 61:
    case 111:
    case 174:
        return true;
    default:
        return false;
    }
}

void playerObservation(const Observer& callback, const NetworkIdentifier& address, int id, std::string_view body) {
    if (!callback) {
        return;
    }
    using protocol::PacketId;
    Observation event{static_cast<PacketId>(id)};
    switch (event.id) {
    case PacketId::AddPlayer:
        if (auto runtime = protocol::addedPlayerRuntimeId(body);
            runtime && *runtime && *runtime < static_cast<std::uint64_t>(kFirstActor)) {
            event.runtime = *runtime;
        } else {
            return;
        }
        break;
    case PacketId::RemoveActor:
        if (auto unique = protocol::removedActorId(body); unique && *unique < kFirstActor) {
            event.unique = *unique;
        } else {
            return;
        }
        break;
    case PacketId::MobArmorEquipment:
        if (auto runtime = protocol::armorOwnerRuntimeId(body)) {
            event.runtime = *runtime;
        } else {
            return;
        }
        break;
    case PacketId::ChangeDimension:
        break;
    case PacketId::ResourcePackStack:
        event.head_mask = protocol::requiresHeadMaskPack(body);
        break;
    default:
        return;
    }
    callback(address, event);
}

LL_TYPE_INSTANCE_HOOK(ObserveServerSend,
                      ll::memory::HookPriority::Low,
                      NetworkSystem,
                      &NetworkSystem::_sendInternal,
                      void,
                      const NetworkIdentifier& address,
                      const ::Packet&          packet,
                      const std::string&       datagram) {
    if (internal_send || outgoing) {
        return origin(address, packet, datagram);
    }
    const auto id = static_cast<int>(packet.getId());
    if (!observes(id)) {
        return origin(address, packet, datagram);
    }
    const auto listening = observers.load(std::memory_order_acquire);
    if (!listening) {
        return origin(address, packet, datagram);
    }
    const auto parsed = outboundWire(datagram, static_cast<unsigned>(id));
    if (!parsed || parsed->recipient != 0) {
        return origin(address, packet, datagram);
    }

    // Player-wear and pack bookkeeping owns its own synchronization; the visual
    // world and SQLite are consulted only on the recorded logical server thread.
    try {
        playerObservation(listening->player, address, id, parsed->body);
    } catch (...) {}
    if (!listening->scene || !onSceneThread() || id == 7 || id == 12) {
        return origin(address, packet, datagram);
    }

    std::vector<QueuedPacket>  prepared;
    std::optional<std::string> replacement;
    {
        struct Scope {
            Scope(const NetworkIdentifier& address, std::vector<QueuedPacket>& buffer) {
                recipient = &address;
                outgoing  = &buffer;
            }
            ~Scope() {
                recipient = nullptr;
                outgoing  = nullptr;
            }
        } scope(address, prepared);
        try {
            const Player* player = nullptr;
            // Stand tracking is keyed by connection and starts before PlayerJoin.
            // Only the frame observer and dimension reset need a world/player lookup.
            if (id == 56 || id == 58 || id == 174 || id == 61) {
                if (auto handler = ll::service::getServerNetworkHandler()) {
                    player = handler->_getServerPlayer(address, SubClientId::PrimaryClient);
                }
            }
            if (auto body = listening->scene(address, player, id, parsed->body);
                body && (id == 32 || id == 56) && !body->empty() && body->size() <= 256 * 1024) {
                replacement.emplace(datagram.substr(0, parsed->header_size));
                replacement->append(*body);
            }
        } catch (...) {
            replacement.reset(); // Optional observers must not block vanilla traffic.
        }
    }
    // Do not call NetworkSystem::send here: it may overwrite the BDS shared
    // serialization buffer and compress the wrong frame for subsequent recipients.
    for (const auto& next : prepared) {
        origin(address, *next.packet, next.datagram);
    }
    origin(address, packet, replacement ? *replacement : datagram);
}

} // namespace

Point feet(const Player& player) {
    const auto pos = player.getFeetPos();
    return {pos.x, pos.y, pos.z};
}

std::optional<Texture> texture(const Player& player) {
    const auto* skin = currentSkin(player);
    if (!skin || !skin->mSkinImpl.get()) {
        return std::nullopt;
    }
    const auto& visual = skin->mSkinImpl.get()->mObject;
    const auto& image  = visual.mSkinImage.get();
    const auto& bytes  = image.mImageBytes;
    if (bytes.size() == 0) {
        return std::nullopt;
    }
    return captureTexture({reinterpret_cast<const char*>(bytes.data()), bytes.size()},
                          static_cast<int>(image.mWidth),
                          static_cast<int>(image.mHeight),
                          4,
                          visual.mArmSizeType == SharedTypes::persona::ArmSizeType::Slim);
}

static std::shared_ptr<const AvatarAppearance> snapshot(const SerializedSkinRef& skin, const mce::UUID& id) {
    auto packet = MinecraftPackets::createPacket(static_cast<MinecraftPacketIds>(protocol::PacketId::PlayerSkin));
    if (!packet || !skin.mSkinImpl.get()) {
        return {};
    }
    auto& typed       = static_cast<PlayerSkinPacket&>(*packet);
    typed.mUUID       = id;
    typed.mSkin.get() = skin;
    std::string  buffer;
    BinaryStream stream(buffer);
    packet->write(stream);
    const auto view = readPlayerAppearance(buffer);
    if (!view) {
        return {};
    }
    return std::make_shared<const AvatarAppearance>(previewAppearance(*view));
}

std::shared_ptr<const AvatarAppearance> appearance(const Player& player) {
    const auto* skin = currentSkin(player);
    return skin ? snapshot(*skin, player.getUuid()) : nullptr;
}

std::pair<int, int> headWallSide(const Block& block) {
    const auto side = block.getState<int>(VanillaStates::FacingDirection());
    if (side == 2) {
        return {0, -1};
    }
    if (side == 3) {
        return {0, 1};
    }
    if (side == 4) {
        return {-1, 0};
    }
    if (side == 5) {
        return {1, 0};
    }
    return {0, 0};
}

bool headBlock(const Block& block) {
    return block.getTypeName() == kHead;
}

std::optional<std::string> skullKey(const ItemStack& item) {
    if (!item.mUserData || item.isNull() || item.getTypeName() != kHead) {
        return std::nullopt;
    }
    const auto* value = item.mUserData->get(kSkinTag);
    if (value && value->getId() == Tag::Type::String) {
        const auto& key = static_cast<const StringTag&>(*value);
        if (skinKind(std::string_view(key.data(), key.size()))) {
            return key;
        }
    }
    return std::nullopt;
}

bool give(Player& player, const std::string& key, std::string_view title) {
    ItemStack item;
    item.reinit(kHead, 1, 0);
    if (item.isNull()) {
        throw std::runtime_error("LeviSkull: BDS could not create minecraft:player_head");
    }
    item.setCustomName(Bedrock::Safety::RedactableString(std::string(title)));
    if (!item.mUserData) {
        item.mUserData = std::make_unique<CompoundTag>();
    }
    item.mUserData->putString(std::string(kSkinTag), key);
    if (!player.add(item)) {
        return false;
    }
    return true;
}

void sendCurrent(const protocol::Packet& wire) {
    if (!outgoing || !recipient) {
        throw std::logic_error("No active LeviSkull outbound recipient");
    }
    if (outgoing->size() >= 192) {
        throw std::runtime_error("LeviSkull per-packet render send limit reached");
    }
    const auto id     = static_cast<unsigned>(wire.id);
    auto       packet = decode(wire);
    outgoing->push_back({std::move(packet), primaryOutbound(id, wire.payload)});
}

void send(const Player& player, const protocol::Packet& packet) {
    if (outgoing) {
        if (!recipient || !(player.getNetworkIdentifier() == *recipient)
            || player.getClientSubId() != SubClientId::PrimaryClient) {
            throw std::logic_error("LeviSkull ordered send does not match the current primary recipient");
        }
        sendCurrent(packet);
        return;
    }
    struct Synthetic {
        bool old = std::exchange(internal_send, true);
        ~Synthetic() { internal_send = old; }
    } guard;
    decode(packet)->sendTo(player);
}

bool selfTest() {
    ItemStack head;
    head.reinit(kHead, 1, 0);
    if (head.isNull() || head.getTypeName() != kHead) {
        return false;
    }
    const auto uuid  = randomActorUuid();
    const auto check = [](const auto& packets, std::string_view stage) {
        try {
            for (const auto& packet : packets) {
                (void)decode(packet);
            }
        } catch (const std::exception& error) {
            throw std::runtime_error(std::format("{}: {}", stage, error.what()));
        }
    };
    (void)decode(protocol::reveal(kFirstActor));
    (void)decode(protocol::remove(kFirstActor));

    // Exercise the real server skin encoder, not just the wire parser fixtures.
    const auto stock  = SerializedSkinRef::createTrustedDefaultSerializedSkin();
    const auto avatar = snapshot(stock, mce::UUID{1, 2});
    if (!avatar) {
        throw std::runtime_error("LeviSkull: native player skin serialization did not round-trip");
    }
    check(protocol::spawnAvatar(uuid, kFirstActor, {0.5F, 64.0F, 0.5F}, 45.0F, *avatar), "stock avatar");
    const auto classic = captureTexture(std::string(64 * 64 * 4, '\xff'), 64, 64, 4);
    if (!classic) {
        return false;
    }
    const auto visual = std::make_shared<const std::string>(protocol::serializeClassicSkin(
        classic->key, classic->skin.rgba, protocol::kSkinEngineVersion, classic->skin.slim));
    check(protocol::spawnPlacedPersona(
              uuid, kFirstActor, {0, 64, 0}, {0, 0, 0}, *visual, protocol::PersonaPlacement::Animated),
          "full classic skull");
    protocol::SpawnBatch batch;
    (void)decode(batch.list(uuid, kFirstActor, visual));
    (void)decode(batch.list(randomActorUuid(), kFirstActor + 1, visual));
    check(protocol::animateFramedHead(kFirstActor, 1, 3), "item-frame animation");
    check(std::array{protocol::previewPlayerSeat(kFirstActor, {0, 1.5F, 0}),
                     protocol::previewLink(99, kFirstActor, true),
                     protocol::previewLink(99, kFirstActor, false),
                     protocol::previewYaw(kFirstActor, 90.0F),
                     protocol::orientStandHead(kFirstActor)},
          "armor-stand rider");
    const auto frame_id     = static_cast<protocol::PacketId>(protocol::kFrameBlockActorPacketId);
    auto       frame_packet = MinecraftPackets::createPacket(static_cast<MinecraftPacketIds>(frame_id));
    if (!frame_packet) {
        return false;
    }
    auto& frame      = static_cast<BlockActorDataPacket&>(*frame_packet);
    frame.mPos.get() = ::BlockPos(-17, -42, 302);
    frame.mData.get().putString("id", "GlowItemFrame");
    frame.mData.get().putFloat("ItemRotation", 135.0F);
    auto& item = frame.mData.get().putCompound("Item", CompoundTag{});
    item.putString("Name", std::string(kHead));
    item.putByte("Count", 1);
    const auto& key = classic->key;
    item.putCompound("tag", CompoundTag{}).putString(std::string(kSkinTag), key);
    std::string  body;
    BinaryStream stream(body);
    frame_packet->write(stream);
    const auto update = protocol::decodeFrameUpdate(body);
    if (!update || update->position != BlockPos{-17, -42, 302} || update->turn != 3 || !update->glow
        || update->skin_key != key || !update->masked_payload) {
        throw std::runtime_error("LeviSkull: native frame update did not round-trip");
    }
    const auto  masked = decode({frame_id, *update->masked_payload});
    const auto& nbt    = static_cast<const BlockActorDataPacket&>(*masked).mData.get();
    if (nbt.contains("Item") || !nbt.contains("ItemRotation")) {
        throw std::runtime_error("LeviSkull: native frame mask did not preserve non-item fields");
    }
    head.mUserData = std::make_unique<CompoundTag>();
    head.mUserData->putString(std::string(kSkinTag), key);
    const NetworkItemStackDescriptor descriptor(head);
    std::string                      equipment;
    BinaryStream                     armor(equipment);
    armor.writeUnsignedVarInt64(99, "", "");
    armor.writeSignedShort(head.getId(), "", "");
    armor.writeUnsignedShort(1, "", "");
    armor.writeUnsignedVarInt(0, "", ""); // Aux
    armor.writeBool(false, "", "");       // No stack network ID
    armor.writeUnsignedVarInt(descriptor.mBlockRuntimeId, "", "");
    armor.writeString(descriptor.mUserDataBuffer.get(), "", "");
    equipment.append(4 * 8, '\0'); // The four other armor descriptors are air.
    const auto overlay = standprobe::readEquipmentOverlay(equipment);
    if (!overlay || overlay->key != key) {
        throw std::runtime_error("LeviSkull: native player-head equipment did not round-trip");
    }
    check(std::array{protocol::Packet{protocol::PacketId::MobArmorEquipment, std::move(equipment)},
                     protocol::Packet{protocol::PacketId::MobArmorEquipment, overlay->hidden_head}},
          "original and masked armor equipment");
    return true;
}

void setSceneThread() noexcept {
    scene_thread.store(GetCurrentThreadId(), std::memory_order_release);
}

bool onSceneThread() noexcept {
    return GetCurrentThreadId() == scene_thread.load(std::memory_order_acquire);
}

void startObserving(Observer player, WireObserver scene) {
    setSceneThread();
    auto callback = std::make_shared<const Observers>(Observers{std::move(player), std::move(scene)});
    if (ObserveServerSend::hook() != 0) {
        throw std::runtime_error("LeviSkull: failed to attach outgoing BDS packet observer");
    }
    observers.store(std::move(callback), std::memory_order_release);
}

void stopObserving() {
    observers.store({}, std::memory_order_release);
    scene_thread.store(0, std::memory_order_release);
    (void)ObserveServerSend::unhook();
}
} // namespace leviskull::native
