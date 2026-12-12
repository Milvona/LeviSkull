#include "StandProbe.h"

#include "StandMotion.h"
#include "appearance/SkinKey.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <concepts>
#include <limits>
#include <type_traits>
#include <utility>

namespace leviskull::standprobe {
namespace {

constexpr std::string_view kArmorStand     = "minecraft:armor_stand";
constexpr std::size_t      kMaxPacket      = 128 * 1024;
constexpr std::size_t      kMaxItemData    = 64 * 1024;
constexpr std::size_t      kMaxOverlay     = 4096;
constexpr std::int16_t     kPlayerHeadItem = -967; // 1.26.60.6 vanilla item descriptor.
constexpr std::size_t      kMaxVisible = 128, kMaxEarly = 128, kMaxRecords = 256;
constexpr std::uint64_t    kEarlyTicks  = 10;
constexpr std::uint64_t    kSyntheticId = std::uint64_t{1} << 61;
constexpr std::uint32_t    kPoseIndex = 79, kScaleIndex = 38, kHurtIndex = 11;
constexpr std::int32_t     kStandHitSound = 1061;

class Reader {
public:
    explicit Reader(std::string_view bytes) : mBytes(bytes) {}

    [[nodiscard]] bool        ok() const { return mValid; }
    [[nodiscard]] std::size_t left() const { return mBytes.size(); }
    void                      require(bool good) { mValid = mValid && good; }

    std::string_view take(std::size_t bytes) {
        require(bytes <= left());
        if (!mValid) {
            return {};
        }
        const auto value = mBytes.substr(0, bytes);
        mBytes.remove_prefix(bytes);
        return value;
    }

    std::uint8_t byte() {
        const auto value = take(1);
        return value.empty() ? 0 : static_cast<std::uint8_t>(value.front());
    }

    bool flag() {
        const auto value = byte();
        require(value <= 1);
        return value != 0;
    }

    template <std::unsigned_integral T> T little() {
        T result = 0;
        for (unsigned i = 0; i < sizeof(T); ++i) {
            result |= static_cast<T>(static_cast<std::uint64_t>(byte()) << (8 * i));
        }
        return result;
    }

    template <std::unsigned_integral T = std::uint32_t> T var() {
        T result = 0;
        for (unsigned i = 0; i < std::numeric_limits<T>::digits && ok(); i += 7) {
            const auto b     = byte();
            const auto value = static_cast<T>(b & 0x7f);
            require(value <= (std::numeric_limits<T>::max() >> i));
            result |= static_cast<T>(value << i);
            if (!(b & 0x80)) {
                return result;
            }
        }
        require(false);
        return 0;
    }

    template <std::signed_integral T = std::int32_t> T signedVar() {
        using U          = std::make_unsigned_t<T>;
        const auto value = var<U>();
        return std::bit_cast<T>(static_cast<U>((value >> 1) ^ (U{0} - (value & U{1}))));
    }

    float real() { return std::bit_cast<float>(little<std::uint32_t>()); }

    std::string_view blob(std::size_t limit) {
        const auto size = var();
        require(size <= limit);
        return take(size);
    }

    template <typename Read> void array(std::size_t limit, Read read) {
        const auto count = var();
        require(count <= limit);
        for (std::uint32_t i = 0; i < count && ok(); ++i) {
            read();
        }
    }

private:
    std::string_view mBytes;
    bool             mValid = true;
};

// The ItemStack user-data NBT is fixed Little Endian. A DataItem compound is Network Little Endian.
class Nbt {
public:
    Nbt(Reader& in, bool network, HeadSlot* head = nullptr, std::string_view* key = nullptr)
        : mIn(in), mNetwork(network), mHead(head), mKey(key) {}

    void compound() {
        const auto type = mIn.byte();
        if (mNetwork && type == 0) {
            return; // Absent network CompoundTag.
        }
        mIn.require(type == 10);
        (void)text();
        value(10, 0);
    }

private:
    std::string_view text() {
        const auto size = mNetwork ? mIn.var() : mIn.little<std::uint16_t>();
        return mIn.take(size);
    }

