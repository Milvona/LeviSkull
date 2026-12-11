#include "Head.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <stdexcept>
#include <utility>

#ifdef _WIN32
#include <Windows.h>
#include <bcrypt.h>
#else
#include <openssl/evp.h>
#include <openssl/rand.h>
#endif

namespace leviskull {
namespace {

constexpr std::size_t kChannels      = 4;
constexpr int         kStandardWidth = 64;
constexpr int         kHdWidth       = 128;
constexpr std::size_t kDigestSize    = 32;

std::string hexDigest(const std::array<unsigned char, kDigestSize>& digest) {
    constexpr std::string_view digits = "0123456789abcdef";
    std::string                hex;
    hex.reserve(digest.size() * 2);
    for (const auto byte : digest) {
        hex.push_back(digits[byte >> 4]);
        hex.push_back(digits[byte & 0x0f]);
    }
    return hex;
}

} // namespace

std::string sha256(std::string_view bytes) {
    std::array<unsigned char, kDigestSize> digest{};
#ifdef _WIN32
    if (bytes.size() > std::numeric_limits<ULONG>::max()
        || BCryptHash(BCRYPT_SHA256_ALG_HANDLE,
                      nullptr,
                      0,
                      reinterpret_cast<PUCHAR>(const_cast<char*>(bytes.data())),
                      static_cast<ULONG>(bytes.size()),
                      digest.data(),
                      static_cast<ULONG>(digest.size()))
               < 0) {
#else
    if (EVP_Digest(bytes.data(), bytes.size(), digest.data(), nullptr, EVP_sha256(), nullptr) != 1) {
#endif
        throw std::runtime_error("SHA-256 failed");
    }

    return hexDigest(digest);
}

std::string sha256(std::span<const std::string_view> slices) {
    std::array<unsigned char, kDigestSize> digest{};
#ifdef _WIN32
    BCRYPT_HASH_HANDLE handle = nullptr;
    if (BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &handle, nullptr, 0, nullptr, 0, 0) < 0) {
        throw std::runtime_error("SHA-256 initialization failed");
    }
    const std::unique_ptr<void, decltype(&BCryptDestroyHash)> hash(handle, BCryptDestroyHash);
    for (const auto bytes : slices) {
        if (bytes.empty()) {
            continue;
        }
        if (bytes.size() > std::numeric_limits<ULONG>::max()
            || BCryptHashData(hash.get(),
                              reinterpret_cast<PUCHAR>(const_cast<char*>(bytes.data())),
                              static_cast<ULONG>(bytes.size()),
                              0)
                   < 0) {
            throw std::runtime_error("SHA-256 update failed");
        }
    }
    if (BCryptFinishHash(hash.get(), digest.data(), static_cast<ULONG>(digest.size()), 0) < 0) {
        throw std::runtime_error("SHA-256 finalization failed");
    }
#else
    const std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> hash(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!hash || EVP_DigestInit_ex(hash.get(), EVP_sha256(), nullptr) != 1) {
        throw std::runtime_error("SHA-256 initialization failed");
    }
    for (const auto bytes : slices) {
        if (!bytes.empty() && EVP_DigestUpdate(hash.get(), bytes.data(), bytes.size()) != 1) {
            throw std::runtime_error("SHA-256 update failed");
        }
    }
    if (EVP_DigestFinal_ex(hash.get(), digest.data(), nullptr) != 1) {
        throw std::runtime_error("SHA-256 finalization failed");
    }
#endif
    return hexDigest(digest);
}

Facing headFacing(const float player_yaw, const int dx, const int dz) {
    if (dx == 0 && (dz == 1 || dz == -1)) {
        return {dz == 1 ? 0.0F : 180.0F, dx, dz};
    }
    if (dz == 0 && (dx == 1 || dx == -1)) {
        return {dx == 1 ? 270.0F : 90.0F, dx, dz};
    }
    constexpr float step    = 22.5F;
    const float     snapped = std::floor(player_yaw / step + 0.5F) * step + 180.0F;
    const float     wrapped = std::fmod(snapped, 360.0F);
    return {wrapped < 0.0F ? wrapped + 360.0F : wrapped, 0, 0};
}

Point modelPosition(const BlockPos pos, const Facing facing) {
    constexpr float center     = 0.5F;
    constexpr float wall_inset = 0.24F;
    constexpr float wall_lift  = 0.25F;
    // AddPlayer uses the model origin here. The eye offset belongs to MovePlayer.
    constexpr float floor_inset  = 0.01F;
    const bool      wall_mounted = facing.dx != 0 || facing.dz != 0;
    return {
        static_cast<float>(pos.x) + center - wall_inset * static_cast<float>(facing.dx),
        static_cast<float>(pos.y) - floor_inset + (wall_mounted ? wall_lift : 0.0F),
        static_cast<float>(pos.z) + center - wall_inset * static_cast<float>(facing.dz),
    };
}

Point personaPosition(BlockPos pos, Facing facing) {
    auto origin = modelPosition(pos, facing);
    // The pack aligns the visible head. Do not sink the actor into the support block's darkness.
    origin.y = std::max(origin.y, static_cast<float>(pos.y) + 1.0F / 64.0F);
    return origin;
}

Point animatedPersonaPosition(BlockPos pos, Facing facing) {
    constexpr float wall_inset = 0.25F;
    constexpr float wall_lift  = 15.0F / 64.0F;
    const bool      wall       = facing.dx != 0 || facing.dz != 0;
    return {static_cast<float>(pos.x) + 0.5F - wall_inset * static_cast<float>(facing.dx),
            static_cast<float>(pos.y) + (wall ? wall_lift : 0.0F),
            static_cast<float>(pos.z) + 0.5F - wall_inset * static_cast<float>(facing.dz)};
}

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

std::optional<Texture> captureTexture(std::string_view rgba, int width, int height, int depth, bool slim) {
    const auto pixels_width = textureWidth(rgba.size());
    if (!pixels_width || depth != kChannels || width != pixels_width || height != pixels_width) {
        return std::nullopt;
    }
    return makeTexture(std::string(rgba), slim);
}

ActorUuid randomActorUuid() {
    ActorUuid uuid{};
#ifdef _WIN32
    if (BCryptGenRandom(nullptr, uuid.data(), static_cast<ULONG>(uuid.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) {
#else
    if (RAND_bytes(uuid.data(), static_cast<int>(uuid.size())) != 1) {
#endif
        throw std::runtime_error("Actor UUID random generation failed");
    }
    uuid[6] = static_cast<std::uint8_t>((uuid[6] & 0x0fU) | 0x40U);
    uuid[8] = static_cast<std::uint8_t>((uuid[8] & 0x3fU) | 0x80U);
    return uuid;
}

} // namespace leviskull
