#include "BedrockModel.h"

#include "lookup/RemoteIo.h"
#include "world/Head.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <ranges>
#include <utility>
#include <vector>

namespace leviskull {
namespace {

using Json                      = nlohmann::json;
using Vec2                      = std::array<float, 2>;
using Vec3                      = std::array<float, 3>;
constexpr std::size_t kMaxFaces = 128;
constexpr float       kEps      = 0.0001F;

struct UnsupportedModel {};
void require(bool condition) {
    if (!condition) {
        throw UnsupportedModel{};
    }
}

bool close(float a, float b) {
    return std::abs(a - b) < kEps;
}

std::size_t number(const Json& value, std::size_t limit = kMaxBedrockGlb) {
    require(value.is_number_integer());
    const auto n = value.get<std::uint64_t>();
    require(n <= limit);
    return static_cast<std::size_t>(n);
}

std::size_t field(const Json& obj, const char* key, std::size_t fallback = 0) {
    return obj.contains(key) ? number(obj.at(key)) : fallback;
}

std::uint32_t le(std::string_view bytes, std::size_t offset, std::size_t size = 4) {
    require(offset <= bytes.size() && size <= bytes.size() - offset && size <= 4);
    std::uint32_t n = 0;
    for (std::size_t i = 0; i < size; ++i) {
        n |= static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + i])) << (8 * i);
    }
    return n;
}

std::string_view slice(std::string_view bytes, std::size_t offset, std::size_t size) {
    require(offset <= bytes.size() && size <= bytes.size() - offset);
    return bytes.substr(offset, size);
}

const Json& entry(const Json& list, std::size_t i) {
    require(list.is_array());
    return list.at(i);
}

template <std::size_t N> std::array<float, N> vector(const Json& json, float lo, float hi) {
    require(json.is_array() && json.size() == N);
    std::array<float, N> out{};
    for (std::size_t i = 0; i < N; ++i) {
        require(json[i].is_number());
        out[i] = json[i].get<float>();
        require(std::isfinite(out[i]) && lo <= out[i] && out[i] <= hi);
    }
    return out;
}

struct Accessor {
    std::string_view bytes;
    std::size_t      count;
    std::size_t      stride;
    std::size_t      component_bytes;

    template <std::size_t N> std::array<float, N> read(std::size_t i) const {
        require(i < count);
        std::array<float, N> result{};
        for (std::size_t j = 0; j < N; ++j) {
            result[j] = std::bit_cast<float>(le(bytes, i * stride + j * 4));
            require(std::isfinite(result[j]));
        }
        return result;
    }
};

// GLB looks along +Z; the Bedrock player model faces north (-Z). The UV axes below
// use Bedrock geometry v1.12's face corners, including the different top/bottom origins.
struct Side {
    const char* name;
    int         axis;
    int         normal;
    int         u;
    int         u_dir;
    int         v;
    int         v_dir;
};
constexpr std::array<Side, 6> kSides{{
    {"east", 0, -1, 2, -1, 1, -1},
    {"west", 0, 1, 2, 1, 1, -1},
    {"down", 1, -1, 0, 1, 2, 1},
    {"up", 1, 1, 0, 1, 2, -1},
    {"north", 2, -1, 0, 1, 1, -1},
    {"south", 2, 1, 0, -1, 1, -1},
}};

struct Quad {
    Vec3        origin;
    Vec3        size;
    Vec2        start;
    Vec2        end;
    std::size_t side;
    std::size_t material;
};

Vec3 normal(const Vec3& a, const Vec3& b, const Vec3& c) {
    Vec3 n{};
    for (int i = 0; i < 3; ++i) {
        const auto j = (i + 1) % 3, k = (i + 2) % 3;
        // Reflection into Bedrock space reverses the winding.
        n[i] = (b[k] - a[k]) * (c[j] - a[j]) - (b[j] - a[j]) * (c[k] - a[k]);
    }
    return n;
}

