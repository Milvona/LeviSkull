#include "appearance/SkinKey.h"
#include "display/FrameAudienceSchedule.h"
#include "display/FrameLifecycle.h"
#include "display/FramePose.h"
#include "display/FrameSelection.h"
#include "protocol/FrameWire.h"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <functional>
#include <iostream>
#include <limits>
#include <map>
#include <span>
#include <stdexcept>
#include <vector>

namespace {

// Evaluate only the small, side-effect-free subset used by the emitted position channels.
// This catches sign/axis and mark-selection mistakes in actual MoLang, not a second copy of it.
class PositionExpression {
public:
    PositionExpression(std::string_view code, int face, float cos_roll, float sin_roll)
        : code_(code), face_(static_cast<float>(face)), cos_(cos_roll), sin_(sin_roll) {}

    float read() {
        const auto value = choice();
        if (!code_.empty()) {
            throw std::runtime_error("unparsed MoLang position expression");
        }
        return value;
    }

private:
    bool take(std::string_view token) {
        while (code_.starts_with(' ')) {
            code_.remove_prefix(1);
        }
        if (!code_.starts_with(token)) {
            return false;
        }
        code_.remove_prefix(token.size());
        return true;
    }

    void require(std::string_view token) {
        if (!take(token)) {
            throw std::runtime_error("malformed MoLang position expression");
        }
    }

    float atom() {
        if (take("-")) {
            return -atom();
        }
        if (take("(")) {
            const auto value = choice();
            require(")");
            return value;
        }
        if (take("t.f")) {
            return face_;
        }
        if (take("t.cr")) {
            return cos_;
        }
        if (take("t.sr")) {
            return sin_;
        }
        float value{};
        const auto [end, error] = std::from_chars(code_.data(), code_.data() + code_.size(), value);
        if (error != std::errc{}) {
            throw std::runtime_error("unknown MoLang position operand");
        }
        code_.remove_prefix(static_cast<std::size_t>(end - code_.data()));
        return value;
    }

    float product() {
        auto value = atom();
        while (take("*")) {
            value *= atom();
        }
        return value;
    }

    float comparison() {
        const auto value = product();
        if (take("==")) {
            return value == product();
        }
        if (take("<")) {
            return value < product();
        }
        return value;
    }

    float choice() {
        auto value = comparison();
        while (take("||")) {
            const auto right = comparison();
            value            = (value != 0 || right != 0) ? 1.0F : 0.0F;
        }
        if (!take("?")) {
            return value;
        }
        const auto yes = choice();
        require(":");
        const auto no = choice();
        return value != 0 ? yes : no;
    }

    std::string_view code_;
    float            face_, cos_, sin_;
};

std::string_view assignment(std::string_view script, std::string_view name) {
    const auto begin = script.find(name);
    if (begin == script.npos) {
        throw std::runtime_error("missing MoLang position assignment");
    }
    const auto expression = script.substr(begin + name.size());
    const auto end        = expression.find(';');
    if (end == expression.npos) {
        throw std::runtime_error("unterminated MoLang position assignment");
    }
    return expression.substr(0, end);
}

} // namespace

