#include "appearance/SkinKey.h"
#include "world/Head.h"

#include <Windows.h>
#include <bcrypt.h>

#include <limits>
#include <memory>
#include <stdexcept>
#include <utility>

namespace leviskull {
namespace {

constexpr std::size_t kDigestSize = 32;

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
    if (bytes.size() > std::numeric_limits<ULONG>::max()
        || BCryptHash(BCRYPT_SHA256_ALG_HANDLE,
                      nullptr,
                      0,
                      reinterpret_cast<PUCHAR>(const_cast<char*>(bytes.data())),
                      static_cast<ULONG>(bytes.size()),
                      digest.data(),
                      static_cast<ULONG>(digest.size()))
               < 0) {
        throw std::runtime_error("SHA-256 failed");
    }

    return hexDigest(digest);
}

std::string sha256(std::span<const std::string_view> slices) {
    std::array<unsigned char, kDigestSize> digest{};
    BCRYPT_HASH_HANDLE                     handle = nullptr;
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
    return hexDigest(digest);
}

ActorUuid randomActorUuid() {
    ActorUuid uuid{};
    if (BCryptGenRandom(nullptr, uuid.data(), static_cast<ULONG>(uuid.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) {
        throw std::runtime_error("Actor UUID random generation failed");
    }
    uuid[6] = static_cast<std::uint8_t>((uuid[6] & 0x0fU) | 0x40U);
    uuid[8] = static_cast<std::uint8_t>((uuid[8] & 0x3fU) | 0x80U);
    return uuid;
}

} // namespace leviskull
