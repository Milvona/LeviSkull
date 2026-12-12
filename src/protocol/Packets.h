#pragma once

#include "world/Head.h"

#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace leviskull {
struct AvatarAppearance;
struct HeadModel;
struct WearPose;
enum class AvatarSkinIds { Preview, Original };
enum class AvatarForm { Full, Head };
} // namespace leviskull

namespace leviskull::protocol {

inline constexpr int              kVersion           = 2225;
inline constexpr std::string_view kGameVersion       = "26.60";
inline constexpr std::string_view kSkinEngineVersion = "1.26.60";

enum class PacketId : int {
    ResourcePackStack = 7,
    AddPlayer         = 12,
    RemoveActor       = 14,
    MoveActorAbsolute = 18,
    MovePlayer        = 19,
    MobArmorEquipment = 32,
    SetActorData      = 39,
    SetActorLink      = 41,
    ChangeDimension   = 61,
    PlayerList        = 63,
    PlayerSkin        = 93,
    MoveActorDelta    = 111,
    AnimateEntity     = 158,
};

enum class PersonaPlacement { Masked, Animated };

struct Packet {
    PacketId    id;
    std::string payload;
};

// One refresh, one logical thread. Only the UUID and signed actor ID vary for an immutable skin.
// Consume the returned packet synchronously before the next list() call; never queue a reference.
class SpawnBatch {
public:
    SpawnBatch()                             = default;
    SpawnBatch(const SpawnBatch&)            = delete;
    SpawnBatch& operator=(const SpawnBatch&) = delete;

    [[nodiscard]] const Packet&
    list(const ActorUuid& uuid, ActorId actor, const std::shared_ptr<const std::string>& skin);
    [[nodiscard]] std::size_t builds() const noexcept { return mBuilds; }

private:
    struct Entry {
        std::weak_ptr<const std::string> skin;
        Packet                           packet{PacketId::PlayerList, {}};
        std::size_t                      prefix = 0;
    };
    std::array<Entry, 4> mEntries;
    std::string          mIdentity;
    std::size_t          mNext = 0, mBuilds = 0;
};

[[nodiscard]] Packet
addPlacedPersona(const ActorUuid& uuid, ActorId actor, BlockPos pos, Facing facing, PersonaPlacement mode);
[[nodiscard]] Packet
addWornPersona(const ActorUuid& uuid, ActorId actor, const WearPose& pose, float scale = kAnimatedPersonaScale);

[[nodiscard]] bool                  supports(std::string_view version) noexcept;
[[nodiscard]] bool                  requiresHeadMaskPack(std::string_view payload);
[[nodiscard]] std::array<Packet, 2> spawnModel(const ActorUuid& uuid,
                                               ActorId          actor,
                                               Point            position,
                                               float            yaw,
                                               std::string_view skin_key,
                                               const HeadModel& model,
                                               std::string_view version);
[[nodiscard]] std::array<Packet, 2> spawnAvatar(const ActorUuid&        uuid,
                                                ActorId                 actor,
                                                Point                   position,
                                                float                   yaw,
                                                const AvatarAppearance& appearance,
                                                AvatarSkinIds           ids  = AvatarSkinIds::Preview,
                                                AvatarForm              form = AvatarForm::Full);
[[nodiscard]] std::string           serializePersonaSkin(const AvatarAppearance& appearance, std::string_view key);
[[nodiscard]] std::string serializePersonaSkin(std::string_view before, std::string_view after, std::string_view key);
[[nodiscard]] std::string
serializeClassicSkin(std::string_view skin_key, std::string_view rgba, std::string_view version, bool slim = false);
[[nodiscard]] std::array<Packet, 2>        spawnPlacedPersona(const ActorUuid& uuid,
                                                              ActorId          actor,
                                                              BlockPos         pos,
                                                              Facing           facing,
                                                              std::string_view serialized_skin,
                                                              PersonaPlacement mode = PersonaPlacement::Masked);
[[nodiscard]] std::array<Packet, 2>        spawnAnimatedAvatar(const ActorUuid& uuid,
                                                               ActorId          actor,
                                                               Point            origin,
                                                               float            yaw,
                                                               std::string_view serialized_skin,
                                                               float            pitch = 0.0F);
[[nodiscard]] std::array<Packet, 2>        spawnWornPersona(const ActorUuid& uuid,
                                                            ActorId          actor,
                                                            const WearPose&  pose,
                                                            std::string_view serialized_skin,
                                                            float            scale = kAnimatedPersonaScale);
[[nodiscard]] Packet                       moveWornPersona(ActorId actor, const WearPose& pose);
[[nodiscard]] Packet                       previewPlayerSeat(ActorId rider, Point seat);
[[nodiscard]] Packet                       previewLink(ActorId carrier, ActorId rider, bool attached);
[[nodiscard]] Packet                       previewYaw(ActorId rider, float yaw);
[[nodiscard]] Packet                       previewMark(ActorId actor, std::int32_t mark);
[[nodiscard]] std::optional<std::uint64_t> addedPlayerRuntimeId(std::string_view payload);
[[nodiscard]] std::optional<std::uint64_t> armorOwnerRuntimeId(std::string_view payload);
[[nodiscard]] std::optional<ActorId>       removedActorId(std::string_view payload);
[[nodiscard]] Packet                       playAnimation(ActorId          actor,
                                                         std::string_view animation,
                                                         std::string_view controller,
                                                         std::string_view stop_expression = "0");
[[nodiscard]] std::array<Packet, 2>        animateSmallHead(ActorId actor);
[[nodiscard]] std::array<Packet, 3>        animatePersonaHead(ActorId actor);
[[nodiscard]] std::array<Packet, 4>        animateFramedHead(ActorId actor, int face, int turn);
// Install the constant orientation track once, using a fixed AddPlayer origin and yaw zero.
[[nodiscard]] Packet                orientFramedHead(ActorId actor);
[[nodiscard]] Packet                orientStandHead(ActorId actor);
[[nodiscard]] Packet                setFramedHeadOrientation(ActorId actor, int face, int turn);
[[nodiscard]] std::array<Packet, 2> despawnAvatar(const ActorUuid& uuid, ActorId actor);
[[nodiscard]] Packet                unlistPlayer(const ActorUuid& uuid);
[[nodiscard]] Packet                reveal(ActorId actor);
[[nodiscard]] Packet                remove(ActorId actor);

} // namespace leviskull::protocol
