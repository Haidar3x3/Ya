#include "bedrock_lod/tex_layers.hpp"
#include "bedrock_lod/terrain_simplifier.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace bedrock_lod {
namespace {

struct TopCell {
    bool    valid{false};
    int16_t minY{0};
    int16_t maxY{0};
    uint8_t r{0}, g{0}, b{0}, a{255};
    uint8_t light{0xF0};
    std::array<uint8_t, 4> ao{255, 255, 255, 255};  // corners x0z0, x0z1, x1z1, x1z0
    uint8_t flags{0};
    BlockLook look{BlockLook::Plain};
    uint16_t overlay{0};  // petals or litter painted on the top face

    bool hidden{false};  // seabed under distant water: no faces at all

    bool mergeableWith(const TopCell& o) const noexcept {
        return valid && o.valid
            && maxY == o.maxY
            && r == o.r && g == o.g && b == o.b && a == o.a
            && light == o.light
            && ao == o.ao
            && flags == o.flags
            && look == o.look
            && overlay == o.overlay;
    }
};

BlockLook lookFor(int r, int g, int b, uint8_t flags) noexcept {
    if ((flags & kDataFlagFoliage) != 0) return BlockLook::Leaves;
    const bool white = r > 200 && g > 205 && b > 210;
    if (white) return (flags & kDataFlagSnowCliff) != 0 ? BlockLook::SnowyGrass : BlockLook::Snow;
    // Grassy columns stay grass even with olive tints (savanna, badlands, swamp).
    const bool grey = std::abs(r - g) <= 6 && b >= g - 4;
    if ((flags & kDataFlagGrassSide) != 0 && !grey && g * 100 >= r * 85) return BlockLook::Grass;
    if (g > r && g > b + 8) return BlockLook::Grass;
    if (r > 175 && g > 160 && b < r - 25) return BlockLook::Sand;
    if (std::max({r, g, b}) - std::min({r, g, b}) < 22) return BlockLook::Stone;
    if (r > g && g > b && r < 180 && r < g * 3 / 2) return BlockLook::Dirt;
    return BlockLook::Plain;
}

inline void emitQuad(
    std::vector<PackedLodVertex>& verts,
    std::vector<uint32_t>& indices,
    const PackedLodVertex& v0,
    const PackedLodVertex& v1,
    const PackedLodVertex& v2,
    const PackedLodVertex& v3)
{
    const auto base = static_cast<uint32_t>(verts.size());
    verts.push_back(v0);
    verts.push_back(v1);
    verts.push_back(v2);
    verts.push_back(v3);
    // Counter-clockwise winding for GLES default front-face.
    indices.push_back(base + 0);
    indices.push_back(base + 1);
    indices.push_back(base + 2);
    indices.push_back(base + 0);
    indices.push_back(base + 2);
    indices.push_back(base + 3);
}

inline PackedLodVertex makeVert(
    int x, int y, int z,
    uint8_t r, uint8_t g, uint8_t b, uint8_t a,
    FaceDir dir, bool isWater, bool isSkirt,
    uint8_t light, uint8_t ao, LodLevel level,
    BlockLook look, uint8_t topR, uint8_t topG, uint8_t topB) noexcept
{
    uint8_t flags = static_cast<uint8_t>(dir) & kVertNormalMask;
    if (isWater) flags |= kVertWaterBit;
    if (isSkirt) flags |= kVertSkirtBit;

    return PackedLodVertex{
        static_cast<int16_t>(std::clamp(x, -32768, 32767)),
        static_cast<int16_t>(std::clamp(y, -32768, 32767)),
        static_cast<int16_t>(std::clamp(z, -32768, 32767)),
        r, g, b, a,
        flags,
        light,
        ao,
        static_cast<uint8_t>(level),
        static_cast<uint16_t>(look),
        topR, topG, topB, 0
    };
}

inline int cubeTop(int y, int cube) noexcept {
    const int shifted = y + cube / 2;
    int top = (shifted >= 0 ? shifted / cube : (shifted - cube + 1) / cube) * cube;
    // Dry land stays above sea level.
    if (y >= 63 && top < 63) top += cube;
    return top;
}

inline int neighborSurfaceY(
    const std::array<TopCell, kSectionCells * kSectionCells>& grid,
    const NeighborSections& neighbors,
    int x, int z,
    bool waterMode,
    bool& outHasNeighbor,
    int cube)
{
    if (x >= 0 && x < kSectionCells && z >= 0 && z < kSectionCells) {
        const auto& c = grid[x * kSectionCells + z];
        outHasNeighbor = c.valid;
        return c.valid ? c.maxY : kMinWorldY;
    }

    // Dry land sits on the cube grid; a column with water above it keeps its real height.
    auto dry = [cube](int top, int waterTop) noexcept {
        return (cube > 1 && waterTop <= top) ? cubeTop(top, cube) : top;
    };
    const LodSectionData* ns = nullptr;
    int nx = x, nz = z;
    if (z < 0) {
        if (!neighbors.north && neighbors.hasGenNorth) {
            const int16_t y = waterMode ? neighbors.genNorthWaterY[x] : neighbors.genNorthY[x];
            const int16_t waterY = neighbors.genNorthWaterY[x];
            outHasNeighbor = (y > kMinWorldY);
            if (!outHasNeighbor) return kMinWorldY;
            return waterMode ? static_cast<int>(y) : dry(y, waterY);
        }
        ns = neighbors.north;
        nz = kSectionCells - 1;
    } else if (z >= kSectionCells) {
        if (!neighbors.south && neighbors.hasGenSouth) {
            const int16_t y = waterMode ? neighbors.genSouthWaterY[x] : neighbors.genSouthY[x];
            const int16_t waterY = neighbors.genSouthWaterY[x];
            outHasNeighbor = (y > kMinWorldY);
            if (!outHasNeighbor) return kMinWorldY;
            return waterMode ? static_cast<int>(y) : dry(y, waterY);
        }
        ns = neighbors.south;
        nz = 0;
    } else if (x < 0) {
        if (!neighbors.west && neighbors.hasGenWest) {
            const int16_t y = waterMode ? neighbors.genWestWaterY[z] : neighbors.genWestY[z];
            const int16_t waterY = neighbors.genWestWaterY[z];
            outHasNeighbor = (y > kMinWorldY);
            if (!outHasNeighbor) return kMinWorldY;
            return waterMode ? static_cast<int>(y) : dry(y, waterY);
        }
        ns = neighbors.west;
        nx = kSectionCells - 1;
    } else {
        if (!neighbors.east && neighbors.hasGenEast) {
            const int16_t y = waterMode ? neighbors.genEastWaterY[z] : neighbors.genEastY[z];
            const int16_t waterY = neighbors.genEastWaterY[z];
            outHasNeighbor = (y > kMinWorldY);
            if (!outHasNeighbor) return kMinWorldY;
            return waterMode ? static_cast<int>(y) : dry(y, waterY);
        }
        ns = neighbors.east;
        nx = 0;
    }

    if (!ns) {
        outHasNeighbor = false;
        return kMinWorldY;
    }

    const DataColumn& col = ns->at(nx, nz);
    const FullDataPoint* pt = waterMode ? col.topWater() : col.topOpaque();
    if (!pt) {
        outHasNeighbor = false;
        return kMinWorldY;
    }
    outHasNeighbor = true;
    if (waterMode) return pt->maxY();
    const FullDataPoint* water = col.topWater();
    return dry(pt->maxY(), water ? water->maxY() : kMinWorldY);
}

void buildLayer(
    const std::array<TopCell, kSectionCells * kSectionCells>& grid,
    const std::array<uint8_t, kSectionCells * kSectionCells>* skipTopMask,
    const NeighborSections& neighbors,
    LodLevel level,
    bool isWater,
    bool foliageMode,
    const MeshBuildOptions& opts,
    std::vector<PackedLodVertex>& verts,
    std::vector<uint32_t>& indices,
    Vec3f& outMin,
    Vec3f& outMax)
{
    const int step = blockStepForLevel(level);
    std::array<bool, kSectionCells * kSectionCells> visited{};
    auto isTopSkipped = [&](int idx) noexcept -> bool {
        return skipTopMask != nullptr && (*skipTopMask)[idx] != 0;
    };

    // 1. Top faces (+Y) with optional 2D greedy quad merging.
    for (int z = 0; z < kSectionCells; ++z) {
        for (int x = 0; x < kSectionCells; ++x) {
            const int idx = x * kSectionCells + z;
            const TopCell& cell = grid[idx];
            if (!cell.valid || visited[idx] || isTopSkipped(idx)) continue;

            int w = 1;
            int h = 1;
            if (opts.enableGreedyMeshing) {
                while (cell.ao[0] == cell.ao[3] && cell.ao[1] == cell.ao[2] && x + w < kSectionCells) {
                    const int nIdx = (x + w) * kSectionCells + z;
                    if (visited[nIdx] || isTopSkipped(nIdx) || !cell.mergeableWith(grid[nIdx]) ||
                        (foliageMode && cell.minY != grid[nIdx].minY)) break;
                    ++w;
                }
                bool canGrow = true;
                while (cell.ao[0] == cell.ao[1] && cell.ao[3] == cell.ao[2] && z + h < kSectionCells && canGrow) {
                    for (int dx = 0; dx < w; ++dx) {
                        const int nIdx = (x + dx) * kSectionCells + (z + h);
                        if (visited[nIdx] || isTopSkipped(nIdx) || !cell.mergeableWith(grid[nIdx]) ||
                            (foliageMode && cell.minY != grid[nIdx].minY)) {
                            canGrow = false;
                            break;
                        }
                    }
                    if (canGrow) ++h;
                }
            }

            for (int dz = 0; dz < h; ++dz) {
                for (int dx = 0; dx < w; ++dx) {
                    visited[(x + dx) * kSectionCells + (z + dz)] = true;
                }
            }

            const int x0 = x * step;
            const int x1 = (x + w) * step;
            const int z0 = z * step;
            const int z1 = (z + h) * step;
            const int y  = cell.maxY;

            auto top = [&](int vx, int vz, int corner) {
                return makeVert(vx, y, vz, cell.r, cell.g, cell.b, cell.a, FaceDir::Up, isWater, false, cell.light,
                                cell.ao[static_cast<size_t>(corner)], level, cell.look, cell.r, cell.g, cell.b);
            };
            emitQuad(verts, indices, top(x0, z0, 0), top(x0, z1, 1), top(x1, z1, 2), top(x1, z0, 3));
            if (cell.overlay) {
                for (size_t v = verts.size() - 4; v < verts.size(); ++v) {
                    verts[v].topR = static_cast<uint8_t>(cell.overlay & 0xFF);
                    verts[v].topG = static_cast<uint8_t>(cell.overlay >> 8);
                    verts[v].topB = 0;
                    verts[v].half |= kHalfOverlayBit;
                }
            }
            if (cell.flags & (kDataFlagHalf | kDataFlagStair)) {
                for (size_t v = verts.size() - 4; v < verts.size(); ++v) verts[v].half |= 2;
            }

            if (foliageMode && level == LodLevel::Lod0 && cell.minY > kMinWorldY) {
                // Shaded tree crown underside at LOD0 only so distant hills avoid floating dark slabs.
                const uint8_t dr = static_cast<uint8_t>((static_cast<int>(cell.r) * 72) / 100);
                const uint8_t dg = static_cast<uint8_t>((static_cast<int>(cell.g) * 72) / 100);
                const uint8_t db = static_cast<uint8_t>((static_cast<int>(cell.b) * 74) / 100);
                const int yb = cell.minY;
                emitQuad(
                    verts, indices,
                    makeVert(x0, yb, z0, dr, dg, db, cell.a, FaceDir::Down, false, false, cell.light, 255, level, cell.look, cell.r, cell.g, cell.b),
                    makeVert(x1, yb, z0, dr, dg, db, cell.a, FaceDir::Down, false, false, cell.light, 255, level, cell.look, cell.r, cell.g, cell.b),
                    makeVert(x1, yb, z1, dr, dg, db, cell.a, FaceDir::Down, false, false, cell.light, 255, level, cell.look, cell.r, cell.g, cell.b),
                    makeVert(x0, yb, z1, dr, dg, db, cell.a, FaceDir::Down, false, false, cell.light, 255, level, cell.look, cell.r, cell.g, cell.b));
                outMin.y = std::min(outMin.y, static_cast<float>(yb));
            }

            outMin.x = std::min(outMin.x, static_cast<float>(x0));
            outMin.y = std::min(outMin.y, static_cast<float>(y));
            outMin.z = std::min(outMin.z, static_cast<float>(z0));
            outMax.x = std::max(outMax.x, static_cast<float>(x1));
            outMax.y = std::max(outMax.y, static_cast<float>(y));
            outMax.z = std::max(outMax.z, static_cast<float>(z1));
        }
    }

    // 2. Vertical side faces (exposed cliffs/steps + perimeter skirts) with optional 1D greedy merging.
    const int minCaveY = opts.enableCaveCulling ? opts.caveCullingHeight : kMinWorldY;
    const int cappedSkirtDrop = std::min(std::max(12, opts.skirtDepthBlocks), 16);

    auto computeSideColor = [&](const TopCell& cell, int yTop, int dropBlocks, bool isSkirt,
                                uint8_t& sr, uint8_t& sg, uint8_t& sb) noexcept {
        sr = cell.r; sg = cell.g; sb = cell.b;
        if (isWater) return;
        if (isSkirt) {
            // Keep perimeter skirts color-matched to their top surface so exposed ring borders
            // never turn into dark grey/black wireframe outlines.
            sr = static_cast<uint8_t>((static_cast<int>(cell.r) * 94) / 100);
            sg = static_cast<uint8_t>((static_cast<int>(cell.g) * 94) / 100);
            sb = static_cast<uint8_t>((static_cast<int>(cell.b) * 94) / 100);
            return;
        }

        const bool flagGrass   = (cell.flags & kDataFlagGrassSide) != 0;
        const bool flagFoliage = foliageMode || (cell.flags & kDataFlagFoliage) != 0;
        const bool flagSand    = (cell.flags & kDataFlagSandCliff) != 0;
        const bool flagSnow    = (cell.flags & kDataFlagSnowCliff) != 0;

        if (flagFoliage) {
            // Keep leaf crowns lush & dimensional with subtle underside darkening.
            sr = static_cast<uint8_t>((static_cast<int>(cell.r) * 86) / 100);
            sg = static_cast<uint8_t>((static_cast<int>(cell.g) * 86) / 100);
            sb = static_cast<uint8_t>((static_cast<int>(cell.b) * 86) / 100);
            return;
        }

        const bool isSnow = flagSnow || (cell.r > 200 && cell.g > 205 && cell.b > 210);
        const bool isSand = flagSand || (cell.r > 180 && cell.g > 160 && cell.b < 165);
        const bool isGreen = flagGrass || (cell.g > cell.r + 10 && cell.g > cell.b + 10);
        // Subtle horizontal strata tint based on elevation band for richer cliff silhouettes.
        const int strata = ((std::abs(yTop) / 6) & 1) ? 5 : -5;

        if (isGreen) {
            if (dropBlocks >= std::max(8, step * 3)) {
                sr = static_cast<uint8_t>(std::clamp(124 + strata, 96, 152));
                sg = static_cast<uint8_t>(std::clamp(126 + strata, 98, 154));
                sb = static_cast<uint8_t>(std::clamp(128 + strata, 100, 156));
            } else if (dropBlocks >= std::max(4, step * 2)) {
                // Warm dirt-to-slate blend on mid-height ledges (avoids grey slab bands near hills).
                sr = static_cast<uint8_t>(std::clamp(126 + strata, 98, 148));
                sg = static_cast<uint8_t>(std::clamp(108 + strata, 84, 132));
                sb = static_cast<uint8_t>(std::clamp(92 + strata, 72, 118));
            } else if (dropBlocks == 1) {
                // Lush grass-over-turf overhang collar (mirrors Minecraft grass block side top).
                sr = static_cast<uint8_t>((static_cast<int>(cell.r) * 55 + 128 * 45) / 100);
                sg = static_cast<uint8_t>((static_cast<int>(cell.g) * 55 + 96  * 45) / 100);
                sb = static_cast<uint8_t>((static_cast<int>(cell.b) * 55 + 68  * 45) / 100);
            } else {
                sr = 128; sg = 96; sb = 68;
            }
        } else if (isSnow) {
            if (dropBlocks == 1) {
                // LLLayerRidge-style crisp snowy side cap on single-block snow ledges.
                sr = 232; sg = 240; sb = 248;
            } else if (dropBlocks == 2) {
                sr = 192; sg = 202; sb = 216;
            } else {
                sr = static_cast<uint8_t>(std::clamp(128 + strata, 102, 158));
                sg = static_cast<uint8_t>(std::clamp(134 + strata, 108, 164));
                sb = static_cast<uint8_t>(std::clamp(144 + strata, 118, 174));
            }
        } else if (isSand && dropBlocks >= 2) {
            sr = static_cast<uint8_t>(std::clamp(198 + strata, 168, 224));
            sg = static_cast<uint8_t>(std::clamp(178 + strata, 148, 204));
            sb = static_cast<uint8_t>(std::clamp(132 + strata, 104, 158));
        } else if (dropBlocks >= 4) {
            sr = static_cast<uint8_t>(std::clamp((static_cast<int>(cell.r) * 90) / 100 + strata, 0, 255));
            sg = static_cast<uint8_t>(std::clamp((static_cast<int>(cell.g) * 90) / 100 + strata, 0, 255));
            sb = static_cast<uint8_t>(std::clamp((static_cast<int>(cell.b) * 90) / 100 + strata, 0, 255));
        }
    };

    struct SideFaceSample {
        bool    valid{false};
        bool    isSkirt{false};
        int16_t yTop{0};
        int16_t yBot{0};
        uint8_t r{0}, g{0}, b{0}, a{255};
        uint8_t light{0xF0};
        uint8_t tr{0}, tg{0}, tb{0};
        BlockLook look{BlockLook::Plain};
        bool half{false};

        bool sameAs(const SideFaceSample& o) const noexcept {
            return valid && o.valid && half == o.half
                && isSkirt == o.isSkirt
                && yTop == o.yTop && yBot == o.yBot
                && r == o.r && g == o.g && b == o.b && a == o.a
                && light == o.light
                && look == o.look && tr == o.tr && tg == o.tg && tb == o.tb;
        }
    };

    auto evalFace = [&](int x, int z, int nx, int nz, bool isBorder) -> SideFaceSample {
        SideFaceSample s{};
        const TopCell& cell = grid[x * kSectionCells + z];
        if (!cell.valid || cell.hidden) return s;

        if (foliageMode) {
            int nTop = cell.minY;
            if (nx >= 0 && nx < kSectionCells && nz >= 0 && nz < kSectionCells) {
                const auto& nc = grid[nx * kSectionCells + nz];
                // A neighbouring crown that starts higher leaves a gap below it: draw the whole side.
                if (nc.valid && nc.minY <= cell.minY) nTop = nc.maxY;
            }
            const int yTop = cell.maxY;
            const int yBot = std::max(static_cast<int>(cell.minY), nTop);
            if (yTop <= yBot) return s;
            uint8_t sr = 0, sg = 0, sb = 0;
            computeSideColor(cell, yTop, yTop - yBot, false, sr, sg, sb);
            s.valid = true;
            s.isSkirt = false;
            s.yTop = static_cast<int16_t>(yTop);
            s.yBot = static_cast<int16_t>(yBot);
            s.r = sr; s.g = sg; s.b = sb; s.a = cell.a;
            s.light = cell.light;
            s.look = cell.look; s.tr = cell.r; s.tg = cell.g; s.tb = cell.b;
            return s;
        }

        bool hasN = false;
        const int nY = neighborSurfaceY(grid, neighbors, nx, nz, isWater, hasN, step);
        const int yTop = cell.maxY;
        int yBot = nY;
        // A half block next door leaves half a block of this side showing.
        if (nx >= 0 && nx < kSectionCells && nz >= 0 && nz < kSectionCells &&
            (grid[nx * kSectionCells + nz].flags & (kDataFlagHalf | kDataFlagStair)) &&
            !(cell.flags & (kDataFlagHalf | kDataFlagStair))) {
            yBot -= 1;
        }
        bool isSkirt = false;
        bool seamOverlap = false;  // coloured like a skirt, so no grey seam lines
        if (isBorder && !hasN && opts.enableSkirts && !isWater) {
            yBot = std::max(kMinWorldY, yTop - cappedSkirtDrop);
            isSkirt = true;
        } else if (!hasN) {
            yBot = std::max(static_cast<int>(cell.minY), minCaveY);
        } else if (isBorder && opts.enableSkirts && !isWater) {
            // The neighbour section on screen may not match the data we meshed against
            // (still loading, or another detail level), so always overlap the seam.
            yBot = std::max(kMinWorldY, std::min(yBot, yTop - 4));
            seamOverlap = yBot != nY;
        }
        if (yTop <= yBot || (!hasN && !isSkirt && isWater)) return s;

        uint8_t sr = 0, sg = 0, sb = 0;
        computeSideColor(cell, yTop, yTop - yBot, isSkirt || seamOverlap, sr, sg, sb);
        s.valid = true;
        s.isSkirt = isSkirt;
        s.yTop = static_cast<int16_t>(yTop);
        s.yBot = static_cast<int16_t>(yBot);
        s.r = sr; s.g = sg; s.b = sb; s.a = cell.a;
        s.light = cell.light;
        s.look = cell.look; s.tr = cell.r; s.tg = cell.g; s.tb = cell.b;
        s.half = (cell.flags & (kDataFlagHalf | kDataFlagStair)) != 0;
        return s;
    };

    // North (-Z) and South (+Z) sweep along X (cache nextSample to avoid evaluating boundary columns twice)
    for (int z = 0; z < kSectionCells; ++z) {
        const int z0 = z * step;
        const int z1 = (z + 1) * step;
        for (int face = 0; face < 2; ++face) {
            const bool isNorth = (face == 0);
            const int nz = isNorth ? (z - 1) : (z + 1);
            const bool isBorder = isNorth ? (z == 0) : (z == kSectionCells - 1);
            SideFaceSample cur = evalFace(0, z, 0, nz, isBorder);
            for (int x = 0; x < kSectionCells; ) {
                if (!cur.valid) {
                    ++x;
                    if (x < kSectionCells) cur = evalFace(x, z, x, nz, isBorder);
                    continue;
                }
                int run = 1;
                SideFaceSample next{};
                if (opts.enableVerticalGreedyMeshing) {
                    while (x + run < kSectionCells) {
                        next = evalFace(x + run, z, x + run, nz, isBorder);
                        if (!cur.sameAs(next)) break;
                        ++run;
                    }
                } else if (x + 1 < kSectionCells) {
                    next = evalFace(x + 1, z, x + 1, nz, isBorder);
                }
                const int x0 = x * step;
                const int x1 = (x + run) * step;
                if (isNorth) {
                    emitQuad(
                        verts, indices,
                        makeVert(x1, cur.yTop, z0, cur.r, cur.g, cur.b, cur.a, FaceDir::North, isWater, cur.isSkirt, cur.light, 255, level, cur.look, cur.tr, cur.tg, cur.tb),
                        makeVert(x1, cur.yBot, z0, cur.r, cur.g, cur.b, cur.a, FaceDir::North, isWater, cur.isSkirt, cur.light, static_cast<uint8_t>(cur.isSkirt ? 255 : 180), level, cur.look, cur.tr, cur.tg, cur.tb),
                        makeVert(x0, cur.yBot, z0, cur.r, cur.g, cur.b, cur.a, FaceDir::North, isWater, cur.isSkirt, cur.light, static_cast<uint8_t>(cur.isSkirt ? 255 : 180), level, cur.look, cur.tr, cur.tg, cur.tb),
                        makeVert(x0, cur.yTop, z0, cur.r, cur.g, cur.b, cur.a, FaceDir::North, isWater, cur.isSkirt, cur.light, 255, level, cur.look, cur.tr, cur.tg, cur.tb));
                    if (cur.half) { verts[verts.size() - 4].half |= 2; verts[verts.size() - 1].half |= 2; }
                } else {
                    emitQuad(
                        verts, indices,
                        makeVert(x0, cur.yTop, z1, cur.r, cur.g, cur.b, cur.a, FaceDir::South, isWater, cur.isSkirt, cur.light, 255, level, cur.look, cur.tr, cur.tg, cur.tb),
                        makeVert(x0, cur.yBot, z1, cur.r, cur.g, cur.b, cur.a, FaceDir::South, isWater, cur.isSkirt, cur.light, static_cast<uint8_t>(cur.isSkirt ? 255 : 180), level, cur.look, cur.tr, cur.tg, cur.tb),
                        makeVert(x1, cur.yBot, z1, cur.r, cur.g, cur.b, cur.a, FaceDir::South, isWater, cur.isSkirt, cur.light, static_cast<uint8_t>(cur.isSkirt ? 255 : 180), level, cur.look, cur.tr, cur.tg, cur.tb),
                        makeVert(x1, cur.yTop, z1, cur.r, cur.g, cur.b, cur.a, FaceDir::South, isWater, cur.isSkirt, cur.light, 255, level, cur.look, cur.tr, cur.tg, cur.tb));
                    if (cur.half) { verts[verts.size() - 4].half |= 2; verts[verts.size() - 1].half |= 2; }
                }
                outMin.y = std::min(outMin.y, static_cast<float>(cur.yBot));
                x += run;
                cur = next;
            }
        }
    }

    // West (-X) and East (+X) sweep along Z (cache nextSample to avoid evaluating boundary columns twice)
    for (int x = 0; x < kSectionCells; ++x) {
        const int x0 = x * step;
        const int x1 = (x + 1) * step;
        for (int face = 0; face < 2; ++face) {
            const bool isWest = (face == 0);
            const int nx = isWest ? (x - 1) : (x + 1);
            const bool isBorder = isWest ? (x == 0) : (x == kSectionCells - 1);
            SideFaceSample cur = evalFace(x, 0, nx, 0, isBorder);
            for (int z = 0; z < kSectionCells; ) {
                if (!cur.valid) {
                    ++z;
                    if (z < kSectionCells) cur = evalFace(x, z, nx, z, isBorder);
                    continue;
                }
                int run = 1;
                SideFaceSample next{};
                if (opts.enableVerticalGreedyMeshing) {
                    while (z + run < kSectionCells) {
                        next = evalFace(x, z + run, nx, z + run, isBorder);
                        if (!cur.sameAs(next)) break;
                        ++run;
                    }
                } else if (z + 1 < kSectionCells) {
                    next = evalFace(x, z + 1, nx, z + 1, isBorder);
                }
                const int z0 = z * step;
                const int z1 = (z + run) * step;
                if (isWest) {
                    emitQuad(
                        verts, indices,
                        makeVert(x0, cur.yTop, z0, cur.r, cur.g, cur.b, cur.a, FaceDir::West, isWater, cur.isSkirt, cur.light, 255, level, cur.look, cur.tr, cur.tg, cur.tb),
                        makeVert(x0, cur.yBot, z0, cur.r, cur.g, cur.b, cur.a, FaceDir::West, isWater, cur.isSkirt, cur.light, static_cast<uint8_t>(cur.isSkirt ? 255 : 180), level, cur.look, cur.tr, cur.tg, cur.tb),
                        makeVert(x0, cur.yBot, z1, cur.r, cur.g, cur.b, cur.a, FaceDir::West, isWater, cur.isSkirt, cur.light, static_cast<uint8_t>(cur.isSkirt ? 255 : 180), level, cur.look, cur.tr, cur.tg, cur.tb),
                        makeVert(x0, cur.yTop, z1, cur.r, cur.g, cur.b, cur.a, FaceDir::West, isWater, cur.isSkirt, cur.light, 255, level, cur.look, cur.tr, cur.tg, cur.tb));
                    if (cur.half) { verts[verts.size() - 4].half |= 2; verts[verts.size() - 1].half |= 2; }
                } else {
                    emitQuad(
                        verts, indices,
                        makeVert(x1, cur.yTop, z1, cur.r, cur.g, cur.b, cur.a, FaceDir::East, isWater, cur.isSkirt, cur.light, 255, level, cur.look, cur.tr, cur.tg, cur.tb),
                        makeVert(x1, cur.yBot, z1, cur.r, cur.g, cur.b, cur.a, FaceDir::East, isWater, cur.isSkirt, cur.light, static_cast<uint8_t>(cur.isSkirt ? 255 : 180), level, cur.look, cur.tr, cur.tg, cur.tb),
                        makeVert(x1, cur.yBot, z0, cur.r, cur.g, cur.b, cur.a, FaceDir::East, isWater, cur.isSkirt, cur.light, static_cast<uint8_t>(cur.isSkirt ? 255 : 180), level, cur.look, cur.tr, cur.tg, cur.tb),
                        makeVert(x1, cur.yTop, z0, cur.r, cur.g, cur.b, cur.a, FaceDir::East, isWater, cur.isSkirt, cur.light, 255, level, cur.look, cur.tr, cur.tg, cur.tb));
                    if (cur.half) { verts[verts.size() - 4].half |= 2; verts[verts.size() - 1].half |= 2; }
                }
                outMin.y = std::min(outMin.y, static_cast<float>(cur.yBot));
                z += run;
                cur = next;
            }
        }
    }
}

float hash2d(int x, int z, uint32_t seed) noexcept {
    uint32_t h = seed ^ (static_cast<uint32_t>(x) * 374761393u) ^ (static_cast<uint32_t>(z) * 668265263u);
    h = (h ^ (h >> 13)) * 1274126177u;
    h ^= (h >> 16);
    return static_cast<float>(h & 0xFFFFu) / 65535.0f;
}

float smoothNoise(float x, float z, uint32_t seed) noexcept {
    const int xi = static_cast<int>(std::floor(x));
    const int zi = static_cast<int>(std::floor(z));
    const float fx = x - xi;
    const float fz = z - zi;
    const float ux = fx * fx * (3.0f - 2.0f * fx);
    const float uz = fz * fz * (3.0f - 2.0f * fz);
    const float a = hash2d(xi, zi, seed);
    const float b = hash2d(xi + 1, zi, seed);
    const float c = hash2d(xi, zi + 1, seed);
    const float d = hash2d(xi + 1, zi + 1, seed);
    return a + (b - a) * ux + (c - a) * uz + (a - b - c + d) * ux * uz;
}

float fbm(float x, float z, uint32_t seed) noexcept {
    float val = 0.0f;
    float amp = 0.5f;
    float freq = 1.0f;
    for (int i = 0; i < 4; ++i) {
        val += amp * smoothNoise(x * freq, z * freq, seed + i * 97u);
        freq *= 2.03f;
        amp *= 0.5f;
    }
    return val;
}

} // namespace

