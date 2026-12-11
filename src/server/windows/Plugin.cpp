#include "Appearance.h"
#include "BedrockLookup.h"
#include "ChunkCache.h"
#include "CommandAccess.h"
#include "FrameDisplay.h"
#include "FrameWire.h"
#include "JavaWorker.h"
#include "Messages.h"
#include "Native.h"
#include "Packets.h"
#include "SkinCache.h"
#include "StandDisplay.h"
#include "Wear.h"
#include "WearAudience.h"

#include "ll/api/Versions.h"
#include "ll/api/base/Containers.h"
#include "ll/api/command/CommandHandle.h"
#include "ll/api/command/CommandRegistrar.h"
#include "ll/api/event/EventBus.h"
#include "ll/api/event/player/PlayerDisconnectEvent.h"
#include "ll/api/event/player/PlayerJoinEvent.h"
#include "ll/api/event/player/PlayerPlaceBlockEvent.h"
#include "ll/api/event/player/PlayerRespawnEvent.h"
#include "ll/api/event/server/ServerStartedEvent.h"
#include "ll/api/event/server/ServerStoppingEvent.h"
#include "ll/api/event/world/BlockChangedEvent.h"
#include "ll/api/event/world/ServerLevelTickEvent.h"
#include "ll/api/i18n/I18n.h"
#include "ll/api/mod/RegisterHelper.h"
#include "ll/api/service/Bedrock.h"
#include "mc/legacy/ActorRuntimeID.h"
#include "mc/network/NetworkIdentifier.h"
#include "mc/server/ServerLevel.h"
#include "mc/server/ServerPlayer.h"
#include "mc/server/commands/CommandOrigin.h"
#include "mc/world/item/ItemStack.h"
#include "mc/world/level/dimension/Dimension.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <climits>
#include <cmath>
#include <exception>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <numbers>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace leviskull {
namespace {

namespace msg = messages;

constexpr std::uint64_t kRefreshTicks = 5;
constexpr int           kRadius       = 24;
using native::kFirstActor;
using native::send;
constexpr auto          kAvatarRejoinWait        = std::chrono::seconds(60);
constexpr auto          kAvatarLifetime          = std::chrono::seconds(60);
constexpr auto          kPackHandshakeLifetime   = std::chrono::seconds(90);
constexpr std::uint64_t kPersonaHeadRevealFrames = 4;
constexpr std::uint64_t kWearReconcileTicks      = 20;

using Clock        = std::chrono::steady_clock;
using PlacementKey = std::pair<int, BlockPos>;
struct PendingChange {
    bool                expect_head;
    std::optional<Head> placement;
};

struct AvatarAnchor {
    Point position;
    float yaw;
};

struct AvatarActor {
    ActorUuid                               uuid;
    ActorId                                 actor;
    Clock::time_point                       expires;
    std::shared_ptr<const AvatarAppearance> appearance;
    AvatarAnchor                            anchor;
    AvatarSkinIds                           ids;
    AvatarForm                              form;
    std::uint64_t                           reveal_frame;
    bool                                    revealed = false;
};

struct AvatarRequest {
    Clock::time_point expires;
    AvatarSkinIds     ids;
    AvatarForm        form;
};

struct BedrockRequest {
    std::string key;
    std::string display_name;
};

struct Viewer {
    WearView                      wear;
    HelmetWear                    helmet;
    HeadView                      view;
    std::optional<int>            dimension;
    std::uint64_t                 ready_frame = 0;
    std::optional<JavaKey>        java_request;
    std::optional<BedrockRequest> bedrock_request;
    std::optional<AvatarRequest>  avatar_request;
    std::optional<AvatarActor>    avatar;
    bool                          head_mask = false;
};

std::vector<Player*> onlinePlayers() {
    std::vector<Player*> players;
    if (const auto world = ll::service::getLevel()) {
        world->forEachPlayer([&](Player& player) {
            players.push_back(&player);
            return true;
        });
    }
    return players;
}

class TickPlayers {
public:
    [[nodiscard]] std::span<Player* const> get() {
        if (!mPlayers) {
            mPlayers = onlinePlayers();
        }
        return *mPlayers;
    }

private:
    std::optional<std::vector<Player*>> mPlayers;
};

Player* findPlayer(std::string_view name) {
    const auto world = ll::service::getLevel();
    if (!world) {
        return nullptr;
    }
    Player* result = nullptr;
    world->forEachPlayer([&](Player& player) {
        const auto lower = [](unsigned char c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; };
        if (std::ranges::equal(player.getRealName(), name, [&](char a, char b) { return lower(a) == lower(b); })) {
            result = &player;
            return false;
        }
        return true;
    });
    return result;
}
void removeHeadActor(const Player& viewer, const HeadActor& actor) {
    for (const auto& packet : protocol::despawnAvatar(actor.uuid, actor.id)) {
        send(viewer, packet);
    }
}

void clearView(const Player& viewer, Viewer& state) {
    state.view.clear([&viewer](const HeadActor& actor) { removeHeadActor(viewer, actor); });
}

AvatarAnchor previewAnchor(const Player& player) {
    const auto feet  = native::feet(player);
    const auto yaw   = player.getRotation().y;
    const auto angle = yaw * std::numbers::pi_v<float> / 180.0F;
    return {{feet.x - std::sin(angle) * 3.0F, feet.y, feet.z + std::cos(angle) * 3.0F}, yaw + 180.0F};
}

msg::Language serverLanguage() {
    return msg::fromLocale(ll::i18n::getDefaultLocaleCode());
}

template <typename Phrase, typename... Args>
void reply(const Player& player, const Phrase& phrase, const Args&... args) {
    player.sendMessage(phrase.get(serverLanguage(), args...));
}

template <typename Phrase, typename... Args>
void replyError(const Player& player, const Phrase& phrase, const Args&... args) {
    reply(player, phrase, args...);
}

void sendUsage(CommandOutput& output, bool persona) {
    const auto language = serverLanguage();
    for (const auto& line : msg::kHelp) {
        output.success(line.get(language));
    }
    if (persona) {
        for (const auto& line : msg::kAvatarHelp) {
            output.success(line.get(language));
        }
    }
}

CommandAccess loadCommandAccess(const std::filesystem::path& path) {
    if (!std::filesystem::exists(path)) {
        return {};
    }
    std::ifstream          input(path, std::ios::binary);
    std::array<char, 4097> buffer;
    input.read(buffer.data(), buffer.size());
    const auto size = static_cast<std::size_t>(input.gcount());
    if (!input.bad() && size < buffer.size()) {
        if (auto access = readCommandAccess({buffer.data(), size})) {
            return *access;
        }
    }
    throw std::runtime_error("invalid or unreadable command-access.json (expected at most 4096 bytes)");
}

msg::Text javaErrorText(JavaError error) {
    switch (error) {
    case JavaError::UnknownPlayer:
        return msg::kJavaPlayerNotFound;
    case JavaError::NoSkin:
        return msg::kJavaNoSkin;
    case JavaError::MissingTexture:
        return msg::kJavaTextureNotFound;
    case JavaError::InvalidTexture:
        return msg::kJavaInvalidTexture;
    case JavaError::Unavailable:
        return msg::kMojangUnavailable;
    }
    return msg::kJavaLookupFailed;
}

msg::Text bedrockErrorText(BedrockError error) {
    switch (error) {
    case BedrockError::InvalidGamertag:
        return msg::kInvalidGamertag;
    case BedrockError::UnknownGamertag:
        return msg::kUnknownGamertag;
    case BedrockError::NoModel:
        return msg::kNoModel;
    case BedrockError::UnsupportedModel:
        return msg::kUnsupportedModel;
    case BedrockError::ResolverUnavailable:
        return msg::kXboxUnavailable;
    case BedrockError::ModelUnavailable:
        return msg::kModelUnavailable;
    }
    return msg::kBedrockLookupFailed;
}

} // namespace

