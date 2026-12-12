#include "SkinCache.h"

#include "appearance/SkinKey.h"

#include <utility>
#include <variant>

namespace leviskull {
namespace {

std::size_t wireBytes(const ClassicVisual& skin) {
    return skin.wire.size();
}
std::size_t wireBytes(const PersonaVisual& skin) {
    return skin.wire.size();
}
std::size_t wireBytes(const HeadModel& skin) {
    return skin.rgba.size() + skin.geometry.size();
}

} // namespace

std::shared_ptr<const SkinVisual> SkinCache::get(const Store& store, std::string_view key, bool masked) {
    if (key.size() != kSkinKeySize) {
        return {};
    }
    if (auto it = mEntries.find(key); it != mEntries.end()) {
        auto& entry = it->second;
        mRecent.splice(mRecent.begin(), mRecent, entry.recent);
        auto& visual = entry.visuals[masked];
        if (visual || !entry.alternate) {
            return visual;
        }
        const auto& source    = std::get<PersonaVisual>(*entry.visuals[!masked]).wire;
        auto        projected = std::make_shared<const SkinVisual>(PersonaVisual{entry.alternate->apply(source)});
        // If only one form fits, keep the compact entry and let the caller own this wire.
        const auto extra = entry.alternate->length;
        if (extra <= mMaxBytes - entry.bytes) {
            visual = projected;
            entry.alternate.reset();
            entry.bytes += extra;
            mBytes += extra;
            trim();
        }
        return projected;
    }
    const auto parsed = SkinKeyView::parse(key);
    if (!parsed) {
        return {};
    }
    std::unique_ptr<PersonaPatch> alternate;
    auto                          stored = store.loadVisual(*parsed, masked, alternate);
    const auto                    visual = stored ? std::make_shared<const SkinVisual>(std::move(*stored)) : nullptr;
    const auto size = (visual ? std::visit([](const auto& asset) { return wireBytes(asset); }, *visual) : 0)
                      + (alternate ? alternate->edges.size() : 0);
    if (!mMaxEntries || size > mMaxBytes) {
        return visual;
    }

    mRecent.emplace_front(key);
    try {
        Entry entry{{}, std::move(alternate), mRecent.begin(), size};
        entry.visuals[masked] = visual;
        if (!entry.alternate) {
            entry.visuals[!masked] = visual;
        }
        mEntries.emplace(mRecent.front(), std::move(entry));
    } catch (...) {
        mRecent.pop_front();
        throw;
    }
    mBytes += size;
    trim();
    return visual;
}

void SkinCache::trim() {
    while (mEntries.size() > mMaxEntries || mBytes > mMaxBytes) {
        const auto victim = mEntries.find(mRecent.back());
        mBytes -= victim->second.bytes;
        mEntries.erase(victim);
        mRecent.pop_back();
    }
}

std::shared_ptr<const std::string> SkinCache::animated(const Store& store, std::string_view key) {
    // Models must not load or touch the LRU here. Cached keys were already validated by get().
    if (key.starts_with(skinPrefix(SkinKind::Model))) {
        return {};
    }
    auto visual = get(store, key, false);
    if (!visual) {
        return {};
    }
    if (const auto* classic = std::get_if<ClassicVisual>(visual.get())) {
        return {std::move(visual), &classic->wire};
    }
    if (const auto* persona = std::get_if<PersonaVisual>(visual.get())) {
        return {std::move(visual), &persona->wire};
    }
    return {};
}

void SkinCache::noticeSaved(std::string_view key) {
    const auto it = mEntries.find(key);
    if (it != mEntries.end() && !it->second.visuals[0] && !it->second.visuals[1]) {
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
