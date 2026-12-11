#include "BedrockLookup.h"

#include "RemoteIo.h"

#include <nlohmann/json.hpp>

#include <bit>
#include <charconv>
#include <cstdint>

namespace leviskull {
namespace {

using Json = nlohmann::json;
using namespace std::chrono_literals;
constexpr unsigned long kLookupLimit = 4096;

bool asciiAlnum(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

} // namespace

std::optional<std::string> bedrockGamertag(std::string_view value) {
    constexpr std::size_t max_scalars = 24; // Includes a possible modern #suffix.
    if (value.empty() || value.size() > 4 * max_scalars || value.front() == ' ' || value.back() == ' ') {
        return std::nullopt;
    }
    const auto suffix = value.find('#');
    if (suffix == 0
        || (suffix != std::string_view::npos
            && (suffix + 1 == value.size() || value.find_first_not_of("0123456789", suffix + 1) != value.npos))) {
        return std::nullopt;
    }
    auto tail = value;
    for (std::size_t count = 0; !tail.empty(); ++count) {
        const auto first  = static_cast<unsigned char>(tail.front());
        const auto prefix = static_cast<std::size_t>(std::countl_one(first));
        if (count == max_scalars || prefix == 1 || prefix > 4 || prefix > tail.size()) {
            return std::nullopt;
        }
        std::uint32_t c = first;
        if (prefix != 0) {
            c &= 0x7fU >> prefix;
            for (std::size_t i = 1; i < prefix; ++i) {
                const auto byte = static_cast<unsigned char>(tail[i]);
                if ((byte & 0xc0U) != 0x80U) {
                    return std::nullopt;
                }
                c = (c << 6) | (byte & 0x3fU);
            }
            constexpr std::uint32_t minimum[]{0x80, 0x800, 0x10000};
            if (c < minimum[prefix - 2] || (c >= 0xd800 && c <= 0xdfff) || c > 0x10ffff) {
                return std::nullopt;
            }
        }
        if ((c < 128 && !asciiAlnum(static_cast<unsigned char>(c)) && c != ' ' && c != '#') || (c >= 0x7f && c <= 0x9f)
            || c == 0xa7 || c == 0x2028 || c == 0x2029) {
            return std::nullopt;
        }
        tail.remove_prefix(prefix == 0 ? 1 : prefix);
    }

    std::string normalized(value);
    for (auto& c : normalized) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c + ('a' - 'A'));
        }
    }
    return normalized;
}

std::string encodeGamertag(std::string_view value) {
    constexpr std::string_view hex = "0123456789ABCDEF";
    std::string                result;
    result.reserve(3 * value.size());
    for (const unsigned char c : value) {
        if (asciiAlnum(c)) {
            result.push_back(static_cast<char>(c));
        } else {
            result.push_back('%');
            result.push_back(hex[c >> 4]);
            result.push_back(hex[c & 0x0f]);
        }
    }
    return result;
}

XuidLookup readXuid(unsigned long status, std::string_view response) {
    if (status == 400) {
        return BedrockError::InvalidGamertag;
    }
    if (status == 204 || status == 404) {
        return BedrockError::UnknownGamertag;
    }
    if (status != 200 || response.size() > kLookupLimit) {
        return BedrockError::ResolverUnavailable;
    }
    const auto doc = Json::parse(response, nullptr, false);
    if (!doc.is_object()) {
        return BedrockError::ResolverUnavailable;
    }
    const auto id = doc.find("xuid");
    if ((id == doc.end() && doc.empty()) || (id != doc.end() && id->is_null())) {
        return BedrockError::UnknownGamertag;
    }
    if (id == doc.end()) {
        return BedrockError::ResolverUnavailable;
    }

    std::uint64_t value = 0;
    if (id->is_number_unsigned()) {
        value = id->get<std::uint64_t>();
    } else if (id->is_number_integer() && id->get<std::int64_t>() > 0) {
        value = static_cast<std::uint64_t>(id->get<std::int64_t>());
    } else if (id->is_string()) {
        const auto& text   = id->get_ref<const std::string&>();
        const auto  end    = text.data() + text.size();
        const auto  parsed = std::from_chars(text.data(), end, value);
        if (parsed.ec != std::errc{} || parsed.ptr != end) {
            value = 0;
        }
    }
    if (value == 0) {
        return BedrockError::ResolverUnavailable;
    }
    return std::to_string(value);
}

BedrockResult loadBedrockHead(const std::string& gamertag, std::stop_token stop) {
    const auto key = bedrockGamertag(gamertag);
    if (!key) {
        return BedrockError::InvalidGamertag;
    }
    const Https http(stop, 20s);
    const auto  segment = encodeGamertag(*key);
    const auto  lookup  = http.get("api.geysermc.org", "/v2/xbox/xuid/" + segment, kLookupLimit, 3500);
    const auto  id      = readXuid(lookup.status, lookup.body);
    if (const auto* error = std::get_if<BedrockError>(&id)) {
        return *error;
    }
    const auto& value = std::get<std::string>(id);
    const auto  model = http.get("persona.franchise.minecraft-services.net",
                                 "/api/v1/profile/xuid/" + value + "/image/ModelBinary",
                                 kMaxBedrockGlb,
                                 13000);
    if (model.status == 404 || model.status == 204) {
        return BedrockError::NoModel;
    }
    if (model.status != 200 || stop.stop_requested()) {
        return BedrockError::ModelUnavailable;
    }
    if (auto head = decodeBedrockGlb(model.body)) {
        return std::move(*head);
    }
    return BedrockError::UnsupportedModel;
}

} // namespace leviskull