struct CommandArgs {
    std::string mode;
    std::string value;
    std::string target;
};

class LeviSkull {
public:
    static LeviSkull& instance() {
        static LeviSkull mod;
        return mod;
    }

    bool load() {
        constexpr std::string_view required = LEVISKULL_LOADER_VERSION;
        const auto                 runtime  = ll::getLoaderVersion().to_string();
        const auto                 network  = ll::getNetworkProtocolVersion();
        if (runtime == required && network == protocol::kVersion) {
            return true;
        }
        logger().error("LeviSkull requires LeviLamina {} / protocol {}; found {} / {}.",
                       required,
                       protocol::kVersion,
                       runtime,
                       network);
        return false;
    }
    bool unload() { return true; }

    bool enable() {
        try {
            mAccess = {};
            try {
                mAccess = loadCommandAccess(ll::mod::NativeMod::current()->getDataDir() / "command-access.json");
            } catch (const std::exception& error) {
                logger().warn("LeviSkull command access stays operator-only: {}", error.what());
            }
            auto& command = ll::command::CommandRegistrar::getServerInstance().getOrCreateCommand(
                "sk",
                "Get player heads and preview Persona appearances",
                mAccess.members ? CommandPermissionLevel::Any : CommandPermissionLevel::GameDirectors);
            command.overload<CommandArgs>().optional("mode").optional("value").optional("target").execute(
                [this](const CommandOrigin& origin, CommandOutput& output, const CommandArgs& params) {
                    const std::array<std::string_view, 3> args{params.mode, params.value, params.target};
                    auto                                  count = args.size();
                    while (count && args[count - 1].empty()) {
                        --count;
                    }
                    dispatch(origin, output, std::span(args).first(count));
                });
            listen<ll::event::ServerStartedEvent>([this](auto&) {
                try {
                    startWorld();
                } catch (const std::exception& error) {
                    logger().error("LeviSkull startup failed: {}", error.what());
                    stopWorld();
                }
            });
            listen<ll::event::ServerStoppingEvent>([this](auto&) { stopWorld(); });
            listen<ll::event::ServerLevelTickEvent>([this](auto&) { onTick(); });
            listen<ll::event::PlayerJoinEvent>(
                [this](auto& e) {
                    if (mStore && !e.isCancelled()) {
                        onJoin(e.self());
                    }
                },
                ll::event::EventPriority::Lowest);
            listen<ll::event::PlayerDisconnectEvent>([this](auto& e) {
                if (mStore) {
                    onQuit(e.self());
                }
            });
            listen<ll::event::PlayerRespawnEvent>([this](auto& e) {
                if (mStore) {
                    resetViewer(e.self());
                }
            });
            listen<ll::event::PlayerPlacedBlockEvent>(
                [this](auto& e) {
                    if (mStore) {
                        onPlace(e);
                    }
                },
                ll::event::EventPriority::Lowest);
            listen<ll::event::BlockChangedEvent>([this](auto& e) {
                if (mStore) {
                    onBlockChanged(e);
                }
            });

            // Recent LeviLamina versions enable mods after ServerStartedEvent.
            if (ll::service::getLevel()) {
                startWorld();
            }
            return true;
        } catch (const std::exception& error) {
            logger().error("LeviSkull startup failed: {}", error.what());
            disable();
            return false;
        }
    }

    bool disable() {
        stopWorld();
        for (const auto& listener : mListeners) {
            ll::event::EventBus::getInstance().removeListener(listener);
        }
        mListeners.clear();
        return true;
    }

private:
    template <class Event, class Fn>
    void listen(Fn&& fn, ll::event::EventPriority priority = ll::event::EventPriority::Normal) {
        auto listener = ll::event::EventBus::getInstance().emplaceListener<Event>(
            std::forward<Fn>(fn), priority, ll::mod::NativeMod::current());
        if (!listener) {
            throw std::runtime_error("LeviSkull failed to register a server event");
        }
        mListeners.push_back(std::move(listener));
    }

