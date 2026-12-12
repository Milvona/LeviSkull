#include "Plugin.h"

#include "ServerMessages.h"
#include "protocol/Packets.h"
#include "storage/Store.h"

#include "ll/api/Versions.h"
#include "ll/api/event/EventBus.h"
#include "ll/api/event/player/PlayerDisconnectEvent.h"
#include "ll/api/event/player/PlayerJoinEvent.h"
#include "ll/api/event/player/PlayerPlaceBlockEvent.h"
#include "ll/api/event/player/PlayerRespawnEvent.h"
#include "ll/api/event/server/ServerStartedEvent.h"
#include "ll/api/event/server/ServerStoppingEvent.h"
#include "ll/api/event/world/BlockChangedEvent.h"
#include "ll/api/event/world/ServerLevelTickEvent.h"
#include "ll/api/mod/RegisterHelper.h"
#include "ll/api/service/Bedrock.h"
#include "mc/server/ServerLevel.h"

#include <filesystem>
#include <stdexcept>
#include <utility>

namespace leviskull {

namespace msg = messages;

static constexpr std::uint64_t kRefreshTicks = 5;

LeviSkull& LeviSkull::instance() {
    static LeviSkull mod;
    return mod;
}

bool LeviSkull::load() {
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

bool LeviSkull::unload() {
    return true;
}

template <class Event, class Fn> void LeviSkull::listen(Fn&& fn, ll::event::EventPriority priority) {
    auto listener = ll::event::EventBus::getInstance().emplaceListener<Event>(
        std::forward<Fn>(fn), priority, ll::mod::NativeMod::current());
    if (!listener) {
        throw std::runtime_error("LeviSkull failed to register a server event");
    }
    mListeners.push_back(std::move(listener));
}

void LeviSkull::bindEvents() {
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
}

bool LeviSkull::enable() {
    try {
        registerCommands();
        bindEvents();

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

bool LeviSkull::disable() {
    stopWorld();
    for (const auto& listener : mListeners) {
        ll::event::EventBus::getInstance().removeListener(listener);
    }
    mListeners.clear();
    return true;
}

ll::io::Logger& LeviSkull::logger() {
    return ll::mod::NativeMod::current()->getLogger();
}

void LeviSkull::startWorld() {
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
    native::startObserving([this](const auto& address, const auto& observation) { onNetwork(address, observation); },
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

void LeviSkull::stopWorld() {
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
    mSceneBlocks.clear();
    mPending.clear();
    mDimensions.clear();
    mSkins.clear();
    mStore.reset();
}

void LeviSkull::onJoin(Player& player) {
    auto& state       = mViewers[player.getUuid()];
    state.ready_frame = mFrame + 1;
    state.head_mask   = takeHeadMask(player);
    mWearAudience.addPlayer(player);
    joinDisplays(player);
}

void LeviSkull::onQuit(Player& player) {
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

void LeviSkull::resetViewer(Player& player) {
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

std::vector<Player*> LeviSkull::onlinePlayers() {
    std::vector<Player*> players;
    if (const auto world = ll::service::getLevel()) {
        world->forEachPlayer([&](Player& player) {
            players.push_back(&player);
            return true;
        });
    }
    return players;
}

std::span<Player* const> LeviSkull::TickPlayers::get() {
    if (!mPlayers) {
        mPlayers = onlinePlayers();
    }
    return *mPlayers;
}

void LeviSkull::onTick() {
    if (!mStore) {
        return;
    }
    native::setSceneThread();
    const auto blockRound = mSceneBlocks.beginRound();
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

void LeviSkull::refresh(TickPlayers& audience) {
    ++mFrame;
    try {
        commitPending();
        if (!mAvatarRejoins.empty()) {
            const auto now = Clock::now();
            std::erase_if(mAvatarRejoins, [&](const auto& e) { return e.second.expires <= now; });
        }
        mChunks.evictUnused(mFrame);
        // Drain completed requests even after the last player leaves, freeing the bounded queues.
        deliverLookups(audience);
        if (mViewers.empty()) {
            return;
        }
        protocol::SpawnBatch batch;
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
                refreshViewer(*player, state, batch);
            }
        }
    } catch (const std::exception& error) {
        logger().error("{}", msg::kRefreshFailed.get(serverLanguage(), error.what()));
    }
}

} // namespace leviskull

LL_REGISTER_MOD(leviskull::LeviSkull, leviskull::LeviSkull::instance());
