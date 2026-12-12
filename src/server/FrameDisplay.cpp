#include "FrameDisplay.h"

#include "Native.h"
#include "SceneBlocks.h"
#include "display/FrameAudienceSchedule.h"
#include "display/FrameLifecycle.h"
#include "display/FramePose.h"
#include "display/FrameSelection.h"
#include "protocol/FrameWire.h"
#include "protocol/Packets.h"

#include "mc/network/NetworkIdentifier.h"
#include "mc/world/actor/player/Player.h"
#include "mc/world/level/dimension/Dimension.h"

#include <algorithm>
#include <array>
#include <map>
#include <unordered_map>
#include <utility>

namespace leviskull {
namespace {

constexpr auto          kBlockActor      = static_cast<protocol::PacketId>(protocol::kFrameBlockActorPacketId);
constexpr std::size_t   kMaxViewers      = 256;
constexpr std::size_t   kMaxOverlayBytes = 4096;
constexpr std::uint64_t kRetryTicks      = 200;

} // namespace

class FrameDisplay::Impl {
public:
    explicit Impl(native::SceneBlocks& blocks) : mBlocks(blocks) {}

    struct Visual {
        WearActor                       actor;
        std::uint64_t                   born;
        int                             face;
        int                             turn;
        std::optional<protocol::Packet> add;
        bool                            revealed = false;
        bool                            shown    = false;
    };

    struct Entry {
        std::string           key;
        std::string           original;
        std::string           masked;
        std::optional<Visual> visual;
        std::uint8_t          turn;
        bool                  glow;
        std::uint64_t         observed_at = 0;
        std::uint64_t         retry_at    = 0;
        bool                  remask      = false;
    };

    struct Audience {
        int                       dimension;
        std::map<BlockPos, Entry> frames;
        std::uint64_t             ready_at       = 0;
        std::uint64_t             created        = 0;
        std::uint64_t             indexedReadyAt = 0;
        frame::Selection          selection{};
        bool                      retiredOnDeath = false;
    };

    // Synchronize on every exit, including a failed allocation after a frame was removed.
    struct TrackActivity {
        frame::AudienceSchedule& schedule;
        Audience&                audience;

        ~TrackActivity() {
            const auto readyAt = audience.frames.empty() ? 0 : audience.ready_at;
            schedule.changeReadiness(std::exchange(audience.indexedReadyAt, readyAt), readyAt);
        }
    };

    void send(const Player& player, const protocol::Packet& packet) {
        const struct Restore {
            bool& flag;
            bool  previous;
            ~Restore() { flag = previous; }
        } restore{sending, std::exchange(sending, true)};
        native::send(player, packet);
    }

    void retire(const Player& player, BlockPos pos, Entry& entry, bool restore) {
        const auto visual = std::exchange(entry.visual, std::nullopt);
        if (!visual) {
            return;
        }
        // Unload/change snapshots already replaced client NBT. Also never restore an item over
        // a different current frame when a block replacement precedes its packet.
        const auto safely = [&](const protocol::Packet& packet) {
            try {
                send(player, packet);
            } catch (...) {} // Restoration and entity removal must not block one another.
        };
        try {
            if (restore && visual->shown) {
                const auto& region = player.getDimension().getBlockSourceFromMainChunkSource();
                if (mBlocks.frame(region, player.getDimensionId(), pos, entry.glow, entry.key).matchingItem) {
                    safely({kBlockActor, entry.original});
                }
            }
        } catch (...) {}
        for (const auto& packet : protocol::despawnAvatar(visual->actor.uuid, visual->actor.id)) {
            if (!visual->add || packet.id != protocol::PacketId::RemoveActor) {
                safely(packet);
            }
        }
    }