    static ll::io::Logger& logger() { return ll::mod::NativeMod::current()->getLogger(); }

    void startWorld() {
        if (mStore || !ll::service::getLevel()) {
            return;
        }
        if (!native::selfTest()) {
            throw std::runtime_error("Bedrock item/packet smoke test failed");
        }
        const auto& data = ll::mod::NativeMod::current()->getDataDir();
        std::filesystem::create_directories(data);
        mStore.emplace(data / kStoreFilename);
        for (const auto& [dim, chunk] : mStore->occupiedChunks()) {
            mChunks.load(dim, chunk);
        }
        std::error_code ec;
        mOfflineBedrock = std::filesystem::is_regular_file(data / "bedrock-offline.enabled", ec);
        if (mOfflineBedrock) {
            logger().info("{}", msg::kOfflineEnabled.get(serverLanguage()));
        }
        native::startObserving(
            [this](const auto& address, const auto& observation) { onNetwork(address, observation); },
            [this](const auto& address, const auto* player, int id, std::string_view body) {
                return onScenePacket(address, player, id, body);
            });
        mObserving = true;
        for (const auto* player : onlinePlayers()) {
            mViewers[player->getUuid()].ready_frame = mFrame + 1;
            mWearAudience.addPlayer(*player);
            joinDisplays(*player);
        }
        logger().info("LeviSkull ready (Bedrock 26.60 / protocol 2225); {}", data.string());
    }

    void stopWorld() {
        if (mObserving) {
            native::stopObserving();
            mObserving = false;
        }
        if (!mStore) {
            return;
        }
        mBedrock.reset();
        mJava.reset();
        clearDisplays();
        try {
            commitPending();
            for (const auto* player : onlinePlayers()) {
                if (const auto it = mViewers.find(player->getUuid()); it != mViewers.end()) {
                    removeAvatar(*player, it->second);
                    clearView(*player, it->second);
                    clearWear(*player, it->second);
                }
            }
        } catch (const std::exception& error) {
            logger().error("{}", msg::kShutdownSaveFailed.get(serverLanguage(), error.what()));
        }
        mWearAudience.clear();
        mWearDirty.clear();
        mActiveWear.clear();
        mHadWorn = false;
        mAvatarRejoins.clear();
        {
            const std::scoped_lock lock(mPackMutex);
            mHeadMaskConnections.clear();
        }
        mViewers.clear();
        mChunks.clear();
        mPending.clear();
        mDimensions.clear();
        mSkins.clear();
        mStore.reset();
    }

    void dispatch(const CommandOrigin& origin, CommandOutput& output, std::span<const std::string_view> args) {
        const bool director = origin.getPermissionsLevel() >= CommandPermissionLevel::GameDirectors;
        if (!mAccess.mayUse(director)) {
            output.error(msg::kCommandPermission.get(serverLanguage()));
            return;
        }
        const bool persona = mAccess.mayUsePersona(director);
        const auto mode    = args.empty() ? std::string_view{} : args.front();
        if (mode == "help") {
            sendUsage(output, persona);
            return;
        }
        auto* entity = origin.getEntity();
        if (!entity || entity->getEntityTypeId() != ActorType::Player) {
            output.error(msg::kInGameOnly.get(serverLanguage()));
            return;
        }
        auto* player = static_cast<Player*>(entity);
        if (!mStore || !mViewers.contains(player->getUuid())) {
            output.error(msg::kClientNotReady.get(serverLanguage()));
            return;
        }

        try {
            if (mode == "avatar") {
                if (persona) {
                    handleAvatar(*player, output, args);
                } else {
                    output.error(msg::kAvatarPermission.get(serverLanguage()));
                }
                return;
            }
            if (mode == "java" || mode == "texture") {
                if (args.size() != 2) {
                    sendUsage(output, persona);
                } else {
                    requestJava(*player, mode == "java" ? JavaSource::Player : JavaSource::Texture, args[1]);
                }
                return;
            }

            const std::size_t index = mode == "bedrock" ? 1 : 0;
            if (args.size() > index + 1) {
                sendUsage(output, persona);
                return;
            }
            const auto* source = args.size() == index ? player : findPlayer(args[index]);
            if (source) {
                giveBedrockHead(*player, *source);
            } else if (mode == "bedrock") {
                requestBedrock(*player, args[index]);
            } else {
                replyError(*player, msg::kNoOnlinePlayer);
            }
        } catch (const std::exception& error) {
            reportCreateError(*player, error);
        }
    }

    void reportCreateError(Player& sender, const std::exception& error) {
        logger().error("{}", msg::kLogCreateFailed.get(serverLanguage(), error.what()));
        replyError(sender, msg::kCreateFailed);
    }

    void readHelmet(const Player& player, HelmetWear& state) {
        auto key = native::skullKey(player.getArmor(SharedTypes::Legacy::ArmorSlot::Head));
        if (key && !canAnimateSkin(*key)) {
            key.reset();
        }
        state.update(std::move(key), mWearRevision, [&](std::string_view id) { return mSkins.animated(*mStore, id); });
    }

    static void removeWear(const Player& player, const WearActor& actor) {
        for (const auto& packet : protocol::despawnAvatar(actor.uuid, actor.id)) {
            send(player, packet);
        }
    }

    static void clearWear(const Player& player, Viewer& state) {
        state.wear.clear([&](const WearActor& actor) { removeWear(player, actor); });
    }

