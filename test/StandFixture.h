#pragma once

#include "appearance/SkinKey.h"
#include "display/StandProbe.h"

#include <bit>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace leviskull::tests::stand {

using standprobe::SkinTag;

struct Wire {
    std::string bytes;

    void byte(unsigned v) { bytes.push_back(std::bit_cast<char>(static_cast<std::uint8_t>(v))); }
    void little(std::uint32_t v, unsigned width) {
        for (unsigned i = 0; i < width; ++i, v >>= 8) {
            byte(v & 0xff);
        }
    }
    void uvar(std::uint64_t v) {
        while (v > 0x7f) {
            byte(static_cast<unsigned>(v & 0x7f) | 0x80);
            v >>= 7;
        }
        byte(static_cast<unsigned>(v));
    }
    void svar(std::int64_t v) { uvar((static_cast<std::uint64_t>(v) << 1) ^ (v < 0 ? ~std::uint64_t{0} : 0)); }
    void data(std::string_view v) {
        uvar(v.size());
        bytes.append(v);
    }
    void text16(std::string_view v) {
        little(static_cast<std::uint32_t>(v.size()), 2);
        bytes.append(v);
    }
    void real(float v) { little(std::bit_cast<std::uint32_t>(v), 4); }
    void meta(unsigned key, unsigned variant) {
        uvar(key);
        uvar(variant);
        byte(variant);
    }
};

inline void sections(Wire& w, std::optional<int> pose, float scale = 1.25F, std::optional<int> hurt = {}) {
    w.uvar(3 + pose.has_value() + hurt.has_value());
    w.meta(4, 4);
    w.data("Stand fixture");
    w.meta(38, 3);
    w.real(scale);
    w.meta(200, 5);
    w.byte(10); // Metadata CompoundTag is network little-endian NBT.
    w.data("");
    w.byte(9);
    w.data("offsets");
    w.byte(3);
    w.svar(2);
    w.svar(-8);
    w.svar(27);
    w.byte(0);
    if (pose) {
        w.meta(79, 2);
        w.svar(*pose);
    }
    if (hurt) {
        w.meta(11, 2);
        w.svar(*hurt);
    }
    w.uvar(1); // Integer properties
    w.uvar(2);
    w.svar(-3);
    w.uvar(1); // Float properties
    w.uvar(4);
    w.real(0.5F);
}

inline std::string spawn(std::uint64_t      runtime,
                         std::int64_t       unique,
                         std::optional<int> pose,
                         std::string_view   actorType = "minecraft:armor_stand",
                         float              scale     = 1.25F,
                         std::optional<int> hurt      = {}) {
    Wire w;
    w.svar(unique);
    w.uvar(runtime);
    w.data(actorType);
    for (float v : {2.F, 63.F, -2.5F, 0.F, 0.F, 0.F, 0.F, 90.F, 91.F, 89.F}) {
        w.real(v);
    }
    w.uvar(1);
    w.data("minecraft:health");
    w.real(0);
    w.real(6);
    w.real(6);
    sections(w, pose, scale, hurt);
    w.uvar(1); // A regular actor link and the 2225 optional passenger block tail.
    w.svar(-12);
    w.svar(44);
    w.byte(2);
    w.byte(1);
    w.byte(0);
    w.real(0);
    w.byte(1);
    w.svar(-1);
    w.svar(64);
    w.svar(2);
    for (float v : {0.F, 0.25F, 0.F, 90.F, 180.F}) {
        w.real(v);
    }
    w.byte(1);
    return w.bytes;
}

inline std::string update(std::uint64_t runtime, std::optional<int> pose) {
    Wire w;
    w.uvar(runtime);
    sections(w, pose);
    w.uvar(555); // Server tick varuint64
    return w.bytes;
}

inline std::string armor(std::uint64_t    runtime,
                         SkinTag          tag,
                         bool             air       = false,
                         bool             duplicate = false,
                         std::string_view visual    = {},
                         std::int16_t     item      = 410,
                         std::string_view tagName   = leviskull::kSkinTag) {
    Wire w, extra;
    w.uvar(runtime);
    if (!air) {
        extra.little(0xffff, 2);
        extra.byte(tag == SkinTag::Unreadable ? 9 : 1);
        extra.byte(10);
        extra.text16("");
        extra.byte(10);
        extra.text16("display");
        extra.byte(8);
        extra.text16(tagName);
        extra.text16("this nested tag is not the root tag");
        extra.byte(0);
        for (int i = 0; i < (duplicate ? 2 : 1); ++i) {
            if (tag == SkinTag::String) {
                extra.byte(8);
                extra.text16(tagName);
                extra.text16(visual.empty() ? std::string(64, 'a') : std::string(visual));
            } else if (tag == SkinTag::WrongType) {
                extra.byte(3);
                extra.text16(tagName);
                extra.little(17, 4);
            }
        }
        extra.byte(0);
        extra.little(1, 4);
        extra.text16("minecraft:stone");
        extra.little(0, 4);
    }
    w.little(air ? 0 : static_cast<std::uint16_t>(item), 2);
    w.little(air ? 0 : 1, 2);
    w.uvar(0);
    w.byte(!air);
    if (!air) {
        w.svar(301); // Optional stack network identity, not the item ID.
    }
    w.uvar(0);
    w.data(extra.bytes);
    w.bytes.append(4 * 8, '\0');
    return w.bytes;
}

} // namespace leviskull::tests::stand