    void reset(const Player& player, Audience& audience, bool restore) {
        const TrackActivity activity{mSchedule, audience};
        const int           dim = player.getDimensionId();
        for (auto& [pos, entry] : audience.frames) {
            retire(player, pos, entry, restore && dim == audience.dimension);
        }
        audience.frames.clear();
        audience.selection = {};
        audience.dimension = dim;
        if (audience.ready_at) {
            audience.ready_at = mSchedule.readyAfterWarmup();
        }
    }

    [[nodiscard]] std::optional<std::string> record(const Player&                player,
                                                    const NetworkIdentifier&     address,
                                                    const protocol::FrameUpdate& update,
                                                    std::string_view             original,
                                                    bool                         standalone) {
        const bool custom   = update.skin_key && update.masked_payload && original.size() <= kMaxOverlayBytes
                              && update.masked_payload->size() <= kMaxOverlayBytes;
        const auto tick     = mSchedule.tick();
        auto       audience = mViewers.find(address);
        const int  world    = player.getDimensionId();
        // Frame items can change without a BlockChangedEvent. Matching updates from
        // several recipients are not new mutations of the cached world state.
        mBlocks.noteFrameUpdate(world,
                                update.position,
                                update.glow,
                                update.skin_key ? std::string_view(*update.skin_key) : std::string_view{});
        if (audience != mViewers.end() && audience->second.dimension != world) {
            reset(player, audience->second, false);
        }
        if (audience == mViewers.end()) {
            if (!custom || mViewers.size() >= kMaxViewers) {
                return {};
            }
            audience = mViewers.try_emplace(address, Audience{world, {}, 0, tick}).first;
            mSchedule.addPrejoin(tick);
        }

        const TrackActivity activity{mSchedule, audience->second};
        auto&               frames    = audience->second.frames;
        auto&               selection = audience->second.selection;
        auto                existing  = frames.find(update.position);
        if (existing != frames.end()
            && (!custom || existing->second.key != *update.skin_key || existing->second.glow != update.glow)) {
            selection.invalidate();
            retire(player, existing->first, existing->second, false); // Vanilla owns the new item.
            frames.erase(existing);
            existing = frames.end();
        }
        if (!custom) {
            return {};
        }
        if (existing == frames.end()) {
            if (frames.size() >= frame::Selection::kMaxFrames) {
                const auto here     = native::feet(player);
                const auto distance = [&](BlockPos pos) { return frame::Selection::distance(here, pos); };
                const auto far =
                    std::ranges::max_element(frames, {}, [&](const auto& pair) { return distance(pair.first); });
                if (distance(far->first) <= distance(update.position)) {
                    return {};
                }
                retire(player, far->first, far->second, true);
                frames.erase(far);
            }
            selection.invalidate();
            frames.emplace(update.position,
                           Entry{*update.skin_key,
                                 std::string(original),
                                 *update.masked_payload,
                                 {},
                                 update.turn,
                                 update.glow,
                                 tick});
            return {};
        }

        auto& entry       = existing->second;
        entry.observed_at = tick;
        if (entry.original != original) {
            entry.original = original;
            entry.masked   = *update.masked_payload;
        }
        entry.turn = update.turn;
        if (!entry.visual || !entry.visual->shown) {
            return {};
        }
        auto&       visual = *entry.visual;
        const auto& region = player.getDimension().getBlockSourceFromMainChunkSource();
        if (mBlocks.frame(region, world, update.position, entry.glow, entry.key).face != visual.face) {
            selection.wake();
            retire(player, update.position, entry, false);
            return {}; // A replacement frame needs its own fixed pivot before any swap.
        }
        entry.remask = true;
        if (!standalone || visual.turn != entry.turn) {
            selection.wake();
        }
        // Rotate from a single metadata mark: the client clip changes angles and the neck
        // compensation together. No actor movement, interpolation or second skin load.
        if (visual.turn != entry.turn) {
            send(player, protocol::setFramedHeadOrientation(visual.actor.id, visual.face, entry.turn));
            visual.turn = entry.turn;
        }
        if (!standalone) {
            return {};
        }
        auto result  = entry.masked;
        entry.remask = false;
        return result;
    }

