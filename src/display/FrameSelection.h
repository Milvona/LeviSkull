#pragma once

#include "Wear.h"
#include "world/Head.h"

#include <algorithm>
#include <array>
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
    [[nodiscard]] bool needsPrune(std::uint64_t tick) const noexcept {
        return !mDormant.empty() && tick % kPrunePeriod == 0;
    }
    [[nodiscard]] bool needsVisit(std::uint64_t tick) const noexcept {
        return mCount && (!mSettled || verificationDue(tick));
    }
    [[nodiscard]] std::span<const BlockPos> positions() const noexcept { return {mPositions.data(), mCount}; }

    void invalidate() noexcept { mValid = false; }
    void wake() noexcept { mSettled = false; }
    void settle() noexcept { mSettled = true; }

    // A moving viewer can consume the ranked nodes immediately, without looking them up twice.
    // The returned pointers are for this pass only. The persistent selection owns positions, never nodes.
    template <typename Entry, typename Retire, typename Ready>
    std::array<Entry*, kMaxVisible> rebuild(Point                      feet,
                                            std::uint64_t              tick,
                                            std::map<BlockPos, Entry>& frames,
                                            const Retire&              retire,
                                            const Ready&               chunkReady) {
        invalidate();
        if (frames.size() > kMaxFrames) {
            throw std::length_error("Frame selection exceeds the per-viewer limit");
        }
        struct Candidate {
            BlockPos pos;
            Entry*   entry;
            float    distance;
        };
        std::array<Candidate, kMaxFrames> nearby;
        std::size_t                       count = 0;
        mDormant.clear();
        mNextRetry = kNever;
        for (auto it = frames.begin(); it != frames.end();) {
            auto& [pos, entry] = *it;
            const auto d       = distance(feet, pos);
            if (d <= kRadius * kRadius && tick >= entry.retry_at) {
                nearby[count++] = {pos, &entry, d};
            } else if (tick % kPrunePeriod == 0 && expired(tick, entry.observed_at) && !chunkReady(pos)) {
                retire(pos, entry, false);
                it = frames.erase(it);
                continue;
            } else {
                retire(pos, entry, true);
                if (d <= kRadius * kRadius) {
                    mNextRetry = std::min(mNextRetry, entry.retry_at);
                }
                mDormant.push_back(pos);
            }
            ++it;
        }

        const std::span candidates(nearby.data(), count);
        const auto      visible = std::min(count, kMaxVisible);
        const auto      rank = [](const Candidate& candidate) { return std::pair{candidate.distance, candidate.pos}; };
        if (count == visible) {
            std::ranges::sort(candidates, {}, rank);
        } else {
            std::ranges::partial_sort(candidates, candidates.begin() + visible, {}, rank);
        }
        for (const auto& candidate : candidates.subspan(visible)) {
            retire(candidate.pos, *candidate.entry, true);
        }
        std::array<Entry*, kMaxVisible> ranked{};
        for (std::size_t i = 0; i < visible; ++i) {
            mPositions[i] = candidates[i].pos;
            ranked[i]     = candidates[i].entry;
        }
        mCount = visible;
        mFeet  = feet;
        mValid = true;
        wake();
        return ranked;
    }

    // Dormant entries were retired in rebuild(). Removing them cannot change the visible order.
    template <typename Entry, typename Ready>
    void prune(std::uint64_t tick, std::map<BlockPos, Entry>& frames, const Ready& chunkReady) {
        std::erase_if(mDormant, [&](BlockPos pos) {
            const auto it = frames.find(pos);
            if (it == frames.end()) {
                return true;
            }
            if (!expired(tick, it->second.observed_at) || chunkReady(pos)) {
                return false;
            }
            frames.erase(it);
            return true;
        });
    }

private:
    static constexpr float         kRadius      = 32.0F;
    static constexpr std::uint64_t kPrunePeriod = 20;
    static constexpr auto          kNever       = std::numeric_limits<std::uint64_t>::max();

    std::array<BlockPos, kMaxVisible> mPositions{};
    std::vector<BlockPos>             mDormant;
    Point                             mFeet{};
    std::uint64_t                     mNextRetry = kNever;
    std::size_t                       mCount     = 0;
    bool                              mValid = false, mSettled = false;
};

} // namespace leviskull::frame
