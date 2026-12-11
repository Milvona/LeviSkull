#include "StandDisplay.h"

#include "StandAnimation.h"
#include "StandFit.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace leviskull {
namespace {

using namespace standprobe;

constexpr std::size_t   kMaxViewers = 256, kMaxHeadsPerViewer = 16;
constexpr std::uint64_t kJoinWarmup = 20, kPreloadTicks = 4;
constexpr std::uint64_t kRevealAt = 20, kAttachAt = 30, kShowAt = 34;
constexpr std::uint64_t kRetryTicks = 200;

thread_local bool sending_stand_packet = false;

bool supported(const StandSample& sample) {
    return sample.root && sample.root->pitch == 0.0F && sample.metadata.scale == 1.0F && sample.metadata.pose
           && motion::preset(*sample.metadata.pose);
}

} // namespace

bool StandDisplay::acceptsPacket(int id) noexcept {
    switch (id) {
    case AddActor:
    case RemoveActor:
    case MoveActorAbsolute:
    case MobArmorEquipment:
    case SetActorData:
    case ChangeDimension:
    case MoveActorDelta:
        return true;
    default:
        return false;
    }
}

bool StandDisplay::sendingSynthetic() noexcept {
    return sending_stand_packet;
}

bool StandDisplay::tracksRuntime(StandClientId id, std::uint64_t runtime) const {
    const auto it = mViewers.find(id);
    return it != mViewers.end() && it->second.trace.find(runtime);
}

bool StandDisplay::needsClients() const noexcept {
    return std::ranges::any_of(mViewers, [](const auto& entry) { return !entry.second.entries.empty(); });
}

void StandDisplay::emit(const Send& send, const protocol::Packet& packet) {
    struct Restore {
        bool previous;
        ~Restore() { sending_stand_packet = previous; }
    } guard{std::exchange(sending_stand_packet, true)};
    send(packet);
}

void StandDisplay::retire(const Send& send, Entry& entry, bool restore) {
    const auto visual = std::exchange(entry.visual, std::nullopt);
    if (!visual || !send) {
        return;
    }

    // Cleanup operations are independent: a rejected detach must not skip restoring the helmet.
    const auto safely = [&](const protocol::Packet& packet) {
        try {
            emit(send, packet);
        } catch (...) {} // Cosmetic failure does not block the real carrier's outbound stream.
    };
    if (visual->attached) {
        safely(protocol::previewLink(visual->carrier, visual->actor.id, false));
    }
    for (const auto& packet : protocol::despawnAvatar(visual->actor.uuid, visual->actor.id)) {
        if (!visual->spawn_packet || packet.id != protocol::PacketId::RemoveActor) {
            safely(packet);
        }
    }
    if (restore && visual->shown) {
        safely({protocol::PacketId::MobArmorEquipment, entry.slot.original});
    }
}

void StandDisplay::sync(const Send& send, Visual& visual, const StandSample& sample) {
    // Called ahead of the corresponding vanilla movement or metadata packet, preserving the
    // relative order without a scheduler tick between carrier and rider updates.
    const auto yaw = sample.root->yaw;
    if (std::remainder(yaw - visual.yaw, 360.0F) != 0.0F) {
        emit(send, protocol::previewYaw(visual.actor.id, yaw));
        visual.yaw = yaw;
    }
    if (visual.hurt_sequence != sample.hurt_sequence) {
        visual.hurt_sequence = sample.hurt_sequence;
        visual.hurt_seen     = mTick;
    }
    const auto hurt =
        visual.hurt_sequence && mTick - visual.hurt_seen <= 2 ? std::clamp(sample.metadata.hurt.value_or(0), 0, 20) : 0;
    const auto mark = frameMark(*sample.metadata.pose, hurt, 0.0F);
    if (visual.marker != mark) {
        emit(send, protocol::previewMark(visual.actor.id, mark));
        visual.marker = mark;
    }
}

