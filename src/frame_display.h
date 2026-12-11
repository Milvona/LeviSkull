#pragma once

#include "frame_wire.h"

#include <functional>
#include <memory>
#include <span>

class NetworkIdentifier;
class Player;

namespace leviskull {

struct FrameRefreshPlan {
    bool add;
    bool reveal;
    bool present;
    bool operator==(const FrameRefreshPlan &) const = default;
};

// Separating preloading, actor creation, reveal and the client-only item swap avoids late
// skins or vanilla-frame flashes. Catch-up actions are always consumed in this order.
[[nodiscard]] constexpr FrameRefreshPlan planFrameRefresh(std::uint64_t age, bool awaiting_add, bool revealed,
                                                          bool shown) noexcept
{
    const bool add = awaiting_add && age >= 4;
    const bool reveal = (!awaiting_add || add) && !revealed && age >= 20;
    return {add, reveal, (revealed || reveal) && !shown && age >= 34};
}

// Only keeps viewer-local copies of frame data from vanilla traffic; no world/NBT edits.
// All methods, including synchronous observation, must execute on the server thread.
class FrameDisplay {
  public:
    using LoadSkin = std::function<std::shared_ptr<const std::string>(std::string_view)>;

    FrameDisplay();
    ~FrameDisplay();
    FrameDisplay(const FrameDisplay &) = delete;
    FrameDisplay &operator=(const FrameDisplay &) = delete;

    // Replacement payload (excluding the packet header), only for standalone frame NBT.
    [[nodiscard]] std::optional<std::string> observe(const Player &player, const NetworkIdentifier &address,
                                                     int id, std::string_view payload);
    void refresh(std::span<Player *const> players, const LoadSkin &load_skin, ActorId &next_actor);
    [[nodiscard]] bool needsPlayers() const;
    void join(const Player &player);
    void forget(const Player &player);
    void clear(std::span<Player *const> players);

  private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace leviskull