static void testFixedPivot() {
    using namespace leviskull;
    constexpr BlockPos             pos{-17, 64, 32};
    constexpr std::array<Point, 6> centers{{{-16.5F, 64.75F, 32.5F},
                                            {-16.5F, 64.25F, 32.5F},
                                            {-16.5F, 64.5F, 32.75F},
                                            {-16.5F, 64.5F, 32.25F},
                                            {-16.25F, 64.5F, 32.5F},
                                            {-16.75F, 64.5F, 32.5F}}};
    constexpr std::array<Point, 6> up{{{0, 0, 1}, {0, 0, -1}, {0, 1, 0}, {0, 1, 0}, {0, 1, 0}, {0, 1, 0}}};
    constexpr std::array<Point, 6> right{{{1, 0, 0}, {1, 0, 0}, {-1, 0, 0}, {1, 0, 0}, {0, 0, 1}, {0, 0, -1}}};
    constexpr float                half_diagonal = 0.70710678119F;
    constexpr std::array           turn_cos{
        1.0F, half_diagonal, 0.0F, -half_diagonal, -1.0F, -half_diagonal, 0.0F, half_diagonal};
    constexpr std::array turn_sin{
        0.0F, half_diagonal, 1.0F, half_diagonal, 0.0F, -half_diagonal, -1.0F, -half_diagonal};
    constexpr float  world_units_per_pixel = kAnimatedPersonaScale / 16.0F;
    constexpr float  radius                = frame::kWidth * 0.5F;
    const auto       script                = frame::orientationExpression();
    const std::array channels{assignment(script, "v.head_position_x="),
                              assignment(script, "v.head_position_y="),
                              assignment(script, "v.head_position_z=")};
    const auto       compensation = [&](int face, int turn) {
        const auto sample = [&](int axis) {
            return PositionExpression(channels[axis], face, turn_cos[turn], turn_sin[turn]).read()
                   * world_units_per_pixel;
        };
        return Point{sample(0), sample(1), -sample(2)}; // The yaw-zero clip's translation axes.
    };
    for (int face = 0; face < 6; ++face) {
        for (int turn = 0; turn < 8; ++turn) {
            const auto current = frame::pose(pos, face, turn);
            if (!current || current->actor.yaw != 0 || current->actor.pitch != 0
                || distanceSquared(current->center, centers[face]) != 0
                || distanceSquared(current->actor.origin, centers[face]) != 0
                || current->mark != frame::kOrientationBase + face * 8 + turn) {
                std::cerr << "unexpected frame transform for face " << face << ", turn " << turn << '\n';
                throw std::runtime_error("fixed-pivot frame transport");
            }
            const auto  r = right[face], u = up[face];
            const auto  s = turn_sin[turn], c = turn_cos[turn];
            const Point expected{
                -radius * (c * u.x + s * r.x), -radius * (c * u.y + s * r.y), -radius * (c * u.z + s * r.z)};
            if (distanceSquared(compensation(face, turn), expected) > 0.00000001F) {
                std::cerr << "wrong neck compensation for face " << face << ", turn " << turn << '\n';
                throw std::runtime_error("fixed-pivot MoLang compensation");
            }
        }
        // A rapid wrap, skip, or repeated press selects an absolute pose, not another root move.
        constexpr std::array burst{0, 7, 0, 2, 2, 6, 1, 4, 0};
        for (std::size_t i = 1; i < burst.size(); ++i) {
            const auto previous = frame::pose(pos, face, burst[i - 1]);
            const auto next     = frame::pose(pos, face, burst[i]);
            if (distanceSquared(previous->actor.origin, next->actor.origin) != 0
                || next->mark - previous->mark != burst[i] - burst[i - 1]) {
                throw std::runtime_error("rotation moved a frame actor");
            }
        }
    }
    if (frame::pose(pos, -1, 0) || frame::pose(pos, 6, 0) || frame::pose(pos, 0, 8)) {
        throw std::runtime_error("invalid face or 45-degree step accepted");
    }
}

