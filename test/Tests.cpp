#include "ClassicTest.h"
#include "HeadMaskConfig.h"
#include "appearance/Appearance.h"
#include "appearance/ClassicSkin.h"
#include "appearance/SkinKey.h"
#include "commands/CommandAccess.h"
#include "commands/LookupBatch.h"
#include "commands/Messages.h"
#include "display/HeadView.h"
#include "display/Wear.h"
#include "lookup/BedrockLookup.h"
#include "lookup/JavaWorker.h"
#include "lookup/RemoteIo.h"
#include "protocol/OutboundWire.h"
#include "protocol/Packets.h"
#include "storage/SkinCache.h"
#include "world/ChunkCache.h"

#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <limits>
#include <memory>
#include <stdexcept>
#include <thread>
#include <unordered_set>
#include <vector>

void testFrameDisplays();
void testFrameSelection();
void testFrameMovement();
void testSkinCacheLookup();
void testSkinProjection();
void testClassicTransparency();

namespace leviskull::tests {
void testBlockRoundCache();
void testNearbyPruning();
void testHeadChangeBatch();
void testHeadTransaction();
void testSpawnBatch();
void testSpawnRollback();
void testPreviewCleanup();
void testInventoryDelivery();
void testLookupDelivery();
void testLookupFailure();
} // namespace leviskull::tests