    void refreshWear(TickPlayers& audience) {
        ++mWearTick;
        const bool reconcile = mTicks % kWearReconcileTicks == 0;
        mWearAudience.takeEquipmentChanges(mWearDirty);
        if (!reconcile && mWearDirty.empty() && !mHadWorn) {
            return;
        }
        const bool previously_worn = std::exchange(mHadWorn, false);
        try {
            const auto players = audience.get();
            mActiveWear.clear();
            for (const auto* owner : players) {
                const auto it = mViewers.find(owner->getUuid());
                if (it == mViewers.end() || !owner->isAlive()) {
                    continue;
                }
                const auto runtime = owner->getRuntimeID().rawID;
                auto&      helmet  = it->second.helmet;
                if (reconcile || mWearDirty.contains(runtime)) {
                    readHelmet(*owner, helmet);
                }
                if (!helmet.visual()) {
                    continue;
                }
                mHadWorn = true;
                if (it->second.ready_frame > mFrame || owner->isSneaking() || owner->isGliding() || owner->isFlying()
                    || owner->isInWater() || owner->isSpectator()) {
                    continue;
                }
                const auto& address  = owner->getNetworkIdentifier();
                const auto  feet     = native::feet(*owner);
                const auto& rotation = owner->getRotation();
                const auto  pose     = wearPose(feet, rotation.x, rotation.y);
                if (pose) {
                    mActiveWear.push_back({{runtime, address, static_cast<int>(owner->getDimensionId()), feet},
                                           {helmet.revision(), *pose, *helmet.visual()}});
                }
            }
            if (!previously_worn && !mHadWorn) {
                return;
            }
            for (const auto* viewer : players) {
                const auto it = mViewers.find(viewer->getUuid());
                if (it == mViewers.end() || it->second.ready_frame > mFrame) {
                    continue;
                }
                const auto viewer_id = viewer->getRuntimeID().rawID;
                const auto targets   = mActiveWear.empty()
                                           ? WearTargets{}
                                           : mWearAudience.select({viewer_id,
                                                                   viewer->getNetworkIdentifier(),
                                                                   static_cast<int>(viewer->getDimensionId()),
                                                                   native::feet(*viewer)},
                                                                  mActiveWear,
                                                                  kRadius * kRadius);
                it->second.wear.refresh(
                    viewer_id,
                    targets,
                    mNextActor,
                    mWearTick,
                    [&](ActorId id, const WearTarget& target) {
                        const WearActor actor{randomActorUuid(), id};
                        for (const auto& packet :
                             protocol::spawnWornPersona(actor.uuid, id, target.pose, target.skin)) {
                            send(*viewer, packet);
                        }
                        return actor;
                    },
                    [&](ActorId id, const WearPose& pose) { send(*viewer, protocol::moveWornPersona(id, pose)); },
                    [&](ActorId id) { send(*viewer, protocol::reveal(id)); },
                    [&](ActorId id) {
                        for (const auto& packet : protocol::animatePersonaHead(id)) {
                            send(*viewer, packet);
                        }
                    },
                    [&](const WearActor& actor) { removeWear(*viewer, actor); });
            }
        } catch (const std::exception& error) {
            mHadWorn = true;
            logger().error("{}", msg::kRefreshWearFailed.get(serverLanguage(), error.what()));
        }
        mActiveWear.clear();
    }

    void handleAvatar(Player& viewer, CommandOutput& output, std::span<const std::string_view> args) {
        const auto        option        = args.size() >= 2 ? args[1] : std::string_view{};
        const bool        explicit_ids  = option == "original" || option == "named";
        const bool        explicit_form = option == "head" || option == "full";
        const bool        give          = option == "give";
        const bool        rejoin        = option == "rejoin";
        const bool        clear         = option == "clear";
        const std::size_t source_index  = explicit_ids || explicit_form || give ? 2 : 1;
        const bool        self          = args.size() == source_index;
        const auto        ids           = option == "original" ? AvatarSkinIds::Original : AvatarSkinIds::Preview;
        const auto        form          = option == "head" || give ? AvatarForm::Head : AvatarForm::Full;
        if (args.size() > source_index + 1 || ((rejoin || clear) && args.size() != 2)) {
            sendUsage(output, true);
            return;
        }
        auto& state = mViewers.at(viewer.getUuid());
        if (state.ready_frame > mFrame) {
            replyError(viewer, msg::kClientNotReady);
            return;
        }
        state.avatar_request.reset();
        if (clear) {
            removeAvatar(viewer, state);
            reply(viewer, msg::kAvatarCleared);
            return;
        }
        if (form == AvatarForm::Head && !state.head_mask && !give) {
            replyError(viewer, msg::kHeadMaskRequired);
            return;
        }
        if (rejoin) {
            removeAvatar(viewer, state);
            state.avatar_request = AvatarRequest{Clock::now() + kAvatarRejoinWait, ids, form};
            reply(viewer, msg::kAvatarRejoin, kAvatarRejoinWait.count());
            return;
        }
        if (give && self && state.avatar) {
            givePersonaHead(viewer, *state.avatar->appearance);
            return;
        }
        if ((explicit_ids || explicit_form) && self && state.avatar) {
            const auto previous = *state.avatar;
            showAvatar(viewer,
                       state,
                       previous.appearance,
                       explicit_ids ? ids : previous.ids,
                       explicit_form ? form : previous.form,
                       previous.anchor);
            return;
        }
        const auto* source = self ? &viewer : findPlayer(args[source_index]);
        if (!source) {
            replyError(viewer, msg::kNoOnlinePlayer);
            return;
        }
        auto snapshot = native::appearance(*source);
        if (!snapshot) {
            replyError(viewer, msg::kClientNotReady);
        } else if (give) {
            givePersonaHead(viewer, *snapshot);
        } else {
            showAvatar(viewer, state, std::move(snapshot), ids, form, previewAnchor(viewer));
        }
    }

    struct StandConnection {
        StandClientId token;
        std::uint64_t seen;
        bool          joined;
    };

    static bool primary(const Player& player) { return player.getClientSubId() == SubClientId::PrimaryClient; }