namespace {

using leviskull::BlockPos;
using namespace leviskull::protocol;

void require(bool condition, std::string_view message) {
    if (!condition) {
        throw std::runtime_error(std::string(message));
    }
}

std::string raw(std::initializer_list<unsigned> bytes) {
    std::string result;
    for (const auto byte : bytes) {
        result.push_back(static_cast<char>(byte));
    }
    return result;
}

std::string var(std::uint32_t n) {
    std::string result;
    while (n >= 128) {
        result.push_back(static_cast<char>((n & 127U) | 128U));
        n >>= 7;
    }
    result.push_back(static_cast<char>(n));
    return result;
}

std::string field(unsigned type, std::string_view name, std::string_view value) {
    return raw({type}) + var(static_cast<std::uint32_t>(name.size())) + std::string(name) + std::string(value);
}

std::string str(std::string_view field_name, std::string_view value) {
    return field(8, field_name, var(static_cast<std::uint32_t>(value.size())) + std::string(value));
}

std::string floatTag(std::string_view name, float value) {
    const auto bits = std::bit_cast<std::uint32_t>(value);
    return field(5, name, raw({bits & 255U, (bits >> 8) & 255U, (bits >> 16) & 255U, bits >> 24}));
}

std::string item(std::string_view key,
                 std::string_view name     = "minecraft:player_head",
                 unsigned         count    = 1,
                 std::string_view skin_tag = leviskull::kSkinTag) {
    // Tag and top-level fields may appear in any order.
    const auto tag = field(10, "tag", str(skin_tag, key) + raw({0}));
    return field(10,
                 "Item",
                 tag + field(2, "Damage", raw({0, 0})) + str("Name", name) + field(1, "Count", raw({count}))
                     + raw({0}));
}

std::string root(std::string_view entries) {
    return raw({10, 0}) + std::string(entries) + raw({0});
}

std::string sized(std::string_view bytes) {
    return var(static_cast<std::uint32_t>(bytes.size())) + std::string(bytes);
}

void testChunkDelivery(const std::string& frame, const std::string& foreign, const std::string& prefix) {
    // v9 block data with two layers: 3-bit indices padded to full words; single-value secondary layer.
    const auto terrain = raw({9, 2, 252, 7}) + std::string(4 * 410, '\0') + raw({2, 0, 1, 0});
    // Fixed-LE center (-1,-3,17). Entry (-1,-1,+1) lies in subchunk (-2,-4,18).
    const auto  center     = raw({0xff, 0xff, 0xff, 0xff, 0xfd, 0xff, 0xff, 0xff, 17, 0, 0, 0});
    const auto  entry      = raw({0xff, 0xff, 1, 1, 1});
    const auto  no_heights = raw({0, 0, 0, 0});
    const auto  all_air    = raw({0, 0, 0, 6, 0}) + no_heights + raw({0});
    std::string heights    = raw({1, 1});
    for (int i = 0; i < 16; ++i) {
        heights += raw({16}) + std::string(16, '\0');
    }
    heights += raw({4, 0});
    const auto inline_data =
        raw({0, 0}) + center + raw({2}) + entry + sized(terrain + foreign + frame) + heights + raw({0}) + all_air;
    const auto inline_chunk = decodeSubChunkFrames(inline_data);
    require(inline_chunk && inline_chunk->dimension == 0 && inline_chunk->updates.size() == 1,
            "decode uncached subchunk with packed block storage, heights and unrelated actor");
    require(inline_chunk->coverage.size() == 2 && inline_chunk->coverage[0].contains({-17, -64, 302})
                && !inline_chunk->coverage[0].contains({-17, -48, 302})
                && inline_chunk->coverage[1].contains({-16, -48, 272}),
            "successful and all-air subchunks cover only their exact section");
    require(inline_chunk->updates.front().original_payload == prefix + frame
                && inline_chunk->updates.front().masked_payload == decodeFrameUpdate(prefix + frame)->masked_payload,
            "subchunk actors are reconstructed as original and masked #56 payloads");

    const auto cached_subchunk =
        raw({1, 0}) + center + raw({1}) + entry + sized(frame) + no_heights + raw({1, 0x12, 0x34, 0, 0, 0, 0, 0, 0});
    const auto cached = decodeSubChunkFrames(cached_subchunk);
    require(cached && cached->updates.size() == 1 && cached->updates.front().original_payload == prefix + frame,
            "cached subchunk embeds only concatenated actor roots; blob hash remains untouched");

    require(!decodeSubChunkFrames(inline_data + raw({0})), "reject trailing subchunk envelope bytes");
    require(!decodeSubChunkFrames(raw({0, 0}) + center + raw({1}) + entry + sized(raw({10}) + frame) + no_heights
                                  + raw({0})),
            "do not search past an unsupported subchunk version for NBT marker bytes");
    auto wrong_subchunk = cached_subchunk;
    wrong_subchunk[16]  = 0; // Relative Y changes from -1 to 0.
    require(!decodeSubChunkFrames(wrong_subchunk), "reject actor outside declared subchunk");

    const auto announce     = raw({3, 36, 0}); // x=-2, z=18, dimension=0.
    const auto single_biome = raw({1, 0}) + std::string(23, '\xff');
    const auto inline_level = decodeLevelChunkFrames(
        announce + raw({1, 0, 0, 0}) + sized(terrain + single_biome + raw({0}) + foreign + frame) + raw({0}));
    require(inline_level && inline_level->updates.size() == 1
                && inline_level->updates.front().original_payload == prefix + frame,
            "decode full chunk after known block, biome and border boundaries");
    require(inline_level->coverage.size() == 1 && inline_level->coverage[0].contains({-17, 319, 302})
                && !inline_level->coverage[0].contains({-16, 319, 302}),
            "full LevelChunk covers entire matching column");
    const auto announcement =
        decodeLevelChunkFrames(announce + raw({0, 1, 48, 0, 0}) + sized(single_biome + raw({0})) + raw({1}));
    require(announcement && announcement->updates.empty() && announcement->coverage.empty(),
            "request-mode LevelChunk announces biome data but does not cover any frame positions");
    const auto cached_level = decodeLevelChunkFrames(announce + raw({0, 0, 1, 1}) + std::string(8, '\0')
                                                     + sized(raw({0}) + frame) + raw({0}));
    require(cached_level && cached_level->updates.size() == 1
                && cached_level->updates.front().original_payload == prefix + frame,
            "cached LevelChunk tail begins at the border count");
    require(!decodeLevelChunkFrames(announce + raw({0, 0, 1, 0}) + sized(raw({1}) + frame) + raw({0})),
            "fail closed on unsupported border blocks");

    constexpr std::uint32_t kLarge = 2 * 1024 * 1024 + 1;
    const auto              oversized_unrelated =
        root(str("id", "Chest") + field(7, "payload", var(2 * kLarge) + std::string(kLarge, 'a')));
    const auto valid_after_large = decodeSubChunkFrames(
        raw({0, 0}) + center + raw({1}) + entry + sized(terrain + oversized_unrelated + frame) + no_heights + raw({0}));
    require(valid_after_large && valid_after_large->updates.size() == 1
                && valid_after_large->updates.front().original_payload == prefix + frame,
            "consume valid large unrelated NBT structurally without retaining it or losing later frames");
}

void testFrameWire() {
    // x=-17 (33), y=-64 (127), z=302 (604), all zigzag including negative Y.
    const auto prefix  = raw({33, 127, 0xdc, 0x04});
    const auto xyz     = field(3, "x", raw({33})) + field(3, "y", raw({127})) + field(3, "z", raw({0xdc, 0x04}));
    const auto key     = "lsk1:p:" + std::string(64, 'b');
    const auto glow    = str("id", "GlowItemFrame");
    const auto base    = xyz + glow + field(1, "isMovable", raw({1}));
    const auto tails   = field(9, "futureList", raw({10, 4}) + str("Item", "nested, must stay intact") + raw({0, 0}))
                         + field(7, "futureBytes", raw({6, 0, 10, 0})) + field(9, "emptyList", raw({0, 0}))
                         + field(11, "futureInts", raw({2, 0x81, 0x02}))
                         + field(12, "futureLongs", raw({2, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 1}))
                         + str("UTF8", std::string(130, 'y'));
    auto       payload = prefix + root(base + item(key) + floatTag("ItemRotation", -45.0F) + tails);
    const auto frame   = decodeFrameUpdate(payload);
    require(frame && frame->glow && frame->id() == "GlowItemFrame" && frame->position == BlockPos{-17, -64, 302}
                && frame->turn == 7 && frame->skin_key == key,
            "decode named glow frame with signed xyz and negative item rotation");
    require(frame->masked_payload == prefix + root(base + floatTag("ItemRotation", -45.0F) + tails),
            "mask removes only root Item, preserving unrelated fields byte-for-byte");
    const auto masked = decodeFrameUpdate(*frame->masked_payload);
    require(masked && !masked->skin_key && !masked->masked_payload && masked->turn == 7,
            "synthetic mask remains a valid empty glow frame retaining rotation");

    const auto foreign   = root(xyz + str("id", "Chest") + item(key));
    const auto frame_nbt = root(base + item(key));
    testChunkDelivery(frame_nbt, foreign, prefix);
    const auto block_entities = foreign + frame_nbt + root("");
    const auto first          = decodeFrameNbt(block_entities);
    require(first && first->consumed == foreign.size() && !first->update, "walk non-frame root in chunk stream");
    const auto second = decodeFrameNbt(std::string_view(block_entities).substr(first->consumed));
    require(second && second->consumed == frame_nbt.size() && second->update && second->update->skin_key == key
                && second->update->turn == 0 && second->update->masked_payload == root(base),
            "walk next frame root, without copying the rest of a chunk tail");

    const auto normal = str("id", "ItemFrame");
    const auto oversized_head =
        decodeFrameUpdate(prefix + root(normal + item(key) + str("future", std::string(4096, 'w'))));
    require(oversized_head && !oversized_head->skin_key && !oversized_head->masked_payload
                && oversized_head->original_payload.empty(),
            "cap retained frame payloads and leave oversized heads vanilla");
    for (unsigned step = 0; step < 8; ++step) {
        const auto turned =
            decodeFrameUpdate(prefix + root(normal + item(key) + floatTag("ItemRotation", 45.0F * step + 360.0F)));
        require(turned && !turned->glow && turned->id() == "ItemFrame" && turned->turn == step,
                "all eight turns; fallback to packet positions without duplicated NBT xyz");
    }

    const std::string_view wrong_item = "minecraft:diamond";
    for (const auto& contents : {item(key, wrong_item),
                                 item(""),
                                 item(std::string(129, 'a')),
                                 item(key, "minecraft:player_head", 0),
                                 item(key, "minecraft:player_head", 255),
                                 item(std::string("a\0b", 3)),
                                 item(key, "minecraft:player_head", 1, "EnderSkull"),
                                 item(std::string(64, 'b')),
                                 str(leviskull::kSkinTag, key),
                                 std::string{}}) {
        const auto not_owned = decodeFrameUpdate(prefix + root(normal + contents));
        require(not_owned && !not_owned->skin_key && !not_owned->masked_payload,
                "leave empty and unrelated items alone");
    }
    require(!decodeFrameUpdate(prefix + foreign), "never interpret another actor as a frame");
    require(!decodeFrameUpdate(frame_nbt), "standalone packet must have a position prefix");
    require(!decodeFrameUpdate(payload + raw({0})), "reject trailing bytes in standalone packet");
    require(!decodeFrameUpdate(raw({32, 127, 0xdc, 4}) + frame_nbt), "reject mismatched header position/NBT position");
    require(!decodeFrameUpdate(raw({0xff, 0xff, 0xff, 0xff, 0x1f}) + payload), "reject coordinate varint overflow");
    require(!decodeFrameUpdate(prefix + root(glow + normal + item(key))), "reject duplicate actor id");
    require(!decodeFrameUpdate(prefix + root(normal + item(key) + item(key))), "reject duplicate root item");
    require(
        !decodeFrameUpdate(prefix + root(normal + floatTag("ItemRotation", std::numeric_limits<float>::infinity()))),
        "reject non-finite rotation");
    require(!decodeFrameUpdate(prefix + root(normal + field(7, "bad", raw({1})))), "reject negative array length");
    require(!decodeFrameUpdate(prefix + root(normal + field(9, "bad", raw({0, 2, 0})))), "reject non-empty end list");
    require(!decodeFrameUpdate(prefix + root(normal + field(12, "bad", raw({2}) + std::string(10, '\xff')))),
            "reject oversized long-array varint");
    auto deep = raw({0});
    for (unsigned i = 0; i < 40; ++i) {
        deep = field(10, "more", deep) + raw({0});
    }
    require(!decodeFrameUpdate(prefix + root(normal + field(10, "deep", deep))), "reject excessive nesting");
    require(!decodeFrameUpdate(prefix + root(normal + field(7, "large", var(4'194'304) + std::string(2'097'152, 'x')))),
            "bound NBT work and size");
    for (std::size_t n = 0; n < payload.size(); ++n) {
        require(!decodeFrameUpdate(std::string_view(payload).substr(0, n)), "every truncated packet must fail closed");
    }

    // Results own both the key and binary strings, not views into Endstone's transient event data.
    payload.clear();
    payload.shrink_to_fit();
    require(frame->skin_key == key
                && frame->masked_payload == prefix + root(base + floatTag("ItemRotation", -45.0F) + tails),
            "keep masked frame and key alive after packet event returns");
}

void testAudienceSchedule() {
    using leviskull::frame::AudienceSchedule;
    AudienceSchedule schedule;

    struct Audience {
        bool          exists    = false;
        bool          hasFrames = false;
        std::uint64_t readyAt   = 0;
        std::uint64_t created   = 0;

        [[nodiscard]] bool          prejoin() const noexcept { return exists && !readyAt; }
        [[nodiscard]] std::uint64_t readiness() const noexcept { return exists && hasFrames ? readyAt : 0; }
    };
    std::array<Audience, 256> viewers{};
    const auto                replace = [&](std::size_t number, Audience next) {
        auto& old = viewers[number];
        if (old.prejoin() && (!next.prejoin() || old.created != next.created)) {
            schedule.removePrejoin(old.created);
        }
        if (next.prejoin() && (!old.prejoin() || old.created != next.created)) {
            schedule.addPrejoin(next.created);
        }
        schedule.changeReadiness(old.readiness(), next.readiness());
        old = next;
    };
    const auto joined = [&](bool hasFrames = false) {
        return Audience{.exists = true, .hasFrames = hasFrames, .readyAt = schedule.readyAfterWarmup()};
    };
    const auto prejoin    = [&] { return Audience{.exists = true, .hasFrames = true, .created = schedule.tick()}; };
    const auto anyReadyAt = [&](std::uint64_t tick) {
        return std::ranges::any_of(viewers,
                                   [&](const auto& entry) { return entry.readiness() && entry.readiness() <= tick; });
    };
    const auto expired = [&](const Audience& entry) {
        return entry.prejoin() && schedule.tick() - entry.created > 300;
    };
    const auto advance = [&] {
        require(schedule.needsPlayers() == anyReadyAt(schedule.tick() + 1), "player lookup readiness matches old scan");
        schedule.advance();
        require(schedule.hasReadyAudience() == anyReadyAt(schedule.tick()), "refresh readiness matches old scan");
        require(schedule.prejoinsDue() == std::ranges::any_of(viewers, expired), "exact prejoin deadline");
        if (schedule.prejoinsDue()) {
            for (std::size_t i = 0; i < viewers.size(); ++i) {
                const auto& viewer = viewers[i];
                const bool  due    = viewer.prejoin() && schedule.prejoinExpired(viewer.created);
                require(due == expired(viewer), "prejoin pruning matches the old age predicate");
                if (due) {
                    replace(i, {});
                }
            }
            require(!schedule.prejoinsDue(), "all due prejoin records were removed");
        }
    };

    // A full map of idle viewers used to need two scans per tick. It needs neither a player visit nor a prune.
    for (std::size_t i = 0; i < viewers.size(); ++i) {
        replace(i, joined());
    }
    for (int i = 0; i < 1'000; ++i) {
        advance();
        require(!schedule.hasReadyAudience() && !schedule.prejoinsDue(), "quiet tick schedules no audience visits");
    }
    replace(0, prejoin()); // observed before PlayerJoin
    replace(1, prejoin()); // never joins, sharing the same deadline
    replace(2, prejoin());
    replace(0, joined(true)); // transferring to joined cancels just its own expiry
    replace(2, {});           // disconnecting an unjoined viewer also cancels its expiry
    for (int i = 0; i < 19; ++i) {
        advance();
    }
    require(!schedule.hasReadyAudience() && schedule.needsPlayers(), "collect players for the 20th warmup tick");
    advance();
    require(schedule.hasReadyAudience(), "prejoin frames are activated after warmup");
    replace(0, joined()); // dimension reset drops the frames and restarts warmup
    replace(2, joined(true));
    replace(2, {}); // disconnect during warmup
    require(!schedule.hasReadyAudience() && !schedule.needsPlayers(), "reset removes active work immediately");
    for (int i = 20; i < 300; ++i) {
        advance();
    }
    require(viewers[1].exists, "unjoined records survive exactly 300 ticks");
    advance();
    require(!viewers[1].exists && viewers[0].exists, "only the unjoined record is removed at age 301");

    // Cycle both deadline rings; late-arriving/removing frames must not leave stale counts in reused slots.
    for (int i = 0; i < 700; ++i) {
        const auto slot = static_cast<std::size_t>(i % 4);
        if (i % 7 == 0) {
            replace(slot, prejoin());
        } else if (i % 5 == 0) {
            replace(slot, joined(i % 2 == 0));
        } else if (auto snapshot = viewers[slot]; snapshot.exists && snapshot.readyAt) {
            snapshot.hasFrames = i % 2 == 0;
            replace(slot, snapshot);
        }
        advance();
    }
    const auto beforeClear = schedule.tick();
    schedule.clear();
    viewers.fill({});
    require(schedule.tick() == beforeClear, "clear does not rewind the display tick");
    for (int i = 0; i < 302; ++i) {
        advance();
    }
}

} // namespace

