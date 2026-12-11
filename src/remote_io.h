#pragma once

#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>

namespace leviskull {

struct HttpReply {
    unsigned long status = 0;
    std::string body;
};

class Https {
  public:
    explicit Https(std::stop_token stop, std::chrono::seconds budget = std::chrono::seconds(10));
    [[nodiscard]] HttpReply get(std::string_view host, std::string_view path, std::size_t limit,
                                int receive_ms = 2500) const;

  private:
    struct Close {
        void operator()(void *handle) const noexcept;
    };

    [[nodiscard]] bool active() const;
    std::stop_token stop_;
    std::chrono::steady_clock::time_point deadline_;
    std::unique_ptr<void, Close> session_;
};

struct RgbaImage {
    int width;
    int height;
    std::string rgba;
};

namespace detail {
[[nodiscard]] std::optional<std::string> decodePngPixels(std::string_view png, int width, int height);
}

[[nodiscard]] std::optional<RgbaImage> decodePng(std::string_view png, int max_dimension,
                                                 bool require_exact_square = false);

}  // namespace leviskull
