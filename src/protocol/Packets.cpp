#include "Packets.h"

#include "HeadMaskConfig.h"
#include "appearance/Appearance.h"
#include "appearance/BedrockModel.h"
#include "appearance/ClassicGeometry.h"
#include "appearance/ClassicSkin.h"
#include "display/FramePose.h"
#include "display/StandAnimation.h"
#include "display/Wear.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <concepts>
#include <span>
#include <stdexcept>
#include <utility>

namespace leviskull::protocol {
namespace {

constexpr std::uint64_t    kInvisible        = 1U << 5;
constexpr std::uint32_t    kUnknownPlatform  = 0xffffffffU;
constexpr std::uint32_t    kPlayerListColor  = 0xffc0c0c0U;
constexpr float            kHitbox           = 0.001F;
constexpr float            kPlayerMoveHeight = 1.62F; // AddPlayer uses model origin, movement/seat takes eye position.
constexpr std::string_view kHeadGrow         = "animation.horse.baby_transform";
constexpr std::string_view kHeadWiden        = "animation.horse.v2.baby_transform";
constexpr std::string_view kOrientationTrack = "animation.ender_dragon.neck_head_movement";
constexpr std::size_t      kMaxRuntimeBytes  = 10; // VarUInt64

enum class Metadata : std::uint8_t {
    Flags                 = 0,
    Scale                 = 38,
    MarkVariant           = 43,
    Width                 = 53,
    Height                = 54,
    SeatPosition          = 56,
    SeatRotationLocked    = 57,
    SeatRotationLimit     = 58,
    SeatHasRotationOffset = 59,
    SeatRotationOffset    = 60,
    Flags2                = 91,
};

enum class MetadataType : std::uint8_t {
    Byte  = 0,
    Int   = 2,
    Float = 3,
    Long  = 7,
    Vec3  = 8,
};

constexpr std::string_view kResourcePatch    = R"({"geometry":{"default":"geometry.leviskull.head"}})";
constexpr std::string_view kClassicWidePatch = R"({"geometry":{"default":"geometry.humanoid.custom"}})";
constexpr std::string_view kClassicSlimPatch = R"({"geometry":{"default":"geometry.humanoid.customSlim"}})";
class Writer {
public:
    Writer() = default;
    explicit Writer(std::string&& buffer) : mData(std::move(buffer)) { mData.clear(); }

    void reserve(std::size_t bytes) { mData.reserve(bytes); }

    void byte(std::uint8_t value) { mData.push_back(std::bit_cast<char>(value)); }
    void zeros(std::size_t count) { mData.append(count, '\0'); }

    template <std::unsigned_integral T> void littleEndian(T value) {
        for (std::size_t i = 0; i < sizeof(T); ++i) {
            byte(static_cast<std::uint8_t>(value & 0xffU));
            value = static_cast<T>(value >> 8);
        }
    }

    void real(float value) { littleEndian(std::bit_cast<std::uint32_t>(value)); }

    void varUInt(std::uint64_t value) {
        while (value >= 0x80U) {
            byte(static_cast<std::uint8_t>((value & 0x7fU) | 0x80U));
            value >>= 7;
        }
        byte(static_cast<std::uint8_t>(value));
    }

    void varInt(std::int64_t value) {
        const auto bits = static_cast<std::uint64_t>(value);
        varUInt((bits << 1) ^ (value < 0 ? ~std::uint64_t{0} : 0U));
    }

    void raw(std::string_view value) { mData.append(value); }

    void blob(std::string_view value) {
        varUInt(value.size());
        raw(value);
    }

    void uuid(const ActorUuid& uuid) {
        // Bedrock encodes the two halves of an RFC 4122 UUID separately, in little endian.
        for (const std::size_t half : {0U, 8U}) {
            for (std::size_t i = 8; i != 0; --i) {
                byte(uuid[half + i - 1]);
            }
        }
    }

    [[nodiscard]] Packet finish(PacketId id) && { return {id, std::move(*this).finish()}; }

