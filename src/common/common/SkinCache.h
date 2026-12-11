#pragma once

#include "Store.h"

#include <list>
#include <unordered_map>

namespace leviskull {

struct ClassicVisual {
    std::string wire;
};

using SkinVisual = std::variant<ClassicVisual, PersonaSnapshot, HeadModel>;

// Main-thread cache shared by placement, wear, stands and frames. Views hold an
// aliasing shared_ptr when retaining packet bytes across a refresh or eviction.
class SkinCache {
public:
    explicit SkinCache(std::size_t max_entries = 256, std::size_t max_bytes = 32 * 1024 * 1024)
        : mMaxEntries(max_entries), mMaxBytes(max_bytes) {}

    [[nodiscard]] std::shared_ptr<const SkinVisual>  get(const Store& store, std::string_view key);
    [[nodiscard]] std::shared_ptr<const std::string> animated(const Store& store, std::string_view key);
    void                                             noticeSaved(std::string_view key);
    void                                             clear() noexcept;

    [[nodiscard]] std::size_t bytes() const noexcept { return mBytes; }
    [[nodiscard]] std::size_t size() const noexcept { return mEntries.size(); }

private:
    struct Hash {
        using is_transparent = void;
        std::size_t operator()(std::string_view key) const noexcept { return std::hash<std::string_view>{}(key); }
    };
    struct Entry {
        std::shared_ptr<const SkinVisual> visual;
        std::list<std::string>::iterator  recent;
        std::size_t                       bytes;
    };

    const std::size_t                                             mMaxEntries, mMaxBytes;
    std::size_t                                                   mBytes = 0;
    std::list<std::string>                                        mRecent;
    std::unordered_map<std::string, Entry, Hash, std::equal_to<>> mEntries;
};

} // namespace leviskull
