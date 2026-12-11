#include "remote_io.h"

#include <utility>

namespace leviskull {
namespace {

int pngDimension(std::string_view bytes, int limit)
{
    unsigned result = 0;
    for (const auto byte : bytes) {
        result = (result << 8) | static_cast<unsigned char>(byte);
    }
    return result <= static_cast<unsigned>(limit) ? static_cast<int>(result) : 0;
}

}  // namespace

bool Https::active() const
{
    return !stop_.stop_requested() && std::chrono::steady_clock::now() < deadline_;
}

std::optional<RgbaImage> decodePng(std::string_view png, int limit, bool require_exact_square)
{
    constexpr std::string_view header("\x89PNG\r\n\x1a\n\0\0\0\rIHDR", 16);
    if (limit <= 0 || png.size() < 33 || png.size() > 1024 * 1024 || !png.starts_with(header)) {
        return std::nullopt;
    }
    const auto width = pngDimension(png.substr(16, 4), limit);
    const auto height = pngDimension(png.substr(20, 4), limit);
    if (width == 0 || height == 0 || (require_exact_square && (width != limit || height != limit))) {
        return std::nullopt;
    }
    if (auto rgba = detail::decodePngPixels(png, width, height)) {
        return RgbaImage{width, height, std::move(*rgba)};
    }
    return std::nullopt;
}

}  // namespace leviskull