    std::size_t length() {
        const auto count = mNetwork ? mIn.signedVar() : std::bit_cast<std::int32_t>(mIn.little<std::uint32_t>());
        mIn.require(count >= 0 && count <= static_cast<std::int32_t>(kMaxItemData));
        return mIn.ok() ? static_cast<std::size_t>(count) : 0;
    }

    void value(std::uint8_t type, unsigned depth) {
        mIn.require(depth <= 16 && mBudget > 0);
        if (!mIn.ok()) {
            return;
        }
        --mBudget;
        switch (type) {
        case 1:
            mIn.take(1);
            break;
        case 2:
            mIn.take(2);
            break;
        case 3:
            if (mNetwork) {
                mIn.var();
            } else {
                mIn.take(4);
            }
            break;
        case 4:
            if (mNetwork) {
                mIn.var<std::uint64_t>();
            } else {
                mIn.take(8);
            }
            break;
        case 5:
            mIn.take(4);
            break;
        case 6:
            mIn.take(8);
            break;
        case 7:
            mIn.take(length());
            break;
        case 8:
            (void)text();
            break;
        case 9: {
            const auto element = mIn.byte();
            const auto count   = length();
            mIn.require(element <= 12 && (element != 0 || count == 0) && count <= mBudget);
            for (std::size_t i = 0; i < count && mIn.ok(); ++i) {
                value(element, depth + 1);
            }
            break;
        }
        case 10:
            while (mIn.ok()) {
                const auto member = mIn.byte();
                if (member == 0) {
                    break;
                }
                const auto name = text();
                if (depth == 0 && mHead && name == kSkinTag) {
                    mIn.require(mHead->tag == SkinTag::Absent); // No ambiguous duplicate tag.
                    mHead->tag = member == 8 ? SkinTag::String : SkinTag::WrongType;
                    if (member == 8) {
                        const auto value = text();
                        mHead->tag_bytes = value.size();
                        if (mKey) {
                            *mKey = value;
                        }
                        continue;
                    }
                }
                value(member, depth + 1);
            }
            break;
        case 11:
        case 12: {
            const auto count = length();
            if (!mNetwork) {
                mIn.take(count * (type == 11 ? 4 : 8));
                break;
            }
            mIn.require(count <= mBudget);
            for (std::size_t i = 0; i < count && mIn.ok(); ++i) {
                if (type == 11) {
                    mIn.var();
                } else {
                    mIn.var<std::uint64_t>();
                }
            }
            if (mIn.ok()) {
                mBudget -= count;
            }
            break;
        }
        default:
            mIn.require(false);
            break;
        }
    }

