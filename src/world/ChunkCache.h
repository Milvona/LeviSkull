#pragma once

#include "NearbyHeads.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <string_view>
#include <unordered_map>

namespace leviskull {

class ChunkCache {
public:
    ChunkCache()                             = default;
    ChunkCache(const ChunkCache&)            = delete;
    ChunkCache& operator=(const ChunkCache&) = delete;

    void load(const std::string& dimension, ChunkPos chunk) { mDimensions[dimension].try_emplace(chunk); }

    void unload(std::string_view dimension, ChunkPos chunk) {
        if (const auto dim = mDimensions.find(dimension); dim != mDimensions.end()) {
            if (const auto it = dim->second.find(chunk); it != dim->second.end()) {
                release(it->second);
                dim->second.erase(it);
            }
            if (dim->second.empty()) {
                mDimensions.erase(dim);
            }
        }
    }

    void invalidate(std::string_view dimension, ChunkPos chunk) {
        if (const auto dim = mDimensions.find(dimension); dim != mDimensions.end()) {
            if (const auto it = dim->second.find(chunk); it != dim->second.end()) {
                release(it->second);
            }
        }
    }

    [[nodiscard]] bool contains(std::string_view dimension, ChunkPos chunk) const {
        const auto dim = mDimensions.find(dimension);
        return dim != mDimensions.end() && dim->second.contains(chunk);
    }

    void clear() {
        mCandidates.clear();
        mResident.clear();
        mDimensions.clear();
    }

    void evictUnused(std::uint64_t frame) {
        if (frame % kIdleFrames != 0) {
            return;
        }
        // Only walk loaded row payloads, not the persistent index of occupied chunks.
        for (std::size_t i = 0; i < mResident.size();) {
            auto& entry = *mResident[i];
            if (frame >= entry.lastSeen && frame - entry.lastSeen >= kIdleFrames) {
                release(entry);
            } else {
                ++i;
            }
        }
    }

    // Single server thread. Consume the result before invalidating or unloading rows;
    // neither callback may mutate the cache. The result is in nearest-first order.
    template <typename Read, typename Visible>
    [[nodiscard]] NearbyHeads nearby(std::string_view dimension,
                                     Point            center,
                                     int              radius,
                                     std::size_t      limit,
                                     Read             read,
                                     Visible          visible,
                                     std::uint64_t    frame = 0) {
        const auto dim = mDimensions.find(dimension);
        if (dim == mDimensions.end() || limit == 0 || radius < 0 || !std::isfinite(center.x) || !std::isfinite(center.y)
            || !std::isfinite(center.z)) {
            return {};
        }

        const auto toChunk = [](double block) {
            constexpr double minBlock = std::numeric_limits<int>::min();
            constexpr double maxBlock = std::numeric_limits<int>::max();
            return static_cast<int>(std::floor(std::clamp(block, minBlock, maxBlock) / 16.0));
        };
        const auto minX          = toChunk(static_cast<double>(center.x) - radius);
        const auto minZ          = toChunk(static_cast<double>(center.z) - radius);
        const auto maxX          = toChunk(static_cast<double>(center.x) + radius);
        const auto maxZ          = toChunk(static_cast<double>(center.z) + radius);
        const auto radiusSquared = static_cast<double>(radius) * radius;
        mCandidates.clear();
        const auto readEntry = [&](ChunkPos chunk, Entry& entry) {
            if (!entry.heads) {
                auto heads = read(chunk);
                mResident.push_back(&entry);
                entry.residentIndex = mResident.size() - 1;
                entry.heads.emplace(std::move(heads));
            }
            entry.lastSeen = frame;
            for (const auto& placement : *entry.heads) {
                const auto& pos      = placement.first;
                const auto  dx       = static_cast<double>(pos.x) - center.x;
                const auto  dy       = static_cast<double>(pos.y) - center.y;
                const auto  dz       = static_cast<double>(pos.z) - center.z;
                const auto  distance = dx * dx + dy * dy + dz * dz;
                if (distance <= radiusSquared) {
                    mCandidates.push_back({distance, &placement});
                }
            }
        };
        const auto area = static_cast<std::uint64_t>(maxX - minX + 1) * (maxZ - minZ + 1);
        if (area > dim->second.size()) {
            for (auto& [chunk, entry] : dim->second) {
                if (chunk.x >= minX && chunk.x <= maxX && chunk.z >= minZ && chunk.z <= maxZ) {
                    readEntry(chunk, entry);
                }
            }
        } else {
            for (int x = minX; x <= maxX; ++x) {
                for (int z = minZ; z <= maxZ; ++z) {
                    if (const auto it = dim->second.find({x, z}); it != dim->second.end()) {
                        readEntry(it->first, it->second);
                    }
                }
            }
        }

        const auto rank = [](const RankedHead& head) { return std::pair(head.distance, head.placement->first); };
        std::ranges::make_heap(mCandidates, std::ranges::greater{}, rank);
        NearbyHeads result;
        const auto  cap = std::min(limit, NearbyHeads::Capacity);
        while (!mCandidates.empty() && result.size() < cap) {
            std::ranges::pop_heap(mCandidates, std::ranges::greater{}, rank);
            const auto* placement = mCandidates.back().placement;
            mCandidates.pop_back();
            if (visible(placement->first, placement->second)) {
                result.add(*placement);
            }
        }
        mCandidates.clear();
        return result;
    }

private:
    static constexpr std::uint64_t kIdleFrames = 240;

    struct Entry {
        std::optional<ChunkHeads> heads;
        std::size_t               residentIndex = 0;
        std::uint64_t             lastSeen      = 0;
    };

    struct RankedHead {
        double               distance;
        const HeadPlacement* placement;
    };

    struct ChunkHash {
        std::size_t operator()(ChunkPos chunk) const noexcept {
            // Mix both axes: neighboring and negative coordinates should not cluster.
            const auto x    = static_cast<std::uint64_t>(static_cast<std::uint32_t>(chunk.x));
            const auto z    = static_cast<std::uint64_t>(static_cast<std::uint32_t>(chunk.z));
            auto       hash = (x << 32) | z;
            hash ^= hash >> 30;
            hash *= 0xbf58476d1ce4e5b9ULL;
            hash ^= hash >> 27;
            hash *= 0x94d049bb133111ebULL;
            return static_cast<std::size_t>(hash ^ (hash >> 31));
        }
    };

    void release(Entry& entry) {
        if (!entry.heads) {
            return;
        }
        auto* tail                     = mResident.back();
        mResident[entry.residentIndex] = tail;
        tail->residentIndex            = entry.residentIndex;
        mResident.pop_back();
        entry.heads.reset();
    }

    // Node addresses survive index growth; removals unlink resident pointers before erasing nodes.
    std::map<std::string, std::unordered_map<ChunkPos, Entry, ChunkHash>, std::less<>> mDimensions;
    std::vector<Entry*>                                                                mResident;
    std::vector<RankedHead>                                                            mCandidates;
};

} // namespace leviskull
