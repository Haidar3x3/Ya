#pragma once

#include <array>
#include <cstdint>
#include <vector>
#include "bedrock_lod/types.hpp"
#include "bedrock_lod/lod_data.hpp"

namespace bedrock_lod {

/// Cardinal neighbor array matching FaceDir horizontal order: [North, South, West, East].
struct NeighborSections {
    const LodSectionData* north{nullptr}; // -Z
    const LodSectionData* south{nullptr}; // +Z
    const LodSectionData* west{nullptr};  // -X
    const LodSectionData* east{nullptr};  // +X

    bool hasGenNorth{false};
    bool hasGenSouth{false};
    bool hasGenWest{false};
    bool hasGenEast{false};
    std::array<int16_t, kSectionCells> genNorthY{};
    std::array<int16_t, kSectionCells> genSouthY{};
    std::array<int16_t, kSectionCells> genWestY{};
    std::array<int16_t, kSectionCells> genEastY{};
    std::array<int16_t, kSectionCells> genNorthWaterY{};
    std::array<int16_t, kSectionCells> genSouthWaterY{};
    std::array<int16_t, kSectionCells> genWestWaterY{};
    std::array<int16_t, kSectionCells> genEastWaterY{};
};

struct MeshBuildOptions {
    bool  enableGreedyMeshing{true};
    bool  enableVerticalGreedyMeshing{true};
    bool  enableSkirts{true};
    bool  enableCaveCulling{true};
    int   caveCullingHeight{48};
    bool  enableWaterPass{true};
    bool  cullSubmergedBeds{true}; // Skips invisible opaque seabed columns fully surrounded by water
    int   skirtDepthBlocks{8}; // Downward border skirt depth to hide LOD cracks
    float colorSaturation{1.0f};
};

/// CPU-side generated mesh split into opaque & water/translucent indexed buffers.
struct LodSectionMesh {
    SectionPos pos{};
    uint64_t   revision{0};
    Vec3f      localMin{0.0f, 0.0f, 0.0f};
    Vec3f      localMax{0.0f, 0.0f, 0.0f};

    std::vector<PackedLodVertex> opaqueVertices;
    std::vector<uint32_t>        opaqueIndices;

    std::vector<PackedLodVertex> waterVertices;
    std::vector<uint32_t>        waterIndices;

    uint32_t opaqueTriangleCount() const noexcept {
        return static_cast<uint32_t>(opaqueIndices.size() / 3);
    }
    uint32_t waterTriangleCount() const noexcept {
        return static_cast<uint32_t>(waterIndices.size() / 3);
    }
    size_t byteSize() const noexcept {
        return opaqueVertices.size() * sizeof(PackedLodVertex)
             + opaqueIndices.size() * sizeof(uint32_t)
             + waterVertices.size() * sizeof(PackedLodVertex)
             + waterIndices.size() * sizeof(uint32_t);
    }
    bool empty() const noexcept {
        return opaqueIndices.empty() && waterIndices.empty();
    }
};

/// Converts a columnar LodSectionData into GPU-ready 16-byte PackedLodVertex buffers.
/// Implements:
///   - Neighbor-aware hidden face culling (internal + cross-section borders)
///   - Cave/strata height culling for mobile fillrate savings
///   - Greedy 2D quad merging for coplanar top/side faces with matching color & light
///   - Optional downward border skirts to eliminate T-junction gaps across LOD boundaries
///   - Separate opaque and translucent water passes
class TerrainSimplifier {
public:
    static LodSectionMesh buildMesh(
        const LodSectionData& self,
        const NeighborSections& neighbors,
        const MeshBuildOptions& options);

    /// Helper: builds a deterministic synthetic terrain section (mountains, valleys, lakes, trees)
    /// used strictly for standalone host tests & opt-in visual smoke-testing.
    static LodSectionData generateProceduralTestSection(const SectionPos& pos, uint32_t seed = 1337u);
};

} // namespace bedrock_lod