namespace {

// One face of a box given in blocks; corners are ordered the way buildLayer orders each direction.
void emitFace(LodSectionMesh& mesh, int face, float x0, float y0, float z0, float x1, float y1, float z1,
              uint8_t r, uint8_t g, uint8_t b, uint8_t light, uint8_t lowAo, LodLevel level, BlockLook look) {
    auto vert = [&](float x, float y, float z, uint8_t ao) {
        // Positions are whole numbers plus an optional "half a block back" bit per axis.
        const int ix = static_cast<int>(std::ceil(x)), iy = static_cast<int>(std::ceil(y)),
                  iz = static_cast<int>(std::ceil(z));
        PackedLodVertex v = makeVert(ix, iy, iz, r, g, b, 255, static_cast<FaceDir>(face), false, false, light, ao,
                                     level, look, r, g, b);
        v.flagsAndNormal |= kVertFeatureBit;
        v.half = static_cast<uint8_t>((ix > x ? 1 : 0) | (iy > y ? 2 : 0) | (iz > z ? 4 : 0));
        mesh.localMin.x = std::min(mesh.localMin.x, x), mesh.localMax.x = std::max(mesh.localMax.x, x);
        mesh.localMin.y = std::min(mesh.localMin.y, y), mesh.localMax.y = std::max(mesh.localMax.y, y);
        mesh.localMin.z = std::min(mesh.localMin.z, z), mesh.localMax.z = std::max(mesh.localMax.z, z);
        return v;
    };
    auto quad = [&](const PackedLodVertex& a, const PackedLodVertex& b2, const PackedLodVertex& c,
                    const PackedLodVertex& d) { emitQuad(mesh.opaqueVertices, mesh.opaqueIndices, a, b2, c, d); };
    switch (face) {
        case 0: quad(vert(x0, y0, z0, 255), vert(x1, y0, z0, 255), vert(x1, y0, z1, 255), vert(x0, y0, z1, 255)); break;
        case 1: quad(vert(x0, y1, z0, 255), vert(x0, y1, z1, 255), vert(x1, y1, z1, 255), vert(x1, y1, z0, 255)); break;
        case 2: quad(vert(x1, y1, z0, 255), vert(x1, y0, z0, lowAo), vert(x0, y0, z0, lowAo), vert(x0, y1, z0, 255)); break;
        case 3: quad(vert(x0, y1, z1, 255), vert(x0, y0, z1, lowAo), vert(x1, y0, z1, lowAo), vert(x1, y1, z1, 255)); break;
        case 4: quad(vert(x0, y1, z0, 255), vert(x0, y0, z0, lowAo), vert(x0, y0, z1, lowAo), vert(x0, y1, z1, 255)); break;
        case 5: quad(vert(x1, y1, z1, 255), vert(x1, y0, z1, lowAo), vert(x1, y0, z0, lowAo), vert(x1, y1, z0, 255)); break;
        case 6:  // a standing plane from (x0, z0) to (x1, z1)
            quad(vert(x0, y1, z0, 255), vert(x0, y0, z0, 255), vert(x1, y0, z1, 255), vert(x1, y1, z1, 255)); break;
        default:  // 7: flat on the ground
            quad(vert(x0, y1, z0, 255), vert(x0, y1, z1, 255), vert(x1, y1, z1, 255), vert(x1, y1, z0, 255)); break;
    }
}

void emitTrees(LodSectionMesh& mesh, const LodSectionData& self) {
    static constexpr tex::Layer kLeaf[] = {tex::Leaves, tex::LeavesBirch, tex::LeavesSpruce, tex::LeavesJungle,
                                           tex::LeavesAcacia, tex::LeavesDarkOak, tex::LeavesCherry,
                                           tex::LeavesPaleOak, tex::LeavesMangrove, tex::Leaves, tex::Leaves};
    static constexpr tex::Layer kLog[] = {tex::LogOak, tex::LogBirch, tex::LogSpruce, tex::LogJungle,
                                          tex::LogAcacia, tex::LogDarkOak, tex::LogCherry, tex::LogPaleOak,
                                          tex::LogMangrove, tex::LogOak, tex::LogOak};
    const LodLevel level = self.pos.level;
    const int detail = std::min(static_cast<int>(level), 2);
    const auto vine = tex::decorTexture("vine");
    for (const auto& t : self.trees) {
        const auto s = static_cast<size_t>(t.species);
        for (const auto& q : trees::quads(t.species, t.height, t.variant, detail)) {
            const bool log = q.part == trees::Part::Log;
            const uint16_t id = q.part == trees::Part::Vine ? vine : static_cast<uint16_t>(log ? kLog[s] : kLeaf[s]);
            emitFace(mesh, q.face, static_cast<float>(t.x + q.x0), static_cast<float>(t.y + q.y0),
                     static_cast<float>(t.z + q.z0), static_cast<float>(t.x + q.x1), static_cast<float>(t.y + q.y1),
                     static_cast<float>(t.z + q.z1), log ? 104 : t.r, log ? 80 : t.g, log ? 52 : t.b, 0xF0,
                     log ? 255 : 205, level, static_cast<BlockLook>(kTypedLook + id));
        }
    }
}

// Plants and petals on the ground, and the raised half of stairs. Nearest detail only.
void emitDetails(LodSectionMesh& mesh, const LodSectionData& self) {
    if (self.pos.level != LodLevel::Lod0) return;
    for (int x = 0; x < kSectionCells; ++x) {
        for (int z = 0; z < kSectionCells; ++z) {
            const DataColumn& col = self.at(x, z);
            const auto* s = col.topOpaque();
            if (!s) continue;
            const auto light = static_cast<uint8_t>((s->skyLight() << 4) | (s->blockLight() & 0x0Fu));
            const float fx = static_cast<float>(x), fz = static_cast<float>(z);
            float y = static_cast<float>(s->maxY()) - ((s->flags() & kDataFlagHalf) ? 0.5f : 0.0f);
            if (s->flags() & kDataFlagStair) {
                // The step faces the higher side, which is how roofs and terraces are built.
                auto height = [&](int nx, int nz) {
                    if (nx < 0 || nz < 0 || nx >= kSectionCells || nz >= kSectionCells) return 0;
                    const auto* n = self.at(nx, nz).topOpaque();
                    return n ? n->maxY() : 0;
                };
                const int east = height(x + 1, z), west = height(x - 1, z), south = height(x, z + 1), north = height(x, z - 1);
                const int best = std::max({east, west, south, north});
                float x0 = fx, x1 = fx + 1, z0 = fz, z1 = fz + 1;
                if (best == east) x0 += 0.5f;
                else if (best == west) x1 -= 0.5f;
                else if (best == south) z0 += 0.5f;
                else z1 -= 0.5f;
                const auto look = col.groundTex ? static_cast<BlockLook>(kTypedLook + col.groundTex)
                                                : lookFor(s->r(), s->g(), s->b(), s->flags());
                for (int face = 1; face < 6; ++face) {
                    emitFace(mesh, face, x0, y - 0.0f, z0, x1, y + 0.5f, z1, s->r(), s->g(), s->b(), light, 220,
                             self.pos.level, look);
                }
                continue;
            }
            if (!col.decorTex) continue;
            if (const auto* w = col.topWater(); w && w->maxY() > s->maxY()) y = static_cast<float>(w->maxY());
            uint8_t r = s->r(), g = s->g(), b = s->b();
            const auto look = static_cast<BlockLook>(kTypedLook + col.decorTex);
            if (tex::flatDecor(col.decorTex)) {
                const auto* water = col.topWater();
                if (!water || water->maxY() <= s->maxY()) continue;  // painted on the ground's top face
                emitFace(mesh, 7, fx, y, fz, fx + 1, y, fz + 1, r, g, b, light, 255, self.pos.level, look);
            } else {
                emitFace(mesh, 6, fx, y, fz, fx + 1, y + 1, fz + 1, r, g, b, light, 255, self.pos.level, look);
                emitFace(mesh, 6, fx, y, fz + 1, fx + 1, y + 1, fz, r, g, b, light, 255, self.pos.level, look);
            }
        }
    }
}

} // namespace