    void expireStandConnections() {
        for (auto it = mStandConnections.begin(); it != mStandConnections.end();) {
            if (!it->second.joined && mTicks - it->second.seen > 200) {
                mStands.forget(it->second.token);
                it = mStandConnections.erase(it);
            } else {
                ++it;
            }
        }
    }

    void joinDisplays(const Player& player) {
        if (!primary(player)) {
            return;
        }
        mFrames.join(player);
        const auto& address = player.getNetworkIdentifier();
        auto        it      = mStandConnections.find(address);
        if (it == mStandConnections.end() && mStandConnections.size() < 256) {
            it = mStandConnections.try_emplace(address, StandConnection{mNextStandClient++, mTicks, true}).first;
        }
        if (it != mStandConnections.end()) {
            it->second.joined = true;
            mStands.join(it->second.token);
        }
    }

    void forgetDisplays(const Player& player) {
        if (!primary(player)) {
            return;
        }
        mFrames.forget(player);
        if (auto node = mStandConnections.extract(player.getNetworkIdentifier()); !node.empty()) {
            mStands.forget(node.mapped().token);
        }
    }

    std::optional<std::string>
    onScenePacket(const NetworkIdentifier& address, const Player* player, int id, std::string_view body) {
        std::optional<std::string> stand;
        if (StandDisplay::acceptsPacket(id) && !StandDisplay::sendingSynthetic()) {
            auto it = mStandConnections.find(address);
            if (it == mStandConnections.end() && mStandConnections.size() < 256
                && (id == standprobe::AddActor || id == standprobe::MobArmorEquipment
                    || id == standprobe::SetActorData)) {
                // Preserve equipment or metadata that arrives before birth/PlayerJoin.
                it = mStandConnections.try_emplace(address, StandConnection{mNextStandClient++, mTicks, false}).first;
            }
            if (it != mStandConnections.end()) {
                const auto runtime = id == standprobe::MoveActorAbsolute || id == standprobe::MoveActorDelta
                                         ? standprobe::runtimePrefix(body)
                                         : std::nullopt;
                if (!runtime || mStands.tracksRuntime(it->second.token, *runtime)) {
                    it->second.seen = mTicks;
                    stand           = mStands.observe(it->second.token, id, body, native::sendCurrent);
                }
            }
        }
        if (player
            && (id == protocol::kFrameBlockActorPacketId || id == protocol::kFrameSubChunkPacketId
                || id == protocol::kFrameLevelChunkPacketId || id == standprobe::ChangeDimension)) {
            if (auto frame = mFrames.observe(*player, address, id, body)) {
                return frame;
            }
        }
        return stand;
    }

    void indexStandPlayers(std::span<Player* const> players) {
        for (const auto* player : players) {
            if (!primary(*player)) {
                continue;
            }
            if (const auto it = mStandConnections.find(player->getNetworkIdentifier()); it != mStandConnections.end()) {
                const auto id = it->second.token;
                if (mStandPlayers.try_emplace(id, player).second) {
                    mStandClientIds.push_back(id);
                }
            }
        }
    }

    void sendToStandPlayer(StandClientId id, const protocol::Packet& packet) const {
        if (const auto it = mStandPlayers.find(id); it != mStandPlayers.end()) {
            send(*it->second, packet);
        }
    }

    void refreshDisplays(TickPlayers& audience) {
        if (mTicks % 40 == 0) {
            expireStandConnections();
        }
        const bool hasStands = mStands.needsClients();
        const bool hasFrames = mFrames.needsPlayers();
        const auto players   = hasStands || hasFrames ? audience.get() : std::span<Player* const>{};
        const auto load      = [this](std::string_view key) { return mSkins.animated(*mStore, key); };
        try {
            if (hasStands) {
                indexStandPlayers(players);
            }
            mStands.refresh(
                mStandClientIds, load, mNextActor, [this](StandClientId id, const protocol::Packet& packet) {
                    sendToStandPlayer(id, packet);
                });
        } catch (const std::exception& error) {
            logger().warn("LeviSkull armor-stand display refresh: {}", error.what());
        }
        mStandPlayers.clear();
        mStandClientIds.clear();
        try {
            mFrames.refresh(players, load, mNextActor);
        } catch (const std::exception& error) {
            logger().warn("LeviSkull item-frame display refresh: {}", error.what());
        }
    }

    void clearDisplays() {
        const auto players = onlinePlayers();
        try {
            indexStandPlayers(players);
            mStands.clear([this](StandClientId id, const protocol::Packet& packet) { sendToStandPlayer(id, packet); });
        } catch (const std::exception& error) {
            logger().warn("LeviSkull armor-stand display cleanup: {}", error.what());
        }
        mStandPlayers.clear();
        mStandClientIds.clear();
        try {
            mFrames.clear(players);
        } catch (const std::exception& error) {
            logger().warn("LeviSkull item-frame display cleanup: {}", error.what());
        }
        mStandConnections.clear();
    }

    void onNetwork(const NetworkIdentifier& address, const native::Observation& event) {
        if (event.id != protocol::PacketId::ResourcePackStack) {
            mWearAudience.observe(address, event);
            return;
        }
        const std::scoped_lock lock(mPackMutex);
        const auto             now = Clock::now();
        std::erase_if(mHeadMaskConnections, [&](const auto& entry) { return entry.second <= now; });
        mHeadMaskConnections.erase(address);
        if (event.head_mask && mHeadMaskConnections.size() < 1024) {
            mHeadMaskConnections.emplace(address, now + kPackHandshakeLifetime);
        }
    }

    bool takeHeadMask(const Player& player) {
        const std::scoped_lock lock(mPackMutex);
        auto                   connection = mHeadMaskConnections.extract(player.getNetworkIdentifier());
        return !connection.empty() && connection.mapped() > Clock::now();
    }

