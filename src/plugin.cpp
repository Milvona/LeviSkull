#include "appearance.h"
#include "bedrock_lookup.h"
#include "chunk_cache.h"
#include "command_access.h"
#include "frame_display.h"
#include "java_worker.h"
#include "ll/api/Versions.h"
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
#include "messages.h"
#include "native.h"
#include "packets.h"
#include "skin_cache.h"
#include "stand_display.h"
#include "wear.h"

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
#include <unordered_set>
#include <utility>
#include <vector>

namespace leviskull {
namespace {

namespace msg = messages;

constexpr std::uint64_t kRefreshTicks = 5;
constexpr int kRadius = 24;
constexpr std::size_t kMaxVisible = 16;
using native::kFirstActor;
using native::send;
constexpr auto kAvatarRejoinWait = std::chrono::seconds(60);
constexpr auto kAvatarLifetime = std::chrono::seconds(60);
constexpr auto kPackHandshakeLifetime = std::chrono::seconds(90);
constexpr std::uint64_t kPersonaHeadRevealFrames = 4;
constexpr std::uint64_t kWearReconcileTicks = 20;
constexpr std::size_t kWearViewLimit = 8;

using Clock = std::chrono::steady_clock;
using PlacementKey = std::pair<int, BlockPos>;
struct PendingChange {
    bool expect_head;
    std::optional<Head> placement;
};

struct AvatarAnchor {
    Point position;
    float yaw;
};

struct AvatarActor {
    ActorUuid uuid;
    ActorId actor;
    Clock::time_point expires;
    std::shared_ptr<const AvatarAppearance> appearance;
    AvatarAnchor anchor;
    AvatarSkinIds ids;
    AvatarForm form;
    std::uint64_t reveal_frame;
    bool revealed = false;
};

struct AvatarRequest {
    Clock::time_point expires;
    AvatarSkinIds ids;
    AvatarForm form;
};

class WearAudience {
  public:
    void addPlayer(const Player &player)
    {
        const auto unique = player.getOrCreateUniqueID().rawID;
        const auto runtime = player.getRuntimeID().rawID;
        const std::scoped_lock lock(mutex_);
        if (const auto it = ids_.find(unique); it != ids_.end() && it->second != runtime) {
            forgetRuntime(it->second);
        }
        ids_.insert_or_assign(unique, runtime);
        equipment_.watch(runtime);  // Join, respawn or dimension change: re-read the committed slot.
    }

    void forgetPlayer(const Player &player)
    {
        const auto unique = player.getOrCreateUniqueID().rawID;
        const auto address = player.getNetworkIdentifier();
        const std::scoped_lock lock(mutex_);
        if (const auto it = ids_.find(unique); it != ids_.end()) {
            forgetRuntime(it->second);
            ids_.erase(it);
        }
        viewers_.erase(address);
        changed_.erase(address);
    }

    void observe(const NetworkIdentifier &address, const native::Observation &event)
    {
        using protocol::PacketId;
        const std::scoped_lock lock(mutex_);
        if (event.id == PacketId::MobArmorEquipment) {
            equipment_.mark(event.runtime);
        }
        else if (event.id == PacketId::AddPlayer) {
            auto it = viewers_.find(address);
            if (it == viewers_.end() && viewers_.size() < 1024) {
                it = viewers_.try_emplace(address).first;
            }
            if (it != viewers_.end() && it->second.size() < 1024) {
                it->second.insert(event.runtime);
            }
        }
        else if (event.id == PacketId::RemoveActor) {
            const auto target = ids_.find(event.unique);
            const auto it = viewers_.find(address);
            if (target != ids_.end() && it != viewers_.end()) {
                it->second.erase(target->second);
            }
        }
        else if (event.id == PacketId::ChangeDimension) {
            viewers_.erase(address);
            changed_.insert(address);
        }
    }

    bool takeDimensionChange(const NetworkIdentifier &address)
    {
        const std::scoped_lock lock(mutex_);
        return changed_.erase(address) != 0;
    }

    [[nodiscard]] bool sees(const NetworkIdentifier &address, std::uint64_t runtime) const
    {
        const std::scoped_lock lock(mutex_);
        const auto it = viewers_.find(address);
        return it != viewers_.end() && it->second.contains(runtime);
    }

    [[nodiscard]] EquipmentChanges::Ids takeEquipmentChanges()
    {
        const std::scoped_lock lock(mutex_);
        return equipment_.take();
    }

    void clear()
    {
        const std::scoped_lock lock(mutex_);
        viewers_.clear();
        ids_.clear();
        changed_.clear();
        equipment_ = {};
    }

  private:
    void forgetRuntime(std::uint64_t runtime)
    {
        equipment_.forget(runtime);
        for (auto &[address, known] : viewers_) {
            known.erase(runtime);
        }
    }

    mutable std::mutex mutex_;
    std::unordered_set<NetworkIdentifier> changed_;
    EquipmentChanges equipment_;
    std::unordered_map<ActorId, std::uint64_t> ids_;
    std::unordered_map<NetworkIdentifier, std::unordered_set<std::uint64_t>> viewers_;
};

struct BedrockRequest {
    std::string key;
    std::string display_name;
};

struct Viewer {
    WearView wear;
    HelmetWear helmet;
    HeadView view;
    std::optional<int> dimension;
    std::uint64_t ready_frame = 0;
    std::optional<JavaKey> java_request;
    std::optional<BedrockRequest> bedrock_request;
    std::optional<AvatarRequest> avatar_request;
    std::optional<AvatarActor> avatar;
    bool head_mask = false;
};

std::vector<Player *> onlinePlayers()
{
    std::vector<Player *> players;
    if (const auto world = ll::service::getLevel()) {
        world->forEachPlayer([&](Player &player) {
            players.push_back(&player);
            return true;
        });
    }
    return players;
}

class TickPlayers {
  public:
    [[nodiscard]] std::span<Player *const> get()
    {
        if (!players_) {
            players_ = onlinePlayers();
        }
        return *players_;
    }

