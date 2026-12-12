#include "StandFixture.h"
#include "appearance/Appearance.h"
#include "appearance/SkinKey.h"
#include "display/FramePose.h"
#include "display/StandAnimation.h"
#include "display/StandDisplay.h"
#include "display/StandFit.h"
#include "display/Wear.h"
#include "protocol/Packets.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <numbers>
#include <span>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

namespace {
using namespace leviskull::standprobe;

void check(bool good, const char* description) {
    if (!good) {
        throw std::runtime_error(description);
    }
}

using leviskull::tests::stand::armor;
using leviskull::tests::stand::spawn;
using leviskull::tests::stand::update;
using leviskull::tests::stand::Wire;

void testWire() {
    Trace trace;
    trace.feed(AddActor, spawn(700, -170, 12));
    const auto initial = trace.take();
    check(initial.size() == 1 && initial[0].kind == EventKind::Spawn && initial[0].runtime == 700
              && initial[0].unique == -170 && initial[0].metadata && initial[0].metadata->pose == 12
              && initial[0].metadata->scale == 1.25F && initial[0].root
              && initial[0].root->position == std::array{2.F, 63.F, -2.5F} && initial[0].root->body_yaw == 89.F
              && initial[0].root->head_yaw == 91.F,
          "decode the 2225 stand spawn, root angles, and metadata beyond a nested tag");

    trace.feed(AddActor, spawn(701, -171, std::nullopt));
    auto events = trace.take();
    check(events.size() == 1 && events[0].metadata && !events[0].metadata->pose, "missing is not pose zero");
    trace.feed(SetActorData, update(701, 0));
    events = trace.take();
    check(events.size() == 1 && events[0].metadata && events[0].metadata->pose == 0 && events[0].wire_tick == 555,
          "explicit pose zero and the packet tick");

    auto truncated_spawn = spawn(702, -172, 8);
    truncated_spawn.pop_back(); // Required 2225 passenger tail.
    trace.feed(AddActor, truncated_spawn);
    events = trace.take();
    check(events.size() == 1 && events[0].kind == EventKind::Spawn && !events[0].metadata && !events[0].root,
          "a recognized stand with a bad tail does not have a usable baseline");

    auto truncated = update(701, 9);
    truncated.pop_back();
    trace.feed(SetActorData, truncated);
    events = trace.take();
    check(events.size() == 1 && !events[0].metadata, "truncated sync does not become a pose");
    auto       mismatch = update(701, 9);
    const auto selector = mismatch.find(std::string_view("\x4f\x02\x02", 3));
    check(selector != std::string::npos, "pose selector fixture");
    mismatch[selector + 2] = '\x03';
    trace.feed(SetActorData, mismatch);
    events = trace.take();
    check(events.size() == 1 && !events[0].metadata, "actor-data selector and type must agree");

    for (auto expected : {SkinTag::String, SkinTag::Absent, SkinTag::WrongType, SkinTag::Unreadable}) {
        trace.feed(MobArmorEquipment, armor(700, expected));
        events = trace.take();
        check(events.size() == 1 && events[0].head && events[0].head->item_id == 410 && events[0].head->count == 1
                  && events[0].head->tag == expected
                  && events[0].head->tag_bytes == (expected == SkinTag::String ? 64 : 0),
              "read only the top-level LeviSkull tag in the head slot");
    }

    trace.feed(MobArmorEquipment, armor(700, SkinTag::Absent, true));
    events = trace.take();
    check(events.size() == 1 && events[0].head && events[0].head->item_id == 0 && events[0].head->count == 0,
          "an explicit empty helmet slot is a distinct observation");
    trace.feed(MobArmorEquipment, armor(700, SkinTag::String, false, true));
    events = trace.take();
    check(events.size() == 1 && events[0].head && events[0].head->tag == SkinTag::Unreadable,
          "duplicate root tag is ambiguous");

    const auto packet = armor(700, SkinTag::String);
    // Once the recipient ID exists, every shorter prefix must be distinct from an actual helmet update.
    for (std::size_t n = 2; n < packet.size(); ++n) {
        trace.feed(MobArmorEquipment, std::string_view(packet).substr(0, n));
        events = trace.take();
        check(events.size() == 1 && !events[0].head, "truncated descriptor list is not a helmet update");
    }
}

void testOverlay() {
    constexpr std::uint64_t runtime  = 220;
    const auto              key      = "lsk1:p:" + std::string(64, 'a');
    auto                    raw      = armor(runtime, SkinTag::String, false, false, key, -967);
    auto                    expected = armor(runtime, SkinTag::Absent, true);
    Wire                    chest;
    chest.little(311, 2);
    chest.little(1, 2);
    chest.bytes.append(4, '\0');
    raw.replace(raw.size() - 32, 8, chest.bytes);
    expected.replace(expected.size() - 32, 8, chest.bytes);

    Trace plain;
    plain.feed(AddActor, spawn(runtime, -231, 12));
    plain.feed(MobArmorEquipment, raw);
    const auto unaudited = plain.take();
    check(unaudited.size() == 2 && unaudited[1].head && unaudited[1].head->tag_bytes == key.size()
              && !unaudited[1].equipment,
          "diagnostics only retain tag type and length");

    Trace renderer(TraceMode::CaptureWithOverlay);
    for (std::uint64_t other = 1000; other < 1200; ++other) {
        renderer.feed(MobArmorEquipment, armor(other, SkinTag::Absent, true));
    }
    check(renderer.stats().dropped == 0 && renderer.take().empty(),
          "unrelated armor traffic does not occupy the before-spawn queue");
    renderer.feed(MobArmorEquipment, raw);
    check(renderer.take().empty(), "do not mask a packet until the target is confirmed as a stand");
    renderer.feed(AddActor, spawn(runtime, -231, 12));
    const auto equipped = renderer.take();
    check(equipped.size() == 2 && equipped[1].before_spawn && equipped[1].equipment && equipped[1].equipment->key == key
              && equipped[1].equipment->original == raw && equipped[1].equipment->hidden_head == expected,
          "replay early helmet data, masking only the first descriptor and preserving other armor");
    Trace unequipped(TraceMode::CaptureWithOverlay);
    unequipped.feed(MobArmorEquipment, raw);
    unequipped.feed(MobArmorEquipment, expected);
    unequipped.feed(AddActor, spawn(runtime, -231, 0));
    const auto early = unequipped.take();
    check(early.size() == 3 && early[1].equipment && !early[2].equipment,
          "an early unequip is retained after a candidate custom head");
    const auto digest = std::string(64, 'b');
    for (const auto& texture_key : {"lsk1:c:" + digest, "lsk1:c:" + std::string(64, 'c')}) {
        const auto flat = armor(runtime, SkinTag::String, false, false, texture_key, -967);
        renderer.feed(MobArmorEquipment, flat);
        const auto classic_events = renderer.take();
        check(classic_events.size() == 1 && classic_events[0].equipment
                  && classic_events[0].equipment->key == texture_key && classic_events[0].equipment->original == flat
                  && classic_events[0].equipment->hidden_head == armor(runtime, SkinTag::Absent, true),
              "current full classics use the same recipient-only overlay");
    }
    for (const auto& invalid : {armor(runtime, SkinTag::String, false, true, key, -967),
                                armor(runtime, SkinTag::String, false, false, key),
                                armor(runtime, SkinTag::String, false, false, std::string(64, 'x'), -967),
                                armor(runtime, SkinTag::String, false, false, "lsk1:m:" + digest, -967),
                                armor(runtime, SkinTag::String, false, false, digest, -967),
                                armor(runtime, SkinTag::String, false, false, "classic-v1-wide-" + digest, -967),
                                armor(runtime, SkinTag::String, false, false, key, -967, "EnderSkull"),
                                raw.substr(0, raw.size() - 1),
                                expected}) {
        renderer.feed(MobArmorEquipment, invalid);
        const auto events = renderer.take();
        check(events.size() == 1 && !events[0].equipment,
              "leave ordinary, empty, malformed or ambiguous equipment alone");
    }

    Wire removal;
    removal.svar(-231);
    renderer.feed(RemoveActor, removal.bytes);
    const auto removed = renderer.take();
    check(removed.size() == 1 && removed[0].kind == EventKind::Remove && !renderer.sample(runtime),
          "the visible lifetime ends on the real stand's unique ID");
}

void testDelta() {
    using namespace leviskull;
    using Id                          = protocol::PacketId;
    constexpr ActorId firstActor      = ActorId{1} << 61;
    const auto        standExpression = framePoseExpression();
    const auto        frameExpression = frame::orientationExpression();
    for (const ActorId actor : std::array<ActorId, 6>{1, 127, 128, 16383, 16384, firstActor}) {
        const auto expect = [&](const protocol::Packet& packet,
                                std::string_view        name,
                                std::string_view        controller,
                                std::string_view        expression = "0") {
            Wire wire;
            wire.data(name);
            wire.data("default");
            wire.data(expression);
            wire.little(13, 4);
            wire.data(controller);
            wire.real(0);
            wire.uvar(1);
            wire.uvar(static_cast<std::uint64_t>(actor));
            check(packet.id == Id::AnimateEntity && packet.payload == wire.bytes, "track bytes and actor width");
        };
        const auto tracks = protocol::animatePersonaHead(actor);
        expect(tracks[0], "animation.horse.baby_transform", "__runtime_controller");
        expect(tracks[1], "animation.horse.v2.baby_transform", "esk_fit_a");
        expect(tracks[2], "animation.horse.v2.baby_transform", "esk_fit_b");
        constexpr auto axes = "animation.ender_dragon.neck_head_movement";
        expect(protocol::orientStandHead(actor), axes, "esk_stand_axes", standExpression);
        expect(protocol::orientFramedHead(actor), axes, "esk_frame_axes", frameExpression);
    }

    constexpr std::uint64_t        runtime  = 900;
    const auto                     carrier  = spawn(runtime, -900, 0, "minecraft:armor_stand", 1.0F);
    const auto                     key      = "lsk1:p:" + std::string(64, 'd');
    const auto                     original = armor(runtime, SkinTag::String, false, false, key, -967);
    const auto                     hidden   = armor(runtime, SkinTag::Absent, true);
    StandDisplay                   display;
    std::array<StandClientId, 128> viewers{};
    for (std::size_t i = 0; i < viewers.size(); ++i) {
        const auto viewer = viewers[i] = i + 1;
        display.join(viewer);
        check(display.observe(viewer, AddActor, carrier, {}).seen
                  && !display.observe(viewer, MobArmorEquipment, original, {}).replacement
                  && !display.observe(viewer, MobArmorEquipment, original, {}).replacement,
              "a repeated descriptor must not mask a pending preload");
    }
    ActorId     next  = firstActor;
    const auto  skin  = std::make_shared<const std::string>("stand fixture");
    std::size_t shown = 0;
    for (int tick = 0; tick < 54; ++tick) {
        display.refresh(
            viewers,
            [&](std::string_view) { return skin; },
            next,
            [&](StandClientId, const protocol::Packet& packet) { shown += packet.id == Id::MobArmorEquipment; });
    }
    check(shown == viewers.size(), "all recipients reached their own mask deadline");
    std::vector<protocol::Packet> sent;
    const StandDisplay::Send      send = [&](const protocol::Packet& packet) { sent.push_back(packet); };
    for (int repeat = 0; repeat < 128; ++repeat) {
        for (const auto viewer : viewers) {
            const auto overlay = display.observe(viewer, MobArmorEquipment, original, send);
            check(overlay.seen && overlay.replacement == hidden, "each vanilla repeat still needs its own mask");
        }
    }
    auto changed = original;
    auto updated = hidden;
    for (auto* slots : {&changed, &updated}) {
        (*slots)[slots->size() - 32] = 1; // Non-empty chest descriptor after the head.
        (*slots)[slots->size() - 30] = 1;
    }
    check(display.observe(1, MobArmorEquipment, changed, send).replacement == updated
              && display.observe(1, MobArmorEquipment, changed, send).replacement == updated
              && display.observe(2, MobArmorEquipment, original, send).replacement == hidden && sent.empty()
              && !display.needsClients(),
          "same key but different armor must update exactly one viewer without restarting tracks");
    check(!display.observe(1, MobArmorEquipment, changed.substr(0, changed.size() - 1), send).replacement
              && !sent.empty() && sent.back().id == Id::MobArmorEquipment && sent.back().payload == changed,
          "malformed updates restore the latest complete descriptor");
    check(!display.observe(1, MobArmorEquipment, changed, send).replacement
              && display.observe(2, MobArmorEquipment, original, send).replacement == hidden,
          "retiring one mask invalidates only that observer's overlay");
}

void testDisplay() {
    using namespace leviskull;
    using Id                      = protocol::PacketId;
    constexpr StandClientId first = 1, second = 2;
    constexpr std::uint64_t runtime = 220;
    constexpr std::int64_t  unique  = -231;
    constexpr StandClientId viewers[]{first, second};
    const auto              key      = "lsk1:p:" + std::string(64, 'b');
    const auto              original = armor(runtime, SkinTag::String, false, false, key, -967);
    const auto              hidden   = armor(runtime, SkinTag::Absent, true);
    const auto              carrier  = spawn(runtime, unique, 0, "minecraft:armor_stand", 1.0F);

    StandDisplay display;
    display.join(first);
    display.join(second);
    std::vector<std::pair<StandClientId, protocol::Packet>> sent;
    const auto send_to = [&](StandClientId who, const protocol::Packet& packet) {
        check(StandDisplay::sendingSynthetic(), "synthetic guard covers callback");
        sent.emplace_back(who, packet);
    };
    const StandDisplay::Send send_first  = [&](const protocol::Packet& packet) { send_to(first, packet); };
    const StandDisplay::Send send_second = [&](const protocol::Packet& packet) { send_to(second, packet); };
    check(!display.observe(first, MobArmorEquipment, original, send_first).replacement
              && !display.observe(first, AddActor, carrier, send_first).replacement
              && !display.observe(second, AddActor, carrier, send_second).replacement && sent.empty()
              && !display.needsClients() && display.tracksRuntime(first, runtime),
          "recognize early helmet only on its own confirmed stand observer, keep vanilla");
    int                          reads = 0;
    const StandDisplay::LoadSkin load  = [&](std::string_view id) {
        ++reads;
        check(id == key, "only a confirmed tagged head hits the authoritative loader");
        return std::make_shared<const std::string>("serialized stand fixture");
    };
    ActorId actor = ActorId{1} << 61;

    for (int tick = 0; tick < 19; ++tick) {
        display.refresh(viewers, load, actor, send_to);
    }
    check(sent.empty() && reads == 0 && display.needsClients(), "request players only at the warmup deadline");
    display.refresh(viewers, load, actor, send_to);
    check(sent.size() == 1 && sent[0].first == first && sent[0].second.id == Id::PlayerList && reads == 1,
          "send only the recipient's player list preload at the join deadline");
    for (int tick = 20; tick < 23; ++tick) {
        display.refresh(viewers, load, actor, send_to);
    }
    check(sent.size() == 1, "hold spawn during cold-cache preload");
    display.refresh(viewers, load, actor, send_to);
    check(sent.size() == 2 && sent[1].second.id == Id::AddPlayer, "then spawn hidden");

    for (int tick = 24; tick < 53; ++tick) {
        display.refresh(viewers, load, actor, send_to);
    }
    check(std::ranges::none_of(sent, [](const auto& entry) { return entry.second.id == Id::MobArmorEquipment; }),
          "the true head is not hidden before the rider and tracks are installed");
    display.refresh(viewers, load, actor, send_to);
    check(sent.back().first == first && sent.back().second.id == Id::MobArmorEquipment
              && sent.back().second.payload == hidden && reads == 1
              && std::ranges::any_of(sent, [](const auto& entry) { return entry.second.id == Id::SetActorLink; }),
          "same rider is attached and only its observer receives a masked helmet");
    check(display.observe(first, MobArmorEquipment, original, send_first).replacement == hidden
              && !display.observe(second, MobArmorEquipment, hidden, send_second).replacement,
          "subsequent armor packets only mask the shown recipient");
    check(!StandDisplay::sendingSynthetic(), "synthetic guard resets outside callback");

    sent.clear();
    const auto unrelated = protocol::previewYaw(runtime + 1, 90.0F);
    check(!display.observe(first, MoveActorDelta, unrelated.payload, send_first).seen && sent.empty(),
          "untracked movement has no rider and does not keep a pending audience alive");
    const auto turn      = protocol::previewYaw(runtime, 180.0F);
    const auto confirmed = display.observe(first, MoveActorDelta, turn.payload, send_first);
    check(confirmed.seen && !confirmed.replacement && sent.size() == 1 && sent[0].first == first
              && sent[0].second.id == Id::MoveActorDelta && sent[0].second.payload != turn.payload,
          "tracked movement synchronizes the recipient's rider without replacing the carrier packet");
    sent.clear();
    const auto malformed = display.observe(first, MoveActorDelta, std::string_view{"\x80", 1}, send_first);
    check(malformed.seen && !malformed.replacement && sent.empty(), "a truncated prefix remains fail-open");
    check(display.observe(123, MoveActorDelta, std::string_view{"\x80", 1}, send_first).seen
              && !display.observe(123, MoveActorDelta, turn.payload, send_first).seen
              && !display.tracksRuntime(123, runtime) && sent.empty(),
          "a token without a display trace distinguishes malformed input without creating state");
    check(!display.observe(first, SetActorData, update(runtime, 1), send_first).replacement && sent.size() == 4
              && sent[0].second.id == Id::SetActorLink && sent[1].second.id == Id::RemoveActor
              && sent[2].second.id == Id::PlayerList && sent[3].second.id == Id::MobArmorEquipment
              && sent[3].second.payload == original,
          "unsupported scale unlinks and restores vanilla head");
    check(!display.observe(first, ChangeDimension, std::string_view{"\0", 1}, send_first).replacement
              && !display.tracksRuntime(first, runtime) && display.tracksRuntime(second, runtime),
          "only the changing connection loses its stand view");
    display.forget(second);
    display.clear(send_to);
    check(!display.needsClients(), "quit and shutdown discard the session state");

    StandDisplay failing;
    failing.join(first);
    check(!failing.observe(first, AddActor, carrier, send_first).replacement, "new session gets a fresh carrier");
    check(!failing.observe(first, MobArmorEquipment, original, send_first).replacement, "no early replacement");
    sent.clear();
    const auto fail_mask = [&](StandClientId who, const protocol::Packet& packet) {
        send_to(who, packet);
        if (packet.id == Id::MobArmorEquipment && packet.payload == hidden) {
            throw std::runtime_error("injected transport failure");
        }
    };
    for (int tick = 0; tick < 60; ++tick) {
        failing.refresh(viewers, load, actor, fail_mask);
    }
    check(sent.back().second.id == Id::MobArmorEquipment && sent.back().second.payload == original && reads == 2
              && !StandDisplay::sendingSynthetic(),
          "transport error during mask attempts restores stock armor and backs off");

    StandDisplay missing;
    missing.join(first);
    const auto bare = armor(runtime, SkinTag::String, false, false, std::string(64, 'b'), -967);
    check(!missing.observe(first, AddActor, carrier, send_first).replacement
              && !missing.observe(first, MobArmorEquipment, bare, send_first).replacement && !missing.needsClients(),
          "old bare hashes never enter the display queue");
    check(!missing.observe(first, MobArmorEquipment, original, send_first).replacement && !missing.needsClients(),
          "a valid key cannot bypass the join warmup");
    int                          misses           = 0;
    const StandDisplay::LoadSkin no_complete_skin = [&](std::string_view) {
        ++misses;
        return std::shared_ptr<const std::string>{};
    };
    sent.clear();
    for (int tick = 0; tick < 70; ++tick) {
        missing.refresh(viewers, no_complete_skin, actor, send_to);
    }
    check(misses == 1 && sent.empty() && !missing.observe(first, MobArmorEquipment, original, send_first).replacement,
          "missing full snapshots never mask vanilla and do not read the DB each tick");
    for (int tick = 70; tick < 219; ++tick) {
        check(!missing.needsClients(), "a missing snapshot sleeps through duplicate equipment packets");
        missing.refresh({}, no_complete_skin, actor, send_to);
    }
    check(missing.needsClients(), "retry a missing skin exactly 200 ticks after the first lookup");
    missing.refresh(viewers, load, actor, send_to);
    check(sent.size() == 1 && sent.front().second.id == Id::PlayerList, "retry can recover a newly available skin");
}

void testActiveStand() {
    using namespace leviskull;
    using Id = protocol::PacketId;
    StandDisplay            display;
    constexpr StandClientId viewer = 1;
    constexpr StandClientId viewers[]{viewer};
    constexpr ActorId       firstActor = ActorId{1} << 61;
    ActorId                 actor      = firstActor;
    const auto              key        = "lsk1:p:" + std::string(64, 'b');
    const auto helmet = [&](std::uint64_t runtime) { return armor(runtime, SkinTag::String, false, false, key, -967); };
    std::vector<protocol::Packet> sent;
    const auto                    send    = [&](const protocol::Packet& packet) { sent.push_back(packet); };
    const auto                    receive = [&](int type, std::string_view payload) {
        return display.observe(viewer, type, payload, send);
    };
    const auto skin  = std::make_shared<const std::string>("stand fixture");
    int        loads = 0;
    const auto step  = [&](bool due, bool online = true) {
        check(display.needsClients() == due && display.needsClient(viewer) == due && !display.needsClient(2),
              "only a due stand should ask the adapter to collect players");
        display.refresh(
            due && online ? std::span<const StandClientId>(viewers) : std::span<const StandClientId>{},
            [&](std::string_view) {
                ++loads;
                return skin;
            },
            actor,
            [&](StandClientId id, const protocol::Packet& packet) {
                check(id == viewer, "stand work stays recipient-local");
                send(packet);
            });
    };
    display.join(viewer);
    display.join(2);
    for (const auto runtime : {220, 221}) {
        check(receive(AddActor, spawn(runtime, -runtime, 0, "minecraft:armor_stand", 1.0F)).seen
                  && receive(MobArmorEquipment, helmet(runtime)).seen,
              "prepare two tracked stands");
    }
    for (int tick = 1; tick <= 55; ++tick) {
        const bool due = tick == 20 || tick == 21 || tick == 24 || tick == 25 || tick == 40 || tick == 41 || tick == 50
                         || tick == 51 || tick == 54 || tick == 55;
        step(due);
        check(loads == (tick < 20 ? 0 : tick == 20 ? 1 : 2), "only one new rider per viewer per tick");
    }
    check(std::ranges::count(sent, Id::MobArmorEquipment, &protocol::Packet::id) == 2, "both stand heads were shown");
    sent.clear();
    for (int tick = 0; tick < 500; ++tick) {
        step(false);
    }
    check(sent.empty() && loads == 2 && receive(MobArmorEquipment, helmet(220)).replacement,
          "shown heads stay masked without periodic skin loads, animation restarts or player scans");

    const auto metadata = [&](int pose, int hurt) {
        Wire w;
        w.uvar(220);
        w.uvar(2);
        w.meta(79, 2);
        w.svar(pose);
        w.meta(11, 2);
        w.svar(hurt);
        w.uvar(0);
        w.uvar(0);
        w.uvar(1);
        check(receive(SetActorData, w.bytes).seen, "receive stand metadata");
    };
    const auto expectMark = [&](int pose, int hurt) {
        check(sent.size() == 1 && sent.front().id == Id::SetActorData
                  && sent.front().payload == protocol::previewMark(firstActor, frameMark(pose, hurt, 0)).payload,
              "immediate pose/hurt update or interrupted countdown reset");
        sent.clear();
    };
    metadata(2, 8);
    expectMark(2, 8);
    step(false);
    step(false);
    metadata(3, 6);
    expectMark(3, 6);
    step(false);
    step(false);
    step(true, false);
    check(sent.empty(), "a missing recipient never receives a stale packet");
    step(true);
    expectMark(3, 0);
    step(false);
    metadata(3, 5);
    expectMark(3, 5);
    metadata(3, 0);
    expectMark(3, 0);
    metadata(3, 7);
    expectMark(3, 7);
    check(receive(AddActor, spawn(220, -220, 3, "minecraft:armor_stand", 1.0F, 8)).seen,
          "an actor snapshot is not a new hurt event");
    expectMark(3, 0);
    for (int tick = 0; tick < 4; ++tick) {
        step(false);
    }
    check(receive(SetActorData, update(220, 1)).seen && !sent.empty() && sent.back().id == Id::MobArmorEquipment,
          "unsupported scale restores the real head immediately");
    sent.clear();
    step(false);
    check(receive(AddActor, spawn(220, -220, 3, "minecraft:armor_stand", 1.0F)).seen,
          "a supported carrier update can reactivate the dormant head");
    step(true);
    check(loads == 3 && sent.size() == 1 && sent.front().id == Id::PlayerList, "resume only the changed stand");
    const auto pitch = [&](unsigned angle) {
        Wire wire;
        wire.uvar(221);
        wire.bytes.append(3, '\0'); // No position updates.
        wire.byte(1);
        wire.byte(angle);
        wire.bytes.append(7, '\0'); // No yaw, movement flags or interpolation.
        check(receive(MoveActorDelta, wire.bytes).seen, "recognize a tracked pitch update");
    };
    pitch(64);
    check(sent.back().id == Id::MobArmorEquipment && sent.back().payload == helmet(221),
          "unsupported pitch retires a sleeping visual and restores vanilla");
    step(false);
    pitch(0);
    step(true);
    check(loads == 4 && sent.back().id == Id::PlayerList, "a movement packet can wake a dormant stand");
    check(receive(ChangeDimension, std::string_view{"\0", 1}).seen, "remove pending and shown stands on reset");
    for (int tick = 0; tick < 40; ++tick) {
        step(false);
    }
}

void testStandSchedule() {
    using namespace leviskull;
    constexpr std::uint64_t runtime = 220;
    const auto              carrier = spawn(runtime, -231, 0, "minecraft:armor_stand", 1.0F);
    const auto   helmet = armor(runtime, SkinTag::String, false, false, "lsk1:p:" + std::string(64, 'b'), -967);
    StandDisplay display;
    ActorId      actor   = 1;
    const auto   advance = [&](int ticks) {
        for (int i = 0; i < ticks; ++i) {
            display.refresh({}, {}, actor, {});
        }
    };
    const auto receive = [&](StandClientId id, int type, std::string_view body) {
        const auto result = display.observe(id, type, body, {});
        check(result.seen && !result.replacement, "unshown stands do not mask incoming equipment");
    };
    display.join(1);
    display.join(2);
    advance(500);
    receive(1, MobArmorEquipment, helmet);
    advance(1);
    receive(2, MobArmorEquipment, helmet);
    advance(10);
    receive(1, AddActor, carrier);
    check(!display.needsClients(), "early equipment expires at age 11 after a long idle period");
    receive(2, AddActor, carrier);
    check(display.needsClients(), "a different observer's age-10 equipment still matches");
    receive(1, MobArmorEquipment, helmet);
    receive(2, ChangeDimension, std::string_view{"\0", 1});
    check(display.needsClients() && !display.tracksRuntime(2, runtime), "other viewers survive a dimension reset");
    display.forget(1);
    check(!display.needsClients(), "forgetting the last active viewer stops the online player scan");

    receive(3, AddActor, carrier);
    receive(3, MobArmorEquipment, helmet);
    check(!display.needsClients(), "a pre-join alone does not require online players");
    advance(200);
    check(display.tracksRuntime(3, runtime), "retain the pre-join through age 200");
    receive(3, MoveActorDelta, protocol::previewYaw(runtime, 90.0F).payload);
    advance(1);
    check(display.tracksRuntime(3, runtime), "a tracked move postpones a pending expiration");
    receive(4, AddActor, carrier);
    receive(4, MobArmorEquipment, helmet);
    display.join(4);
    display.join(4);
    advance(201);
    check(!display.tracksRuntime(3, runtime) && display.tracksRuntime(4, runtime) && display.needsClients(),
          "a stale pre-join expires without expiring a joined session");
    receive(4, MobArmorEquipment, armor(runtime, SkinTag::Absent, true));
    check(!display.needsClients(), "duplicate joins do not leave a phantom helmet after unequip");
    receive(4, MobArmorEquipment, helmet);
    display.clear({});
    check(!display.needsClients() && !display.tracksRuntime(4, runtime), "clear resets tracked work");
}

void testTrace() {
    Trace trace;
    trace.feed(AddActor, spawn(41, 18, 6, "minecraft:zombie"));
    trace.feed(AddActor, spawn(std::uint64_t{1} << 61, 9, 2)); // Reserved synthetic ID range.
    trace.feed(MobArmorEquipment, armor(42, SkinTag::String));
    trace.feed(SetActorData, update(42, 12));
    check(trace.take().empty(), "no output for a non-stand or a runtime not yet identified");
    trace.nextTick();
    trace.feed(AddActor, spawn(42, 19, 2));
    const auto overlay = trace.take();
    check(overlay.size() == 3 && overlay[0].kind == EventKind::Spawn && overlay[0].metadata
              && overlay[0].metadata->pose == 2 && overlay[1].kind == EventKind::Head && overlay[1].before_spawn
              && overlay[2].metadata && overlay[2].metadata->pose == 12 && overlay[2].before_spawn
              && overlay[1].sequence < overlay[2].sequence && overlay[2].sequence < overlay[0].sequence
              && overlay[2].tick < overlay[0].tick,
          "correlate pre-spawn equipment and pose without changing their observed order");
    const auto initial = trace.sample(42);
    check(initial && initial->root && initial->metadata.pose == 2,
          "explicit spawn pose is newer than the diagnostic pre-spawn trace");
    trace.feed(SetActorData, update(42, 12));
    check(trace.sample(42)->metadata.pose == 12 && trace.take().size() == 1, "snapshot tracks live pose");

    Wire motion;
    motion.uvar(42);
    motion.byte(0);
    trace.feed(MoveActorAbsolute, motion.bytes);
    trace.feed(MoveActorDelta, motion.bytes);
    const auto broken_motion = trace.take();
    check(trace.stats().absolute_moves == 0 && trace.stats().delta_moves == 0 && trace.stats().bad_moves == 2
              && broken_motion.size() == 2 && !broken_motion[0].motion && !broken_motion[1].motion,
          "a runtime prefix alone is no longer counted as a valid motion update");

    // A new unique ID reusing a runtime must not inherit the previous stand's state.
    trace.feed(AddActor, spawn(42, 20, std::nullopt));
    auto events = trace.take();
    check(events.size() == 2 && events[0].kind == EventKind::Remove && events[0].unique == 19
              && events[1].kind == EventKind::Spawn && events[1].unique == 20 && events[1].metadata
              && !events[1].metadata->pose && trace.stats().visible == 1,
          "handle visible runtime reuse");
    check(trace.sample(42) && !trace.sample(42)->metadata.pose, "reused runtime has no old pose");
    Wire removed;
    removed.svar(20);
    trace.feed(RemoveActor, removed.bytes);
    check(trace.take().size() == 1 && trace.stats().visible == 0 && !trace.sample(42),
          "RemoveActor uses the signed unique ID and clears the calibration target");

    trace.feed(MobArmorEquipment, armor(43, SkinTag::String));
    for (int i = 0; i < 12; ++i) {
        trace.nextTick();
    }
    trace.feed(AddActor, spawn(43, 21, std::nullopt));
    check(trace.take().size() == 1, "expire early observations before unrelated runtime reuse");

    trace.feed(MobArmorEquipment, armor(45, SkinTag::String));
    trace.feed(AddActor, spawn(45, 23, std::nullopt, "minecraft:zombie"));
    trace.feed(AddActor, spawn(45, 24, std::nullopt));
    events = trace.take();
    check(events.size() == 1 && events[0].kind == EventKind::Spawn,
          "a non-stand spawn consumes that runtime's pending data");

    trace.feed(MobArmorEquipment, armor(44, SkinTag::String));
    trace.feed(ChangeDimension, std::string_view("\0", 1)); // Scope notification only.
    trace.feed(AddActor, spawn(44, 22, std::nullopt));
    events = trace.take();
    check(events.size() == 2 && events[0].kind == EventKind::Reset && events[1].metadata && !events[1].metadata->pose
              && trace.stats().visible == 1,
          "a dimension barrier discards previous scope and pending packets");

    for (int i = 0; i < 300; ++i) {
        trace.feed(MobArmorEquipment, armor(44, SkinTag::String));
    }
    check(trace.take().size() < 300 && trace.stats().dropped > 0, "bounded diagnostic log queue");

    Trace render(TraceMode::Render);
    Trace capture;
    for (auto* observer : {&render, &capture}) {
        observer->feed(AddActor, spawn(44, 22, 2));
        observer->discardEvents();
    }
    constexpr std::size_t moves = 128;
    const auto            turn  = leviskull::protocol::previewYaw(44, -90.0F);
    for (std::size_t i = 0; i < moves; ++i) {
        const auto live = render.move(true, turn.payload);
        check(live.seen && live.runtime == 44 && live.sample && live.sample->root && live.sample->root->yaw == 270.F
                  && live.rotationChanged == (i == 0),
              "only the first of identical turns needs rider work");
        capture.feed(MoveActorDelta, turn.payload);
    }
    check(capture.events().size() == moves && capture.stats().delta_moves == moves && render.events().empty()
              && render.stats().delta_moves == 0 && capture.find(44)->root->yaw == render.find(44)->root->yaw,
          "the same 128 live moves update the stand with zero diagnostic events or counter writes");
    const auto pose = update(44, 4);
    for (std::size_t i = 0; i < moves; ++i) {
        render.feed(SetActorData, pose);
        capture.feed(SetActorData, pose);
    }
    check(render.events().size() == 1 && render.find(44)->metadata.pose == 4 && capture.stats().data == moves,
          "only the rendering trace suppresses unchanged pose and scale events");
    Wire hit;
    hit.uvar(44);
    leviskull::tests::stand::sections(hit, 4, 1.25F, 7);
    hit.uvar(12);
    render.feed(SetActorData, hit.bytes);
    const auto firstHit = render.find(44)->hurt_sequence;
    render.feed(SetActorData, hit.bytes);
    check(render.events().size() == 3 && render.find(44)->hurt_sequence > firstHit, "equal hits restart the timer");
}

void testMotionReference() {
    using namespace leviskull::standprobe::motion;
    const auto close = [](double a, double b) { return std::abs(a - b) < 1e-9; };
    const auto mid   = [&](const Vec3& a, const Vec3& b, const Vec3& actual) {
        for (std::size_t i = 0; i < 3; ++i) {
            if (!close(actual[i], a[i] + std::remainder(b[i] - a[i], 360.0) / 2)) {
                return false;
            }
        }
        return true;
    };

    Trace capture;
    capture.feed(AddActor, spawn(81, -19, 0));
    for (std::int32_t from = 0; from < static_cast<std::int32_t>(kPoseCount); ++from) {
        const auto* a = preset(from);
        check(a && presetIndex(a->animation) == from, "round-trip every vanilla pose ID and clip");
        capture.feed(SetActorData, update(81, from));
        for (std::int32_t to = 0; to < static_cast<std::int32_t>(kPoseCount); ++to) {
            const auto* b = preset(to);
            PoseBlend   track;
            check(!track.sample(0) && b && track.update(from, 0) && track.sample(0) == a->angles,
                  "initial snapshot settles without guessing a previous pose");
            check(track.update(to, 1) && track.sample(1) == a->angles && track.sample(1.125) == b->angles,
                  "both endpoints for every native transition");
            const auto halfway = track.sample(1.05);
            check(halfway && mid(a->angles.body, b->angles.body, halfway->body)
                      && mid(a->angles.head, b->angles.head, halfway->head),
                  "blend each local Euler channel, not a single world yaw");
        }
    }
    check(capture.stats().pose_mask == 0x1fff, "capture coverage includes all 13 pose IDs");
    check(!preset(-1) && !preset(13) && !presetIndex("animation.test.script"), "don't guess unknown poses");

    PoseBlend track;
    check(track.update(12, 0) && track.update(9, 0.2), "start a timed transition");
    const auto interrupted = track.sample(0.25);
    check(interrupted && track.update(12, 0.25) && track.sample(0.25) == interrupted && track.update(12, 0.29)
              && track.sample(0.36) == preset(12)->angles,
          "rapid retargeting is continuous and repeated packets don't restart it");
    check(!track.update(9, 0.1) && track.sample(0.36) == preset(12)->angles, "don't rewind on stale input");
    check(!track.update(90, 0.4) && !track.sample(0.4) && !track.update(0, 0.35) && !track.target(),
          "an unsupported pose invalidates the frame without accepting a stale baseline");

    constexpr RootFrame ordinary{{10, 64, -5}, kIdentity, 1};
    const auto          hero   = headFrame(ordinary, preset(12)->angles, 0);
    const auto          zombie = headFrame(ordinary, preset(9)->angles, 0);
    constexpr double    rad    = std::numbers::pi / 180;
    check(hero && hero->pivot == Vec3{10, 65.5, -5}
              && close(hero->orientation[0][2], std::sin(75 * rad) * std::cos(4 * rad))
              && close(hero->orientation[1][2], std::sin(4 * rad)),
          "hero inherits body yaw in addition to the head rotation");
    check(zombie && close(zombie->orientation[1][0], -std::sin(5 * rad)),
          "zombie roll is preserved instead of being discarded by a yaw/pitch-only pose");
    constexpr Basis tilted{{{1, 0, 0}, {0, 0, -1}, {0, 1, 0}}};
    const auto      tilted_pivot = headFrame({{1, 2, 3}, tilted, 2}, preset(0)->angles, 0);
    check(tilted_pivot && tilted_pivot->pivot == Vec3{1, 2, 6} && tilted_pivot->orientation == tilted
              && tilted_pivot->scale == 2,
          "root rotation and scale apply to the neck anchor, not just the head basis");
    check(!headFrame({{0, 0, 0}, kIdentity, 0}, preset(0)->angles, 0), "non-visible scale is not a head frame");
    const auto wiggle     = wiggleYaw(1, 0.25);
    const auto during_hit = wiggle ? headFrame(ordinary, preset(0)->angles, *wiggle) : std::nullopt;
    check(wiggle && close(*wiggle, 3) && wiggleYaw(1, 1) == 0 && !wiggleYaw(1, 1.1) && during_hit
              && during_hit->pivot == Vec3{10, 65.5, -5} && close(during_hit->orientation[0][2], std::sin(3 * rad)),
          "hit phase moves the baseplate yaw and all descendants but has no invented timer");
}

void testCalibration() {
    using namespace leviskull::standprobe::motion;
    const StandSample stand{-7, Root{{4.5F, 64.0F, -3.5F}, 0, 175, 175, 175}, Metadata{0, 1}};
    const auto        calibrated = fitPose(stand, preset(0)->angles, {});
    check(calibrated && calibrated->actor.origin.y == 65.53125F && calibrated->actor.yaw == 175,
          "fixed-side calibration lifts the default neck by 1/32 block, without yaw bias");
    const auto neutral = fitPose(stand, preset(0)->angles, {0.0625F, 10});
    check(neutral && neutral->actor.origin.x == 4.5F && neutral->actor.origin.y == 65.5625F
              && neutral->actor.origin.z == -3.5F && neutral->actor.yaw == -175 && neutral->channels == Vec3{},
          "lift is in blocks and actor heading wraps without rotating the head twice");
    auto missing_scale = stand;
    missing_scale.metadata.scale.reset();
    check(!fitPose(missing_scale, preset(0)->angles, {}), "preview needs an observed unit scale");
    missing_scale.metadata.scale = 0.5F;
    check(!fitPose(missing_scale, preset(0)->angles, {}), "do not preview a differently scaled stand");
    const RootFrame root{{0, 0, 0}, kIdentity, 1};
    const auto      round_trip = [&](const JointAngles& angles) {
        const auto frame = headFrame(root, angles, 0);
        check(frame.has_value(), "reference frame");
        const auto recomposed = headFrame(root, {{}, headEuler(frame->orientation)}, 0);
        check(recomposed.has_value(), "recomposed channels");
        for (std::size_t i = 0; i < 3; ++i) {
            for (std::size_t j = 0; j < 3; ++j) {
                check(std::abs(frame->orientation[i][j] - recomposed->orientation[i][j]) < 1e-9,
                      "diagnostic clip gets all three rotation axes");
            }
        }
    };
    for (std::int32_t i = 0; i < static_cast<std::int32_t>(kPoseCount); ++i) {
        const auto pose = fitPose(stand, preset(i)->angles, {});
        check(pose && std::isfinite(pose->channels[2]), "every native pose has finite fit channels");
        round_trip(preset(i)->angles);
    }
    round_trip({{}, {30, 90, -10}});
    round_trip({{}, {-20, -90, 45}});

    namespace wire = leviskull::protocol;
    Trace                   trace;
    constexpr std::uint64_t runtime = 3;
    trace.feed(AddActor, spawn(runtime, 4, 0));
    check(trace.take().size() == 1, "consume the preview movement fixture baseline");

    const auto linked   = wire::previewLink(-44, runtime, true);
    const auto unlinked = wire::previewLink(-44, runtime, false);
    check(linked.id == wire::PacketId::SetActorLink && linked.payload == std::string_view{"\x57\x06\x02\0\0\0\0\0\0", 9}
              && unlinked.id == linked.id && unlinked.payload == std::string_view{"\x57\x06\0\0\0\0\0\0\0", 9},
          "attach and detach use signed unique IDs and the preview rider only");

    const auto seat = wire::previewPlayerSeat(runtime, {0, kStandSeatHeight + kNeutralFitLift, 0});
    Wire       expected_seat;
    expected_seat.bytes = std::string{"\x03\x05\x38\x08\x08", 5};
    expected_seat.real(0.0F);
    expected_seat.real(3.15125F);
    expected_seat.real(0.0F);
    expected_seat.bytes.append("\x39\0\0\x01\x3a\x03\x03\0\0\0\0\x3b\0\0\0\x3c\x03\x03\0\0\0\0\0\0\0", 25);
    check(seat.id == wire::PacketId::SetActorData && seat.payload == expected_seat.bytes,
          "preview seat converts the player eye height and locks rotation without actor properties");

    const auto mark = frameMark(12, 9, -15.0F);
    check(mark == kFrameMark + (1650 * 512) + 157 && frameMark(0, 0, -180.0F) == kFrameMark + 1
              && frameMark(12, 20, 180.0F) < (1 << 24),
          "marker packs the pose, impact countdown, and heading without losing integer precision");
    Wire expected_mark;
    expected_mark.bytes = std::string{"\x03\x01\x2b\x02\x02", 5};
    expected_mark.svar(mark);
    expected_mark.bytes.append(3, '\0');
    const auto signal = wire::previewMark(runtime, mark);
    check(signal.id == wire::PacketId::SetActorData && signal.payload == expected_mark.bytes,
          "only the preview rider receives an integer MarkVariant update");

    const auto heading = wire::previewYaw(runtime, -90.0F);
    check(heading.id == wire::PacketId::MoveActorDelta
              && heading.payload == std::string_view{"\x03\0\0\0\0\x01\xc0\x01\xc0\0\0\0\0\0", 14},
          "linked turns carry yaw only and cannot move the visual anchor");

    const auto animation = framePoseExpression();
    const auto has       = [](std::string_view expr, std::string_view fragment) {
        return expr.find(fragment) != std::string_view::npos;
    };
    check(has(animation, "q.mark_variant-4194304") && has(animation, "q.delta_time*10")
              && has(animation, "t.pose==13?8.00000:") && has(animation, "t.pose==13?67.00000:")
              && has(animation, "math.lerprotate(v.esk_from3,v.esk_to3,v.esk_phase)")
              && has(animation, "math.max(t.hurt-q.frame_alpha,0)") && animation.ends_with("return 0;"),
          "install one animation with native pose targets, frame blending, and optional impact");

    trace.feed(static_cast<int>(heading.id), heading.payload);
    const auto turned = trace.sample(runtime);
    check(turned && turned->motion && turned->motion->delta && turned->motion_sequence && turned->root
              && turned->root->position == std::array{2.F, 63.F, -2.5F} && turned->root->yaw == 270,
          "linked yaw update preserves the rider's anchor and records motion");
    const auto seq = trace.sample(runtime)->motion_sequence;
    Wire       metadata;
    metadata.uvar(runtime);
    metadata.uvar(1);
    metadata.meta(11, 2);
    metadata.svar(5);
    metadata.uvar(0);
    metadata.uvar(0);
    metadata.uvar(0);
    trace.feed(SetActorData, metadata.bytes);
    check(trace.sample(runtime)->metadata.hurt == 5 && trace.sample(runtime)->motion_sequence == seq
              && trace.sample(runtime)->hurt_sequence > seq,
          "hurt metadata does not replay movement");
}

void testGolden(const std::filesystem::path& directory) {
    // Independently serialized by gophertunnel v1.63.0 (protocol 2225) from synthetic data.
    Trace      trace;
    const auto read = [&](int packet, const char* name) {
        std::ifstream input(directory / name, std::ios::binary);
        check(input.good(), "open the 2225 packet fixture");
        const std::string bytes{std::istreambuf_iterator<char>{input}, {}};
        trace.feed(packet, bytes);
    };
    read(MobArmorEquipment, "stand-2225-equipment.bin");
    read(AddActor, "stand-2225-add.bin");
    read(SetActorData, "stand-2225-pose.bin");
    read(MobArmorEquipment, "stand-2225-empty.bin");
    read(MoveActorAbsolute, "stand-2225-absolute.bin");
    read(MoveActorDelta, "stand-2225-delta.bin");
    read(ActorEvent, "stand-2225-hurt.bin");
    read(AnimateEntity, "stand-2225-animation.bin");
    const auto events = trace.take();
    check(events.size() == 8 && events[0].metadata && events[0].root && events[0].metadata->pose == 12
              && events[0].unique == -885 && events[0].runtime == 19821 && events[0].root->body_yaw == 75
              && events[1].before_spawn && events[1].head && events[1].head->tag == SkinTag::Absent
              && events[1].head->tag_bytes == 0 && events[2].metadata && events[2].metadata->pose == 9
              && events[2].wire_tick == 77 && events[3].head && events[3].head->item_id == 0
              && events[3].head->count == 0,
          "cross-check 2225 equipment and pose data without recognizing the fixture's old tag");
    const auto& absolute = events[4];
    const auto& delta    = events[5];
    check(absolute.kind == EventKind::Move && absolute.root && absolute.motion && !absolute.motion->delta
              && absolute.motion->on_ground && absolute.motion->teleport && absolute.motion->force_move
              && absolute.motion->force_completion && !absolute.motion->interpolation_ticks
              && absolute.root->position == std::array{-2.F, 63.5F, 4.F} && absolute.root->yaw == 90.F
              && absolute.root->head_yaw == 135.F,
          "decode absolute root coordinates, packed angles, teleport and completion flags");
    check(delta.kind == EventKind::Move && delta.root && delta.motion && delta.motion->delta
              && delta.motion->position[0] == 0.F && !delta.motion->position[2] && delta.motion->force_local
              && !delta.motion->force_move && delta.motion->interpolation_ticks == 7
              && delta.root->position == std::array{0.F, 64.75F, 4.F} && delta.root->yaw == 270.F
              && delta.root->head_yaw == 135.F && delta.root->body_yaw == 75.F,
          "apply present absolute target axes including explicit zero and preserve omitted fields");
    check(events[6].kind == EventKind::Cue && events[6].cue && events[6].cue->type == 2 && events[6].cue->data == -8
              && events[7].kind == EventKind::Animation && events[7].animation
              && events[7].animation->kind == AnimationKind::Other && events[7].runtime == 19821,
          "distinguish a hurt cue and an explicit external animation targeting a real stand");
    const auto stats = trace.stats();
    check(stats.absolute_moves == 1 && stats.delta_moves == 1 && stats.hurt_cues == 1 && stats.unknown_animations == 1
              && stats.bad_moves == 0,
          "count validated motion channels without claiming rendered playback");
}

} // namespace

int main(int argc, char** argv) {
    try {
        const std::string_view mode = argc >= 2 ? argv[1] : "";
        if (mode == "golden" && argc == 3) {
            testGolden(argv[2]);
            return 0;
        }
        if (mode == "wire") {
            testWire();
        } else if (mode == "lifecycle") {
            testTrace();
        } else if (mode == "overlay") {
            testOverlay();
        } else if (mode == "display") {
            testDisplay();
        } else if (mode == "schedule") {
            testStandSchedule();
        } else if (mode == "active") {
            testActiveStand();
        } else if (mode == "delta") {
            testDelta();
        } else if (mode == "motion") {
            testMotionReference();
        } else if (mode == "fit") {
            testCalibration();
        } else {
            throw std::invalid_argument(
                "Select wire, lifecycle, overlay, display, schedule, active, delta, motion, fit, or "
                "golden <fixture directory>.");
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
