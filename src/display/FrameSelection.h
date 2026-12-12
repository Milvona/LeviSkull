#pragma once

#include "Wear.h"
#include "world/Head.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

namespace leviskull::frame {

// Per-viewer ranking only. No frame state, native references or borrowed map nodes survive a tick.
class Selection {
public:
    static constexpr std::size_t kMaxFrames = 128, kMaxVisible = 16;

    [[nodiscard]] static float distance(Point feet, BlockPos pos) noexcept {
        return distanceSquared(
            feet,
            {static_cast<float>(pos.x) + 0.5F, static_cast<float>(pos.y) + 0.5F, static_cast<float>(pos.z) + 0.5F});
    }

    [[nodiscard]] bool needsRanking(Point feet, std::uint64_t tick) const noexcept {
        return !mValid || feet.x != mFeet.x || feet.y != mFeet.y || feet.z != mFeet.z || tick >= mNextRetry;
    }
    [[nodiscard]] static constexpr bool verificationDue(std::uint64_t tick) noexcept { return tick % 5 == 0; }
    [[nodiscard]] static constexpr bool expired(std::uint64_t tick, std::uint64_t observedAt) noexcept {
        return tick - observedAt > 40;
    }
    [[nodiscard]] bool needsPrune(std::uint64_t tick) const noexcept { return mMayPrune && tick % kPrunePeriod == 0; }
    [[nodiscard]] bool needsVisit(std::uint64_t tick) const noexcept {
        return mCount && (!mSettled || verificationDue(tick));
    }
    [[nodiscard]] std::span<const BlockPos> positions() const noexcept { return {mPositions.data(), mCount}; }
    [[nodiscard]] std::size_t               lastScanned() const noexcept { return mLastScanned; }

    void invalidate() noexcept { mValid = false; }
    void wake() noexcept { mSettled = false; }
    void settle() noexcept { mSettled = true; }

    // Only needsVisit(tick) yields nodes for this pass. The persistent selection
    // owns positions, never nodes; settled reorders do not even touch the map.
    template <typename Entry, typename Retire, typename Ready>
    std::array<Entry*, kMaxVisible> rebuild(Point                      feet,
                                            std::uint64_t              tick,
                                            std::map<BlockPos, Entry>& frames,
                                            const Retire&              retire,
                                            const Ready&               chunkReady) {
        if (frames.size() > kMaxFrames) {
            invalidate();
            throw std::length_error("Frame selection exceeds the per-viewer limit");
        }
        const bool local = mValid && mStride > 0 && tick < mNextRetry
                           && (mMaintenance.empty() || tick % kPrunePeriod != 0)
                           && distanceSquared(feet, mAnchor) <= mStride * mStride;
        if (!local) {
            // A wider bound helps faster viewers but adds unnecessary candidates at walking speed.
            // Long jumps bypass indexing entirely. The chosen bound applies until the next full pass.
            const auto step = mValid ? distanceSquared(feet, mFeet) : 0.0F;
            mStride         = step <= kWalk * kWalk ? kWalk : (step <= kFast * kFast ? kFast : 0.0F);
            mAnchor         = feet;
        }
        invalidate(); // Interrupted selections must fall back to inspecting the authoritative map.
        auto ranked = local ? rerank(feet, tick, frames, retire) : collect(feet, tick, frames, retire, chunkReady);
        mFeet       = feet;
        mValid      = true;
        return ranked;
    }

    // After a short move either side of the radius boundary can be dormant. Do not
    // discard still-loaded candidates or consult the chunk for an eligible slot.
    template <typename Entry, typename Ready>
    void prune(std::uint64_t tick, std::map<BlockPos, Entry>& frames, const Ready& chunkReady) {
        bool pending = false;
        std::erase_if(mMaintenance, [&](BlockPos pos) {
            const auto it = frames.find(pos);
            if (it == frames.end()) {
                mStride = 0;
                return true;
            }
            if (tick >= it->second.retry_at && distance(mFeet, pos) <= kRadius * kRadius) {
                return false;
            }
            if (!expired(tick, it->second.observed_at) || chunkReady(pos)) {
                pending = true;
                return false;
            }
            // A pruned slot cannot be visible, but might still be in the movement shortlist.
            mStride = 0;
            frames.erase(it);
            return true;
        });
        mMayPrune = pending;
    }

private:
    static constexpr float         kRadius      = 32.0F;
    static constexpr float         kWalk        = 0.5F;
    static constexpr float         kFast        = 1.0F;
    static constexpr float         kGuard       = 0.001F; // Round out the shortlist only, never the exact rank.
    static constexpr std::uint64_t kPrunePeriod = 20;
    static constexpr auto          kNever       = std::numeric_limits<std::uint64_t>::max();

    struct Slot {
        BlockPos pos;
        bool     visible;
    };

    template <typename Row> struct Candidate {
        BlockPos pos;
        float    distance;
        Row*     row;
    };

