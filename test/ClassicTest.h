#pragma once

#include "appearance/Appearance.h"
#include "appearance/ClassicSkin.h"
#include "display/FramePose.h"
#include "protocol/Packets.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>

namespace levi_tests::classic {
namespace detail {

inline void check(bool condition, std::string_view reason) {
    if (!condition) {
        throw std::runtime_error(std::string(reason));
    }
}

inline std::size_t pixel(int x, int y, int width = 64) {
    return (y * width + x) * 4;
}

class PacketReader {
public:
    explicit PacketReader(std::string_view bytes) : mBytes(bytes) {}

    std::string_view take(std::size_t size) {
        check(size <= mBytes.size(), "short packet field");
        const auto consumed = mBytes.substr(0, size);
        mBytes.remove_prefix(size);
        return consumed;
    }

    std::uint64_t varUInt() {
        std::uint64_t out = 0;
        for (unsigned shift = 0; shift < 64; shift += 7) {
            const auto byte = static_cast<unsigned char>(take(1)[0]);
            out |= static_cast<std::uint64_t>(byte & 0x7f) << shift;
            if (byte < 0x80) {
                return out;
            }
        }
        throw std::runtime_error("bad varuint");
    }

    std::uint32_t little() {
        std::array<char, 4> bytes{};
        const auto          chars = take(4);
        std::copy(chars.begin(), chars.end(), bytes.begin());
        return std::bit_cast<std::uint32_t>(bytes);
    }

