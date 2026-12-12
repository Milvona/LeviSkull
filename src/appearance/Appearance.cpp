#include "Appearance.h"

#include "HeadMaskConfig.h"
#include "SkinKey.h"
#include "protocol/Packets.h"

#include <utility>

namespace leviskull {
namespace {

constexpr std::size_t   kMaxPacket       = 32 * 1024 * 1024;
constexpr std::size_t   kMaxAppearance   = 4 * 1024 * 1024;
constexpr std::size_t   kLabelLimit      = 2048;
constexpr std::uint32_t kPlayerListLimit = 1000;
constexpr std::uint32_t kAnimationLimit  = 32;
constexpr std::uint32_t kPieceLimit      = 128;

class Reader {
public:
    explicit Reader(std::string_view input) : mInput(input) {}

    [[nodiscard]] bool             valid() const { return mValid; }
    [[nodiscard]] std::string_view remaining() const { return mInput; }
    void                           require(bool condition) { mValid = mValid && condition; }

    std::string_view take(std::size_t count) {
        require(count <= mInput.size());
        if (!valid()) {
            return {};
        }
        const auto bytes = mInput.substr(0, count);
        mInput.remove_prefix(count);
        return bytes;
    }

    std::uint8_t byte() {
        const auto value = take(1);
        return value.empty() ? 0 : static_cast<std::uint8_t>(value[0]);
    }

    bool boolean() {
        const auto value = byte();
        require(value <= 1);
        return value == 1;
    }

    std::uint32_t varUInt() { return static_cast<std::uint32_t>(readVar(5, 0x0f)); }
    std::uint32_t littleU32() {
        std::uint32_t value = 0;
        for (unsigned i = 0; i < 4; ++i) {
            value |= static_cast<std::uint32_t>(byte()) << (8U * i);
        }
        return value;
    }

    void skipActorId() { (void)readVar(10, 0x01); }

    std::string_view blob(std::size_t limit) {
        const auto size = varUInt();
        require(size <= limit);
        return take(size);
    }

    void image() {
        take(8); // Little-endian width and height; the image bytes are length-prefixed.
        blob(kMaxAppearance);
    }

    ActorUuid uuid() {
        ActorUuid  result{};
        const auto bytes = take(result.size());
        if (!bytes.empty()) {
            for (std::size_t i = 0; i < result.size(); ++i) {
                result[i] = static_cast<std::uint8_t>(bytes[i ^ std::size_t{7}]);
            }
        }
        return result;
    }

private:
    std::uint64_t readVar(unsigned width, std::uint8_t last_mask) {
        std::uint64_t value = 0;
        for (unsigned i = 0; i < width && valid(); ++i) {
            const auto part = byte();
            require(i + 1 < width || (part & ~last_mask) == 0);
            value |= static_cast<std::uint64_t>(part & 0x7fU) << (7U * i);
            if ((part & 0x80U) == 0) {
                return value;
            }
        }
        require(false);
        return 0;
    }