    [[nodiscard]] std::optional<std::string>
    observe(const Player& player, const NetworkIdentifier& address, int id, std::string_view payload) {
        const bool chunk = id == protocol::kFrameLevelChunkPacketId || id == protocol::kFrameSubChunkPacketId;
        if (sending
            || (!chunk && id != protocol::kFrameBlockActorPacketId
                && id != static_cast<int>(protocol::PacketId::ChangeDimension))) {
            return {};
        }

        auto audience = mViewers.find(address);
        if (id == static_cast<int>(protocol::PacketId::ChangeDimension)) {
            if (audience != mViewers.end()) {
                reset(player, audience->second, false);
            }
            return {};
        }
        if (!chunk) {
            if (payload.find("ItemFrame") == std::string_view::npos) {
                return {};
            }
            if (const auto update = protocol::decodeFrameUpdate(payload)) {
                return record(player, address, *update, payload, true);
            }
            return {};
        }
        if ((audience == mViewers.end() || audience->second.frames.empty())
            && payload.find("ItemFrame") == std::string_view::npos) {
            return {};
        }

        const int  dim     = player.getDimensionId();
        const auto decoded = id == protocol::kFrameSubChunkPacketId ? protocol::decodeSubChunkFrames(payload)
                                                                    : protocol::decodeLevelChunkFrames(payload);
        if (!decoded || decoded->dimension != dim) {
            return {};
        }

        if (audience != mViewers.end() && audience->second.dimension == dim) {
            const TrackActivity activity{mSchedule, audience->second};
            auto&               frames = audience->second.frames;
            for (auto it = frames.begin(); it != frames.end();) {
                const auto pos = it->first;
                if (!std::ranges::any_of(decoded->coverage, [&](const auto& part) { return part.contains(pos); })
                    || std::ranges::any_of(decoded->updates,
                                           [&](const auto& update) { return update.position == pos; })) {
                    ++it;
                    continue;
                }
                // A full replacement or an all-air subchunk overwrites the client's frame state.
                audience->second.selection.invalidate();
                mBlocks.invalidate(dim, pos);
                retire(player, pos, it->second, false);
                it = frames.erase(it);
            }
        }
        for (const auto& update : decoded->updates) {
            (void)record(player, address, update, update.original_payload, false);
        }
        return {}; // Never rewrite terrain/chunk snapshots.
    }

    void refreshAudience(const Player&                 player,
                         Audience&                     audience,
                         const FrameDisplay::LoadSkin& load_skin,
                         ActorId&                      next_actor,
                         protocol::SpawnBatch&         batch) {
        const TrackActivity activity{mSchedule, audience};
        const int           dimension = player.getDimensionId();
        if (audience.dimension != dimension) {
            reset(player, audience, false);
            return;
        }
        if (!player.isAlive()) {
            if (!audience.retiredOnDeath) {
                audience.selection.invalidate();
                for (auto& [pos, entry] : audience.frames) {
                    retire(player, pos, entry, true);
                }
                audience.retiredOnDeath = true;
            }
            return;
        }
        audience.retiredOnDeath = false;
        auto&      selection    = audience.selection;
        const auto here         = native::feet(player);
        const auto tick         = mSchedule.tick();
        const bool rank         = selection.needsRanking(here, tick);
        if (!rank && !selection.needsPrune(tick) && !selection.needsVisit(tick)) {
            return;
        }
        const auto& region     = player.getDimension().getBlockSourceFromMainChunkSource();
        const auto  chunkReady = [&](BlockPos pos) {
            if (native::chunkReady(region, pos)) {
                return true;
            }
            mBlocks.invalidate(dimension, pos);
            return false;
        };
        std::array<Entry*, frame::Selection::kMaxVisible> ranked;
        if (rank) {
            ranked = selection.rebuild(
                here,
                tick,
                audience.frames,
                [&](BlockPos pos, Entry& entry, bool restore) { retire(player, pos, entry, restore); },
                chunkReady);
        } else if (selection.needsPrune(tick)) {
            selection.prune(tick, audience.frames, chunkReady);
        }
        if (!selection.needsVisit(tick)) {
            return;
        }