void testFrameSelection() {
    using namespace leviskull;
    struct Entry {
        std::uint64_t observed_at = 0;
        std::uint64_t retry_at    = 0;
    };
    std::map<BlockPos, Entry> frames;
    frame::Selection          selection;
    constexpr Point           feet{0, 64.5F, 0};
    for (int x = -8; x < 8; ++x) {
        for (int z = -4; z < 4; ++z) {
            frames.try_emplace({x, 64, z});
        }
    }
    std::vector<std::pair<float, BlockPos>> expected;
    for (const auto& [pos, entry] : frames) {
        const float x = pos.x + 0.5F, z = pos.z + 0.5F;
        expected.emplace_back(x * x + z * z, pos);
    }
    std::ranges::sort(expected);
    const auto first   = expected.front().second;
    const auto matches = [&](std::size_t start) {
        return std::ranges::equal(selection.positions(),
                                  std::span(expected).subspan(start, frame::Selection::kMaxVisible),
                                  {},
                                  std::identity{},
                                  [](const auto& row) { return row.second; });
    };
    unsigned   retired = 0, probes = 0;
    const auto retire = [&](BlockPos, Entry&, bool restore) {
        require(restore, "only loaded frames are retired in this layout");
        ++retired;
    };
    const auto ready = [&](BlockPos) {
        ++probes;
        return true;
    };
    require(selection.needsRanking(feet, 0), "first frame selection always ranks");
    const auto ranked = selection.rebuild(feet, 0, frames, retire, ready);
    require(matches(0) && retired == 112 && probes == 0, "nearest 16 frames use position order to break ties");
    for (std::size_t i = 0; i < selection.positions().size(); ++i) {
        require(ranked[i] == &frames.at(selection.positions()[i]), "the current pass borrows the matching map node");
    }
    require(selection.needsVisit(1) && selection.needsVisit(2), "unshown frames remain active for preload and reveal");
    selection.settle();
    for (std::uint64_t tick = 1; tick <= 200; ++tick) {
        require(!selection.needsRanking(feet, tick) && !selection.needsPrune(tick)
                    && selection.needsVisit(tick) == (tick % 5 == 0),
                "settled frames keep the original five-tick native check without scanning the other 112 entries");
    }
    selection.wake();
    require(selection.needsVisit(201) && !selection.needsRanking(feet, 201),
            "a packet requesting a remask wakes the selection without changing its ranking");
    require(selection.needsRanking({0.001F, 64.5F, 0}, 201) && selection.needsRanking({0, 64.501F, 0}, 201)
                && selection.needsRanking({0, 64.5F, -0.001F}, 201),
            "movement on any axis invalidates the distance order without quantization");

    frames.at(first).retry_at = 205;
    selection.invalidate();
    require(selection.needsRanking(feet, 201), "a failed candidate forces a fresh selection");
    selection.rebuild(feet, 201, frames, retire, ready);
    selection.settle();
    require(matches(1) && !selection.needsRanking(feet, 204) && selection.needsRanking(feet, 205),
            "cooldown lets the next frame fill the slot until the exact retry tick");
    selection.rebuild(feet, 205, frames, retire, ready);
    require(matches(0) && selection.needsVisit(206), "the nearest frame is reactivated after its cooldown");
    frames.erase(first);
    selection.invalidate();
    selection.rebuild(feet, 206, frames, retire, ready);
    require(matches(1), "a chunk replacement leaves no borrowed entry or stale render slot");

    frames.clear();
    constexpr Point    center{0.5F, 64.5F, 0.5F};
    constexpr BlockPos edge{32, 64, 0}, far{33, 64, 0}, closer{1, 64, 0};
    frames.emplace(edge, Entry{});
    frames.emplace(far, Entry{220, 0});
    frames.emplace(closer, Entry{220, 420});
    selection.invalidate();
    selection.rebuild(center, 220, frames, retire, ready);
    selection.settle();
    require(selection.positions().size() == 1 && selection.positions().front() == edge && probes == 0,
            "the radius is inclusive, with both far and cooling frames dormant");
    const auto unloaded = [&](BlockPos pos) {
        ++probes;
        return pos != far;
    };
    require(!selection.needsPrune(259) && selection.needsPrune(260), "dormant maintenance uses the 20 tick cadence");
    selection.prune(260, frames, unloaded);
    require(probes == 0 && frames.size() == 3, "age 40 remains inside the native chunk loading grace period");
    selection.prune(280, frames, unloaded);
    require(probes == 2 && !frames.contains(far) && frames.contains(closer) && !selection.needsRanking(center, 280)
                && selection.positions().front() == edge,
            "prune expired unloaded frames without reranking or discarding loaded frames");
    require(!selection.needsRanking(center, 419) && selection.needsRanking(center, 420),
            "a long skin retry survives intervening dormant cleanup passes");
    selection.rebuild(center, 420, frames, retire, ready);
    require(selection.positions().size() == 2 && selection.positions().front() == closer && !selection.needsPrune(440),
            "a recovered nearer frame returns to the front and no dormant work remains");
}