    std::string_view mInput;
    bool             mValid = true;
};

std::uint32_t readPiece(Reader& in) {
    in.blob(kLabelLimit); // Piece ID
    const auto type = in.littleU32();
    in.take(16); // Pack UUID
    in.boolean();
    in.blob(kLabelLimit); // Product ID
    return type;
}

struct CapeProjection {
    std::uint32_t              kept       = 0;
    std::size_t                pieces_end = 0;
    std::optional<std::string> filtered;
};

AppearanceView readSkin(Reader& in, const ActorUuid& source, bool stored = false, CapeProjection* cape = nullptr) {
    const auto skin_id     = in.blob(kLabelLimit); // Asset ID, not the PlayerList account ID.
    const auto before_full = in.remaining();
    in.blob(kMaxAppearance); // Resource patch
    in.image();
    const auto animations = in.varUInt();
    in.require(animations <= kAnimationLimit);
    for (std::uint32_t i = 0; i < animations && in.valid(); ++i) {
        in.image();
        in.varUInt(); // Animated texture type
        in.take(4);   // Frame count (float LE)
        in.varUInt(); // Animation expression
    }
    in.image();              // Cape
    in.blob(kMaxAppearance); // Geometry
    in.blob(kLabelLimit);    // Minimum engine version
    in.blob(kMaxAppearance); // Skin animation data
    in.blob(kLabelLimit);    // Cape asset ID
    const auto between_ids = before_full.substr(0, before_full.size() - in.remaining().size());
    const auto full_id     = in.blob(kLabelLimit);
    const auto after_full  = in.remaining();
    in.take(5); // Arm size (byte) + skin color (LE32)
    const auto pieces = in.varUInt();
    in.require(pieces <= kPieceLimit);
    const auto piece_bytes = in.remaining();
    for (std::uint32_t i = 0; i < pieces && in.valid(); ++i) {
        const auto start = in.remaining();
        const auto type  = readPiece(in);
        if (!cape) {
            continue;
        }
        constexpr std::uint32_t kCapePiece = 25; // Persona::PieceType in 2225.
        if (type == kCapePiece) {
            if (!cape->filtered) {
                auto& after = cape->filtered.emplace(after_full.substr(0, 5));
                after.push_back('\0'); // Fill in the retained count after reading all pieces.
                after.append(piece_bytes.substr(0, piece_bytes.size() - start.size()));
            }
        } else {
            ++cape->kept;
            if (cape->filtered) {
                cape->filtered->append(start.substr(0, start.size() - in.remaining().size()));
            }
        }
    }
    if (cape) {
        cape->pieces_end = after_full.size() - in.remaining().size();
    }
    const auto tints = in.varUInt();
    in.require(tints <= kPieceLimit);
    for (std::uint32_t i = 0; i < tints && in.valid(); ++i) {
        in.blob(kLabelLimit); // Wire key is a string (e.g. "hair"), not the piece enum.
        in.take(16);          // Four LE32 colors
    }
    in.boolean(); // Premium asset
    const auto persona = in.boolean();
    in.boolean(); // Persona cape on classic skin
    const auto tail = after_full.substr(0, after_full.size() - in.remaining().size());
    in.require(between_ids.size() + tail.size() <= kMaxAppearance);
    if (stored) {
        in.require(in.take(kUntrustedAvatarTail.size()) == kUntrustedAvatarTail);
    } else {
        in.boolean();         // IsPrimaryUser (do not replay)
        in.boolean();         // OverridesPlayerAppearance (do not replay)
        in.blob(16);          // TrustedSkinFlag (do not forward as trusted)
        in.blob(kLabelLimit); // Profile hash (do not replay)
    }
    return {source, skin_id, between_ids, full_id, tail, persona};
}

} // namespace

std::optional<AppearanceView> readPlayerAppearance(std::string_view payload) {
    if (payload.size() > kMaxPacket) {
        return std::nullopt;
    }
    Reader     in(payload);
    const auto source     = in.uuid();
    const auto appearance = readSkin(in, source);
    in.blob(kLabelLimit); // New skin name
    in.blob(kLabelLimit); // Old skin name
    return in.valid() && in.remaining().empty() ? std::optional(appearance) : std::nullopt;
}

std::optional<std::vector<AppearanceView>> readAppearances(protocol::PacketId id, std::string_view payload) {
    using protocol::PacketId;
    if (id == PacketId::PlayerSkin) {
        if (auto appearance = readPlayerAppearance(payload)) {
            return std::vector{*appearance};
        }
        return std::nullopt;
    }
    if (id != PacketId::PlayerList || payload.size() > kMaxPacket) {
        return std::nullopt;
    }

    Reader                      in(payload);
    std::vector<AppearanceView> entries;
    const auto                  count = in.varUInt();
    in.require(count <= kPlayerListLimit);
    for (std::uint32_t i = 0; i < count && in.valid(); ++i) {
        const auto variant = in.varUInt();
        const auto action  = in.byte();
        in.require(variant <= 1 && action == 1 - variant);
        const auto source = in.uuid();
        if (variant != 1) {
            continue;
        }
        in.skipActorId();
        for (unsigned field = 0; field < 4; ++field) {
            in.blob(kLabelLimit); // Name, XUID, PlayFab ID, platform online ID
        }
        in.take(4); // Platform
        entries.push_back(readSkin(in, source));
        in.take(7); // Teacher, host, subclient and player-list color
    }
    if (!in.valid() || !in.remaining().empty()) {
        return std::nullopt;
    }
    return entries;
}

bool protocol::requiresHeadMaskPack(std::string_view payload) {
    Reader in(payload);
    if (!in.boolean()) {
        return false;
    }
    const auto packs = in.varUInt();
    in.require(packs <= 65535);
    bool found = false;
    for (std::uint32_t i = 0; i < packs && in.valid(); ++i) {
        const auto id      = in.blob(kLabelLimit);
        const auto version = in.blob(kLabelLimit);
        const auto subpack = in.blob(kLabelLimit);
        found |= id == kHeadMaskPackId && version == kHeadMaskPackVersion && subpack.empty();
    }
    in.blob(kLabelLimit); // Base game version.
    const auto experiments = in.littleU32();
    in.require(experiments <= 1024);
    for (std::uint32_t i = 0; i < experiments && in.valid(); ++i) {
        in.blob(kLabelLimit);
        in.boolean();
    }
    in.boolean(); // Experiments ever toggled.
    in.boolean(); // Include editor packs.
    return found && in.valid() && in.remaining().empty();
}

AvatarAppearance previewAppearance(const AppearanceView& source) {
    return {std::string(source.skin_id),
            std::string(source.before_full_id),
            std::string(source.full_id),
            std::string(source.after_full_id),
            source.persona};
}

std::string avatarSkinId(std::string_view before, std::string_view after, bool persona) {
    // The two wire slices are self-delimiting. Preserve the Geyser-style cache ID used by previews.
    auto key = std::string(persona ? skinPrefix(SkinKind::Persona) : "leviskull:preview:");
    key += sha256(std::array{before, after});
    return key;
}

namespace {

std::optional<AppearanceView>
storedPersona(std::string_view key, std::string_view wire, CapeProjection* cape = nullptr) {
    if (skinKind(key) != SkinKind::Persona || wire.size() > kMaxStoredPersona) {
        return std::nullopt;
    }
    Reader     in(wire);
    const auto skin = readSkin(in, {}, true, cape);
    if (!in.valid() || !in.remaining().empty() || !skin.persona || skin.skin_id != key || skin.full_id != key
        || avatarSkinId(skin.before_full_id, skin.after_full_id, true) != key) {
        return std::nullopt;
    }
    return skin;
}

} // namespace

bool validStoredPersona(std::string_view key, std::string_view wire) {
    return storedPersona(key, wire).has_value();
}

std::string PersonaPatch::apply(std::string_view source) const {
    std::string result;
    result.reserve(edges.size() + length);
    result.append(edges, 0, prefix);
    result.append(source.substr(offset, length));
    result.append(edges, prefix);
    return result;
}

std::optional<PersonaProjection> projectPersona(std::string_view key, std::string_view wire, bool masked) {
    CapeProjection cape;
    const auto     source = storedPersona(key, wire, &cape);
    if (!source) {
        return std::nullopt;
    }
    if (!cape.filtered) {
        return PersonaProjection{std::string(wire), nullptr};
    }

    auto& after = *cape.filtered;
    // At least one cape was removed; the retained count fits in one VarUInt byte.
    static_assert(kPieceLimit <= 128);
    after[5] = static_cast<char>(cape.kept);
    after.append(source->after_full_id.substr(cape.pieces_end));
    const auto before         = source->before_full_id;
    const auto id             = avatarSkinId(before, after, true);
    const auto originalPrefix = static_cast<std::size_t>(before.data() - wire.data());
    static_assert(kSkinKeySize < 128); // Newly serialized IDs always have a one-byte VarUInt.
    constexpr auto animatedPrefix = 1 + kSkinKeySize;

    auto patch    = std::make_unique<PersonaPatch>();
    patch->length = before.size();
    if (masked) {
        patch->prefix = animatedPrefix;
        patch->offset = originalPrefix;
        patch->edges  = protocol::serializePersonaSkin({}, after, id);
        return PersonaProjection{std::string(wire), std::move(patch)};
    }
    patch->prefix = originalPrefix;
    patch->offset = animatedPrefix;
    patch->edges.reserve(wire.size() - before.size());
    patch->edges.append(wire.substr(0, originalPrefix));
    patch->edges.append(wire.substr(originalPrefix + before.size()));
    return PersonaProjection{protocol::serializePersonaSkin(before, after, id), std::move(patch)};
}

std::optional<PersonaSnapshot> readStoredPersona(std::string_view key, std::string_view wire) {
    auto projected = projectPersona(key, wire, true);
    if (!projected) {
        return std::nullopt;
    }
    PersonaSnapshot result{std::move(projected->wire), std::nullopt};
    if (projected->alternate) {
        result.without_cape = projected->alternate->apply(result.wire);
    }
    return result;
}

} // namespace leviskull
