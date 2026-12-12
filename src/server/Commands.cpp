#include "Inventory.h"
#include "Plugin.h"
#include "ServerMessages.h"
#include "appearance/Appearance.h"
#include "lookup/JavaSkin.h"

#include "ll/api/command/CommandHandle.h"
#include "ll/api/command/CommandRegistrar.h"
#include "ll/api/i18n/I18n.h"
#include "ll/api/io/Logger.h"
#include "ll/api/mod/NativeMod.h"
#include "ll/api/service/Bedrock.h"
#include "mc/server/ServerLevel.h"
#include "mc/server/commands/CommandOrigin.h"
#include "mc/server/commands/CommandOutput.h"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <functional>
#include <stdexcept>
#include <utility>
#include <variant>

namespace leviskull {

namespace msg = messages;

// LeviLamina reflects the option names through Boost.PFR, so the aggregate needs linkage.
struct CommandArgs {
    std::string mode;
    std::string value;
    std::string target;
};

namespace {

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

msg::Language serverLanguage() {
    return msg::fromLocale(ll::i18n::getDefaultLocaleCode());
}

void LeviSkull::sendUsage(CommandOutput& output, bool persona) {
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

Player* LeviSkull::findPlayer(std::string_view name) {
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

void LeviSkull::registerCommands() {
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
}

void LeviSkull::dispatch(const CommandOrigin& origin, CommandOutput& output, std::span<const std::string_view> args) {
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
    auto&      player = static_cast<Player&>(*entity);
    const auto viewer = mStore ? mViewers.find(player.getUuid()) : mViewers.end();
    if (viewer == mViewers.end()) {
        output.error(msg::kClientNotReady.get(serverLanguage()));
        return;
    }
    auto& state = viewer->second;

    try {
        if (mode == "avatar") {
            if (!persona) {
                output.error(msg::kAvatarPermission.get(serverLanguage()));
                return;
            }
            handleAvatar(player, state, output, args);
            return;
        }
        if (mode == "java" || mode == "texture") {
            if (args.size() != 2) {
                sendUsage(output, persona);
                return;
            }
            requestJava(player, state, mode == "java" ? JavaSource::Player : JavaSource::Texture, args[1]);
            return;
        }

        const std::size_t index = mode == "bedrock" ? 1 : 0;
        if (args.size() > index + 1) {
            sendUsage(output, persona);
            return;
        }
        if (const auto* source = args.size() == index ? &player : findPlayer(args[index])) {
            giveBedrockHead(player, *source);
            return;
        }
        if (mode == "bedrock") {
            requestBedrock(player, state, args[index]);
            return;
        }
        reply(player, msg::kNoOnlinePlayer);
    } catch (const std::exception& error) {
        reportCreateError(player, error);
    }
}

void LeviSkull::reportCreateError(Player& sender, const std::exception& error) {
    logger().error("{}", msg::kLogCreateFailed.get(serverLanguage(), error.what()));
    try {
        reply(sender, msg::kCreateFailed);
    } catch (const std::exception& sendError) {
        logger().warn("LeviSkull could not notify the recipient: {}", sendError.what());
    }
}

void LeviSkull::requestBedrock(Player& player, Viewer& state, std::string_view name) {
    if (!mOfflineBedrock) {
        reply(player, msg::kOfflineDisabled);
        return;
    }
    auto key = bedrockGamertag(name);
    if (!key) {
        reply(player, msg::kInvalidGamertag);
        return;
    }
    if (state.bedrock_request) {
        reply(player, msg::kBedrockPending);
        return;
    }
    if (!mBedrock) {
        mBedrock.emplace();
    }
    if (!mBedrock->submit(*key)) {
        reply(player, msg::kBedrockBusy);
        return;
    }
    state.bedrock_request = BedrockRequest{std::move(*key), std::string(name)};
    reply(player, msg::kBedrockSearching);
}

template <typename Worker, typename Request, typename KeyOf, typename Deliver>
void LeviSkull::deliverLookups(TickPlayers&           audience,
                               std::optional<Worker>& worker,
                               std::optional<Request> Viewer::* slot,
                               KeyOf                            keyOf,
                               Deliver                          deliver) {
    if (!worker) {
        return;
    }
    using Completion     = typename Worker::Completion;
    const auto completed = worker->takeCompleted();
    if (completed.empty()) {
        return;
    }
    for (auto* player : audience.get()) {
        const auto viewer = mViewers.find(player->getUuid());
        if (viewer == mViewers.end()) {
            continue;
        }
        auto& request = viewer->second.*slot;
        if (!request) {
            continue;
        }
        const auto result = std::ranges::find(completed, std::invoke(keyOf, *request), &Completion::key);
        if (result == completed.end()) {
            continue;
        }
        auto consumed = std::move(*request);
        request.reset();
        try {
            deliver(*player, consumed, *result->result);
        } catch (const std::exception& error) {
            reportCreateError(*player, error);
        }
    }
}

void LeviSkull::deliverBedrock(TickPlayers& audience) {
    deliverLookups(audience,
                   mBedrock,
                   &Viewer::bedrock_request,
                   &BedrockRequest::key,
                   [this](Player& player, const BedrockRequest& request, const BedrockResult& result) {
                       if (const auto* error = std::get_if<BedrockError>(&result)) {
                           reply(player, bedrockErrorText(*error));
                           return;
                       }
                       if (const auto id = mStore->saveModel(std::get<HeadModel>(result))) {
                           giveHeadItem(player, *id, msg::kPlayerHead.get(serverLanguage(), request.display_name));
                       } else {
                           reply(player, msg::kModelSaveFailed);
                       }
                   });
}

void LeviSkull::requestJava(Player& player, Viewer& state, JavaSource source, std::string_view value) {
    auto key = makeJavaKey(source, value);
    if (!key) {
        reply(player, source == JavaSource::Player ? msg::kBadJavaName : msg::kBadTextureInput);
        return;
    }
    if (state.java_request) {
        reply(player, msg::kJavaPending);
        return;
    }
    if (!mJava) {
        mJava.emplace();
    }
    if (!mJava->submit(*key)) {
        reply(player, msg::kJavaBusy);
        return;
    }
    state.java_request = std::move(*key);
    reply(player, msg::kJavaSearching);
}

void LeviSkull::deliverJava(TickPlayers& audience) {
    deliverLookups(audience,
                   mJava,
                   &Viewer::java_request,
                   std::identity{},
                   [this](Player& player, const JavaKey&, const JavaResult& result) {
                       if (const auto* error = std::get_if<JavaError>(&result)) {
                           reply(player, javaErrorText(*error));
                           return;
                       }
                       const auto& skin     = std::get<JavaSkin>(result);
                       const auto  language = serverLanguage();
                       const auto  title = skin.player_name.empty() ? std::string(msg::kJavaTextureHead.get(language))
                                                                    : msg::kPlayerHead.get(language, skin.player_name);
                       giveHead(player, skin.texture, title);
                   });
}

void LeviSkull::giveBedrockHead(Player& player, const Player& source) {
    if (const auto texture = native::texture(source)) {
        giveHead(player, *texture, msg::kPlayerHead.get(serverLanguage(), source.getRealName()));
    } else {
        reply(player, msg::kUnsupportedBedrockSkin);
    }
}

void LeviSkull::giveHead(Player& player, const Texture& texture, std::string_view title) {
    mStore->saveClassic(texture);
    giveHeadItem(player, texture.key, title);
}

void LeviSkull::givePersonaHead(Player& player, const AvatarAppearance& appearance) {
    if (!appearance.persona) {
        reply(player, msg::kNotPersona);
        return;
    }
    const auto key = mStore->savePersona(appearance);
    if (!key) {
        reply(player, msg::kPersonaSaveFailed);
        return;
    }
    giveHeadItem(player, *key, msg::kPersonaHead.get(serverLanguage()));
}

void LeviSkull::giveHeadItem(Player& player, const std::string& key, std::string_view title) {
    mSkins.noticeSaved(key);
    bool synced = true;
    try {
        if (!native::give(player, key, title)) {
            reply(player, msg::kInventoryFull);
            return;
        }
    } catch (const native::InventorySyncError& error) {
        logger().warn("LeviSkull head issued but inventory sync failed: {}", error.what());
        synced = false;
    }
    try {
        reply(player, synced ? msg::kIssued : msg::kIssuedSyncFailed, title);
    } catch (const std::exception& error) {
        logger().warn("LeviSkull head issued but receipt failed: {}", error.what());
    }
}

} // namespace leviskull