    static void removeAvatar(const Player& viewer, Viewer& state) {
        if (!state.avatar) {
            return;
        }
        const auto old = *state.avatar;
        state.avatar.reset();
        for (const auto& packet : protocol::despawnAvatar(old.uuid, old.actor)) {
            send(viewer, packet);
        }
    }

    void refreshAvatar(Player& player, Viewer& state) {
        const auto now = Clock::now();
        if (state.avatar) {
            if (now >= state.avatar->expires) {
                removeAvatar(player, state);
            } else if (!state.avatar->revealed && mFrame >= state.avatar->reveal_frame) {
                send(player, protocol::reveal(state.avatar->actor));
                state.avatar->revealed = true;
            }
        }
        if (state.avatar_request && now >= state.avatar_request->expires) {
            state.avatar_request.reset();
            replyError(player, msg::kAvatarTimeout);
        }
        if (const auto node = mAvatarRejoins.extract(player.getUuid()); !node.empty()) {
            auto snapshot = native::appearance(player);
            if (!snapshot) {
                replyError(player, msg::kClientNotReady);
            } else {
                showAvatar(
                    player, state, std::move(snapshot), node.mapped().ids, node.mapped().form, previewAnchor(player));
            }
        }
    }

    void showAvatar(Player&                                 viewer,
                    Viewer&                                 state,
                    std::shared_ptr<const AvatarAppearance> appearance,
                    AvatarSkinIds                           ids,
                    AvatarForm                              form,
                    AvatarAnchor                            anchor) {
        const auto uuid    = randomActorUuid();
        const auto actor   = mNextActor++;
        const auto packets = protocol::spawnAvatar(uuid, actor, anchor.position, anchor.yaw, *appearance, ids, form);
        removeAvatar(viewer, state);
        // Persona pieces load asynchronously on the client. Avoid immediately showing its fallback skin.
        const auto delay = form == AvatarForm::Head && appearance->persona ? kPersonaHeadRevealFrames : 1;
        state.avatar.emplace(
            uuid, actor, Clock::now() + kAvatarLifetime, appearance, anchor, ids, form, mFrame + delay);
        for (const auto& packet : packets) {
            send(viewer, packet);
        }
        const auto language = serverLanguage();
        const auto detail   = (form == AvatarForm::Head ? msg::kHeadOnly : msg::kFullBody).get(language);
        const auto skin_id  = (ids == AvatarSkinIds::Original ? msg::kOriginalId : msg::kSeparateId).get(language);
        reply(viewer,
              msg::kAvatarShown,
              appearance->persona ? "Persona" : "Bedrock",
              detail,
              skin_id,
              kAvatarLifetime.count());
    }

    void requestBedrock(Player& player, std::string_view name) {
        if (!mOfflineBedrock) {
            replyError(player, msg::kOfflineDisabled);
            return;
        }
        auto key = bedrockGamertag(name);
        if (!key) {
            replyError(player, msg::kInvalidGamertag);
            return;
        }
        const auto it = mViewers.find(player.getUuid());
        if (it == mViewers.end()) {
            replyError(player, msg::kClientNotReady);
            return;
        }
        if (it->second.bedrock_request) {
            reply(player, msg::kBedrockPending);
            return;
        }
        if (!mBedrock) {
            mBedrock.emplace();
        }
        if (!mBedrock->submit(*key)) {
            replyError(player, msg::kBedrockBusy);
            return;
        }
        it->second.bedrock_request = BedrockRequest{std::move(*key), std::string(name)};
        reply(player, msg::kBedrockSearching);
    }

    void deliverBedrock(TickPlayers& audience) {
        if (!mBedrock) {
            return;
        }
        const auto completed = mBedrock->takeCompleted();
        if (completed.empty()) {
            return;
        }
        for (auto* player : audience.get()) {
            const auto viewer = mViewers.find(player->getUuid());
            if (viewer == mViewers.end() || !viewer->second.bedrock_request) {
                continue;
            }
            auto&      request = viewer->second.bedrock_request;
            const auto result  = std::ranges::find(completed, request->key, &BedrockWorker::Completion::key);
            if (result == completed.end()) {
                continue;
            }
            auto name = std::move(request->display_name);
            request.reset();
            try {
                if (const auto* model = std::get_if<HeadModel>(result->result.get())) {
                    if (const auto id = mStore->saveModel(*model)) {
                        giveHeadItem(*player, *id, msg::kPlayerHead.get(serverLanguage(), name));
                    } else {
                        replyError(*player, msg::kModelSaveFailed);
                    }
                } else {
                    replyError(*player, bedrockErrorText(std::get<BedrockError>(*result->result)));
                }
            } catch (const std::exception& error) {
                reportCreateError(*player, error);
            }
        }
    }

    void requestJava(Player& player, JavaSource source, std::string_view value) {
        auto key = makeJavaKey(source, value);
        if (!key) {
            replyError(player, source == JavaSource::Player ? msg::kBadJavaName : msg::kBadTextureInput);
            return;
        }
        const auto it = mViewers.find(player.getUuid());
        if (it == mViewers.end()) {
            replyError(player, msg::kClientNotReady);
            return;
        }
        if (it->second.java_request) {
            reply(player, msg::kJavaPending);
            return;
        }
        if (!mJava) {
            mJava.emplace();
        }
        if (!mJava->submit(*key)) {
            replyError(player, msg::kJavaBusy);
            return;
        }
        it->second.java_request = std::move(*key);
        reply(player, msg::kJavaSearching);
    }

