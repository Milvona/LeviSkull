#pragma once

#include "Head.h"

#include <map>

namespace leviskull {

// A refresh borrows the nearest rows from the chunk cache; only spawned actors own a copy.
class NearbyHeads {
public:
    static constexpr std::size_t Capacity = 16;

    void add(const HeadPlacement& placement) {
        if (mSize < mEntries.size()) {
            mEntries[mSize++] = &placement;
        }
    }
    void add(HeadPlacement&&)       = delete;
    void add(const HeadPlacement&&) = delete;

    [[nodiscard]] std::size_t                           size() const noexcept { return mSize; }
    [[nodiscard]] bool                                  empty() const noexcept { return mSize == 0; }
    [[nodiscard]] std::span<const HeadPlacement* const> entries() const noexcept { return {mEntries.data(), mSize}; }
    [[nodiscard]] const Head*                           find(BlockPos pos) const noexcept {
        for (const auto* entry : entries()) {
            if (entry->first == pos) {
                return &entry->second;
            }
        }
        return nullptr;
    }

private:
    std::array<const HeadPlacement*, Capacity> mEntries{};
    std::size_t                                mSize = 0;
};

struct HeadActor {
    ActorId       id;
    std::uint64_t reveal_frame;
    ActorUuid     uuid;
    std::uint64_t animate_frame = 0;
};

class HeadView {
public:
    template <typename Spawn, typename Reveal, typename Remove, typename Animate = decltype([](ActorId) {})>
    void refresh(const NearbyHeads& nearby,
                 ActorId&           next_actor,
                 std::uint64_t      frame,
                 std::size_t        spawn_budget,
                 Spawn              spawn,
                 Reveal             reveal,
                 Remove             remove,
                 Animate            animate = {}) {
        // Reconcile old actors first. A removed head must never get a queued reveal.
        for (auto it = mShown.begin(); it != mShown.end();) {
            auto& [pos, entry] = *it;
            const auto desired = nearby.find(pos);
            if (!desired || *desired != entry.head) {
                remove(entry.actor);
                it = mShown.erase(it);
                continue;
            }
            if (!entry.visible && frame >= entry.actor.reveal_frame) {
                reveal(entry.actor.id);
                entry.visible = true;
            }
            if (entry.visible && entry.actor.animate_frame && frame >= entry.actor.animate_frame) {
                animate(entry.actor.id);
                entry.actor.animate_frame = 0;
            }
            ++it;
        }

        for (const auto* placement : nearby.entries()) {
            if (!spawn_budget) {
                break;
            }
            const auto& [pos, head] = *placement;
            if (mShown.contains(pos)) {
                continue;
            }
            const auto actor_id = next_actor++;
            if (auto actor = spawn(actor_id, pos, head)) {
                mShown.emplace(pos, Entry{head, *actor});
                --spawn_budget;
            }
        }
    }

    template <typename Remove> void clear(Remove remove) {
        for (const auto& [pos, entry] : mShown) {
            remove(entry.actor);
        }
        mShown.clear();
    }

private:
    struct Entry {
        Head      head;
        HeadActor actor;
        bool      visible = false;
    };

    std::map<BlockPos, Entry> mShown;
};

} // namespace leviskull