  private:
    std::optional<std::vector<Player *>> players_;
};

Player *findPlayer(std::string_view name)
{
    const auto world = ll::service::getLevel();
    if (!world) {
        return nullptr;
    }
    Player *result = nullptr;
    world->forEachPlayer([&](Player &player) {
        const auto lower = [](unsigned char c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; };
        if (std::ranges::equal(player.getRealName(), name,
                               [&](char a, char b) { return lower(a) == lower(b); })) {
            result = &player;
            return false;
        }
        return true;
    });
    return result;
}
void removeHeadActor(const Player &viewer, const HeadActor &actor)
{
    for (const auto &packet : protocol::despawnAvatar(actor.uuid, actor.id)) {
        send(viewer, packet);
    }
}

void clearView(const Player &viewer, Viewer &state)
{
    state.view.clear([&viewer](const HeadActor &actor) { removeHeadActor(viewer, actor); });
}

AvatarAnchor previewAnchor(const Player &player)
{
    const auto feet = native::feet(player);
    const auto yaw = player.getRotation().y;
    const auto angle = yaw * std::numbers::pi_v<float> / 180.0F;
    return {{feet.x - std::sin(angle) * 3.0F, feet.y, feet.z + std::cos(angle) * 3.0F}, yaw + 180.0F};
}

msg::Language serverLanguage()
{
    return msg::fromLocale(ll::i18n::getDefaultLocaleCode());
}

template <typename Phrase, typename... Args>
void reply(const Player &player, const Phrase &phrase, const Args &...args)
{
    player.sendMessage(phrase.get(serverLanguage(), args...));
}

template <typename Phrase, typename... Args>
void replyError(const Player &player, const Phrase &phrase, const Args &...args)
{
    reply(player, phrase, args...);
}

void sendUsage(CommandOutput &output, bool persona)
{
    const auto language = serverLanguage();
    for (const auto &line : msg::kHelp) {
        output.success(line.get(language));
    }
    if (persona) {
        for (const auto &line : msg::kAvatarHelp) {
            output.success(line.get(language));
        }
    }
}

CommandAccess loadCommandAccess(const std::filesystem::path &path)
{
    if (!std::filesystem::exists(path)) {
        return {};
    }
    std::ifstream input(path, std::ios::binary);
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

msg::Text javaErrorText(JavaError error)
{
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

msg::Text bedrockErrorText(BedrockError error)
{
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

}  // namespace

struct CommandArgs {
    std::string mode;
    std::string value;
    std::string target;
};

class LeviSkull {
  public:
    static LeviSkull &instance()
    {
        static LeviSkull mod;
        return mod;
    }

    bool load()
    {
        constexpr std::string_view required = LEVISKULL_LOADER_VERSION;
        const auto runtime = ll::getLoaderVersion().to_string();
        const auto network = ll::getNetworkProtocolVersion();
        if (runtime == required && network == protocol::kVersion) {
            return true;
        }
        logger().error("LeviSkull requires LeviLamina {} / protocol {}; found {} / {}.", required,
                       protocol::kVersion, runtime, network);
        return false;
    }
    bool unload()
    {
        return true;
    }

    bool enable()
    {
        try {
            access_ = {};
            try {
                access_ =
                    loadCommandAccess(ll::mod::NativeMod::current()->getDataDir() / "command-access.json");
            }
            catch (const std::exception &error) {
                logger().warn("LeviSkull command access stays operator-only: {}", error.what());
            }
            auto &command = ll::command::CommandRegistrar::getServerInstance().getOrCreateCommand(
                "sk", "Get player heads and preview Persona appearances",
                access_.members ? CommandPermissionLevel::Any : CommandPermissionLevel::GameDirectors);
            command.overload<CommandArgs>().optional("mode").optional("value").optional("target").execute(
                [this](const CommandOrigin &origin, CommandOutput &output, const CommandArgs &params) {
                    const std::array<std::string_view, 3> args{params.mode, params.value, params.target};
                    auto count = args.size();
                    while (count && args[count - 1].empty()) {
                        --count;
                    }
                    dispatch(origin, output, std::span(args).first(count));
                });
            listen<ll::event::ServerStartedEvent>([this](auto &) {
                try {
                    startWorld();
                }
                catch (const std::exception &error) {
                    logger().error("LeviSkull startup failed: {}", error.what());
                    stopWorld();
                }
            });
            listen<ll::event::ServerStoppingEvent>([this](auto &) { stopWorld(); });
            listen<ll::event::ServerLevelTickEvent>([this](auto &) { onTick(); });
            listen<ll::event::PlayerJoinEvent>(
                [this](auto &e) {
                    if (store_ && !e.isCancelled()) {
                        onJoin(e.self());
                    }
                },
                ll::event::EventPriority::Lowest);
            listen<ll::event::PlayerDisconnectEvent>([this](auto &e) {
                if (store_) {
                    onQuit(e.self());
                }
            });
            listen<ll::event::PlayerRespawnEvent>([this](auto &e) {
                if (store_) {
                    resetViewer(e.self());
                }
            });
            listen<ll::event::PlayerPlacedBlockEvent>(
                [this](auto &e) {
                    if (store_) {
                        onPlace(e);
                    }
                },
                ll::event::EventPriority::Lowest);
            listen<ll::event::BlockChangedEvent>([this](auto &e) {
                if (store_) {
                    onBlockChanged(e);
                }
            });

            // Recent LeviLamina versions enable mods after ServerStartedEvent.
            if (ll::service::getLevel()) {
                startWorld();
            }
            return true;
        }
        catch (const std::exception &error) {
            logger().error("LeviSkull startup failed: {}", error.what());
            disable();
            return false;
        }
    }

    bool disable()
    {
        stopWorld();
        for (const auto &listener : listeners_) {
            ll::event::EventBus::getInstance().removeListener(listener);
        }
        listeners_.clear();
        return true;
    }

  private:
    template <class Event, class Fn>
    void listen(Fn &&fn, ll::event::EventPriority priority = ll::event::EventPriority::Normal)
    {
        auto listener = ll::event::EventBus::getInstance().emplaceListener<Event>(
            std::forward<Fn>(fn), priority, ll::mod::NativeMod::current());
        if (!listener) {
            throw std::runtime_error("LeviSkull failed to register a server event");
        }
        listeners_.push_back(std::move(listener));
    }

    static ll::io::Logger &logger()
    {
        return ll::mod::NativeMod::current()->getLogger();
    }

    void startWorld()
    {
        if (store_ || !ll::service::getLevel()) {
            return;
        }
        if (!native::selfTest()) {
            throw std::runtime_error("Bedrock item/packet smoke test failed");
        }
        const auto &data = ll::mod::NativeMod::current()->getDataDir();
        std::filesystem::create_directories(data);
        store_.emplace(data / kStoreFilename);
        for (const auto &[dim, chunk] : store_->occupiedChunks()) {
            chunks_.load(dim, chunk);
        }
        std::error_code ec;
        offline_bedrock_ = std::filesystem::is_regular_file(data / "bedrock-offline.enabled", ec);
        if (offline_bedrock_) {
            logger().info("{}", msg::kOfflineEnabled.get(serverLanguage()));
        }
        native::startObserving(
            [this](const auto &address, const auto &observation) { onNetwork(address, observation); },
            [this](const auto &address, const auto *player, int id, std::string_view body) {
                return onScenePacket(address, player, id, body);
            });
        observing_ = true;
        for (const auto *player : onlinePlayers()) {
            viewers_[player->getUuid()].ready_frame = frame_ + 1;
            wear_audience_.addPlayer(*player);
            joinDisplays(*player);
        }
        logger().info("LeviSkull ready (Bedrock 26.60 / protocol 2225); {}", data.string());
    }

    void stopWorld()
    {
        if (observing_) {
            native::stopObserving();
            observing_ = false;
        }
        if (!store_) {
            return;
        }
        bedrock_.reset();
        java_.reset();
        clearDisplays();
        try {
            commitPending();
            for (const auto *player : onlinePlayers()) {
                if (const auto it = viewers_.find(player->getUuid()); it != viewers_.end()) {
                    removeAvatar(*player, it->second);
                    clearView(*player, it->second);
                    clearWear(*player, it->second);
                }
            }
        }
        catch (const std::exception &error) {
            logger().error("{}", msg::kShutdownSaveFailed.get(serverLanguage(), error.what()));
        }
        wear_audience_.clear();
        had_worn_ = false;
        avatar_rejoins_.clear();
        {
            const std::scoped_lock lock(pack_mutex_);
            head_mask_connections_.clear();
        }
        viewers_.clear();
        chunks_.clear();
        pending_.clear();
        dimensions_.clear();
        skins_.clear();
        store_.reset();
    }

    void dispatch(const CommandOrigin &origin, CommandOutput &output, std::span<const std::string_view> args)
    {
        const bool director = origin.getPermissionsLevel() >= CommandPermissionLevel::GameDirectors;
        if (!access_.mayUse(director)) {
            output.error(msg::kCommandPermission.get(serverLanguage()));
            return;
        }
        const bool persona = access_.mayUsePersona(director);
        const auto mode = args.empty() ? std::string_view{} : args.front();
        if (mode == "help") {
            sendUsage(output, persona);
            return;
        }
        auto *entity = origin.getEntity();
        if (!entity || entity->getEntityTypeId() != ActorType::Player) {
            output.error(msg::kInGameOnly.get(serverLanguage()));
            return;
        }
        auto *player = static_cast<Player *>(entity);
        if (!store_ || !viewers_.contains(player->getUuid())) {
            output.error(msg::kClientNotReady.get(serverLanguage()));
            return;
        }

        try {
            if (mode == "avatar") {
                if (persona) {
                    handleAvatar(*player, output, args);
                }
                else {
                    output.error(msg::kAvatarPermission.get(serverLanguage()));
                }
                return;
            }
            if (mode == "java" || mode == "texture") {
                if (args.size() != 2) {
                    sendUsage(output, persona);
                }
                else {
                    requestJava(*player, mode == "java" ? JavaSource::Player : JavaSource::Texture, args[1]);
                }
                return;
            }

            const std::size_t index = mode == "bedrock" ? 1 : 0;
            if (args.size() > index + 1) {
                sendUsage(output, persona);
                return;
            }
            const auto *source = args.size() == index ? player : findPlayer(args[index]);
            if (source) {
                giveBedrockHead(*player, *source);
            }
            else if (mode == "bedrock") {
                requestBedrock(*player, args[index]);
            }
            else {
                replyError(*player, msg::kNoOnlinePlayer);
            }
        }
        catch (const std::exception &error) {
            reportCreateError(*player, error);
        }
    }

    void reportCreateError(Player &sender, const std::exception &error)
    {
        logger().error("{}", msg::kLogCreateFailed.get(serverLanguage(), error.what()));
        replyError(sender, msg::kCreateFailed);
    }

    void readHelmet(const Player &player, HelmetWear &state)
    {
        auto key = native::skullKey(player.getArmor(SharedTypes::Legacy::ArmorSlot::Head));
        if (key && !canAnimateSkin(*key)) {
            key.reset();
        }
        state.update(std::move(key), wear_revision_,
                     [&](std::string_view id) { return skins_.animated(*store_, id); });
    }

    static void removeWear(const Player &player, const WearActor &actor)
    {
        for (const auto &packet : protocol::despawnAvatar(actor.uuid, actor.id)) {
            send(player, packet);
        }
    }

    static void clearWear(const Player &player, Viewer &state)
    {
        state.wear.clear([&](const WearActor &actor) { removeWear(player, actor); });
    }

    void refreshWear(TickPlayers &audience)
    {
        ++wear_tick_;
        const bool reconcile = ticks_ % kWearReconcileTicks == 0;
        const auto dirty = wear_audience_.takeEquipmentChanges();
        if (!reconcile && dirty.empty() && !had_worn_) {
            return;
        }
        const bool previously_worn = std::exchange(had_worn_, false);
        try {
            const auto players = audience.get();
            struct Target {
                std::uint64_t id;
                NetworkIdentifier address;
                int dimension;
                Point feet;
                WearTarget wear;
            };
            std::vector<Target> active;
            for (const auto *owner : players) {
                const auto it = viewers_.find(owner->getUuid());
                if (it == viewers_.end() || !owner->isAlive()) {
                    continue;
                }
                const auto runtime = owner->getRuntimeID().rawID;
                auto &helmet = it->second.helmet;
                if (reconcile || dirty.contains(runtime)) {
                    readHelmet(*owner, helmet);
                }
                if (!helmet.visual()) {
                    continue;
                }
                had_worn_ = true;
                if (it->second.ready_frame > frame_ || owner->isSneaking() || owner->isGliding() ||
                    owner->isFlying() || owner->isInWater() || owner->isSpectator()) {
                    continue;
                }
                const auto &address = owner->getNetworkIdentifier();
                const auto feet = native::feet(*owner);
                const auto &rotation = owner->getRotation();
                const auto pose = wearPose(feet, rotation.x, rotation.y);
                if (pose) {
                    active.push_back({runtime,
                                      address,
                                      static_cast<int>(owner->getDimensionId()),
                                      feet,
                                      {helmet.revision(), *pose, *helmet.visual()}});
                }
            }
            if (!previously_worn && !had_worn_) {
                return;
            }
            for (const auto *viewer : players) {
                const auto it = viewers_.find(viewer->getUuid());
                if (it == viewers_.end() || it->second.ready_frame > frame_) {
                    continue;
                }
                const auto position = native::feet(*viewer);
                const int dimension = viewer->getDimensionId();
                const auto &address = viewer->getNetworkIdentifier();
                const auto viewer_id = viewer->getRuntimeID().rawID;
                WearTargets targets;
                for (const auto &target : active) {
                    // No wearer or same-connection split-screen recipient ever gets this fake actor.
                    if (!otherWearClient(viewer_id, target.id, target.address == address) ||
                        target.dimension != dimension ||
                        distanceSquared(position, target.feet) > kRadius * kRadius ||
                        !wear_audience_.sees(address, target.id)) {
                        continue;
                    }
                    targets.emplace(target.id, target.wear);
                    if (targets.size() == kWearViewLimit) {
                        break;
                    }
                }
                it->second.wear.refresh(
                    viewer_id, targets, next_actor_, wear_tick_,
                    [&](ActorId id, const WearTarget &target) {
                        const WearActor actor{randomActorUuid(), id};
                        for (const auto &packet :
                             protocol::spawnWornPersona(actor.uuid, id, target.pose, target.skin)) {
                            send(*viewer, packet);
                        }
                        return actor;
                    },
                    [&](ActorId id, const WearPose &pose) {
                        send(*viewer, protocol::moveWornPersona(id, pose));
                    },
                    [&](ActorId id) { send(*viewer, protocol::reveal(id)); },
                    [&](ActorId id) {
                        for (const auto &packet : protocol::animatePersonaHead(id)) {
                            send(*viewer, packet);
                        }
                    },
                    [&](const WearActor &actor) { removeWear(*viewer, actor); });
            }
        }
        catch (const std::exception &error) {
            had_worn_ = true;
            logger().error("{}", msg::kRefreshWearFailed.get(serverLanguage(), error.what()));
        }
    }

    void handleAvatar(Player &viewer, CommandOutput &output, std::span<const std::string_view> args)
    {
        const auto option = args.size() >= 2 ? args[1] : std::string_view{};
        const bool explicit_ids = option == "original" || option == "named";
        const bool explicit_form = option == "head" || option == "full";
        const bool give = option == "give";
        const bool rejoin = option == "rejoin";
        const bool clear = option == "clear";
        const std::size_t source_index = explicit_ids || explicit_form || give ? 2 : 1;
        const bool self = args.size() == source_index;
        const auto ids = option == "original" ? AvatarSkinIds::Original : AvatarSkinIds::Preview;
        const auto form = option == "head" || give ? AvatarForm::Head : AvatarForm::Full;
        if (args.size() > source_index + 1 || ((rejoin || clear) && args.size() != 2)) {
            sendUsage(output, true);
            return;
        }
        auto &state = viewers_.at(viewer.getUuid());
        if (state.ready_frame > frame_) {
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
            showAvatar(viewer, state, previous.appearance, explicit_ids ? ids : previous.ids,
                       explicit_form ? form : previous.form, previous.anchor);
            return;
        }
        const auto *source = self ? &viewer : findPlayer(args[source_index]);
        if (!source) {
            replyError(viewer, msg::kNoOnlinePlayer);
            return;
        }
        auto snapshot = native::appearance(*source);
        if (!snapshot) {
            replyError(viewer, msg::kClientNotReady);
        }
        else if (give) {
            givePersonaHead(viewer, *snapshot);
        }
        else {
            showAvatar(viewer, state, std::move(snapshot), ids, form, previewAnchor(viewer));
        }
    }

    struct StandConnection {
        StandClientId token;
        std::uint64_t seen;
        bool joined;
    };

    static bool primary(const Player &player)
    {
        return player.getClientSubId() == SubClientId::PrimaryClient;
    }

    void expireStandConnections()
    {
        for (auto it = stand_connections_.begin(); it != stand_connections_.end();) {
            if (!it->second.joined && ticks_ - it->second.seen > 200) {
                stands_.forget(it->second.token);
                it = stand_connections_.erase(it);
            }
            else {
                ++it;
            }
        }
    }

    void joinDisplays(const Player &player)
    {
        if (!primary(player)) {
            return;
        }
        frames_.join(player);
        const auto &address = player.getNetworkIdentifier();
        auto it = stand_connections_.find(address);
        if (it == stand_connections_.end() && stand_connections_.size() < 256) {
            it = stand_connections_.try_emplace(address, StandConnection{next_stand_client_++, ticks_, true})
                     .first;
        }
        if (it != stand_connections_.end()) {
            it->second.joined = true;
            stands_.join(it->second.token);
        }
    }

    void forgetDisplays(const Player &player)
    {
        if (!primary(player)) {
            return;
        }
        frames_.forget(player);
        if (auto node = stand_connections_.extract(player.getNetworkIdentifier()); !node.empty()) {
            stands_.forget(node.mapped().token);
        }
    }

    std::optional<std::string> onScenePacket(const NetworkIdentifier &address, const Player *player, int id,
                                             std::string_view body)
    {
        std::optional<std::string> stand;
        if (StandDisplay::acceptsPacket(id) && !StandDisplay::sendingSynthetic()) {
            auto it = stand_connections_.find(address);
            if (it == stand_connections_.end() && stand_connections_.size() < 256 &&
                (id == standprobe::AddActor || id == standprobe::MobArmorEquipment ||
                 id == standprobe::SetActorData)) {
                // Preserve equipment or metadata that arrives before birth/PlayerJoin.
                it = stand_connections_
                         .try_emplace(address, StandConnection{next_stand_client_++, ticks_, false})
                         .first;
            }
            if (it != stand_connections_.end()) {
                const auto runtime = id == standprobe::MoveActorAbsolute || id == standprobe::MoveActorDelta
                                         ? standprobe::runtimePrefix(body)
                                         : std::nullopt;
                if (!runtime || stands_.tracksRuntime(it->second.token, *runtime)) {
                    it->second.seen = ticks_;
                    stand = stands_.observe(it->second.token, id, body, native::sendCurrent);
                }
            }
        }
        if (player && (id == protocol::kFrameBlockActorPacketId || id == protocol::kFrameSubChunkPacketId ||
                       id == protocol::kFrameLevelChunkPacketId || id == standprobe::ChangeDimension)) {
            if (auto frame = frames_.observe(*player, address, id, body)) {
                return frame;
            }
        }
        return stand;
    }

    using StandPlayers = std::unordered_map<StandClientId, const Player *>;
    StandPlayers standPlayers(std::span<Player *const> players) const
    {
        StandPlayers indexed;
        for (const auto *player : players) {
            if (!primary(*player)) {
                continue;
            }
            if (const auto it = stand_connections_.find(player->getNetworkIdentifier());
                it != stand_connections_.end()) {
                indexed.emplace(it->second.token, player);
            }
        }
        return indexed;
    }

    static void sendToStandPlayer(const StandPlayers &players, StandClientId id,
                                  const protocol::Packet &packet)
    {
        if (const auto it = players.find(id); it != players.end()) {
            send(*it->second, packet);
        }
    }

    void refreshDisplays(TickPlayers &audience)
    {
        if (ticks_ % 40 == 0) {
            expireStandConnections();
        }
        const bool has_stands = stands_.needsClients();
        const bool has_frames = frames_.needsPlayers();
        const auto players = has_stands || has_frames ? audience.get() : std::span<Player *const>{};
        const auto indexed = has_stands ? standPlayers(players) : StandPlayers{};
        std::vector<StandClientId> ids;
        ids.reserve(indexed.size());
        for (const auto &[id, player] : indexed) {
            ids.push_back(id);
        }
        const auto load = [this](std::string_view key) { return skins_.animated(*store_, key); };
        try {
            stands_.refresh(ids, load, next_actor_, [&](StandClientId id, const protocol::Packet &packet) {
                sendToStandPlayer(indexed, id, packet);
            });
        }
        catch (const std::exception &error) {
            logger().warn("LeviSkull armor-stand display refresh: {}", error.what());
        }
        try {
            frames_.refresh(players, load, next_actor_);
        }
        catch (const std::exception &error) {
            logger().warn("LeviSkull item-frame display refresh: {}", error.what());
        }
    }

    void clearDisplays()
    {
        const auto players = onlinePlayers();
        const auto indexed = standPlayers(players);
        try {
            stands_.clear([&](StandClientId id, const protocol::Packet &packet) {
                sendToStandPlayer(indexed, id, packet);
            });
        }
        catch (const std::exception &error) {
            logger().warn("LeviSkull armor-stand display cleanup: {}", error.what());
        }
        try {
            frames_.clear(players);
        }
        catch (const std::exception &error) {
            logger().warn("LeviSkull item-frame display cleanup: {}", error.what());
        }
        stand_connections_.clear();
    }

    void onNetwork(const NetworkIdentifier &address, const native::Observation &event)
    {
        if (event.id != protocol::PacketId::ResourcePackStack) {
            wear_audience_.observe(address, event);
            return;
        }
        const std::scoped_lock lock(pack_mutex_);
        const auto now = Clock::now();
        std::erase_if(head_mask_connections_, [&](const auto &entry) { return entry.second <= now; });
        head_mask_connections_.erase(address);
        if (event.head_mask && head_mask_connections_.size() < 1024) {
            head_mask_connections_.emplace(address, now + kPackHandshakeLifetime);
        }
    }

    bool takeHeadMask(const Player &player)
    {
        const std::scoped_lock lock(pack_mutex_);
        auto connection = head_mask_connections_.extract(player.getNetworkIdentifier());
        return !connection.empty() && connection.mapped() > Clock::now();
    }

    static void removeAvatar(const Player &viewer, Viewer &state)
    {
        if (!state.avatar) {
            return;
        }
        const auto old = *state.avatar;
        state.avatar.reset();
        for (const auto &packet : protocol::despawnAvatar(old.uuid, old.actor)) {
            send(viewer, packet);
        }
    }

    void refreshAvatar(Player &player, Viewer &state)
    {
        const auto now = Clock::now();
        if (state.avatar) {
            if (now >= state.avatar->expires) {
                removeAvatar(player, state);
            }
            else if (!state.avatar->revealed && frame_ >= state.avatar->reveal_frame) {
                send(player, protocol::reveal(state.avatar->actor));
                state.avatar->revealed = true;
            }
        }
        if (state.avatar_request && now >= state.avatar_request->expires) {
            state.avatar_request.reset();
            replyError(player, msg::kAvatarTimeout);
        }
        if (const auto node = avatar_rejoins_.extract(player.getUuid()); !node.empty()) {
            auto snapshot = native::appearance(player);
            if (!snapshot) {
                replyError(player, msg::kClientNotReady);
            }
            else {
                showAvatar(player, state, std::move(snapshot), node.mapped().ids, node.mapped().form,
                           previewAnchor(player));
            }
        }
    }

    void showAvatar(Player &viewer, Viewer &state, std::shared_ptr<const AvatarAppearance> appearance,
                    AvatarSkinIds ids, AvatarForm form, AvatarAnchor anchor)
    {
        const auto uuid = randomActorUuid();
        const auto actor = next_actor_++;
        const auto packets =
            protocol::spawnAvatar(uuid, actor, anchor.position, anchor.yaw, *appearance, ids, form);
        removeAvatar(viewer, state);
        // Persona pieces load asynchronously on the client. Avoid immediately showing its fallback skin.
        const auto delay = form == AvatarForm::Head && appearance->persona ? kPersonaHeadRevealFrames : 1;
        state.avatar.emplace(uuid, actor, Clock::now() + kAvatarLifetime, appearance, anchor, ids, form,
                             frame_ + delay);
        for (const auto &packet : packets) {
            send(viewer, packet);
        }
        const auto language = serverLanguage();
        const auto detail = (form == AvatarForm::Head ? msg::kHeadOnly : msg::kFullBody).get(language);
        const auto skin_id =
            (ids == AvatarSkinIds::Original ? msg::kOriginalId : msg::kSeparateId).get(language);
        reply(viewer, msg::kAvatarShown, appearance->persona ? "Persona" : "Bedrock", detail, skin_id,
              kAvatarLifetime.count());
    }

    void requestBedrock(Player &player, std::string_view name)
    {
        if (!offline_bedrock_) {
            replyError(player, msg::kOfflineDisabled);
            return;
        }
        auto key = bedrockGamertag(name);
        if (!key) {
            replyError(player, msg::kInvalidGamertag);
            return;
        }
        const auto it = viewers_.find(player.getUuid());
        if (it == viewers_.end()) {
            replyError(player, msg::kClientNotReady);
            return;
        }
        if (it->second.bedrock_request) {
            reply(player, msg::kBedrockPending);
            return;
        }
        if (!bedrock_) {
            bedrock_.emplace();
        }
        if (!bedrock_->submit(*key)) {
            replyError(player, msg::kBedrockBusy);
            return;
        }
        it->second.bedrock_request = BedrockRequest{std::move(*key), std::string(name)};
        reply(player, msg::kBedrockSearching);
    }

    void deliverBedrock(TickPlayers &audience)
    {
        if (!bedrock_) {
            return;
        }
        const auto completed = bedrock_->takeCompleted();
        if (completed.empty()) {
            return;
        }
        for (auto *player : audience.get()) {
            const auto viewer = viewers_.find(player->getUuid());
            if (viewer == viewers_.end() || !viewer->second.bedrock_request) {
                continue;
            }
            auto &request = viewer->second.bedrock_request;
            const auto result = std::ranges::find(completed, request->key, &BedrockWorker::Completion::key);
            if (result == completed.end()) {
                continue;
            }
            auto name = std::move(request->display_name);
            request.reset();
            try {
                if (const auto *model = std::get_if<HeadModel>(result->result.get())) {
                    if (const auto id = store_->saveModel(*model)) {
                        giveHeadItem(*player, *id, msg::kPlayerHead.get(serverLanguage(), name));
                    }
                    else {
                        replyError(*player, msg::kModelSaveFailed);
                    }
                }
                else {
                    replyError(*player, bedrockErrorText(std::get<BedrockError>(*result->result)));
                }
            }
            catch (const std::exception &error) {
                reportCreateError(*player, error);
            }
        }
    }

    void requestJava(Player &player, JavaSource source, std::string_view value)
    {
        auto key = makeJavaKey(source, value);
        if (!key) {
            replyError(player, source == JavaSource::Player ? msg::kBadJavaName : msg::kBadTextureInput);
            return;
        }
        const auto it = viewers_.find(player.getUuid());
        if (it == viewers_.end()) {
            replyError(player, msg::kClientNotReady);
            return;
        }
        if (it->second.java_request) {
            reply(player, msg::kJavaPending);
            return;
        }
        if (!java_) {
            java_.emplace();
        }
        if (!java_->submit(*key)) {
            replyError(player, msg::kJavaBusy);
            return;
        }
        it->second.java_request = std::move(*key);
        reply(player, msg::kJavaSearching);
    }

    void deliverJava(TickPlayers &audience)
    {
        if (!java_) {
            return;
        }
        const auto completed = java_->takeCompleted();
        if (completed.empty()) {
            return;
        }
        for (auto *player : audience.get()) {
            const auto it = viewers_.find(player->getUuid());
            if (it == viewers_.end() || !it->second.java_request) {
                continue;
            }
            const auto result = std::ranges::find(completed, *it->second.java_request, &JavaCompletion::key);
            if (result == completed.end()) {
                continue;
            }
            it->second.java_request.reset();
            try {
                if (const auto *skin = std::get_if<JavaSkin>(result->result.get())) {
                    const auto language = serverLanguage();
                    const auto title = skin->player_name.empty()
                                           ? std::string(msg::kJavaTextureHead.get(language))
                                           : msg::kPlayerHead.get(language, skin->player_name);
                    giveHead(*player, skin->texture, title);
                }
                else {
                    replyError(*player, javaErrorText(std::get<JavaError>(*result->result)));
                }
            }
            catch (const std::exception &error) {
                reportCreateError(*player, error);
            }
        }
    }

    void giveBedrockHead(Player &player, const Player &source)
    {
        if (const auto texture = native::texture(source)) {
            giveHead(player, *texture, msg::kPlayerHead.get(serverLanguage(), source.getRealName()));
        }
        else {
            replyError(player, msg::kUnsupportedBedrockSkin);
        }
    }

    void giveHead(Player &player, const Texture &texture, std::string_view title)
    {
        store_->saveClassic(texture);
        giveHeadItem(player, texture.key, title);
    }

    void givePersonaHead(Player &player, const AvatarAppearance &appearance)
    {
        if (!appearance.persona) {
            replyError(player, msg::kNotPersona);
            return;
        }
        const auto key = store_->savePersona(appearance);
        if (!key) {
            replyError(player, msg::kPersonaSaveFailed);
            return;
        }
        giveHeadItem(player, *key, msg::kPersonaHead.get(serverLanguage()));
    }

    void giveHeadItem(Player &player, const std::string &key, std::string_view title)
    {
        skins_.noticeSaved(key);
        if (native::give(player, key, title)) {
            reply(player, msg::kIssued, title);
        }
        else {
            replyError(player, msg::kInventoryFull);
        }
    }

    const std::string &dimensionKey(Dimension &dimension)
    {
        const int id = dimension.getDimensionId();
        if (const auto it = dimensions_.find(id); it != dimensions_.end()) {
            return it->second;
        }
        return dimensions_.emplace(id, ll::service::getLevel()->getLevelId() + ':' + dimension.mTypeId.get())
            .first->second;
    }

    void onPlace(ll::event::PlayerPlacedBlockEvent &event)
    {
        if (!native::headBlock(event.placedBlock())) {
            return;
        }
        const auto &player = event.self();
        const auto &block = event.pos();
        const BlockPos pos{block.x, block.y, block.z};
        const auto [dx, dz] = native::headWallSide(event.placedBlock());
        std::optional<Head> placement;
        if (auto key = native::skullKey(player.getSelectedItem()); key && store_->hasSkin(*key)) {
            placement = Head{std::move(*key), headFacing(player.getRotation().y, dx, dz)};
        }
        pending_.insert_or_assign({player.getDimensionId(), pos}, PendingChange{true, std::move(placement)});
    }

    void onBlockChanged(ll::event::BlockChangedEvent &event)
    {
        if (event.layer() != 0) {
            return;
        }
        const auto &pos = event.pos();
        if (!native::headBlock(event.previousBlock()) || native::headBlock(event.newBlock())) {
            return;
        }
        pending_.insert_or_assign({event.blockSource().getDimensionId(), {pos.x, pos.y, pos.z}},
                                  PendingChange{false, std::nullopt});
    }

    void commitPending()
    {
        const auto world = ll::service::getLevel();
        if (pending_.empty() || !world) {
            return;
        }
        world->forEachDimension([&](Dimension &dimension) {
            const int dim = dimension.getDimensionId();
            auto it = pending_.lower_bound({dim, {INT_MIN, INT_MIN, INT_MIN}});
            if (it == pending_.end() || it->first.first != dim) {
                return true;
            }
            const auto &name = dimensionKey(dimension);
            const auto &region = dimension.getBlockSourceFromMainChunkSource();
            while (it != pending_.end() && it->first.first == dim) {
                const auto &pos = it->first.second;
                const auto &change = it->second;
                const auto chunk = chunkPosition(pos);
                if (native::loaded(region, pos) && native::hasHead(region, pos) == change.expect_head) {
                    if (change.placement) {
                        store_->setHead(name, pos, *change.placement);
                        chunks_.load(name, chunk);
                        chunks_.invalidate(name, chunk);
                    }
                    else if (chunks_.contains(name, chunk)) {
                        store_->eraseHead(name, pos);
                        if (store_->hasHeads(name, chunk)) {
                            chunks_.invalidate(name, chunk);
                        }
                        else {
                            chunks_.unload(name, chunk);
                        }
                    }
                }
                it = pending_.erase(it);
            }
            return true;
        });
        pending_.clear();
    }

    void onJoin(Player &player)
    {
        auto &state = viewers_[player.getUuid()];
        state.ready_frame = frame_ + 1;
        state.head_mask = takeHeadMask(player);
        wear_audience_.addPlayer(player);
        joinDisplays(player);
    }

    void onQuit(Player &player)
    {
        wear_audience_.forgetPlayer(player);
        forgetDisplays(player);
        const auto id = player.getUuid();
        avatar_rejoins_.erase(id);
        if (auto node = viewers_.extract(id); !node.empty()) {
            const auto &request = node.mapped().avatar_request;
            if (request && Clock::now() < request->expires) {
                avatar_rejoins_.emplace(id, *request);
            }
        }
    }

    void resetViewer(Player &player)
    {
        wear_audience_.addPlayer(player);
        if (const auto it = viewers_.find(player.getUuid()); it != viewers_.end()) {
            auto &state = it->second;
            state.helmet.reset();
            state.avatar_request.reset();
            removeAvatar(player, state);
            clearView(player, state);
            clearWear(player, state);
            state.dimension.reset();
            state.ready_frame = frame_ + 2;
        }
    }

    void onTick()
    {
        if (!store_) {
            return;
        }
        native::setSceneThread();
        ++ticks_;
        TickPlayers audience;
        refreshDisplays(audience);
        if (ticks_ % kRefreshTicks == 0) {
            refresh(audience);
        }
        else if (!pending_.empty()) {
            try {
                commitPending();
            }
            catch (const std::exception &error) {
                logger().error("{}", msg::kRefreshFailed.get(serverLanguage(), error.what()));
            }
        }
        if (!viewers_.empty()) {
            refreshWear(audience);
        }
    }

    void refresh(TickPlayers &audience)
    {
        ++frame_;
        try {
            commitPending();
            if (!avatar_rejoins_.empty()) {
                const auto now = Clock::now();
                std::erase_if(avatar_rejoins_, [&](const auto &e) { return e.second.expires <= now; });
            }
            chunks_.evictUnused(frame_);
            if (viewers_.empty()) {
                return;
            }
            deliverJava(audience);
            deliverBedrock(audience);
            for (auto *player : audience.get()) {
                const auto it = viewers_.find(player->getUuid());
                if (it == viewers_.end()) {
                    continue;
                }
                const int dimension = player->getDimensionId();
                auto &state = it->second;
                if (wear_audience_.takeDimensionChange(player->getNetworkIdentifier()) ||
                    (state.dimension && *state.dimension != dimension)) {
                    resetViewer(*player);
                }
                if (state.ready_frame <= frame_) {
                    refreshAvatar(*player, state);
                    refreshViewer(*player, state);
                }
            }
        }
        catch (const std::exception &error) {
            logger().error("{}", msg::kRefreshFailed.get(serverLanguage(), error.what()));
        }
    }

    void refreshViewer(const Player &player, Viewer &state)
    {
        auto &dimension = player.getDimension();
        state.dimension = dimension.getDimensionId();
        const auto &region = dimension.getBlockSourceFromMainChunkSource();
        const auto &name = dimensionKey(dimension);
        auto center = native::feet(player);
        center.x -= 0.5F;
        center.z -= 0.5F;
        const auto nearby = chunks_.nearby(
            name, center, kRadius, kMaxVisible,
            [&](ChunkPos chunk) { return store_->loadChunk(name, chunk); },
            [&](BlockPos pos, const Head &) { return native::hasHead(region, pos); }, frame_);
        state.view.refresh(
            nearby, next_actor_, frame_, 1,
            [&](ActorId actor, BlockPos pos, const Head &head) -> std::optional<HeadActor> {
                const auto skin = skins_.get(*store_, head.skin_key);
                if (!skin) {
                    return std::nullopt;
                }
                const auto uuid = randomActorUuid();
                if (const auto *model = std::get_if<HeadModel>(skin.get())) {
                    for (const auto &packet :
                         protocol::spawnModel(uuid, actor, modelPosition(pos, head.facing), head.facing.yaw,
                                              head.skin_key, *model, protocol::kSkinEngineVersion)) {
                        send(player, packet);
                    }
                    return HeadActor{actor, frame_ + 2, uuid};
                }
                const auto *persona = std::get_if<PersonaSnapshot>(skin.get());
                const bool masked = persona && state.head_mask;
                const auto &wire = persona ? (masked ? persona->wire : persona->animated())
                                           : std::get<ClassicVisual>(*skin).wire;
                const auto mode =
                    masked ? protocol::PersonaPlacement::Masked : protocol::PersonaPlacement::Animated;
                for (const auto &packet :
                     protocol::spawnPlacedPersona(uuid, actor, pos, head.facing, wire, mode)) {
                    send(player, packet);
                }
                const auto reveal = frame_ + kPersonaHeadRevealFrames;
                return HeadActor{actor, reveal, uuid, masked ? 0 : reveal + 2};
            },
            [&](ActorId actor) { send(player, protocol::reveal(actor)); },
            [&](const HeadActor &actor) { removeHeadActor(player, actor); },
            [&](ActorId actor) {
                for (const auto &packet : protocol::animatePersonaHead(actor)) {
                    send(player, packet);
                }
            });
    }

    std::optional<Store> store_;
    std::optional<JavaWorker> java_;
    std::optional<BedrockWorker> bedrock_;
    bool offline_bedrock_ = false;
    CommandAccess access_;
    std::vector<ll::event::ListenerPtr> listeners_;
    bool observing_ = false;
    WearAudience wear_audience_;
    std::uint64_t wear_tick_ = 0, wear_revision_ = 0;
    bool had_worn_ = false;
    std::map<PlacementKey, PendingChange> pending_;
    ChunkCache chunks_;
    FrameDisplay frames_;
    StandDisplay stands_;
    std::unordered_map<NetworkIdentifier, StandConnection> stand_connections_;
    StandClientId next_stand_client_ = 1;
    std::unordered_map<int, std::string> dimensions_;
    std::map<mce::UUID, AvatarRequest> avatar_rejoins_;
    std::mutex pack_mutex_;
    std::unordered_map<NetworkIdentifier, Clock::time_point> head_mask_connections_;
    SkinCache skins_;
    std::unordered_map<mce::UUID, Viewer> viewers_;
    std::uint64_t ticks_ = 0, frame_ = 0;
    ActorId next_actor_ = kFirstActor;
};

}  // namespace leviskull

LL_REGISTER_MOD(leviskull::LeviSkull, leviskull::LeviSkull::instance());
