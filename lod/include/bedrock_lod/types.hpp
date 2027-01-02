#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace bedrock_lod {

/// Detail levels 0..4.
/// Step size doubles per level: 1, 2, 4, 8, 16 blocks per horizontal cell.
/// Every LOD section covers a logical horizontal footprint of (SectionCells * blockStep) blocks.
enum class LodLevel : uint8_t {
    Lod0 = 0, // Full-resolution simplified column surface (1x1 blocks)
    Lod1 = 1, // 2x2 merged columns
    Lod2 = 2, // 4x4 merged columns
    Lod3 = 3, // 8x8 merged columns
    Lod4 = 4, // 16x16 merged columns
    Count = 5
};

inline constexpr int kSectionCells = 16; // 16x16 columns per LOD section (mobile cache-friendly)
inline constexpr int kMaxLodLevels = static_cast<int>(LodLevel::Count);
inline constexpr int kMinWorldY = -64;
inline constexpr int kMaxWorldY = 320;
inline constexpr int kWorldHeight = kMaxWorldY - kMinWorldY; // 384 blocks

inline constexpr int blockStepForLevel(LodLevel level) noexcept {
    return 1 << static_cast<int>(level);
}

inline constexpr int sectionSpanBlocks(LodLevel level) noexcept {
    return kSectionCells * blockStepForLevel(level);
}

enum class BlockMaterialClass : uint8_t {
    Air = 0,
    OpaqueSolid = 1,
    Water = 2,
    Translucent = 3,
    Foliage = 4,
    Emissive = 5
};

enum class FaceDir : uint8_t {
    Down  = 0, // -Y
    Up    = 1, // +Y
    North = 2, // -Z
    South = 3, // +Z
    West  = 4, // -X
    East  = 5  // +X
};

/// Vertex attribute flag bits packed into PackedLodVertex::flagsAndNormal.
inline constexpr uint8_t kVertNormalMask = 0x07; // Bits 0..2: FaceDir (0..5, 6 = plant, 7 = flat decoration)
inline constexpr uint8_t kVertFeatureBit = 0x20; // Bit 5: tree, plant or step: never stitched
inline constexpr uint8_t kVertWaterBit   = 0x40; // Bit 6: water/translucent pass
inline constexpr uint8_t kVertSkirtBit   = 0x80; // Bit 7: boundary skirt vertex
/// In PackedLodVertex::half: topR | topG << 8 is a texture painted over this top face.
inline constexpr uint8_t kHalfOverlayBit = 0x08;

/// What a surface is made of; picks the block texture of a far quad.
enum class BlockLook : uint16_t { Plain, Grass, SnowyGrass, Sand, Snow, Stone, Dirt, Leaves, Water };
/// A look of kTypedLook + n draws texture layer n (tex_layers.hpp) instead.
inline constexpr int kTypedLook = 16;

/// Mobile-optimized 16-byte aligned vertex for OpenGL ES 3.0.
/// Cuts memory bandwidth by ~33-55% compared to 24-36 byte standard terrain vertices.
struct alignas(4) PackedLodVertex {
    int16_t  x;               // Section-local X in quarter-blocks (0..4096) or block units
    int16_t  y;               // Section-local Y in world blocks (kMinWorldY..kMaxWorldY)
    int16_t  z;               // Section-local Z in quarter-blocks (0..4096) or block units
    uint8_t  r;               // Linear/sRGB base color R (biome-tinted)
    uint8_t  g;               // G
    uint8_t  b;               // B
    uint8_t  a;               // A (255 opaque, <255 water/translucent)
    uint8_t  flagsAndNormal;  // bits 0..2 = FaceDir, bit 6 = water, bit 7 = skirt
    uint8_t  light;           // (skyLight << 4) | blockLight (0..15 each)
    uint8_t  ao;              // Ambient occlusion factor (0..255, 255 = unoccluded)
    uint8_t  lodMeta;         // Detail level
    uint16_t look;            // BlockLook
    // topR..B: colour of the block's top (grass fringe on sides). half: bits 0..2 move x, y, z back
    // by half a block (slabs, stairs).
    uint8_t  topR{0}, topG{0}, topB{0}, half{0};
};

static_assert(sizeof(PackedLodVertex) == 20, "PackedLodVertex must stay 20 bytes");

/// Unique coordinate of an LOD section in the hierarchical grid.
struct SectionPos {
    LodLevel level{LodLevel::Lod0};
    int32_t  x{0}; // Section index at this LOD level
    int32_t  z{0};

