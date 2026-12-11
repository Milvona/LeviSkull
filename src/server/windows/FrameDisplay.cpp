#include "FrameDisplay.h"

#include "Appearance.h"
#include "FrameLifecycle.h"
#include "FramePose.h"
#include "FrameWire.h"
#include "Native.h"

#include "mc/deps/nbt/CompoundTag.h"
#include "mc/deps/nbt/StringTag.h"
#include "mc/network/NetworkIdentifier.h"
#include "mc/world/actor/player/Player.h"
#include "mc/world/level/BlockSource.h"
#include "mc/world/level/block/Block.h"
#include "mc/world/level/block/VanillaStates.h"
#include "mc/world/level/block/actor/ItemFrameBlockActor.h"
#include "mc/world/level/chunk/LevelChunk.h"
#include "mc/world/level/dimension/Dimension.h"

#include <algorithm>
#include <map>
#include <unordered_map>
#include <utility>

namespace leviskull {
namespace {

constexpr std::string_view kFrame     = "minecraft:frame";
constexpr std::string_view kGlowFrame = "minecraft:glow_frame";
constexpr std::string_view kHeadItem  = "minecraft:player_head";

constexpr auto          kBlockActor = static_cast<protocol::PacketId>(protocol::kFrameBlockActorPacketId);
constexpr std::size_t   kMaxViewers = 256, kMaxFrames = 128, kMaxVisible = 16;
constexpr std::size_t   kMaxOverlayBytes = 4096;
constexpr float         kRadius          = 32.0F;
constexpr std::uint64_t kJoinWarmup      = 20;
constexpr std::uint64_t kRetryTicks      = 200;

const ItemFrameBlockActor* itemFrame(const BlockActor* actor) {
    if (!actor) {
        return nullptr;
    }
    const auto type = actor->getType();
    return type == BlockActorType::ItemFrame || type == BlockActorType::GlowItemFrame
               ? static_cast<const ItemFrameBlockActor*>(actor)
               : nullptr;
}

std::optional<std::string_view> frameSkinKey(const ItemInstance& item) {
    if (!item.mUserData) {
        return std::nullopt;
    }
    const auto* tag = item.mUserData->get(kSkinTag);
    if (!tag || tag->getId() != Tag::Type::String) {
        return std::nullopt;
    }
    const auto& key = static_cast<const StringTag&>(*tag);
    if (item.isNull() || item.getTypeName() != kHeadItem) {
        return std::nullopt;
    }
    return std::string_view{key.data(), key.size()};
}

bool frameLoaded(const BlockSource& region, BlockPos pos) {
    const auto* chunk = region.getChunkAt(::BlockPos{pos.x, pos.y, pos.z});
    return chunk && chunk->mLoadState.get().load(std::memory_order_acquire) == ChunkState::Loaded;
}

std::optional<int> frameFace(const BlockSource& region, BlockPos pos, bool glow) {
    const auto& block = region.getBlock(::BlockPos{pos.x, pos.y, pos.z});
    if (block.getTypeName() != (glow ? kGlowFrame : kFrame)) {
        return std::nullopt;
    }
    const auto face = block.getState<int>(VanillaStates::FacingDirection());
    return face && *face >= 0 && *face < frame::kFaces ? face : std::nullopt;
}

bool matchesFrameItem(const BlockSource& region, BlockPos pos, std::string_view key, bool glow) {
    const auto* actor = itemFrame(region.getBlockEntity(::BlockPos{pos.x, pos.y, pos.z}));
    return actor && (actor->getType() == BlockActorType::GlowItemFrame) == glow
           && frameSkinKey(actor->mItem.get()) == key;
}

constexpr Point blockCenter(BlockPos pos) {
    return {static_cast<float>(pos.x) + 0.5F, static_cast<float>(pos.y) + 0.5F, static_cast<float>(pos.z) + 0.5F};
}

} // namespace

class FrameDisplay::Impl {
public:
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
        std::uint64_t             ready_at = 0;
        std::uint64_t             created  = 0;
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
                if (frameLoaded(region, pos) && matchesFrameItem(region, pos, entry.key, entry.glow)) {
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
        const int dim = player.getDimensionId();
        for (auto& [pos, entry] : audience.frames) {
            retire(player, pos, entry, restore && dim == audience.dimension);
        }
        audience.frames.clear();
        audience.dimension = dim;
        if (audience.ready_at) {
            audience.ready_at = tick + kJoinWarmup;
        }
    }

