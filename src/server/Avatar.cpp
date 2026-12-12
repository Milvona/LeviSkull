#include "Plugin.h"
#include "ServerMessages.h"
#include "appearance/Appearance.h"
#include "display/Spawn.h"
#include "protocol/Packets.h"

#include <cmath>
#include <numbers>
#include <utility>

namespace leviskull {

namespace msg = messages;
using native::send;

static constexpr auto kAvatarRejoinWait = std::chrono::seconds(60);
static constexpr auto kAvatarLifetime   = std::chrono::seconds(60);

LeviSkull::AvatarAnchor LeviSkull::previewAnchor(const Player& player) {
    const auto feet  = native::feet(player);
    const auto yaw   = player.getRotation().y;
    const auto angle = yaw * std::numbers::pi_v<float> / 180.0F;
    return {{feet.x - std::sin(angle) * 3.0F, feet.y, feet.z + std::cos(angle) * 3.0F}, yaw + 180.0F};
}

void LeviSkull::handleAvatar(Player&                           viewer,
                             Viewer&                           state,
                             CommandOutput&                    output,
                             std::span<const std::string_view> args) {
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
    if (state.ready_frame > mFrame) {
        reply(viewer, msg::kClientNotReady);
        return;
    }
    state.avatar_request.reset();
    if (clear) {
        removeAvatar(viewer, state);
        reply(viewer, msg::kAvatarCleared);
        return;
    }
    if (form == AvatarForm::Head && !state.head_mask && !give) {
        reply(viewer, msg::kHeadMaskRequired);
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
        reply(viewer, msg::kNoOnlinePlayer);
        return;
    }
    auto snapshot = native::appearance(*source);
    if (!snapshot) {
        reply(viewer, msg::kClientNotReady);
        return;
    }
    if (give) {
        givePersonaHead(viewer, *snapshot);
        return;
    }
    showAvatar(viewer, state, std::move(snapshot), ids, form, previewAnchor(viewer));
}

void LeviSkull::removeAvatar(const Player& viewer, Viewer& state) {
    if (!state.avatar) {
        return;
    }
    const auto uuid  = state.avatar->uuid;
    const auto actor = state.avatar->actor;
    state.avatar.reset();
    sendDespawn(uuid, actor, [&](const protocol::Packet& packet) { send(viewer, packet); });
}

void LeviSkull::refreshAvatar(Player& player, Viewer& state) {
    if (!state.avatar && !state.avatar_request && mAvatarRejoins.empty()) {
        return;
    }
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
        reply(player, msg::kAvatarTimeout);
    }
    if (const auto node = mAvatarRejoins.extract(player.getUuid()); !node.empty()) {
        auto snapshot = native::appearance(player);
        if (!snapshot) {
            reply(player, msg::kClientNotReady);
        } else {
            showAvatar(
                player, state, std::move(snapshot), node.mapped().ids, node.mapped().form, previewAnchor(player));
        }
    }
}

void LeviSkull::showAvatar(Player&                                 viewer,
                           Viewer&                                 state,
                           std::shared_ptr<const AvatarAppearance> appearance,
                           AvatarSkinIds                           ids,
                           AvatarForm                              form,
                           AvatarAnchor                            anchor) {
    const auto uuid    = randomActorUuid();
    const auto actor   = mNextActor++;
    const auto packets = protocol::spawnAvatar(uuid, actor, anchor.position, anchor.yaw, *appearance, ids, form);
    removeAvatar(viewer, state);
    sendSpawn(uuid, actor, packets[0], packets[1], [&](const protocol::Packet& packet) { send(viewer, packet); });
    // Persona pieces load asynchronously on the client. Avoid immediately showing its fallback skin.
    const auto delay = form == AvatarForm::Head && appearance->persona ? kPersonaHeadRevealFrames : 1;
    state.avatar.emplace(uuid, actor, Clock::now() + kAvatarLifetime, appearance, anchor, ids, form, mFrame + delay);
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

} // namespace leviskull
