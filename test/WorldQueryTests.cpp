#include "storage/Store.h"
#include "world/BlockRoundCache.h"
#include "world/ChunkCache.h"
#include "world/HeadChanges.h"

#include <algorithm>
#include <map>
#include <span>
#include <stdexcept>
#include <vector>

namespace leviskull::tests {

static void require(bool pass, std::string_view message) {
    if (!pass) {
        throw std::runtime_error(std::string(message));
    }
}

void testBlockRoundCache() {
    constexpr BlockPos head{-2, -30, 0}, frame{-3, -30, 0};
    const std::string  key   = "lsk1:c:" + std::string(64, 'a');
    const std::string  newer = "lsk1:p:" + std::string(64, 'b');
    using Location           = std::pair<int, BlockPos>;
    std::map<Location, BlockSnapshot> world{
        {{0, head}, {BlockKind::Head}},
        {{1, head}, {BlockKind::Other}},
        {{0, frame}, BlockSnapshot::frame(false, 2, key)},
    };
    std::map<Location, unsigned> reads;
    BlockRoundCache              cache;
    const auto                   read = [&](int dim, BlockPos pos, auto inspect) {
        return cache.read(
            dim,
            pos,
            [&](BlockPos at) {
                ++reads[{dim, at}];
                return world.at({dim, at});
            },
            inspect);
    };
    const auto kind   = [](const BlockSnapshot& state) { return state.kind; };
    const auto normal = [&](const BlockSnapshot& state) { return state.inspectFrame(false, key); };
    const auto glow   = [&](const BlockSnapshot& state) { return state.inspectFrame(true, newer); };
    {
        const auto round = cache.beginRound();
        require(read(0, head, kind) == BlockKind::Head && read(0, head, kind) == BlockKind::Head
                    && reads[{0, head}] == 1,
                "ground observers share one world read");
        require(read(0, frame, normal).face == 2 && !read(0, frame, glow).matchingItem
                    && read(0, frame, kind) == BlockKind::Frame && reads[{0, frame}] == 1,
                "frame and ground inspect the same snapshot; a different item or glow does not match");
        require(read(1, head, kind) == BlockKind::Other && reads[{1, head}] == 1, "dimension is part of the key");
        world[{0, head}] = {};
        cache.invalidate(0, head);
        require(read(0, head, kind) == BlockKind::Unloaded && read(0, head, kind) == BlockKind::Unloaded
                    && reads[{0, head}] == 2 && read(1, head, kind) == BlockKind::Other && reads[{1, head}] == 1,
                "a block change invalidates only its own dimension and position; unloaded remains distinct");

        cache.noteFrameUpdate(0, frame, false, key);
        require(read(0, frame, normal).face == 2 && reads[{0, frame}] == 1,
                "identical recipient updates do not evict a shared observation");
        world[{0, frame}] = BlockSnapshot::frame(true, 5, newer);
        cache.noteFrameUpdate(0, frame, true, newer);
        require(!read(0, frame, normal).face && read(0, frame, glow).face == 5 && reads[{0, frame}] == 2,
                "a changed frame item or frame kind is re-read before hiding the vanilla item");
        cache.noteFrameUpdate(0, frame, true, {});
        require(read(0, frame, glow).face == 5 && reads[{0, frame}] == 3,
                "a packet is not authoritative enough to create a snapshot");
        world[{0, frame}] = BlockSnapshot{BlockKind::Other};
        cache.invalidate(0, frame);
        require(!read(0, frame, glow).matchingItem && reads[{0, frame}] == 4,
                "a block event between validation and masking prevents using the old frame");
    }

    world[{0, head}] = BlockSnapshot{BlockKind::Head};
    {
        const auto next = cache.beginRound();
        require(read(0, head, kind) == BlockKind::Head && reads[{0, head}] == 3,
                "unloaded or changed blocks are sampled again next round");
        cache.invalidateAll();
        require(read(0, head, kind) == BlockKind::Head && reads[{0, head}] == 4,
                "a whole-round invalidation drops prior snapshots");
    }
    require(read(0, head, kind) == BlockKind::Head && read(0, head, kind) == BlockKind::Head && reads[{0, head}] == 6,
            "direct observations outside refresh never reuse a previous round");

    {
        const auto round       = cache.beginRound();
        const auto interrupted = cache.read(
            0,
            head,
            [&](BlockPos at) {
                const auto old = world.at({0, at});
                world[{0, at}] = BlockSnapshot{BlockKind::Other};
                cache.invalidate(0, at);
                return old;
            },
            kind);
        require(interrupted == BlockKind::Unloaded && read(0, head, kind) == BlockKind::Other && reads[{0, head}] == 7,
                "an interrupted read cannot return or repopulate an invalidated snapshot");
    }

    BlockRoundCache bounded(1);
    unsigned        overflowReads = 0;
    const auto      sample        = [&](BlockPos at) {
        return bounded.read(
            0,
            at,
            [&](BlockPos) {
                ++overflowReads;
                return BlockSnapshot{BlockKind::Head};
            },
            kind);
    };
    {
        const auto round = bounded.beginRound();
        require(sample(head) == BlockKind::Head && sample(frame) == BlockKind::Head && sample(frame) == BlockKind::Head
                    && sample(head) == BlockKind::Head && overflowReads == 3,
                "capacity pressure bypasses new locations without evicting a hot snapshot");
    }
    {
        const auto round = bounded.beginRound();
        require(sample(frame) == BlockKind::Head && sample(frame) == BlockKind::Head && overflowReads == 4,
                "stale entries make space for the next round's locations");
    }
}

void testNearbyPruning() {
    const std::string              dimension = "world:Overworld";
    const Head                     head{"skin", {0, 0, 0}};
    std::map<ChunkPos, ChunkHeads> rows;
    ChunkCache                     cache;
    for (int x = -40; x <= 40; x += 4) {
        for (int z = -40; z <= 40; z += 5) {
            const BlockPos pos{x, 64 + (x + z) % 9, z};
            const auto     chunk = chunkPosition(pos);
            cache.load(dimension, chunk);
            rows[chunk].emplace_back(pos, head);
        }
    }
    const auto load    = [&](ChunkPos chunk) { return rows.at(chunk); };
    const auto visible = [](BlockPos pos) { return (pos.x + pos.z) % 3 == 0; };
    for (const Point center : {Point{-16.5F, 66, -1}, Point{0, 64, 0}, Point{15.75F, 63, 16.25F}, Point{8, 90, 8}}) {
        for (const int radius : {0, 7, 24, 48}) {
            std::vector<std::pair<double, BlockPos>> ranked;
            for (const auto& [chunk, placements] : rows) {
                for (const auto& [pos, value] : placements) {
                    const double x = pos.x - center.x, y = pos.y - center.y, z = pos.z - center.z;
                    const double distance = x * x + y * y + z * z;
                    if (distance <= radius * radius) {
                        ranked.emplace_back(distance, pos);
                    }
                }
            }
            std::ranges::sort(ranked);
            for (const unsigned limit : {0, 1, 7, 16, 32}) {
                std::vector<BlockPos> expected;
                std::size_t           checked = 0;
                for (const auto& [distance, pos] : ranked) {
                    if (expected.size() >= limit || expected.size() >= NearbyHeads::Capacity) {
                        break;
                    }
                    ++checked;
                    if (visible(pos)) {
                        expected.push_back(pos);
                    }
                }
                std::size_t probes = 0;
                const auto  result =
                    cache.nearby(dimension, center, radius, limit, load, [&](BlockPos pos, const Head&) {
                        require(probes < checked && pos == ranked[probes].second,
                                "probe in exact distance and block order");
                        ++probes;
                        return visible(pos);
                    });
                require(probes == checked
                            && std::ranges::equal(
                                result.entries(), expected, {}, [](const auto* row) { return row->first; }),
                        "pruning must match an exhaustive 3D sort even when near blocks are stale");
            }
        }
    }

    cache.clear();
    cache.load(dimension, {0, 0});
    cache.load(dimension, {-1, 0});
    cache.load(dimension, {1, 1});
    std::vector<ChunkPos> reads;
    const auto            scan = [&](bool firstVisible) {
        return cache.nearby(
            dimension,
            {0, 64, 0},
            20,
            1,
            [&](ChunkPos chunk) {
                reads.push_back(chunk);
                return ChunkHeads{{{chunk.x == 0 ? 0 : -1, 64, 0}, head}};
            },
            [&](BlockPos pos, const Head&) { return pos.x != 0 || firstVisible; });
    };
    require(scan(true).find({0, 64, 0}) && reads == std::vector<ChunkPos>{{0, 0}},
            "a full view does not load farther occupied chunks");
    require(scan(false).find({-1, 64, 0}) && reads == std::vector<ChunkPos>{{0, 0}, {-1, 0}},
            "stale near blocks open the next chunk without reloading warm rows");
    const auto all = cache.nearby(
        dimension,
        {0, 64, 0},
        20,
        16,
        [](ChunkPos) -> ChunkHeads { throw std::runtime_error("corner outside the sphere should not be read"); },
        [](BlockPos, const Head&) { return true; });
    require(all.size() == 2, "corners outside the sphere cannot supply a candidate");
}

void testHeadChangeBatch() {
    const std::string  overworld = "world:Overworld", nether = "world:Nether";
    constexpr BlockPos westA{-16, 64, 0}, westB{-15, 64, 0}, westC{-1, 64, 0};
    constexpr BlockPos oldItem{0, 64, 0}, newItem{1, 64, 0};
    constexpr BlockPos removed{0, 64, 16}, unloaded{1, 64, 16}, stillHead{2, 64, 16};
    constexpr BlockPos absent{64, 64, 0};
    constexpr auto     west = chunkPosition(westA), middle = chunkPosition(oldItem), north = chunkPosition(removed);
    Store              store(":memory:");
    const auto         texture = *makeTexture(std::string(64 * 64 * 4, '\0'), false);
    const Head         head{texture.key, {0, 0, 0}};
    store.saveClassic(texture);
    for (const auto pos : {westA, westB, westC, oldItem, removed, unloaded, stillHead}) {
        store.setHead(overworld, pos, head);
    }
    store.setHead(nether, westA, head);

    struct MeasuredRows {
        Store&                       db;
        std::map<ChunkPos, unsigned> existenceReads;
        bool                         fail       = false;
        bool                         failInsert = false;

        void writeHeads(std::string_view dim, std::span<const HeadEdit> edits) {
            if (failInsert) {
                throw std::runtime_error("injected placement failure");
            }
            db.writeHeads(dim, edits);
        }
        bool hasHeads(std::string_view dim, ChunkPos chunk) {
            ++existenceReads[chunk];
            if (fail) {
                throw std::runtime_error("injected occupancy read failure");
            }
            return db.hasHeads(dim, chunk);
        }
    } rows{store};
    ChunkCache index;
    for (const auto& [dim, chunk] : store.occupiedChunks()) {
        index.load(dim, chunk);
    }
    const auto nearby = [&] {
        return index.nearby(
            overworld,
            {0, 64, 0},
            22,
            16,
            [&](ChunkPos chunk) { return store.loadChunk(overworld, chunk); },
            [](BlockPos, const Head&) { return true; });
    };
    require(nearby().size() == 7, "warm all original placement rows");

    HeadChanges pending;
    pending.set(0, westA, true, head);
    pending.set(0, westA, false);
    pending.set(0, westB, false);
    pending.set(0, westC, false);
    pending.set(0, oldItem, true); // A vanilla head replacing a custom head.
    pending.set(0, newItem, true, head);
    pending.set(0, removed, false);
    pending.set(0, unloaded, false);
    pending.set(0, stillHead, false);
    pending.set(0, absent, false);
    pending.set(1, westA, false);
    std::map<BlockPos, unsigned> reads;
    const auto                   probe = [&](BlockPos pos) {
        ++reads[pos];
        if (pos == unloaded) {
            return BlockKind::Unloaded;
        }
        return pos == oldItem || pos == newItem || pos == stillHead ? BlockKind::Head : BlockKind::Other;
    };
    require(pending.commitDimension(0, overworld, probe, rows, index), "overworld batch completed");
    require(reads.size() == 9 && std::ranges::all_of(reads, [](const auto& entry) { return entry.second == 1; }),
            "only the final intent is checked, once per position");
    require(rows.existenceReads == std::map<ChunkPos, unsigned>{{west, 1}, {north, 1}},
            "one real SQLite occupancy read per delete-only chunk and none if a placement survives");
    const auto result = nearby();
    require(!index.contains(overworld, west) && index.contains(overworld, middle) && index.contains(overworld, north)
                && result.size() == 3 && result.find(newItem) && result.find(unloaded) && result.find(stillHead),
            "empty chunk is removed; mixed edits invalidate warm rows; unloaded or mismatched checks never erase");
    require(!pending.empty() && store.hasHeads(nether, west), "a second dimension's batch stays independent");

    rows.fail   = true;
    bool failed = false;
    try {
        (void)pending.commitDimension(1, nether, probe, rows, index);
    } catch (const std::runtime_error&) {
        failed = true;
    }
    require(failed && !pending.empty() && index.contains(nether, west), "an occupancy failure keeps the group queued");
    rows.fail = false;
    pending.set(1, westA, true); // A newer intent must not forget that a previous erase committed.
    require(pending.commitDimension(
                1, nether, [](BlockPos) { return BlockKind::Unloaded; }, rows, index),
            "retry reconciled the nether batch");
    require(pending.empty() && !index.contains(nether, west) && rows.existenceReads[west] == 3,
            "the index still reconciles after a committed erase when the world unloads before retry");

    const auto empty  = chunkPosition(absent);
    const auto isHead = [](BlockPos) { return BlockKind::Head; };
    pending.set(0, absent, true, head);
    rows.failInsert = true;
    failed          = false;
    try {
        (void)pending.commitDimension(0, overworld, isHead, rows, index);
    } catch (const std::runtime_error&) {
        failed = true;
    }
    require(failed && !pending.empty() && !index.contains(overworld, empty) && !store.hasHeads(overworld, empty),
            "a failed placement does not leave a phantom occupied chunk");
    rows.failInsert = false;
    require(pending.commitDimension(0, overworld, isHead, rows, index), "placement retry completed");
    require(pending.empty() && index.contains(overworld, empty) && store.hasHeads(overworld, empty)
                && !rows.existenceReads.contains(empty),
            "a successful placement retry indexes its chunk without an occupancy query");
}

void testHeadTransaction() {
    const std::string  dimension = "world:Overworld";
    const auto         texture   = *makeTexture(std::string(64 * 64 * 4, '\x11'), false);
    const auto         missing   = *makeTexture(std::string(64 * 64 * 4, '\x22'), false);
    const Head         head{texture.key, {0, 0, 0}}, other{missing.key, {90, 0, 0}};
    constexpr BlockPos oldPos{0, 64, 0}, first{1, 64, 0}, second{2, 64, 0};
    constexpr ChunkPos chunk{0, 0};
    Store              store(":memory:");
    store.saveClassic(texture);
    ChunkCache  index;
    HeadChanges pending;
    const auto  flush = [&] {
        require(pending.commitDimension(
                    0,
                    dimension,
                    [](BlockPos pos) { return pos.x == 0 ? BlockKind::Other : BlockKind::Head; },
                    store,
                    index),
                "stable world probes complete the group");
    };
    const auto fail = [&] {
        try {
            flush();
        } catch (const std::runtime_error& error) {
            require(std::string_view(error.what()).contains("FOREIGN KEY"), "a real SQLite constraint failed");
            return;
        }
        throw std::runtime_error("expected an invalid second placement to abort the chunk");
    };

    pending.set(0, first, true, head);
    pending.set(0, second, true, other);
    fail();
    require(!pending.empty() && !index.contains(dimension, chunk) && !store.hasHeads(dimension, chunk),
            "rollback removes both the provisional index and an earlier successful insert");

    store.setHead(dimension, oldPos, head);
    index.load(dimension, chunk);
    const auto nearby = [&] {
        return index.nearby(
            dimension,
            {0, 64, 0},
            8,
            16,
            [&](ChunkPos at) { return store.loadChunk(dimension, at); },
            [](BlockPos, const Head&) { return true; });
    };
    require(nearby().find(oldPos), "warm the original chunk before attempting mixed edits");
    pending.set(0, oldPos, false);
    fail();
    require(!pending.empty() && index.contains(dimension, chunk) && nearby().find(oldPos)
                && store.loadChunk(dimension, chunk) == ChunkHeads{{oldPos, head}},
            "a failed mixed batch restores deleted rows and keeps the last committed view");
    store.saveClassic(missing);
    flush();
    const auto result = nearby();
    require(pending.empty() && result.size() == 2 && result.find(first) && result.find(second)
                && *result.find(second) == other && !result.find(oldPos),
            "retry commits the entire group and invalidates warm rows");

    pending.set(0, first, true, other);
    pending.set(0, second, true, head);
    const auto replaceEarlier = [&](BlockPos pos) {
        if (pos == second) {
            pending.set(0, first, true); // Replaced by a vanilla head while reading the second block.
        }
        return BlockKind::Head;
    };
    require(!pending.commitDimension(0, dimension, replaceEarlier, store, index) && !pending.empty()
                && std::ranges::is_permutation(store.loadChunk(dimension, chunk),
                                               ChunkHeads{{first, head}, {second, other}}),
            "a reentrant replacement defers the group before using any borrowed edits");
    flush();
    require(pending.empty() && store.loadChunk(dimension, chunk) == ChunkHeads{{second, head}},
            "retry applies the newer intent instead of the discarded placement");
}

} // namespace leviskull::tests