    void deliverJava(TickPlayers& audience) {
        if (!mJava) {
            return;
        }
        const auto completed = mJava->takeCompleted();
        if (completed.empty()) {
            return;
        }
        for (auto* player : audience.get()) {
            const auto it = mViewers.find(player->getUuid());
            if (it == mViewers.end() || !it->second.java_request) {
                continue;
            }
            const auto result = std::ranges::find(completed, *it->second.java_request, &JavaCompletion::key);
            if (result == completed.end()) {
                continue;
            }
            it->second.java_request.reset();
            try {
                if (const auto* skin = std::get_if<JavaSkin>(result->result.get())) {
                    const auto language = serverLanguage();
                    const auto title    = skin->player_name.empty() ? std::string(msg::kJavaTextureHead.get(language))
                                                                    : msg::kPlayerHead.get(language, skin->player_name);
                    giveHead(*player, skin->texture, title);
                } else {
                    replyError(*player, javaErrorText(std::get<JavaError>(*result->result)));
                }
            } catch (const std::exception& error) {
                reportCreateError(*player, error);
            }
        }
    }

    void giveBedrockHead(Player& player, const Player& source) {
        if (const auto texture = native::texture(source)) {
            giveHead(player, *texture, msg::kPlayerHead.get(serverLanguage(), source.getRealName()));
        } else {
            replyError(player, msg::kUnsupportedBedrockSkin);
        }
    }

    void giveHead(Player& player, const Texture& texture, std::string_view title) {
        mStore->saveClassic(texture);
        giveHeadItem(player, texture.key, title);
    }

    void givePersonaHead(Player& player, const AvatarAppearance& appearance) {
        if (!appearance.persona) {
            replyError(player, msg::kNotPersona);
            return;
        }
        const auto key = mStore->savePersona(appearance);
        if (!key) {
            replyError(player, msg::kPersonaSaveFailed);
            return;
        }
        giveHeadItem(player, *key, msg::kPersonaHead.get(serverLanguage()));
    }

    void giveHeadItem(Player& player, const std::string& key, std::string_view title) {
        mSkins.noticeSaved(key);
        if (native::give(player, key, title)) {
            reply(player, msg::kIssued, title);
        } else {
            replyError(player, msg::kInventoryFull);
        }
    }

    const std::string& dimensionKey(Dimension& dimension) {
        const int id = dimension.getDimensionId();
        if (const auto it = mDimensions.find(id); it != mDimensions.end()) {
            return it->second;
        }
        return mDimensions.emplace(id, ll::service::getLevel()->getLevelId() + ':' + dimension.mTypeId.get())
            .first->second;
    }

    void onPlace(ll::event::PlayerPlacedBlockEvent& event) {
        if (!native::headBlock(event.placedBlock())) {
            return;
        }
        const auto&    player = event.self();
        const auto&    block  = event.pos();
        const BlockPos pos{block.x, block.y, block.z};
        const auto [dx, dz] = native::headWallSide(event.placedBlock());
        std::optional<Head> placement;
        if (auto key = native::skullKey(player.getSelectedItem()); key && mStore->hasSkin(*key)) {
            placement = Head{std::move(*key), headFacing(player.getRotation().y, dx, dz)};
        }
        mPending.insert_or_assign({player.getDimensionId(), pos}, PendingChange{true, std::move(placement)});
    }

    void onBlockChanged(ll::event::BlockChangedEvent& event) {
        if (event.layer() != 0) {
            return;
        }
        const auto& pos = event.pos();
        if (!native::headBlock(event.previousBlock()) || native::headBlock(event.newBlock())) {
            return;
        }
        mPending.insert_or_assign({event.blockSource().getDimensionId(), {pos.x, pos.y, pos.z}},
                                  PendingChange{false, std::nullopt});
    }

    void commitPending() {
        const auto world = ll::service::getLevel();
        if (mPending.empty() || !world) {
            return;
        }
        world->forEachDimension([&](Dimension& dimension) {
            const int dim = dimension.getDimensionId();
            auto      it  = mPending.lower_bound({dim, {INT_MIN, INT_MIN, INT_MIN}});
            if (it == mPending.end() || it->first.first != dim) {
                return true;
            }
            const auto& name   = dimensionKey(dimension);
            const auto& region = dimension.getBlockSourceFromMainChunkSource();
            while (it != mPending.end() && it->first.first == dim) {
                const auto& pos    = it->first.second;
                const auto& change = it->second;
                const auto  chunk  = chunkPosition(pos);
                if (native::loaded(region, pos) && native::hasHead(region, pos) == change.expect_head) {
                    if (change.placement) {
                        mStore->setHead(name, pos, *change.placement);
                        mChunks.load(name, chunk);
                        mChunks.invalidate(name, chunk);
                    } else if (mChunks.contains(name, chunk)) {
                        mStore->eraseHead(name, pos);
                        if (mStore->hasHeads(name, chunk)) {
                            mChunks.invalidate(name, chunk);
                        } else {
                            mChunks.unload(name, chunk);
                        }
                    }
                }
                it = mPending.erase(it);
            }
            return true;
        });
        mPending.clear();
    }

    void onJoin(Player& player) {
        auto& state       = mViewers[player.getUuid()];
        state.ready_frame = mFrame + 1;
        state.head_mask   = takeHeadMask(player);
        mWearAudience.addPlayer(player);
        joinDisplays(player);
    }

    void onQuit(Player& player) {
        mWearAudience.forgetPlayer(player);
        forgetDisplays(player);
        const auto id = player.getUuid();
        mAvatarRejoins.erase(id);
        if (auto node = mViewers.extract(id); !node.empty()) {
            const auto& request = node.mapped().avatar_request;
            if (request && Clock::now() < request->expires) {
                mAvatarRejoins.emplace(id, *request);
            }
        }
    }

    void resetViewer(Player& player) {
        mWearAudience.addPlayer(player);
        if (const auto it = mViewers.find(player.getUuid()); it != mViewers.end()) {
            auto& state = it->second;
            state.helmet.reset();
            state.avatar_request.reset();
            removeAvatar(player, state);
            clearView(player, state);
            clearWear(player, state);
            state.dimension.reset();
            state.ready_frame = mFrame + 2;
        }
    }

