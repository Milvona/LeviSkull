#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace leviskull {

inline constexpr std::string_view kSkinTag = "LeviSkull";

enum class SkinKind {
    Classic,
    Persona,
    Model
};

[[nodiscard]] constexpr std::string_view skinPrefix(SkinKind kind) noexcept
{
    switch (kind) {
    case SkinKind::Classic:
        return "lsk1:c:";
    case SkinKind::Persona:
        return "lsk1:p:";
    case SkinKind::Model:
        return "lsk1:m:";
    }
    return {};
}

[[nodiscard]] constexpr std::optional<SkinKind> skinKind(std::string_view key) noexcept
{
    if (key.size() != 7 + 64 || !key.starts_with("lsk1:") || key[6] != ':' ||
        key.substr(7).find_first_not_of("0123456789abcdef") != std::string_view::npos) {
        return {};
    }
    switch (key[5]) {
    case 'c':
        return SkinKind::Classic;
    case 'p':
        return SkinKind::Persona;
    case 'm':
        return SkinKind::Model;
    default:
        return {};
    }
}

[[nodiscard]] constexpr bool canAnimateSkin(std::string_view key) noexcept
{
    const auto kind = skinKind(key);
    return kind && *kind != SkinKind::Model;
}

}  // namespace leviskull
