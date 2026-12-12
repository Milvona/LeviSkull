#pragma once

#include "AudienceDeadlines.h"
#include "StandProbe.h"
#include "Wear.h"
#include "protocol/Packets.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>

namespace leviskull {

using StandClientId = std::uint64_t;

// Recipient-local replication, never edits the real stand or its item. Server thread only.
// The adapter assigns a fresh nonzero token to each primary-client connection, and bypasses
// observation for packets we emit. Vanilla packets and views remain isolated by connection.
class StandDisplay {
public:
    using LoadSkin = std::function<std::shared_ptr<const std::string>(std::string_view)>;
    using Send     = std::function<void(const protocol::Packet&)>;
    using SendTo   = std::function<void(StandClientId, const protocol::Packet&)>;

    [[nodiscard]] static bool acceptsPacket(int id) noexcept;
    [[nodiscard]] static bool sendingSynthetic() noexcept;
    [[nodiscard]] bool        tracksRuntime(StandClientId id, std::uint64_t runtime) const;
    // Both queries describe the *next* refresh; refresh still advances on ticks without players.
    [[nodiscard]] bool needsClients() const noexcept;
    [[nodiscard]] bool needsClient(StandClientId id) const;

    struct Observation {
        bool                       seen = false;
        std::optional<std::string> replacement;
    };

    // `seen` is for session activity, not packet validity. A replacement only ever covers the HEAD armor descriptor.
    // `send` places accompanying actor packets immediately before the current vanilla packet.
    [[nodiscard]] Observation observe(StandClientId id, int packet, std::string_view payload, const Send& send);
    void
    refresh(std::span<const StandClientId> viewers, const LoadSkin& load_skin, ActorId& next_actor, const SendTo& send);
    void join(StandClientId id);
    void forget(StandClientId id);
    void clear(const SendTo& send);

private:
    static constexpr auto          kNever      = std::numeric_limits<std::uint64_t>::max();
    static constexpr std::uint64_t kRetryTicks = 200;

    struct Visual {
        WearActor                       actor;
        std::uint64_t                   born;
        float                           yaw;
        ActorId                         carrier;
        std::int32_t                    marker        = 0;
        std::uint64_t                   hurt_sequence = 0, hurtExpiry = kNever;
        std::optional<protocol::Packet> spawn_packet{};
        bool                            revealed = false, attached = false, shown = false;
    };

    struct Entry {
        standprobe::EquipmentOverlay slot;
        std::optional<Visual>        visual{};
        std::uint64_t                retry_at         = 0;
        bool                         waitingForSample = false;

        [[nodiscard]] std::uint64_t              deadline() const noexcept;
        [[nodiscard]] std::optional<std::string> replacement() const {
            if (visual && visual->shown) {
                return slot.hidden_head;
            }
            return {};
        }
    };

    struct Audience {
        standprobe::Trace              trace{standprobe::TraceMode::Render};
        std::map<std::uint64_t, Entry> entries;
        std::uint64_t                  last_packet = 0, ready_at = 0;
        std::uint64_t                  refreshAt = kNever;

        [[nodiscard]] std::uint64_t nextExpiry() const noexcept;
    };

    static void emit(const Send& send, const protocol::Packet& packet);
    static void retire(const Send& send, Entry& entry, bool restore);
    void        sync(const Send& send, Visual& visual, const standprobe::StandSample& sample);
    void        reconcileObserved(const Send& send, Entry& entry, const standprobe::StandSample* sample);
    void        refreshAudience(const Send&           send,
                                Audience&             audience,
                                const LoadSkin&       load_skin,
                                ActorId&              next_actor,
                                protocol::SpawnBatch& batch);
    void        expireAudiences();
    void        schedule(Audience& audience) noexcept;

    std::unordered_map<StandClientId, Audience> mViewers;
    std::uint64_t                               mTick       = 0;
    std::uint64_t                               mNextExpiry = kNever;
    AudienceDeadlines<kRetryTicks, kNever>      mDeadlines;
};

} // namespace leviskull
