#pragma once

#include "display/Wear.h"

#include "ll/api/base/Containers.h"
#include "mc/network/NetworkIdentifier.h"

#include <mutex>

class Player;

namespace leviskull {
namespace native {
struct Observation;
}

class WearAudience {
public:
    void addPlayer(const Player& player);
    void forgetPlayer(const Player& player);
    void observe(const NetworkIdentifier& address, const native::Observation& event);
    bool takeDimensionChange(const NetworkIdentifier& address);
    void takeEquipmentChanges(EquipmentChanges::Ids& out);
    void clear();

    [[nodiscard]] WearTargets select(const WearClient<NetworkIdentifier>&           viewer,
                                     std::span<const ActiveWear<NetworkIdentifier>> active,
                                     float                                          radiusSquared) const;

private:
    void forgetRuntime(std::uint64_t runtime);

    mutable std::mutex                                                     mMutex;
    ll::SmallDenseSet<NetworkIdentifier>                                   mChanged;
    EquipmentChanges                                                       mEquipment;
    ll::SmallDenseMap<ActorId, std::uint64_t>                              mIds;
    ll::SmallDenseMap<NetworkIdentifier, ll::SmallDenseSet<std::uint64_t>> mViewers;
};

} // namespace leviskull
