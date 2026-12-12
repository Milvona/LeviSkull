#include "appearance/ClassicSkin.h"
#include "commands/LookupBatch.h"
#include "commands/Messages.h"
#include "lookup/BedrockLookup.h"
#include "lookup/JavaWorker.h"
#include "server/Inventory.h"
#include "storage/SkinCache.h"
#include "storage/Store.h"

#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>

namespace leviskull::tests {
namespace {

void require(bool ok, const char* message) {
    if (!ok) {
        throw std::runtime_error(message);
    }
}

struct Inventory {
    bool full       = false;
    bool failSync   = false;
    int  adds       = 0;
    int  sends      = 0;
    bool reselected = false;

    bool add(int& count) {
        ++adds;
        if (count != 1) {
            throw std::invalid_argument("add");
        }
        if (full) {
            return false;
        }
        --count;
        return true;
    }
    void sendInventory(bool selectSlot) {
        ++sends;
        reselected = selectSlot;
        if (failSync) {
            throw std::runtime_error("send");
        }
    }
};

} // namespace

void testInventoryDelivery() {
    Inventory player;
    int       count = 1;
    require(native::addHead(player, count) && count == 0 && player.adds == 1 && player.sends == 1 && !player.reselected,
            "add one head then sync the receiver without reselecting a slot");
    player.full = true;
    count       = 1;
    require(!native::addHead(player, count) && count == 1 && player.adds == 2 && player.sends == 1,
            "full inventories are unchanged and do not sync");
    player.full     = false;
    player.failSync = true;
    bool committed  = false;
    try {
        (void)native::addHead(player, count);
    } catch (const native::InventorySyncError& error) {
        committed = std::string_view(error.what()) == "send";
    }
    require(committed && count == 0 && player.adds == 3 && player.sends == 2,
            "sync failure reports the committed grant without repeating it");
    bool rejected = false;
    try {
        (void)native::addHead(player, count);
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    require(rejected && player.sends == 2, "an add failure is not a sync failure");
}

void testLookupDelivery() {
    using messages::Language;
    Store                   store(":memory:");
    SkinCache               skins;
    const LookupContext     context{store, skins, Language::English};
    const auto              texture = *makeTexture(std::string(64 * 64 * 4, 'a'), true);
    const auto              key     = *makeJavaKey(JavaSource::Player, "Example");
    const auto              other   = *makeJavaKey(JavaSource::Player, "Other");
    const auto              ok      = std::make_shared<const JavaResult>(JavaSkin{"Example", texture});
    const auto              missing = std::make_shared<const JavaResult>(JavaError::NoSkin);
    LookupBatch<JavaWorker> batch({{other, missing}, {key, ok}});
    auto                    pending = makeJavaKey(JavaSource::Player, "Unrelated");
    const auto unexpected = [](const auto&, const LookupOutcome&) { throw std::runtime_error("wrong recipient"); };
    batch.deliver(pending, std::identity{}, context, unexpected);
    require(pending && !store.hasSkin(texture.key) && !skins.animated(store, texture.key),
            "unmatched and disconnected requests do not write a skin or consume another request");
    pending = other;
    batch.deliver(pending, std::identity{}, context, [](const auto&, const LookupOutcome& outcome) {
        require(std::get<messages::Text>(outcome).english == messages::kJavaNoSkin.english, "preserve provider error");
    });
    require(!pending && !store.hasSkin(texture.key), "an error consumes only its own request");

    const LookupOutcome* shared = nullptr;
    for (int i = 0; i < 128; ++i) {
        Inventory player{.full = i == 0};
        pending = makeJavaKey(JavaSource::Player, "EXAMPLE");
        batch.deliver(pending, std::identity{}, context, [&](const auto& request, const LookupOutcome& outcome) {
            const auto& item = std::get<LookupHead>(outcome);
            require(!pending && request == key && item.key == texture.key && item.title == "Example's Head",
                    "deliver only the matching item after consuming the request");
            require(!shared || shared == &outcome, "every recipient shares the same prepared result");
            shared    = &outcome;
            int count = 1;
            require(native::addHead(player, count) == !player.full, "each inventory decides independently");
            pending = other;
        });
        require(pending == other && player.adds == 1 && player.sends == (player.full ? 0 : 1),
                "a full first recipient does not block others or clear a new request");
    }
    require(skins.animated(store, texture.key) != nullptr, "a shared save invalidates a cached miss");

    const auto model = std::make_shared<const BedrockResult>(HeadModel{"{}", std::string(kModelRgbaSize, 'b')});
    LookupBatch<BedrockWorker> offline({{"test player", model}});
    std::string                modelKey;
    for (const auto name : {"Test Player", "TEST PLAYER"}) {
        std::optional<BedrockRequest> request{BedrockRequest{*bedrockGamertag(name), name}};
        offline.deliver(
            request, &BedrockRequest::key, context, [&](const auto& consumed, const LookupOutcome& outcome) {
                const auto& head = std::get<LookupHead>(outcome);
                require(consumed.display_name == name && head.title.empty()
                            && (modelKey.empty() || modelKey == head.key),
                        "offline model sharing retains the recipient's spelling");
                modelKey = head.key;
            });
        require(!request && store.hasSkin(modelKey), "model saved before issuance");
    }
}

void testLookupFailure() {
    Store               store(":memory:");
    SkinCache           skins;
    const LookupContext context{store, skins, messages::Language::Chinese};
    const auto          key     = *makeJavaKey(JavaSource::Texture, std::string(64, 'f'));
    auto                valid   = *makeTexture(std::string(64 * 64 * 4, 'x'), false);
    auto                invalid = valid;
    invalid.skin.rgba.front() ^= 1;
    LookupBatch<JavaWorker> failed({{key, std::make_shared<const JavaResult>(JavaSkin{"", invalid})}});
    std::optional<JavaKey>  pending{key};
    int                     errors  = 0;
    const auto              onError = [&](const auto&, const LookupOutcome& outcome) {
        require(std::get<messages::Text>(outcome).chinese == messages::kCreateFailed.chinese, "save failure message");
        ++errors;
    };
    bool reported = false;
    try {
        failed.deliver(pending, std::identity{}, context, onError);
    } catch (const std::invalid_argument&) {
        reported = true;
    }
    require(reported && !pending && !store.hasSkin(valid.key), "first write retains validation and failure context");
    pending = key;
    failed.deliver(pending, std::identity{}, context, onError);
    require(!pending && errors == 1, "do not repeat the failed write for each waiter");

    LookupBatch<JavaWorker> retry({{key, std::make_shared<const JavaResult>(JavaSkin{"", valid})}});
    pending = key;
    retry.deliver(pending, std::identity{}, context, [&](const auto&, const LookupOutcome& outcome) {
        require(std::get<LookupHead>(outcome).title == messages::kJavaTextureHead.chinese, "localized texture title");
    });
    require(!pending && store.hasSkin(valid.key), "a new completion retries the save");
}

} // namespace leviskull::tests