Quad quad(const std::array<Vec3, 6>& p, const std::array<Vec2, 6>& uv, std::size_t material) {
    Vec3 lo = p[0], hi = p[0], size{};
    int  axis = -1;
    for (int i = 0; i < 3; ++i) {
        for (const auto& v : p) {
            lo[i] = std::min(lo[i], v[i]);
            hi[i] = std::max(hi[i], v[i]);
        }
        size[i] = hi[i] - lo[i];
        if (size[i] < kEps) {
            require(axis == -1);
            axis = i;
        }
    }
    require(axis >= 0);
    const auto n1 = normal(p[0], p[1], p[2])[axis];
    const auto n2 = normal(p[3], p[4], p[5])[axis];
    require(n1 * n2 > 0);
    const auto  side_idx = static_cast<std::size_t>(2 * axis + (n1 > 0 ? 1 : 0));
    const auto& side     = kSides[side_idx];

    std::array<std::optional<Vec2>, 4> corners{};
    std::array<unsigned, 2>            triangles{};
    for (std::size_t i = 0; i < p.size(); ++i) {
        const auto corner = [&](int a, int dir) {
            require(close(p[i][a], lo[a]) || close(p[i][a], hi[a]));
            return close(p[i][a], dir > 0 ? hi[a] : lo[a]) ? 1U : 0U;
        };
        const auto c = corner(side.u, side.u_dir) + 2 * corner(side.v, side.v_dir);
        if (corners[c]) {
            require(close((*corners[c])[0], uv[i][0]) && close((*corners[c])[1], uv[i][1]));
        }
        const auto bit = 1U << c;
        require((triangles[i / 3] & bit) == 0);
        triangles[i / 3] |= bit;
        corners[c] = uv[i];
    }
    const auto diagonal = triangles[0] & triangles[1];
    require(diagonal == 0b1001 || diagonal == 0b0110);
    const auto &a = *corners[0], &b = *corners[1], &c = *corners[2], &d = *corners[3];
    // Mirrored subrectangles are supported. Do not silently stretch rotated or skewed UVs.
    require(close(a[1], b[1]) && close(a[0], c[0]) && close(b[0], d[0]) && close(c[1], d[1]));
    require(!close(a[0], d[0]) && !close(a[1], d[1]));

    // Preserve the original outward surface; use a nearly zero-thickness cube so neither face degenerates.
    constexpr float thickness = 0.001F;
    size[axis]                = thickness;
    if (side.normal > 0) {
        lo[axis] -= thickness;
    }
    return {lo, size, a, d, side_idx, material};
}

struct Material {
    RgbaImage            image;
    std::array<float, 4> color;
    float                cutoff;
    bool                 opaque;
    bool                 two_sided;
    int                  left, top, right = 0, bottom = 0;
    int                  x = 0, y = 0;

    void include(Vec2 a, Vec2 b) {
        left   = std::min(left, static_cast<int>(std::floor(std::min(a[0], b[0]) * image.width)));
        top    = std::min(top, static_cast<int>(std::floor(std::min(a[1], b[1]) * image.height)));
        right  = std::max(right, static_cast<int>(std::ceil(std::max(a[0], b[0]) * image.width)));
        bottom = std::max(bottom, static_cast<int>(std::ceil(std::max(a[1], b[1]) * image.height)));
    }

    Vec2 uv(Vec2 source) const { return {source[0] * image.width - left + x, source[1] * image.height - top + y}; }
};

char tint(unsigned char ch, float factor) {
    if (factor == 1) {
        return std::bit_cast<char>(ch);
    }
    const float s      = ch / 255.0F;
    const float linear = (s <= 0.04045F ? s / 12.92F : std::pow((s + 0.055F) / 1.055F, 2.4F)) * factor;
    const float srgb   = linear <= 0.0031308F ? linear * 12.92F : 1.055F * std::pow(linear, 1 / 2.4F) - 0.055F;
    return std::bit_cast<char>(static_cast<unsigned char>(std::lround(std::clamp(srgb, 0.0F, 1.0F) * 255)));
}

