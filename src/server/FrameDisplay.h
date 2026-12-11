#pragma once

#include "world/Head.h"

#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string_view>

class NetworkIdentifier;
class Player;

namespace leviskull {
namespace native {
class SceneBlocks;
}

// Only keeps viewer-local copies of frame data from vanilla traffic; no world/NBT edits.
// All methods, including synchronous observation, must execute on the server thread.
class FrameDisplay {
public:
    using LoadSkin = std::function<std::shared_ptr<const std::string>(std::string_view)>;

    explicit FrameDisplay(native::SceneBlocks& blocks);
    ~FrameDisplay();
    FrameDisplay(const FrameDisplay&)            = delete;
    FrameDisplay& operator=(const FrameDisplay&) = delete;

    // Replacement payload (excluding the packet header), only for standalone frame NBT.
    [[nodiscard]] std::optional<std::string>
         observe(const Player& player, const NetworkIdentifier& address, int id, std::string_view payload);
    void refresh(std::span<Player* const> players, const LoadSkin& load_skin, ActorId& next_actor);
    [[nodiscard]] bool needsPlayers() const;
    void               join(const Player& player);
    void               forget(const Player& player);
    void               clear(std::span<Player* const> players);

private:
    class Impl;
    std::unique_ptr<Impl> mImpl;
};

} // namespace leviskull
