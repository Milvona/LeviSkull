#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace leviskull::native {

struct OutboundWire {
    std::size_t      header_size;
    unsigned         recipient;
    unsigned         sender;
    std::string_view body;
};

// Protocol 2225: low 10 bits are the packet ID; recipient and sender use two bits each.
// `_sendInternal` receives exactly one uncompressed frame, not a RakNet batch.
[[nodiscard]] constexpr std::optional<OutboundWire> outboundWire(std::string_view frame, unsigned id) {
    if (id > 0x3ff || frame.empty()) {
        return std::nullopt;
    }
    const auto  first  = static_cast<std::uint8_t>(frame.front());
    unsigned    header = first & 0x7f;
    std::size_t size   = 1;
    if (first >= 0x80) {
        if (frame.size() < 2) {
            return std::nullopt;
        }
        const auto next = static_cast<std::uint8_t>(frame[1]);
        if (!next || next >= 0x80) {
            return std::nullopt;
        }
        size = 2;
        header |= static_cast<unsigned>(next) << 7;
    }
    if ((header & 0x3ff) != id) {
        return std::nullopt;
    }
    return OutboundWire{size, (header >> 10) & 3, (header >> 12) & 3, frame.substr(size)};
}

[[nodiscard]] inline std::string primaryOutbound(unsigned id, std::string_view body) {
    std::string frame;
    frame.reserve(body.size() + 2);
    if (id >= 128) {
        frame.push_back(static_cast<char>((id & 127) | 128));
    }
    frame.push_back(static_cast<char>(id >= 128 ? id >> 7 : id));
    frame.append(body);
    return frame;
}

} // namespace leviskull::native
