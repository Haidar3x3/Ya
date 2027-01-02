#pragma once

#include "bedrock_lod/tree_models.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>
#include "bedrock_lod/types.hpp"

namespace bedrock_lod {

// FullDataPoint reserved flag bits (stored in bits 56..63).
static constexpr uint8_t kDataFlagGrassSide = 1u << 0; // Grass/moss top -> dirt collar + stone cliff sides
static constexpr uint8_t kDataFlagFoliage   = 1u << 1; // Leaf canopy block (keep foliage tone on sides)
static constexpr uint8_t kDataFlagSandCliff      = 1u << 2; // Sandstone/sand strata on cliffs
static constexpr uint8_t kDataFlagSnowCliff      = 1u << 3; // Snow cap over slate cliff stone
static constexpr uint8_t kDataFlagNeedsBiomeTint = 1u << 4; // Captured grass/foliage/water awaiting biome colormap tint
static constexpr uint8_t kDataFlagHalf           = 1u << 6; // Bottom slab: top half a block lower
static constexpr uint8_t kDataFlagStair          = 1u << 7; // Stairs: half a block plus a step
static constexpr uint8_t kDataFlagUnknownBlock   = 1u << 5; // Unrecognized block fallback (avoid emitting giant grey slabs)

/// 64-bit packed columnar data span inspired by Distant Horizons FullDataPoint.
/// Bit layout (LSB -> MSB):
///   bits  0..23 (24): RGB color (R in 0..7, G in 8..15, B in 16..23)
///   bits 24..33 (10): height in blocks (0..1023)
///   bits 34..43 (10): relative minY from kMinWorldY (0..1023)
///   bits 44..47 ( 4): BlockMaterialClass (Air/Opaque/Water/Translucent/Foliage/Emissive)
///   bits 48..51 ( 4): blockLight (0..15)
///   bits 52..55 ( 4): skyLight (0..15)
///   bits 56..63 ( 8): reserved flags (bit 0 = grass/foliage side tint)
struct FullDataPoint {
    uint64_t packed{0};

    static constexpr uint64_t kRgbMask    = 0xFFFFFFULL;
    static constexpr int      kHeightOff  = 24;
    static constexpr uint64_t kHeightMask = 0x3FFULL;
    static constexpr int      kMinYOff    = 34;
    static constexpr uint64_t kMinYMask   = 0x3FFULL;
    static constexpr int      kMatOff     = 44;
    static constexpr uint64_t kMatMask    = 0xFULL;
    static constexpr int      kBlockLOff  = 48;
    static constexpr int      kSkyLOff    = 52;
    static constexpr uint64_t kLightMask  = 0xFULL;
    static constexpr int      kFlagsOff   = 56;

    static constexpr FullDataPoint empty() noexcept { return {0}; }

    static constexpr FullDataPoint make(
        uint8_t r, uint8_t g, uint8_t b,
        int minY, int height,
        BlockMaterialClass mat,
        uint8_t blockLight, uint8_t skyLight,
        uint8_t flags = 0) noexcept
    {
        const uint64_t rgb = static_cast<uint64_t>(r)
                           | (static_cast<uint64_t>(g) << 8)
                           | (static_cast<uint64_t>(b) << 16);
        const int clampedRelMin = (minY - kMinWorldY < 0) ? 0
                                : (minY - kMinWorldY > 1023 ? 1023 : (minY - kMinWorldY));
        const int clampedH = (height < 0) ? 0 : (height > 1023 ? 1023 : height);

        uint64_t d = rgb & kRgbMask;
        d |= (static_cast<uint64_t>(clampedH) & kHeightMask) << kHeightOff;
        d |= (static_cast<uint64_t>(clampedRelMin) & kMinYMask) << kMinYOff;
        d |= (static_cast<uint64_t>(static_cast<uint8_t>(mat)) & kMatMask) << kMatOff;
        d |= (static_cast<uint64_t>(blockLight) & kLightMask) << kBlockLOff;
        d |= (static_cast<uint64_t>(skyLight) & kLightMask) << kSkyLOff;
        d |= (static_cast<uint64_t>(flags) & 0xFFULL) << kFlagsOff;
        return {d};
    }