LodSectionMesh TerrainSimplifier::buildMesh(
    const LodSectionData& self,
    const NeighborSections& neighbors,
    const MeshBuildOptions& opts)
{
    LodSectionMesh mesh;
    mesh.pos = self.pos;
    mesh.revision = self.revision;
    mesh.localMin = {static_cast<float>(sectionSpanBlocks(self.pos.level)), static_cast<float>(kMaxWorldY), static_cast<float>(sectionSpanBlocks(self.pos.level))};
    mesh.localMax = {0.0f, static_cast<float>(kMinWorldY), 0.0f};

    std::array<TopCell, kSectionCells * kSectionCells> opaqueGrid{};
    std::array<TopCell, kSectionCells * kSectionCells> foliageGrid{};
    std::array<TopCell, kSectionCells * kSectionCells> waterGrid{};
    bool hasFoliageLayer = false;

    for (int x = 0; x < kSectionCells; ++x) {
        for (int z = 0; z < kSectionCells; ++z) {
            const int idx = x * kSectionCells + z;
            const DataColumn& col = self.at(x, z);
            if (const auto* s = col.topOpaque()) {
                opaqueGrid[idx] = {
                    true,
                    static_cast<int16_t>(s->minY()),
                    static_cast<int16_t>(s->maxY()),
                    s->r(), s->g(), s->b(), 255u,
                    static_cast<uint8_t>((s->skyLight() << 4) | (s->blockLight() & 0x0Fu)),
                    {255, 255, 255, 255},
                    s->flags(),
                    col.groundTex ? static_cast<BlockLook>(kTypedLook + col.groundTex)
                                  : lookFor(s->r(), s->g(), s->b(), s->flags())
                };
                const auto* w = col.topWater();
                if (self.pos.level == LodLevel::Lod0 && col.decorTex && tex::flatDecor(col.decorTex) &&
                    !(s->flags() & kDataFlagStair) && !(w && w->maxY() > s->maxY())) {
                    opaqueGrid[idx].overlay = col.decorTex;
                }
            }
            const int floorTop = opaqueGrid[idx].valid ? opaqueGrid[idx].maxY : kMinWorldY;
            for (const auto& sp : col.spans) {
                if (sp.material() == BlockMaterialClass::Foliage && sp.maxY() > floorTop) {
                    foliageGrid[idx] = {
                        true,
                        static_cast<int16_t>(sp.minY()),
                        static_cast<int16_t>(sp.maxY()),
                        sp.r(), sp.g(), sp.b(), 255u,
                        static_cast<uint8_t>((sp.skyLight() << 4) | (sp.blockLight() & 0x0Fu)),
                        {255, 255, 255, 255},
                        static_cast<uint8_t>(sp.flags() | kDataFlagFoliage),
                        col.leafTex ? static_cast<BlockLook>(kTypedLook + col.leafTex) : BlockLook::Leaves
                    };
                    hasFoliageLayer = true;
                    break;
                }
            }
            if (opts.enableWaterPass) {
                if (const auto* w = col.topWater()) {
                    const int sTop = opaqueGrid[idx].valid ? opaqueGrid[idx].maxY : kMinWorldY;
                    if (w->maxY() > sTop) {
                        waterGrid[idx] = {
                            true,
                            static_cast<int16_t>(w->minY()),
                            static_cast<int16_t>(w->maxY()),
                            w->r(), w->g(), w->b(), 196u,
                            static_cast<uint8_t>((w->skyLight() << 4) | (w->blockLight() & 0x0Fu)),
                            {255, 255, 255, 255},
                            0u,
                            BlockLook::Water
                        };
                    }
                }
            }
        }
    }

    // Skip invisible opaque seabed top faces that are fully surrounded by water (keeping a
    // 1-cell shoreline rim AND keeping opaqueGrid.valid=true so border rims never emit bogus
    // inward dark cliff walls down to minCaveY).
    std::array<uint8_t, kSectionCells * kSectionCells> skipOpaqueTop{};
    if (opts.cullSubmergedBeds && opts.enableWaterPass && self.hasWater) {
        std::array<uint8_t, kSectionCells * kSectionCells> submerged{};
        for (int i = 0; i < kSectionCells * kSectionCells; ++i) {
            if (waterGrid[i].valid && opaqueGrid[i].valid && waterGrid[i].maxY > opaqueGrid[i].maxY) {
                submerged[i] = 1;
            }
        }
        for (int x = 1; x < kSectionCells - 1; ++x) {
            for (int z = 1; z < kSectionCells - 1; ++z) {
                const int idx = x * kSectionCells + z;
                if (!submerged[idx]) continue;
                if (submerged[(x - 1) * kSectionCells + z] &&
                    submerged[(x + 1) * kSectionCells + z] &&
                    submerged[x * kSectionCells + (z - 1)] &&
                    submerged[x * kSectionCells + (z + 1)]) {
                    skipOpaqueTop[idx] = 1;
                }
            }
        }
    }

    // Beyond the nearest ring the water is opaque and the sea floor cannot be seen: leave the floor
    // out, and give the water flat colours so whole oceans merge into a few quads.
    if (self.pos.level != LodLevel::Lod0 && opts.enableWaterPass && self.hasWater) {
        for (int i = 0; i < kSectionCells * kSectionCells; ++i) {
            auto& water = waterGrid[i];
            if (!water.valid) continue;
            if (opaqueGrid[i].valid && water.maxY > opaqueGrid[i].maxY) {
                opaqueGrid[i].hidden = true;
                skipOpaqueTop[i] = 1;
            }
            if (water.b > water.g) {  // blue water; swamps keep their own colour
                const bool warm = water.b - water.g <= 60;
                water.r = warm ? 44 : 40, water.g = warm ? 152 : 116, water.b = warm ? 188 : 208;
            }
        }
    }

    // Coarse cells are 2, 4, 8... blocks wide: give dry land heights on the same grid so they stay
    // cubes.
    if (const int cube = blockStepForLevel(self.pos.level); cube > 1) {
        for (int i = 0; i < kSectionCells * kSectionCells; ++i) {
            auto& cell = opaqueGrid[i];
            if (!cell.valid || waterGrid[i].valid) continue;
            cell.maxY = static_cast<int16_t>(cubeTop(cell.maxY, cube));
        }
    }

    // Far rings round colours to coarse steps so greedy meshing can merge more.
    const int lvl = static_cast<int>(self.pos.level);
    if (const int snapStep = lvl == 0 ? 0 : (lvl == 1 ? 8 : 12); snapStep > 0) {
        auto snapped = [&](uint8_t v) {
            return static_cast<uint8_t>(std::min((v + snapStep / 2) / snapStep * snapStep, 255));
        };
        for (auto& cell : opaqueGrid) {
            if (!cell.valid) continue;
            cell.r = snapped(cell.r), cell.g = snapped(cell.g), cell.b = snapped(cell.b);
        }
    }

    // Soft corner shadows like the game's smooth lighting: a corner darkens when the columns
    // touching it stand higher. The tops themselves keep their true colour.
    const int hillStep = std::max(1, blockStepForLevel(self.pos.level));
    if (static_cast<int>(self.pos.level) <= 1) {
        for (int x = 0; x < kSectionCells; ++x) {
            for (int z = 0; z < kSectionCells; ++z) {
                auto& cell = opaqueGrid[x * kSectionCells + z];
                if (!cell.valid) continue;
                auto higher = [&](int nx, int nz) {
                    const bool outX = nx < 0 || nx >= kSectionCells, outZ = nz < 0 || nz >= kSectionCells;
                    if (outX && outZ) return 0;
                    bool has = false;
                    const int h = neighborSurfaceY(opaqueGrid, neighbors, nx, nz, false, has, hillStep);
                    return (has && h > cell.maxY) ? 1 : 0;
                };
                const int dx[4] = {-1, -1, 1, 1}, dz[4] = {-1, 1, 1, -1};
                for (size_t c = 0; c < 4; ++c) {
                    const int a = higher(x + dx[c], z), b = higher(x, z + dz[c]);
                    const int occ = (a && b) ? 3 : a + b + higher(x + dx[c], z + dz[c]);
                    cell.ao[c] = static_cast<uint8_t>(255 - occ * 38);
                }
            }
        }
    }

    mesh.opaqueVertices.reserve(256);
    mesh.opaqueIndices.reserve(384);
    buildLayer(opaqueGrid, &skipOpaqueTop, neighbors, self.pos.level, false, false, opts,
               mesh.opaqueVertices, mesh.opaqueIndices, mesh.localMin, mesh.localMax);

    if (hasFoliageLayer) {
        buildLayer(foliageGrid, nullptr, neighbors, self.pos.level, false, true, opts,
                   mesh.opaqueVertices, mesh.opaqueIndices, mesh.localMin, mesh.localMax);
    }

    if (opts.enableWaterPass && self.hasWater) {
        mesh.waterVertices.reserve(128);
        mesh.waterIndices.reserve(192);
        buildLayer(waterGrid, nullptr, neighbors, self.pos.level, true, false, opts,
                   mesh.waterVertices, mesh.waterIndices, mesh.localMin, mesh.localMax);
    }

    emitTrees(mesh, self);
    emitDetails(mesh, self);

    if (mesh.empty()) {
        mesh.localMin = {0, 0, 0};
        mesh.localMax = {0, 0, 0};
    }
    return mesh;
}