    float              real() { return std::bit_cast<float>(little()); }
    std::string_view   blob() { return take(static_cast<std::size_t>(varUInt())); }
    [[nodiscard]] bool done() const noexcept { return mBytes.empty(); }

private:
    std::string_view mBytes;
};

inline std::string_view
headExpression(const leviskull::protocol::Packet& animation, leviskull::ActorId id, std::string_view track) {
    using leviskull::protocol::PacketId;
    check(animation.id == PacketId::AnimateEntity, "animation packet id");
    PacketReader r(animation.payload);
    check(r.blob() == track && r.blob() == "default", "animation uses fixed stock track and state");
    const auto expression = r.blob();
    check(r.little() == 13, "Molang version 13");
    if (track == "animation.ender_dragon.neck_head_movement") {
        check(r.blob() == "esk_frame_axes", "axes track id");
    } else {
        check(!r.blob().empty(), "fit track id");
    }
    check(r.real() == 0.0F && r.varUInt() == 1 && r.varUInt() == static_cast<std::uint64_t>(id) && r.done(),
          "one fake actor, no blend/extra data");
    return expression;
}

inline std::uint64_t frameMark(const leviskull::protocol::Packet& metadata, leviskull::ActorId id) {
    check(metadata.id == leviskull::protocol::PacketId::SetActorData, "rotation sends metadata, no new animation");
    PacketReader p(metadata.payload);
    check(p.varUInt() == static_cast<std::uint64_t>(id) && p.varUInt() == 1, "only synthetic actor and one field");
    check(p.varUInt() == 43 && p.varUInt() == 2 && p.take(1)[0] == 2, "only integer MarkVariant changed");
    const auto zigzag = p.varUInt();
    check((zigzag & 1) == 0 && p.take(3) == std::string_view("\0\0\0", 3) && p.done(),
          "nonnegative marker and empty property state");
    return zigzag >> 1;
}

inline void verifyAvatarPacket(const leviskull::protocol::Packet& game_packet,
                               leviskull::ActorId                 actor,
                               leviskull::Point                   origin,
                               float                              pitch,
                               float                              yaw,
                               float                              scale = leviskull::kAnimatedPersonaScale) {
    using leviskull::protocol::PacketId;
    check(game_packet.id == PacketId::AddPlayer, "spawn avatar as player");
    PacketReader r(game_packet.payload);
    r.take(16);
    check(r.blob().empty() && r.varUInt() == static_cast<std::uint64_t>(actor) && r.blob().empty(),
          "nameless avatar and matching runtime");
    check(r.real() == origin.x && r.real() == origin.y && r.real() == origin.z, "model origin on wire");
    r.take(12);
    check(r.real() == pitch && r.real() == yaw && r.real() == yaw, "head and body initial rotation");
    r.take(8);
    check(r.varUInt() == 0 && r.varUInt() == 5, "survival with unmasked metadata");
    check(r.varUInt() == 0 && r.varUInt() == 7 && r.take(1)[0] == 7 && r.varUInt() == 64, "avatar starts invisible");
    check(r.varUInt() == 91 && r.varUInt() == 7 && r.take(1)[0] == 7 && r.varUInt() == 0, "normal secondary flags");
    check(r.varUInt() == 38 && r.varUInt() == 3 && r.take(1)[0] == 3 && r.real() == scale, "avatar scale");
}

} // namespace detail

inline void testClassicSkin() {
    using namespace leviskull;
    using detail::check;
    using detail::pixel;
    std::string rgba(64 * 64 * 4, '\xff');
    rgba[pixel(23, 29)] = 3;
    const auto wide     = captureTexture(rgba, 64, 64, 4);
    const auto slim     = captureTexture(rgba, 64, 64, 4, true);
    check(wide && slim && wide->skin.rgba == rgba && slim->skin.rgba == rgba && !wide->skin.slim && slim->skin.slim
              && wide->key != slim->key && skinKind(wide->key) == SkinKind::Classic,
          "full RGBA and arm model are part of the new identity");
    rgba[pixel(23, 29)] = 9;
    const auto edited   = captureTexture(rgba, 64, 64, 4);
    check(edited && edited->key != wide->key, "changing only a body texel changes the key");
    std::string hd(128 * 128 * 4, 'z');
    const auto  full_hd = captureTexture(hd, 128, 128, 4);
    check(full_hd && full_hd->skin.rgba == hd, "128x128 Bedrock skin");
    check(!captureTexture(hd, 128, 64, 4) && !captureTexture({}, 64, 64, 4) && !captureTexture(rgba, 64, 64, 3)
              && !captureTexture(std::string_view(rgba).substr(0, 8192), 64, 32, 4),
          "reject invalid or obsolete skin shapes");
}

inline void testClassicAnimationWire() {
    using namespace leviskull;
    using detail::check;
    namespace protocol = leviskull::protocol;
    const ActorUuid   uuid{1, 2, 3, 4, 5, 6, 7, 8};
    constexpr ActorId actor = ActorId{1} << 61;
    std::string       rgba(64 * 64 * 4, '\xfd');
    const auto        slim = captureTexture(rgba, 64, 64, 4, true);
    check(slim.has_value(), "sample skin");
    constexpr Point origin{2.0F, 3.25F, -7.0F};
    const auto      serialized = protocol::serializeClassicSkin(slim->key, rgba, "1.26.60", true);
    const auto      live       = protocol::spawnAnimatedAvatar(uuid, actor, origin, 180.0F, serialized, 5.0F);
    check(protocol::spawnWornPersona(uuid, actor, {origin, 5, 180}, serialized)[0].payload == live[0].payload,
          "wear and place share the same complete skin encoding");
    const auto parsed = readAppearances(live[0].id, live[0].payload);
    check(parsed && parsed->size() == 1 && parsed->front().source == uuid && !parsed->front().persona,
          "animated classic preloads exactly one real-layout classic skin");
    const auto& entry = parsed->front();
    check(entry.skin_id == slim->key && entry.skin_id == entry.full_id, "isolated matched cache keys");
    detail::PacketReader payload(entry.before_full_id);
    check(payload.blob().find("geometry.humanoid.customSlim") != std::string_view::npos && payload.little() == 64
              && payload.little() == 64 && payload.blob() == rgba,
          "preload uses original full skin and vanilla slim geometry reference");
    check(payload.varUInt() == 0 && payload.little() == 0 && payload.little() == 0 && payload.blob().empty(),
          "no extra cape image or animation embedded in an ordinary skin");
    const auto  geometry = nlohmann::json::parse(payload.blob());
    const auto& models   = geometry.at("minecraft:geometry");
    check(models.size() == 3 && models[1]["description"]["identifier"] == "geometry.humanoid.custom"
              && models[2]["description"]["identifier"] == "geometry.humanoid.customSlim"
              && std::ranges::any_of(models[2]["bones"], [](const auto& bone) { return bone["name"] == "head"; })
              && payload.blob() == "1.26.60",
          "classic embeds complete wide/slim stock models with animated head joints");
    check(entry.after_full_id[0] == 0, "actual slim arm byte");
    check(serialized.ends_with(std::string_view("\0\1\x04"
                                                "true\0",
                                                8)),
          "synthetic classic explicitly overrides appearance without including profile data");
    const auto key           = classicSkinKey(rgba, true);
    const auto slimWire      = protocol::serializeClassicSkin(key, rgba, "1.26.60", true);
    const auto wideWire      = protocol::serializeClassicSkin(key, rgba, "1.26.60", false);
    const auto explicitModel = [&](std::string_view wire) {
        const auto packets    = protocol::spawnAnimatedAvatar({}, actor, origin, 0, wire);
        const auto appearance = readAppearances(packets[0].id, packets[0].payload);
        check(appearance && appearance->size() == 1, "native-like reader accepts explicit classic model");
        return appearance->front().after_full_id[0];
    };
    check(explicitModel(slimWire) == 0 && explicitModel(wideWire) == 1,
          "both current arm encodings have explicit wire metadata");
    detail::verifyAvatarPacket(live[1], actor, origin, 5.0F, 180.0F);
    const auto placed = protocol::spawnPlacedPersona(
        uuid, actor, {1, 9, 3}, {270, 1, 0}, serialized, protocol::PersonaPlacement::Animated);
    detail::verifyAvatarPacket(placed[1], actor, animatedPersonaPosition({1, 9, 3}, {270, 1, 0}), 0, 270);

    const auto     framed      = protocol::animateFramedHead(actor, 2, 2);
    constexpr auto marker_base = std::uint64_t{1} << 21;
    check(detail::frameMark(framed[0], actor) == marker_base + 18, "initial marker precedes animation tracks");
    check(detail::headExpression(framed[1], actor, "animation.horse.baby_transform") == "0"
              && detail::headExpression(framed[2], actor, "animation.horse.v2.baby_transform") == "0",
          "frame uses a smaller stock two-track scale");
    const auto expression = detail::headExpression(framed[3], actor, "animation.ender_dragon.neck_head_movement");
    check(expression.find("q.mark_variant-2097152") != std::string_view::npos
              && expression.find("v.esk_frame_code?? -1") != std::string_view::npos
              && expression.find("v.head_rotation_z=t.h>0.00001?") != std::string_view::npos
              && expression.find("v.head_position_y=-1500*") != std::string_view::npos,
          "one constant track computes pitch/yaw/roll and neck compensation from marker");
    check(framed[3].payload == protocol::orientFramedHead(actor).payload, "frame controller installed once");
    constexpr std::array<Point, 6> centers{{{1.5F, 2.75F, 3.5F},
                                            {1.5F, 2.25F, 3.5F},
                                            {1.5F, 2.5F, 3.75F},
                                            {1.5F, 2.5F, 3.25F},
                                            {1.75F, 2.5F, 3.5F},
                                            {1.25F, 2.5F, 3.5F}}};
    for (int face = 0; face < 6; ++face) {
        for (int turn = 0; turn < 8; ++turn) {
            const auto pose   = frame::pose({1, 2, 3}, face, turn);
            const auto packet = protocol::setFramedHeadOrientation(actor, face, turn);
            const auto mark   = detail::frameMark(packet, actor);
            check(pose && pose->mark == mark && mark == marker_base + 8 * face + turn,
                  "private marker uniquely identifies all 48 pose combinations");
            const auto expected = centers[face];
            check(pose->actor.origin.x == expected.x && pose->actor.origin.y == expected.y
                      && pose->actor.origin.z == expected.z && pose->center.x == expected.x
                      && pose->center.y == expected.y && pose->center.z == expected.z && pose->actor.pitch == 0
                      && pose->actor.yaw == 0,
                  "eight turns keep a fixed center/origin and zero actor yaw");
        }
    }
    const auto invalid = [] {
        try {
            (void)protocol::setFramedHeadOrientation(1, 6, 0);
        } catch (const std::invalid_argument&) {
            return true;
        }
        return false;
    };
    check(invalid() && !frame::pose({1, 2, 3}, -1, 0) && !frame::orientationMark(1, 8),
          "invalid face or turn is rejected before emitting animation metadata");
}

} // namespace levi_tests::classic