    Reader&           mIn;
    bool              mNetwork;
    HeadSlot*         mHead;
    std::string_view* mKey;
    std::size_t       mBudget = 8192;
};

Metadata metadata(Reader& in) {
    Metadata out;
    in.array(256, [&] {
        const auto key  = in.var();
        const auto type = in.var();
        in.require(type == in.byte()); // Cereal selector and the DataItem type byte.
        if (key == kPoseIndex || key == kScaleIndex) {
            in.require((key == kPoseIndex && type == 2 && !out.pose)
                       || (key == kScaleIndex && type == 3 && !out.scale));
        }
        switch (type) {
        case 0:
            in.take(1);
            break;
        case 1:
            in.take(2);
            break;
        case 2: {
            const auto val = in.signedVar();
            if (key == kPoseIndex) {
                out.pose = val;
            } else if (key == kHurtIndex) {
                out.hurt = val;
            }
            break;
        }
        case 3: {
            const auto val = in.real();
            if (key == kScaleIndex) {
                in.require(std::isfinite(val));
                out.scale = val;
            }
            break;
        }
        case 4:
            in.blob(8192);
            break;
        case 5:
            Nbt(in, true).compound();
            break;
        case 6:
            for (int i = 0; i < 3; ++i) {
                in.var();
            }
            break;
        case 7:
            in.var<std::uint64_t>();
            break;
        case 8:
            in.take(12);
            break;
        default:
            in.require(false);
            break;
        }
    });
    return out;
}

void properties(Reader& in) {
    in.array(256, [&] {
        in.var();
        in.var();
    }); // (index, zigzag int)
    in.array(256, [&] {
        in.var();
        in.take(4);
    });
}

void spawnTail(Reader& in) {
    properties(in);
    in.array(64, [&] {
        in.var<std::uint64_t>(); // Two signed actor IDs.
        in.var<std::uint64_t>();
        in.require(in.byte() <= 2);
        in.flag();
        in.flag();
        in.take(4);
    });
    if (in.flag()) { // PassengerOfBlockArguments (2225).
        for (int i = 0; i < 3; ++i) {
            in.var(); // BlockPos (zigzag).
        }
        in.take(20); // Vec3 offset and two floats.
        in.require(in.byte() <= 2);
    }
}

void readTag(HeadSlot& head, std::string_view payload, std::string_view& key) {
    if (payload.empty()) {
        return;
    }
    Reader     in(payload);
    const auto marker = in.little<std::uint16_t>();
    if (marker == 0xffff) {
        in.require(in.byte() == 1);
    } else {
        in.require(marker <= 0x7fff);
    }
    if (marker != 0) {
        Nbt(in, false, &head, &key).compound();
    }
    for (int i = 0; i < 2; ++i) { // CanPlaceOn and CanDestroy, fixed LE lengths.
        const auto count = in.little<std::uint32_t>();
        in.require(count <= 1024);
        for (std::uint32_t j = 0; j < count && in.ok(); ++j) {
            in.take(in.little<std::uint16_t>());
        }
    }
    // A shield descriptor can carry one extra LE64. The equipment packet's item IDs are not a registry.
    if (!in.ok() || (in.left() != 0 && in.left() != 8)) {
        head.tag       = SkinTag::Unreadable;
        head.tag_bytes = 0;
        key            = {};
    }
}

std::optional<HeadSlot> headSlot(Reader& in, std::string_view payload, std::optional<EquipmentOverlay>* overlay) {
    HeadSlot         head{};
    const auto       head_start = payload.size() - in.left();
    std::size_t      head_end   = head_start;
    std::string_view key;
    for (int slot = 0; slot < 5 && in.ok(); ++slot) {
        const auto id    = std::bit_cast<std::int16_t>(in.little<std::uint16_t>());
        const auto count = in.little<std::uint16_t>();
        in.var(); // Aux
        if (in.flag()) {
            in.signedVar(); // Optional stack network ID
        }
        in.var(); // Block runtime ID
        const auto extra = in.blob(kMaxItemData);
        if (slot == 0 && in.ok()) {
            head     = {id, count};
            head_end = payload.size() - in.left();
            readTag(head, extra, key);
        }
    }
    if (!in.ok() || in.left()) {
        return std::nullopt;
    }
    if (overlay && payload.size() <= kMaxOverlay && head.item_id == kPlayerHeadItem && head.count == 1
        && head.tag == SkinTag::String && canAnimateSkin(key)) {
        std::string masked(payload.substr(0, head_start));
        masked.append(8, '\0'); // Canonical empty NetworkItemStackDescriptor.
        masked.append(payload.substr(head_end));
        overlay->emplace(EquipmentOverlay{std::string(key), std::string(payload), std::move(masked)});
    }
    return head;
}

// The 2225 delta packet sends individual presence bytes. Present positions are absolute,
// and an absent field retains its previous target.
std::optional<MotionUpdate> readMotion(Reader& in, bool delta) {
    MotionUpdate out;
    out.delta           = delta;
    const auto position = [&] {
        const auto value = in.real();
        in.require(std::isfinite(value));
        return value;
    };
    const auto angle = [&] { return static_cast<float>(in.byte()) * (360.0F / 256.0F); };
    if (delta) {
        for (auto& p : out.position) {
            if (in.flag()) {
                p = position();
            }
        }
        for (auto* rotation : {&out.pitch, &out.yaw, &out.head_yaw}) {
            if (in.flag()) {
                *rotation = angle();
            }
        }
        out.on_ground           = in.flag();
        out.force_move          = in.flag();
        out.force_local         = in.flag();
        out.force_completion    = in.flag();
        out.interpolation_ticks = in.var<std::uint64_t>();
    } else {
        const auto flags = in.byte();
        in.require((flags & 0xf0U) == 0);
        out.on_ground        = (flags & 1U) != 0;
        out.teleport         = (flags & 2U) != 0;
        out.force_move       = (flags & 4U) != 0;
        out.force_completion = (flags & 8U) != 0;
        for (auto& p : out.position) {
            p = position();
        }
        out.pitch    = angle();
        out.yaw      = angle();
        out.head_yaw = angle();
    }
    return in.ok() && in.left() == 0 ? std::optional(out) : std::nullopt;
}

void applyMotion(Root& root, const MotionUpdate& update) {
    for (std::size_t i = 0; i < root.position.size(); ++i) {
        root.position[i] = update.position[i].value_or(root.position[i]);
    }
    root.pitch    = update.pitch.value_or(root.pitch);
    root.yaw      = update.yaw.value_or(root.yaw);
    root.head_yaw = update.head_yaw.value_or(root.head_yaw);
    // Move packets do not name a separate body_yaw. Keep the explicit spawn value for comparison.
}

std::optional<HurtCue> readHurtCue(Reader& in) {
    const auto type = in.byte();
    const auto data = in.signedVar();
    if (in.flag()) {
        in.take(12); // FireAtPosition, when present.
    }
    // Candidate events, not a determination of the client's wiggle timer.
    constexpr std::uint8_t hurt = 2, shake = 39, hurt_without_damage = 81;
    return in.ok() && in.left() == 0 && (type == hurt || type == shake || type == hurt_without_damage)
               ? std::optional(HurtCue{type, data})
               : std::nullopt;
}

bool realRuntime(std::uint64_t value) {
    return value != 0 && value < kSyntheticId;
}

std::optional<std::uint64_t> readRuntime(Reader& in) {
    const auto runtime = in.var<std::uint64_t>();
    return in.ok() && realRuntime(runtime) ? std::optional(runtime) : std::nullopt;
}

} // namespace

bool validRuntimePrefix(std::string_view payload) noexcept {
    Reader in(payload);
    return readRuntime(in).has_value();
}

std::optional<EquipmentOverlay> readEquipmentOverlay(std::string_view payload) {
    Reader     in(payload);
    const auto runtime = in.var<std::uint64_t>();
    if (!in.ok() || !realRuntime(runtime)) {
        return {};
    }
    std::optional<EquipmentOverlay> result;
    (void)headSlot(in, payload, &result);
    return result;
}

bool observes(int packet) noexcept {
    switch (packet) {
    case AddActor:
    case RemoveActor:
    case MoveActorAbsolute:
    case LevelEvent:
    case ActorEvent:
    case MobArmorEquipment:
    case SetActorData:
    case ChangeDimension:
    case MoveActorDelta:
    case AnimateEntity:
        return true;
    default:
        return false;
    }
}

void Trace::feed(int packet, std::string_view payload) {
    if (!observes(packet)) {
        return;
    }
    if (packet == MoveActorAbsolute || packet == MoveActorDelta) {
        (void)move(packet == MoveActorDelta, payload);
        return;
    }
    if (payload.empty() || payload.size() > kMaxPacket) {
        noteDrop();
        return;
    }
    if (packet == ChangeDimension) {
        resetView();
        return;
    }
    ++mSequence;
    if (packet == LevelEvent) {
        Reader in(payload);
        if (in.signedVar() != kStandHitSound || mVisible.empty()) {
            return;
        }
        const std::array pos{in.real(), in.real(), in.real()};
        const auto       data = in.signedVar();
        if (in.ok() && !in.left() && std::ranges::all_of(pos, [](float f) { return std::isfinite(f); })) {
            Event event{EventKind::HitSound, mTick, mSequence};
            event.hit_sound = pos; // This packet has no actor ID: never guess an owning stand.
            event.cue       = HurtCue{0, data};
            emit(std::move(event));
        }
        return;
    }
    if (packet == AddActor) {
        spawn(payload);
        return;
    }
    if (packet == AnimateEntity) {
        animationRequests(payload);
        return;
    }
    Reader in(payload);
    if (packet == RemoveActor) {
        const auto unique = in.signedVar<std::int64_t>();
        if (in.ok() && in.left() == 0) {
            remove(unique);
        }
        return;
    }
    const auto runtime = in.var<std::uint64_t>();
    if (!in.ok() || !realRuntime(runtime)) {
        return;
    }
    if (packet == MobArmorEquipment) {
        const bool prepareOverlay = mMode != TraceMode::Capture;
        // Production only needs heads on known stands or a candidate that
        // arrives just before AddActor. Still honor a subsequent early unequip.
        if (prepareOverlay && !mVisible.contains(runtime) && payload.find(kSkinTag) == payload.npos
            && !std::ranges::any_of(mEarly, [&](const Event& event) {
                   return event.kind == EventKind::Head && event.runtime == runtime;
               })) {
            return;
        }
        Event event{EventKind::Head, mTick, mSequence, runtime};
        event.head = headSlot(in, payload, prepareOverlay ? &event.equipment : nullptr);
        route(std::move(event));
    } else if (packet == SetActorData) {
        auto data = metadata(in);
        properties(in);
        const auto wire_tick = in.var<std::uint64_t>();
        const auto current   = mVisible.find(runtime);
        const bool known     = current != mVisible.end();
        if (!in.ok() || in.left() != 0) {
            if (known) {
                route({EventKind::Data, mTick, mSequence, runtime}); // Unreadable, not an explicit pose reset.
            }
            return;
        }
        if (data.pose || (known && (data.scale || data.hurt))) {
            // Equal hurt values are still new events: the rider countdown must restart.
            if (known && !capturesDiagnostics() && !data.hurt) {
                const auto& previous = current->second.metadata;
                if ((!data.pose || data.pose == previous.pose) && (!data.scale || data.scale == previous.scale)) {
                    return;
                }
            }
            Event event{EventKind::Data, mTick, mSequence, runtime};
            event.metadata  = data;
            event.wire_tick = wire_tick;
            route(std::move(event));
        }
    } else if (packet == ActorEvent) {
        if (const auto cue = readHurtCue(in)) {
            Event event{EventKind::Cue, mTick, mSequence, runtime};
            event.cue = cue;
            route(std::move(event));
        }
    }
}

MoveObservation Trace::move(bool delta, std::string_view payload) {
    if (payload.empty()) {
        noteDrop();
        return {.seen = true};
    }
    // Read only the bounded varint to identify the stand; the tail is never decoded for unknown IDs.
    Reader     in(payload);
    const auto runtime = readRuntime(in);
    const auto it      = runtime ? mVisible.find(*runtime) : mVisible.end();
    const bool seen    = !runtime || it != mVisible.end();
    if (payload.size() > kMaxPacket) {
        noteDrop();
        return {.seen = seen};
    }
    if (seen || capturesDiagnostics()) {
        ++mSequence;
    }
    if (it == mVisible.end()) {
        return {.seen = seen};
    }

    auto& sample          = it->second;
    auto  motion          = readMotion(in, delta);
    bool  rotationChanged = false;
    if (motion && sample.root) {
        rotationChanged = (motion->pitch && *motion->pitch != sample.root->pitch)
                          || (motion->yaw && *motion->yaw != sample.root->yaw);
        applyMotion(*sample.root, *motion);
    }
    if (capturesDiagnostics()) {
        Event event{EventKind::Move, mTick, mSequence, *runtime, sample.unique};
        event.motion = std::move(motion);
        if (event.motion && sample.root) {
            event.root             = sample.root;
            sample.motion          = event.motion;
            sample.motion_sequence = mSequence;
        }
        emit(std::move(event));
    }
    return {.seen = true, .runtime = *runtime, .sample = &sample, .rotationChanged = rotationChanged};
}

void Trace::animationRequests(std::string_view payload) {
    Reader           in(payload);
    AnimationRequest request;
    const auto       name = in.blob(512);
    in.blob(512); // Next state.
    const auto condition        = in.blob(8192);
    request.has_stop_expression = !condition.empty() && condition != "0";
    in.take(4);   // Molang version.
    in.blob(512); // Controller.
    in.require(std::isfinite(in.real()));
    if (const auto index = motion::presetIndex(name)) {
        request.kind = AnimationKind::Preset;
        request.pose = index;
    } else if (name == "animation.armor_stand.wiggle") {
        request.kind = AnimationKind::Wiggle;
    } else if (name == "animation.armor_stand.holding_heavy_core") {
        request.kind = AnimationKind::HeavyCore;
    }

    std::vector<std::uint64_t> targets;
    in.array(512, [&] {
        const auto runtime = in.var<std::uint64_t>();
        if (realRuntime(runtime)) {
            targets.push_back(runtime);
        }
    });
    if (!in.ok() || in.left() != 0) {
        return;
    }
    for (const auto runtime : targets) {
        Event event{EventKind::Animation, mTick, mSequence, runtime};
        event.animation = request;
        route(std::move(event)); // Do not retain names for unknown tracks or any Molang text.
    }
}

void Trace::spawn(std::string_view payload) {
    Reader     in(payload);
    const auto unique  = in.signedVar<std::int64_t>();
    const auto runtime = in.var<std::uint64_t>();
    const auto type    = in.blob(128);
    if (!in.ok() || !realRuntime(runtime)) {
        return;
    }
    if (type != kArmorStand) {
        // A runtime observed on another actor cannot seed a later stand's initial state.
        if (const auto old = mVisible.find(runtime); old != mVisible.end()) {
            remove(old->second.unique);
        }
        std::erase_if(mEarly, [&](const Event& entry) { return entry.runtime == runtime; });
        return;
    }

    Event event{EventKind::Spawn, mTick, mSequence, runtime, unique};
    Root  root{};
    for (auto& v : root.position) {
        v = in.real();
    }
    in.take(12); // Velocity
    root.pitch    = in.real();
    root.yaw      = in.real();
    root.head_yaw = in.real();
    root.body_yaw = in.real();
    in.require(std::ranges::all_of(root.position, [](float v) { return std::isfinite(v); }) && std::isfinite(root.pitch)
               && std::isfinite(root.yaw) && std::isfinite(root.head_yaw) && std::isfinite(root.body_yaw));
    in.array(64, [&] {
        in.blob(256);
        in.take(12);
    }); // Name and three LE floats.
    const auto data = metadata(in);
    spawnTail(in);
    if (in.ok() && in.left() == 0) {
        event.root     = root;
        event.metadata = data;
    }

    if (const auto old = mVisible.find(runtime); old != mVisible.end() && old->second.unique != unique) {
        remove(old->second.unique);
    }
    const auto previous = std::ranges::find_if(
        mVisible, [&](const auto& entry) { return entry.first != runtime && entry.second.unique == unique; });
    if (previous != mVisible.end()) {
        remove(unique);
    }
    if (mVisible.size() >= kMaxVisible && !mVisible.contains(runtime)) {
        noteDrop();
        return;
    }
    auto current = event.metadata.value_or(Metadata{});
    for (auto it = mEarly.rbegin(); it != mEarly.rend() && (!current.pose || !current.scale); ++it) {
        if (it->runtime == runtime && it->metadata) {
            if (!current.pose) {
                current.pose = it->metadata->pose;
            }
            if (!current.scale) {
                current.scale = it->metadata->scale;
            }
        }
    }
    mVisible.insert_or_assign(runtime, StandSample{unique, event.root, current});
    emit(std::move(event));
    std::erase_if(mEarly, [&](const Event& entry) {
        if (entry.runtime != runtime) {
            return false;
        }
        auto pending         = entry;
        pending.unique       = unique;
        pending.before_spawn = true;
        emit(std::move(pending)); // Sequence/tick still describe the original packet order.
        return true;
    });
}

void Trace::remove(std::int64_t unique) {
    const auto it = std::ranges::find_if(mVisible, [&](const auto& entry) { return entry.second.unique == unique; });
    if (it == mVisible.end()) {
        return;
    }
    const auto runtime = it->first;
    mVisible.erase(it);
    std::erase_if(mEarly, [&](const Event& event) { return event.runtime == runtime; });
    emit({EventKind::Remove, mTick, mSequence, runtime, unique});
}

void Trace::route(Event event) {
    if (const auto it = mVisible.find(event.runtime); it != mVisible.end()) {
        if (event.metadata) {
            if (event.metadata->pose) {
                it->second.metadata.pose = event.metadata->pose;
            }
            if (event.metadata->scale) {
                it->second.metadata.scale = event.metadata->scale;
            }
            if (event.metadata->hurt) {
                it->second.metadata.hurt = event.metadata->hurt;
                it->second.hurt_sequence = mSequence;
            }
        }
        event.unique = it->second.unique;
        emit(std::move(event));
    } else if (mEarly.size() < kMaxEarly) {
        mEarly.push_back(std::move(event));
    } else {
        noteDrop();
    }
}

void Trace::noteDrop() noexcept {
    if (capturesDiagnostics()) {
        ++mStats.dropped;
    }
}

void Trace::count(const Event& event) {
    if (event.metadata && event.metadata->pose && motion::preset(*event.metadata->pose)) {
        mStats.pose_mask |= static_cast<std::uint16_t>(1U << static_cast<unsigned>(*event.metadata->pose));
    }
    switch (event.kind) {
    case EventKind::Spawn:
        ++mStats.spawns;
        break;
    case EventKind::Data:
        ++mStats.data;
        break;
    case EventKind::Head:
        ++mStats.equipment;
        break;
    case EventKind::Move:
        if (event.motion) {
            ++(event.motion->delta ? mStats.delta_moves : mStats.absolute_moves);
        } else {
            ++mStats.bad_moves;
        }
        break;
    case EventKind::Cue:
        ++mStats.hurt_cues;
        break;
    case EventKind::HitSound:
        break;
    case EventKind::Animation:
        ++mStats.animation_requests;
        if (event.animation && event.animation->kind == AnimationKind::Other) {
            ++mStats.unknown_animations;
        }
        break;
    case EventKind::Remove:
        ++mStats.removals;
        break;
    case EventKind::Reset:
        break;
    }
}

void Trace::emit(Event event) {
    if (capturesDiagnostics()) {
        count(event);
    }
    if (mRecords.size() < kMaxRecords) {
        mRecords.push_back(std::move(event));
    } else {
        noteDrop();
    }
}

std::uint64_t Trace::nextExpiry() const noexcept {
    return mEarly.empty() ? std::numeric_limits<std::uint64_t>::max() : mEarly.front().tick + kEarlyTicks + 1;
}

void Trace::advanceTo(std::uint64_t tick) {
    mTick = tick;
    // Early packets are appended in tick order; only a prefix can expire.
    if (tick >= nextExpiry()) {
        const auto keep =
            std::ranges::find_if(mEarly, [tick](const Event& event) { return tick - event.tick <= kEarlyTicks; });
        mEarly.erase(mEarly.begin(), keep);
    }
}

void Trace::resetView() {
    ++mSequence;
    mVisible.clear();
    mEarly.clear();
    emit({EventKind::Reset, mTick, mSequence});
}

Stats Trace::stats() const {
    auto copy    = mStats;
    copy.visible = mVisible.size();
    return copy;
}

std::optional<StandSample> Trace::sample(std::uint64_t runtime) const {
    if (const auto* sample = find(runtime)) {
        return *sample;
    }
    return std::nullopt;
}

const StandSample* Trace::find(std::uint64_t runtime) const noexcept {
    const auto it = mVisible.find(runtime);
    return it == mVisible.end() ? nullptr : &it->second;
}

std::vector<Event> Trace::take() {
    return std::exchange(mRecords, {});
}

} // namespace leviskull::standprobe
