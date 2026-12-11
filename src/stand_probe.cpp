#include "stand_probe.h"

#include "appearance.h"
#include "stand_motion.h"
#include "store.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <concepts>
#include <limits>
#include <type_traits>
#include <utility>

namespace leviskull::standprobe {
namespace {

constexpr std::string_view kArmorStand = "minecraft:armor_stand";
constexpr std::size_t kMaxPacket = 128 * 1024;
constexpr std::size_t kMaxItemData = 64 * 1024;
constexpr std::size_t kMaxOverlay = 4096;
constexpr std::int16_t kPlayerHeadItem = -967;  // 1.26.60.6 vanilla item descriptor.
constexpr std::size_t kMaxVisible = 128, kMaxEarly = 128, kMaxRecords = 256;
constexpr std::uint64_t kEarlyTicks = 10;
constexpr std::uint64_t kSyntheticId = std::uint64_t{1} << 61;
constexpr std::uint32_t kPoseIndex = 79, kScaleIndex = 38, kHurtIndex = 11;
constexpr std::int32_t kStandHitSound = 1061;

class Reader {
  public:
    explicit Reader(std::string_view bytes) : bytes_(bytes)
    {
    }

    [[nodiscard]] bool ok() const
    {
        return valid_;
    }
    [[nodiscard]] std::size_t left() const
    {
        return bytes_.size();
    }
    void require(bool good)
    {
        valid_ = valid_ && good;
    }

    std::string_view take(std::size_t bytes)
    {
        require(bytes <= left());
        if (!valid_) {
            return {};
        }
        const auto value = bytes_.substr(0, bytes);
        bytes_.remove_prefix(bytes);
        return value;
    }

    std::uint8_t byte()
    {
        const auto value = take(1);
        return value.empty() ? 0 : static_cast<std::uint8_t>(value.front());
    }

    bool flag()
    {
        const auto value = byte();
        require(value <= 1);
        return value != 0;
    }

    template <std::unsigned_integral T> T little()
    {
        T result = 0;
        for (unsigned i = 0; i < sizeof(T); ++i) {
            result |= static_cast<T>(static_cast<std::uint64_t>(byte()) << (8 * i));
        }
        return result;
    }