std::string atlas(std::map<std::size_t, Material>& materials) {
    std::vector<Material*> slots;
    for (auto& [id, m] : materials) {
        slots.push_back(&m);
    }
    std::ranges::stable_sort(slots, std::greater{}, [](const auto* m) { return m->bottom - m->top; });
    std::string rgba(kModelRgbaSize, '\0');
    int         x = 0, y = 0, row = 0;
    for (auto* m : slots) {
        const int w = m->right - m->left, h = m->bottom - m->top;
        require(w > 0 && h > 0 && w <= kModelAtlasSize && h <= kModelAtlasSize);
        const int gx = w + 2 <= kModelAtlasSize ? 1 : 0, gy = h + 2 <= kModelAtlasSize ? 1 : 0;
        if (x + w + 2 * gx > kModelAtlasSize) {
            x = 0;
            y += row;
            row = 0;
        }
        require(y + h + 2 * gy <= kModelAtlasSize);
        m->x = x + gx;
        m->y = y + gy;
        x += w + 2 * gx;
        row = std::max(row, h + 2 * gy);
        // Duplicate the boundary texels into the one-pixel gutter to keep neighbouring pieces separate.
        for (int j = -gy; j < h + gy; ++j) {
            for (int i = -gx; i < w + gx; ++i) {
                const int  sx = m->left + std::clamp(i, 0, w - 1), sy = m->top + std::clamp(j, 0, h - 1);
                const auto src = static_cast<std::size_t>(4 * (sy * m->image.width + sx));
                const auto dst = static_cast<std::size_t>(4 * ((m->y + j) * kModelAtlasSize + m->x + i));
                for (std::size_t c = 0; c < 3; ++c) {
                    rgba[dst + c] = tint(static_cast<unsigned char>(m->image.rgba[src + c]), m->color[c]);
                }
                const auto alpha = static_cast<unsigned char>(m->image.rgba[src + 3]) * m->color[3] / 255;
                rgba[dst + 3]    = m->opaque || alpha >= m->cutoff ? '\xff' : '\0';
            }
        }
    }
    return rgba;
}

class Converter {
public:
    Converter(const Json& doc, std::string_view bin) : mDocument(doc), mBinary(bin) {}

    HeadModel run() {
        const auto& nodes = mDocument.at("nodes");
        require(nodes.is_array() && !nodes.empty() && nodes.size() <= 256);
        mParents.resize(nodes.size(), unseen);
        const auto& scene = entry(mDocument.at("scenes"), field(mDocument, "scene"));
        const auto& roots = scene.at("nodes");
        require(roots.is_array());
        for (const auto& i : roots) {
            indexNode(number(i), root, 0);
        }
        require(mHead != unseen);

        addTree(mHead, {});
        // Some snapshots put the outer layer beside the head, rather than underneath it.
        for (std::size_t i = 0; i < nodes.size(); ++i) {
            if (mParents[i] != mParents[mHead]) {
                continue;
            }
            if (const auto name = nodeName(nodes[i]); name == "hat" || name == "helmet") {
                auto offset = translation(nodes[mHead]);
                for (auto& v : offset) {
                    v = -v;
                }
                addTree(i, offset, true);
            }
        }
        require(!mQuads.empty());
        auto rgba    = atlas(mMaterials);
        bool visible = false;
        for (std::size_t i = 3; i < rgba.size() && !visible; i += 4) {
            visible = rgba[i] != 0;
        }
        require(visible);

        auto cubes = Json::array();
        for (const auto& q : mQuads) {
            const auto& m = mMaterials.at(q.material);
            const auto  a = m.uv(q.start), b = m.uv(q.end);
            const auto  faceUv = [](Vec2 p, Vec2 end) {
                return Json{{"uv", p}, {"uv_size", Vec2{end[0] - p[0], end[1] - p[1]}}};
            };
            Json uv{{kSides[q.side].name, faceUv(a, b)}};
            if (m.two_sided) {
                const auto axis  = kSides[q.side].axis == 1 ? 1U : 0U;
                auto       front = a, end = b;
                std::swap(front[axis], end[axis]);
                uv[kSides[q.side ^ 1U].name] = faceUv(front, end);
            }
            cubes.push_back({{"origin", q.origin}, {"size", q.size}, {"uv", std::move(uv)}});
        }

        const Json description = {{"identifier", "geometry.leviskull.head"},
                                  {"texture_width", kModelAtlasSize},
                                  {"texture_height", kModelAtlasSize},
                                  {"visible_bounds_width", 5},
                                  {"visible_bounds_height", 5},
                                  {"visible_bounds_offset", {0, 0.25F, 0}}};
        const auto bones       = Json::array({{{"name", "head"}, {"pivot", {0, 24, 0}}, {"cubes", std::move(cubes)}}});
        auto geometry = Json{{"format_version", "1.12.0"},
                             {"minecraft:geometry", Json::array({{{"description", description}, {"bones", bones}}})}}
                            .dump();
        require(geometry.size() <= kMaxModelGeometry);
        return {std::move(geometry), std::move(rgba)};
    }

private:
    static constexpr auto unseen = std::numeric_limits<std::size_t>::max();
    static constexpr auto root   = unseen - 1;

