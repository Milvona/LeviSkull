#include "Benchmark.h"
#include "StandFixture.h"
#include "appearance/ClassicSkin.h"
#include "appearance/SkinKey.h"
#include "commands/LookupBatch.h"
#include "display/FrameSelection.h"
#include "display/StandDisplay.h"
#include "display/Wear.h"
#include "lookup/BedrockLookup.h"
#include "lookup/JavaWorker.h"
#include "protocol/Packets.h"
#include "storage/SkinCache.h"
#include "storage/Store.h"
#include "world/BlockRoundCache.h"
#include "world/ChunkCache.h"
#include "world/HeadChanges.h"

#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

namespace leviskull::benchmarks {

static std::uint64_t headChecksum(BlockPos pos, const Head& head) {
    return static_cast<std::uint64_t>(pos.x + 128) * 1048576 + static_cast<std::uint64_t>(pos.y) * 1024
           + static_cast<std::uint64_t>(pos.z + 128) + head.skin_key.size();
}

static void ground() {
    const std::string dimension = "world:Overworld";
    Store             store(":memory:");
    const auto        texture = *makeTexture(std::string(64 * 64 * 4, '\0'), false);
    store.saveClassic(texture);
    const Head                     head{texture.key, {0, 0, 0}};
    std::map<ChunkPos, ChunkHeads> rows;
    ChunkCache                     cache;
    unsigned                       eagerReads = 0, lazyReads = 0;
    for (int chunkX = -2; chunkX <= 1; ++chunkX) {
        for (int chunkZ = -2; chunkZ <= 1; ++chunkZ) {
            const ChunkPos chunk{chunkX, chunkZ};
            cache.load(dimension, chunk);
            for (int x = 0; x < 16; x += 3) {
                for (int z = 0; z < 16; z += 3) {
                    store.setHead(dimension, {chunkX * 16 + x, 64 + (x + z) % 4, chunkZ * 16 + z}, head);
                }
            }
            // Every occupied chunk intersects the original 24-block search square at center(0).
            rows.emplace(chunk, store.loadChunk(dimension, chunk));
            ++eagerReads;
        }
    }
    constexpr int radius = 24;
    const auto    center = [](std::size_t i) {
        return Point{static_cast<float>(static_cast<int>(i % 8) - 4), 65, static_cast<float>((i / 8) % 8)};
    };
    const auto visible      = [](BlockPos pos, const Head&) { return (pos.x + pos.y + pos.z) % 8 != 0; };
    const auto newSelection = [&](Point point) {
        return cache.nearby(
            dimension,
            point,
            radius,
            NearbyHeads::Capacity,
            [&](ChunkPos chunk) {
                ++lazyReads;
                return store.loadChunk(dimension, chunk);
            },
            visible);
    };
    std::vector<std::pair<double, const HeadPlacement*>> ranked;
    const auto                                           oldSelection = [&](Point point) {
        ranked.clear();
        const auto toChunk = [](float block) { return static_cast<int>(std::floor(block / 16.0F)); };
        const int  maxX = toChunk(point.x + radius), maxZ = toChunk(point.z + radius);
        for (int x = toChunk(point.x - radius); x <= maxX; ++x) {
            for (int z = toChunk(point.z - radius); z <= maxZ; ++z) {
                const auto it = rows.find({x, z});
                if (it == rows.end()) {
                    continue;
                }
                for (const auto& row : it->second) {
                    const double dx       = static_cast<double>(row.first.x) - point.x;
                    const double dy       = static_cast<double>(row.first.y) - point.y;
                    const double dz       = static_cast<double>(row.first.z) - point.z;
                    const auto   distance = dx * dx + dy * dy + dz * dz;
                    if (distance <= radius * radius) {
                        ranked.emplace_back(distance, &row);
                    }
                }
            }
        }
        const auto order = [](const auto& row) { return std::pair(row.first, row.second->first); };
        std::ranges::make_heap(ranked, std::ranges::greater{}, order);
        NearbyHeads result;
        while (!ranked.empty() && result.size() < NearbyHeads::Capacity) {
            std::ranges::pop_heap(ranked, std::ranges::greater{}, order);
            const auto* row = ranked.back().second;
            ranked.pop_back();
            if (visible(row->first, row->second)) {
                result.add(*row);
            }
        }
        return result;
    };
    for (std::size_t i = 0; i < 64; ++i) {
        const auto eager = oldSelection(center(i));
        const auto lazy  = newSelection(center(i));
        if (!std::ranges::equal(
                eager.entries(), lazy.entries(), [](const auto* a, const auto* b) { return *a == *b; })) {
            throw std::runtime_error("Ground selection differs from the exhaustive baseline");
        }
        if (!i) {
            if (eagerReads != 16 || lazyReads != 4 || lazy.size() != NearbyHeads::Capacity) {
                throw std::runtime_error("Unexpected number of cold chunk reads");
            }
            std::cout << "Ground (cold, 576 heads, 16 visible slots): SQLite chunk SELECTs " << eagerReads << " -> "
                      << lazyReads << '\n';
        }
    }
    const auto checksum = [](const NearbyHeads& selection) {
        std::uint64_t sum = 0;
        for (const auto* row : selection.entries()) {
            sum = sum * 31 + headChecksum(row->first, row->second);
        }
        return sum;
    };
    const auto warmReads = lazyReads;
    compare(
        "Ground (warm, exhaustive vs lazy, 576 placed heads)",
        12000,
        [&](std::size_t i) { return checksum(oldSelection(center(i))); },
        [&](std::size_t i) { return checksum(newSelection(center(i))); });
    if (lazyReads != warmReads) {
        throw std::runtime_error("Unexpected SQLite reads after ground cache warmup");
    }
}

static void idleStands() {
    StandDisplay display;
    for (StandClientId id = 1; id <= 256; ++id) {
        display.join(id);
    }
    ActorId               actor      = 1;
    constexpr unsigned    iterations = 50000;
    std::array<double, 5> samples;
    for (auto& sample : samples) {
        const auto start = Clock::now();
        for (unsigned i = 0; i < iterations; ++i) {
            if (display.needsClients()) {
                throw std::runtime_error("Idle stands requested an online player scan");
            }
            display.refresh({}, {}, actor, {});
        }
        sample = std::chrono::duration<double, std::nano>(Clock::now() - start).count() / iterations;
    }
    std::ranges::sort(samples);
    std::cout << "Stand idle (256 joined, no heads): " << std::fixed << std::setprecision(1) << samples[2]
              << " ns/tick (median of five)\n";
}

static void activeStands() {
    constexpr unsigned                   observers = 32, heads = 16, ticks = 1000;
    StandDisplay                         display;
    std::array<StandClientId, observers> viewers;
    std::iota(viewers.begin(), viewers.end(), 1);
    const std::string key = "lsk1:c:" + std::string(64, 'b');
    for (const auto id : viewers) {
        display.join(id);
    }
    for (unsigned i = 0; i < heads; ++i) {
        const auto carrier = tests::stand::spawn(100 + i, -200 - static_cast<int>(i), 0, "minecraft:armor_stand", 1.0F);
        const auto slot    = tests::stand::armor(100 + i, standprobe::SkinTag::String, false, false, key, -967);
        for (const auto id : viewers) {
            (void)display.observe(id, standprobe::AddActor, carrier, {});
            (void)display.observe(id, standprobe::MobArmorEquipment, slot, {});
        }
    }
    ActorId                      actor = ActorId{1} << 61;
    unsigned                     scans = 0, indexed = 0, loads = 0, packets = 0, masks = 0;
    const auto                   skin       = std::make_shared<const std::string>("stand benchmark skin");
    const std::string            changedKey = "lsk1:c:" + std::string(64, 'c');
    const StandDisplay::LoadSkin load       = [&](std::string_view requested) {
        ++loads;
        return requested == key || requested == changedKey ? skin : nullptr;
    };
    const StandDisplay::SendTo send = [&](StandClientId, const protocol::Packet& packet) {
        ++packets;
        masks += packet.id == protocol::PacketId::MobArmorEquipment;
    };
    std::array<StandClientId, observers> due;
    const auto                           refresh = [&] {
        unsigned count = 0;
        if (display.needsClients()) {
            ++scans;
            for (const auto id : viewers) {
                if (display.needsClient(id)) {
                    due[count++] = id;
                }
            }
        }
        indexed += count;
        display.refresh(std::span(due).first(count), load, actor, send);
    };
    for (unsigned tick = 0; tick < 80; ++tick) {
        refresh();
    }
    if (masks != observers * heads || loads != masks) {
        throw std::runtime_error("Stand benchmark did not finish displaying every helmet");
    }
    std::array<double, 5> samples;
    scans = indexed = loads = packets = 0;
    for (auto& sample : samples) {
        const auto start = Clock::now();
        for (unsigned tick = 0; tick < ticks; ++tick) {
            refresh();
        }
        sample = std::chrono::duration<double, std::nano>(Clock::now() - start).count() / ticks;
    }
    if (scans || loads || packets) {
        throw std::runtime_error("Stable stands requested players, loaded a skin or sent a packet");
    }
    std::ranges::sort(samples);
    std::cout << "Stand steady (32 observers x 16 displayed): player scans " << scans << " in "
              << ticks * samples.size() << " ticks, " << samples[2] << " ns/tick (median of five)\n";
    const auto replacement = tests::stand::armor(100, standprobe::SkinTag::String, false, false, changedKey, -967);
    const auto target      = viewers.back();
    (void)display.observe(
        target, standprobe::MobArmorEquipment, replacement, [&](const auto& packet) { send(target, packet); });
    refresh();
    if (scans != 1 || indexed != 1 || loads != 1) {
        throw std::runtime_error("Changing one helmet must wake only the affected observer");
    }
    std::cout << "Stand equipment change: indexed recipients " << viewers.size() << " -> " << indexed << '\n';
}

static void activeFrames() {
    constexpr unsigned observers = 32, ticks = 1000, visible = 16;
    struct Entry {
        std::uint64_t observed_at = 0, retry_at = 0;
        unsigned      id = 0;
    };
    struct Counts {
        unsigned      rankings = 0, visits = 0, checks = 0;
        std::uint64_t checksum = 0;
    };
    std::map<BlockPos, Entry> frames;
    for (int x = -8; x < 8; ++x) {
        for (int z = -4; z < 4; ++z) {
            frames.try_emplace({x, 64, z}, Entry{.id = static_cast<unsigned>(frames.size() + 1)});
        }
    }
    const auto ready  = [](BlockPos) { return true; };
    const auto retire = [](BlockPos, Entry&, bool) {};
    // Force the old per-tick ranking policy or run the production scheduler on the same stationary views.
    const auto run = [&](bool reuse) {
        Counts                                  count;
        std::array<frame::Selection, observers> views;
        for (unsigned tick = 20; tick < 20 + ticks; ++tick) {
            for (unsigned id = 0; id < observers; ++id) {
                const Point feet{static_cast<float>(id % 8) - 4, 64, static_cast<float>(id / 8) - 2};
                auto&       view = views[id];
                if (!reuse || view.needsRanking(feet, tick)) {
                    view.rebuild(feet, tick, frames, retire, ready);
                    ++count.rankings;
                } else if (view.needsPrune(tick)) {
                    view.prune(tick, frames, ready);
                }
                if (reuse && !view.needsVisit(tick)) {
                    continue;
                }
                for (const auto pos : view.positions()) {
                    ++count.visits;
                    // Simulate the authoritative face check without constructing SDK objects.
                    if (frame::Selection::verificationDue(tick)) {
                        ++count.checks;
                        count.checksum = count.checksum * 31 + (pos.x + 8) * 16 + pos.z + 4;
                    }
                }
                view.settle();
            }
        }
        return count;
    };
    const auto before = run(false), after = run(true);
    if (before.rankings != observers * ticks || after.rankings != observers
        || before.visits != observers * ticks * visible || after.visits != before.visits / 5
        || before.checks != after.visits || before.checks != after.checks || before.checksum != after.checksum) {
        throw std::runtime_error("Frame selection or periodic validation changed during steady refresh");
    }
    std::cout << "Frame steady (32 observers x 128 tracked, 1000 ticks): rankings " << before.rankings << " -> "
              << after.rankings << ", selected visits " << before.visits << " -> " << after.visits
              << ", simulated validation checks " << after.checks << " (unchanged)\n";

    frame::Selection moving;
    const auto       selectMoving = [&](std::size_t tick, bool borrow) {
        const Point   feet{static_cast<float>(tick % 64) / 8 - 4, 64, 0};
        const auto    ranked    = moving.rebuild(feet, tick, frames, retire, ready);
        const auto    positions = moving.positions();
        std::uint64_t checksum  = 0;
        for (std::size_t i = 0; i < positions.size(); ++i) {
            const auto& row = borrow ? *ranked[i] : frames.at(positions[i]);
            checksum        = checksum * 31 + row.id;
        }
        return checksum;
    };
    compare(
        "Frame movement (map relookup vs same-tick rows, 128 tracked)",
        8000,
        [&](std::size_t tick) { return selectMoving(tick, false); },
        [&](std::size_t tick) { return selectMoving(tick, true); });
}

static void wear() {
    using Client = WearClient<int>;
    std::array<ActiveWear<int>, 64>                            owners;
    std::array<Client, 32>                                     viewers;
    std::unordered_map<int, std::unordered_set<std::uint64_t>> visibility;
    std::mutex                                                 mutex;
    constexpr float                                            radiusSquared = 24 * 24;
    const auto                                                 skin = std::make_shared<const std::string>("skin");
    for (std::size_t i = 0; i < owners.size(); ++i) {
        const auto  id = 100 + (i * 17) % owners.size();
        const Point feet{static_cast<float>(i % 9), 64, static_cast<float>(i % 13)};
        owners[i] = {{id, static_cast<int>(i), 0, feet}, {id, {feet, 0, 0}, skin}};
    }
    for (std::size_t i = 0; i < viewers.size(); ++i) {
        auto& viewer = viewers[i];
        viewer       = {200 + i, static_cast<int>(i), 0, {0, 64, static_cast<float>(i % 12)}};
        for (const auto& candidate : owners) {
            if ((candidate.client.id + viewer.id) % 3 == 0) {
                visibility[viewer.address].insert(candidate.client.id);
            }
        }
    }
    const auto oldSelection = [&](const Client& viewer) {
        std::map<std::uint64_t, const WearTarget*> result;
        for (const auto& [owner, target] : owners) {
            if (owner.id == viewer.id || owner.address == viewer.address || owner.dimension != viewer.dimension
                || distanceSquared(viewer.feet, owner.feet) > radiusSquared) {
                continue;
            }
            const bool sees = [&] {
                const std::scoped_lock lock(mutex);
                const auto             it = visibility.find(viewer.address);
                return it != visibility.end() && it->second.contains(owner.id);
            }();
            if (sees) {
                result.emplace(owner.id, &target);
                if (result.size() == WearTargets::Capacity) {
                    break;
                }
            }
        }
        return result;
    };
    const auto newSelection = [&](const Client& viewer) {
        const std::scoped_lock lock(mutex);
        const auto             it = visibility.find(viewer.address);
        return it == visibility.end() ? WearTargets{}
                                      : selectWearTargets<int>(viewer, owners, radiusSquared, it->second);
    };
    for (const auto& viewer : viewers) {
        const auto old     = oldSelection(viewer);
        const auto current = newSelection(viewer);
        if (!std::ranges::equal(
                old, current.entries(), {}, [](const auto& row) { return row.first; }, &WearTargets::Entry::first)) {
            throw std::runtime_error("Wear selection differs from the per-candidate locking baseline");
        }
    }
    const auto checksum = [](const auto& targets) {
        std::uint64_t result = 0;
        for (const auto& [owner, target] : targets) {
            result = result * 31 + owner + target->revision;
        }
        return result;
    };
    compare(
        "Wear (32 observers, 64 wearers, uncontended)",
        60000,
        [&](std::size_t i) { return checksum(oldSelection(viewers[i % viewers.size()])); },
        [&](std::size_t i) {
            const auto selection = newSelection(viewers[i % viewers.size()]);
            return checksum(selection.entries());
        });
}

static void wearDimensionCounts() {
    constexpr int                     dimensions = 6, perDimension = 6, observers = 48;
    constexpr float                   radiusSquared = 24 * 24;
    const Point                       feet{0, 64, 0};
    std::vector<ActiveWear<int>>      all;
    WearSources<int>                  grouped;
    const auto                        skin = std::make_shared<const std::string>("skin");
    std::unordered_set<std::uint64_t> known;
    for (int row = 0; row < perDimension; ++row) {
        for (int dim = 0; dim < dimensions; ++dim) {
            const auto            id = static_cast<std::uint64_t>(1 + row * dimensions + dim);
            const ActiveWear<int> owner{{id, 1, dim, feet}, {id, {feet, 0, 0}, skin}};
            known.insert(id);
            all.push_back(owner);
            grouped.add(owner);
        }
    }
    std::size_t before = 0, after = 0;
    for (int i = 0; i < observers; ++i) {
        const WearClient<int> viewer{100 + static_cast<std::uint64_t>(i), 2, i % dimensions, feet};
        const auto            local    = grouped.inDimension(viewer.dimension);
        const auto            baseline = selectWearTargets<int>(viewer, all, radiusSquared, known);
        const auto            selected = selectWearTargets(viewer, local, radiusSquared, known);
        using Entry                    = WearTargets::Entry;
        if (baseline.entries().size() != perDimension || baseline.full() || selected.full()
            || !std::ranges::equal(baseline.entries(), selected.entries(), {}, &Entry::first, &Entry::first)) {
            throw std::runtime_error("Dimension buckets changed wear selection or the scan budget");
        }
        before += all.size(); // Below the render cap, both selectors inspect all supplied candidates.
        after += local.size();
    }
    if (before != observers * dimensions * perDimension || after != observers * perDimension) {
        throw std::runtime_error("Unexpected wear candidate count");
    }
    std::cout << "Wear candidate visits (48 observers, 36 wearers in 6 dimensions): " << before << " -> " << after
              << '\n';
}

// Match the call boundary of the production (separately compiled) animated method.
[[clang::noinline]] static std::shared_ptr<const std::string>
validateWarmSkin(SkinCache& cache, const Store& store, std::string_view key) {
    if (!canAnimateSkin(key)) {
        return {};
    }
    auto visual = cache.get(store, key, false);
    if (const auto* classic = std::get_if<ClassicVisual>(visual.get())) {
        return {std::move(visual), &classic->wire};
    }
    if (const auto* persona = std::get_if<PersonaVisual>(visual.get())) {
        return {std::move(visual), &persona->wire};
    }
    return {};
}

static void warmSkin() {
    Store                       store(":memory:");
    SkinCache                   cache;
    std::array<std::string, 24> keys;
    for (std::size_t i = 0; i < keys.size(); ++i) {
        const auto skin = *makeTexture(std::string(64 * 64 * 4, static_cast<char>(i)), false);
        store.saveClassic(skin);
        keys[i] = skin.key;
        if (!cache.animated(store, keys[i])) {
            throw std::runtime_error("Expected cached classic skin");
        }
    }
    const auto sample = [](const std::shared_ptr<const std::string>& skin) -> std::uint64_t {
        return skin && !skin->empty() ? skin->size() + static_cast<unsigned char>(skin->front()) : 0;
    };
    compare(
        "Warm classic skin lookup (24 cached keys)",
        250000,
        [&](std::size_t i) { return sample(validateWarmSkin(cache, store, keys[i % keys.size()])); },
        [&](std::size_t i) { return sample(cache.animated(store, keys[i % keys.size()])); });
}

static void capturedSkin() {
    Store             store(":memory:");
    const std::string pixels(128 * 128 * 4, 's');
    const auto        expected = classicSkinKey(pixels, true);
    store.saveClassic(*captureTexture(pixels, 128, 128, 4, true));
    const auto verify = [&](const std::string& key) {
        if (key != expected) {
            throw std::runtime_error("Captured skin identity changed");
        }
        return key.size();
    };
    compare(
        "Online Bedrock capture + SQLite save (128x128, warm)",
        1000,
        [&](std::size_t) {
            const auto texture = captureTexture(pixels, 128, 128, 4, true);
            store.saveClassic(*texture);
            return verify(texture->key);
        },
        [&](std::size_t) { return verify(store.saveClassic(*inspectTexture(pixels, 128, 128, 4, true))); },
        "head");
}

static void lookupWriteCounts() {
    // Count executed INSERTs, including ON CONFLICT no-ops, not just changed rows.
    static unsigned writes = 0;
    const auto      attach = +[](sqlite3* db, char**, const sqlite3_api_routines*) {
        return sqlite3_trace_v2(
            db,
            SQLITE_TRACE_STMT,
            [](unsigned, void*, void* stmt, void*) {
                const auto* sql = sqlite3_sql(static_cast<sqlite3_stmt*>(stmt));
                if (sql && std::string_view(sql).starts_with("INSERT INTO skins")) {
                    ++writes;
                }
                return 0;
            },
            nullptr);
    };
    const auto extension = reinterpret_cast<void (*)()>(attach);
    if (sqlite3_auto_extension(extension) != SQLITE_OK) {
        throw std::runtime_error("Could not attach the SQLite skin write counter");
    }
    Store store(":memory:");
    sqlite3_cancel_auto_extension(extension);
    SkinCache           skins;
    const LookupContext context{store, skins, messages::Language::English};
    constexpr unsigned  recipients = 128;
    const auto          run        = [&]<typename Worker>(std::string_view                                provider,
                                                          const std::vector<typename Worker::Completion>& ready) {
        std::array<std::string, recipients> keys;
        writes = 0;
        for (unsigned i = 0; i < recipients; ++i) {
            keys[i] = std::get<LookupHead>(context.prepare(*ready[i % ready.size()].result)).key;
        }
        const auto before              = writes;
        writes                         = 0;
        unsigned            deliveries = 0;
        LookupBatch<Worker> batch(ready);
        for (unsigned i = 0; i < recipients; ++i) {
            std::optional pending{ready[i % ready.size()].key};
            batch.deliver(pending, std::identity{}, context, [&](const auto&, const LookupOutcome& outcome) {
                if (std::get<LookupHead>(outcome).key != keys[i]) {
                    throw std::runtime_error("Shared lookup changed recipient identity");
                }
                ++deliveries;
            });
        }
        if (before != recipients || writes != ready.size() || deliveries != recipients) {
            throw std::runtime_error("Lookup write count or recipient mismatch");
        }
        std::cout << provider << " (" << deliveries << " recipients, distinct results: " << ready.size()
                  << "): SQLite skin INSERTs " << before << " -> " << writes << '\n';
    };
    std::vector<JavaCompletion>            java;
    std::vector<BedrockWorker::Completion> bedrock;
    for (int i = 0; i < 8; ++i) {
        const auto name = "fixture" + std::to_string(i);
        const auto fill = static_cast<char>('a' + i);
        java.push_back(
            {JavaKey{JavaSource::Player, name},
             std::make_shared<const JavaResult>(JavaSkin{name, *makeTexture(std::string(64 * 64 * 4, fill), false)})});
        bedrock.push_back(
            {name, std::make_shared<const BedrockResult>(HeadModel{"{}", std::string(kModelRgbaSize, fill)})});
        if (i == 0 || i == 7) {
            run.operator()<JavaWorker>("Java", java);
            run.operator()<BedrockWorker>("Offline Bedrock", bedrock);
        }
    }
}

static void worldQueryCounts() {
    constexpr unsigned observers = 32, blocks = 16;
    const std::string  key = "lsk1:c:" + std::string(64, 'a');
    struct Counts {
        unsigned ground = 0, frames = 0;
    };
    const auto run = [&](BlockRoundCache& cache) {
        Counts     count;
        const auto probe = [&](BlockPos pos) {
            if (pos.z == 0) {
                ++count.ground;
                return BlockSnapshot{BlockKind::Head};
            }
            ++count.frames;
            return BlockSnapshot::frame(false, 2, key);
        };
        const auto isHead = [](const BlockSnapshot& state) { return state.kind == BlockKind::Head; };
        const auto frame  = [&](const BlockSnapshot& state) { return state.inspectFrame(false, key).face; };
        for (unsigned observer = 0; observer < observers; ++observer) {
            for (int x = 0; x < blocks; ++x) {
                if (!cache.read(0, {x, 64, 0}, probe, isHead) || cache.read(0, {x, 64, 1}, probe, frame) != 2) {
                    throw std::runtime_error("World state changed between equivalent observations");
                }
            }
        }
        return count;
    };

    BlockRoundCache uncached, shared;
    const auto      before = run(uncached);
    const auto      round  = shared.beginRound();
    const auto      after  = run(shared);
    if (before.ground != observers * blocks || before.frames != observers * blocks || after.ground != blocks
        || after.frames != blocks) {
        throw std::runtime_error("Unexpected scene snapshot read count");
    }
    std::cout << "World snapshot probes (32 observers, 16 ground + 16 frame blocks): ground " << before.ground << " -> "
              << after.ground << ", frames " << before.frames << " -> " << after.frames << '\n';
}

static void placementQueryCounts() {
    // Count real commits, not calls to a batch API. The hook is confined to this benchmark's connections.
    static unsigned commits = 0;
    const auto      attach  = +[](sqlite3* db, char**, const sqlite3_api_routines*) {
        sqlite3_commit_hook(
            db,
            [](void*) {
                ++commits;
                return 0;
            },
            nullptr);
        return SQLITE_OK;
    };
    const auto extension = reinterpret_cast<void (*)()>(attach);
    if (sqlite3_auto_extension(extension) != SQLITE_OK) {
        throw std::runtime_error("Could not attach the SQLite commit counter");
    }
    constexpr int     chunks = 4, blocks = 64;
    const std::string dimension = "world:Overworld";
    const auto        texture   = *makeTexture(std::string(64 * 64 * 4, '\0'), false);
    const Head        head{texture.key, {0, 0, 0}};
    struct Rows {
        Store    db{":memory:"};
        unsigned existenceReads = 0;

        void writeHeads(std::string_view dim, std::span<const HeadEdit> edits) { db.writeHeads(dim, edits); }
        bool hasHeads(std::string_view dim, ChunkPos chunk) {
            ++existenceReads;
            return db.hasHeads(dim, chunk);
        }
    };
    const auto run = [&](bool batch) {
        Rows rows;
        rows.db.saveClassic(texture);
        ChunkCache            index;
        HeadChanges           pending;
        std::vector<BlockPos> positions;
        for (int cx = -2; cx < chunks - 2; ++cx) {
            index.load(dimension, {cx, 0});
            for (int i = 0; i < blocks; ++i) {
                const BlockPos pos{cx * 16 + i % 8, 64, i / 8};
                rows.db.setHead(dimension, pos, head);
                positions.push_back(pos);
                if (batch) {
                    pending.set(0, pos, false);
                }
            }
        }
        commits                = 0;
        unsigned   chunkProbes = 0;
        const auto read        = [&](BlockPos) {
            ++chunkProbes;
            return BlockKind::Other;
        };
        if (batch) {
            if (!pending.commitDimension(0, dimension, read, rows, index)) {
                throw std::runtime_error("Unexpected change during the placement benchmark");
            }
        } else {
            for (const auto pos : positions) {
                const auto chunk = chunkPosition(pos);
                if (read(pos) != BlockKind::Unloaded && read(pos) != BlockKind::Head
                    && index.contains(dimension, chunk)) {
                    rows.db.eraseHead(dimension, pos);
                    if (rows.hasHeads(dimension, chunk)) {
                        index.invalidate(dimension, chunk);
                    } else {
                        index.unload(dimension, chunk);
                    }
                }
            }
        }
        if (!rows.db.occupiedChunks().empty() || !pending.empty()) {
            throw std::runtime_error("Expected all placements to be removed");
        }
        return std::tuple{chunkProbes, rows.existenceReads, commits};
    };

    const auto [oldChunk, oldSql, oldCommits] = run(false);
    const auto [newChunk, newSql, newCommits] = run(true);
    sqlite3_cancel_auto_extension(extension);
    if (oldChunk != 2 * chunks * blocks || oldSql != chunks * blocks || newChunk != chunks * blocks || newSql != chunks
        || oldCommits != chunks * blocks || newCommits != chunks) {
        throw std::runtime_error("Unexpected placement query count");
    }
    std::cout << "Remove 256 heads across 4 chunks: chunk probes " << oldChunk << " -> " << newChunk
              << ", SQLite occupancy SELECTs " << oldSql << " -> " << newSql << ", commits " << oldCommits << " -> "
              << newCommits << '\n';
}

} // namespace leviskull::benchmarks

int main() {
    try {
        leviskull::benchmarks::ground();
        leviskull::benchmarks::idleStands();
        leviskull::benchmarks::activeStands();
        leviskull::benchmarks::activeFrames();
        leviskull::benchmarks::stressDisplays();
        leviskull::benchmarks::wear();
        leviskull::benchmarks::wearDimensionCounts();
        leviskull::benchmarks::warmSkin();
        leviskull::benchmarks::capturedSkin();
        leviskull::benchmarks::lookupWriteCounts();
        leviskull::benchmarks::placementQueryCounts();
        leviskull::benchmarks::worldQueryCounts();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
