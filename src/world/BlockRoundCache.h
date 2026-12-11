#pragma once

#include "Head.h"
#include "appearance/SkinKey.h"

#include <algorithm>
#include <optional>
#include <unordered_map>
#include <utility>

namespace leviskull {

enum class BlockKind : std::uint8_t { Unloaded, Other, Head, Frame, GlowFrame };

struct FrameInspection {
    bool               loaded;
    bool               matchingItem;
    std::optional<int> face;
};

// Owns the bounded key; no view into native chunk, block actor or NBT storage survives the read.
struct BlockSnapshot {
    BlockKind                      kind = BlockKind::Unloaded;
    int                            face = -1;
    std::array<char, kSkinKeySize> frameKey{};

    [[nodiscard]] static BlockSnapshot frame(bool glow, int face, std::string_view key) noexcept {
        BlockSnapshot state{glow ? BlockKind::GlowFrame : BlockKind::Frame, face};
        if (canAnimateSkin(key)) {
            std::ranges::copy(key, state.frameKey.begin());
        }
        return state;
    }

    [[nodiscard]] bool agreesWithFrame(bool glow, std::string_view key) const noexcept {
        const auto observed =
            frameKey.front() ? std::string_view(frameKey.data(), frameKey.size()) : std::string_view{};
        return kind == (glow ? BlockKind::GlowFrame : BlockKind::Frame) && observed == key;
    }

    [[nodiscard]] FrameInspection inspectFrame(bool glow, std::string_view key) const noexcept {
        const bool matches = !key.empty() && agreesWithFrame(glow, key);
        return {kind != BlockKind::Unloaded, matches, matches && face >= 0 ? std::optional{face} : std::nullopt};
    }
};

// Single logical thread. A read outside a refresh round always goes directly to the world.
class BlockRoundCache {
public:
    explicit BlockRoundCache(std::size_t limit = 8192) : mLimit(limit) {}
    BlockRoundCache(const BlockRoundCache&)            = delete;
    BlockRoundCache& operator=(const BlockRoundCache&) = delete;

    class Round {
    public:
        Round(const Round&)            = delete;
        Round& operator=(const Round&) = delete;
        ~Round() { mCache.mActive = mNested; }

    private:
        friend class BlockRoundCache;
        explicit Round(BlockRoundCache& cache) noexcept : mCache(cache), mNested(std::exchange(cache.mActive, true)) {
            if (!mNested) {
                cache.invalidateAll();
            }
        }

        BlockRoundCache& mCache;
        bool             mNested;
    };

    [[nodiscard]] Round beginRound() noexcept { return Round(*this); }

    void invalidate(int dimension, BlockPos pos) noexcept {
        if (mActive) {
            ++mMutation;
            mEntries.erase({dimension, pos});
        }
    }

    void noteFrameUpdate(int dimension, BlockPos pos, bool glow, std::string_view key) noexcept {
        if (!mActive) {
            return;
        }
        const auto entry = mEntries.find({dimension, pos});
        if (entry == mEntries.end() || entry->second.round != mRound) {
            return;
        }
        // Packets can disprove a cached observation, but only native reads can populate it.
        if (!entry->second.snapshot.agreesWithFrame(glow, key)) {
            ++mMutation;
            mEntries.erase(entry);
        }
    }

    void invalidateAll() noexcept {
        if (++mRound == 0) {
            mEntries.clear();
            mRound       = 1;
            mPrunedRound = 0;
        }
    }

    void clear() noexcept {
        ++mMutation;
        mEntries.clear();
    }

    template <typename Probe, typename Inspect>
    [[nodiscard]] auto read(int dimension, BlockPos pos, const Probe& probe, const Inspect& inspect) {
        if (!mActive || !mLimit) {
            return inspect(probe(pos));
        }
        const Key  key{dimension, pos};
        const auto found = mEntries.find(key);
        if (found != mEntries.end() && found->second.round == mRound) {
            return inspect(found->second.snapshot);
        }

        const auto round    = mRound;
        const auto mutation = mMutation;
        const auto state    = probe(pos);
        if (round != mRound || mutation != mMutation) {
            return inspect(BlockSnapshot{}); // A reentrant change invalidated the in-flight observation.
        }
        if (const auto current = mEntries.find(key); current != mEntries.end()) {
            current->second = {mRound, state};
        } else {
            // Reuse the allocations of positions seen in consecutive rounds. On pressure,
            // remove cold keys once this round; excess distinct positions are read uncached.
            if (mEntries.size() >= mLimit && mPrunedRound != mRound) {
                std::erase_if(mEntries, [&](const auto& entry) { return entry.second.round != mRound; });
                mPrunedRound = mRound;
            }
            if (mEntries.size() < mLimit) {
                mEntries.emplace(key, Entry{mRound, state});
            }
        }
        return inspect(state);
    }

private:
    struct Key {
        int      dimension;
        BlockPos pos;
        bool     operator==(const Key&) const = default;
    };

    struct Hash {
        std::size_t operator()(const Key& key) const noexcept {
            const auto pack = [](int a, int b) {
                return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(a)) << 32)
                       | static_cast<std::uint32_t>(b);
            };
            const auto mix = [](std::uint64_t bits) {
                bits = (bits ^ (bits >> 30)) * 0xbf58476d1ce4e5b9ULL;
                bits = (bits ^ (bits >> 27)) * 0x94d049bb133111ebULL;
                return bits ^ (bits >> 31);
            };
            return static_cast<std::size_t>(mix(pack(key.pos.x, key.pos.z))
                                            ^ mix(pack(key.pos.y, key.dimension) + 0x9e3779b97f4a7c15ULL));
        }
    };

    struct Entry {
        std::uint64_t round;
        BlockSnapshot snapshot;
    };

    std::unordered_map<Key, Entry, Hash> mEntries;
    const std::size_t                    mLimit;
    std::uint64_t                        mRound       = 0;
    std::uint64_t                        mPrunedRound = 0;
    std::uint64_t                        mMutation    = 0;
    bool                                 mActive      = false;
};

} // namespace leviskull