namespace {

using leviskull::ActorId;
using leviskull::BlockPos;
using leviskull::Facing;
using leviskull::Head;
namespace wire = leviskull::protocol;

void require(bool condition, std::string_view message) {
    if (!condition) {
        throw std::runtime_error(std::string(message));
    }
}

bool hasPositions(const leviskull::NearbyHeads& nearby, std::initializer_list<BlockPos> expected) {
    return std::ranges::equal(nearby.entries(), expected, {}, [](const auto* row) { return row->first; });
}

void testMessages() {
    namespace msg = leviskull::messages;
    using msg::Language;

    for (const auto locale : {"zh", "zh_CN", "zh_TW", "zh-Hans-CN", "ZH_hant"}) {
        require(msg::fromLocale(locale) == Language::Chinese, "Chinese server locale");
    }
    for (const auto locale : {"en", "en_US", "en-GB", "ja_JP", "", "zhx_CN", "x_zh"}) {
        require(msg::fromLocale(locale) == Language::English, "English fallback for other server locales");
    }

    const auto en = msg::fromLocale("en_US"), zh = msg::fromLocale("zh_CN");
    require(msg::kHelp[1].get(en).starts_with("/sk bedrock [Xbox gamertag]")
                && msg::kHelp[1].get(zh).starts_with("/sk bedrock [Xbox 昵称]")
                && msg::kAvatarHelp[0].get(zh).starts_with("/sk avatar"),
            "localized help preserves the command");
    require(msg::kNoModel.get(en) != msg::kNoModel.get(zh)
                && msg::kAvatarPermission.get(en) != msg::kAvatarPermission.get(zh),
            "lookup and permission errors have both languages");

    constexpr std::string_view name = "Player {#42}";
    require(msg::kIssued.get(en, msg::kPlayerHead.get(en, name)) == "Received: Player {#42}'s Head"
                && msg::kIssued.get(zh, msg::kPlayerHead.get(zh, name)) == "已发放：Player {#42} 的头颅",
            "localize item titles and confirmations without treating names as format strings");
    require(msg::kIssuedSyncFailed.get(en, name).starts_with("Received: Player {#42}")
                && msg::kIssuedSyncFailed.get(zh, name).starts_with("已发放：Player {#42}"),
            "sync failure confirms ownership in both languages");
    require(msg::kAvatarShown.get(en, "Persona", msg::kHeadOnly.get(en), msg::kOriginalId.get(en), 60)
                    == "Persona head-only preview (original ID; 60 seconds). Only you can see it, and nothing "
                       "is saved."
                && msg::kAvatarShown.get(zh, "Persona", msg::kHeadOnly.get(zh), msg::kOriginalId.get(zh), 60)
                       == "已发送 Persona 头部预览（原 ID，60 秒）。仅你可见，不写入存档。",
            "localize formatted preview text and its fragments");
}

void testCommandAccess() {
    using namespace leviskull;
    const auto defaults = readCommandAccess("{}");
    require(defaults && defaults->mayUse(true) && defaults->mayUsePersona(true) && !defaults->mayUse(false)
                && !defaults->mayUsePersona(false),
            "operator-only by default");
    const auto public_heads   = readCommandAccess(R"({"allow_members":true})");
    const auto public_persona = readCommandAccess(R"({"allow_members":true,"allow_member_persona":true})");
    require(public_heads && public_heads->mayUse(false) && !public_heads->mayUsePersona(false) && public_persona
                && public_persona->mayUsePersona(false),
            "Persona requires a second explicit opt-in");
    for (auto bad : {"[true]",
                     "{",
                     R"({"allow_members":"true"})",
                     R"({"allow_membrs":true})",
                     R"({"allow_member_persona":true})"}) {
        require(!readCommandAccess(bad), "malformed policy must not grant access");
    }
}

void testOrientation() {
    require(leviskull::headFacing(33.0F, 0, 0) == Facing{202.5F, 0, 0}, "floor orientation");
    require(leviskull::headFacing(-220.0F, 0, 0) == Facing{315.0F, 0, 0}, "negative floor yaw");
    require(leviskull::headFacing(0.0F, 0, -1) == Facing{180.0F, 0, -1}, "north wall");
    require(leviskull::headFacing(0.0F, 1, 0) == Facing{270.0F, 1, 0}, "east wall");
    const auto model = leviskull::modelPosition({2, 64, -3}, {180.0F, 0, -1});
    require(std::abs(model.x - 2.5F) < 0.0001F && std::abs(model.y - 64.24F) < 0.0001F
                && std::abs(model.z + 2.26F) < 0.0001F,
            "wall model position");
    const auto floor = leviskull::modelPosition({0, -59, 3}, {180.0F, 0, 0});
    require(std::abs(floor.y + 59.01F) < 0.0001F, "floor model must not include the eye offset");
    const auto persona_floor = leviskull::personaPosition({0, -59, 3}, {180.0F, 0, 0});
    const auto persona_wall  = leviskull::personaPosition({2, 64, -3}, {180.0F, 0, -1});
    require(persona_floor.y > -59 && persona_floor.x == floor.x && persona_floor.z == floor.z
                && persona_wall.x == model.x && persona_wall.z == model.z && persona_wall.y == model.y,
            "keep the placed actor above the floor, with placement aligned in the client animation");
}

void testTexture() {
    using namespace leviskull;
    for (const int width : {64, 128}) {
        const std::string pixels(width * width * 4, '\xff');
        const auto        texture = captureTexture(pixels, width, width, 4);
        require(texture && texture->skin.rgba == pixels && !texture->skin.slim
                    && texture->key
                           == std::string(skinPrefix(SkinKind::Classic)) + sha256(std::string(1, '\0') + pixels),
                "one full RGBA atlas and a versioned content key");
    }
    require(!captureTexture(std::string(8192, '\0'), 64, 32, 4) && !captureTexture({}, 32, 32, 4)
                && !captureTexture({}, 64, 64, 4),
            "reject legacy and malformed texture dimensions");
    const auto uuid = randomActorUuid();
    require((uuid[6] & 0xf0U) == 0x40U && (uuid[8] & 0xc0U) == 0x80U, "synthetic UUID variant");
}

void testPackets() {
    constexpr leviskull::ActorUuid uuid{1, 2, 3, 4, 5, 6, 7, 8, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
    const std::string              uuid_wire("\x08\x07\x06\x05\x04\x03\x02\x01\x88\x77\x66\x55\x44\x33\x22\x11", 16);
    const std::string              rgba(64 * 64 * 4, '\0');
    const auto                     key  = leviskull::classicSkinKey(rgba, false);
    const auto                     skin = wire::serializeClassicSkin(key, rgba, wire::kSkinEngineVersion);
    const auto [list, add]              = wire::spawnAnimatedAvatar(uuid, 300, {2.5F, 65.6F, -2.5F}, 180.0F, skin);
    const auto unlist                   = wire::despawnAvatar(uuid, 300)[1];
    require(add.id == wire::PacketId::AddPlayer && list.id == wire::PacketId::PlayerList
                && unlist.id == wire::PacketId::PlayerList,
            "spawn packet order");
    require(add.payload.starts_with(uuid_wire + std::string("\0\xac\x02\0", 4)), "add actor UUID/runtime ID");
    require(add.payload.substr(56, 14) == std::string(9, '\0') + std::string("\x05\x00\x07\x07\x40", 5),
            "air item and invisible metadata encoding");
    require(add.payload.ends_with(std::string("\0\0\0\xff\xff\xff\xff", 7)),
            "2225 optional passenger field between actor links and device ID");
    const std::string entry_prefix = std::string("\x01\x01\x00", 3) + uuid_wire + "\xd8\x04" + std::string(4, '\0')
                                     + std::string(4, '\xff') + static_cast<char>(key.size()) + key;
    require(list.payload.starts_with(entry_prefix) && list.payload.size() > entry_prefix.size()
                && list.payload[entry_prefix.size()] != '\0',
            "2225 PlayFab ID is in the PlayerList entry, not the SerializedSkin");
    require(list.payload.ends_with(std::string("\x04"
                                               "true\0\0\0\0\xc0\xc0\xc0\xff",
                                               13)),
            "skin trust and player-list color");
    require(unlist.payload == std::string("\x01\x00\x01", 3) + uuid_wire, "unlist entry");
    require(wire::reveal(300).payload == std::string("\xac\x02\x02\x00\x07\x07\x00\x5b\x07\x07\x00\0\0\0", 14),
            "reveal metadata");
    require(wire::remove(300).payload == "\xd8\x04", "signed unique ID removal");
    require(wire::supports("1.26.60.5") && wire::supports("26.60") && !wire::supports("26.51")
                && !wire::supports("26.600"),
            "client version gate");
}

void testStore() {
    using namespace leviskull;
    Store       store(":memory:");
    std::string pixels(64 * 64 * 4, '\0');
    pixels[0]         = 'r';
    pixels[2]         = 'b';
    const auto sample = *makeTexture(std::move(pixels), true);
    store.saveClassic(sample);
    store.saveClassic(sample);
    auto mismatched         = sample;
    mismatched.skin.rgba[0] = 'g';
    bool rejected           = false;
    try {
        store.saveClassic(mismatched);
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    const auto loaded = store.loadSkin(sample.key);
    require(rejected && store.hasSkin(sample.key) && loaded && std::get<ClassicSkin>(*loaded).rgba == sample.skin.rgba
                && std::get<ClassicSkin>(*loaded).slim && !store.hasSkin("missing"),
            "deduplicate a complete snapshot and reject mismatched content");
    rejected = false;
    try {
        (void)store.saveClassic(ClassicSkinView{"short", false});
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    require(rejected, "a borrowed view cannot bypass the classic payload size limit");

    constexpr std::string_view dimension = "world:Overworld";
    const Head                 head{sample.key, {180.0F, 0, 0}};
    store.setHead(dimension, {2, 2, -2}, head);
    store.setHead(dimension, {15, 2, -16}, head);
    store.setHead(dimension, {16, 2, -2}, head);
    store.setHead(dimension, {2, 2, -17}, head);
    store.setHead("world:Nether", {1, 2, -2}, head);

    auto entries = store.loadChunk(dimension, {0, -1});
    std::ranges::sort(entries, {}, &leviskull::ChunkHeads::value_type::first);
    require(entries == leviskull::ChunkHeads{{{2, 2, -2}, head}, {{15, 2, -16}, head}},
            "chunk bounds and dimension isolation");
    require(store.loadChunk(dimension, {1, -1}) == leviskull::ChunkHeads{{{16, 2, -2}, head}}, "x chunk boundary");
    store.eraseHead(dimension, {2, 2, -2});
    require(store.loadChunk(dimension, {0, -1}) == leviskull::ChunkHeads{{{15, 2, -16}, head}}
                && store.hasSkin(sample.key),
            "erase placement only");
}

struct TestDatabase {
    std::filesystem::path path;
    TestDatabase() {
        const auto uuid  = leviskull::randomActorUuid();
        const auto nonce = leviskull::sha256({reinterpret_cast<const char*>(uuid.data()), uuid.size()});
        path             = std::filesystem::temp_directory_path() / ("leviskull-" + nonce + ".sqlite3");
    }
    ~TestDatabase() {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
    }
};

std::string readBytes(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    require(input.good(), "open test fixture");
    return {std::istreambuf_iterator<char>(input), {}};
}

auto openFixture(const std::filesystem::path& path) {
    sqlite3*   raw    = nullptr;
    const auto utf8   = path.u8string();
    const auto result = sqlite3_open(reinterpret_cast<const char*>(utf8.c_str()), &raw);
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    require(result == SQLITE_OK, "open isolated SQLite fixture");
    return db;
}

void fixtureSql(const std::filesystem::path& path, const std::string& sql) {
    const auto db = openFixture(path);
    require(sqlite3_exec(db.get(), sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK,
            "seed isolated SQLite fixture");
}

void testHeadCommitFailure() {
    using namespace leviskull;
    const TestDatabase file;
    Store              store(file.path);
    const auto         texture = *makeTexture(std::string(16384, 'K'), false);
    store.saveClassic(texture);
    const Head                 head{texture.key, {0, 0, 0}};
    const std::array           edits{HeadEdit{{1, 64, 1}, &head}, HeadEdit{{2, 64, 1}, &head}};
    constexpr std::string_view dimension = "world:Overworld";
    {
        // A second reader permits BEGIN IMMEDIATE and the two small writes, but blocks COMMIT.
        const auto reader = openFixture(file.path);
        require(sqlite3_exec(reader.get(), "BEGIN; SELECT 1 FROM heads;", nullptr, nullptr, nullptr) == SQLITE_OK,
                "hold a read transaction against the isolated placement database");
        bool blocked = false;
        try {
            store.writeHeads(dimension, edits);
        } catch (const std::runtime_error& error) {
            blocked = std::string_view(error.what()).contains("commit write");
        }
        require(blocked && !store.hasHeads(dimension, {0, 0}), "a failed commit rolls back on the writer connection");
    }
    store.writeHeads(dimension, edits);
    require(store.loadChunk(dimension, {0, 0}).size() == edits.size(),
            "the writer can retry after releasing the reader");
}

void testStoreFormat() {
    using namespace leviskull;
    const TestDatabase old, future, current;
    fixtureSql(old.path,
               "CREATE TABLE skins(id TEXT PRIMARY KEY, rgba BLOB NOT NULL, classic_v1 BLOB);"
               "INSERT INTO skins VALUES('example', zeroblob(16384), NULL);");
    fixtureSql(future.path,
               "PRAGMA application_id=" + std::to_string(kStoreApplicationId)
                   + "; PRAGMA user_version=" + std::to_string(kStoreRevision + 1) + ";");
    for (const auto* file : {&old, &future}) {
        const auto bytes    = readBytes(file->path);
        bool       rejected = false;
        try {
            Store cannot_open(file->path);
        } catch (const std::runtime_error& e) {
            rejected = std::string_view(e.what()).find("unsupported") != std::string_view::npos;
        }
        require(rejected && readBytes(file->path) == bytes, "refuse old and unknown databases without writing");
    }

    const auto texture = *makeTexture(std::string(16384, 'K'), false);
    {
        Store             store(current.path);
        SkinCache         cache;
        const std::string old_hash(64, 'a');
        for (const auto& key :
             {old_hash, "classic-v1-slim-" + old_hash, "persona-enderskull:avatar:" + old_hash, "model-" + old_hash}) {
            require(!skinKind(key) && !store.hasSkin(key) && !store.loadSkin(key) && !cache.get(store, key),
                    "old item IDs are neither read nor cached");
        }
        require(cache.size() == 0, "old IDs do not consume cache entries");
        store.saveClassic(texture);
        store.setHead("world:Overworld", {-2, -10, 3}, Head{texture.key, {0, 0, 0}});
    }
    {
        Store      store(current.path);
        const auto asset = store.loadSkin(texture.key);
        const auto heads = store.loadChunk("world:Overworld", {-1, 0});
        require(asset && std::get<ClassicSkin>(*asset).rgba == texture.skin.rgba && heads.size() == 1
                    && heads.front().second.skin_key == texture.key,
                "reopen the current format without importing anything");
    }
    fixtureSql(current.path, "UPDATE skins SET payload=zeroblob(16385);");
    const Store corrupt(current.path);
    SkinCache   corruptCache;
    require(!corrupt.loadSkin(texture.key) && !corruptCache.animated(corrupt, texture.key),
            "direct and cached reads both reject a damaged current snapshot without a fallback");
}

void testSkinCache() {
    using namespace leviskull;
    Store      store(":memory:");
    SkinCache  cache(2);
    const auto first  = captureTexture(std::string(16384, '\x11'), 64, 64, 4);
    const auto second = captureTexture(std::string(16384, '\x22'), 64, 64, 4);
    const auto third  = captureTexture(std::string(16384, '\x33'), 64, 64, 4, true);
    require(first && second && third, "prepare three canonical fixture skins");
    require(!cache.animated(store, first->key) && cache.size() == 1 && cache.bytes() == 0, "cache miss");
    store.saveClassic(*first);
    cache.noticeSaved(first->key);
    store.saveClassic(*second);
    store.saveClassic(*third);
    const auto alias = cache.animated(store, first->key);
    require(alias && cache.animated(store, first->key) == alias && cache.bytes() == alias->size(),
            "wear, frame and stand reuse the same wire; the raw atlas is not retained too");
    std::array<HelmetWear, 64> wearers;
    std::uint64_t              revision = 0;
    for (auto& wearer : wearers) {
        wearer.update(first->key, revision, [&](std::string_view key) { return cache.animated(store, key); });
        require(wearer.visual() == alias, "64 helmets share a single packet buffer");
    }
    require(cache.bytes() == alias->size(), "wearers do not duplicate the stored skin");
    const auto evicted = cache.animated(store, second->key);
    require(evicted && cache.animated(store, first->key) == alias, "touch updates recency");
    const auto newest = cache.animated(store, third->key);
    require(newest && cache.size() == 2 && cache.bytes() == alias->size() + newest->size(),
            "least recently used wire is evicted within the byte budget");
    require(cache.animated(store, second->key) != evicted && !evicted->empty(),
            "an active wear alias remains valid after eviction");
    cache.clear();
    require(cache.size() == 0 && cache.bytes() == 0 && !alias->empty(), "clear does not invalidate active aliases");
    SkinCache limited(2, 256);
    require(limited.animated(store, first->key) && limited.size() == 0, "over-budget asset bypasses the cache");
}

void testOutboundWire() {
    using namespace leviskull::native;
    const auto main  = primaryOutbound(56, std::string_view("\0data", 5));
    const auto frame = outboundWire(main, 56);
    require(frame && frame->header_size == 1 && frame->recipient == 0 && frame->sender == 0
                && frame->body == std::string_view("\0data", 5),
            "decode the exact primary frame body");
    const auto original = std::string("\xb8\x68old", 5); // ID 56, recipient 1, sender 3.
    const auto split    = outboundWire(original, 56);
    require(split && split->recipient == 1 && split->sender == 3 && split->body == "old",
            "don't mistake sender for the actual recipient");
    const auto rejected = std::array{std::string_view{},
                                     std::string_view("\xb8", 1),
                                     std::string_view("\xb8\0", 2),
                                     std::string_view("\xb8\x80\x01", 3)};
    for (const auto bad : rejected) {
        require(!outboundWire(bad, 56), "reject incomplete and overlong headers");
    }
    const auto extended = primaryOutbound(174, "chunk");
    const auto chunk    = outboundWire(extended, 174);
    require(chunk && chunk->body == "chunk" && !outboundWire(extended, 56),
            "two-byte native packet header and type consistency");
}

void testChunks() {
    using leviskull::ChunkPos;
    constexpr BlockPos west{-1, 2, -2};
    constexpr BlockPos east{1, 2, -2};
    constexpr BlockPos farther{18, 2, -2};
    constexpr BlockPos out_of_range{25, 2, -2};
    require(leviskull::chunkPosition(west) == ChunkPos{-1, -1}
                && leviskull::chunkPosition({-17, 2, -16}) == ChunkPos{-2, -1},
            "negative chunk coordinates");

    leviskull::Store store(":memory:");
    const auto       texture = *leviskull::makeTexture(std::string(16384, '\0'), false);
    const Head       head{texture.key, {180.0F, 0, 0}};
    store.saveClassic(texture);
    const std::string dimension = "world:Overworld";
    for (const auto pos : {west, east, farther, out_of_range}) {
        store.setHead(dimension, pos, head);
    }
    leviskull::ChunkCache cache;
    for (const auto pos : {west, east, farther}) {
        cache.load(dimension, leviskull::chunkPosition(pos));
    }
    cache.load("world:Nether", leviskull::chunkPosition(east));

    std::size_t reads       = 0;
    bool        west_exists = true;
    auto        nearby      = [&](std::size_t limit, std::string_view dim) {
        return cache.nearby(
            dim,
            {0.0F, 2.0F, -2.0F},
            24,
            limit,
            [&](ChunkPos chunk) {
                ++reads;
                return store.loadChunk(dim, chunk);
            },
            [&](BlockPos pos, const Head&) { return pos != west || west_exists; });
    };
    const auto closest = nearby(1, dimension);
    require(hasPositions(closest, {west}) && *closest.find(west) == head && reads == 2,
            "resolve equal-distance blocks by position before reading the farther chunk");
    west_exists = false;
    require(hasPositions(nearby(16, dimension), {east, farther}) && reads == 3,
            "repeat refresh reuses rows, excludes stale or out-of-range blocks");
    require(nearby(16, "world:Nether").empty() && reads == 4, "cache dimension isolation");

    store.eraseHead(dimension, east);
    cache.invalidate(dimension, leviskull::chunkPosition(east));
    require(hasPositions(nearby(16, dimension), {farther}) && reads == 5, "write reloads only one chunk");
    cache.unload(dimension, leviskull::chunkPosition(farther));
    require(nearby(16, dimension).empty() && reads == 5, "unloaded chunk no longer renders");
    cache.load(dimension, leviskull::chunkPosition(farther));
    require(hasPositions(nearby(16, dimension), {farther}) && reads == 6, "reload recovers persisted rows");
}

void testSparseChunks() {
    using namespace leviskull;
    const std::string dimension = "world:Overworld";
    Store             store(":memory:");
    const auto        texture = *makeTexture(std::string(16384, '\0'), false);
    const Head        head{texture.key, {0.0F, 0, 0}};
    store.saveClassic(texture);
    store.setHead(dimension, {-17, 65, -1}, head);
    store.setHead(dimension, {2, 65, 1}, head);
    store.setHead(dimension, {3, 65, 1}, head);
    store.setHead("world:Nether", {2, 65, 1}, head);
    ChunkCache sparse, dense;
    const auto occupied = store.occupiedChunks();
    require(occupied.size() == 3, "index deduplicates rows and isolates dimensions");
    require(std::ranges::find(occupied, std::pair{dimension, ChunkPos{-2, -1}}) != occupied.end(),
            "SQLite shift rounds negative block positions to the same chunk as C++");
    for (const auto& [name, chunk] : occupied) {
        sparse.load(name, chunk);
    }
    for (int x = -2; x <= 1; ++x) {
        for (int z = -2; z <= 1; ++z) {
            dense.load(dimension, {x, z});
        }
    }
    const auto scan = [&](ChunkCache& cache, unsigned& reads, std::uint64_t frame) {
        return cache.nearby(
            dimension,
            {0, 65, 0},
            24,
            16,
            [&](ChunkPos chunk) {
                ++reads;
                return store.loadChunk(dimension, chunk);
            },
            [](BlockPos, const Head&) { return true; },
            frame);
    };
    unsigned   sparse_reads = 0, dense_reads = 0;
    const auto sparseResult = scan(sparse, sparse_reads, 1);
    const auto denseResult  = scan(dense, dense_reads, 1);
    const auto rowsEqual    = [](const HeadPlacement* a, const HeadPlacement* b) { return *a == *b; };
    require(std::ranges::equal(sparseResult.entries(), denseResult.entries(), rowsEqual) && sparse_reads == 2
                && dense_reads == 15,
            "same rows; even the dense index skips (-2,-2), whose nearest block is 17^2 + 17^2 > 24^2 away");
    require(scan(sparse, sparse_reads, 2).size() == 3 && sparse_reads == 2, "no warm cache requery");
    sparse.evictUnused(480);
    require(sparse.contains(dimension, {-2, -1}) && scan(sparse, sparse_reads, 481).size() == 3 && sparse_reads == 4,
            "expired row payloads reload without discarding index");
    store.eraseHead(dimension, {-17, 65, -1});
    require(!store.hasHeads(dimension, {-2, -1}) && store.hasHeads(dimension, {0, 0}),
            "last placement can remove just the empty chunk index key");
}

void testChunkEviction() {
    using namespace leviskull;
    const std::string  dimension = "world:Overworld";
    constexpr ChunkPos west{-1, 0}, center{0, 0}, east{1, 0};
    ChunkCache         cache;
    for (const auto chunk : {west, center, east}) {
        cache.load(dimension, chunk);
    }
    std::map<ChunkPos, int> reads;
    const auto              read = [&](ChunkPos chunk) {
        ++reads[chunk];
        ChunkHeads rows;
        for (int y = 0; y < 24; ++y) {
            rows.emplace_back(BlockPos{chunk.x * 16, y, 0}, Head{"skin", {0, 0, 0}});
        }
        return rows;
    };
    const auto visible = [](BlockPos, const Head&) { return true; };
    const auto scan    = [&](int x, std::uint64_t frame) {
        return cache.nearby(dimension, {static_cast<float>(x), 4, 0}, 0, 1, read, visible, frame);
    };
    require(scan(-16, 0).size() == 1 && scan(0, 0).size() == 1 && scan(16, 0).size() == 1, "load three payloads");
    const auto* borrowed = scan(16, 100).entries().front();
    for (int i = 0; i < 1024; ++i) {
        cache.load(dimension, {i * 2 + 16, -64});
    }
    require(scan(16, 110).entries().front() == borrowed, "index growth does not move borrowed rows");
    cache.invalidate(dimension, center);
    cache.unload(dimension, west);
    require(scan(-16, 220).empty() && scan(0, 220).size() == 1 && reads[center] == 2,
            "only invalidate the edited chunk");
    cache.evictUnused(240);
    require(scan(0, 241).size() == 1 && reads[center] == 2, "keep a recently observed payload after swapping entries");
    cache.evictUnused(480);
    require(scan(16, 481).size() == 1 && reads[east] == 2, "evict cold payload but retain the occupied index");

    int        checked = 0;
    const auto cap     = cache.nearby(
        dimension,
        {16, 0, 0},
        24,
        100,
        read,
        [&](BlockPos pos, const Head&) {
            ++checked;
            return pos.x == 16 && pos.y >= 4;
        },
        481);
    require(cap.size() == NearbyHeads::Capacity && cap.entries().front()->first == BlockPos{16, 4, 0}
                && cap.entries().back()->first == BlockPos{16, 19, 0} && checked >= 20,
            "stale candidates do not occupy slots; accepted candidates are nearest first and capped");
    require(cache.nearby(dimension, {std::numeric_limits<float>::infinity(), 0, 0}, 24, 16, read, visible).empty(),
            "non-finite locations cannot be converted to chunk coordinates");
    cache.clear();
    require(!cache.contains(dimension, center) && scan(16, 482).empty(), "clear removes both indexes");
    cache.load(dimension, east);
    require(scan(16, 483).size() == 1 && reads[east] == 3, "cache can be reinitialized after clear");
}

constexpr std::string_view kFixtureHash = "0123456789abcdef0123456789abcdef";

void testJava() {
    using leviskull::JavaSource;
    using leviskull::makeJavaKey;
    const auto account = makeJavaKey(JavaSource::Player, "Test_Name123");
    require(account && account->value == "test_name123", "case-insensitive Java account key");
    for (auto invalid : {"", "x/y", "with spaces", "abc?x", "éa", "a_123456789012345"}) {
        require(!makeJavaKey(JavaSource::Player, invalid), "invalid Java player input");
    }

    const auto hash     = makeJavaKey(JavaSource::Texture, kFixtureHash);
    const auto official = "http://textures.minecraft.net/texture/" + std::string(kFixtureHash);
    require(hash && makeJavaKey(JavaSource::Texture, official) == hash
                && makeJavaKey(JavaSource::Texture, "0123456789ABCDEF0123456789ABCDEF") == hash,
            "CDN URL and hex normalize to the same key");
    for (auto invalid : {"https://example.invalid/texture/",
                         "https://textures.minecraft.net.example.invalid/texture/",
                         "https://textures.minecraft.net@127.0.0.1/texture/",
                         "http://textures.minecraft.net:80/texture/",
                         "https://textures.minecraft.net/texture/../"}) {
        require(!makeJavaKey(JavaSource::Texture, std::string(invalid) + std::string(kFixtureHash)),
                "texture URL must use the exact CDN path");
    }
    require(!makeJavaKey(JavaSource::Texture, official + "?x=1"), "URL suffix not allowed");
    require(!makeJavaKey(JavaSource::Texture, official + "#fragment"), "URL fragment not allowed");

    const auto profile = [](std::string_view encoded) {
        return R"json({"properties":[{"name":"signature","value":"irrelevant"},{"name":"textures","value":")json"
               + std::string(encoded) + "\"}]}";
    };
    const auto profile_skin = leviskull::javaProfileTexture(
        profile("eyJ0ZXh0dXJlcyI6eyJTS0lOIjp7InVybCI6Imh0dHA6Ly90ZXh0dXJlcy5taW5lY3JhZnQubmV0L3RleHR1"
                "cmUvMDEyMzQ1Njc4OUFCQ0RFRjAxMjM0NTY3ODlBQkNERUYifX19"));
    require(profile_skin && profile_skin->hash == kFixtureHash && !profile_skin->slim,
            "lookup textures by property name and decode Base64");
    constexpr std::string_view slim_value =
        "eyJ0ZXh0dXJlcyI6eyJTS0lOIjp7InVybCI6Imh0dHA6Ly90ZXh0dXJlcy5taW5lY3JhZnQubmV0L3RleHR1"
        "cmUvMDEyMzQ1Njc4OUFCQ0RFRjAxMjM0NTY3ODlBQkNERUYiLCJtZXRhZGF0YSI6eyJtb2RlbCI6InNsaW0ifX19fQ==";
    const auto slim_profile = leviskull::javaProfileTexture(profile(slim_value));
    require(slim_profile && slim_profile->hash == kFixtureHash && slim_profile->slim,
            "official Java profile can select the stock slim model");
    std::string invalid_padding(slim_value);
    invalid_padding[invalid_padding.size() - 3] = 'R';
    require(!leviskull::javaProfileTexture(profile(invalid_padding))
                && !leviskull::javaProfileTexture(profile(std::string(slim_value) + "AAAA")),
            "reject nonzero padding bits and data after the last quartet");
    require(!leviskull::javaProfileTexture(
                profile("eyJ0ZXh0dXJlcyI6eyJTS0lOIjp7InVybCI6Imh0dHBzOi8vZXhhbXBsZS5pbnZhbGlkL3RleHR1cmUvMDEy"
                        "MzQ1Njc4OUFCQ0RFRjAxMjM0NTY3ODlBQkNERUYifX19"))
                && !leviskull::javaProfileTexture(profile("eyJ0ZXh0dXJlcyI6e319"))
                && !leviskull::javaProfileTexture(profile("bad!"))
                && !leviskull::javaProfileTexture(R"json({"properties":{}})json")
                && !leviskull::javaProfileTexture("{-"),
            "reject missing, malformed or off-CDN skin property");

    const auto fixtures = std::filesystem::path(LEVISKULL_FIXTURES);
    const auto png      = readBytes(fixtures / "java-modern.png");
    const auto skin     = leviskull::decodeJavaSkin(png, true);
    require(skin && skin->skin.rgba.size() == 64 * 64 * 4 && skin->skin.slim
                && skin->skin.rgba.substr(0, 4) == "\x12\x34\x56\xff"
                && skin->skin.rgba.substr(32 * 4, 4) == "\x51\x79\x82\x80",
            "use the full modern Java atlas and preserve head and hat RGBA");
    require(!leviskull::decodeJavaSkin(std::string_view(png).substr(0, 33))
                && !leviskull::decodeJavaSkin(readBytes(fixtures / "java-legacy.png")),
            "reject truncated and old 64x32 Java PNGs");
}

void testRemoteIo() {
    using namespace leviskull;
    // 1-bit indexed PNG with gAMA=1.0 and per-entry alpha 0 and 128.
    constexpr std::string_view indexed("\x89PNG\r\n\x1a\n\0\0\0\rIHDR\0\0\0\x02\0\0\0\x01"
                                       "\x01\x03\0\0\0\xce\xec\xed\xc9\0\0\0\x04gAMA"
                                       "\0\x01\x86\xa0\x31\xe8\x96\x5f\0\0\0\x06PLTE"
                                       "\x51\x79\x82\x40\x10\x80\x06\xc7\x82\x22\0\0\0\x02tRNS"
                                       "\0\x80\x9b\x2b\x4e\x18\0\0\0\x0aIDAT"
                                       "\x78\x9c\x63\x70\0\0\0\x42\0\x41\x29\x37\xf4\xef"
                                       "\0\0\0\0IEND\xae\x42\x60\x82",
                                       115);
    const auto                 image = decodePng(indexed, 2);
    require(image && image->width == 2 && image->height == 1
                && image->rgba == std::string_view("\x51\x79\x82\0\x40\x10\x80\x80", 8),
            "preserve stored palette samples without applying gamma or premultiplying alpha");
    require(!decodePng(indexed, 1) && !decodePng(indexed, 2, true) && !decodePng(indexed.substr(0, 80), 2),
            "reject oversized dimensions, wrong shape and truncated PNG data");

    constexpr std::string_view rgba16("\x89PNG\r\n\x1a\n\0\0\0\rIHDR\0\0\0\x01\0\0\0\x01"
                                      "\x10\x06\0\0\0\x4f\x85\x18\xca\0\0\0\x11IDAT"
                                      "\x78\x9c\x63\x60\xf8\xff\x9f\x41\xc8\xa4\xa1\x01\0"
                                      "\x0f\x60\x03\x45\x46\xd2\x13\x4b\0\0\0\0IEND\xae\x42\x60\x82",
                                      74);
    const auto                 deep = decodePng(rgba16, 1);
    require(deep && deep->rgba == std::string_view("\0\xff\x12\x80", 4),
            "16-bit RGBA reduces to the same four texture bytes");

    std::stop_source cancelled;
    cancelled.request_stop();
    const Https stopped(cancelled.get_token());
    const Https expired({}, std::chrono::seconds(0));
    require(stopped.get("example.invalid", "/", 1).status == 0 && expired.get("example.invalid", "/", 1).status == 0,
            "cancellation and an expired budget return without a request");
}

void testBedrockLookup() {
    using namespace leviskull;
    const auto key = bedrockGamertag("玩家 Name#42");
    require(key == "玩家 name#42" && encodeGamertag(*key) == "%E7%8E%A9%E5%AE%B6%20name%2342",
            "keep the complete tag and escape UTF-8 as one URL segment");
    for (auto invalid : {"",
                         " ",
                         " Xbox",
                         "Xbox ",
                         "/path",
                         "x%20y",
                         "a\nb",
                         "x#",
                         "#42",
                         "abc#wrong",
                         "a#42#1",
                         "x\xC0\xAF",
                         "x\xed\xa0\x80",
                         "x\xf4\x90\x80\x80",
                         "§4red"}) {
        require(!bedrockGamertag(invalid), "reject invalid gamertag");
    }
    const std::string astral("𐐀");
    std::string       boundary;
    for (int i = 0; i < 24; ++i) {
        boundary += astral;
    }
    require(bedrockGamertag(boundary) == boundary && !bedrockGamertag(boundary + 'a'),
            "count UTF-8 scalars rather than bytes or UTF-16 units");
    constexpr std::string_view exact = "9007199254740993";
    require(std::get<std::string>(readXuid(200, R"({"xuid":9007199254740993})")) == exact,
            "do not round XUIDs through floating point");
    require(std::get<std::string>(readXuid(200, R"({"xuid":"18446744073709551615"})")) == "18446744073709551615",
            "accept a decimal string without overflowing");
    require(std::get<BedrockError>(readXuid(200, "{}")) == BedrockError::UnknownGamertag
                && std::get<BedrockError>(readXuid(404, "")) == BedrockError::UnknownGamertag
                && std::get<BedrockError>(readXuid(400, "")) == BedrockError::InvalidGamertag
                && std::get<BedrockError>(readXuid(503, "")) == BedrockError::ResolverUnavailable,
            "distinguish unknown tags, invalid tags and transient errors");
    for (const auto invalid : {R"({"xuid":0})",
                               R"({"xuid":-1})",
                               R"({"xuid":1.2})",
                               R"({"xuid":"1/ModelBinary"})",
                               R"({"xuid":"18446744073709551616"})",
                               "[]"}) {
        require(std::get<BedrockError>(readXuid(200, invalid)) == BedrockError::ResolverUnavailable,
                "invalid IDs do not become model requests");
    }
}

using Json = nlohmann::json;

std::string fixtureGlb(const std::function<void(Json&)>& change = {}) {
    // Generated 2x2 RGBA PNG: red, green, blue, transparent yellow.
    constexpr std::string_view png("\x89\x50\x4e\x47\x0d\x0a\x1a\x0a\x00\x00\x00\x0d\x49\x48\x44\x52"
                                   "\x00\x00\x00\x02\x00\x00\x00\x02\x08\x06\x00\x00\x00\x72\xb6\x0d"
                                   "\x24\x00\x00\x00\x17\x49\x44\x41\x54\x78\x9c\x63\xf8\xcf\xc0\xf0"
                                   "\x1f\x0c\x19\x18\xfe\xff\xff\xff\x9f\x81\x01\x00\x46\xcb\x07\xf9"
                                   "\x01\x7a\xa8\xf9\x00\x00\x00\x00\x49\x45\x4e\x44\xae\x42\x60\x82",
                                   80);
    const auto                 put32 = [](std::string& s, std::uint32_t value) {
        for (unsigned shift = 0; shift < 32; shift += 8) {
            s.push_back(std::bit_cast<char>(static_cast<std::uint8_t>(value >> shift)));
        }
    };
    std::string bin;
    for (float v :
         {-4.F, 0.F, 4.F, 4.F, 0.F, 4.F, 4.F, 8.F, 4.F, -4.F, 8.F, 4.F, 0.F, 1.F, 1.F, 1.F, 1.F, 0.F, 0.F, 0.F}) {
        put32(bin, std::bit_cast<std::uint32_t>(v));
    }
    bin.append("\0\x01\x02\0\x02\x03\0\0", 8); // u8 indices, padded to the next bufferView.
    bin.append(png);

    auto doc = Json::parse(R"({
        "asset":{"version":"2.0"},
        "scene":0,
        "scenes":[{"nodes":[0]}],
        "nodes":[
            {"name":"body","translation":[0,24,0],"mesh":404,"children":[1,3]},
            {"name":"head","mesh":0,"children":[2]},
            {"name":"cape","mesh":404},
            {"name":"hat","translation":[1,1,0.75],"mesh":1}
        ],
        "meshes":[
            {"primitives":[{"attributes":{"POSITION":0,"TEXCOORD_0":1},"indices":2,"material":0}]},
            {"primitives":[{"attributes":{"POSITION":0,"TEXCOORD_0":1},"indices":2,"material":1}]}
        ],
        "accessors":[
            {"bufferView":0,"componentType":5126,"type":"VEC3","count":4},
            {"bufferView":1,"componentType":5126,"type":"VEC2","count":4},
            {"bufferView":2,"componentType":5121,"type":"SCALAR","count":6}
        ],
        "buffers":[{"byteLength":168}],
        "bufferViews":[
            {"buffer":0,"byteOffset":0,"byteLength":48},
            {"buffer":0,"byteOffset":48,"byteLength":32},
            {"buffer":0,"byteOffset":80,"byteLength":6},
            {"buffer":0,"byteOffset":88,"byteLength":80}
        ],
        "images":[{"bufferView":3,"mimeType":"image/png"}],
        "textures":[{"source":0}],
        "materials":[
            {"alphaMode":"MASK","doubleSided":true,"pbrMetallicRoughness":{"baseColorTexture":{"index":0}}},
            {"alphaMode":"MASK","pbrMetallicRoughness":{"baseColorTexture":{"index":0},"baseColorFactor":[0.25,1,1,1]}}
        ]
    })");
    if (change) {
        change(doc);
    }
    auto json = doc.dump();
    json.append((4 - json.size() % 4) % 4, ' ');
    std::string glb("glTF");
    put32(glb, 2);
    put32(glb, static_cast<std::uint32_t>(28 + json.size() + bin.size()));
    put32(glb, static_cast<std::uint32_t>(json.size()));
    glb.append("JSON").append(json);
    put32(glb, static_cast<std::uint32_t>(bin.size()));
    glb.append("BIN\0", 4).append(bin);
    return glb;
}

const Json& placedCubes(const Json& geometry) {
    return geometry.at("minecraft:geometry").at(0).at("bones").at(0).at("cubes");
}

void testBedrockModel() {
    using namespace leviskull;
    auto       glb   = fixtureGlb();
    const auto model = decodeBedrockGlb(glb);
    require(model && model->rgba.size() == kModelRgbaSize, "convert embedded PNG and indexed quads");
    const auto  geometry = Json::parse(model->geometry);
    const auto& cubes    = placedCubes(geometry);
    require(cubes.size() == 2 && cubes[0]["origin"] == Json::array({-4, 0, -4})
                && cubes[1]["origin"] == Json::array({-3, 1, -4.75}),
            "head and displaced accessory stay 3D; body and cape are excluded");
    require(cubes[0]["uv"]["north"]["uv"] == Json::array({1, 1})
                && cubes[0]["uv"]["north"]["uv_size"] == Json::array({2, 2})
                && cubes[0]["uv"]["south"]["uv_size"] == Json::array({-2, 2})
                && cubes[1]["uv"]["north"]["uv"] == Json::array({5, 1}) && !cubes[1]["uv"].contains("south"),
            "keep front orientation, double sidedness, and independent material UVs");
    const auto pixel = [&](int x, int y) {
        return std::string_view(model->rgba).substr(static_cast<std::size_t>(4 * (y * kModelAtlasSize + x)), 4);
    };
    require(pixel(1, 1) == std::string_view("\xff\0\0\xff", 4) && pixel(2, 1) == std::string_view("\0\xff\0\xff", 4)
                && pixel(1, 2) == std::string_view("\0\0\xff\xff", 4)
                && pixel(2, 2) == std::string_view("\xff\xff\0\0", 4)
                && pixel(5, 1) == std::string_view("\x89\0\0\xff", 4),
            "bake original texels, transparent mask, and linear material tint");
    require(!decodeBedrockGlb(std::string_view(glb).substr(0, glb.size() - 1)), "reject truncated GLB");
    glb[glb.size() - 88] = '\x7f';
    require(!decodeBedrockGlb(glb), "reject out-of-range index");
    require(!decodeBedrockGlb(fixtureGlb([](Json& j) { j["images"][0]["uri"] = "https://example.invalid/"; }))
                && !decodeBedrockGlb(fixtureGlb([](Json& j) { j["accessors"][0]["count"] = 1000; }))
                && !decodeBedrockGlb(fixtureGlb([](Json& j) { j["nodes"][1]["children"] = Json::array({0}); }))
                && !decodeBedrockGlb(
                    fixtureGlb([](Json& j) { j["nodes"][3]["rotation"] = Json::array({0.5, 0.5, 0.5, 0.5}); })),
            "reject external images, oversized accessors, cyclic nodes and unsupported rotations");
}

void testBedrockGlbFile(const char* path) {
    std::ifstream file(path, std::ios::binary);
    require(file.good(), "open local GLB sample");
    std::string glb(leviskull::kMaxBedrockGlb + 1, '\0');
    file.read(glb.data(), static_cast<std::streamsize>(glb.size()));
    glb.resize(static_cast<std::size_t>(file.gcount()));
    const auto model = leviskull::decodeBedrockGlb(glb);
    require(model.has_value(), "GLB sample not supported");
    std::cout << "GLB head: " << placedCubes(Json::parse(model->geometry)).size() << " surfaces, 128x128 RGBA atlas\n";
}

using namespace std::chrono_literals;

template <typename Ready> void waitFor(Ready ready) {
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    while (!ready()) {
        require(std::chrono::steady_clock::now() < deadline, "timed out waiting for Java worker fixture");
        std::this_thread::sleep_for(2ms);
    }
}

void testJavaQueue() {
    using namespace leviskull;
    std::atomic<bool> release = false;
    std::atomic<int>  loads   = 0;
    const auto        first   = *makeJavaKey(JavaSource::Player, "Notch");
    JavaWorker        worker([&](const JavaKey& key, std::stop_token stop) -> JavaResult {
        ++loads;
        while (!release && !stop.stop_requested()) {
            std::this_thread::sleep_for(2ms);
        }
        return key == first ? JavaResult{JavaSkin{"Notch", {"skin", "rgba"}}} : JavaError::NoSkin;
    });
    require(worker.submit(first), "submit Java request");
    for (int index = 0; index < 7; ++index) {
        require(worker.submit(*makeJavaKey(JavaSource::Player, "fixture" + std::to_string(index))),
                "submit queued request");
    }
    require(worker.submit(*makeJavaKey(JavaSource::Player, "NOTCH")), "dedup before capacity check");
    require(!worker.submit(*makeJavaKey(JavaSource::Player, "overflow")), "bounded pending queue");
    release = true;
    std::vector<JavaCompletion> results;
    waitFor([&] {
        for (auto& entry : worker.takeCompleted()) {
            results.push_back(std::move(entry));
        }
        return results.size() == 8;
    });
    require(loads == 8 && std::get<JavaSkin>(*results.front().result).player_name == "Notch",
            "identical queued requests resolved once");
    const auto shared = results.front().result;
    require(worker.submit(first), "repeat Java request");
    results.clear();
    waitFor([&] {
        results = worker.takeCompleted();
        return !results.empty();
    });
    require(results.front().result == shared && loads == 8, "repeat shares the cache result without copying the asset");

    std::atomic<bool> started = false;
    std::atomic<bool> stopped = false;
    {
        JavaWorker shutting_down([&](const JavaKey&, std::stop_token stop) -> JavaResult {
            started = true;
            while (!stop.stop_requested()) {
                std::this_thread::sleep_for(2ms);
            }
            stopped = true;
            return JavaError::Unavailable;
        });
        require(shutting_down.submit(first), "submit request before shutdown");
        waitFor([&] { return started.load(); });
    }
    require(stopped, "shutdown stops and joins worker");
}

void testLookupDisconnect() {
    using namespace leviskull;
    std::optional<JavaWorker> worker;
    require(LookupBatch(worker).empty(), "an unused provider stays idle");
    worker.emplace([](const JavaKey&, std::stop_token) -> JavaResult { return JavaError::NoSkin; });
    const auto first = *makeJavaKey(JavaSource::Player, "First");
    require(worker->submit(first), "submit request before disconnect");
    // Nobody is online when this completion arrives. Discard it without visiting recipients.
    waitFor([&] { return !LookupBatch(worker).empty(); });
    for (int i = 0; i < 8; ++i) {
        require(worker->submit(*makeJavaKey(JavaSource::Player, "next" + std::to_string(i))),
                "an abandoned completion cannot retain one of the eight slots");
    }
    require(!worker->submit(first), "an old key cannot join the abandoned completion");
}

constexpr leviskull::ActorUuid kAvatarSource{
    0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18};
constexpr std::string_view kAvatarSourceWire("\x08\x07\x06\x05\x04\x03\x02\x01"
                                             "\x18\x17\x16\x15\x14\x13\x12\x11",
                                             16);
constexpr std::string_view kPreviewIdentity("\0\0\x05"
                                            "false\0",
                                            9);

std::string wireField(std::string_view value) {
    require(value.size() < 128, "fixture field must fit a one-byte length");
    return static_cast<char>(value.size()) + std::string(value);
}

std::string fixtureAppearance() {
    const std::string image("\x01\0\0\0\x01\0\0\0\x04\x01\x02\x03\xff", 13);
    std::string       visual =
        wireField("persona-asset") + wireField(R"({"geometry":{"default":"geometry.fixture"}})") + image;
    visual += '\x01'; // One image animation
    visual += image;
    visual.append("\x01\0\0\x80\x3f\x01", 6); // Type, one frame, expression
    visual += std::string(9, '\0');           // Empty cape image
    visual += wireField(R"({"geometry.fixture":{}})") + wireField("1.26.60") + wireField(R"({"face_animation":true})")
              + wireField("cape-asset") + wireField("full-asset");
    visual.append("\x01\x11\x22\x33\xff\x01", 6); // Arm width, skin color, one Persona piece
    visual += wireField("hair-asset");
    visual.append("\x0e\0\0\0", 4);   // Hair piece type
    visual.append(kAvatarSourceWire); // Cosmetic pack ID
    visual += '\x01';                 // Default piece
    visual += wireField("hair-product");
    visual += '\x01'; // One tint entry
    visual += wireField("hair");
    visual.append("\x61\x62\x63\xff\x11\x22\x33\xff\x21\x22\x23\xff\x41\x42\x43\xff", 16);
    visual.append("\x01\x01\0", 3); // Premium, Persona, Cape on Classic
    return visual;
}

std::string fixturePlayerSkin() {
    return std::string(kAvatarSourceWire) + fixtureAppearance() + "\x01\x01" + wireField("true")
           + wireField("source-profile-hash") + wireField("new") + wireField("old");
}

std::string fixturePlayerList() {
    // A Remove with a different UUID precedes the genuine source's Add.
    std::string list("\x02\0\x01", 3);
    list.append(16, '\x55');
    list.append("\x01\0", 2);
    list.append(kAvatarSourceWire);
    list += '\x0e'; // Signed actor ID 7
    list += wireField("source-name") + wireField("source-xuid") + wireField("source-playfab")
            + wireField("source-platform");
    list.append("\x08\0\0\0", 4);
    list += fixtureAppearance() + "\x01\x01" + wireField("true") + wireField("source-profile-hash");
    list.append(7, '\0');
    return list;
}

std::string fixtureVisual(const leviskull::AppearanceView& view) {
    return wireField(view.skin_id) + std::string(view.before_full_id) + wireField(view.full_id)
           + std::string(view.after_full_id);
}

void testAvatarWire() {
    using leviskull::readAppearances;
    const std::array fixtures{
        wire::Packet{wire::PacketId::PlayerList, fixturePlayerList()},
        wire::Packet{wire::PacketId::PlayerSkin, fixturePlayerSkin()},
    };
    for (const auto& [id, payload] : fixtures) {
        const auto entries = readAppearances(id, payload);
        require(entries && entries->size() == 1, "avatar packet framing and list variants");
        const auto& source = entries->front();
        require(source.source == kAvatarSource && source.persona && fixtureVisual(source) == fixtureAppearance(),
                "capture canonical UUID and all original appearance fields byte-for-byte");

        const auto snapshot = leviskull::previewAppearance(source);
        require(snapshot.persona && snapshot.skin_id == "persona-asset" && snapshot.full_id == "full-asset"
                    && snapshot.after_full_id.find("source-profile-hash") == std::string::npos,
                "capture render fields and keep the original IDs separately");

        const auto new_uuid    = leviskull::randomActorUuid();
        const auto [list, add] = wire::spawnAvatar(new_uuid, 777, {4.0F, 65, 6.0F}, 180.0F, snapshot);
        require(list.id == wire::PacketId::PlayerList && add.id == wire::PacketId::AddPlayer,
                "preview preloads a list entry before spawning the hidden actor");
        require(list.payload.find("source-xuid") == std::string::npos
                    && list.payload.find("source-playfab") == std::string::npos
                    && list.payload.find("geometry.leviskull.head") == std::string::npos
                    && list.payload.find("source-profile-hash") == std::string::npos,
                "do not copy the real player identity or substitute skull geometry");
        const auto preview = readAppearances(list.id, list.payload);
        require(preview && preview->size() == 1 && preview->front().source == new_uuid
                    && list.payload.find(kPreviewIdentity) != std::string::npos,
                "new visual actor with its own UUID and unverified preview policy");
        const auto& visible = preview->front();
        require(leviskull::skinKind(visible.skin_id) == leviskull::SkinKind::Persona
                    && visible.skin_id != source.skin_id && visible.full_id == visible.skin_id
                    && visible.persona == source.persona && visible.before_full_id == source.before_full_id
                    && visible.after_full_id == source.after_full_id,
                "only the paired cache IDs change; geometry, RGBA, animations and Persona tints are intact");
        const auto control_packets =
            wire::spawnAvatar(new_uuid, 777, {4.0F, 65, 6.0F}, 180.0F, snapshot, leviskull::AvatarSkinIds::Original);
        const auto control = readAppearances(control_packets[0].id, control_packets[0].payload);
        require(control && control->size() == 1 && fixtureVisual(control->front()) == fixtureAppearance()
                    && control_packets[0].payload.find(kPreviewIdentity) != std::string::npos,
                "original-ID control uses the same appearance without promoting trust");

        auto renamed_source    = snapshot;
        renamed_source.skin_id = "another-source-id";
        renamed_source.full_id = "another-source-full-id";
        const auto keyFor      = [&](const leviskull::AvatarAppearance& appearance) {
            const auto packets = wire::spawnAvatar(kAvatarSource, 12345, {0, 64, 0}, 0, appearance);
            const auto entries = readAppearances(packets[0].id, packets[0].payload);
            require(entries && entries->size() == 1, "renamed source decodes");
            return std::string(entries->front().skin_id);
        };
        require(keyFor(renamed_source) == visible.skin_id, "same appearance shares an ID across actors");
        const auto tint = renamed_source.after_full_id.find(std::string_view("\x61\x62\x63\xff", 4));
        require(tint != std::string::npos, "fixture tint present");
        renamed_source.after_full_id[tint] = '\x30';
        require(keyFor(renamed_source) != visible.skin_id, "Persona tint changes the paired IDs");
        const auto [remove, unlist] = wire::despawnAvatar(new_uuid, 777);
        const auto empty            = readAppearances(unlist.id, unlist.payload);
        require(remove.id == wire::PacketId::RemoveActor && empty && empty->empty()
                    && unlist.payload.starts_with(std::string("\x01\0\x01", 3)),
                "remove the actor before unlisting its skin");

        for (std::size_t i = 0; i < payload.size(); ++i) {
            require(!readAppearances(id, std::string_view(payload).substr(0, i)),
                    "reject truncated packets without a partial capture");
        }
        require(!readAppearances(id, payload + '\0'), "reject trailing bytes");
    }
    const std::string pixels(64 * 64 * 4, '\0');
    const auto        skin =
        wire::serializeClassicSkin(leviskull::classicSkinKey(pixels, false), pixels, wire::kSkinEngineVersion);
    const auto packets = wire::spawnAnimatedAvatar(kAvatarSource, 300, {0, 64, 0}, 0, skin);
    const auto classic = readAppearances(packets[0].id, packets[0].payload);
    require(classic && classic->size() == 1 && !classic->front().persona, "classic skin and multi-byte blob size");
    require(!readAppearances(wire::PacketId::PlayerList, std::string("\x01\x01\x01", 3)),
            "reject action/variant disagreement");
    require(!readAppearances(wire::PacketId::PlayerList, std::string("\xff\xff\xff\xff\x10", 5)),
            "reject overflowing packet count");
    require(!readAppearances(wire::PacketId::AddPlayer, fixtures.front().payload), "do not consume unrelated packets");
}

void testNativeAppearance() {
    using namespace leviskull;
    auto       packet  = fixturePlayerSkin();
    const auto current = readPlayerAppearance(packet);
    require(current && current->source == kAvatarSource && current->persona, "read the direct native snapshot");
    auto owned = previewAppearance(*current);
    for (std::size_t n = 0; n < packet.size(); ++n) {
        require(!readPlayerAppearance(std::string_view(packet).substr(0, n)), "no partial native appearance");
    }
    packet.clear();
    packet.shrink_to_fit();
    const auto key    = avatarSkinId(owned.before_full_id, owned.after_full_id, owned.persona);
    const auto replay = wire::serializePersonaSkin(owned, key);
    require(validStoredPersona(key, replay) && replay.find("source-profile-hash") == std::string::npos,
            "owned snapshot survives release of the original packet and strips account trust data");
}

std::string markVariantBytes(std::int32_t mark) {
    std::string marker("\x2b\x02\x02", 3); // MarkVariant (43), Int variant, Int type.
    auto        encoded = static_cast<std::uint32_t>(mark) * 2;
    while (encoded >= 128) {
        marker += static_cast<char>((encoded & 0x7fU) | 0x80U);
        encoded >>= 7;
    }
    marker += static_cast<char>(encoded);
    return marker;
}

void testHeadMask() {
    const auto stack = [](bool required, std::string_view id, std::string_view version, std::string_view subpack = {}) {
        std::string payload{static_cast<char>(required), '\x02'};
        payload += wireField("11111111-1111-1111-1111-111111111111") + wireField("1.0.0") + wireField("");
        payload += wireField(id) + wireField(version) + wireField(subpack);
        payload += wireField("1.26.60");
        payload.append("\x01\0\0\0", 4);
        payload += wireField("test_experiment");
        payload.append("\x01\x01\0", 3);
        return payload;
    };
    const auto expected = stack(true, wire::kHeadMaskPackId, wire::kHeadMaskPackVersion);
    require(wire::requiresHeadMaskPack(expected), "recognize the exact mandatory mask in the stack");
    require(!wire::requiresHeadMaskPack(stack(false, wire::kHeadMaskPackId, wire::kHeadMaskPackVersion)),
            "the pack must be mandatory");
    require(!wire::requiresHeadMaskPack(stack(true, "not-the-mask", wire::kHeadMaskPackVersion)), "different pack");
    require(!wire::requiresHeadMaskPack(stack(true, wire::kHeadMaskPackId, "0.7.0")), "different version");
    require(!wire::requiresHeadMaskPack(stack(true, wire::kHeadMaskPackId, wire::kHeadMaskPackVersion, "x")),
            "unexpected subpack");
    for (std::size_t size = 0; size < expected.size(); ++size) {
        require(!wire::requiresHeadMaskPack(std::string_view(expected).substr(0, size)), "truncated stack");
    }
    require(!wire::requiresHeadMaskPack(expected + 'x'), "unexpected trailing stack data");

    const auto source_skin = fixturePlayerSkin();
    const auto views       = leviskull::readAppearances(wire::PacketId::PlayerSkin, source_skin);
    require(views && views->size() == 1, "parse Persona fixture");
    const auto appearance = leviskull::previewAppearance(views->front());
    for (const auto ids : {leviskull::AvatarSkinIds::Preview, leviskull::AvatarSkinIds::Original}) {
        const auto full = wire::spawnAvatar(kAvatarSource, 777, {4.0F, 65, 6.0F}, 180, appearance, ids);
        const auto mask =
            wire::spawnAvatar(kAvatarSource, 777, {4.0F, 65, 6.0F}, 180, appearance, ids, leviskull::AvatarForm::Head);
        require(full[0].payload == mask[0].payload, "both modes must preserve the entire skin payload");
        const auto            marker      = markVariantBytes(wire::kHeadMaskMark);
        auto                  normalized  = mask[1].payload;
        constexpr std::size_t kMetadata   = 65;
        constexpr std::size_t kAfterScale = 81;
        require(full[1].payload.at(kMetadata) == '\x05' && normalized.at(kMetadata) == '\x06'
                    && normalized.compare(kAfterScale, marker.size(), marker) == 0,
                "only the head actor gets the metadata marker");
        normalized.erase(kAfterScale, marker.size());
        normalized[kMetadata] = '\x05';
        require(normalized == full[1].payload, "hide body without changing position, flags, or scale");
    }
}

void testPlacedPersona() {
    using namespace leviskull;
    const TestDatabase file;
    const auto         uuid          = randomActorUuid();
    const auto         source_packet = fixturePlayerSkin();
    const auto         source        = readAppearances(wire::PacketId::PlayerSkin, source_packet);
    require(source && source->size() == 1, "read Persona fixture");
    auto               snapshot = previewAppearance(source->front());
    constexpr BlockPos floor{2, 64, 3};
    constexpr BlockPos wall{3, 65, 3};
    constexpr BlockPos flat{6, 64, 3};
    constexpr Facing   floor_facing{22.5F, 0, 0};
    constexpr Facing   wall_facing{270.0F, 1, 0};
    const std::string  dim = "lab:Overworld";
    constexpr BlockPos model_pos{4, 65, 3};
    const auto         model = decodeBedrockGlb(fixtureGlb());
    require(model.has_value(), "generate Bedrock store fixture");
    std::string model_key;
    std::string key;
    {
        Store      store(file.path);
        const auto classic = *makeTexture(std::string(16384, '\x7f'), false);
        store.saveClassic(classic);
        store.setHead(dim, flat, Head{classic.key, floor_facing});
        const auto saved = store.savePersona(snapshot);
        require(saved && skinKind(*saved) == SkinKind::Persona && store.hasSkin(*saved),
                "save a content-addressed Persona");
        key              = *saved;
        snapshot.skin_id = "alternate-cosmetic-id";
        snapshot.full_id = "alternate-full-id";
        require(store.savePersona(snapshot) == saved, "identical visuals keep one stable key");
        snapshot.persona = false;
        require(!store.savePersona(snapshot), "do not save a classic skin as Persona");
        store.setHead(dim, floor, Head{key, floor_facing});
        store.setHead(dim, wall, Head{key, wall_facing});
        const auto saved_model = store.saveModel(*model);
        require(saved_model && skinKind(*saved_model) == SkinKind::Model && store.hasSkin(*saved_model)
                    && store.saveModel(*model) == saved_model && !store.saveModel({"{}", "not an atlas"}),
                "save and deduplicate model snapshot in the existing skins table");
        model_key = *saved_model;
        store.setHead(dim, model_pos, Head{model_key, wall_facing});
    }
    {
        Store       store(file.path); // Simulate restart and repeat schema initialization.
        const auto  model_snapshot = store.loadSkin(model_key);
        const auto* recovered      = model_snapshot ? std::get_if<HeadModel>(&*model_snapshot) : nullptr;
        require(recovered && recovered->geometry == model->geometry && recovered->rgba == model->rgba,
                "reload geometry and atlas without treating either source as the other");
        const auto placements = store.loadChunk(dim, chunkPosition(model_pos));
        require(std::ranges::find(placements, std::pair{model_pos, Head{model_key, wall_facing}}) != placements.end(),
                "restore a wall-mounted offline model placement");
        const auto model_packets = wire::spawnModel(
            uuid, 612, modelPosition(model_pos, wall_facing), wall_facing.yaw, model_key, *recovered, "26.60");
        const auto views = readAppearances(model_packets[0].id, model_packets[0].payload);
        require(model_packets[0].id == wire::PacketId::PlayerList && views && views->size() == 1
                    && views->front().source == uuid && views->front().skin_id == model_key
                    && views->front().skin_id == views->front().full_id && !views->front().persona
                    && views->front().before_full_id.find(recovered->geometry) != std::string_view::npos
                    && views->front().before_full_id.find(recovered->rgba) != std::string_view::npos
                    && model_packets[1].id == wire::PacketId::AddPlayer
                    && wire::addedPlayerRuntimeId(model_packets[1].payload) == 612,
                "preload the geometry and atlas without presenting the source player's identity");
        const auto entries = store.loadChunk(dim, {0, 0});
        require(entries.size() == 4
                    && std::ranges::find(entries, std::pair{floor, Head{key, floor_facing}}) != entries.end()
                    && std::ranges::find(entries, std::pair{wall, Head{key, wall_facing}}) != entries.end(),
                "floor and wall positions, directions and asset keys survive reopening");

        const auto  persona_snapshot = store.loadSkin(key);
        const auto* stored           = persona_snapshot ? std::get_if<PersonaSnapshot>(&*persona_snapshot) : nullptr;
        require(stored && !stored->without_cape && &stored->animated() == &stored->wire
                    && stored->wire.find("source-profile-hash") == std::string::npos
                    && stored->wire.find("alternate-cosmetic-id") == std::string::npos
                    && stored->wire.find("persona-asset") == std::string::npos,
                "the persisted packet contains no source account fields or original skin IDs");
        const auto& data                                        = stored->wire;
        auto        tampered                                    = data;
        tampered[tampered.size() - kUntrustedAvatarTail.size()] = '\x01';
        require(!validStoredPersona(key, tampered) && !validStoredPersona(key, data + 'x')
                    && !validStoredPersona(key, std::string_view(data).substr(0, data.size() - 1)),
                "reject trust changes and malformed snapshots");
        tampered                                   = data;
        tampered.at(tampered.find("hair-product")) = 'H';
        require(!validStoredPersona(key, tampered), "reject visual data not matching the saved digest");

        const auto packets = wire::spawnPlacedPersona(uuid, 777, wall, wall_facing, data);
        require(packets[0].id == wire::PacketId::PlayerList && packets[1].id == wire::PacketId::AddPlayer,
                "preload the original skin before spawning the masked actor");
        const auto replayed = readAppearances(packets[0].id, packets[0].payload);
        require(replayed && replayed->size() == 1, "decode the restored player list");
        const auto& skin = replayed->front();
        require(skin.skin_id == key && skin.full_id == key && skin.persona
                    && skin.before_full_id == source->front().before_full_id
                    && skin.after_full_id == source->front().after_full_id,
                "restored actor replays the exact same geometry, RGBA, animation, pieces and tint bytes");
        const auto marker = markVariantBytes(wire::kPlacedHeadMark);
        require(wire::kPlacedHeadMark != wire::kHeadMaskMark && packets[1].payload.at(65) == '\x06'
                    && packets[1].payload.compare(81, marker.size(), marker) == 0,
                "the placed actor carries the placement-only mask marker");

        auto        with_cape = previewAppearance(source->front());
        std::string cape      = wireField("test-cape");
        cape.append("\x19\0\0\0", 4);
        cape.append(kAvatarSourceWire);
        cape += '\x01';
        cape += wireField("cape-product");
        const auto at = with_cape.after_full_id.find("hair-product");
        require(at != std::string::npos && with_cape.after_full_id.at(5) == '\x01', "one original piece");
        with_cape.after_full_id.insert(at + std::string_view("hair-product").size(), cape);
        with_cape.after_full_id.insert(6, cape);
        with_cape.after_full_id[5] = '\x03';
        const auto cape_key        = avatarSkinId(with_cape.before_full_id, with_cape.after_full_id, true);
        const auto preserved       = wire::serializePersonaSkin(with_cape, cape_key);
        const auto animated        = readStoredPersona(cape_key, preserved);
        require(animated && animated->animated() == data && animated->wire == preserved
                    && validStoredPersona(cape_key, preserved),
                "remove only the cape piece, adjust the cache IDs, keep the stored snapshot untouched");
        require(!readStoredPersona(key, tampered), "reject a corrupted snapshot");

        for (const auto& [pos, facing] : {std::pair{floor, floor_facing}, std::pair{wall, wall_facing}}) {
            const auto result = wire::spawnPlacedPersona(
                uuid, 777, pos, facing, animated->animated(), wire::PersonaPlacement::Animated);
            require(result[0].id == wire::PacketId::PlayerList && result[1].id == wire::PacketId::AddPlayer
                        && result[1].payload.at(65) == '\x05'
                        && result[1].payload.compare(77, 4, "\x6f\x12\x03\x3b", 4) == 0,
                    "replay the no-pack actor at positive 0.002, without a mask marker");
        }

        const auto f     = animatedPersonaPosition(floor, floor_facing);
        const auto w     = animatedPersonaPosition(wall, wall_facing);
        const auto north = animatedPersonaPosition(wall, {180, 0, -1});
        require(f.x == 2.5F && f.y == 64.0F && f.z == 3.5F && w.x == 3.25F && w.y == 65.234375F && w.z == 3.5F
                    && north.x == 3.5F && north.y == w.y && north.z == 3.75F,
                "ground and wall align to the native block footprint independently");

        const auto                                animations = wire::animatePersonaHead(777);
        constexpr std::array<std::string_view, 3> clips{
            "animation.horse.baby_transform", "animation.horse.v2.baby_transform", "animation.horse.v2.baby_transform"};
        constexpr std::array<std::string_view, 3> controllers{"__runtime_controller", "esk_fit_a", "esk_fit_b"};
        for (std::size_t i = 0; i < clips.size(); ++i) {
            const auto expected = wireField(clips[i]) + wireField("default") + wireField("0")
                                  + std::string("\x0d\0\0\0", 4) + wireField(controllers[i])
                                  + std::string("\0\0\0\0\x01\x89\x06", 7);
            require(animations[i].id == wire::PacketId::AnimateEntity && animations[i].payload == expected,
                    "fixed stock animation, independent controller and only the fake actor as target");
        }

        ChunkCache cache;
        cache.load(dim, {0, 0});
        const auto nearby = cache.nearby(
            dim,
            {2, 64, 3},
            24,
            16,
            [&](ChunkPos chunk) { return store.loadChunk(dim, chunk); },
            [](BlockPos, const Head&) { return true; });
        require(nearby.find(floor) && nearby.find(wall) && nearby.find(flat),
                "ordinary and Persona heads can coexist without a pack");
        store.eraseHead(dim, floor);
    }
    {
        Store      store(file.path);
        const auto entries = store.loadChunk(dim, {0, 0});
        require(entries.size() == 3 && store.loadSkin(key)
                    && std::ranges::find(entries, std::pair{wall, Head{key, wall_facing}}) != entries.end()
                    && std::ranges::find(entries, floor, &ChunkHeads::value_type::first) == entries.end(),
                "breaking a head persists without deleting a shared appearance");
    }
}

void testAvatarGolden(wire::PacketId id, const char* path) {
    std::ifstream file(path, std::ios::binary);
    require(file.good(), "open external protocol payload");
    const std::string payload(std::istreambuf_iterator<char>{file}, {});
    const auto        captures = leviskull::readAppearances(id, payload);
    require(captures && captures->size() == 1 && captures->front().persona,
            "external wire golden must decode one full Persona appearance");
    const auto preview  = leviskull::previewAppearance(captures->front());
    const auto packets  = wire::spawnAvatar(leviskull::randomActorUuid(), 777, {0, 64, 0}, 0, preview);
    const auto rendered = leviskull::readAppearances(packets[0].id, packets[0].payload);
    require(rendered && rendered->size() == 1 && rendered->front().persona
                && rendered->front().before_full_id == captures->front().before_full_id
                && rendered->front().after_full_id == captures->front().after_full_id
                && rendered->front().skin_id == rendered->front().full_id
                && packets[0].payload.find(kPreviewIdentity) != std::string::npos,
            "external fixture keeps render fields after rekeying");
}

void testEquipment() {
    using namespace leviskull;
    constexpr std::uint64_t player = 333;
    const std::string       packet("\xcd\x02\0\0\0\0\0", 7); // Runtime ID and five empty armor descriptors.
    const auto              target = wire::armorOwnerRuntimeId(packet);
    require(target && *target == player && !wire::armorOwnerRuntimeId(std::string_view(packet).substr(0, 6))
                && !wire::armorOwnerRuntimeId(std::string(6, '\0'))
                && !wire::armorOwnerRuntimeId(std::string(10, '\x80') + packet),
            "read the armor target from 2225, not the event recipient");

    EquipmentChanges      changes;
    EquipmentChanges::Ids dirty;
    const auto            take = [&]() -> const EquipmentChanges::Ids& {
        dirty.clear();
        changes.swapPending(dirty);
        return dirty;
    };
    changes.watch(player);
    require(take() == EquipmentChanges::Ids{player}, "read the helmet after join or reset");
    changes.mark(444);
    require(take().empty(), "ignore armor broadcasts for non-player actors");
    changes.mark(*target);
    changes.mark(*target);
    require(take() == EquipmentChanges::Ids{player} && take().empty(),
            "fan-out broadcasts coalesce into one authoritative slot read");
    changes.mark(player);
    changes.forget(player);
    require(take().empty(), "discard pending changes at disconnect");

    HelmetWear    helmet;
    std::uint64_t seq   = 0;
    int           reads = 0;
    const auto    load  = [&](std::string_view key) -> std::shared_ptr<const std::string> {
        ++reads;
        return key == "missing" ? nullptr : std::make_shared<const std::string>(key);
    };
    helmet.update(std::nullopt, seq, load);
    require(!helmet.visual() && reads == 0, "holding a skull does not fill the helmet slot");
    helmet.update("head-A", seq, load);
    helmet.update("head-A", seq, load);
    require(helmet.visual() && *helmet.visual() == "head-A" && helmet.revision() == 1 && reads == 1,
            "a repeated armor broadcast does not re-read or respawn an unchanged head");
    helmet.update("head-B", seq, load);
    require(helmet.visual() && *helmet.visual() == "head-B" && helmet.revision() == 2 && reads == 2,
            "swapping tagged heads produces a fresh visual generation");
    helmet.update("missing", seq, load);
    helmet.update("missing", seq, load);
    require(!helmet.visual() && helmet.revision() == 0 && reads == 4,
            "unavailable snapshots stay vanilla and can be retried after acquisition");
    helmet.update("head-A", seq, load);
    helmet.reset();
    helmet.update("head-A", seq, load);
    require(helmet.visual() && *helmet.visual() == "head-A" && helmet.revision() == 4,
            "re-read retained head on rejoin or reset");
    helmet.update(std::nullopt, seq, load);
    require(!helmet.visual() && seq == 4, "unequip or switch to a non-Persona helmet");
}

void testWearSelection() {
    using namespace leviskull;
    const WearClient<int>        viewer{101, 7, 0, {0, 64, 0}};
    const WearPose               pose{{0, 65.5F, 0}, 0, 0};
    const auto                   skin = std::make_shared<const std::string>("skin");
    std::vector<ActiveWear<int>> active{
        {viewer, {1, pose, skin}},
        {{102, 7, 0, viewer.feet}, {1, pose, skin}},
        {{103, 8, 1, viewer.feet}, {1, pose, skin}},
        {{104, 8, 0, {25, 64, 0}}, {1, pose, skin}},
        {{105, 8, 0, viewer.feet}, {1, pose, skin}},
    };
    std::unordered_set<std::uint64_t> known{101, 102, 103, 104};
    for (const auto id : {25ULL, 27ULL, 25ULL, 28ULL, 23ULL, 24ULL, 21ULL, 29ULL, 26ULL, 22ULL}) {
        known.insert(id);
        active.push_back({{id, 8, 0, viewer.feet}, {id, pose, skin}});
    }
    std::span<const ActiveWear<int>>       candidates = active;
    const auto                             selected   = selectWearTargets(viewer, candidates, 24.0F * 24.0F, known);
    constexpr std::array<std::uint64_t, 8> expected{21, 23, 24, 25, 26, 27, 28, 29};
    require(selected.full() && std::ranges::equal(selected.entries(), expected, {}, &WearTargets::Entry::first),
            "select the first eight eligible distinct owners in traversal order, then spawn in runtime ID order");
    require(selected.find(25) == &active[5].target && selected.find(25)->revision == 25 && !selected.find(101)
                && !selected.find(22),
            "lookup uses the real owner's ID only and respects the cap");
    const auto unknown = selectWearTargets(viewer, candidates, 24.0F * 24.0F, std::unordered_set<std::uint64_t>{});
    require(unknown.entries().empty(), "no fake actors without a tracked real actor");

    WearSources<int> grouped;
    for (const auto& source : active) {
        grouped.add(source);
    }
    const auto sameDimension = grouped.inDimension(viewer.dimension);
    require(sameDimension.size() == active.size() - 1 && grouped.inDimension(1).size() == 1
                && grouped.inDimension(-1).empty(),
            "select only sources in the observer's dimension");
    const auto  indexed       = selectWearTargets(viewer, sameDimension, 24.0F * 24.0F, known);
    const auto* indexedTarget = indexed.find(25);
    require(std::ranges::equal(indexed.entries(), expected, {}, &WearTargets::Entry::first) && indexedTarget
                && indexedTarget->revision == 25,
            "grouping preserves traversal order at capacity");
    grouped.clear();
    require(grouped.empty() && grouped.inDimension(0).empty() && grouped.inDimension(1).empty(),
            "clear removes all sources from the preceding tick");
    grouped.add({{55, 10, -1, viewer.feet}, {1, pose, skin}});
    require(grouped.inDimension(-1).size() == 1 && grouped.inDimension(0).empty(),
            "reused buckets cannot expose old sources or dimensions");
}

void testWear() {
    using namespace leviskull;
    constexpr ActorId id   = (ActorId{1} << 61) + 42;
    const auto        pose = wearPose({1.0F, 64.0F, 3.0F}, -25.0F, 450.0F);
    require(pose && pose->origin.y == 65.5F && pose->yaw == 90.0F && pose->pitch == -25.0F,
            "standing head anchor and look angles");
    require(!wearPose({0.0F, std::numeric_limits<float>::quiet_NaN(), 0.0F}, 0.0F, 0.0F),
            "reject unset or non-finite location");

    const auto spawn = wire::spawnWornPersona(kAvatarSource, id, *pose, "skin");
    require(spawn[0].id == wire::PacketId::PlayerList && spawn[1].id == wire::PacketId::AddPlayer
                && wire::addedPlayerRuntimeId(spawn[1].payload) == id
                && !wire::addedPlayerRuntimeId(std::string_view(spawn[1].payload).substr(0, 16)),
            "preload a separate fake identity before sending the actor");
    const auto movement = wire::moveWornPersona(42, *pose);
    auto       expected = std::string("\x2a", 1);
    for (float value : {1.0F, 65.5F + 1.62F, 3.0F, -25.0F, 90.0F, 90.0F}) {
        const auto bits = std::bit_cast<std::uint32_t>(value);
        for (unsigned shift : {0U, 8U, 16U, 24U}) {
            expected += static_cast<char>((bits >> shift) & 255U);
        }
    }
    require(movement.id == wire::PacketId::MovePlayer && movement.payload == expected + std::string(5, '\0'),
            "2225 MovePlayer Normal: only the fake ID, separate Y basis, no link or teleport");
    require(wire::removedActorId(wire::remove(-41).payload) == -41
                && wire::removedActorId(wire::remove(id).payload) == id
                && !wire::removedActorId(wire::remove(id).payload + 'x'),
            "RemoveActor is signed unique ID, not a MovePlayer runtime ID");

    WearView                              view;
    std::optional<WearTarget>             target{WearTarget{1, *pose, std::make_shared<const std::string>("skin")}};
    std::vector<std::pair<char, ActorId>> events;
    auto                                  next = id;
    const auto                            run  = [&](std::uint64_t tick, std::uint64_t viewer = 334) {
        WearTargets targets;
        if (target) {
            targets.add(333, *target);
        }
        view.refresh(
            viewer,
            targets,
            next,
            tick,
            [&](ActorId actor, const WearTarget&) {
                events.emplace_back('s', actor);
                return WearActor{kAvatarSource, actor};
            },
            [&](ActorId actor, const WearPose&) {
                require(actor != 333, "move only the observer's fake actor");
                events.emplace_back('m', actor);
            },
            [&](ActorId actor) { events.emplace_back('r', actor); },
            [&](ActorId actor) { events.emplace_back('a', actor); },
            [&](const WearActor& actor) { events.emplace_back('x', actor.id); });
    };
    run(1, 333); // Even a mistaken self target cannot spawn any actor on the wearer's client.
    require(events.empty() && next == id && view.empty(), "no wearer spawn");
    run(1);
    require(!view.empty(), "an observer with an existing actor must reconcile even when its dimension becomes empty");
    run(4);
    target->pose.pitch = -11.0F; // Rotate without walking, before the reveal.
    run(5);
    run(21);
    run(31);
    run(32);
    target->pose.origin.x += 0.25F;
    run(33);
    target->pose.origin.x += 10.0F;
    run(34);
    ++target->revision;
    run(35); // Equip a different head before the previous skin warms up.
    target.reset();
    run(65);
    require(view.empty(), "no tracked visuals remain after unequipping");
    const decltype(events) wanted{{'s', id},
                                  {'m', id},
                                  {'r', id},
                                  {'a', id},
                                  {'m', id},
                                  {'x', id},
                                  {'s', id + 1},
                                  {'x', id + 1},
                                  {'s', id + 2},
                                  {'x', id + 2}};
    require(events == wanted, "idle, look, reveal, teleport rebuild, swap and unequip cancel old packets");
}

void testView() {
    using Event = std::pair<char, ActorId>;
    std::vector<Event>             events;
    leviskull::HeadView            view;
    ActorId                        next = 300;
    const leviskull::HeadPlacement primary{{2, 64, -3}, {"skin", {180.0F, 0, 0}}};
    leviskull::NearbyHeads         placement;
    placement.add(primary);
    BlockPos      lastSpawn{};
    auto          remove  = [&](const leviskull::HeadActor& actor) { events.emplace_back('x', actor.id); };
    std::uint64_t frame   = 0;
    auto          refresh = [&](const leviskull::NearbyHeads& wanted, std::size_t budget = 16) {
        view.refresh(
            wanted,
            next,
            ++frame,
            budget,
            [&](ActorId id, BlockPos pos, const Head&) {
                lastSpawn = pos;
                events.emplace_back('s', id);
                return std::optional{leviskull::HeadActor{id, frame + 1, {}}};
            },
            [&](ActorId id) { events.emplace_back('r', id); },
            remove);
    };
    refresh(placement);
    require(events == std::vector<Event>{{'s', 300}}, "reveal during spawn");
    view.clear(remove); // Switch dimension before the reveal tick.
    refresh(placement);
    refresh(placement);
    refresh({});
    require(events == std::vector<Event>{{'s', 300}, {'x', 300}, {'s', 301}, {'r', 301}, {'x', 301}},
            "reveal once, discard old dimension actor, then remove");

    events.clear();
    refresh(placement);
    refresh({}); // Break or unload during the reveal delay.
    require(events == std::vector<Event>{{'s', 302}, {'x', 302}}, "removal must cancel reveal");

    events.clear();
    const auto persona_refresh = [&](const leviskull::NearbyHeads& wanted, std::uint64_t now) {
        view.refresh(
            wanted,
            next,
            now,
            16,
            [&](ActorId id, BlockPos, const Head&) {
                events.emplace_back('s', id);
                return std::optional{leviskull::HeadActor{id, now + 4, kAvatarSource, now + 6}};
            },
            [&](ActorId id) { events.emplace_back('r', id); },
            [&](const leviskull::HeadActor& actor) {
                require(actor.uuid == kAvatarSource, "the correct list entry is cleaned up");
                remove(actor);
            },
            [&](ActorId id) { events.emplace_back('a', id); });
    };
    persona_refresh(placement, 20);
    persona_refresh(placement, 23);
    require(events == std::vector<Event>{{'s', 303}}, "Persona waits for its delayed reveal");
    persona_refresh({}, 24);
    require(events == std::vector<Event>{{'s', 303}, {'x', 303}}, "unload cancels a due Persona reveal");
    events.clear();
    persona_refresh(placement, 30);
    persona_refresh(placement, 34);
    persona_refresh({}, 36);
    require(events == std::vector<Event>{{'s', 304}, {'r', 304}, {'x', 304}},
            "a break cancels a due animation before sending");
    events.clear();
    persona_refresh(placement, 40);
    persona_refresh(placement, 44);
    persona_refresh(placement, 46);
    persona_refresh(placement, 47);
    persona_refresh({}, 48);
    require(events == std::vector<Event>{{'s', 305}, {'r', 305}, {'a', 305}, {'x', 305}},
            "reveal first, send animations once, then clean both fake actor and list entry");
    auto                           pair = placement;
    const leviskull::HeadPlacement secondary{{1, 64, -3}, {"another", {0, 0, 0}}};
    pair.add(secondary);
    events.clear();
    refresh(pair, 1);
    require(events == std::vector<Event>{{'s', 306}} && next == 307 && lastSpawn == primary.first,
            "prepare the nearest new skin first, regardless of coordinate order");
    refresh(pair, 1);
    require(events == std::vector<Event>{{'s', 306}, {'r', 306}, {'s', 307}} && lastSpawn == secondary.first,
            "staging does not delay reveals");
}

} // namespace

int main(int argc, char** argv) {
    const std::pair<std::string_view, void (*)()> tests[]{
        {"messages", testMessages},
        {"command_access", testCommandAccess},
        {"orientation", testOrientation},
        {"texture", testTexture},
        {"packets", testPackets},
        {"store", testStore},
        {"store_format", testStoreFormat},
        {"skin_cache", testSkinCache},
        {"skin_cache_lookup", ::testSkinCacheLookup},
        {"skin_projection", ::testSkinProjection},
        {"classic_transparency", ::testClassicTransparency},
        {"spawn_batch", leviskull::tests::testSpawnBatch},
        {"spawn_rollback", leviskull::tests::testSpawnRollback},
        {"preview_cleanup", leviskull::tests::testPreviewCleanup},
        {"inventory_delivery", leviskull::tests::testInventoryDelivery},
        {"lookup_delivery", leviskull::tests::testLookupDelivery},
        {"lookup_failure", leviskull::tests::testLookupFailure},
        {"lookup_disconnect", testLookupDisconnect},
        {"outbound_wire", testOutboundWire},
        {"view", testView},
        {"wear", testWear},
        {"wear_selection", testWearSelection},
        {"equipment", testEquipment},
        {"chunks", testChunks},
        {"sparse_chunks", testSparseChunks},
        {"chunk_eviction", testChunkEviction},
        {"nearby_pruning", leviskull::tests::testNearbyPruning},
        {"block_round_cache", leviskull::tests::testBlockRoundCache},
        {"head_change_batch", leviskull::tests::testHeadChangeBatch},
        {"head_transaction", leviskull::tests::testHeadTransaction},
        {"head_commit_failure", testHeadCommitFailure},
        {"classic_skin", levi_tests::classic::testClassicSkin},
        {"classic_animation_wire", levi_tests::classic::testClassicAnimationWire},
        {"frames", ::testFrameDisplays},
        {"frame_selection", ::testFrameSelection},
        {"frame_movement", ::testFrameMovement},
        {"java", testJava},
        {"remote_io", testRemoteIo},
        {"bedrock_lookup", testBedrockLookup},
        {"bedrock_model", testBedrockModel},
        {"java_queue", testJavaQueue},
        {"avatar_wire", testAvatarWire},
        {"native_appearance", testNativeAppearance},
        {"head_mask", testHeadMask},
        {"placed_persona", testPlacedPersona},
    };
    try {
        if (argc == 4 && std::string_view(argv[1]) == "avatar_golden") {
            testAvatarGolden(static_cast<wire::PacketId>(std::stoi(argv[2])), argv[3]);
            return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "bedrock_glb") {
            testBedrockGlbFile(argv[2]);
            return 0;
        }
        for (const auto& [name, test] : tests) {
            if (argc == 2 && name == argv[1]) {
                test();
                return 0;
            }
        }
        throw std::invalid_argument("Select one LeviSkull test.");
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
