#include "storage/Store.h"
#include "world/BlockRoundCache.h"
#include "world/ChunkCache.h"
#include "world/HeadChanges.h"

#include <map>
#include <stdexcept>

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

        void setHead(std::string_view dim, BlockPos pos, const Head& value) {
            if (failInsert) {
                throw std::runtime_error("injected placement failure");
            }
            db.setHead(dim, pos, value);
        }
        void eraseHead(std::string_view dim, BlockPos pos) { db.eraseHead(dim, pos); }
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
    pending.commitDimension(0, overworld, probe, rows, index);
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
        pending.commitDimension(1, nether, probe, rows, index);
    } catch (const std::runtime_error&) {
        failed = true;
    }
    require(failed && !pending.empty() && index.contains(nether, west), "an occupancy failure keeps the group queued");
    rows.fail = false;
    pending.set(1, westA, true); // A newer intent must not forget that a previous erase committed.
    pending.commitDimension(1, nether, [](BlockPos) { return BlockKind::Unloaded; }, rows, index);
    require(pending.empty() && !index.contains(nether, west) && rows.existenceReads[west] == 3,
            "the index still reconciles after a committed erase when the world unloads before retry");

    const auto empty  = chunkPosition(absent);
    const auto isHead = [](BlockPos) { return BlockKind::Head; };
    pending.set(0, absent, true, head);
    rows.failInsert = true;
    failed          = false;
    try {
        pending.commitDimension(0, overworld, isHead, rows, index);
    } catch (const std::runtime_error&) {
        failed = true;
    }
    require(failed && !pending.empty() && !index.contains(overworld, empty) && !store.hasHeads(overworld, empty),
            "a failed placement does not leave a phantom occupied chunk");
    rows.failInsert = false;
    pending.commitDimension(0, overworld, isHead, rows, index);
    require(pending.empty() && index.contains(overworld, empty) && store.hasHeads(overworld, empty)
                && !rows.existenceReads.contains(empty),
            "a successful placement retry indexes its chunk without an occupancy query");
}

} // namespace leviskull::tests