LodSectionData TerrainSimplifier::generateProceduralTestSection(const SectionPos& pos, uint32_t seed) {
    LodSectionData section;
    section.pos = pos;
    section.revision = 1;

    const int step = blockStepForLevel(pos.level);
    const int baseX = pos.worldMinX();
    const int baseZ = pos.worldMinZ();
    constexpr int kSeaLevel = 62;

    for (int x = 0; x < kSectionCells; ++x) {
        for (int z = 0; z < kSectionCells; ++z) {
            const float wx = static_cast<float>(baseX + x * step + step / 2);
            const float wz = static_cast<float>(baseZ + z * step + step / 2);

            const float continent = fbm(wx * 0.0028f, wz * 0.0028f, seed);
            const float ridge = std::abs(fbm(wx * 0.008f, wz * 0.008f, seed + 41u) * 2.0f - 1.0f);
            const float detail = fbm(wx * 0.025f, wz * 0.025f, seed + 131u);

            const float hFloat = 46.0f + continent * 52.0f + (1.0f - ridge) * 48.0f * std::max(0.0f, continent - 0.32f) + detail * 8.0f;
            const int surfaceY = std::clamp(static_cast<int>(std::lround(hFloat)), 20, 220);

            uint8_t r = 98, g = 152, b = 68; // Grass
            if (surfaceY < kSeaLevel - 2) {
                r = 194; g = 178; b = 128; // Sand / seabed
            } else if (surfaceY <= kSeaLevel + 2) {
                r = 216; g = 200; b = 142; // Shoreline sand
            } else if (surfaceY > 128) {
                r = 236; g = 240; b = 246; // Snow peak
            } else if (surfaceY > 98) {
                r = 128; g = 132; b = 136; // Alpine stone
            } else if (surfaceY > 82) {
                r = 78; g = 124; b = 62;    // Upland pine grass
            }

            DataColumn& col = section.at(x, z);
            if (surfaceY < kSeaLevel) {
                col.spans.push_back(FullDataPoint::make(
                    42, 98, 178,
                    surfaceY, kSeaLevel - surfaceY,
                    BlockMaterialClass::Water,
                    0, 15));
            }
            col.spans.push_back(FullDataPoint::make(
                r, g, b,
                std::max(kMinWorldY, surfaceY - 12), 12,
                BlockMaterialClass::OpaqueSolid,
                0, 15));
        }
    }

    section.recomputeBounds();
    return section;
}

} // namespace bedrock_lod