    template <std::unsigned_integral T = std::uint32_t> T var()
    {
        T result = 0;
        for (unsigned i = 0; i < std::numeric_limits<T>::digits && ok(); i += 7) {
            const auto b = byte();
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

    template <std::signed_integral T = std::int32_t> T signedVar()
    {
        using U = std::make_unsigned_t<T>;
        const auto value = var<U>();
        return std::bit_cast<T>(static_cast<U>((value >> 1) ^ (U{0} - (value & U{1}))));
    }

    float real()
    {
        return std::bit_cast<float>(little<std::uint32_t>());
    }

    std::string_view blob(std::size_t limit)
    {
        const auto size = var();
        require(size <= limit);
        return take(size);
    }

    template <typename Read> void array(std::size_t limit, Read read)
    {
        const auto count = var();
        require(count <= limit);
        for (std::uint32_t i = 0; i < count && ok(); ++i) {
            read();
        }
    }

  private:
    std::string_view bytes_;
    bool valid_ = true;
};

// The ItemStack user-data NBT is fixed Little Endian. A DataItem compound is Network Little Endian.
class Nbt {
  public:
    Nbt(Reader &in, bool network, HeadSlot *head = nullptr, std::string_view *key = nullptr)
        : in_(in), network_(network), head_(head), key_(key)
    {
    }

    void compound()
    {
        const auto type = in_.byte();
        if (network_ && type == 0) {
            return;  // Absent network CompoundTag.
        }
        in_.require(type == 10);
        (void)text();
        value(10, 0);
    }

  private:
    std::string_view text()
    {
        const auto size = network_ ? in_.var() : in_.little<std::uint16_t>();
        return in_.take(size);
    }

    std::size_t length()
    {
        const auto count =
            network_ ? in_.signedVar() : std::bit_cast<std::int32_t>(in_.little<std::uint32_t>());
        in_.require(count >= 0 && count <= static_cast<std::int32_t>(kMaxItemData));
        return in_.ok() ? static_cast<std::size_t>(count) : 0;
    }

    void value(std::uint8_t type, unsigned depth)
    {
        in_.require(depth <= 16 && budget_ > 0);
        if (!in_.ok()) {
            return;
        }
        --budget_;
        switch (type) {
        case 1:
            in_.take(1);
            break;
        case 2:
            in_.take(2);
            break;
        case 3:
            if (network_) {
                in_.var();
            }
            else {
                in_.take(4);
            }
            break;
        case 4:
            if (network_) {
                in_.var<std::uint64_t>();
            }
            else {
                in_.take(8);
            }
            break;
        case 5:
            in_.take(4);
            break;
        case 6:
            in_.take(8);
            break;
        case 7:
            in_.take(length());
            break;
        case 8:
            (void)text();
            break;
        case 9: {
            const auto element = in_.byte();
            const auto count = length();
            in_.require(element <= 12 && (element != 0 || count == 0) && count <= budget_);
            for (std::size_t i = 0; i < count && in_.ok(); ++i) {
                value(element, depth + 1);
            }
            break;
        }
        case 10:
            while (in_.ok()) {
                const auto member = in_.byte();
                if (member == 0) {
                    break;
                }
                const auto name = text();
                if (depth == 0 && head_ && name == kSkinTag) {
                    in_.require(head_->tag == SkinTag::Absent);  // No ambiguous duplicate tag.
                    head_->tag = member == 8 ? SkinTag::String : SkinTag::WrongType;
                    if (member == 8) {
                        const auto value = text();
                        head_->tag_bytes = value.size();
                        if (key_) {
                            *key_ = value;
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
            if (!network_) {
                in_.take(count * (type == 11 ? 4 : 8));
                break;
            }
            in_.require(count <= budget_);
            for (std::size_t i = 0; i < count && in_.ok(); ++i) {
                if (type == 11) {
                    in_.var();
                }
                else {
                    in_.var<std::uint64_t>();
                }
            }
            if (in_.ok()) {
                budget_ -= count;
            }
            break;
        }
        default:
            in_.require(false);
            break;
        }
    }

    Reader &in_;
    bool network_;
    HeadSlot *head_;
    std::string_view *key_;
    std::size_t budget_ = 8192;
};

Metadata metadata(Reader &in)
{
    Metadata out;
    in.array(256, [&] {
        const auto key = in.var();
        const auto type = in.var();
        in.require(type == in.byte());  // Cereal selector and the DataItem type byte.
        if (key == kPoseIndex || key == kScaleIndex) {
            in.require((key == kPoseIndex && type == 2 && !out.pose) ||
                       (key == kScaleIndex && type == 3 && !out.scale));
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
            }
            else if (key == kHurtIndex) {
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

void properties(Reader &in)
{
    in.array(256, [&] {
        in.var();
        in.var();
    });  // (index, zigzag int)
    in.array(256, [&] {
        in.var();
        in.take(4);
    });
}

void spawnTail(Reader &in)
{
    properties(in);
    in.array(64, [&] {
        in.var<std::uint64_t>();  // Two signed actor IDs.
        in.var<std::uint64_t>();
        in.require(in.byte() <= 2);
        in.flag();
        in.flag();
        in.take(4);
    });
    if (in.flag()) {  // PassengerOfBlockArguments (2225).
        for (int i = 0; i < 3; ++i) {
            in.var();  // BlockPos (zigzag).
        }
        in.take(20);  // Vec3 offset and two floats.
        in.require(in.byte() <= 2);
    }
}

void readTag(HeadSlot &head, std::string_view payload, std::string_view &key)
{
    if (payload.empty()) {
        return;
    }
    Reader in(payload);
    const auto marker = in.little<std::uint16_t>();
    if (marker == 0xffff) {
        in.require(in.byte() == 1);
    }
    else {
        in.require(marker <= 0x7fff);
    }
    if (marker != 0) {
        Nbt(in, false, &head, &key).compound();
    }
    for (int i = 0; i < 2; ++i) {  // CanPlaceOn and CanDestroy, fixed LE lengths.
        const auto count = in.little<std::uint32_t>();
        in.require(count <= 1024);
        for (std::uint32_t j = 0; j < count && in.ok(); ++j) {
            in.take(in.little<std::uint16_t>());
        }
    }
    // A shield descriptor can carry one extra LE64. The equipment packet's item IDs are not a registry.
    if (!in.ok() || (in.left() != 0 && in.left() != 8)) {
        head.tag = SkinTag::Unreadable;
        head.tag_bytes = 0;
        key = {};
    }
}

std::optional<HeadSlot> headSlot(Reader &in, std::string_view payload,
                                 std::optional<EquipmentOverlay> *overlay)
{
    HeadSlot head{};
    const auto head_start = payload.size() - in.left();
    std::size_t head_end = head_start;
    std::string_view key;
    for (int slot = 0; slot < 5 && in.ok(); ++slot) {
        const auto id = std::bit_cast<std::int16_t>(in.little<std::uint16_t>());
        const auto count = in.little<std::uint16_t>();
        in.var();  // Aux
        if (in.flag()) {
            in.signedVar();  // Optional stack network ID
        }
        in.var();  // Block runtime ID
        const auto extra = in.blob(kMaxItemData);
        if (slot == 0 && in.ok()) {
            head = {id, count};
            head_end = payload.size() - in.left();
            readTag(head, extra, key);
        }
    }
    if (!in.ok() || in.left()) {
        return std::nullopt;
    }
    if (overlay && payload.size() <= kMaxOverlay && head.item_id == kPlayerHeadItem && head.count == 1 &&
        head.tag == SkinTag::String && canAnimateSkin(key)) {
        std::string masked(payload.substr(0, head_start));
        masked.append(8, '\0');  // Canonical empty NetworkItemStackDescriptor.
        masked.append(payload.substr(head_end));
        overlay->emplace(EquipmentOverlay{std::string(key), std::string(payload), std::move(masked)});
    }
    return head;
}

// The 2225 delta packet sends individual presence bytes. Present positions are absolute,
// and an absent field retains its previous target.
std::optional<MotionUpdate> readMotion(Reader &in, bool delta)
{
    MotionUpdate out;
    out.delta = delta;
    const auto position = [&] {
        const auto value = in.real();
        in.require(std::isfinite(value));
        return value;
    };
    const auto angle = [&] { return static_cast<float>(in.byte()) * (360.0F / 256.0F); };
    if (delta) {
        for (auto &p : out.position) {
            if (in.flag()) {
                p = position();
            }
        }
        for (auto *rotation : {&out.pitch, &out.yaw, &out.head_yaw}) {
            if (in.flag()) {
                *rotation = angle();
            }
        }
        out.on_ground = in.flag();
        out.force_move = in.flag();
        out.force_local = in.flag();
        out.force_completion = in.flag();
        out.interpolation_ticks = in.var<std::uint64_t>();
    }
    else {
        const auto flags = in.byte();
        in.require((flags & 0xf0U) == 0);
        out.on_ground = (flags & 1U) != 0;
        out.teleport = (flags & 2U) != 0;
        out.force_move = (flags & 4U) != 0;
        out.force_completion = (flags & 8U) != 0;
        for (auto &p : out.position) {
            p = position();
        }
        out.pitch = angle();
        out.yaw = angle();
        out.head_yaw = angle();
    }
    return in.ok() && in.left() == 0 ? std::optional(out) : std::nullopt;
}

void applyMotion(Root &root, const MotionUpdate &update)
{
    for (std::size_t i = 0; i < root.position.size(); ++i) {
        root.position[i] = update.position[i].value_or(root.position[i]);
    }
    root.pitch = update.pitch.value_or(root.pitch);
    root.yaw = update.yaw.value_or(root.yaw);
    root.head_yaw = update.head_yaw.value_or(root.head_yaw);
    // Move packets do not name a separate body_yaw. Keep the explicit spawn value for comparison.
}

std::optional<HurtCue> readHurtCue(Reader &in)
{
    const auto type = in.byte();
    const auto data = in.signedVar();
    if (in.flag()) {
        in.take(12);  // FireAtPosition, when present.
    }
    // Candidate events, not a determination of the client's wiggle timer.
    constexpr std::uint8_t hurt = 2, shake = 39, hurt_without_damage = 81;
    return in.ok() && in.left() == 0 && (type == hurt || type == shake || type == hurt_without_damage)
               ? std::optional(HurtCue{type, data})
               : std::nullopt;
}

bool realRuntime(std::uint64_t value)
{
    return value != 0 && value < kSyntheticId;
}

}  // namespace

std::optional<std::uint64_t> runtimePrefix(std::string_view payload) noexcept
{
    Reader in(payload);
    const auto id = in.var<std::uint64_t>();
    return in.ok() && realRuntime(id) ? std::optional(id) : std::nullopt;
}

std::optional<EquipmentOverlay> readEquipmentOverlay(std::string_view payload)
{
    Reader in(payload);
    const auto runtime = in.var<std::uint64_t>();
    if (!in.ok() || !realRuntime(runtime)) {
        return {};
    }
    std::optional<EquipmentOverlay> result;
    (void)headSlot(in, payload, &result);
    return result;
}

bool observes(int packet) noexcept
{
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

void Trace::feed(int packet, std::string_view payload)
{
    if (!observes(packet)) {
        return;
    }
    if (payload.empty() || payload.size() > kMaxPacket) {
        ++stats_.dropped;
        return;
    }
    if (packet == ChangeDimension) {
        resetView();
        return;
    }
    ++sequence_;
    if (packet == LevelEvent) {
        Reader in(payload);
        if (in.signedVar() != kStandHitSound || visible_.empty()) {
            return;
        }
        const std::array pos{in.real(), in.real(), in.real()};
        const auto data = in.signedVar();
        if (in.ok() && !in.left() && std::ranges::all_of(pos, [](float f) { return std::isfinite(f); })) {
            Event event{EventKind::HitSound, tick_, sequence_};
            event.hit_sound = pos;  // This packet has no actor ID: never guess an owning stand.
            event.cue = HurtCue{0, data};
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
        // Production only needs heads on known stands or a candidate that
        // arrives just before AddActor. Still honor a subsequent early unequip.
        if (prepare_overlays_ && !visible_.contains(runtime) && payload.find(kSkinTag) == payload.npos &&
            !std::ranges::any_of(early_, [&](const Event &event) {
                return event.kind == EventKind::Head && event.runtime == runtime;
            })) {
            return;
        }
        Event event{EventKind::Head, tick_, sequence_, runtime};
        event.head = headSlot(in, payload, prepare_overlays_ ? &event.equipment : nullptr);
        route(std::move(event));
    }
    else if (packet == SetActorData) {
        auto data = metadata(in);
        properties(in);
        const auto wire_tick = in.var<std::uint64_t>();
        const bool known = visible_.contains(runtime);
        Event event{EventKind::Data, tick_, sequence_, runtime};
        if (!in.ok() || in.left() != 0) {
            if (known) {
                route(std::move(event));  // Unreadable, not an explicit pose reset.
            }
            return;
        }
        if (data.pose || (known && (data.scale || data.hurt))) {
            event.metadata = data;
            event.wire_tick = wire_tick;
            route(std::move(event));
        }
    }
    else if (packet == ActorEvent) {
        if (const auto cue = readHurtCue(in)) {
            Event event{EventKind::Cue, tick_, sequence_, runtime};
            event.cue = cue;
            route(std::move(event));
        }
    }
    else if (auto it = visible_.find(runtime); it != visible_.end()) {
        Event event{EventKind::Move, tick_, sequence_, runtime, it->second.unique};
        event.motion = readMotion(in, packet == MoveActorDelta);
        if (event.motion && it->second.root) {
            applyMotion(*it->second.root, *event.motion);
            event.root = it->second.root;
            it->second.motion = event.motion;
            it->second.motion_sequence = sequence_;
        }
        emit(std::move(event));
    }
}

void Trace::animationRequests(std::string_view payload)
{
    Reader in(payload);
    AnimationRequest request;
    const auto name = in.blob(512);
    in.blob(512);  // Next state.
    const auto condition = in.blob(8192);
    request.has_stop_expression = !condition.empty() && condition != "0";
    in.take(4);    // Molang version.
    in.blob(512);  // Controller.
    in.require(std::isfinite(in.real()));
    if (const auto index = motion::presetIndex(name)) {
        request.kind = AnimationKind::Preset;
        request.pose = index;
    }
    else if (name == "animation.armor_stand.wiggle") {
        request.kind = AnimationKind::Wiggle;
    }
    else if (name == "animation.armor_stand.holding_heavy_core") {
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
        Event event{EventKind::Animation, tick_, sequence_, runtime};
        event.animation = request;
        route(std::move(event));  // Do not retain names for unknown tracks or any Molang text.
    }
}

void Trace::spawn(std::string_view payload)
{
    Reader in(payload);
    const auto unique = in.signedVar<std::int64_t>();
    const auto runtime = in.var<std::uint64_t>();
    const auto type = in.blob(128);
    if (!in.ok() || !realRuntime(runtime)) {
        return;
    }
    if (type != kArmorStand) {
        // A runtime observed on another actor cannot seed a later stand's initial state.
        if (const auto old = visible_.find(runtime); old != visible_.end()) {
            remove(old->second.unique);
        }
        std::erase_if(early_, [&](const Event &entry) { return entry.runtime == runtime; });
        return;
    }

    Event event{EventKind::Spawn, tick_, sequence_, runtime, unique};
    Root root{};
    for (auto &v : root.position) {
        v = in.real();
    }
    in.take(12);  // Velocity
    root.pitch = in.real();
    root.yaw = in.real();
    root.head_yaw = in.real();
    root.body_yaw = in.real();
    in.require(std::ranges::all_of(root.position, [](float v) { return std::isfinite(v); }) &&
               std::isfinite(root.pitch) && std::isfinite(root.yaw) && std::isfinite(root.head_yaw) &&
               std::isfinite(root.body_yaw));
    in.array(64, [&] {
        in.blob(256);
        in.take(12);
    });  // Name and three LE floats.
    const auto data = metadata(in);
    spawnTail(in);
    if (in.ok() && in.left() == 0) {
        event.root = root;
        event.metadata = data;
    }

    if (const auto old = visible_.find(runtime); old != visible_.end() && old->second.unique != unique) {
        remove(old->second.unique);
    }
    const auto previous = std::ranges::find_if(
        visible_, [&](const auto &entry) { return entry.first != runtime && entry.second.unique == unique; });
    if (previous != visible_.end()) {
        remove(unique);
    }
    if (visible_.size() >= kMaxVisible && !visible_.contains(runtime)) {
        ++stats_.dropped;
        return;
    }
    auto current = event.metadata.value_or(Metadata{});
    for (auto it = early_.rbegin(); it != early_.rend() && (!current.pose || !current.scale); ++it) {
        if (it->runtime == runtime && it->metadata) {
            if (!current.pose) {
                current.pose = it->metadata->pose;
            }
            if (!current.scale) {
                current.scale = it->metadata->scale;
            }
        }
    }
    visible_.insert_or_assign(runtime, StandSample{unique, event.root, current});
    emit(std::move(event));
    std::erase_if(early_, [&](const Event &entry) {
        if (entry.runtime != runtime) {
            return false;
        }
        auto pending = entry;
        pending.unique = unique;
        pending.before_spawn = true;
        emit(std::move(pending));  // Sequence/tick still describe the original packet order.
        return true;
    });
}

void Trace::remove(std::int64_t unique)
{
    const auto it =
        std::ranges::find_if(visible_, [&](const auto &entry) { return entry.second.unique == unique; });
    if (it == visible_.end()) {
        return;
    }
    const auto runtime = it->first;
    visible_.erase(it);
    std::erase_if(early_, [&](const Event &event) { return event.runtime == runtime; });
    emit({EventKind::Remove, tick_, sequence_, runtime, unique});
}

void Trace::route(Event event)
{
    if (const auto it = visible_.find(event.runtime); it != visible_.end()) {
        if (event.metadata) {
            if (event.metadata->pose) {
                it->second.metadata.pose = event.metadata->pose;
            }
            if (event.metadata->scale) {
                it->second.metadata.scale = event.metadata->scale;
            }
            if (event.metadata->hurt) {
                it->second.metadata.hurt = event.metadata->hurt;
                it->second.hurt_sequence = sequence_;
            }
        }
        event.unique = it->second.unique;
        emit(std::move(event));
    }
    else if (early_.size() < kMaxEarly) {
        early_.push_back(std::move(event));
    }
    else {
        ++stats_.dropped;
    }
}

void Trace::emit(Event event)
{
    if (event.metadata && event.metadata->pose && motion::preset(*event.metadata->pose)) {
        stats_.pose_mask |= static_cast<std::uint16_t>(1U << static_cast<unsigned>(*event.metadata->pose));
    }
    switch (event.kind) {
    case EventKind::Spawn:
        ++stats_.spawns;
        break;
    case EventKind::Data:
        ++stats_.data;
        break;
    case EventKind::Head:
        ++stats_.equipment;
        break;
    case EventKind::Move:
        if (event.motion) {
            ++(event.motion->delta ? stats_.delta_moves : stats_.absolute_moves);
        }
        else {
            ++stats_.bad_moves;
        }
        break;
    case EventKind::Cue:
        ++stats_.hurt_cues;
        break;
    case EventKind::HitSound:
        break;
    case EventKind::Animation:
        ++stats_.animation_requests;
        if (event.animation && event.animation->kind == AnimationKind::Other) {
            ++stats_.unknown_animations;
        }
        break;
    case EventKind::Remove:
        ++stats_.removals;
        break;
    case EventKind::Reset:
        break;
    }
    if (records_.size() < kMaxRecords) {
        records_.push_back(std::move(event));
    }
    else {
        ++stats_.dropped;
    }
}

void Trace::nextTick()
{
    ++tick_;
    std::erase_if(early_, [&](const Event &event) { return tick_ - event.tick > kEarlyTicks; });
}

void Trace::resetView()
{
    ++sequence_;
    visible_.clear();
    early_.clear();
    emit({EventKind::Reset, tick_, sequence_});
}

Stats Trace::stats() const
{
    auto copy = stats_;
    copy.visible = visible_.size();
    return copy;
}

std::optional<StandSample> Trace::sample(std::uint64_t runtime) const
{
    if (const auto *sample = find(runtime)) {
        return *sample;
    }
    return std::nullopt;
}

const StandSample *Trace::find(std::uint64_t runtime) const noexcept
{
    const auto it = visible_.find(runtime);
    return it == visible_.end() ? nullptr : &it->second;
}

std::vector<Event> Trace::take()
{
    return std::exchange(records_, {});
}

}  // namespace leviskull::standprobe
