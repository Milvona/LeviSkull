#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace leviskull::standprobe {

enum Packet : int {
    AddActor          = 13,
    RemoveActor       = 14,
    MoveActorAbsolute = 18,
    LevelEvent        = 25,
    ActorEvent        = 27,
    MobArmorEquipment = 32,
    SetActorData      = 39,
    ChangeDimension   = 61,
    MoveActorDelta    = 111,
    AnimateEntity     = 158,
};

[[nodiscard]] bool observes(int packet) noexcept;
[[nodiscard]] bool validRuntimePrefix(std::string_view payload) noexcept;

struct Root {
    std::array<float, 3> position;
    float                pitch;
    float                yaw;
    float                head_yaw;
    float                body_yaw;
};

struct MotionUpdate {
    std::array<std::optional<float>, 3> position{};
    std::optional<float>                pitch, yaw, head_yaw;
    std::optional<std::uint64_t>        interpolation_ticks;
    bool                                delta            = false;
    bool                                on_ground        = false;
    bool                                teleport         = false;
    bool                                force_move       = false;
    bool                                force_local      = false;
    bool                                force_completion = false;
};

struct HurtCue {
    std::uint8_t type;
    std::int32_t data;
};

enum class AnimationKind { Preset, Wiggle, HeavyCore, Other };
struct AnimationRequest {
    AnimationKind               kind = AnimationKind::Other;
    std::optional<std::int32_t> pose;
    bool                        has_stop_expression = false;
};

struct Metadata {
    std::optional<std::int32_t> pose;
    std::optional<float>        scale;
    std::optional<std::int32_t> hurt{};
};

struct StandSample {
    std::int64_t                unique;
    std::optional<Root>         root;
    Metadata                    metadata;
    std::optional<MotionUpdate> motion{};
    std::uint64_t               motion_sequence = 0;
    std::uint64_t               hurt_sequence   = 0;
};

enum class SkinTag { Absent, String, WrongType, Unreadable };

struct HeadSlot {
    std::int16_t  item_id;
    std::uint16_t count;
    SkinTag       tag       = SkinTag::Absent;
    std::size_t   tag_bytes = 0; // Never retain the tag value.
};

struct EquipmentOverlay {
    std::string key;
    std::string original;
    std::string hidden_head;
};

[[nodiscard]] std::optional<EquipmentOverlay> readEquipmentOverlay(std::string_view payload);

enum class EventKind { Spawn, Data, Head, Move, Cue, HitSound, Animation, Remove, Reset };

struct Event {
    EventKind                           kind;
    std::uint64_t                       tick;
    std::uint64_t                       sequence;
    std::uint64_t                       runtime      = 0;
    std::int64_t                        unique       = 0;
    bool                                before_spawn = false;
    std::optional<Root>                 root{};
    std::optional<Metadata>             metadata{};
    std::optional<HeadSlot>             head{};
    std::optional<std::uint64_t>        wire_tick{};
    std::optional<MotionUpdate>         motion{};
    std::optional<HurtCue>              cue{};
    std::optional<AnimationRequest>     animation{};
    std::optional<std::array<float, 3>> hit_sound{};
    std::optional<EquipmentOverlay>     equipment{}; // Rendering only. Never logged.
};

struct Stats {
    std::uint64_t spawns             = 0;
    std::uint64_t data               = 0;
    std::uint64_t equipment          = 0;
    std::uint64_t removals           = 0;
    std::uint64_t absolute_moves     = 0;
    std::uint64_t delta_moves        = 0;
    std::uint64_t bad_moves          = 0;
    std::uint64_t hurt_cues          = 0;
    std::uint64_t animation_requests = 0;
    std::uint64_t unknown_animations = 0;
    std::uint16_t pose_mask          = 0;
    std::uint64_t dropped            = 0;
    std::size_t   visible            = 0;
};

enum class TraceMode { Capture, CaptureWithOverlay, Render };

struct MoveObservation {
    bool               seen            = false; // An untracked runtime never keeps a recipient session alive.
    std::uint64_t      runtime         = 0;
    const StandSample* sample          = nullptr; // Borrowed until the next observation of this trace.
    bool               rotationChanged = false;   // Passenger follows carrier position without a rider packet.
};

// One observer's outbound stream. A missing field is different from an explicit zero or an unreadable packet.
class Trace {
public:
    Trace() = default;
    explicit Trace(TraceMode mode) : mMode(mode) {}
    void                                     feed(int packet, std::string_view payload);
    [[nodiscard]] MoveObservation            move(bool delta, std::string_view payload);
    void                                     nextTick() { advanceTo(mTick + 1); }
    void                                     advanceTo(std::uint64_t tick);
    [[nodiscard]] std::uint64_t              nextExpiry() const noexcept;
    void                                     resetView();
    [[nodiscard]] Stats                      stats() const;
    [[nodiscard]] const StandSample*         find(std::uint64_t runtime) const noexcept;
    [[nodiscard]] std::optional<StandSample> sample(std::uint64_t runtime) const;
    [[nodiscard]] std::span<Event>           events() noexcept { return mRecords; }
    void                                     discardEvents() noexcept { mRecords.clear(); }
    [[nodiscard]] std::vector<Event>         take();

private:
    [[nodiscard]] bool capturesDiagnostics() const noexcept { return mMode != TraceMode::Render; }
    void               noteDrop() noexcept;
    void               count(const Event& event);
    void               emit(Event event);
    void               route(Event event);
    void               spawn(std::string_view payload);
    void               remove(std::int64_t unique);
    void               animationRequests(std::string_view payload);

    std::map<std::uint64_t, StandSample> mVisible;
    std::vector<Event>                   mEarly, mRecords;
    Stats                                mStats;
    std::uint64_t                        mTick = 0, mSequence = 0;
    TraceMode                            mMode = TraceMode::Capture;
};

} // namespace leviskull::standprobe
