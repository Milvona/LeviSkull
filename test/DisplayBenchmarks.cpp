#include "Benchmark.h"
#include "SkinFixture.h"
#include "StandFixture.h"
#include "appearance/Appearance.h"
#include "display/FrameSelection.h"
#include "display/StandDisplay.h"
#include "display/StandProbe.h"
#include "display/Wear.h"
#include "protocol/Packets.h"
#include "storage/SkinCache.h"
#include "storage/Store.h"
#include "world/Head.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <map>
#include <memory>
#include <numeric>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace leviskull::benchmarks {
namespace {

constexpr ActorId  kFirst     = ActorId{1} << 61;
constexpr unsigned kObservers = 128;

void movingFrames(std::string_view name, int spacing, float step) {
    constexpr unsigned ticks = 256;
    using Selection          = frame::Selection;
    struct Entry {
        std::uint64_t observed_at = 0, retry_at = 0;
        bool          visible = false;
    };
    struct View {
        Selection                 selection;
        std::map<BlockPos, Entry> frames;
    };
    std::vector<View> views(kObservers);
    for (auto& view : views) {
        for (int x = -8; x < 8; ++x) {
            for (int z = -4; z < 4; ++z) {
                view.frames.try_emplace({x * spacing, 64, z * spacing});
            }
        }
    }
    const auto position = [&](std::size_t i) {
        const auto phase = static_cast<int>((i / kObservers + i % kObservers) % 64);
        return Point{(16 - std::abs(phase - 32)) * step, 64, static_cast<float>(i % 8) / 4 - 1};
    };
    const auto checksum = [](std::span<const BlockPos> positions) {
        std::uint64_t value = 0;
        for (const auto pos : positions) {
            value = value * 31 + (pos.x + 64) * 128 + pos.z + 64;
        }
        return value;
    };
    const auto baseline = [&](std::size_t i) {
        struct Candidate {
            BlockPos pos;
            Entry*   row;
            float    distance;
        };
        const auto                                   feet = position(i);
        std::array<Candidate, Selection::kMaxFrames> candidates;
        std::size_t                                  count = 0;
        for (auto& [pos, entry] : views[i % kObservers].frames) {
            const auto d = Selection::distance(feet, pos);
            if (d <= 32 * 32 && i / kObservers >= entry.retry_at) {
                candidates[count++] = {pos, &entry, d};
            } else {
                entry.visible = false;
            }
        }
        const std::span rows(candidates.data(), count);
        const auto      visible = std::min(Selection::kMaxVisible, count);
        std::ranges::partial_sort(
            rows, rows.begin() + visible, {}, [](const Candidate& row) { return std::pair{row.distance, row.pos}; });
        std::array<BlockPos, Selection::kMaxVisible> positions;
        for (std::size_t n = 0; n < count; ++n) {
            rows[n].row->visible = n < visible;
            if (n < visible) {
                positions[n] = rows[n].pos;
            }
        }
        return checksum(std::span(positions).first(visible));
    };
    std::size_t scans = 0, full = 0;
    const auto  current = [&](std::size_t i) {
        if (!i) {
            scans = full = 0;
        }
        auto& [selection, frames] = views[i % kObservers];
        const auto tick           = i / kObservers;
        if (!tick) {
            selection.invalidate();
        }
        const auto ranked = selection.rebuild(
            position(i),
            tick,
            frames,
            [](BlockPos, Entry& row, bool) { row.visible = false; },
            [](BlockPos) { return true; });
        scans += selection.lastScanned();
        full += selection.lastScanned() == frames.size();
        if (selection.needsVisit(tick)) {
            for (std::size_t n = 0; n < selection.positions().size(); ++n) {
                ranked[n]->visible = true;
            }
            selection.settle();
        }
        return checksum(selection.positions());
    };
    constexpr auto count = kObservers * ticks;
    compare(name, count, baseline, current);
    constexpr auto exhaustive = count * Selection::kMaxFrames;
    if (step <= 0.25F && (scans >= exhaustive / 2 || full >= count / 2)) {
        throw std::runtime_error("Short movement did not reduce scans by half");
    }
    if (scans >= exhaustive || full >= count) {
        throw std::runtime_error("Continuous movement did not reuse any shortlists");
    }
    std::cout << "  128 viewers x 128 frames x 256 ticks: full scans " << count << " -> " << full
              << ", candidate distances " << exhaustive << " -> " << scans << '\n';
}

void animatedSkins() {
    Store                                             store(":memory:");
    SkinCache                                         cache;
    std::array<std::shared_ptr<const std::string>, 2> skins;
    std::size_t                                       eager = 0;
    for (std::size_t i = 0; i < skins.size(); ++i) {
        const auto key = store.savePersona(test::personaFixture(512 * 1024, true, static_cast<char>('a' + i)));
        if (!key) {
            throw std::runtime_error("Failed to persist large Persona");
        }
        const auto  stored = store.loadSkin(*key);
        const auto& both   = std::get<PersonaSnapshot>(stored.value());
        skins[i]           = cache.animated(store, *key);
        if (!skins[i] || !both.without_cape || *skins[i] != both.animated()) {
            throw std::runtime_error("Animated Persona bytes changed");
        }
        eager += both.wire.size() + both.without_cape->size();
    }
    if (cache.bytes() >= eager * 51 / 100) {
        throw std::runtime_error("Projection retained both large Persona buffers");
    }
    std::cout << "Persona payloads (2 x 512 KiB geometry, animated only): cache bytes " << eager << " -> "
              << cache.bytes() << '\n';

    const auto run = [&](bool reuse, std::size_t round) {
        std::uint64_t        checksum = 0;
        protocol::SpawnBatch batch;
        for (unsigned i = 0; i < kObservers; ++i) {
            const auto&     skin = skins[(i + round) % skins.size()];
            const ActorId   id   = kFirst + round * kObservers + i;
            const ActorUuid uuid{static_cast<std::uint8_t>(i), static_cast<std::uint8_t>(round)};
            const WearPose  pose{{static_cast<float>(i), 64, -4}, 5, 90};
            const auto      visit = [&](const protocol::Packet& list, const protocol::Packet& add) {
                checksum += list.payload.size() + list.payload[10] + list.payload[19] + list.payload[4096]
                            + add.payload.size() + add.payload[17];
            };
            if (reuse) {
                visit(batch.list(uuid, id, skin), protocol::addWornPersona(uuid, id, pose));
            } else {
                const auto pair = protocol::spawnWornPersona(uuid, id, pose, *skin);
                visit(pair[0], pair[1]);
            }
        }
        if (reuse && batch.builds() != skins.size()) {
            throw std::runtime_error("Repeated full PlayerList build in a shared refresh");
        }
        return checksum;
    };
    const auto total = skins[0]->size() + skins[1]->size();
    std::cout << "PlayerList per 128-viewer round: full builds 128 -> 2, skin bytes copied "
              << total * (kObservers / skins.size()) << " -> " << total << " (128 unique actors, no network)\n";
    compare(
        "Spawn construction (one 128-viewer batch)",
        8,
        [&](std::size_t i) { return run(false, i); },
        [&](std::size_t i) { return run(true, i); },
        "batch");
}

void repeatEquipment() {
    StandDisplay                          display;
    std::array<StandClientId, kObservers> viewers;
    std::iota(viewers.begin(), viewers.end(), 1);
    const auto stand = tests::stand::spawn(100, -200, 0, "minecraft:armor_stand", 1.0F);
    const auto key   = "lsk1:c:" + std::string(64, 'b');
    const auto slot  = tests::stand::armor(100, standprobe::SkinTag::String, false, false, key, -967);
    for (const auto id : viewers) {
        display.join(id);
        (void)display.observe(id, standprobe::AddActor, stand, {});
        (void)display.observe(id, standprobe::MobArmorEquipment, slot, {});
    }
    ActorId    actor = kFirst;
    const auto skin  = std::make_shared<const std::string>("stand");
    for (unsigned tick = 0; tick < 60; ++tick) {
        display.refresh(viewers, [&](std::string_view) { return skin; }, actor, [](auto, const auto&) {});
    }
    compare(
        "Stand repeated equipment (decode alone vs cached observer path)",
        kObservers * 256,
        [&](std::size_t) { return standprobe::readEquipmentOverlay(slot).value().hidden_head.size(); },
        [&](std::size_t i) {
            return display.observe(viewers[i % kObservers], standprobe::MobArmorEquipment, slot, {})
                .replacement.value()
                .size();
        });

    // Swap faster than the preload delay. Only the last actor per viewer may become visible.
    using enum protocol::PacketId;
    constexpr unsigned waves     = 64;
    const auto         otherKey  = "lsk1:c:" + std::string(64, 'c');
    const auto         otherSlot = tests::stand::armor(100, standprobe::SkinTag::String, false, false, otherKey, -967);
    const auto         otherSkin = std::make_shared<const std::string>("replacement");
    unsigned           lists = 0, unlists = 0, adds = 0, masks = 0;
    const StandDisplay::Send     retire = [&](const protocol::Packet& packet) { unlists += packet.id == PlayerList; };
    const StandDisplay::LoadSkin load   = [&](std::string_view requested) {
        return requested == key ? skin : requested == otherKey ? otherSkin : nullptr;
    };
    const StandDisplay::SendTo send = [&](StandClientId, const protocol::Packet& packet) {
        lists += packet.id == PlayerList;
        adds += packet.id == AddPlayer;
        masks += packet.id == MobArmorEquipment;
    };
    for (unsigned wave = 0; wave < waves; ++wave) {
        const auto& changed = wave % 2 == 0 ? otherSlot : slot;
        for (const auto id : viewers) {
            for (unsigned repeat = 0; repeat < 4; ++repeat) {
                if (display.observe(id, standprobe::MobArmorEquipment, changed, retire).replacement) {
                    throw std::runtime_error("A pending helmet replacement hid vanilla armor");
                }
            }
        }
        display.refresh(viewers, load, actor, send);
    }
    for (unsigned tick = 0; tick < 40; ++tick) {
        display.refresh(viewers, load, actor, send);
    }
    if (lists != kObservers * waves || lists != unlists || adds != kObservers || masks != adds
        || display.needsClients()) {
        throw std::runtime_error("A stale preload survived rapid equipment changes");
    }
    std::cout << "Stand churn (128 viewers x 64 swaps x 4 broadcasts): preloads " << lists << ", unlists " << unlists
              << ", final spawns " << adds << ", masks " << masks << '\n';

    const auto checksum = [](const auto& packets) {
        std::uint64_t sum = 0;
        for (const auto& packet : packets) {
            sum = sum * 31 + packet.payload.size() + packet.payload.back();
        }
        return sum;
    };
    compare(
        "Three animation tracks (encode vs fixed prefixes)",
        kObservers * 256,
        [&](std::size_t i) {
            const ActorId id = kFirst + i;
            return checksum(
                std::array{protocol::playAnimation(id, "animation.horse.baby_transform", "__runtime_controller"),
                           protocol::playAnimation(id, "animation.horse.v2.baby_transform", "esk_fit_a"),
                           protocol::playAnimation(id, "animation.horse.v2.baby_transform", "esk_fit_b")});
        },
        [&](std::size_t i) { return checksum(protocol::animatePersonaHead(kFirst + i)); });
}

} // namespace

void stressDisplays() {
    movingFrames("Frame dense (0.125 blocks/tick)", 1, 0.125F);
    movingFrames("Frame spread (0.25 blocks/tick)", 4, 0.25F);
    movingFrames("Frame fast (1 block/tick)", 1, 1.0F);
    animatedSkins();
    repeatEquipment();
}

} // namespace leviskull::benchmarks
