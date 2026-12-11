#include "FrameWire.h"

#include "appearance/SkinKey.h"

#include <bit>
#include <cmath>
#include <limits>
#include <utility>

namespace leviskull::protocol {
namespace {

// Bedrock network little-endian NBT: zigzag int/long, varuint string lengths, fixed LE short/float/double.
enum class Tag : std::uint8_t {
    End,
    Byte,
    Short,
    Int,
    Long,
    Float,
    Double,
    ByteArray,
    String,
    List,
    Compound,
    IntArray,
    LongArray,
};

constexpr std::size_t kMaxNbtBytes          = 2 * 1024 * 1024;
constexpr unsigned    kMaxNbtDepth          = 32;
constexpr std::size_t kMaxChunkPacketBytes  = 8 * 1024 * 1024;
constexpr std::size_t kMaxChunkFrameUpdates = 1024;
constexpr std::size_t kMaxFrameWireBytes    = 4096;
constexpr std::size_t kMaxPositionBytes     = 3 * 5; // Three signed int32 varints.

class Reader {
public:
    explicit Reader(std::string_view bytes) : mBytes(bytes) {}

    [[nodiscard]] std::size_t offset() const { return mOffset; }
    [[nodiscard]] std::size_t remaining() const { return mBytes.size() - mOffset; }

    [[nodiscard]] std::string_view rest() const { return mBytes.substr(mOffset); }

    std::optional<std::string_view> take(std::size_t n) {
        if (n > remaining()) {
            return std::nullopt;
        }
        auto part = mBytes.substr(mOffset, n);
        mOffset += n;
        return part;
    }

    std::optional<std::uint8_t> byte() {
        if (auto bytes = take(1)) {
            return static_cast<std::uint8_t>((*bytes)[0]);
        }
        return std::nullopt;
    }

    std::optional<bool> flag() {
        const auto n = byte();
        if (!n || *n > 1) {
            return std::nullopt;
        }
        return *n == 1;
    }

    template <typename U> std::optional<U> var() {
        U value = 0;
        for (unsigned shift = 0; shift < std::numeric_limits<U>::digits; shift += 7) {
            const auto b = byte();
            if (!b) {
                return std::nullopt;
            }
            const auto part = static_cast<U>(*b & 127U);
            if (part > (std::numeric_limits<U>::max() >> shift)) {
                return std::nullopt;
            }
            value |= part << shift;
            if ((*b & 128U) == 0) {
                return value;
            }
        }
        return std::nullopt;
    }

    std::optional<std::int32_t> integer() {
        if (auto n = var<std::uint32_t>()) {
            return static_cast<std::int32_t>(*n >> 1) ^ -static_cast<std::int32_t>(*n & 1U);
        }
        return std::nullopt;
    }

    std::optional<std::uint32_t> word() {
        const auto buffer = take(4);
        if (!buffer) {
            return std::nullopt;
        }
        std::uint32_t bits = 0;
        for (unsigned i = 0; i < 4; ++i) {
            bits |= static_cast<std::uint32_t>(static_cast<std::uint8_t>((*buffer)[i])) << (8 * i);
        }
        return bits;
    }

    std::optional<std::string_view> string() {
        if (auto n = var<std::uint32_t>()) {
            return take(*n);
        }
        return std::nullopt;
    }

    std::optional<Tag> type() {
        if (auto b = byte(); b && *b <= static_cast<std::uint8_t>(Tag::LongArray)) {
            return static_cast<Tag>(*b);
        }
        return std::nullopt;
    }

