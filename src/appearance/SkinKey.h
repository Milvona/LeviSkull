#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace leviskull {

[[nodiscard]] std::string sha256(std::string_view bytes);
[[nodiscard]] std::string sha256(std::span<const std::string_view> slices);

inline constexpr std::string_view kSkinTag     = "LeviSkull";
inline constexpr std::size_t      kSkinKeySize = 7 + 64;

enum class SkinKind { Classic, Persona, Model };

[[nodiscard]] constexpr std::string_view skinPrefix(SkinKind kind) noexcept {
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

[[nodiscard]] constexpr std::optional<SkinKind> skinKind(std::string_view key) noexcept {
    if (key.size() != kSkinKeySize || !key.starts_with("lsk1:") || key[6] != ':'
        || key.substr(7).find_first_not_of("0123456789abcdef") != std::string_view::npos) {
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

[[nodiscard]] constexpr bool canAnimateSkin(std::string_view key) noexcept {
    const auto kind = skinKind(key);
    return kind && *kind != SkinKind::Model;
}

// A validated view for synchronous operations; the underlying bytes must stay unchanged.
class SkinKeyView {
public:
    [[nodiscard]] static constexpr std::optional<SkinKeyView> parse(std::string_view key) noexcept;

    [[nodiscard]] constexpr std::string_view text() const noexcept { return mText; }
    [[nodiscard]] constexpr SkinKind         kind() const noexcept { return mKind; }

private:
    constexpr SkinKeyView(std::string_view text, SkinKind kind) noexcept : mText(text), mKind(kind) {}

    std::string_view mText;
    SkinKind         mKind;
};

constexpr std::optional<SkinKeyView> SkinKeyView::parse(std::string_view key) noexcept {
    if (const auto kind = skinKind(key)) {
        return SkinKeyView{key, *kind};
    }
    return std::nullopt;
}

} // namespace leviskull