    void onTick() {
        if (!mStore) {
            return;
        }
        native::setSceneThread();
        ++mTicks;
        TickPlayers audience;
        refreshDisplays(audience);
        if (mTicks % kRefreshTicks == 0) {
            refresh(audience);
        } else if (!mPending.empty()) {
            try {
                commitPending();
            } catch (const std::exception& error) {
                logger().error("{}", msg::kRefreshFailed.get(serverLanguage(), error.what()));
            }
        }
        if (!mViewers.empty()) {
            refreshWear(audience);
        }
    }

    void refresh(TickPlayers& audience) {
        ++mFrame;
        try {
            commitPending();
            if (!mAvatarRejoins.empty()) {
                const auto now = Clock::now();
                std::erase_if(mAvatarRejoins, [&](const auto& e) { return e.second.expires <= now; });
            }
            mChunks.evictUnused(mFrame);
            if (mViewers.empty()) {
                return;
            }
            deliverJava(audience);
            deliverBedrock(audience);
            for (auto* player : audience.get()) {
                const auto it = mViewers.find(player->getUuid());
                if (it == mViewers.end()) {
                    continue;
                }
                const int dimension = player->getDimensionId();
                auto&     state     = it->second;
                if (mWearAudience.takeDimensionChange(player->getNetworkIdentifier())
                    || (state.dimension && *state.dimension != dimension)) {
                    resetViewer(*player);
                }
                if (state.ready_frame <= mFrame) {
                    refreshAvatar(*player, state);
                    refreshViewer(*player, state);
                }
            }
        } catch (const std::exception& error) {
            logger().error("{}", msg::kRefreshFailed.get(serverLanguage(), error.what()));
        }
    }

    void refreshViewer(const Player& player, Viewer& state) {
        auto& dimension    = player.getDimension();
        state.dimension    = dimension.getDimensionId();
        const auto& region = dimension.getBlockSourceFromMainChunkSource();
        const auto& name   = dimensionKey(dimension);
        auto        center = native::feet(player);
        center.x -= 0.5F;
        center.z -= 0.5F;
        const auto nearby = mChunks.nearby(
            name,
            center,
            kRadius,
            NearbyHeads::Capacity,
            [&](ChunkPos chunk) { return mStore->loadChunk(name, chunk); },
            [&](BlockPos pos, const Head&) { return native::hasHead(region, pos); },
            mFrame);
        state.view.refresh(
            nearby,
            mNextActor,
            mFrame,
            1,
            [&](ActorId actor, BlockPos pos, const Head& head) -> std::optional<HeadActor> {
                const auto skin = mSkins.get(*mStore, head.skin_key);
                if (!skin) {
                    return std::nullopt;
                }
                const auto uuid = randomActorUuid();
                if (const auto* model = std::get_if<HeadModel>(skin.get())) {
                    for (const auto& packet : protocol::spawnModel(uuid,
                                                                   actor,
                                                                   modelPosition(pos, head.facing),
                                                                   head.facing.yaw,
                                                                   head.skin_key,
                                                                   *model,
                                                                   protocol::kSkinEngineVersion)) {
                        send(player, packet);
                    }
                    return HeadActor{actor, mFrame + 2, uuid};
                }
                const auto* persona = std::get_if<PersonaSnapshot>(skin.get());
                const bool  masked  = persona && state.head_mask;
                const auto& wire =
                    persona ? (masked ? persona->wire : persona->animated()) : std::get<ClassicVisual>(*skin).wire;
                const auto mode = masked ? protocol::PersonaPlacement::Masked : protocol::PersonaPlacement::Animated;
                for (const auto& packet : protocol::spawnPlacedPersona(uuid, actor, pos, head.facing, wire, mode)) {
                    send(player, packet);
                }
                const auto reveal = mFrame + kPersonaHeadRevealFrames;
                return HeadActor{actor, reveal, uuid, masked ? 0 : reveal + 2};
            },
            [&](ActorId actor) { send(player, protocol::reveal(actor)); },
            [&](const HeadActor& actor) { removeHeadActor(player, actor); },
            [&](ActorId actor) {
                for (const auto& packet : protocol::animatePersonaHead(actor)) {
                    send(player, packet);
                }
            });
    }

    std::optional<Store>                                     mStore;
    std::optional<JavaWorker>                                mJava;
    std::optional<BedrockWorker>                             mBedrock;
    bool                                                     mOfflineBedrock = false;
    CommandAccess                                            mAccess;
    std::vector<ll::event::ListenerPtr>                      mListeners;
    bool                                                     mObserving = false;
    WearAudience                                             mWearAudience;
    EquipmentChanges::Ids                                    mWearDirty;
    std::vector<ActiveWear<NetworkIdentifier>>               mActiveWear;
    std::uint64_t                                            mWearTick = 0, mWearRevision = 0;
    bool                                                     mHadWorn = false;
    std::map<PlacementKey, PendingChange>                    mPending;
    ChunkCache                                               mChunks;
    FrameDisplay                                             mFrames;
    StandDisplay                                             mStands;
    ll::SmallDenseMap<StandClientId, const Player*>          mStandPlayers;
    std::vector<StandClientId>                               mStandClientIds;
    std::unordered_map<NetworkIdentifier, StandConnection>   mStandConnections;
    StandClientId                                            mNextStandClient = 1;
    std::unordered_map<int, std::string>                     mDimensions;
    std::map<mce::UUID, AvatarRequest>                       mAvatarRejoins;
    std::mutex                                               mPackMutex;
    std::unordered_map<NetworkIdentifier, Clock::time_point> mHeadMaskConnections;
    SkinCache                                                mSkins;
    std::unordered_map<mce::UUID, Viewer>                    mViewers;
    std::uint64_t                                            mTicks = 0, mFrame = 0;
    ActorId                                                  mNextActor = kFirstActor;
};

} // namespace leviskull

LL_REGISTER_MOD(leviskull::LeviSkull, leviskull::LeviSkull::instance());
