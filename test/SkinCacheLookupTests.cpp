#include "appearance/BedrockModel.h"
#include "appearance/ClassicSkin.h"
#include "appearance/SkinKey.h"
#include "storage/SkinCache.h"
#include "storage/Store.h"

#include <array>
#include <stdexcept>
#include <string>
#include <variant>

namespace {

void require(bool result, const char* message) {
    if (!result) {
        throw std::runtime_error(message);
    }
}

} // namespace

void testSkinCacheLookup() {
    using namespace leviskull;
    Store           store(":memory:");
    SkinCache       cache(2);
    const auto      first  = makeTexture(std::string(64 * 64 * 4, '\x11'), false);
    const auto      second = makeTexture(std::string(64 * 64 * 4, '\x22'), true);
    const HeadModel model{"{\"geometry\":[]}", std::string(kModelRgbaSize, '\0')};
    const auto      modelKey = store.saveModel(model);
    require(first && second && modelKey, "prepare canonical Classic and Model skin keys");
    store.saveClassic(*first);
    store.saveClassic(*second);

    auto nonHex   = first->key;
    nonHex.back() = 'F';
    const std::array invalidKeys{first->key + '0', std::string(kSkinKeySize, 'z'), nonHex};
    for (const auto& key : invalidKeys) {
        require(!SkinKeyView::parse(key) && !store.loadSkin(key) && !cache.get(store, key)
                    && !cache.animated(store, key),
                "both cache paths still reject malformed current-format keys");
    }
    require(cache.size() == 0 && cache.bytes() == 0, "invalid keys cannot occupy a negative-cache slot");

    const auto absentModel = std::string(skinPrefix(SkinKind::Model)) + std::string(64, '0');
    require(!cache.animated(store, absentModel) && !cache.animated(store, *modelKey) && cache.size() == 0,
            "animated lookups never load or cache models");
    const auto previousModel = cache.get(store, *modelKey);
    require(previousModel && std::holds_alternative<HeadModel>(*previousModel), "ground lookup still loads a model");
    const auto warm = cache.animated(store, first->key);
    require(warm && cache.animated(store, first->key) == warm, "warming a valid animated skin reuses its wire");
    require(!cache.animated(store, *modelKey) && cache.animated(store, second->key) && cache.size() == 2,
            "animated lookup still skips a model already in the shared cache");
    const auto reloadedModel = cache.get(store, *modelKey);
    require(reloadedModel && reloadedModel != previousModel && std::holds_alternative<HeadModel>(*reloadedModel),
            "skipping a warm model does not grant it an LRU touch");
}