    bool operator==(const SectionPos& other) const noexcept {
        return level == other.level && x == other.x && z == other.z;
    }

    int32_t worldMinX() const noexcept { return x * sectionSpanBlocks(level); }
    int32_t worldMinZ() const noexcept { return z * sectionSpanBlocks(level); }
    int32_t worldCenterX() const noexcept { return worldMinX() + sectionSpanBlocks(level) / 2; }
    int32_t worldCenterZ() const noexcept { return worldMinZ() + sectionSpanBlocks(level) / 2; }
};

struct SectionPosHash {
    size_t operator()(const SectionPos& p) const noexcept {
        uint64_t h = static_cast<uint64_t>(static_cast<uint8_t>(p.level));
        h = (h * 0x9E3779B97F4A7C15ULL) ^ (static_cast<uint32_t>(p.x) + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2));
        h = (h * 0x9E3779B97F4A7C15ULL) ^ (static_cast<uint32_t>(p.z) + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2));
        return static_cast<size_t>(h);
    }
};

struct Vec3f {
    float x{0.0f}, y{0.0f}, z{0.0f};
};

struct Vec3d {
    double x{0.0}, y{0.0}, z{0.0};
};

struct Vec4f {
    float x{0.0f}, y{0.0f}, z{0.0f}, w{0.0f};
};

/// 5-plane frustum (left, right, bottom, top, front) in camera-relative draw space.
/// Adapted from Distant-Horizons-Bedrock Frustum5: avoids near/far plane assumptions
/// across different depth ranges (OpenGL ES [-1,1] vs reversed-Z).
struct Frustum5 {
    bool valid{false};
    std::array<Vec4f, 5> planes{};

    /// Matrix m is column-major 4x4 (proj * view).
    static Frustum5 fromColumnMajorVP(const std::array<float, 16>& m) noexcept {
        auto row = [&](int r) -> Vec4f {
            return {m[r], m[4 + r], m[8 + r], m[12 + r]};
        };
        const Vec4f r0 = row(0);
        const Vec4f r1 = row(1);
        const Vec4f r3 = row(3);

        auto add = [](const Vec4f& a, const Vec4f& b) -> Vec4f {
            return {a.x + b.x, a.y + b.y, a.z + b.z, a.w + b.w};
        };
        auto sub = [](const Vec4f& a, const Vec4f& b) -> Vec4f {
            return {a.x - b.x, a.y - b.y, a.z - b.z, a.w - b.w};
        };

        Frustum5 f;
        f.planes[0] = add(r3, r0); // Left
        f.planes[1] = sub(r3, r0); // Right
        f.planes[2] = add(r3, r1); // Bottom
        f.planes[3] = sub(r3, r1); // Top
        f.planes[4] = r3;          // In front of camera (w > 0)
        f.valid = true;
        for (const auto& p : f.planes) {
            if (!std::isfinite(p.x + p.y + p.z + p.w)) {
                f.valid = false;
                break;
            }
        }
        return f;
    }

    bool intersectsAabb(const Vec3f& lo, const Vec3f& hi) const noexcept {
        if (!valid) return true;
        for (const auto& p : planes) {
            const float px = (p.x >= 0.0f) ? hi.x : lo.x;
            const float py = (p.y >= 0.0f) ? hi.y : lo.y;
            const float pz = (p.z >= 0.0f) ? hi.z : lo.z;
            if (p.x * px + p.y * py + p.z * pz + p.w < 0.0f) {
                return false;
            }
        }
        return true;
    }
};

struct RuntimeStats {
    uint64_t cachedSections{0};
    uint64_t cacheMemoryBytes{0};
    uint64_t visibleOpaqueSections{0};
    uint64_t visibleWaterSections{0};
    uint64_t culledSections{0};
    uint64_t submittedOpaqueTriangles{0};
    uint64_t submittedWaterTriangles{0};
    uint64_t drawCalls{0};
    float    landReachBlocks{0};   // farthest land section drawn
    float    waterReachBlocks{0};  // farthest water section drawn
    bool     quadLimitHit{false};
    uint64_t uploadsThisFrame{0};
    uint64_t pendingJobs{0};
    uint64_t completedMeshes{0};
    double   avgMeshBuildMs{0.0};
    double   qualityScale{1.0};
};

/// Fast lock-free-copyable 2D bitmap of currently-loaded vanilla chunks around the player.
/// Replaces 60,000+ per-quad mutex/hash lookups per frame with a single ~3KB memcpy + O(1) array read.
struct LoadedChunkGrid {
    static constexpr int32_t kRadius       = 28;
    static constexpr int32_t kDim          = kRadius * 2 + 1;
    static constexpr uint8_t kCellRaw      = 1u; // LevelChunk* exists in memory, not yet verified solid
    static constexpr uint8_t kCellVerified = 2u; // Verified solid real terrain (always hide LOD)

