#pragma once

#include "SkinKey.h"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace leviskull {

struct ClassicSkin {
    std::string rgba;
    bool        slim = false;
};

// Synchronous borrow only. The native skin may be replaced at the next game callback.
struct ClassicSkinView {
    std::string_view rgba;
    bool             slim;
};

struct Texture {
    std::string key;
    ClassicSkin skin;
};

[[nodiscard]] int                    textureWidth(std::size_t byte_count) noexcept;
[[nodiscard]] std::string            classicSkinKey(std::string_view rgba, bool slim);
[[nodiscard]] std::optional<Texture> makeTexture(std::string rgba, bool slim);
[[nodiscard]] std::optional<ClassicSkinView>
inspectTexture(std::string_view rgba, int width, int height, int depth, bool slim);
[[nodiscard]] std::optional<Texture>
captureTexture(std::string_view rgba, int width, int height, int depth, bool slim = false);

} // namespace leviskull
