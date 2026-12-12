#include "SkinFixture.h"
#include "appearance/Appearance.h"
#include "appearance/BedrockModel.h"
#include "appearance/ClassicSkin.h"
#include "appearance/SkinKey.h"
#include "protocol/Packets.h"
#include "storage/SkinCache.h"
#include "storage/Store.h"

#include <array>
#include <cstddef>
#include <memory>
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

void testSkinProjection() {
    using namespace leviskull;
    Store      store(":memory:");
    const auto original = test::personaFixture(512 * 1024);
    const auto stripped = test::personaFixture(512 * 1024, false);
    const auto key      = store.savePersona(original);
    const auto plainKey = store.savePersona(stripped);
    require(key && plainKey && *key != *plainKey, "save separate masked and cape-free fixtures");
    const auto maskedWire   = protocol::serializePersonaSkin(original, *key);
    const auto animatedWire = protocol::serializePersonaSkin(stripped, *plainKey);
    const auto both         = maskedWire.size() + animatedWire.size();
    const auto compact      = both - original.before_full_id.size();
    for (bool maskedFirst : {false, true}) {
        SkinCache  cache;
        const auto first = cache.get(store, *key, maskedFirst);
        require(first && std::get<PersonaVisual>(*first).wire == (maskedFirst ? maskedWire : animatedWire)
                    && cache.bytes() == compact,
                "one requested form stores the shared geometry just once");
        cache.noticeSaved(*key);
        require(cache.get(store, *key, maskedFirst) == first, "one pending form is not a negative cache hit");
        const auto animated = cache.animated(store, *key);
        const auto masked   = cache.get(store, *key);
        require(animated && *animated == animatedWire && masked && std::get<PersonaVisual>(*masked).wire == maskedWire
                    && cache.bytes() == both && cache.size() == 1,
                "first use expands only the other form and preserves exact IDs, pieces and wire bytes");
        require(cache.animated(store, *key) == animated && cache.get(store, *key) == masked,
                "repeated mixed placement and wear reuse both forms");
        cache.clear();
        require(*animated == animatedWire && std::get<PersonaVisual>(*masked).wire == maskedWire && cache.bytes() == 0
                    && cache.size() == 0,
                "both retained forms survive cache clear");
    }

    SkinCache  tight(2, compact);
    const auto retained = tight.animated(store, *key);
    const auto uncached = tight.get(store, *key);
    require(retained && uncached && std::get<PersonaVisual>(*uncached).wire == maskedWire && tight.bytes() == compact
                && tight.animated(store, *key) == retained,
            "over-budget expansion keeps the compact entry and returns an independently owned wire");
    const auto plain = tight.get(store, *plainKey);
    require(plain && tight.animated(store, *plainKey).get() == &std::get<PersonaVisual>(*plain).wire
                && tight.bytes() == animatedWire.size() && *retained == animatedWire,
            "a cape-free asset shares both forms; evicted aliases remain valid");

    const auto other = store.savePersona(test::personaFixture(512 * 1024, true, 'q'));
    SkinCache  expanding(2, 2 * compact);
    require(other && expanding.animated(store, *other) && expanding.animated(store, *key) && expanding.size() == 2,
            "two compact entries fit the budget");
    require(expanding.get(store, *other) && expanding.size() == 1 && expanding.bytes() == both,
            "expanding the older entry touches it and evicts the other key");
    auto damaged = maskedWire;
    damaged[damaged.size() / 2] ^= 1;
    require(!projectPersona(*key, damaged, true) && !projectPersona(*key, damaged, false),
            "both projections reject changed stored content");

    std::array<std::string, 64>                        keys;
    std::array<std::shared_ptr<const std::string>, 64> wires;
    SkinCache                                          many;
    for (std::size_t i = 0; i < keys.size(); ++i) {
        const auto saved = store.savePersona(test::personaFixture(65536, true, static_cast<char>(i)));
        require(saved.has_value(), "save stress asset");
        keys[i]  = *saved;
        wires[i] = many.animated(store, *saved);
        require(wires[i] && wires[i]->size() > 65536, "load stress asset");
    }
    for (std::size_t observer = 0; observer < 128; ++observer) {
        for (std::size_t i = 0; i < keys.size(); ++i) {
            require(many.animated(store, keys[i]) == wires[i], "all observers borrow the exact same animation wire");
        }
    }
    require(many.size() == keys.size() && many.bytes() < keys.size() * (65536 + 1024),
            "large animated-only audience holds one geometry per skin");
}

void testClassicTransparency() {
    using namespace leviskull;
    Store store(":memory:");
    for (const int width : {64, 128}) {
        const int   scale = width / 64;
        std::string rgba(static_cast<std::size_t>(width * width * 4), '\xff');
        const auto  alpha = [&](int x, int y) -> char& {
            return rgba[static_cast<std::size_t>((y * scale * width + x * scale) * 4 + 3)];
        };
        alpha(8, 8)        = 0;      // Transparent base face.
        alpha(8, 0)        = '\x51'; // Translucent top.
        alpha(40, 8)       = 0;      // Transparent hat layer.
        const auto texture = makeTexture(rgba, width == 128);
        const auto view    = inspectTexture(rgba, width, width, 4, width == 128);
        require(texture && view && view->rgba.data() == rgba.data() && store.saveClassic(*view) == texture->key,
                "a borrowed native atlas gives the same identity as an owned texture");
        rgba.clear(); // The stored payload must not borrow the native buffer.

        SkinCache  cache;
        const auto placed   = cache.get(store, texture->key, false);
        const auto animated = cache.animated(store, texture->key);
        require(placed && animated && animated.get() == &std::get<ClassicVisual>(*placed).wire
                    && cache.get(store, texture->key, true) == placed,
                "placement and mounted displays reuse the same classic texture, with or without the pack");

        protocol::SpawnBatch batch;
        const auto&          list    = batch.list({}, 1, animated);
        const auto           entries = readAppearances(list.id, list.payload);
        require(entries && entries->size() == 1 && entries->front().skin_id == texture->key
                    && entries->front().full_id == texture->key
                    && entries->front().before_full_id.find(texture->skin.rgba) != std::string::npos,
                "skin preload preserves the original identity and all RGBA bytes, including alpha");
    }
}
