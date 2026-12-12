#pragma once

#include "world/Head.h"

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace leviskull {
namespace protocol {
enum class PacketId : int;
}

inline constexpr std::string_view kUntrustedAvatarTail{"\0\0\x05"
                                                       "false\0",
                                                       9};
inline constexpr std::size_t      kMaxStoredPersona = 4 * 1024 * 1024 + 256;

struct AppearanceView {
    ActorUuid        source;
    std::string_view skin_id;
    std::string_view before_full_id;
    std::string_view full_id;
    std::string_view after_full_id;
    bool             persona;
};

struct AvatarAppearance {
    std::string skin_id;
    std::string before_full_id;
    std::string full_id;
    std::string after_full_id;
    bool        persona;
};

struct PersonaSnapshot {
    std::string wire;
    // No extra string when the original is safe for both rendering paths.
    std::optional<std::string> without_cape;

    [[nodiscard]] const std::string& animated() const noexcept { return without_cape ? *without_cape : wire; }
};

// The bytes between the two IDs (including textures and geometry) never change
// when filtering a cape. Keep only the other form's prefix and suffix until used.
struct PersonaPatch {
    std::string edges;
    std::size_t prefix;
    std::size_t offset;
    std::size_t length;

    [[nodiscard]] std::string apply(std::string_view source) const;
};

struct PersonaProjection {
    std::string                   wire;
    std::unique_ptr<PersonaPatch> alternate;
};

// Returned views borrow the packet. No identity or trust data is retained in a preview.
[[nodiscard]] std::optional<std::vector<AppearanceView>> readAppearances(protocol::PacketId id,
                                                                         std::string_view   payload);
[[nodiscard]] std::optional<AppearanceView>              readPlayerAppearance(std::string_view payload);
[[nodiscard]] AvatarAppearance                           previewAppearance(const AppearanceView& source);
[[nodiscard]] std::string avatarSkinId(std::string_view before, std::string_view after, bool persona);
[[nodiscard]] bool        validStoredPersona(std::string_view key, std::string_view wire);
[[nodiscard]] std::optional<PersonaProjection> projectPersona(std::string_view key, std::string_view wire, bool masked);
[[nodiscard]] std::optional<PersonaSnapshot>   readStoredPersona(std::string_view key, std::string_view wire);

} // namespace leviskull
