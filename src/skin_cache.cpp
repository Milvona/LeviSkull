#include "skin_cache.h"

namespace leviskull {
namespace {

std::shared_ptr<const SkinVisual> load(const Store &store, std::string_view key)
{
    auto stored = store.loadSkin(key);
    if (!stored) {
        return {};
    }
    return std::visit(
        [key](auto &&asset) -> std::shared_ptr<const SkinVisual> {
            using Asset = std::remove_cvref_t<decltype(asset)>;
            if constexpr (std::is_same_v<Asset, ClassicSkin>) {
                auto wire =
                    protocol::serializeClassicSkin(key, asset.rgba, protocol::kSkinEngineVersion, asset.slim);
                return std::make_shared<const SkinVisual>(ClassicVisual{std::move(wire)});
            }
            else {
                return std::make_shared<const SkinVisual>(std::move(asset));
            }
        },
        std::move(*stored));
}
std::size_t wireBytes(const ClassicVisual &skin)
{
    return skin.wire.size();
}
std::size_t wireBytes(const PersonaSnapshot &skin)
{
    return skin.wire.size() + (skin.without_cape ? skin.without_cape->size() : 0);
}
std::size_t wireBytes(const HeadModel &skin)
{
    return skin.rgba.size() + skin.geometry.size();
}

}  // namespace

std::shared_ptr<const SkinVisual> SkinCache::get(const Store &store, std::string_view key)
{
    if (auto it = entries_.find(key); it != entries_.end()) {
        recent_.splice(recent_.begin(), recent_, it->second.recent);
        return it->second.visual;
    }
    if (!skinKind(key)) {
        return {};
    }
    auto visual = load(store, key);
    const auto size = visual ? std::visit([](const auto &asset) { return wireBytes(asset); }, *visual) : 0;
    if (!max_entries_ || size > max_bytes_) {
        return visual;
    }

    recent_.emplace_front(key);
    try {
        entries_.emplace(recent_.front(), Entry{visual, recent_.begin(), size});
    }
    catch (...) {
        recent_.pop_front();
        throw;
    }
    bytes_ += size;
    while (entries_.size() > max_entries_ || bytes_ > max_bytes_) {
        const auto victim = entries_.find(recent_.back());
        bytes_ -= victim->second.bytes;
        entries_.erase(victim);
        recent_.pop_back();
    }
    return visual;
}

std::shared_ptr<const std::string> SkinCache::animated(const Store &store, std::string_view key)
{
    if (!canAnimateSkin(key)) {
        return {};
    }
    auto visual = get(store, key);
    if (!visual) {
        return {};
    }
    if (const auto *classic = std::get_if<ClassicVisual>(visual.get())) {
        return {std::move(visual), &classic->wire};
    }
    if (const auto *persona = std::get_if<PersonaSnapshot>(visual.get())) {
        return {std::move(visual), &persona->animated()};
    }
    return {};
}

void SkinCache::noticeSaved(std::string_view key)
{
    const auto it = entries_.find(key);
    if (it != entries_.end() && !it->second.visual) {
        recent_.erase(it->second.recent);
        entries_.erase(it);
    }
}

void SkinCache::clear() noexcept
{
    entries_.clear();
    recent_.clear();
    bytes_ = 0;
}

}  // namespace leviskull
