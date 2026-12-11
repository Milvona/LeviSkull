#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace leviskull::frame {

// Joined audiences with frames become ready after 20 ticks; prejoin records expire at age 301.
// Both deadlines are bounded from insertion, so fixed rings avoid scanning on quiet ticks.
class AudienceSchedule {
public:
    [[nodiscard]] std::uint64_t tick() const noexcept { return mTick; }
    [[nodiscard]] std::uint64_t readyAfterWarmup() const noexcept { return mTick + kWarmup; }
    [[nodiscard]] bool          hasReadyAudience() const noexcept { return mReady != 0; }
    [[nodiscard]] bool          needsPlayers() const noexcept {
        return hasReadyAudience() || mWarmups[(mTick + 1) % mWarmups.size()] != 0;
    }

    void advance() noexcept {
        ++mTick;
        mReady += std::exchange(mWarmups[mTick % mWarmups.size()], 0);
    }

    // Zero means no frames or no join. Nonzero readiness is either already due or inside the warmup window.
    void changeReadiness(std::uint64_t previous, std::uint64_t current) noexcept {
        if (previous == current) {
            return;
        }
        if (previous) {
            --readyCount(previous);
        }
        if (current) {
            ++readyCount(current);
        }
    }

    void               addPrejoin(std::uint64_t created) noexcept { ++mExpirations[expirationSlot(created)]; }
    void               removePrejoin(std::uint64_t created) noexcept { --mExpirations[expirationSlot(created)]; }
    [[nodiscard]] bool prejoinsDue() const noexcept { return mExpirations[mTick % mExpirations.size()] != 0; }
    [[nodiscard]] bool prejoinExpired(std::uint64_t created) const noexcept { return mTick - created >= kPrejoinAge; }

    void clear() noexcept {
        mReady = 0;
        mWarmups.fill(0);
        mExpirations.fill(0);
    }

private:
    static constexpr std::uint64_t kWarmup     = 20;
    static constexpr std::uint64_t kPrejoinAge = 301;

    std::size_t& readyCount(std::uint64_t deadline) noexcept {
        return deadline <= mTick ? mReady : mWarmups[deadline % mWarmups.size()];
    }

    [[nodiscard]] std::size_t expirationSlot(std::uint64_t created) const noexcept {
        return (created + kPrejoinAge) % mExpirations.size();
    }

    std::uint64_t                            mTick  = 0;
    std::size_t                              mReady = 0;
    std::array<std::size_t, kWarmup + 1>     mWarmups{};
    std::array<std::size_t, kPrejoinAge + 1> mExpirations{};
};

} // namespace leviskull::frame