    int32_t centerChunkX{0};
    int32_t centerChunkZ{0};
    int32_t minLoadedX{1};
    int32_t maxLoadedX{0};
    int32_t minLoadedZ{1};
    int32_t maxLoadedZ{0};
    bool    valid{false};  // True only when at least one verified-solid chunk is marked
    bool    hasRaw{false}; // True when at least one raw/unverified LevelChunk* is marked
    std::array<uint8_t, kDim * kDim> cells{};

    void reset(int32_t cx, int32_t cz) noexcept {
        centerChunkX = cx;
        centerChunkZ = cz;
        minLoadedX = 1;
        maxLoadedX = 0;
        minLoadedZ = 1;
        maxLoadedZ = 0;
        valid = false;
        hasRaw = false;
        cells.fill(0);
    }

    void markRaw(int32_t cx, int32_t cz) noexcept {
        const int32_t dx = cx - centerChunkX + kRadius;
        const int32_t dz = cz - centerChunkZ + kRadius;
        if (dx < 0 || dx >= kDim || dz < 0 || dz >= kDim) return;
        cells[static_cast<size_t>(dx * kDim + dz)] |= kCellRaw;
        hasRaw = true;
    }

    void mark(int32_t cx, int32_t cz) noexcept {
        const int32_t dx = cx - centerChunkX + kRadius;
        const int32_t dz = cz - centerChunkZ + kRadius;
        if (dx < 0 || dx >= kDim || dz < 0 || dz >= kDim) return;
        cells[static_cast<size_t>(dx * kDim + dz)] |= static_cast<uint8_t>(kCellRaw | kCellVerified);
        hasRaw = true;
        if (!valid) {
            minLoadedX = maxLoadedX = cx;
            minLoadedZ = maxLoadedZ = cz;
            valid = true;
        } else {
            if (cx < minLoadedX) minLoadedX = cx;
            if (cx > maxLoadedX) maxLoadedX = cx;
            if (cz < minLoadedZ) minLoadedZ = cz;
            if (cz > maxLoadedZ) maxLoadedZ = cz;
        }
    }

    bool contains(int32_t cx, int32_t cz) const noexcept {
        if (!valid) return false;
        if (cx < minLoadedX || cx > maxLoadedX || cz < minLoadedZ || cz > maxLoadedZ) return false;
        const int32_t dx = cx - centerChunkX + kRadius;
        const int32_t dz = cz - centerChunkZ + kRadius;
        if (dx < 0 || dx >= kDim || dz < 0 || dz >= kDim) return false;
        return (cells[static_cast<size_t>(dx * kDim + dz)] & kCellVerified) != 0;
    }

    bool isRawLoaded(int32_t cx, int32_t cz) const noexcept {
        if (!hasRaw) return false;
        const int32_t dx = cx - centerChunkX + kRadius;
        const int32_t dz = cz - centerChunkZ + kRadius;
        if (dx < 0 || dx >= kDim || dz < 0 || dz >= kDim) return false;
        return (cells[static_cast<size_t>(dx * kDim + dz)] & kCellRaw) != 0;
    }

    bool intersectsChunkRange(int32_t minCX, int32_t maxCX, int32_t minCZ, int32_t maxCZ) const noexcept {
        if (!valid) return false;
        return !(maxCX < minLoadedX || minCX > maxLoadedX || maxCZ < minLoadedZ || minCZ > maxLoadedZ);
    }

    bool anyLoadedInRange(int32_t minCX, int32_t maxCX, int32_t minCZ, int32_t maxCZ) const noexcept {
        if (!intersectsChunkRange(minCX, maxCX, minCZ, maxCZ)) return false;
        const int32_t x0 = (minCX > minLoadedX) ? minCX : minLoadedX;
        const int32_t x1 = (maxCX < maxLoadedX) ? maxCX : maxLoadedX;
        const int32_t z0 = (minCZ > minLoadedZ) ? minCZ : minLoadedZ;
        const int32_t z1 = (maxCZ < maxLoadedZ) ? maxCZ : maxLoadedZ;
        for (int32_t cx = x0; cx <= x1; ++cx) {
            for (int32_t cz = z0; cz <= z1; ++cz) {
                if (contains(cx, cz)) return true;
            }
        }
        return false;
    }
};

} // namespace bedrock_lod