        bool spawned = false;
        bool settled = true;
        selection.wake(); // An interrupted pass must not put pending visuals to sleep.
        const auto positions = selection.positions();
        for (std::size_t i = 0; i < positions.size(); ++i) {
            const auto pos   = positions[i];
            auto&      entry = rank ? *ranked[i] : audience.frames.at(pos);
            if (!entry.visual || !entry.visual->shown || entry.remask) {
                settled = false;
            } else if (!frame::Selection::verificationDue(tick)) {
                continue;
            }
            const auto inspect = [&] { return mBlocks.frame(region, dimension, pos, entry.glow, entry.key); };
            const auto state   = inspect();
            if (!state.loaded) {
                selection.invalidate();
                retire(player, pos, entry, false);
                // The packet may arrive before the native chunk is marked loaded.
                if (frame::Selection::expired(tick, entry.observed_at)) {
                    audience.frames.erase(pos);
                } else {
                    entry.retry_at = tick + 4;
                }
                continue;
            }
            const auto face = state.face;
            if (!face) {
                selection.invalidate();
                retire(player, pos, entry, false);
                audience.frames.erase(pos);
                continue;
            }
            if (entry.visual && entry.visual->face != *face) {
                settled = false;
                retire(player, pos, entry, true);
            }
            try {
                if (!entry.visual) {
                    if (spawned) {
                        continue;
                    }
                    const auto pose = frame::pose(pos, *face, entry.turn);
                    if (!pose) {
                        continue;
                    }
                    const auto skin = load_skin(entry.key);
                    if (!skin) {
                        selection.invalidate();
                        entry.retry_at = tick + kRetryTicks; // Leave unmatched items vanilla.
                        continue;
                    }
                    const WearActor actor{randomActorUuid(), next_actor++};
                    const auto&     list = batch.list(actor.uuid, actor.id, skin);
                    entry.visual         = Visual{
                        actor, tick, *face, entry.turn, protocol::addWornPersona(actor.uuid, actor.id, pose->actor)};
                    send(player, list);
                    spawned = true;
                    continue;
                }
                auto&      visual        = *entry.visual;
                const auto id            = visual.actor.id;
                const auto maskIfCurrent = [&] {
                    // A synchronous block change during an earlier send discards this position's snapshot.
                    if (inspect().face != visual.face) {
                        retire(player, pos, entry, false);
                        return false;
                    }
                    // A failing send may already have hidden the item; retirement must try to restore it.
                    visual.shown = true;
                    send(player, {kBlockActor, entry.masked});
                    return true;
                };
                const auto actions =
                    planFrameRefresh(tick - visual.born, visual.add.has_value(), visual.revealed, visual.shown);
                if (actions.add) {
                    send(player, *visual.add);
                    visual.add.reset();
                }
                if (actions.reveal) {
                    send(player, protocol::reveal(id));
                    visual.revealed = true;
                }
                if (actions.present) {
                    for (const auto& packet : protocol::animateFramedHead(id, *face, entry.turn)) {
                        send(player, packet);
                    }
                    if (!maskIfCurrent()) {
                        continue;
                    }
                    visual.turn  = entry.turn;
                    entry.remask = false;
                } else if (visual.shown && entry.remask) {
                    // Only authoritative chunk replacements, never periodic re-masking.
                    if (visual.turn != entry.turn) {
                        send(player, protocol::setFramedHeadOrientation(id, *face, entry.turn));
                        visual.turn = entry.turn;
                    }
                    if (!maskIfCurrent()) {
                        continue;
                    }
                    entry.remask = false;
                }
            } catch (...) {
                // Leave/restore the vanilla item, and don't resend a failing sequence every tick.
                selection.invalidate();
                retire(player, pos, entry, true);
                entry.retry_at = tick + kRetryTicks;
            }
        }
        if (settled) {
            selection.settle();
        }
    }