void StandDisplay::reconcileObserved(const Send& send, Entry& entry, const StandSample* sample) {
    if (!entry.visual) {
        return;
    }
    if (!sample || sample->unique != entry.visual->carrier || !supported(*sample)) {
        retire(send, entry, true);
        return;
    }
    if (!entry.visual->attached) {
        return;
    }
    try {
        sync(send, *entry.visual, *sample);
    } catch (...) {
        retire(send, entry, true);
        entry.retry_at = mTick + kRetryTicks;
    }
}

StandDisplay::Observation
StandDisplay::observe(StandClientId id, int packet, std::string_view payload, const Send& send) {
    if (!id || sendingSynthetic() || !acceptsPacket(packet)) {
        return {};
    }
    const bool moving = packet == MoveActorAbsolute || packet == MoveActorDelta;
    auto       it     = mViewers.find(id);
    if (it == mViewers.end()) {
        if ((packet != AddActor && packet != MobArmorEquipment && packet != SetActorData)
            || mViewers.size() >= kMaxViewers) {
            // The adapter can still hold a pre-join token after its display trace has expired.
            return {.seen = !moving || !validRuntimePrefix(payload)};
        }
        it = mViewers.try_emplace(id).first;
    }
    auto& audience = it->second;
    if (moving) {
        const auto motion = audience.trace.move(packet == MoveActorDelta, payload);
        if (!motion.seen) {
            return {};
        }
        audience.last_packet = mTick;
        if (motion.sample) {
            if (const auto entry = audience.entries.find(motion.runtime); entry != audience.entries.end()) {
                reconcileObserved(send, entry->second, motion.sample);
            }
        }
        return {.seen = true};
    }
    audience.last_packet = mTick;
    const struct ResetRecords {
        Trace& trace;
        ~ResetRecords() { trace.discardEvents(); }
    } reset{audience.trace};
    audience.trace.feed(packet, payload);
    std::optional<std::string> replacement;
    for (auto& record : audience.trace.events()) {
        auto entry = audience.entries.find(record.runtime);
        if (record.kind == EventKind::Reset) {
            for (auto& [_, head] : audience.entries) {
                retire(send, head, false);
            }
            audience.entries.clear();
            if (audience.ready_at) {
                audience.ready_at = mTick + kJoinWarmup;
            }
        } else if (record.kind == EventKind::Remove) {
            if (entry != audience.entries.end()) {
                retire(send, entry->second, false);
                audience.entries.erase(entry);
            }
        } else if (record.kind == EventKind::Head) {
            if (entry != audience.entries.end()
                && (!record.equipment || entry->second.slot.key != record.equipment->key)) {
                // A valid new descriptor is authoritative and goes through unchanged.
                // If the incoming update is unreadable, recover the last known vanilla slot.
                retire(send, entry->second, !record.head);
                audience.entries.erase(entry);
                entry = audience.entries.end();
            }
            if (!record.equipment) {
                continue;
            }
            if (entry == audience.entries.end()) {
                if (audience.entries.size() < kMaxHeadsPerViewer) {
                    audience.entries.emplace(record.runtime, Entry{std::move(*record.equipment)});
                }
            } else {
                auto& head = entry->second;
                head.slot  = std::move(*record.equipment);
                if (!record.before_spawn && packet == MobArmorEquipment && head.visual && head.visual->shown) {
                    replacement = head.slot.hidden_head;
                }
            }
        } else if (entry != audience.entries.end() && entry->second.visual) {
            reconcileObserved(send, entry->second, audience.trace.find(record.runtime));
        }
    }
    return {.seen = true, .replacement = std::move(replacement)};
}

