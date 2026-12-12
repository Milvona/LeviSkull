#pragma once

#include "FrameDisplay.h"
#include "Native.h"
#include "SceneBlocks.h"
#include "WearAudience.h"
#include "appearance/Appearance.h"
#include "commands/CommandAccess.h"
#include "display/HeadView.h"
#include "display/StandDisplay.h"
#include "lookup/BedrockLookup.h"
#include "lookup/JavaWorker.h"
#include "protocol/Packets.h"
#include "storage/SkinCache.h"
#include "world/ChunkCache.h"
#include "world/HeadChanges.h"

#include "ll/api/base/Containers.h"
#include "ll/api/event/ListenerBase.h"
#include "mc/network/NetworkIdentifier.h"
#include "mc/platform/UUID.h"

#include <chrono>
#include <cstdint>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

class CommandOrigin;
class CommandOutput;
class Dimension;

namespace ll::event::inline player {
class PlayerPlacedBlockEvent;
}
namespace ll::event::inline world {
class BlockChangedEvent;
}
namespace ll::io {
class Logger;
}

namespace leviskull {

class LeviSkull {
public:
    static LeviSkull& instance();

    bool load();
    bool unload();
    bool enable();
    bool disable();

private:
    using Clock                                             = std::chrono::steady_clock;
    static constexpr int           kRadius                  = 24;
    static constexpr std::uint64_t kPersonaHeadRevealFrames = 4;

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
    struct StandConnection {
        StandClientId token;
        std::uint64_t seen;
        bool          joined;
    };

    class TickPlayers {
    public:
        [[nodiscard]] std::span<Player* const> get();

    private:
        std::optional<std::vector<Player*>> mPlayers;
    };

    static ll::io::Logger&      logger();
    static std::vector<Player*> onlinePlayers();
    template <class Event, class Fn>
    void listen(Fn&& fn, ll::event::EventPriority priority = ll::event::EventPriority::Normal);
    void bindEvents();
    void startWorld();
    void stopWorld();
    void onJoin(Player& player);
    void onQuit(Player& player);
    void resetViewer(Player& player);
    void onTick();
    void refresh(TickPlayers& audience);

    void           registerCommands();
    void           dispatch(const CommandOrigin& origin, CommandOutput& output, std::span<const std::string_view> args);
    static void    sendUsage(CommandOutput& output, bool persona);
    static Player* findPlayer(std::string_view name);
    static void    reportCreateError(Player& sender, const std::exception& error);
    void           requestJava(Player& player, Viewer& state, JavaSource source, std::string_view value);
    void           requestBedrock(Player& player, Viewer& state, std::string_view name);
    void           deliverJava(TickPlayers& audience);
    void           deliverBedrock(TickPlayers& audience);
    template <typename Worker, typename Request, typename KeyOf, typename Deliver>
    void deliverLookups(TickPlayers&           audience,
                        std::optional<Worker>& worker,
                        std::optional<Request> Viewer::* slot,
                        KeyOf                            keyOf,
                        Deliver                          deliver);
    void giveBedrockHead(Player& player, const Player& source);
    void giveHead(Player& player, const Texture& texture, std::string_view title);
    void givePersonaHead(Player& player, const AvatarAppearance& appearance);
    void giveHeadItem(Player& player, const std::string& key, std::string_view title);

    static AvatarAnchor previewAnchor(const Player& player);
    void handleAvatar(Player& viewer, Viewer& state, CommandOutput& output, std::span<const std::string_view> args);
    static void removeAvatar(const Player& viewer, Viewer& state);
    void        refreshAvatar(Player& player, Viewer& state);
    void        showAvatar(Player&                                 viewer,
                           Viewer&                                 state,
                           std::shared_ptr<const AvatarAppearance> appearance,
                           AvatarSkinIds                           ids,
                           AvatarForm                              form,
                           AvatarAnchor                            anchor);

    void onNetwork(const NetworkIdentifier& address, const native::Observation& event);
    bool takeHeadMask(const Player& player);
    void expireStandConnections();
    void joinDisplays(const Player& player);
    void forgetDisplays(const Player& player);
    std::optional<std::string>
    onScenePacket(const NetworkIdentifier& address, const Player* player, int id, std::string_view body);
    enum class StandAudience { Due, All };
    void indexStandPlayers(std::span<Player* const> players, StandAudience audience);
    void sendToStandPlayer(StandClientId id, const protocol::Packet& packet) const;
    void refreshDisplays(TickPlayers& audience);
    void clearDisplays();

    const std::string& dimensionKey(Dimension& dimension);
    void               onPlace(ll::event::PlayerPlacedBlockEvent& event);
    void               onBlockChanged(ll::event::BlockChangedEvent& event);
    void               commitPending();
    static void        clearView(const Player& viewer, Viewer& state);
    void               refreshViewer(const Player& player, Viewer& state, protocol::SpawnBatch& batch);
    void               readHelmet(const Player& player, HelmetWear& state);
    static void        removeWear(const Player& player, const WearActor& actor);
    static void        clearWear(const Player& player, Viewer& state);
    void               refreshWear(TickPlayers& audience);

    std::optional<Store>                mStore;
    std::optional<JavaWorker>           mJava;
    std::optional<BedrockWorker>        mBedrock;
    bool                                mOfflineBedrock = false;
    CommandAccess                       mAccess;
    std::vector<ll::event::ListenerPtr> mListeners;
    bool                                mObserving = false;

    WearAudience                   mWearAudience;
    EquipmentChanges::Ids          mWearDirty;
    WearSources<NetworkIdentifier> mActiveWear;
    std::uint64_t                  mWearTick = 0, mWearRevision = 0;
    bool                           mHadWorn = false;

    HeadChanges                                            mPending;
    ChunkCache                                             mChunks;
    native::SceneBlocks                                    mSceneBlocks;
    FrameDisplay                                           mFrames{mSceneBlocks};
    StandDisplay                                           mStands;
    ll::SmallDenseMap<StandClientId, const Player*>        mStandPlayers;
    std::vector<StandClientId>                             mStandClientIds;
    std::unordered_map<NetworkIdentifier, StandConnection> mStandConnections;
    StandClientId                                          mNextStandClient = 1;
    std::unordered_map<int, std::string>                   mDimensions;

    std::map<mce::UUID, AvatarRequest>                       mAvatarRejoins;
    std::mutex                                               mPackMutex;
    std::unordered_map<NetworkIdentifier, Clock::time_point> mHeadMaskConnections;
    SkinCache                                                mSkins;
    std::unordered_map<mce::UUID, Viewer>                    mViewers;
    std::uint64_t                                            mTicks = 0, mFrame = 0;
    ActorId                                                  mNextActor = native::kFirstActor;
};

} // namespace leviskull
