#pragma once

#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace leviskull {

// Each recipient contributes one bounded deadline. Once due, it stays due through missed
// refreshes until the recipient is rescheduled or removed, even after the ring wraps.
template <std::size_t MaxDelay, std::uint64_t Inactive> class AudienceDeadlines {
public:
    [[nodiscard]] bool ready() const noexcept { return mReady != 0; }
    [[nodiscard]] bool needsPlayers(std::uint64_t tick) const noexcept {
        return ready() || mUpcoming[(tick + 1) % mUpcoming.size()] != 0;
    }

    void advance(std::uint64_t tick) noexcept { mReady += std::exchange(mUpcoming[tick % mUpcoming.size()], 0); }

    void change(std::uint64_t tick, std::uint64_t previous, std::uint64_t current) noexcept {
        if (previous == current) {
            return;
        }
        if (previous != Inactive) {
            auto& existing = count(tick, previous);
            assert(existing != 0);
            --existing;
        }
        if (current != Inactive) {
            ++count(tick, current);
        }
    }

    void clear() noexcept {
        mReady = 0;
        mUpcoming.fill(0);
    }

private:
    std::size_t& count(std::uint64_t tick, std::uint64_t deadline) noexcept {
        assert(deadline <= tick || deadline - tick <= MaxDelay);
        return deadline <= tick ? mReady : mUpcoming[deadline % mUpcoming.size()];
    }

    std::size_t                           mReady = 0;
    std::array<std::size_t, MaxDelay + 1> mUpcoming{};
};

} // namespace leviskull
