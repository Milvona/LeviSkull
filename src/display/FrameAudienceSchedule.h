#pragma once

#include "AudienceDeadlines.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace leviskull::frame {

// Joined audiences with frames become ready after 20 ticks; prejoin records expire at age 301.
// Both deadlines are bounded from insertion, so fixed rings avoid scanning on quiet ticks.
class AudienceSchedule {
public:
    [[nodiscard]] std::uint64_t tick() const noexcept { return mTick; }
    [[nodiscard]] std::uint64_t readyAfterWarmup() const noexcept { return mTick + kWarmup; }
    [[nodiscard]] bool          hasReadyAudience() const noexcept { return mWarmups.ready(); }
    [[nodiscard]] bool          needsPlayers() const noexcept { return mWarmups.needsPlayers(mTick); }

    void advance() noexcept { mWarmups.advance(++mTick); }

    // Zero means no frames or no join. Nonzero readiness is either already due or inside the warmup window.
    void changeReadiness(std::uint64_t previous, std::uint64_t current) noexcept {
        mWarmups.change(mTick, previous, current);
    }

    void               addPrejoin(std::uint64_t created) noexcept { ++mExpirations[expirationSlot(created)]; }
    void               removePrejoin(std::uint64_t created) noexcept { --mExpirations[expirationSlot(created)]; }
    [[nodiscard]] bool prejoinsDue() const noexcept { return mExpirations[mTick % mExpirations.size()] != 0; }
    [[nodiscard]] bool prejoinExpired(std::uint64_t created) const noexcept { return mTick - created >= kPrejoinAge; }

    void clear() noexcept {
        mWarmups.clear();
        mExpirations.fill(0);
    }

private:
    static constexpr std::uint64_t kWarmup     = 20;
    static constexpr std::uint64_t kPrejoinAge = 301;

    [[nodiscard]] std::size_t expirationSlot(std::uint64_t created) const noexcept {
        return (created + kPrejoinAge) % mExpirations.size();
    }

    std::uint64_t                            mTick = 0;
    AudienceDeadlines<kWarmup, 0>            mWarmups;
    std::array<std::size_t, kPrejoinAge + 1> mExpirations{};
};

} // namespace leviskull::frame
