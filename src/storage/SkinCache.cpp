#include "SkinCache.h"

#include "appearance/SkinKey.h"
#include "protocol/Packets.h"

#include <type_traits>
#include <utility>

namespace leviskull {
namespace {

std::shared_ptr<const SkinVisual> makeVisual(std::optional<StoredSkin> stored, std::string_view key) {
    if (!stored) {
        return {};
    }
    return std::visit(
        [key](auto&& asset) -> std::shared_ptr<const SkinVisual> {
            using Asset = std::remove_cvref_t<decltype(asset)>;
            if constexpr (std::is_same_v<Asset, ClassicSkin>) {
                auto wire = protocol::serializeClassicSkin(key, asset.rgba, protocol::kSkinEngineVersion, asset.slim);
                return std::make_shared<const SkinVisual>(ClassicVisual{std::move(wire)});
            } else {
                return std::make_shared<const SkinVisual>(std::move(asset));
            }
        },
        std::move(*stored));
}
std::size_t wireBytes(const ClassicVisual& skin) {
    return skin.wire.size();
}
std::size_t wireBytes(const PersonaSnapshot& skin) {
    return skin.wire.size() + (skin.without_cape ? skin.without_cape->size() : 0);
}
std::size_t wireBytes(const HeadModel& skin) {
    return skin.rgba.size() + skin.geometry.size();
}

} // namespace

std::shared_ptr<const SkinVisual> SkinCache::get(const Store& store, std::string_view key) {
    if (key.size() != kSkinKeySize) {
        return {};
    }
    if (auto it = mEntries.find(key); it != mEntries.end()) {
        mRecent.splice(mRecent.begin(), mRecent, it->second.recent);
        return it->second.visual;
    }
    const auto parsed = SkinKeyView::parse(key);
    if (!parsed) {
        return {};
    }
    auto       visual = makeVisual(store.loadSkin(*parsed), key);
    const auto size   = visual ? std::visit([](const auto& asset) { return wireBytes(asset); }, *visual) : 0;
    if (!mMaxEntries || size > mMaxBytes) {
        return visual;
    }

    mRecent.emplace_front(key);
    try {
        mEntries.emplace(mRecent.front(), Entry{visual, mRecent.begin(), size});
    } catch (...) {
        mRecent.pop_front();
        throw;
    }
    mBytes += size;
    while (mEntries.size() > mMaxEntries || mBytes > mMaxBytes) {
        const auto victim = mEntries.find(mRecent.back());
        mBytes -= victim->second.bytes;
        mEntries.erase(victim);
        mRecent.pop_back();
    }
    return visual;
}

std::shared_ptr<const std::string> SkinCache::animated(const Store& store, std::string_view key) {
    // Models must not load or touch the LRU here. Cached keys were already validated by get().
    if (key.starts_with(skinPrefix(SkinKind::Model))) {
        return {};
    }
    auto visual = get(store, key);
    if (!visual) {
        return {};
    }
    if (const auto* classic = std::get_if<ClassicVisual>(visual.get())) {
        return {std::move(visual), &classic->wire};
    }
    if (const auto* persona = std::get_if<PersonaSnapshot>(visual.get())) {
        return {std::move(visual), &persona->animated()};
    }
    return {};
}

void SkinCache::noticeSaved(std::string_view key) {
    const auto it = mEntries.find(key);
    if (it != mEntries.end() && !it->second.visual) {
        mRecent.erase(it->second.recent);
        mEntries.erase(it);
    }
}

void SkinCache::clear() noexcept {
    mEntries.clear();
    mRecent.clear();
    mBytes = 0;
}

} // namespace leviskull