    const Json& node(std::size_t i) const { return entry(mDocument.at("nodes"), i); }

    static std::string nodeName(const Json& node) {
        auto name = node.value("name", std::string{});
        std::ranges::transform(
            name, name.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; });
        return name;
    }

    static Vec3 translation(const Json& n) {
        return n.contains("translation") ? vector<3>(n.at("translation"), -256, 256) : Vec3{};
    }

    void indexNode(std::size_t i, std::size_t parent, unsigned depth) {
        require(depth <= 32 && i < mParents.size() && mParents[i] == unseen);
        mParents[i]   = parent;
        const auto& n = node(i);
        if (nodeName(n) == "head") {
            require(mHead == unseen);
            mHead = i;
        }
        if (n.contains("children")) {
            const auto& children = n.at("children");
            require(children.is_array());
            for (const auto& child : children) {
                indexNode(number(child), i, depth + 1);
            }
        }
    }

    void addTree(std::size_t i, Vec3 offset, bool move = false) {
        const auto& n = node(i);
        if (nodeName(n).find("cape") != std::string::npos) {
            return;
        }
        require(!n.contains("skin") && !n.contains("matrix") && !n.contains("rotation") && !n.contains("scale")
                && !n.contains("weights"));
        if (move) {
            const auto delta = translation(n);
            for (std::size_t axis = 0; axis < offset.size(); ++axis) {
                offset[axis] += delta[axis];
            }
        }
        if (n.contains("mesh")) {
            const auto& mesh       = entry(mDocument.at("meshes"), field(n, "mesh"));
            const auto& primitives = mesh.at("primitives");
            require(!mesh.contains("weights") && primitives.is_array() && primitives.size() <= kMaxFaces);
            for (const auto& p : primitives) {
                addPrimitive(p, offset);
            }
        }
        if (n.contains("children")) {
            for (const auto& c : n.at("children")) {
                addTree(number(c), offset, true);
            }
        }
    }

    const Json& view(std::size_t i) const {
        const auto& v = entry(mDocument.at("bufferViews"), i);
        require(number(v.at("buffer")) == 0);
        return v;
    }

    std::string_view viewBytes(const Json& v) const {
        return slice(mBinary, field(v, "byteOffset"), number(v.at("byteLength")));
    }

    Accessor accessor(std::size_t i, std::string_view type, std::size_t components) const {
        const auto& a = entry(mDocument.at("accessors"), i);
        require(a.at("type").get_ref<const std::string&>() == type && !a.contains("sparse")
                && !a.value("normalized", false));
        const auto component = number(a.at("componentType"));
        require(components == 1 ? component == 5121 || component == 5123 || component == 5125 : component == 5126);
        const std::size_t bytes  = component == 5121 ? 1 : component == 5123 ? 2 : 4;
        const auto&       v      = view(number(a.at("bufferView")));
        const auto        count  = number(a.at("count"), kMaxFaces * 6);
        const auto        size   = bytes * components;
        const auto        stride = field(v, "byteStride", size);
        require(count > 0 && stride >= size && stride <= 252);
        return {slice(viewBytes(v), field(a, "byteOffset"), (count - 1) * stride + size), count, stride, bytes};
    }

    Material loadMaterial(std::size_t i) const {
        const auto& m   = entry(mDocument.at("materials"), i);
        const auto& pbr = m.at("pbrMetallicRoughness");
        const auto& tex = pbr.at("baseColorTexture");
        const auto& t   = entry(mDocument.at("textures"), number(tex.at("index")));
        const auto& img = entry(mDocument.at("images"), number(t.at("source")));
        require(field(tex, "texCoord") == 0 && !tex.contains("extensions") && !t.contains("extensions")
                && !m.contains("extensions") && !img.contains("uri") && img.at("mimeType") == "image/png");
        if (t.contains("sampler")) {
            const auto& s = entry(mDocument.at("samplers"), field(t, "sampler"));
            require(field(s, "magFilter", 9728) == 9728 && field(s, "minFilter", 9728) == 9728);
        }
        auto image = decodePng(viewBytes(view(number(img.at("bufferView")))), 512);
        require(image.has_value());
        const auto mode = m.value("alphaMode", std::string("OPAQUE"));
        require(mode == "OPAQUE" || mode == "MASK");
        const auto color  = pbr.contains("baseColorFactor") ? vector<4>(pbr.at("baseColorFactor"), 0, 1)
                                                            : std::array<float, 4>{1, 1, 1, 1};
        const auto cutoff = m.value("alphaCutoff", 0.5F);
        require(std::isfinite(cutoff) && cutoff >= 0 && cutoff <= 1);
        const int w = image->width, h = image->height;
        return {std::move(*image), color, cutoff, mode == "OPAQUE", m.value("doubleSided", false), w, h};
    }

    void addPrimitive(const Json& p, Vec3 offset) {
        require(field(p, "mode", 4) == 4 && !p.contains("targets") && !p.contains("extensions"));
        const auto& attrs = p.at("attributes");
        require(!attrs.contains("COLOR_0"));
        const auto xyz = accessor(number(attrs.at("POSITION")), "VEC3", 3);
        const auto uv  = accessor(number(attrs.at("TEXCOORD_0")), "VEC2", 2);
        require(xyz.count == uv.count);
        const auto idx =
            p.contains("indices") ? std::optional(accessor(field(p, "indices"), "SCALAR", 1)) : std::nullopt;
        const auto count = idx ? idx->count : xyz.count;
        require(count % 6 == 0 && mQuads.size() + count / 6 <= kMaxFaces);
        const auto material = number(p.at("material"));
        if (!mMaterials.contains(material)) {
            require(mMaterials.size() < 16);
            mMaterials.emplace(material, loadMaterial(material));
        }
        for (std::size_t start = 0; start < count; start += 6) {
            std::array<Vec3, 6> pts{};
            std::array<Vec2, 6> tex{};
            for (std::size_t j = 0; j < pts.size(); ++j) {
                const auto i = idx ? le(idx->bytes, (start + j) * idx->stride, idx->component_bytes) : start + j;
                pts[j]       = xyz.read<3>(i);
                for (std::size_t axis = 0; axis < 3; ++axis) {
                    pts[j][axis] = (pts[j][axis] + offset[axis]) * (axis == 2 ? -1.0F : 1.0F);
                    require(std::abs(pts[j][axis]) <= 32);
                    pts[j][axis] = std::round(pts[j][axis] * 10000) / 10000;
                }
                tex[j] = uv.read<2>(i);
                for (auto& v : tex[j]) {
                    require(v >= -kEps && v <= 1 + kEps);
                    v = std::clamp(v, 0.0F, 1.0F);
                }
            }
            const auto q = quad(pts, tex, material);
            mMaterials.at(material).include(q.start, q.end);
            mQuads.push_back(q);
        }
    }

    const Json&                     mDocument;
    std::string_view                mBinary;
    std::vector<std::size_t>        mParents;
    std::size_t                     mHead = unseen;
    std::vector<Quad>               mQuads;
    std::map<std::size_t, Material> mMaterials;
};

} // namespace

