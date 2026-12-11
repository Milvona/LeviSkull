#include "ChunkCache.h"
#include "Wear.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <map>
#include <mutex>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace leviskull::benchmarks {

using Clock = std::chrono::steady_clock;

template <typename Before, typename After>
void compare(std::string_view name, std::size_t iterations, Before before, After after) {
    std::array<double, 5> oldTimes{}, newTimes{};
    const auto            time = [&](auto operation, double& perView) {
        std::uint64_t checksum = 0;
        const auto    start    = Clock::now();
        for (std::size_t i = 0; i < iterations; ++i) {
            checksum += operation(i);
        }
        perView =
            std::chrono::duration<double, std::nano>(Clock::now() - start).count() / static_cast<double>(iterations);
        return checksum;
    };
    for (std::size_t sample = 0; sample < oldTimes.size(); ++sample) {
        std::uint64_t oldSum, newSum;
        if (sample % 2 == 0) {
            oldSum = time(before, oldTimes[sample]);
            newSum = time(after, newTimes[sample]);
        } else {
            newSum = time(after, newTimes[sample]);
            oldSum = time(before, oldTimes[sample]);
        }
        if (oldSum != newSum || oldSum == 0) {
            throw std::runtime_error("Benchmark mismatch: " + std::string(name));
        }
    }
    std::ranges::sort(oldTimes);
    std::ranges::sort(newTimes);
    std::cout << name << ": " << std::fixed << std::setprecision(1) << oldTimes[2] << " -> " << newTimes[2]
              << " ns/view (" << std::setprecision(2) << oldTimes[2] / newTimes[2] << "x, median of five)\n";
}

static std::uint64_t headChecksum(BlockPos pos, const Head& head) {
    return static_cast<std::uint64_t>(pos.x + 128) * 1048576 + static_cast<std::uint64_t>(pos.y) * 1024
           + static_cast<std::uint64_t>(pos.z + 128) + head.skin_key.size();
}

static void ground() {
    const std::string              dimension = "world:Overworld";
    std::map<ChunkPos, ChunkHeads> rows;
    ChunkCache                     cache;
    for (int chunkX = -2; chunkX <= 1; ++chunkX) {
        for (int chunkZ = -2; chunkZ <= 1; ++chunkZ) {
            const ChunkPos chunk{chunkX, chunkZ};
            cache.load(dimension, chunk);
            for (int x = 0; x < 16; x += 3) {
                for (int z = 0; z < 16; z += 3) {
                    rows[chunk].emplace_back(BlockPos{chunkX * 16 + x, 64 + (x + z) % 4, chunkZ * 16 + z},
                                             Head{"lsk1:c:" + std::string(64, 'a'), {0, 0, 0}});
                }
            }
        }
    }
    constexpr int radius = 24;
    const auto    center = [](std::size_t i) {
        return Point{static_cast<float>(static_cast<int>(i % 8) - 4), 65, static_cast<float>((i / 8) % 8)};
    };
    const auto visible      = [](BlockPos pos, const Head&) { return (pos.x + pos.y + pos.z) % 8 != 0; };
    const auto newSelection = [&](Point point) {
        return cache.nearby(
            dimension, point, radius, NearbyHeads::Capacity, [&](ChunkPos chunk) { return rows.at(chunk); }, visible);
    };
    const auto oldSelection = [&](Point point) {
        std::vector<std::pair<double, const HeadPlacement*>> ranked;
        const auto toChunk = [](float block) { return static_cast<int>(std::floor(block / 16.0F)); };
        const int  maxX = toChunk(point.x + radius), maxZ = toChunk(point.z + radius);
        for (int x = toChunk(point.x - radius); x <= maxX; ++x) {
            for (int z = toChunk(point.z - radius); z <= maxZ; ++z) {
                const auto it = rows.find({x, z});
                if (it == rows.end()) {
                    continue;
                }
                for (const auto& row : it->second) {
                    const double dx       = static_cast<double>(row.first.x) - point.x;
                    const double dy       = static_cast<double>(row.first.y) - point.y;
                    const double dz       = static_cast<double>(row.first.z) - point.z;
                    const auto   distance = dx * dx + dy * dy + dz * dz;
                    if (distance <= radius * radius) {
                        ranked.emplace_back(distance, &row);
                    }
                }
            }
        }
        const auto order = [](const auto& row) { return std::pair(row.first, row.second->first); };
        std::ranges::make_heap(ranked, std::ranges::greater{}, order);
        std::map<BlockPos, Head> result;
        while (!ranked.empty() && result.size() < NearbyHeads::Capacity) {
            std::ranges::pop_heap(ranked, std::ranges::greater{}, order);
            const auto* row = ranked.back().second;
            ranked.pop_back();
            if (visible(row->first, row->second)) {
                result.emplace(*row);
            }
        }
        return result;
    };
    for (std::size_t i = 0; i < 64; ++i) {
        const auto owned    = oldSelection(center(i));
        const auto borrowed = newSelection(center(i));
        if (borrowed.size() != owned.size() || !std::ranges::all_of(borrowed.entries(), [&](const auto* row) {
                const auto it = owned.find(row->first);
                return it != owned.end() && it->second == row->second;
            })) {
            throw std::runtime_error("Ground selection differs from the owning baseline");
        }
    }
    compare(
        "Ground (warm cache, 576 placed heads)",
        12000,
        [&](std::size_t i) {
            const auto    selection = oldSelection(center(i));
            std::uint64_t sum       = 0;
            for (const auto& [pos, head] : selection) {
                sum += headChecksum(pos, head);
            }
            return sum;
        },
        [&](std::size_t i) {
            const auto    selection = newSelection(center(i));
            std::uint64_t sum       = 0;
            for (const auto* row : selection.entries()) {
                sum += headChecksum(row->first, row->second);
            }
            return sum;
        });
}