void testFrameMovement() {
    using namespace leviskull;
    struct Entry {
        std::uint64_t observed_at = 0, retry_at = 0;
        bool          visible = false;
    };
    const auto ready  = [](BlockPos) { return true; };
    const auto retire = [](BlockPos, Entry& entry, bool restore) {
        require(restore, "moving away from a loaded frame restores the vanilla item");
        entry.visible = false;
    };
    std::size_t scanned = 0, full = 0;
    for (int viewer = 0; viewer < 32; ++viewer) {
        std::map<BlockPos, Entry> frames;
        frame::Selection          selection;
        const int                 base = (viewer - 16) * 1024;
        const int                 step = 1 + viewer % 6;
        for (int x = -8; x < 8; ++x) {
            for (int z = -4; z < 4; ++z) {
                frames.try_emplace({base + x * step, 64 + (x + z) % 3, z * step - base});
            }
        }
        std::vector<std::pair<float, BlockPos>> expected;
        for (std::uint64_t tick = 1; tick <= 256; ++tick) {
            const auto  phase = static_cast<int>(tick + viewer);
            const Point feet{
                base + (phase % 80 - 40) / 8.0F, 64 + phase % 13 / 32.0F, (phase % 40 - 20) / 16.0F - base};
            if (tick == 33 || tick == 167) {
                frames.at(selection.positions().front()).retry_at = tick + 8;
                selection.invalidate();
            }
            if (tick == 103) {
                frames.erase(selection.positions().front());
                frames.try_emplace({base, 65, -base});
                selection.invalidate(); // Same frame count, different position.
            }

            expected.clear();
            for (const auto& [pos, entry] : frames) {
                const float d = frame::Selection::distance(feet, pos);
                if (d <= 32 * 32 && tick >= entry.retry_at) {
                    expected.emplace_back(d, pos);
                }
            }
            std::ranges::sort(expected);
            expected.resize(std::min(expected.size(), frame::Selection::kMaxVisible));
            const auto rows     = selection.rebuild(feet, tick, frames, retire, ready);
            const auto selected = selection.positions();
            require(selected.size() == expected.size(), "moving selection fills every available slot");
            for (std::size_t i = 0; i < expected.size(); ++i) {
                auto& entry = frames.at(expected[i].second);
                require(selected[i] == expected[i].second, "shortlist matches exhaustive ranking");
                require(rows[i] == (selection.needsVisit(tick) ? &entry : nullptr),
                        "borrow map nodes only when processing the visible set");
                require(entry.visible || selection.needsVisit(tick), "newly visible frames wake a settled view");
                entry.visible = true;
            }
            require(std::ranges::count_if(frames, [](const auto& frame) { return frame.second.visible; })
                        == static_cast<std::ptrdiff_t>(selected.size()),
                    "all former slots outside the moving selection retire");
            selection.settle();
            scanned += selection.lastScanned();
            full += frames.size();
        }
    }
    require(scanned * 2 < full, "short strides avoid most candidate distance calculations");

    std::map<BlockPos, Entry> lane;
    for (int x = -64; x < 64; ++x) {
        lane.try_emplace({x, 64, 0});
    }
    frame::Selection jumping;
    jumping.rebuild({-30, 64, 0}, 1, lane, retire, ready);
    jumping.rebuild({30, 64, 0}, 2, lane, retire, ready);
    require(jumping.lastScanned() == lane.size() && jumping.positions().front().x == 29,
            "a long jump ranks from the new position without reusing the former shortlist");
    jumping.rebuild({30.125F, 64, 0}, 3, lane, retire, ready);
    jumping.rebuild({30.25F, 64, 0}, 4, lane, retire, ready);
    require(jumping.lastScanned() < lane.size() && jumping.positions().front().x == 30,
            "shortlist reuse resumes after short steps at the destination");
    jumping.rebuild({31.25F, 64, 0}, 5, lane, retire, ready);
    jumping.rebuild({32.25F, 64, 0}, 6, lane, retire, ready);
    require(jumping.lastScanned() < lane.size() && jumping.positions().front().x == 32,
            "a faster step expands the shortlist without dropping newly nearest frames");

    frame::Selection          stable;
    std::map<BlockPos, Entry> pair{{{-1, 64, 0}, {}}, {{0, 64, 0}, {}}};
    stable.rebuild({-0.1F, 64, 0}, 23, pair, retire, ready);
    stable.settle();
    const auto idle = stable.rebuild({0.1F, 64, 0}, 24, pair, retire, ready);
    require(!stable.needsVisit(24) && !idle[0] && !idle[1] && stable.positions().front().x == 0,
            "a settled reorder without a membership change borrows no nodes");
    const auto due = stable.rebuild({0.2F, 64, 0}, 25, pair, retire, ready);
    require(stable.needsVisit(25) && due[0] && due[1], "verification still borrows all selected rows on schedule");

    // A short move swaps the two frames crossing the 32-block boundary. A stationary
    // maintenance pass must use the new feet, not the anchor that built the shortlist.
    constexpr BlockPos        left{-32, 64, 0}, right{32, 64, 0};
    constexpr Point           west{0.25F, 64.5F, 0.5F}, east{0.75F, 64.5F, 0.5F};
    std::map<BlockPos, Entry> edges{{left, {}}, {right, {}}};
    frame::Selection          selection;
    selection.rebuild(west, 57, edges, retire, ready);
    require(selection.positions().size() == 1 && selection.positions().front() == left, "west edge in range");
    selection.rebuild(east, 58, edges, retire, ready);
    require(selection.positions().size() == 1 && selection.positions().front() == right && selection.needsPrune(60),
            "a candidate outside the anchor radius can enter within one stride");
    selection.prune(60, edges, [&](BlockPos pos) {
        require(pos == left, "maintenance probes only the currently out-of-range frame");
        return false;
    });
    selection.rebuild(west, 61, edges, retire, ready);
    require(edges.size() == 1 && edges.contains(right) && selection.positions().empty(),
            "a pruned position never returns from a stale shortlist");
    edges.at(right).retry_at = 64;
    selection.invalidate();
    selection.rebuild(west, 62, edges, retire, ready);
    selection.rebuild(east, 63, edges, retire, ready);
    require(selection.positions().empty() && selection.needsRanking(east, 64),
            "crossing the radius during cooldown preserves the retry deadline");
    selection.rebuild(east, 64, edges, retire, ready);
    require(selection.positions().size() == 1 && selection.positions().front() == right, "cooldown expires exactly");
}

