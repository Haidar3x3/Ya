#include "bedrock_lod/tree_models.hpp"
#include <algorithm>
#include <array>
#include <cstdlib>
#include <map>
#include <mutex>
#include <tuple>

namespace bedrock_lod::trees {
namespace {

constexpr int kR = 7, kW = kR * 2 + 2, kH = 20;
constexpr uint8_t kEmpty = 0, kLog = 1, kLeaf = 2;

struct Voxels {
    std::array<uint8_t, kW * kW * kH> v{};
    static bool inside(int x, int y, int z) {
        return x >= -kR && x < kW - kR && z >= -kR && z < kW - kR && y >= 0 && y < kH;
    }
    uint8_t get(int x, int y, int z) const {
        return inside(x, y, z) ? v[static_cast<size_t>(((x + kR) * kW + z + kR) * kH + y)] : kEmpty;
    }
    void set(int x, int y, int z, uint8_t t) {
        if (inside(x, y, z) && (t == kLog || get(x, y, z) == kEmpty)) v[static_cast<size_t>(((x + kR) * kW + z + kR) * kH + y)] = t;
    }
};

struct Rng {
    uint32_t s;
    bool coin() {
        s = s * 1103515245u + 12345u;
        return (s >> 16) & 1u;
    }
};

// A leaf layer of the given radius around (cx, cz), spanning an extra block in +x/+z for 2x2 trunks.
void layer(Voxels& m, int cx, int y, int cz, int radius, int wide, Rng* corners) {
    for (int dx = -radius; dx <= radius + wide; ++dx) {
        for (int dz = -radius; dz <= radius + wide; ++dz) {
            const int ax = dx < 0 ? -dx : std::max(0, dx - wide), az = dz < 0 ? -dz : std::max(0, dz - wide);
            if (radius > 0 && ax == radius && az == radius && (!corners || corners->coin())) continue;
            m.set(cx + dx, y, cz + dz, kLeaf);
        }
    }
}

// Vanilla's straight-trunk canopy: two wide layers under the top, two narrow ones around it.
void blob(Voxels& m, int cx, int top, int cz, int radius, Rng& rng) {
    layer(m, cx, top - 3, cz, radius, 0, &rng);
    layer(m, cx, top - 2, cz, radius, 0, &rng);
    layer(m, cx, top - 1, cz, radius - 1, 0, &rng);
    layer(m, cx, top, cz, radius - 1, 0, nullptr);
}

Voxels build(Species species, int h, int variant) {
    Voxels m;
    Rng rng{static_cast<uint32_t>(variant * 2654435761u + 77u)};
    auto trunk = [&](int x, int z, int from, int to) {
        for (int y = from; y < to; ++y) m.set(x, y, z, kLog);
    };
    const int dx = variant == 0 ? 1 : variant == 1 ? -1 : 0, dz = variant == 2 ? 1 : variant == 3 ? -1 : 0;
    switch (species) {
        case Species::Oak:
        case Species::Birch:
        case Species::Jungle:
            trunk(0, 0, 0, h);
            blob(m, 0, h, 0, 2, rng);
            break;
        case Species::SwampOak:
            trunk(0, 0, 0, h);
            blob(m, 0, h, 0, 3, rng);
            break;
        case Species::Spruce: {
            trunk(0, 0, 0, h);
            // From the tip down the radius steps 0 1 0 1 2 1 2 3 2 ...
            constexpr int kRadii[] = {0, 1, 0, 1, 2, 1, 2, 3, 2, 3, 2, 3, 2};
            const int lowest = 2 + (variant & 1);
            for (int i = 0, y = h; y >= lowest && i < 13; ++i, --y) layer(m, 0, y, 0, kRadii[i], 0, nullptr);
            break;
        }
        case Species::Acacia: {
            const int bend = h - 3;
            trunk(0, 0, 0, bend);
            int x = 0, z = 0;
            for (int y = bend; y < h; ++y) {
                x += dx, z += dz;
                m.set(x, y, z, kLog);
            }
            layer(m, x, h - 1, z, 3, 0, nullptr);
            layer(m, x, h, z, 2, 0, nullptr);
            // The second, lower branch on the other side.
            for (int i = 1; i <= 2; ++i) m.set(-dx * i, bend - 2 + i, -dz * i, kLog);
            layer(m, -dx * 2, bend + 1, -dz * 2, 2, 0, nullptr);
            layer(m, -dx * 2, bend + 2, -dz * 2, 1, 0, nullptr);
            break;
        }
        case Species::DarkOak:
        case Species::PaleOak:
            for (int x = 0; x < 2; ++x)
                for (int z = 0; z < 2; ++z) trunk(x, z, 0, h);
            layer(m, 0, h - 2, 0, 2, 1, nullptr);
            layer(m, 0, h - 1, 0, 3, 1, nullptr);
            layer(m, 0, h, 0, 2, 1, &rng);
            layer(m, 0, h + 1, 0, 0, 1, nullptr);
            break;
        case Species::Cherry: {
            trunk(0, 0, 0, h);
            const int bx = variant < 2 ? 1 : 0, bz = 1 - bx;
            for (int side = -1; side <= 1; side += 2) {
                for (int i = 1; i <= 3; ++i) m.set(bx * side * i, h - 3, bz * side * i, kLog);
                m.set(bx * side * 3, h - 2, bz * side * 3, kLog);
                layer(m, bx * side * 3, h - 1, bz * side * 3, 2, 0, &rng);
            }
            layer(m, 0, h - 1, 0, 4, 0, nullptr);
            layer(m, 0, h, 0, 4, 0, &rng);
            layer(m, 0, h + 1, 0, 3, 0, nullptr);
            layer(m, 0, h + 2, 0, 1, 0, nullptr);
            for (int x = -4; x <= 4; ++x)
                for (int z = -4; z <= 4; ++z)
                    if (std::max(std::abs(x), std::abs(z)) >= 2 && m.get(x, h - 1, z) == kLeaf && rng.coin() && rng.coin())
                        m.set(x, h - 2, z, kLeaf);
            break;
        }
        case Species::Mangrove:
            for (int i = -1; i <= 1; i += 2) {
                m.set(i * 2, 0, 0, kLog), m.set(0, 0, i * 2, kLog);
                m.set(i, 1, 0, kLog), m.set(0, 1, i, kLog);
            }
            trunk(0, 0, 2, h);
            blob(m, 0, h, 0, 3, rng);
            break;
        case Species::FancyOak:
            trunk(0, 0, 0, h - 1);
            blob(m, 0, h, 0, 2, rng);
            for (int i = 1; i <= 2; ++i) m.set(dx * i, h - 5 + i, dz * i, kLog), m.set(-dz * i, h - 6 + i, dx * i, kLog);
            blob(m, dx * 3, h - 1, dz * 3, 2, rng);
            blob(m, -dz * 3, h - 2, dx * 3, 2, rng);
            break;
    }
    return m;
}

bool vines(Species s) { return s == Species::Jungle || s == Species::SwampOak || s == Species::Mangrove; }

// Faces that touch air, merged into rectangles slice by slice.
void mesh(const Voxels& m, std::vector<Quad>& out) {
    for (int face = 0; face < 6; ++face) {
        const int axis = face < 2 ? 1 : face < 4 ? 2 : 0;  // normal axis: x=0 y=1 z=2
        const int sign = (face == 0 || face == 2 || face == 4) ? -1 : 1;
        const int a = axis == 0 ? 2 : 0, b = axis == 1 ? 2 : 1;
        const int lo[3] = {-kR, 0, -kR}, hi[3] = {kW - kR, kH, kW - kR};
        for (int s = lo[axis]; s < hi[axis]; ++s) {
            std::array<uint8_t, kH * kH> mask{};
            const int na = hi[a] - lo[a], nb = hi[b] - lo[b];
            for (int i = 0; i < na; ++i) {
                for (int j = 0; j < nb; ++j) {
                    int p[3];
                    p[axis] = s, p[a] = lo[a] + i, p[b] = lo[b] + j;
                    const uint8_t t = m.get(p[0], p[1], p[2]);
                    if (!t) continue;
                    int n[3] = {p[0], p[1], p[2]};
                    n[axis] += sign;
                    const uint8_t next = m.get(n[0], n[1], n[2]);
                    if (next == t || next == kLog || (face == 0 && p[1] == 0)) continue;
                    mask[static_cast<size_t>(i * kH + j)] = t;
                }
            }
            for (int i = 0; i < na; ++i) {
                for (int j = 0; j < nb; ++j) {
                    const uint8_t t = mask[static_cast<size_t>(i * kH + j)];
                    if (!t) continue;
                    int w = 1, h = 1;
                    while (j + w < nb && mask[static_cast<size_t>(i * kH + j + w)] == t) ++w;
                    for (; i + h < na; ++h) {
                        bool all = true;
                        for (int k = 0; k < w && all; ++k) all = mask[static_cast<size_t>((i + h) * kH + j + k)] == t;
                        if (!all) break;
                    }
                    for (int di = 0; di < h; ++di)
                        for (int k = 0; k < w; ++k) mask[static_cast<size_t>((i + di) * kH + j + k)] = 0;
                    int from[3], to[3];
                    from[axis] = to[axis] = s + (sign > 0 ? 1 : 0);
                    from[a] = lo[a] + i, to[a] = from[a] + h;
                    from[b] = lo[b] + j, to[b] = from[b] + w;
                    out.push_back({t == kLog ? Part::Log : Part::Leaf, static_cast<uint8_t>(face),
                                   static_cast<int8_t>(from[0]), static_cast<int8_t>(from[1]), static_cast<int8_t>(from[2]),
                                   static_cast<int8_t>(to[0]), static_cast<int8_t>(to[1]), static_cast<int8_t>(to[2])});
                }
            }
        }
    }
}

// Vines hang below the canopy's edge, as flat see-through strips on the plane of the leaf face.
void hangVines(const Voxels& m, int variant, std::vector<Quad>& out) {
    Rng rng{static_cast<uint32_t>(variant * 40503u + 9u)};
    for (int x = -kR; x < kW - kR; ++x) {
        for (int z = -kR; z < kW - kR; ++z) {
            int y = 1;
            while (y < kH && m.get(x, y, z) != kLeaf) ++y;
            if (y >= kH) continue;
            const bool edge = !m.get(x - 1, y, z) || !m.get(x + 1, y, z) || !m.get(x, y, z - 1) || !m.get(x, y, z + 1);
            if (!edge || !rng.coin() || !rng.coin()) continue;
            const int len = std::min(y - 1, 1 + (rng.coin() ? 1 : 0) + (rng.coin() ? 1 : 0));
            if (len <= 0) continue;
            out.push_back({Part::Vine, 6, static_cast<int8_t>(x), static_cast<int8_t>(y - len), static_cast<int8_t>(z),
                           static_cast<int8_t>(x + 1), static_cast<int8_t>(y), static_cast<int8_t>(z)});
        }
    }
}

void box(std::vector<Quad>& out, Part part, int x0, int y0, int z0, int x1, int y1, int z1, bool caps) {
    auto add = [&](int face, int ax, int ay, int az, int bx, int by, int bz) {
        out.push_back({part, static_cast<uint8_t>(face), static_cast<int8_t>(ax), static_cast<int8_t>(ay),
                       static_cast<int8_t>(az), static_cast<int8_t>(bx), static_cast<int8_t>(by), static_cast<int8_t>(bz)});
    };
    if (caps) add(1, x0, y1, z0, x1, y1, z1);
    add(2, x0, y0, z0, x1, y1, z0);
    add(3, x0, y0, z1, x1, y1, z1);
    add(4, x0, y0, z0, x0, y1, z1);
    add(5, x1, y0, z0, x1, y1, z1);
}

// Far trees: the same outline as the block model in a handful of faces.
void simplified(const Voxels& m, Species species, int detail, std::vector<Quad>& out) {
    int x0 = kW, x1 = -kW, y0 = kH, y1 = 0, z0 = kW, z1 = -kW;
    for (int x = -kR; x < kW - kR; ++x)
        for (int z = -kR; z < kW - kR; ++z)
            for (int y = 0; y < kH; ++y)
                if (m.get(x, y, z) == kLeaf) {
                    x0 = std::min(x0, x), x1 = std::max(x1, x + 1), y0 = std::min(y0, y), y1 = std::max(y1, y + 1);
                    z0 = std::min(z0, z), z1 = std::max(z1, z + 1);
                }
    if (y1 <= y0) return;
    const int wide = (species == Species::DarkOak || species == Species::PaleOak) ? 2 : 1;
    if (detail == 1) box(out, Part::Log, 0, 0, 0, wide, y0, wide, false);
    else y0 = std::max(0, y0 - 1);  // no trunk: reach a little lower
    // Spruce and other tall crowns taper; round ones get a narrower cap.
    if (y1 - y0 >= 3) {
        const int mid = species == Species::Spruce ? y0 + (y1 - y0) / 2 : y1 - 1;
        box(out, Part::Leaf, x0, y0, z0, x1, mid, z1, true);
        box(out, Part::Leaf, std::min(x0 + 1, 0), mid, std::min(z0 + 1, 0), std::max(x1 - 1, wide), y1,
            std::max(z1 - 1, wide), true);
    } else {
        box(out, Part::Leaf, x0, y0, z0, x1, y1, z1, true);
    }
}

} // namespace

int minHeight(Species s) noexcept {
    constexpr int k[] = {4, 5, 6, 7, 5, 6, 6, 6, 6, 5, 8};
    return k[static_cast<int>(s)];
}
int extraHeight(Species s) noexcept {
    constexpr int k[] = {3, 3, 4, 4, 3, 3, 2, 3, 3, 2, 4};
    return k[static_cast<int>(s)];
}

const std::vector<Quad>& quads(Species species, int height, int variant, int detail) {
    static std::mutex mutex;
    static std::map<std::tuple<int, int, int, int>, std::vector<Quad>> cache;  // nodes never move
    const std::lock_guard<std::mutex> lock(mutex);
    const auto key = std::make_tuple(static_cast<int>(species), height, variant & 3, detail);
    auto [it, fresh] = cache.try_emplace(key);
    if (fresh) {
        const Voxels m = build(species, std::clamp(height, 4, 14), variant & 3);
        if (detail == 0) {
            mesh(m, it->second);
            if (vines(species)) hangVines(m, variant & 3, it->second);
        } else {
            simplified(m, species, detail, it->second);
        }
    }
    return it->second;
}

} // namespace bedrock_lod::trees
