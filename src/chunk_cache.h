#pragma once

#include "store.h"
#include "view.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <map>

namespace leviskull {

class ChunkCache {
  public:
    void load(const std::string &dimension, ChunkPos chunk)
    {
        dimensions_[dimension].try_emplace(chunk);
    }

    void unload(std::string_view dimension, ChunkPos chunk)
    {
        if (const auto it = dimensions_.find(dimension); it != dimensions_.end()) {
            it->second.erase(chunk);
            if (it->second.empty()) {
                dimensions_.erase(it);
            }
        }
    }

    void invalidate(std::string_view dimension, ChunkPos chunk)
    {
        if (const auto dim = dimensions_.find(dimension); dim != dimensions_.end()) {
            if (const auto it = dim->second.find(chunk); it != dim->second.end()) {
                it->second.heads.reset();
            }
        }
    }

    [[nodiscard]] bool contains(std::string_view dimension, ChunkPos chunk) const
    {
        const auto dim = dimensions_.find(dimension);
        return dim != dimensions_.end() && dim->second.contains(chunk);
    }

    void clear()
    {
        dimensions_.clear();
    }

    // Keep the sparse index; release row payloads for chunks players no longer visit.
    void evictUnused(std::uint64_t frame)
    {
        if (frame % 240 != 0) {
            return;
        }
        for (auto &[dimension, entries] : dimensions_) {
            for (auto &[pos, entry] : entries) {
                if (entry.heads && frame - entry.last_seen >= 240) {
                    entry.heads.reset();
                }
            }
        }
    }

    template <typename Read, typename Visible>
    NearbyHeads nearby(std::string_view dimension, Point center, int radius, std::size_t limit, Read read,
                       Visible visible, std::uint64_t frame = 0)
    {
        const auto dim = dimensions_.find(dimension);
        if (dim == dimensions_.end() || limit == 0) {
            return {};
        }

        struct Candidate {
            double distance;
            BlockPos pos;
            const Head *head;
        };
        std::vector<Candidate> candidates;
        const auto to_chunk = [](double block) { return static_cast<int>(std::floor(block / 16.0)); };
        const auto max_x = to_chunk(static_cast<double>(center.x) + radius);
        const auto max_z = to_chunk(static_cast<double>(center.z) + radius);
        for (int x = to_chunk(static_cast<double>(center.x) - radius); x <= max_x; ++x) {
            for (int z = to_chunk(static_cast<double>(center.z) - radius); z <= max_z; ++z) {
                const ChunkPos chunk{x, z};
                const auto it = dim->second.find(chunk);
                if (it == dim->second.end()) {
                    continue;
                }
                auto &entry = it->second;
                entry.last_seen = frame;
                if (!entry.heads) {
                    entry.heads = read(chunk);
                }
                for (const auto &[pos, head] : *entry.heads) {
                    const double dx = static_cast<double>(pos.x) - center.x;
                    const double dy = static_cast<double>(pos.y) - center.y;
                    const double dz = static_cast<double>(pos.z) - center.z;
                    const auto distance = dx * dx + dy * dy + dz * dz;
                    if (distance <= static_cast<double>(radius) * radius) {
                        candidates.push_back({distance, pos, &head});
                    }
                }
            }
        }

        // Stale and unsupported heads must not consume a visible slot.
        const auto order = [](const Candidate &entry) { return std::pair(entry.distance, entry.pos); };
        std::ranges::make_heap(candidates, std::ranges::greater{}, order);
        NearbyHeads result;
        while (!candidates.empty() && result.size() < limit) {
            std::ranges::pop_heap(candidates, std::ranges::greater{}, order);
            const auto [distance, pos, head] = candidates.back();
            candidates.pop_back();
            if (visible(pos, *head)) {
                result.emplace(pos, *head);
            }
        }
        return result;
    }

  private:
    struct Entry {
        std::optional<ChunkHeads> heads;
        std::uint64_t last_seen = 0;
    };
    std::map<std::string, std::map<ChunkPos, Entry>, std::less<>> dimensions_;
};

}  // namespace leviskull
