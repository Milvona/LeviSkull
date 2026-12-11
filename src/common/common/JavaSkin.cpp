#include "JavaSkin.h"

#include "RemoteIo.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <utility>

namespace leviskull {
namespace {

using Json = nlohmann::json;

constexpr std::size_t      kJsonLimit   = 16 * 1024;
constexpr std::size_t      kPngLimit    = 128 * 1024;
constexpr std::string_view kTexturePath = "textures.minecraft.net/texture/";

bool isLetter(char ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
}

bool isDigit(char ch) {
    return ch >= '0' && ch <= '9';
}

char lowerAscii(char ch) {
    return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch + ('a' - 'A')) : ch;
}

bool isHex(std::string_view value) {
    return std::ranges::all_of(value,
                               [](char ch) { return isDigit(ch) || (lowerAscii(ch) >= 'a' && lowerAscii(ch) <= 'f'); });
}

std::optional<std::string> parseTextureHash(std::string_view value, bool allow_bare) {
    const std::size_t scheme = value.starts_with("https://") ? 8 : value.starts_with("http://") ? 7 : 0;
    if (scheme != 0) {
        value.remove_prefix(scheme);
        if (!value.starts_with(kTexturePath)) {
            return std::nullopt;
        }
        value.remove_prefix(kTexturePath.size());
    } else if (!allow_bare) {
        return std::nullopt;
    }
    if (value.size() < 32 || value.size() > 64 || !isHex(value)) {
        return std::nullopt;
    }
    std::string normalized(value);
    std::ranges::transform(normalized, normalized.begin(), lowerAscii);
    return normalized;
}

std::string_view stringField(const Json& json, std::string_view key) {
    const auto entry = json.find(key);
    if (entry != json.end() && entry->is_string()) {
        return entry->get_ref<const std::string&>();
    }
    return {};
}

std::string decodeBase64(std::string_view encoded) {
    if (encoded.empty() || encoded.size() > kJsonLimit || encoded.size() % 4 != 0) {
        return {};
    }
    if (encoded.ends_with('=')) {
        encoded.remove_suffix(encoded.ends_with("==") ? 2 : 1);
    }
    constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string                decoded;
    decoded.reserve(encoded.size() * 6 / 8);
    unsigned accumulator = 0, bits = 0;
    for (const auto c : encoded) {
        const auto digit = alphabet.find(c);
        if (digit == alphabet.npos) {
            return {};
        }
        accumulator = (accumulator << 6) | static_cast<unsigned>(digit);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            decoded.push_back(static_cast<char>((accumulator >> bits) & 0xffU));
        }
    }
    if ((accumulator & ((1U << bits) - 1)) != 0) {
        return {};
    }
    return decoded;
}

bool missing(const HttpReply& reply) {
    return reply.status == 204 || reply.status == 404;
}

} // namespace

std::optional<JavaKey> makeJavaKey(JavaSource source, std::string_view value) {
    if (source == JavaSource::Texture) {
        auto hash = parseTextureHash(value, true);
        if (!hash) {
            return std::nullopt;
        }
        return JavaKey{source, std::move(*hash)};
    }
    if (value.empty() || value.size() > 16
        || !std::ranges::all_of(value, [](char ch) { return isLetter(ch) || isDigit(ch) || ch == '_'; })) {
        return std::nullopt;
    }
    std::string name(value);
    std::ranges::transform(name, name.begin(), lowerAscii);
    return JavaKey{source, std::move(name)};
}

std::optional<JavaProfileSkin> javaProfileTexture(std::string_view json) {
    const auto profile    = Json::parse(json, nullptr, false);
    const auto properties = profile.find("properties");
    if (properties == profile.end() || !properties->is_array()) {
        return std::nullopt;
    }
    for (const auto& property : *properties) {
        if (stringField(property, "name") != "textures") {
            continue;
        }
        const auto payload  = Json::parse(decodeBase64(stringField(property, "value")), nullptr, false);
        const auto textures = payload.find("textures");
        if (textures != payload.end()) {
            const auto skin = textures->find("SKIN");
            if (skin != textures->end()) {
                if (auto hash = parseTextureHash(stringField(*skin, "url"), false)) {
                    const auto metadata = skin->find("metadata");
                    const bool slim     = metadata != skin->end() && stringField(*metadata, "model") == "slim";
                    return JavaProfileSkin{std::move(*hash), slim};
                }
            }
        }
        break;
    }
    return std::nullopt;
}

std::optional<Texture> decodeJavaSkin(std::string_view png, bool slim) {
    if (png.size() > kPngLimit) {
        return std::nullopt;
    }
    auto image = decodePng(png, 64, true);
    if (!image) {
        return std::nullopt;
    }
    return makeTexture(std::move(image->rgba), slim);
}

JavaResult loadJavaSkin(const JavaKey& key, std::stop_token stop) {
    const auto normalized = makeJavaKey(key.source, key.value);
    if (!normalized) {
        return JavaError::Unavailable;
    }

    const Https http(stop);
    std::string name;
    auto        hash = normalized->value;
    bool        slim = false;
    if (key.source == JavaSource::Player) {
        const auto lookup =
            http.get("api.minecraftservices.com", "/minecraft/profile/lookup/name/" + normalized->value, kJsonLimit);
        if (missing(lookup)) {
            return JavaError::UnknownPlayer;
        }
        if (lookup.status != 200) {
            return JavaError::Unavailable;
        }
        const auto profile   = Json::parse(lookup.body, nullptr, false);
        const auto id        = stringField(profile, "id");
        name                 = stringField(profile, "name");
        const auto canonical = makeJavaKey(JavaSource::Player, name);
        if (id.size() != 32 || !isHex(id) || canonical != normalized) {
            return JavaError::Unavailable;
        }
        const auto session =
            http.get("sessionserver.mojang.com", "/session/minecraft/profile/" + std::string(id), kJsonLimit);
        if (session.status != 200) {
            return missing(session) ? JavaError::UnknownPlayer : JavaError::Unavailable;
        }
        auto skin = javaProfileTexture(session.body);
        if (!skin) {
            return JavaError::NoSkin;
        }
        hash = std::move(skin->hash);
        slim = skin->slim;
    }

    const auto image = http.get("textures.minecraft.net", "/texture/" + hash, kPngLimit);
    if (missing(image)) {
        return JavaError::MissingTexture;
    }
    if (image.status != 200 || stop.stop_requested()) {
        return JavaError::Unavailable;
    }
    auto skin = decodeJavaSkin(image.body, slim);
    return skin ? JavaResult{JavaSkin{std::move(name), std::move(*skin)}} : JavaError::InvalidTexture;
}

} // namespace leviskull