    [[nodiscard]] std::string finish() && { return std::move(mData); }

private:
    std::string mData;
};

void writeMetadataHeader(Writer& out, Metadata field, MetadataType type) {
    const auto format = static_cast<std::uint8_t>(type);
    out.varUInt(static_cast<std::uint8_t>(field));
    // The variant tag and the type byte are distinct fields.
    out.varUInt(format);
    out.byte(format);
}

void writeMetadata(Writer& out, bool spawning, float scale = kPlacedHeadScale, std::int32_t mark = 0) {
    out.varUInt(spawning ? (mark != 0 ? 6 : 5) : 2);
    writeMetadataHeader(out, Metadata::Flags, MetadataType::Long);
    out.varInt(spawning ? static_cast<std::int64_t>(kInvisible) : 0);
    writeMetadataHeader(out, Metadata::Flags2, MetadataType::Long);
    out.varInt(0);
    if (spawning) {
        writeMetadataHeader(out, Metadata::Scale, MetadataType::Float);
        out.real(scale);
        if (mark != 0) {
            writeMetadataHeader(out, Metadata::MarkVariant, MetadataType::Int);
            out.varInt(mark);
        }
        writeMetadataHeader(out, Metadata::Width, MetadataType::Float);
        out.real(kHitbox);
        writeMetadataHeader(out, Metadata::Height, MetadataType::Float);
        out.real(kHitbox);
    }
}

void writeSkin(Writer&          out,
               std::string_view skin_id,
               std::string_view rgba,
               std::string_view version,
               std::string_view geometry,
               std::string_view resource_patch = kResourcePatch,
               bool             slim           = false,
               bool             overrides      = false) {
    const int width = textureWidth(rgba.size());
    if (width == 0) {
        throw std::invalid_argument("Invalid head texture size");
    }
    out.blob(skin_id);
    out.blob(resource_patch);
    out.littleEndian(static_cast<std::uint32_t>(width));
    out.littleEndian(static_cast<std::uint32_t>(width));
    out.blob(rgba);
    out.varUInt(0); // Animations
    out.zeros(8);   // No cape image dimensions
    out.blob({});
    out.blob(geometry);
    out.blob(version);
    out.blob({}); // Animation data
    out.blob({}); // Cape ID
    out.blob(skin_id);
    out.byte(static_cast<std::uint8_t>(!slim));
    out.littleEndian(std::uint32_t{0}); // Skin color
    out.varUInt(0);                     // Persona pieces
    out.varUInt(0);                     // Persona tint colors
    out.byte(1);                        // Premium asset, matching Geyser's transmitted skin.
    out.zeros(3);                       // Not Persona, Persona cape or primary user.
    out.byte(overrides ? 1 : 0);        // OverridesPlayerAppearance (synthetic actor only).
    out.blob("true");                   // Client-side skin trust for this synthetic head actor
    out.blob({});                       // Profile hash
}

void writeClassicSkin(Writer& out, std::string_view key, std::string_view rgba, std::string_view version, bool slim) {
    const auto patch = slim ? kClassicSlimPatch : kClassicWidePatch;
    writeSkin(out, key, rgba, version, kStockClassicGeometry, patch, slim, true);
}

void writeAbilities(Writer& out, ActorId actor) {
    out.littleEndian(static_cast<std::uint64_t>(actor));
    out.byte(1);    // Member
    out.byte(0);    // No elevated command permission
    out.varUInt(1); // One Base ability layer, no abilities set
    out.littleEndian(std::uint16_t{1});
    out.zeros(8);
    out.real(0.05F);
    out.real(1.0F);
    out.real(0.1F);
}

} // namespace

bool supports(std::string_view version) noexcept {
    if (version.starts_with("1.")) {
        version.remove_prefix(2);
    }
    return version == kGameVersion || (version.starts_with(kGameVersion) && version[kGameVersion.size()] == '.');
}

namespace {

Packet addPlayer(const ActorUuid& uuid,
                 ActorId          actor,
                 Point            position,
                 float            yaw,
                 float            scale,
                 std::int32_t     mark  = 0,
                 float            pitch = 0.0F) {
    Writer add;
    add.uuid(uuid);
    add.blob({}); // Nameless, local to the viewer
    add.varUInt(static_cast<std::uint64_t>(actor));
    add.blob({}); // Platform chat ID
    add.real(position.x);
    add.real(position.y);
    add.real(position.z);
    add.zeros(12); // Stationary
    add.real(pitch);
    add.real(yaw);
    add.real(yaw);
    add.zeros(8);  // Air NetworkItemStackDescriptor
    add.varInt(0); // Survival
    writeMetadata(add, true, scale, mark);
    add.zeros(2); // Empty actor property arrays
    writeAbilities(add, actor);
    add.varUInt(0); // No actor links
    add.byte(0);    // No PassengerOfBlockArguments (2225)
    add.blob({});   // Device ID
    add.littleEndian(kUnknownPlatform);
    return std::move(add).finish(PacketId::AddPlayer);
}

void writeListIdentity(Writer& out, const ActorUuid& uuid, ActorId actor) {
    out.varUInt(1); // One entry
    out.varUInt(1); // Add variant
    out.byte(0);    // Add action
    out.uuid(uuid);
    out.varInt(actor);
}

template <typename WriteSkin> Packet finishList(Writer& out, std::string_view label, WriteSkin write_skin) {
    out.blob(label);
    out.blob({}); // XUID
    out.blob({}); // PlayFab ID
    out.blob({}); // Platform online ID
    out.littleEndian(kUnknownPlatform);
    write_skin(out);
    out.zeros(3); // Is teacher, host, sub-client
    out.littleEndian(kPlayerListColor);
    return std::move(out).finish(PacketId::PlayerList);
}

template <typename WriteSkin>
Packet
listPlayer(const ActorUuid& uuid, ActorId actor, std::string_view label, WriteSkin write_skin, std::size_t skin_bytes) {
    Writer out;
    out.reserve(64 + label.size() + skin_bytes);
    writeListIdentity(out, uuid, actor);
    return finishList(out, label, write_skin);
}

void writeAvatarSkin(Writer& out, const AvatarAppearance& appearance, std::string_view id = {}) {
    out.blob(id.empty() ? std::string_view(appearance.skin_id) : id);
    out.raw(appearance.before_full_id); // Leave the resource patch, geometry, RGBA and animations intact.
    out.blob(id.empty() ? std::string_view(appearance.full_id) : id);
    out.raw(appearance.after_full_id); // Includes the original Persona and tint information.
    out.raw(kUntrustedAvatarTail);     // Non-primary, no override, untrusted, empty profile hash.
}

} // namespace

Packet unlistPlayer(const ActorUuid& uuid) {
    Writer out;
    out.varUInt(1);
    out.varUInt(0); // Remove variant
    out.byte(1);    // Remove action, not RemoveActor
    out.uuid(uuid);
    return std::move(out).finish(PacketId::PlayerList);
}

std::array<Packet, 2> spawnModel(const ActorUuid& uuid,
                                 ActorId          actor,
                                 Point            position,
                                 float            yaw,
                                 std::string_view skin_key,
                                 const HeadModel& model,
                                 std::string_view version) {
    return {listPlayer(
                uuid,
                actor,
                {},
                [&](Writer& out) { writeSkin(out, skin_key, model.rgba, version, model.geometry); },
                model.rgba.size() + model.geometry.size() + kResourcePatch.size() + version.size() + 2 * skin_key.size()
                    + 96),
            addPlayer(uuid, actor, position, yaw, kPlacedHeadScale)};
}

std::array<Packet, 2> spawnAvatar(const ActorUuid&        uuid,
                                  ActorId                 actor,
                                  Point                   position,
                                  float                   yaw,
                                  const AvatarAppearance& appearance,
                                  AvatarSkinIds           ids,
                                  AvatarForm              form) {
    const auto id = ids == AvatarSkinIds::Preview
                        ? avatarSkinId(appearance.before_full_id, appearance.after_full_id, appearance.persona)
                        : std::string{};
    // Preload the skin, spawn hidden, and keep the list entry for the whole preview.
    return {listPlayer(
                uuid,
                actor,
                "LeviSkull Preview",
                [&](Writer& out) { writeAvatarSkin(out, appearance, id); },
                appearance.before_full_id.size() + appearance.after_full_id.size()
                    + (id.empty() ? appearance.skin_id.size() + appearance.full_id.size() : 2 * id.size()) + 20),
            addPlayer(uuid, actor, position, yaw, 1.0F, form == AvatarForm::Head ? kHeadMaskMark : 0)};
}

std::string serializePersonaSkin(const AvatarAppearance& appearance, std::string_view key) {
    return serializePersonaSkin(appearance.before_full_id, appearance.after_full_id, key);
}

std::string serializePersonaSkin(std::string_view before, std::string_view after, std::string_view key) {
    Writer out;
    out.reserve(before.size() + after.size() + 2 * key.size() + 20);
    out.blob(key);
    out.raw(before);
    out.blob(key);
    out.raw(after);
    out.raw(kUntrustedAvatarTail);
    return std::move(out).finish();
}

std::string
serializeClassicSkin(std::string_view skin_key, std::string_view rgba, std::string_view version, bool slim) {
    Writer out;
    out.reserve(rgba.size() + kStockClassicGeometry.size() + (slim ? kClassicSlimPatch : kClassicWidePatch).size()
                + version.size() + 2 * skin_key.size() + 128);
    writeClassicSkin(out, skin_key, rgba, version, slim);
    return std::move(out).finish();
}

const Packet& SpawnBatch::list(const ActorUuid& uuid, ActorId actor, const std::shared_ptr<const std::string>& skin) {
    if (!skin || skin->empty() || skin->size() > kMaxStoredPersona) {
        throw std::invalid_argument("Missing or oversized PlayerList skin");
    }
    // Reserve only one slot for jumbo skins. Eviction cannot pin the source LRU entry or
    // mistake a later allocation at the same address for the same immutable skin.
    constexpr std::size_t kSmallLimit = 1024 * 1024;
    std::span<Entry>      slots{mEntries};
    slots = skin->size() > kSmallLimit ? slots.last(1) : slots.first(slots.size() - 1);
    Writer header(std::move(mIdentity));
    writeListIdentity(header, uuid, actor);
    mIdentity = std::move(header).finish();
    for (auto& entry : slots) {
        if (entry.prefix == mIdentity.size() && entry.skin.lock() == skin) {
            std::copy(mIdentity.begin(), mIdentity.end(), entry.packet.payload.begin());
            return entry.packet;
        }
    }
    // Invalidate before recycling the buffer: a failed allocation must not publish a partial packet.
    auto& target = slots[slots.size() == 1 ? 0 : mNext++ % slots.size()];
    target.skin.reset();
    Writer out(std::move(target.packet.payload));
    out.reserve(64 + skin->size());
    out.raw(mIdentity);
    target.packet = finishList(out, {}, [&](Writer& body) { body.raw(*skin); });
    target.skin   = skin;
    target.prefix = mIdentity.size();
    ++mBuilds;
    return target.packet;
}

Packet addPlacedPersona(const ActorUuid& uuid, ActorId actor, BlockPos pos, Facing facing, PersonaPlacement mode) {
    if (mode == PersonaPlacement::Animated) {
        return addPlayer(uuid, actor, animatedPersonaPosition(pos, facing), facing.yaw, kAnimatedPersonaScale);
    }
    return addPlayer(uuid, actor, personaPosition(pos, facing), facing.yaw, kPlacedHeadScale, kPlacedHeadMark);
}

Packet addWornPersona(const ActorUuid& uuid, ActorId actor, const WearPose& pose, float scale) {
    return addPlayer(uuid, actor, pose.origin, pose.yaw, scale, 0, pose.pitch);
}

std::array<Packet, 2> spawnPlacedPersona(const ActorUuid& uuid,
                                         ActorId          actor,
                                         BlockPos         pos,
                                         Facing           facing,
                                         std::string_view serialized_skin,
                                         PersonaPlacement mode) {
    return {listPlayer(
                uuid, actor, {}, [&](Writer& out) { out.raw(serialized_skin); }, serialized_skin.size()),
            addPlacedPersona(uuid, actor, pos, facing, mode)};
}

std::array<Packet, 2> spawnAnimatedAvatar(
    const ActorUuid& uuid, ActorId actor, Point origin, float yaw, std::string_view serialized_skin, float pitch) {
    return {listPlayer(
                uuid, actor, {}, [&](Writer& out) { out.raw(serialized_skin); }, serialized_skin.size()),
            addPlayer(uuid, actor, origin, yaw, kAnimatedPersonaScale, 0, pitch)};
}

std::array<Packet, 2> spawnWornPersona(
    const ActorUuid& uuid, ActorId actor, const WearPose& pose, std::string_view serialized_skin, float scale) {
    return {listPlayer(
                uuid, actor, {}, [&](Writer& out) { out.raw(serialized_skin); }, serialized_skin.size()),
            addWornPersona(uuid, actor, pose, scale)};
}

Packet moveWornPersona(ActorId actor, const WearPose& pose) {
    Writer out;
    out.reserve(kMaxRuntimeBytes + 6 * sizeof(float) + 5);
    out.varUInt(static_cast<std::uint64_t>(actor));
    out.real(pose.origin.x);
    out.real(pose.origin.y + kPlayerMoveHeight);
    out.real(pose.origin.z);
    out.real(pose.pitch);
    out.real(pose.yaw);
    out.real(pose.yaw); // The small avatar's body and head turn together.
    out.zeros(5);       // Normal, not grounded, no link, no teleport payload, no predicted input tick.
    return std::move(out).finish(PacketId::MovePlayer);
}

namespace {

std::uint8_t wireAngle(float degrees) {
    return static_cast<std::uint8_t>(std::lround(std::remainder(degrees, 360.0F) * (256.0F / 360.0F)));
}

} // namespace

Packet previewPlayerSeat(ActorId rider, Point seat) {
    Writer out;
    out.varUInt(static_cast<std::uint64_t>(rider));
    out.varUInt(5);
    writeMetadataHeader(out, Metadata::SeatPosition, MetadataType::Vec3);
    out.real(seat.x);
    // Remote players derive their model origin from the unscaled eye coordinate, even when riding.
    out.real(seat.y + kPlayerMoveHeight);
    out.real(seat.z);
    writeMetadataHeader(out, Metadata::SeatRotationLocked, MetadataType::Byte);
    out.byte(1);
    writeMetadataHeader(out, Metadata::SeatRotationLimit, MetadataType::Float);
    out.real(0.0F);
    writeMetadataHeader(out, Metadata::SeatHasRotationOffset, MetadataType::Byte);
    out.byte(0);
    writeMetadataHeader(out, Metadata::SeatRotationOffset, MetadataType::Float);
    out.real(0.0F);
    out.zeros(3); // Empty property arrays and zero tick.
    return std::move(out).finish(PacketId::SetActorData);
}

Packet previewLink(ActorId carrier, ActorId rider, bool attached) {
    Writer out;
    out.varInt(carrier); // Unique IDs, not runtime IDs.
    out.varInt(rider);
    out.byte(attached ? 2 : 0); // Passenger / remove.
    out.zeros(6);               // Immediate=false, rider initiated=false, angular velocity=0.
    return std::move(out).finish(PacketId::SetActorLink);
}

Packet previewYaw(ActorId rider, float yaw) {
    Writer out;
    out.varUInt(static_cast<std::uint64_t>(rider));
    out.zeros(4); // Leave the passenger anchor's X, Y, Z and pitch alone.
    const auto angle = wireAngle(yaw);
    for (int i = 0; i < 2; ++i) {
        out.byte(1); // Body yaw and head yaw.
        out.byte(angle);
    }
    out.zeros(5); // Grounded/force flags, zero interpolation ticks.
    return std::move(out).finish(PacketId::MoveActorDelta);
}

Packet previewMark(ActorId actor, std::int32_t mark) {
    Writer out;
    out.varUInt(static_cast<std::uint64_t>(actor));
    out.varUInt(1);
    writeMetadataHeader(out, Metadata::MarkVariant, MetadataType::Int);
    out.varInt(mark);
    out.zeros(3); // Empty property arrays and zero tick.
    return std::move(out).finish(PacketId::SetActorData);
}

namespace {

std::optional<std::uint64_t> readVarUInt(std::string_view& payload) {
    std::uint64_t value = 0;
    for (unsigned shift = 0; shift < 64 && !payload.empty(); shift += 7) {
        const auto byte = static_cast<std::uint8_t>(payload.front());
        payload.remove_prefix(1);
        if (shift == 63 && byte > 1U) {
            return std::nullopt;
        }
        value |= static_cast<std::uint64_t>(byte & 0x7fU) << shift;
        if ((byte & 0x80U) == 0) {
            return value;
        }
    }
    return std::nullopt;
}

} // namespace

std::optional<std::uint64_t> addedPlayerRuntimeId(std::string_view payload) {
    if (payload.size() < 16) {
        return std::nullopt;
    }
    payload.remove_prefix(16); // UUID
    const auto name_length = readVarUInt(payload);
    if (!name_length || *name_length > payload.size()) {
        return std::nullopt;
    }
    payload.remove_prefix(static_cast<std::size_t>(*name_length));
    return readVarUInt(payload);
}

std::optional<std::uint64_t> armorOwnerRuntimeId(std::string_view payload) {
    const auto id = readVarUInt(payload);
    // Runtime ID is followed by five descriptors, each at least one byte (air).
    return id && *id != 0 && payload.size() >= 5 ? id : std::nullopt;
}

std::optional<ActorId> removedActorId(std::string_view payload) {
    const auto bits = readVarUInt(payload);
    if (!bits || !payload.empty()) {
        return std::nullopt;
    }
    return std::bit_cast<ActorId>((*bits >> 1U) ^ (0U - (*bits & 1U)));
}

namespace {

Writer animationPrefix(std::string_view animation, std::string_view controller, std::string_view stopExpression = "0") {
    Writer out;
    out.blob(animation);
    out.blob("default");
    out.blob(stopExpression);
    out.littleEndian(std::uint32_t{13}); // Molang version, protocol 2225
    out.blob(controller);
    out.real(0.0F);
    out.varUInt(1);
    return out;
}

// All fixed tracks target one actor. Keep only the invariant bytes; the runtime
// ID has a variable width and belongs exclusively to the current recipient.
Packet bindAnimation(std::string_view prefix, ActorId actor) {
    Writer out;
    out.reserve(prefix.size() + kMaxRuntimeBytes);
    out.raw(prefix);
    out.varUInt(static_cast<std::uint64_t>(actor));
    return std::move(out).finish(PacketId::AnimateEntity);
}

} // namespace

Packet playAnimation(ActorId          actor,
                     std::string_view animation,
                     std::string_view controller,
                     std::string_view stop_expression) {
    auto out = animationPrefix(animation, controller, stop_expression);
    out.varUInt(static_cast<std::uint64_t>(actor));
    return std::move(out).finish(PacketId::AnimateEntity);
}

std::array<Packet, 2> animateSmallHead(ActorId actor) {
    static const auto grow  = animationPrefix(kHeadGrow, "__runtime_controller").finish();
    static const auto widen = animationPrefix(kHeadWiden, "esk_fit_a").finish();
    return {bindAnimation(grow, actor), bindAnimation(widen, actor)};
}

std::array<Packet, 3> animatePersonaHead(ActorId actor) {
    // The old horse clip offsets the tiny scale; a second v2 track adds the stand/placed cover margin.
    static const auto widen  = animationPrefix(kHeadWiden, "esk_fit_b").finish();
    auto              tracks = animateSmallHead(actor);
    return {std::move(tracks[0]), std::move(tracks[1]), bindAnimation(widen, actor)};
}

Packet setFramedHeadOrientation(ActorId actor, int face, int turn) {
    const auto mark = frame::orientationMark(face, turn);
    if (!mark) {
        throw std::invalid_argument("Invalid item-frame face or turn");
    }
    return previewMark(actor, *mark);
}

Packet orientFramedHead(ActorId actor) {
    static const auto track =
        animationPrefix(kOrientationTrack, "esk_frame_axes", frame::orientationExpression()).finish();
    return bindAnimation(track, actor);
}

Packet orientStandHead(ActorId actor) {
    static const auto track =
        animationPrefix(kOrientationTrack, "esk_stand_axes", standprobe::framePoseExpression()).finish();
    return bindAnimation(track, actor);
}

std::array<Packet, 4> animateFramedHead(ActorId actor, int face, int turn) {
    auto tracks = animateSmallHead(actor);
    return {setFramedHeadOrientation(actor, face, turn),
            std::move(tracks[0]),
            std::move(tracks[1]),
            orientFramedHead(actor)};
}

std::array<Packet, 2> despawnAvatar(const ActorUuid& uuid, ActorId actor) {
    return {remove(actor), unlistPlayer(uuid)};
}

Packet reveal(ActorId actor) {
    Writer out;
    out.varUInt(static_cast<std::uint64_t>(actor));
    writeMetadata(out, false);
    out.zeros(2);   // Empty actor property arrays
    out.varUInt(0); // Tick
    return std::move(out).finish(PacketId::SetActorData);
}

Packet remove(ActorId actor) {
    Writer out;
    out.varInt(actor);
    return std::move(out).finish(PacketId::RemoveActor);
}

} // namespace leviskull::protocol