    [[nodiscard]] std::optional<std::string> record(const Player&                player,
                                                    const NetworkIdentifier&     address,
                                                    const protocol::FrameUpdate& update,
                                                    std::string_view             original,
                                                    bool                         standalone) {
        const bool custom   = update.skin_key && update.masked_payload && original.size() <= kMaxOverlayBytes
                              && update.masked_payload->size() <= kMaxOverlayBytes;
        auto       audience = viewers.find(address);
        const int  world    = player.getDimensionId();
        if (audience != viewers.end() && audience->second.dimension != world) {
            reset(player, audience->second, false);
        }
        if (audience == viewers.end()) {
            if (!custom || viewers.size() >= kMaxViewers) {
                return {};
            }
            audience = viewers.try_emplace(address, Audience{world, {}, 0, tick}).first;
        }

        auto& frames   = audience->second.frames;
        auto  existing = frames.find(update.position);
        if (existing != frames.end()
            && (!custom || existing->second.key != *update.skin_key || existing->second.glow != update.glow)) {
            retire(player, existing->first, existing->second, false); // Vanilla owns the new item.
            frames.erase(existing);
            existing = frames.end();
        }
        if (!custom) {
            return {};
        }
        if (existing == frames.end()) {
            if (frames.size() >= kMaxFrames) {
                const auto here     = native::feet(player);
                const auto distance = [&](BlockPos pos) { return distanceSquared(here, blockCenter(pos)); };
                const auto far =
                    std::ranges::max_element(frames, {}, [&](const auto& pair) { return distance(pair.first); });
                if (distance(far->first) <= distance(update.position)) {
                    return {};
                }
                retire(player, far->first, far->second, true);
                frames.erase(far);
            }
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
        if (!frameLoaded(region, update.position) || frameFace(region, update.position, entry.glow) != visual.face
            || !matchesFrameItem(region, update.position, entry.key, entry.glow)) {
            retire(player, update.position, entry, false);
            return {}; // A replacement frame needs its own fixed pivot before any swap.
        }
        entry.remask = true;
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

        auto audience = viewers.find(address);
        if (id == static_cast<int>(protocol::PacketId::ChangeDimension)) {
            if (audience != viewers.end()) {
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
        if ((audience == viewers.end() || audience->second.frames.empty())
            && payload.find("ItemFrame") == std::string_view::npos) {
            return {};
        }

        const int  dim     = player.getDimensionId();
        const auto decoded = id == protocol::kFrameSubChunkPacketId ? protocol::decodeSubChunkFrames(payload)
                                                                    : protocol::decodeLevelChunkFrames(payload);
        if (!decoded || decoded->dimension != dim) {
            return {};
        }

        if (audience != viewers.end() && audience->second.dimension == dim) {
            auto& frames = audience->second.frames;
            for (auto it = frames.begin(); it != frames.end();) {
                const auto pos = it->first;
                if (!std::ranges::any_of(decoded->coverage, [&](const auto& part) { return part.contains(pos); })
                    || std::ranges::any_of(decoded->updates,
                                           [&](const auto& update) { return update.position == pos; })) {
                    ++it;
                    continue;
                }
                // A full replacement or an all-air subchunk overwrites the client's frame state.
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
                         ActorId&                      next_actor) {
        if (audience.dimension != static_cast<int>(player.getDimensionId())) {
            reset(player, audience, false);
            return;
        }
        if (!player.isAlive()) {
            for (auto& [pos, entry] : audience.frames) {
                retire(player, pos, entry, true);
            }
            return;
        }
        const auto& region = player.getDimension().getBlockSourceFromMainChunkSource();
        const auto  here   = native::feet(player);
        struct Candidate {
            BlockPos pos;
            Entry*   entry;
            float    distance;
        };
        std::array<Candidate, kMaxFrames> nearby{};
        std::size_t                       count = 0;
        for (auto it = audience.frames.begin(); it != audience.frames.end();) {
            auto& [pos, entry]  = *it;
            const auto d        = distanceSquared(here, blockCenter(pos));
            const bool in_range = d <= kRadius * kRadius && tick >= entry.retry_at;
            // Only selected candidates read the native chunk during face validation.
            if (!in_range && tick % 20 == 0 && tick - entry.observed_at > 40 && !frameLoaded(region, pos)) {
                retire(player, pos, entry, false);
                it = audience.frames.erase(it);
                continue;
            }
            if (in_range) {
                nearby[count++] = {pos, &entry, d};
            } else {
                retire(player, pos, entry, true);
            }
            ++it;
        }

        const std::span candidates(nearby.data(), count);
        const auto      visible = std::min(count, kMaxVisible);
        const auto      rank = [](const Candidate& candidate) { return std::pair{candidate.distance, candidate.pos}; };
        if (count == visible) {
            std::ranges::sort(candidates, {}, rank);
        } else {
            std::ranges::partial_sort(candidates, candidates.begin() + visible, {}, rank);
        }
        for (const auto& candidate : candidates.subspan(visible)) {
            retire(player, candidate.pos, *candidate.entry, true);
        }

        bool spawned = false;
        for (const auto& [pos, selected, _] : candidates.first(visible)) {
            auto&      entry   = *selected;
            const bool recheck = !entry.visual || !entry.visual->shown || tick % 5 == 0;
            if (recheck && !frameLoaded(region, pos)) {
                retire(player, pos, entry, false);
                // The packet may arrive before the native chunk is marked loaded.
                if (tick - entry.observed_at > 40) {
                    audience.frames.erase(pos);
                } else {
                    entry.retry_at = tick + 4;
                }
                continue;
            }
            const auto face = recheck ? frameFace(region, pos, entry.glow) : std::optional(entry.visual->face);
            if (!face || (recheck && !matchesFrameItem(region, pos, entry.key, entry.glow))) {
                retire(player, pos, entry, false);
                audience.frames.erase(pos);
                continue;
            }
            if (entry.visual && entry.visual->face != *face) {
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
                        entry.retry_at = tick + kRetryTicks; // Leave unmatched items vanilla.
                        continue;
                    }
                    const WearActor actor{randomActorUuid(), next_actor++};
                    auto            packets = protocol::spawnWornPersona(actor.uuid, actor.id, pose->actor, *skin);
                    entry.visual            = Visual{actor, tick, *face, entry.turn, std::move(packets[1])};
                    send(player, packets[0]);
                    spawned = true;
                    continue;
                }
                auto&      visual = *entry.visual;
                const auto id     = visual.actor.id;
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
                    // All pending actors recheck the live block face and item before masking above.
                    for (const auto& packet : protocol::animateFramedHead(id, *face, entry.turn)) {
                        send(player, packet);
                    }
                    send(player, {kBlockActor, entry.masked});
                    visual.turn  = entry.turn;
                    visual.shown = true;
                    entry.remask = false;
                } else if (visual.shown && entry.remask) {
                    // Only authoritative chunk replacements, never periodic re-masking.
                    if (visual.turn != entry.turn) {
                        send(player, protocol::setFramedHeadOrientation(id, *face, entry.turn));
                        visual.turn = entry.turn;
                    }
                    send(player, {kBlockActor, entry.masked});
                    entry.remask = false;
                }
            } catch (...) {
                // Leave/restore the vanilla item, and don't resend a failing sequence every tick.
                retire(player, pos, entry, true);
                entry.retry_at = tick + kRetryTicks;
            }
        }
    }

    std::unordered_map<NetworkIdentifier, Audience> viewers;
    std::uint64_t                                   tick    = 0;
    bool                                            sending = false;
};

FrameDisplay::FrameDisplay() : mImpl(std::make_unique<Impl>()) {}
FrameDisplay::~FrameDisplay() = default;

std::optional<std::string>
FrameDisplay::observe(const Player& player, const NetworkIdentifier& address, int id, std::string_view payload) {
    return mImpl->observe(player, address, id, payload);
}

bool FrameDisplay::needsPlayers() const {
    return std::ranges::any_of(mImpl->viewers, [&](const auto& pair) {
        const auto& audience = pair.second;
        return !audience.frames.empty() && audience.ready_at && mImpl->tick + 1 >= audience.ready_at;
    });
}

void FrameDisplay::refresh(std::span<Player* const> players, const LoadSkin& load_skin, ActorId& next_actor) {
    ++mImpl->tick;
    std::erase_if(mImpl->viewers, [&](const auto& pair) {
        const auto& audience = pair.second;
        return !audience.ready_at && mImpl->tick - audience.created > 300;
    });
    for (const auto* player : players) {
        if (player->getClientSubId() != SubClientId::PrimaryClient) {
            continue;
        }
        if (const auto it = mImpl->viewers.find(player->getNetworkIdentifier()); it != mImpl->viewers.end()) {
            auto& audience = it->second;
            if (!audience.frames.empty() && audience.ready_at && mImpl->tick >= audience.ready_at) {
                mImpl->refreshAudience(*player, audience, load_skin, next_actor);
            }
        }
    }
}

void FrameDisplay::join(const Player& player) {
    const auto& address = player.getNetworkIdentifier();
    auto        it      = mImpl->viewers.find(address);
    if (it == mImpl->viewers.end()) {
        if (mImpl->viewers.size() >= kMaxViewers) {
            return;
        }
        it = mImpl->viewers.try_emplace(address, Impl::Audience{player.getDimensionId(), {}, 0, mImpl->tick}).first;
    }
    it->second.ready_at = mImpl->tick + kJoinWarmup;
}

void FrameDisplay::forget(const Player& player) {
    mImpl->viewers.erase(player.getNetworkIdentifier());
}

void FrameDisplay::clear(std::span<Player* const> players) {
    for (const auto* player : players) {
        if (player->getClientSubId() != SubClientId::PrimaryClient) {
            continue;
        }
        if (const auto it = mImpl->viewers.find(player->getNetworkIdentifier()); it != mImpl->viewers.end()) {
            mImpl->reset(*player, it->second, true);
        }
    }
    mImpl->viewers.clear();
}

} // namespace leviskull
