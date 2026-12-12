#pragma once

#include "appearance/ClassicSkin.h"
#include "world/Head.h"

#include <functional>
#include <memory>
#include <optional>

class NetworkIdentifier;
class Player;
class ItemStack;
class Block;

namespace leviskull {
struct AvatarAppearance;
namespace protocol {
enum class PacketId : int;
struct Packet;
} // namespace protocol
} // namespace leviskull

namespace leviskull::native {

inline constexpr ActorId kFirstActor = ActorId{1} << 61;

// All appearance/inventory/world calls are made on the server thread.
[[nodiscard]] Point                                   feet(const Player& player);
[[nodiscard]] std::optional<ClassicSkinView>          texture(const Player& player);
[[nodiscard]] std::shared_ptr<const AvatarAppearance> appearance(const Player& player);
[[nodiscard]] std::pair<int, int>                     headWallSide(const Block& block);
[[nodiscard]] bool                                    headBlock(const Block& block);
[[nodiscard]] std::optional<std::string>              skullKey(const ItemStack& item);
[[nodiscard]] bool give(Player& player, const std::string& key, std::string_view title);
void               send(const Player& player, const protocol::Packet& packet);
// Only valid in a WireObserver callback, before the current vanilla packet is enqueued.
void               sendCurrent(const protocol::Packet& packet);
[[nodiscard]] bool selfTest();

struct Observation {
    protocol::PacketId id;
    std::uint64_t      runtime   = 0;
    ActorId            unique    = 0;
    bool               head_mask = false;
};

// Fast player-wear and pack metadata listeners keep their existing locks.
using Observer = std::function<void(const NetworkIdentifier&, const Observation&)>;
// Called only on the server thread, with an immutable per-recipient packet body. Only the
// armor and frame block-actor packet types accept a replacement. A nullptr player means pre-join.
using WireObserver =
    std::function<std::optional<std::string>(const NetworkIdentifier&, const Player*, int, std::string_view)>;
void               startObserving(Observer observer, WireObserver wireObserver);
void               setSceneThread() noexcept;
[[nodiscard]] bool onSceneThread() noexcept;
void               stopObserving();

} // namespace leviskull::native