    template <typename Row> static void rank(std::span<Candidate<Row>> candidates, std::size_t visible) {
        const auto order = [](const auto& candidate) { return std::pair{candidate.distance, candidate.pos}; };
        if (candidates.size() == visible) {
            std::ranges::sort(candidates, {}, order);
        } else if (visible) {
            std::ranges::partial_sort(candidates, candidates.begin() + visible, {}, order);
        }
    }

    template <typename Entry, typename Retire, typename Ready>
    std::array<Entry*, kMaxVisible> collect(Point                      feet,
                                            std::uint64_t              tick,
                                            std::map<BlockPos, Entry>& frames,
                                            const Retire&              retire,
                                            const Ready&               chunkReady) {
        std::array<Candidate<Entry>, kMaxFrames> nearby;
        std::size_t                              count = 0, eligible = 0;
        const bool                               index = mStride > 0;
        const auto                               outer = index ? kRadius + mStride + kGuard : kRadius;
        const auto                               inner = kRadius - mStride - kGuard;
        mLastScanned                                   = frames.size();
        mMaintenance.clear();
        mMayPrune  = false;
        mNextRetry = kNever;
        for (auto it = frames.begin(); it != frames.end();) {
            auto& [pos, entry] = *it;
            const auto d       = distance(feet, pos);
            if (d <= kRadius * kRadius && tick >= entry.retry_at) {
                nearby[count++] = {pos, d, &entry};
                ++eligible;
                if (index && d >= inner * inner) {
                    mMaintenance.push_back(pos);
                }
            } else if (tick % kPrunePeriod == 0 && expired(tick, entry.observed_at) && !chunkReady(pos)) {
                retire(pos, entry, false);
                it = frames.erase(it);
                continue;
            } else {
                retire(pos, entry, true);
                mMayPrune = true;
                mMaintenance.push_back(pos);
                if (d <= outer * outer) {
                    if (tick >= entry.retry_at) {
                        nearby[count++] = {pos, d, &entry};
                    } else {
                        mNextRetry = std::min(mNextRetry, entry.retry_at);
                    }
                }
            }
            ++it;
        }

        const std::span candidates(nearby.data(), count);
        mCount = std::min(eligible, kMaxVisible);
        rank(candidates, mCount);
        std::array<Entry*, kMaxVisible> ranked{};
        for (std::size_t i = 0; i < mCount; ++i) {
            mPositions[i] = candidates[i].pos;
            ranked[i]     = candidates[i].row;
        }
        for (const auto& candidate : candidates.subspan(mCount)) {
            if (candidate.distance <= kRadius * kRadius) {
                retire(candidate.pos, *candidate.row, true);
            }
        }
        mShortlist.clear();
        if (index) {
            // The previous 16th frame can recede by at most one stride and
            // any challenger can approach by at most one. Include ties.
            const auto cutoff =
                mCount < kMaxVisible ? outer : std::sqrt(candidates[mCount - 1].distance) + 2 * mStride + kGuard;
            for (std::size_t i = 0; i < count; ++i) {
                if (candidates[i].distance <= cutoff * cutoff) {
                    mShortlist.push_back({candidates[i].pos, i < mCount});
                }
            }
        }
        wake();
        return ranked;
    }

    template <typename Entry, typename Retire>
    std::array<Entry*, kMaxVisible>
    rerank(Point feet, std::uint64_t tick, std::map<BlockPos, Entry>& frames, const Retire& retire) {
        std::array<Candidate<Slot>, kMaxFrames> nearby;
        std::size_t                             count = 0;
        mLastScanned                                  = mShortlist.size();
        mMayPrune                                     = !mMaintenance.empty();
        const auto leave                              = [&](Slot& slot) {
            if (std::exchange(slot.visible, false)) {
                retire(slot.pos, frames.at(slot.pos), true);
            }
        };
        for (auto& slot : mShortlist) {
            const auto d = distance(feet, slot.pos);
            if (d <= kRadius * kRadius) {
                nearby[count++] = {slot.pos, d, &slot};
            } else {
                leave(slot);
            }
        }
        const std::span candidates(nearby.data(), count);
        mCount = std::min(count, kMaxVisible);
        rank(candidates, mCount);
        for (const auto& candidate : candidates.subspan(mCount)) {
            leave(*candidate.row);
        }
        for (std::size_t i = 0; i < mCount; ++i) {
            auto& slot = *candidates[i].row;
            if (!std::exchange(slot.visible, true)) {
                wake();
            }
            mPositions[i] = slot.pos;
        }
        std::array<Entry*, kMaxVisible> ranked{};
        if (needsVisit(tick)) {
            for (std::size_t i = 0; i < mCount; ++i) {
                ranked[i] = &frames.at(mPositions[i]);
            }
        }
        return ranked;
    }

    std::array<BlockPos, kMaxVisible> mPositions{};
    std::vector<BlockPos>             mMaintenance;
    std::vector<Slot>                 mShortlist;
    Point                             mAnchor{};
    float                             mStride = 0;
    Point                             mFeet{};
    std::uint64_t                     mNextRetry = kNever;
    std::size_t                       mCount = 0, mLastScanned = 0;
    bool                              mValid = false, mSettled = false, mMayPrune = false;
};

} // namespace leviskull::frame
