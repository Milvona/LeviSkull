#pragma once

#include "appearance/Appearance.h"

#include <cstddef>
#include <string>

namespace leviskull::test {

inline AvatarAppearance personaFixture(std::size_t bytes, bool cape = true, char fill = 'p') {
    AvatarAppearance appearance{};
    appearance.persona = true;
    auto& before       = appearance.before_full_id;
    before.append(20, '\0'); // Empty patch, skin, animations and cape image.
    auto size = bytes;
    while (size >= 128) {
        before.push_back(static_cast<char>((size & 127) | 128));
        size >>= 7;
    }
    before.push_back(static_cast<char>(size));
    before.append(bytes, fill); // Geometry blob shared by both rendering modes.
    before.append(3, '\0');     // Engine version, animation and cape ID.

    auto& after = appearance.after_full_id;
    after.append(5, '\0'); // Arm size and color.
    after.push_back(cape ? 2 : 1);
    const auto piece = [&](char type) {
        after.push_back('\0'); // Empty piece ID
        after.push_back(type);
        after.append(21, '\0'); // Remaining LE32, pack UUID, default flag and product ID.
    };
    if (cape) {
        piece(25);
    }
    piece(14);
    after.append("\0\x01\x01\0", 4); // No tints, premium, Persona, no classic cape.
    return appearance;
}

} // namespace leviskull::test