void testFrameDisplays() {
    using namespace leviskull;
    testFixedPivot();
    testFrameWire();
    testAudienceSchedule();

    require(planFrameRefresh(0, true, false, false) == FrameRefreshPlan{false, false, false}
                && planFrameRefresh(3, true, false, false) == FrameRefreshPlan{false, false, false},
            "PlayerList ADD is the only immediate frame packet");
    require(planFrameRefresh(4, true, false, false) == FrameRefreshPlan{true, false, false}
                && planFrameRefresh(19, false, false, false) == FrameRefreshPlan{false, false, false},
            "hold the synthetic actor until tick 4 and keep it hidden before tick 20");
    require(planFrameRefresh(20, false, false, false) == FrameRefreshPlan{false, true, false}
                && planFrameRefresh(33, false, true, false) == FrameRefreshPlan{false, false, false},
            "reveal the tiny actor before the rotation track or item mask");
    require(planFrameRefresh(34, false, true, false) == FrameRefreshPlan{false, false, true}
                && planFrameRefresh(35, false, true, true) == FrameRefreshPlan{false, false, false},
            "activate and swap once after warmup; no periodic pose recreation");
    require(planFrameRefresh(35, true, false, false) == FrameRefreshPlan{true, true, true},
            "missed refresh catches up all three phases in order");
}
