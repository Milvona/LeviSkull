#pragma once

#include "protocol/Packets.h"
#include "world/Head.h"

namespace leviskull {

// Immediate spawns are not registered in the view until both sends succeed.
// Delayed stand/frame spawns already have a visual and use their own retirement path.
template <typename Send>
void sendSpawn(
    const ActorUuid& uuid, ActorId actor, const protocol::Packet& list, const protocol::Packet& add, const Send& send) {
    bool adding = false;
    try {
        send(list);
        adding = true;
        send(add);
    } catch (...) {
        if (adding) {
            try {
                send(protocol::remove(actor));
            } catch (...) {} // A failed RemoveActor must not block unlisting.
        }
        try {
            send(protocol::unlistPlayer(uuid));
        } catch (...) {} // Preserve the original failure.
        throw;
    }
}

} // namespace leviskull
