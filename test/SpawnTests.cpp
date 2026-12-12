#include "SkinFixture.h"
#include "appearance/Appearance.h"
#include "display/Spawn.h"
#include "display/Wear.h"
#include "protocol/Packets.h"
#include "storage/SkinCache.h"
#include "storage/Store.h"
#include "world/Head.h"

#include <array>
#include <cstdint>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace leviskull::tests {
namespace {

void require(bool ok, const char* message) {
    if (!ok) {
        throw std::runtime_error(message);
    }
}

void checkList(protocol::SpawnBatch& batch, ActorId actor, const std::shared_ptr<const std::string>& skin) {
    ActorUuid uuid{};
    for (std::size_t i = 0; i < uuid.size(); ++i) {
        uuid[i] = static_cast<std::uint8_t>((static_cast<std::uint64_t>(actor) >> (i % 8 * 8)) + i);
    }
    const WearPose pose{{4.5F, 64, -2}, 5, 90};
    const auto     expected = protocol::spawnWornPersona(uuid, actor, pose, *skin);
    const auto&    list     = batch.list(uuid, actor, skin);
    require(list.id == protocol::PacketId::PlayerList && list.payload == expected[0].payload,
            "Batched PlayerList must preserve UUID, signed actor ID, skin and flags");
    require(protocol::addWornPersona(uuid, actor, pose).payload == expected[1].payload,
            "Delayed AddPlayer is independently owned");
}

} // namespace

void testSpawnBatch() {
    Store      store(":memory:");
    SkinCache  cache;
    const auto key = store.savePersona(test::personaFixture(512 * 1024));
    require(key.has_value(), "Large Persona fixture must persist");
    auto animated = cache.animated(store, *key);
    auto masked   = cache.get(store, *key, true);
    require(animated && masked, "Both projection modes must load");
    std::shared_ptr<const std::string> original{masked, &std::get<PersonaVisual>(*masked).wire};
    require(*original != *animated, "Fixture must distinguish cape projections");
    protocol::SpawnBatch batch;
    constexpr ActorId    first = ActorId{1} << 61;
    for (int viewer = 0; viewer < 256; ++viewer) {
        checkList(batch, first + viewer, viewer % 2 == 0 ? animated : original);
    }
    require(batch.builds() == 2, "Two immutable skins require only two full builds for 256 viewers");
    const std::weak_ptr<const std::string> old = animated;
    cache.clear();
    masked.reset();
    original.reset();
    animated.reset();
    require(old.expired(), "Batch must not keep evicted skin assets alive");
    animated = cache.animated(store, *key);
    require(animated != nullptr, "Reopened projection must load");
    checkList(batch, first, animated);
    require(batch.builds() == 3, "A new source must not match an expired entry");
    for (const auto id : std::array<ActorId, 10>{0,
                                                 63,
                                                 64,
                                                 -64,
                                                 -65,
                                                 8191,
                                                 8192,
                                                 -8193,
                                                 std::numeric_limits<ActorId>::min(),
                                                 std::numeric_limits<ActorId>::max()}) {
        checkList(batch, id, animated);
    }

    const auto large  = std::make_shared<const std::string>(1024 * 1024 + 1, 'a');
    const auto second = std::make_shared<const std::string>(large->size(), 'b');
    const auto before = batch.builds();
    checkList(batch, first, large);
    checkList(batch, first + 1, large);
    checkList(batch, first + 2, second);
    checkList(batch, first + 3, large);
    require(batch.builds() - before == 3, "Jumbo skins must replace, not accumulate");

    // Separate refreshes, including nested sends, cannot rewrite another recipient's packet.
    const auto&          list  = batch.list({}, first, animated);
    const auto           saved = list.payload;
    protocol::SpawnBatch nested;
    checkList(nested, first + 1, animated);
    require(list.payload == saved && nested.builds() == 1, "Each refresh owns its own packet storage");
    for (const auto& invalid : std::array<std::shared_ptr<const std::string>, 3>{
             nullptr,
             std::make_shared<const std::string>(),
             std::make_shared<const std::string>(kMaxStoredPersona + 1, 'x')}) {
        bool rejected = false;
        try {
            (void)nested.list({}, first, invalid);
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        require(rejected && nested.builds() == 1, "Invalid input cannot replace a valid batch entry");
    }
}

void testSpawnRollback() {
    using enum protocol::PacketId;
    const ActorUuid uuid{42};
    const auto      pair = protocol::spawnWornPersona(uuid, 700, {{0, 64, 0}, 0, 0}, "skin");
    const auto      undo = protocol::despawnAvatar(uuid, 700);
    for (unsigned failAt : {0U, 1U, 2U}) {
        std::vector<protocol::Packet> trace;
        bool                          failed = false;
        try {
            sendSpawn(uuid, 700, pair[0], pair[1], [&](const protocol::Packet& packet) {
                trace.push_back(packet);
                if (trace.size() == failAt) {
                    throw std::runtime_error("spawn");
                }
                if (packet.id == RemoveActor) {
                    throw std::runtime_error("cleanup");
                }
            });
        } catch (const std::runtime_error& error) {
            failed = true;
            require(std::string_view(error.what()) == "spawn", "Cleanup must preserve the original error");
        }
        require(failed == (failAt != 0) && trace.front().id == PlayerList, "Preload always precedes AddPlayer");
        if (!failAt) {
            require(trace.size() == 2 && trace.back().id == AddPlayer, "Successful spawns need no rollback");
        } else {
            require(trace.size() == 2 * failAt && trace.back().payload == undo[1].payload,
                    "A failed spawn must unlist the correct UUID even if RemoveActor fails");
            if (failAt == 2) {
                require(trace[2].payload == undo[0].payload, "Remove the partially sent actor first");
            }
        }
    }
}

void testPreviewCleanup() {
    using enum protocol::PacketId;
    const ActorUuid               uuid{17};
    const auto                    pair = protocol::spawnAvatar(uuid, 701, {1, 64, 0}, 45, test::personaFixture(64));
    const auto                    undo = protocol::despawnAvatar(uuid, 701);
    std::vector<protocol::Packet> trace;
    try {
        sendSpawn(uuid, 701, pair[0], pair[1], [&](const protocol::Packet& packet) {
            trace.push_back(packet);
            if (packet.id == AddPlayer) {
                throw std::runtime_error("preview");
            }
        });
    } catch (const std::runtime_error& error) {
        require(std::string_view(error.what()) == "preview", "preserve AddPlayer error");
    }
    require(trace.size() == 4 && trace[0].id == PlayerList && trace[1].id == AddPlayer
                && trace[2].payload == undo[0].payload && trace[3].payload == undo[1].payload,
            "preview failure cleans up both actor and list entry");

    for (int errors : {0, 1, 2, 3}) {
        trace.clear();
        bool failed = false;
        try {
            sendDespawn(uuid, 701, [&](const protocol::Packet& packet) {
                trace.push_back(packet);
                if (errors & (packet.id == RemoveActor ? 1 : 2)) {
                    throw std::runtime_error(packet.id == RemoveActor ? "remove" : "unlist");
                }
            });
        } catch (const std::runtime_error& error) {
            failed = true;
            require(std::string_view(error.what()) == (errors & 1 ? "remove" : "unlist"),
                    "despawn preserves the first failure");
        }
        require(failed == (errors != 0) && trace.size() == 2 && trace[0].payload == undo[0].payload
                    && trace[1].payload == undo[1].payload,
                "actor removal failure must not block PlayerList removal");
    }
}

} // namespace leviskull::tests