    template <typename Inspect> bool compound(unsigned depth, Inspect inspect) {
        if (depth > kMaxNbtDepth) {
            return false;
        }
        while (const auto tag = type()) {
            if (*tag == Tag::End) {
                return true;
            }
            const auto begin = mOffset - 1;
            const auto name  = string();
            const auto start = mOffset;
            if (!name || !skip(*tag, depth + 1)) {
                return false;
            }
            inspect(*name, *tag, mBytes.substr(start, mOffset - start), begin, mOffset);
        }
        return false;
    }

private:
    bool skip(Tag tag, unsigned depth) {
        if (depth > kMaxNbtDepth) {
            return false;
        }
        switch (tag) {
        case Tag::Byte:
            return take(1).has_value();
        case Tag::Short:
            return take(2).has_value();
        case Tag::Int:
            return var<std::uint32_t>().has_value();
        case Tag::Long:
            return var<std::uint64_t>().has_value();
        case Tag::Float:
            return take(4).has_value();
        case Tag::Double:
            return take(8).has_value();
        case Tag::String:
            return string().has_value();
        case Tag::Compound:
            return compound(depth, [](auto...) {});
        case Tag::List: {
            const auto element = type();
            const auto n       = integer();
            if (!element || !n || *n < 0 || static_cast<std::size_t>(*n) > remaining()) {
                return false;
            }
            if (*element == Tag::End) {
                return *n == 0;
            }
            for (int i = 0; i < *n; ++i) {
                if (!skip(*element, depth + 1)) {
                    return false;
                }
            }
            return true;
        }
        case Tag::ByteArray:
        case Tag::IntArray:
        case Tag::LongArray: {
            const auto n = integer();
            if (!n || *n < 0 || static_cast<std::size_t>(*n) > remaining()) {
                return false;
            }
            if (tag == Tag::ByteArray) {
                return take(static_cast<std::size_t>(*n)).has_value();
            }
            for (int i = 0; i < *n; ++i) {
                if (tag == Tag::IntArray ? !var<std::uint32_t>() : !var<std::uint64_t>()) {
                    return false;
                }
            }
            return true;
        }
        case Tag::End:
            return false;
        }
        return false;
    }

    std::string_view mBytes;
    std::size_t      mOffset = 0;
};

struct Field {
    std::string_view name;
    Tag              tag      = Tag::End;
    bool             repeated = false;
    std::string_view value;
    std::size_t      begin = 0;
    std::size_t      end   = 0;

    explicit Field(std::string_view name) : name(name) {}

    [[nodiscard]] bool is(Tag expected) const { return !repeated && tag == expected; }

