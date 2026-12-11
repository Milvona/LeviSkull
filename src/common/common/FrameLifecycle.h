#pragma once

#include <cstdint>

namespace leviskull {

struct FrameRefreshPlan {
    bool add;
    bool reveal;
    bool present;

    bool operator==(const FrameRefreshPlan&) const = default;
};

// Apply catch-up actions in this order: add the preloaded actor, reveal it, then mask the vanilla item.
[[nodiscard]] constexpr FrameRefreshPlan
planFrameRefresh(std::uint64_t age, bool awaitingAdd, bool revealed, bool shown) noexcept {
    const bool add    = awaitingAdd && age >= 4;
    const bool reveal = (!awaitingAdd || add) && !revealed && age >= 20;
    return {add, reveal, (revealed || reveal) && !shown && age >= 34};
}

} // namespace leviskull