    native::SceneBlocks&                            mBlocks;
    std::unordered_map<NetworkIdentifier, Audience> mViewers;
    frame::AudienceSchedule                         mSchedule;
    bool                                            sending = false;
};

FrameDisplay::FrameDisplay(native::SceneBlocks& blocks) : mImpl(std::make_unique<Impl>(blocks)) {}
FrameDisplay::~FrameDisplay() = default;

std::optional<std::string>
FrameDisplay::observe(const Player& player, const NetworkIdentifier& address, int id, std::string_view payload) {
    return mImpl->observe(player, address, id, payload);
}

bool FrameDisplay::needsPlayers() const {
    return mImpl->mSchedule.needsPlayers();
}

void FrameDisplay::refresh(std::span<Player* const> players, const LoadSkin& load_skin, ActorId& next_actor) {
    auto& schedule = mImpl->mSchedule;
    schedule.advance();
    if (schedule.prejoinsDue()) {
        std::erase_if(mImpl->mViewers, [&](const auto& pair) {
            const auto& audience = pair.second;
            if (audience.ready_at || !schedule.prejoinExpired(audience.created)) {
                return false;
            }
            schedule.removePrejoin(audience.created);
            return true;
        });
    }
    if (!schedule.hasReadyAudience()) {
        return;
    }
    protocol::SpawnBatch batch;
    for (const auto* player : players) {
        if (player->getClientSubId() != SubClientId::PrimaryClient) {
            continue;
        }
        if (const auto it = mImpl->mViewers.find(player->getNetworkIdentifier()); it != mImpl->mViewers.end()) {
            auto& audience = it->second;
            if (!audience.frames.empty() && audience.ready_at && schedule.tick() >= audience.ready_at) {
                mImpl->refreshAudience(*player, audience, load_skin, next_actor, batch);
            }
        }
    }
}

void FrameDisplay::join(const Player& player) {
    const auto& address  = player.getNetworkIdentifier();
    auto&       schedule = mImpl->mSchedule;
    auto        it       = mImpl->mViewers.find(address);
    if (it == mImpl->mViewers.end()) {
        if (mImpl->mViewers.size() >= kMaxViewers) {
            return;
        }
        mImpl->mViewers.try_emplace(address, Impl::Audience{player.getDimensionId(), {}, schedule.readyAfterWarmup()});
        return;
    }
    auto&                     audience = it->second;
    const Impl::TrackActivity activity{schedule, audience};
    if (!audience.ready_at) {
        schedule.removePrejoin(audience.created);
    }
    audience.ready_at = schedule.readyAfterWarmup();
}

void FrameDisplay::forget(const Player& player) {
    const auto it = mImpl->mViewers.find(player.getNetworkIdentifier());
    if (it == mImpl->mViewers.end()) {
        return;
    }
    const auto& audience = it->second;
    if (!audience.ready_at) {
        mImpl->mSchedule.removePrejoin(audience.created);
    }
    mImpl->mSchedule.changeReadiness(audience.indexedReadyAt, 0);
    mImpl->mViewers.erase(it);
}

void FrameDisplay::clear(std::span<Player* const> players) {
    for (const auto* player : players) {
        if (player->getClientSubId() != SubClientId::PrimaryClient) {
            continue;
        }
        if (const auto it = mImpl->mViewers.find(player->getNetworkIdentifier()); it != mImpl->mViewers.end()) {
            mImpl->reset(*player, it->second, true);
        }
    }
    mImpl->mViewers.clear();
    mImpl->mSchedule.clear();
}

} // namespace leviskull