static void wear() {
    using Client = WearClient<int>;
    std::array<ActiveWear<int>, 64>                            owners;
    std::array<Client, 32>                                     viewers;
    std::unordered_map<int, std::unordered_set<std::uint64_t>> visibility;
    std::mutex                                                 mutex;
    constexpr float                                            radiusSquared = 24 * 24;
    for (std::size_t i = 0; i < owners.size(); ++i) {
        const auto  id = 100 + (i * 17) % owners.size();
        const Point feet{static_cast<float>(i % 9), 64, static_cast<float>(i % 13)};
        owners[i] = {{id, static_cast<int>(i), 0, feet}, {id, {feet, 0, 0}, "skin"}};
    }
    for (std::size_t i = 0; i < viewers.size(); ++i) {
        auto& viewer = viewers[i];
        viewer       = {200 + i, static_cast<int>(i), 0, {0, 64, static_cast<float>(i % 12)}};
        for (const auto& candidate : owners) {
            if ((candidate.client.id + viewer.id) % 3 == 0) {
                visibility[viewer.address].insert(candidate.client.id);
            }
        }
    }
    const auto oldSelection = [&](const Client& viewer) {
        std::map<std::uint64_t, WearTarget> result;
        for (const auto& [owner, target] : owners) {
            if (owner.id == viewer.id || owner.address == viewer.address || owner.dimension != viewer.dimension
                || distanceSquared(viewer.feet, owner.feet) > radiusSquared) {
                continue;
            }
            const bool sees = [&] {
                const std::scoped_lock lock(mutex);
                const auto             it = visibility.find(viewer.address);
                return it != visibility.end() && it->second.contains(owner.id);
            }();
            if (sees) {
                result.emplace(owner.id, target);
                if (result.size() == WearTargets::Capacity) {
                    break;
                }
            }
        }
        return result;
    };
    const auto newSelection = [&](const Client& viewer) {
        const std::scoped_lock lock(mutex);
        const auto             it = visibility.find(viewer.address);
        return it == visibility.end() ? WearTargets{}
                                      : selectWearTargets<int>(viewer, owners, radiusSquared, it->second);
    };
    for (const auto& viewer : viewers) {
        const auto old     = oldSelection(viewer);
        const auto current = newSelection(viewer);
        if (!std::ranges::equal(
                old, current.entries(), {}, [](const auto& row) { return row.first; }, &WearTargets::Entry::first)) {
            throw std::runtime_error("Wear selection differs from the per-candidate locking baseline");
        }
    }
    const auto checksum = [](const auto& targets) {
        std::uint64_t result = 0;
        for (const auto& [owner, target] : targets) {
            result = result * 31 + owner + target.revision;
        }
        return result;
    };
    compare(
        "Wear (32 observers, 64 wearers, uncontended)",
        60000,
        [&](std::size_t i) { return checksum(oldSelection(viewers[i % viewers.size()])); },
        [&](std::size_t i) {
            const auto selection = newSelection(viewers[i % viewers.size()]);
            return checksum(selection.entries());
        });
}

} // namespace leviskull::benchmarks

int main() {
    try {
        leviskull::benchmarks::ground();
        leviskull::benchmarks::wear();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