std::optional<HeadModel> decodeBedrockGlb(std::string_view glb) {
    try {
        require(glb.size() >= 28 && glb.size() <= kMaxBedrockGlb && glb.starts_with("glTF") && le(glb, 4) == 2
                && le(glb, 8) == glb.size() && slice(glb, 16, 4) == "JSON");
        const auto len = le(glb, 12);
        require(len % 4 == 0 && len <= glb.size() - 28);
        const auto json  = slice(glb, 20, len);
        const auto doc   = Json::parse(json, [](int depth, auto, auto&) {
            require(depth <= 24);
            return true;
        });
        const auto bytes = le(glb, 20 + len);
        require(bytes % 4 == 0 && bytes == glb.size() - 28 - len
                && slice(glb, 24 + len, 4) == std::string_view("BIN\0", 4));
        const auto& buffers = doc.at("buffers");
        const auto& buffer  = entry(buffers, 0);
        require(doc.at("asset").at("version") == "2.0" && buffers.size() == 1 && !buffer.contains("uri")
                && (!doc.contains("extensionsRequired") || doc.at("extensionsRequired").empty()));
        const auto used = number(buffer.at("byteLength"));
        require(used <= bytes && bytes - used <= 3);
        return Converter(doc, slice(glb, 28 + len, used)).run();
    } catch (const UnsupportedModel&) {
        return std::nullopt;
    } catch (const Json::exception&) {
        return std::nullopt;
    }
}

} // namespace leviskull
