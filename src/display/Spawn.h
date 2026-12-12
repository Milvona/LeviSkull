#pragma once

#include "protocol/Packets.h"
#include "world/Head.h"

namespace leviskull {

// The list entry and the actor are independent on the client.
template <typename Send> void sendDespawn(const ActorUuid& uuid, ActorId actor, const Send& send) {
    const auto packets = protocol::despawnAvatar(uuid, actor);
    try {
        send(packets[0]);
    } catch (...) {
        try {
            send(packets[1]);
        } catch (...) {} // Preserve the first send error.
        throw;
    }
    send(packets[1]);
}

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
        try {
            if (adding) {
                sendDespawn(uuid, actor, send);
            } else {
                send(protocol::unlistPlayer(uuid));
            }
        } catch (...) {} // Preserve the original failure.
        throw;
    }
}

} // namespace leviskull