    constexpr uint8_t r() const noexcept { return static_cast<uint8_t>(packed & 0xFFULL); }
    constexpr uint8_t g() const noexcept { return static_cast<uint8_t>((packed >> 8) & 0xFFULL); }
    constexpr uint8_t b() const noexcept { return static_cast<uint8_t>((packed >> 16) & 0xFFULL); }
    constexpr int height() const noexcept { return static_cast<int>((packed >> kHeightOff) & kHeightMask); }
    constexpr int relMinY() const noexcept { return static_cast<int>((packed >> kMinYOff) & kMinYMask); }
    constexpr int minY() const noexcept { return relMinY() + kMinWorldY; }
    constexpr int maxY() const noexcept { return minY() + height(); }
    constexpr BlockMaterialClass material() const noexcept {
        return static_cast<BlockMaterialClass>((packed >> kMatOff) & kMatMask);
    }
    constexpr uint8_t blockLight() const noexcept { return static_cast<uint8_t>((packed >> kBlockLOff) & kLightMask); }
    constexpr uint8_t skyLight() const noexcept { return static_cast<uint8_t>((packed >> kSkyLOff) & kLightMask); }
    constexpr uint8_t flags() const noexcept { return static_cast<uint8_t>((packed >> kFlagsOff) & 0xFFULL); }
    constexpr bool isEmpty() const noexcept { return material() == BlockMaterialClass::Air || height() == 0; }
    constexpr bool isWater() const noexcept { return material() == BlockMaterialClass::Water; }
    constexpr bool isOpaque() const noexcept {
        const auto m = material();
        return m == BlockMaterialClass::OpaqueSolid || m == BlockMaterialClass::Emissive;
    }
};

/// One vertical column of non-empty spans stored top-down (highest Y first).
struct DataColumn {
    std::vector<FullDataPoint> spans;
    uint16_t groundTex{0};  // texture id of the top solid block, 0 = pick by colour
    uint16_t leafTex{0};    // texture id of the canopy
    uint16_t decorTex{0};   // plant or petals standing on the column

    int topOpaqueY() const noexcept;
    int topWaterY() const noexcept;
    const FullDataPoint* topOpaque() const noexcept;
    const FullDataPoint* topWater() const noexcept;
    size_t heapBytes() const noexcept { return spans.capacity() * sizeof(FullDataPoint); }
};

/// A snow layer on the ground: the top solid block shows as snowed.
inline void coverWithSnow(DataColumn& col) noexcept {
    for (auto& sp : col.spans) {
        if (!sp.isOpaque()) continue;
        sp = FullDataPoint::make(238, 244, 250, sp.minY(), sp.maxY() - sp.minY(), sp.material(), sp.blockLight(),
                                 sp.skyLight(), kDataFlagSnowCliff);
        col.groundTex = 0;  // picked by colour: snow on top, snowed edge below
        return;
    }
}

/// A 16x16 columnar LOD section with revision tracking and neighbor-safe immutable snapshots.
struct LodSectionData {
    SectionPos pos{};
    uint64_t   revision{1};
    bool       hasWater{false};
    bool       isGenerated{false};
    int32_t    minY{kMaxWorldY};
    int32_t    maxY{kMinWorldY};
    std::array<DataColumn, kSectionCells * kSectionCells> columns{};
    std::vector<trees::Instance> trees;  // generated terrain only; captured trees are in the columns

    static constexpr int colIndex(int x, int z) noexcept { return x * kSectionCells + z; }

    DataColumn& at(int x, int z) noexcept { return columns[colIndex(x, z)]; }
    const DataColumn& at(int x, int z) const noexcept { return columns[colIndex(x, z)]; }

    void recomputeBounds() noexcept;
    size_t estimateMemoryBytes() const noexcept;
};

/// Merges 4 child columns (2x2 footprint) into a single coarser parent column while preserving
/// water layers over solid beds and vertical height discontinuities (overhangs/cliffs).
DataColumn mergeColumns2x2(
    const DataColumn& c00,
    const DataColumn& c10,
    const DataColumn& c01,
    const DataColumn& c11);

/// Downsamples up to 4 child sections of level (L-1) into one parent section of level L.
/// Missing children are safely skipped.
LodSectionData downsampleToParent(
    const SectionPos& parentPos,
    const std::array<const LodSectionData*, 4>& children);

} // namespace bedrock_lod
