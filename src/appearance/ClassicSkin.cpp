#include "ClassicSkin.h"

#include <array>
#include <utility>

namespace leviskull {

static constexpr std::size_t kChannels      = 4;
static constexpr int         kStandardWidth = 64;
static constexpr int         kHdWidth       = 128;

int textureWidth(const std::size_t byte_count) noexcept {
    switch (byte_count) {
    case kStandardWidth * kStandardWidth * kChannels:
        return kStandardWidth;
    case kHdWidth * kHdWidth * kChannels:
        return kHdWidth;
    default:
        return 0;
    }
}

std::string classicSkinKey(std::string_view rgba, bool slim) {
    const char arms = slim ? 1 : 0;
    return std::string(skinPrefix(SkinKind::Classic)) + sha256(std::array{std::string_view{&arms, 1}, rgba});
}

std::optional<Texture> makeTexture(std::string rgba, bool slim) {
    if (!textureWidth(rgba.size())) {
        return std::nullopt;
    }
    auto key = classicSkinKey(rgba, slim);
    return Texture{std::move(key), {std::move(rgba), slim}};
}

std::optional<ClassicSkinView> inspectTexture(std::string_view rgba, int width, int height, int depth, bool slim) {
    const auto pixels_width = textureWidth(rgba.size());
    if (!pixels_width || depth != kChannels || width != pixels_width || height != pixels_width) {
        return std::nullopt;
    }
    return ClassicSkinView{rgba, slim};
}

std::optional<Texture> captureTexture(std::string_view rgba, int width, int height, int depth, bool slim) {
    if (!inspectTexture(rgba, width, height, depth, slim)) {
        return std::nullopt;
    }
    return makeTexture(std::string(rgba), slim);
}

} // namespace leviskull