    [[nodiscard]] std::optional<std::string_view> string() const {
        if (is(Tag::String)) {
            return Reader(value).string();
        }
        return std::nullopt;
    }
};

template <typename... Fields> bool readFields(Reader& in, Fields&... fields) {
    return in.compound(0,
                       [&](std::string_view name, Tag tag, std::string_view value, std::size_t begin, std::size_t end) {
                           const auto record = [&](Field& field) {
                               if (field.name != name) {
                                   return false;
                               }
                               field.repeated = field.tag != Tag::End;
                               field.tag      = tag;
                               field.value    = value;
                               field.begin    = begin;
                               field.end      = end;
                               return true;
                           };
                           (void)(record(fields) || ...);
                       });
}

std::optional<std::string_view> skinKey(const Field& item) {
    if (!item.is(Tag::Compound)) {
        return std::nullopt;
    }
    Reader data(item.value);
    Field  name("Name"), count("Count"), user("tag");
    if (!readFields(data, name, count, user)
        || name.string() != std::optional<std::string_view>{"minecraft:player_head"} || !user.is(Tag::Compound)) {
        return std::nullopt;
    }
    if (count.tag != Tag::End) {
        if (!count.is(Tag::Byte)) {
            return std::nullopt;
        }
        const auto value = Reader(count.value).byte();
        if (!value || *value == 0 || *value > 127) {
            return std::nullopt;
        }
    }
    Reader tags(user.value);
    Field  key(kSkinTag);
    if (!readFields(tags, key)) {
        return std::nullopt;
    }
    const auto value = key.string();
    if (!value || !canAnimateSkin(*value)) {
        return std::nullopt;
    }
    return value;
}

std::optional<int> coordinate(const Field& field, std::optional<int> from_packet) {
    if (field.tag == Tag::End) {
        return from_packet;
    }
    if (!field.is(Tag::Int)) {
        return std::nullopt;
    }
    const auto n = Reader(field.value).integer();
    return !n || (from_packet && n != from_packet) ? std::nullopt : n;
}

std::optional<FrameNbt> decodeNbt(std::string_view bytes, std::optional<BlockPos> packet_position) {
    Reader in(bytes.substr(0, kMaxChunkPacketBytes));
    if (in.type() != Tag::Compound || !in.string()) {
        return std::nullopt;
    }
    Field id("id"), x("x"), y("y"), z("z"), rotation("ItemRotation"), item("Item");
    if (!readFields(in, id, x, y, z, rotation, item)) {
        return std::nullopt;
    }
    FrameNbt   root{in.offset(), {}};
    const auto actor = id.string();
    if (!actor || (*actor != "ItemFrame" && *actor != "GlowItemFrame")) {
        return root;
    }

    const auto px = coordinate(x, packet_position ? std::optional<int>{packet_position->x} : std::nullopt);
    const auto py = coordinate(y, packet_position ? std::optional<int>{packet_position->y} : std::nullopt);
    const auto pz = coordinate(z, packet_position ? std::optional<int>{packet_position->z} : std::nullopt);
    if (!px || !py || !pz || item.repeated) {
        return root;
    }

    std::uint8_t turn = 0;
    if (rotation.tag != Tag::End) {
        if (!rotation.is(Tag::Float)) {
            return root;
        }
        const auto bits = Reader(rotation.value).word();
        if (!bits) {
            return root;
        }
        const auto degrees = std::bit_cast<float>(*bits);
        if (!std::isfinite(degrees)) {
            return root;
        }
        const auto step = static_cast<int>(std::lround(std::fmod(degrees, 360.0F) / 45.0F));
        turn            = static_cast<std::uint8_t>((step + 8) % 8);
    }

    root.update.emplace(FrameUpdate{{*px, *py, *pz}, *actor == "GlowItemFrame", turn, {}, {}, {}});
    // Parse other block actors with no copies. Even a valid owned item remains native if replacing
    // it would exceed the per-viewer retained wire budget.
    if (root.consumed <= kMaxFrameWireBytes - kMaxPositionBytes) {
        if (const auto key = skinKey(item)) {
            root.update->skin_key.emplace(*key);
            auto& masked = root.update->masked_payload.emplace(bytes.substr(0, item.begin));
            masked.append(bytes.substr(item.end, root.consumed - item.end));
        }
    }
    return root;
}

void appendCoordinate(std::string& out, std::int32_t value) {
    auto n = (static_cast<std::uint32_t>(value) << 1U) ^ (value < 0 ? std::numeric_limits<std::uint32_t>::max() : 0U);
    while (n >= 128) {
        out.push_back(static_cast<char>((n & 127U) | 128U));
        n >>= 7U;
    }
    out.push_back(static_cast<char>(n));
}

// Only skip paletted network storage: no block-ID interpretation, per-block expansion or heuristic scanning.
bool skipPalette(Reader& in, bool inherited_allowed) {
    const auto header = in.byte();
    if (!header || (*header & 1U) == 0) {
        return false;
    }
    const unsigned bits = *header >> 1U;
    if (bits == 127) {
        return inherited_allowed;
    }
    if (bits == 0) {
        return in.integer().has_value();
    }
    if (bits > 6 && bits != 8 && bits != 16) {
        return false;
    }
    const auto per_word = 32U / bits;
    if (!in.take(4U * ((4096U + per_word - 1U) / per_word))) {
        return false;
    }
    const auto count = in.integer();
    if (!count || *count <= 0 || *count > 4096 || *count > (1 << bits)) {
        return false;
    }
    for (int i = 0; i < *count; ++i) {
        if (!in.integer()) {
            return false;
        }
    }
    return true;
}

bool skipBlockLayers(Reader& in, std::optional<std::int64_t> expected_y = {}) {
    const auto version = in.byte();
    const auto layers  = in.byte();
    if (!version || (*version != 8 && *version != 9) || !layers || *layers > 2) {
        return false;
    }
    if (*version == 9) {
        const auto y = in.byte();
        if (!y || (expected_y && std::bit_cast<std::int8_t>(*y) != *expected_y)) {
            return false;
        }
    }
    for (unsigned i = 0; i < *layers; ++i) {
        if (!skipPalette(in, true)) {
            return false;
        }
    }
    return true;
}

bool skipHeightMap(Reader& in) {
    const auto type    = in.byte();
    const auto present = in.flag();
    if (!type || *type > 4 || !present) {
        return false;
    }
    if (*present) {
        for (unsigned i = 0; i < 16; ++i) {
            if (in.var<std::uint32_t>() != 16 || !in.take(16)) {
                return false;
            }
        }
    }
    return true;
}

bool readFrameTail(std::string_view            bytes,
                   std::int64_t                x,
                   std::optional<std::int64_t> y,
                   std::int64_t                z,
                   std::vector<FrameUpdate>&   updates) {
    while (!bytes.empty()) {
        auto root = decodeNbt(bytes, std::nullopt);
        if (!root) {
            return false;
        }
        if (auto& frame = root->update; frame) {
            const auto& position = frame->position;
            const auto  chunk    = chunkPosition(position);
            if (chunk.x != x || chunk.z != z || (y && (position.y >> 4) != *y)
                || updates.size() == kMaxChunkFrameUpdates) {
                return false;
            }
            if (auto& masked = frame->masked_payload) {
                std::string prefix;
                appendCoordinate(prefix, position.x);
                appendCoordinate(prefix, position.y);
                appendCoordinate(prefix, position.z);
                frame->original_payload = prefix;
                frame->original_payload.append(bytes.substr(0, root->consumed));
                masked->insert(0, prefix);
            }
            updates.push_back(std::move(*frame));
        }
        bytes.remove_prefix(root->consumed);
    }
    return true;
}

} // namespace

std::optional<FrameNbt> decodeFrameNbt(std::string_view bytes) {
    return decodeNbt(bytes, std::nullopt);
}

std::optional<FrameUpdate> decodeFrameUpdate(std::string_view payload) {
    if (payload.size() > kMaxNbtBytes) {
        return std::nullopt;
    }
    Reader     in(payload);
    const auto x = in.integer(), y = in.integer(), z = in.integer();
    if (!x || !y || !z) {
        return std::nullopt;
    }
    const auto nbt  = payload.substr(in.offset());
    auto       root = decodeNbt(nbt, BlockPos{*x, *y, *z});
    if (!root || root->consumed != nbt.size() || !root->update) {
        return std::nullopt;
    }
    if (auto& masked = root->update->masked_payload) {
        masked->insert(0, payload.substr(0, in.offset()));
    }
    return std::move(root->update);
}

std::optional<FrameChunkUpdates> decodeSubChunkFrames(std::string_view payload) {
    if (payload.size() > kMaxChunkPacketBytes) {
        return std::nullopt;
    }
    Reader     in(payload);
    const auto cache     = in.flag();
    const auto dimension = in.integer();
    const auto center_x = in.word(), center_y = in.word(), center_z = in.word();
    const auto count = in.var<std::uint32_t>();
    if (!cache || !dimension || !center_x || !center_y || !center_z || !count || *count > 8192
        || *count > in.remaining() / 9) {
        return std::nullopt;
    }

    FrameChunkUpdates updates{*dimension, {}, {}};
    for (std::uint32_t i = 0; i < *count; ++i) {
        const auto dx = in.byte(), dy = in.byte(), dz = in.byte(), result = in.byte();
        const auto has_data = in.flag();
        if (!dx || !dy || !dz || !result || *result > 6 || !has_data) {
            return std::nullopt;
        }
        const auto data = *has_data ? in.string() : std::optional<std::string_view>{""};
        if (!data || !skipHeightMap(in) || !skipHeightMap(in)) {
            return std::nullopt;
        }
        const auto blob = in.flag();
        if (!blob || (*blob && !in.take(8))) {
            return std::nullopt;
        }
        if (*result != 1 && *result != 6) {
            continue;
        }

        const auto x =
            static_cast<std::int64_t>(std::bit_cast<std::int32_t>(*center_x)) + std::bit_cast<std::int8_t>(*dx);
        const auto y =
            static_cast<std::int64_t>(std::bit_cast<std::int32_t>(*center_y)) + std::bit_cast<std::int8_t>(*dy);
        const auto z =
            static_cast<std::int64_t>(std::bit_cast<std::int32_t>(*center_z)) + std::bit_cast<std::int8_t>(*dz);
        if (!std::in_range<int>(x) || !std::in_range<int>(y) || !std::in_range<int>(z)) {
            return std::nullopt;
        }
        if (*result == 1) {
            if (data->empty() && !*blob) {
                continue; // No authoritative uncached contents.
            }
            Reader body(*data);
            if (!*blob && !skipBlockLayers(body, y)) {
                return std::nullopt;
            }
            if (!readFrameTail(body.rest(), x, y, z, updates.updates)) {
                return std::nullopt;
            }
        }
        updates.coverage.push_back({{static_cast<int>(x), static_cast<int>(z)}, static_cast<int>(y)});
    }
    if (in.remaining() != 0) {
        return std::nullopt;
    }
    return updates;
}

std::optional<FrameChunkUpdates> decodeLevelChunkFrames(std::string_view payload) {
    if (payload.size() > kMaxChunkPacketBytes) {
        return std::nullopt;
    }
    Reader     in(payload);
    const auto x = in.integer(), z = in.integer(), dimension = in.integer();
    const auto layers    = in.var<std::uint32_t>();
    const auto has_limit = in.flag();
    if (!x || !z || !dimension || !layers || *layers > 64 || !has_limit || (*has_limit && !in.integer())) {
        return std::nullopt;
    }
    const auto cache = in.flag();
    const auto blobs = in.var<std::uint32_t>();
    if (!cache || !blobs || *blobs > 65 || !in.take(*blobs * 8U)) {
        return std::nullopt;
    }
    const auto data = in.string();
    if (!data || !in.flag() || in.remaining() != 0) {
        return std::nullopt;
    }
    FrameChunkUpdates updates{*dimension, {}, {}};
    if (data->empty()) {
        return updates;
    }

    Reader body(*data);
    if (!*cache) {
        // Non-cached LevelChunk embeds all biome storages, not just the listed block subchunks.
        constexpr std::array<unsigned, 3> kVanillaBiomeLayers{24, 8, 16};
        if (*dimension < 0 || static_cast<std::size_t>(*dimension) >= kVanillaBiomeLayers.size()) {
            return std::nullopt;
        }
        const auto biome_layers = kVanillaBiomeLayers[static_cast<std::size_t>(*dimension)];
        if (*layers > biome_layers) {
            return std::nullopt;
        }
        for (std::uint32_t i = 0; i < *layers; ++i) {
            if (!skipBlockLayers(body)) {
                return std::nullopt;
            }
        }
        for (unsigned i = 0; i < biome_layers; ++i) {
            if (!skipPalette(body, i != 0)) {
                return std::nullopt;
            }
        }
    }
    // Vanilla sends no education border blocks. Unknown border formats are left alone.
    if (body.byte() != 0 || !readFrameTail(body.rest(), *x, {}, *z, updates.updates)) {
        return std::nullopt;
    }
    if (!*has_limit) {
        updates.coverage.push_back({{*x, *z}, {}});
    }
    return updates;
}

} // namespace leviskull::protocol