void StandDisplay::refreshAudience(const Send&     send,
                                   Audience&       audience,
                                   const LoadSkin& load_skin,
                                   ActorId&        next_actor) {
    // Initial AddActor/equipment may arrive before the client has finished joining.
    if (!audience.ready_at || mTick < audience.ready_at) {
        return;
    }

    bool spawned = false;
    for (auto& [runtime, entry] : audience.entries) {
        try {
            const auto* sample = audience.trace.find(runtime);
            if (!sample || !supported(*sample)) {
                retire(send, entry, true);
                continue;
            }
            if (!entry.visual) {
                if (spawned || mTick < entry.retry_at) {
                    continue;
                }
                const auto skin = load_skin(entry.slot.key);
                if (!skin) {
                    entry.retry_at = mTick + kRetryTicks;
                    continue; // Invalid/missing data never hides the vanilla item.
                }
                const auto&    root = *sample->root;
                const WearPose origin{
                    {root.position[0], root.position[1] + kStandSeatHeight + kNeutralFitLift, root.position[2]},
                    0.0F,
                    root.yaw};
                const WearActor actor{randomActorUuid(), next_actor++};
                auto            packets    = protocol::spawnWornPersona(actor.uuid, actor.id, origin, *skin);
                entry.visual               = Visual{actor, mTick, root.yaw, sample->unique};
                entry.visual->spawn_packet = std::move(packets[1]);
                emit(send, packets[0]); // Preload PlayerList skin before AddPlayer on a cold client.
                spawned = true;
                continue;
            }
            auto& visual = *entry.visual;
            if (visual.carrier != sample->unique) {
                retire(send, entry, true);
                continue;
            }
            const auto age = mTick - visual.born;
            if (visual.spawn_packet) {
                if (age >= kPreloadTicks) {
                    emit(send, *visual.spawn_packet);
                    visual.spawn_packet.reset();
                }
                continue;
            }
            if (age >= kRevealAt && !visual.revealed) {
                emit(send, protocol::reveal(visual.actor.id)); // Still tiny until the head track runs.
                visual.revealed = true;
            }
            if (age >= kAttachAt && !visual.attached) {
                emit(send, protocol::previewPlayerSeat(visual.actor.id, {0, kStandSeatHeight + kNeutralFitLift, 0}));
                emit(send, protocol::previewLink(visual.carrier, visual.actor.id, true));
                visual.attached = true;
            }
            if (visual.attached && age >= kShowAt && !visual.shown) {
                for (const auto& packet : protocol::animatePersonaHead(visual.actor.id)) {
                    emit(send, packet);
                }
                sync(send, visual, *sample);
                static const auto expression = framePoseExpression();
                emit(send,
                     protocol::playAnimation(
                         visual.actor.id, "animation.ender_dragon.neck_head_movement", "esk_stand_axes", expression));
                // If this send fails after masking the client, retirement restores the original descriptor.
                visual.shown = true;
                emit(send, {protocol::PacketId::MobArmorEquipment, entry.slot.hidden_head});
            } else if (visual.attached) {
                sync(send, visual, *sample); // Expire an interrupted hurt countdown.
            }
        } catch (...) {
            // A malformed appearance or an unavailable adapter must not hold back vanilla armor.
            retire(send, entry, true);
            entry.retry_at = mTick + kRetryTicks;
        }
    }
}

void StandDisplay::refresh(std::span<const StandClientId> viewers,
                           const LoadSkin&                load_skin,
                           ActorId&                       next_actor,
                           const SendTo&                  send) {
    ++mTick;
    for (auto& [_, audience] : mViewers) {
        audience.trace.nextTick();
    }
    for (const auto id : viewers) {
        if (const auto it = mViewers.find(id); it != mViewers.end() && !it->second.entries.empty()) {
            refreshAudience(
                [&](const protocol::Packet& packet) { send(id, packet); }, it->second, load_skin, next_actor);
        }
    }
    std::erase_if(mViewers, [&](const auto& entry) {
        return !entry.second.ready_at && mTick - entry.second.last_packet > kRetryTicks;
    });
}

void StandDisplay::join(StandClientId id) {
    if (!id) {
        return;
    }
    auto it = mViewers.find(id);
    if (it == mViewers.end() && mViewers.size() < kMaxViewers) {
        it = mViewers.try_emplace(id).first;
    }
    if (it != mViewers.end()) {
        it->second.ready_at = mTick + kJoinWarmup;
    }
}

void StandDisplay::forget(StandClientId id) {
    mViewers.erase(id); // A closed connection has already discarded its client-side actors.
}

void StandDisplay::clear(const SendTo& send) {
    for (auto& [id, audience] : mViewers) {
        const Send to = [&](const protocol::Packet& packet) { send(id, packet); };
        for (auto& [_, entry] : audience.entries) {
            retire(to, entry, true);
        }
    }
    mViewers.clear();
}

} // namespace leviskull
