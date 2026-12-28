#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>
#include "bedrock_lod/lod_data.hpp"
#include "bedrock_lod/types.hpp"

namespace bedrock_lod {

/// Parsed metadata from a Minecraft Bedrock `level.dat` file (8-byte header + LE NBT).
struct BedrockLevelDatInfo {
    bool        valid{false};
    int64_t     seed{0};
    int64_t     lastPlayed{0};
    int32_t     generatorType{1}; // 0=old/limited, 1=infinite, 2=flat
    std::string levelName;
    std::string path;
};

/// Parses raw bytes of a Bedrock `level.dat` file (8-byte little-endian header + uncompressed LE NBT).
bool parseBedrockLevelDat(const uint8_t* data, size_t size, BedrockLevelDatInfo& out) noexcept;

/// Reads a `level.dat` file from disk.
bool readBedrockLevelDatFile(const std::string& filePath, BedrockLevelDatInfo& out);

/// Builds the list of candidate Android / LeviLauncher `minecraftWorlds` directories.
/// Folder of the world the game has open right now ("" if none).
std::string openMinecraftWorldDir();

std::vector<std::string> candidateMinecraftWorldsDirs(const std::string& modConfigDir,
                                                      const std::string& modDataDir);

/// Scans candidate `minecraftWorlds` directories and returns the most recently played world's info.
BedrockLevelDatInfo detectLatestWorldLevelDat(const std::vector<std::string>& worldsDirs);

/// Parses a signed 64-bit seed string (e.g. "-482910384712" or "123456").
/// Returns false if blank or invalid.
bool parseSeedString(const std::string& text, int64_t& outSeed) noexcept;

/// Thread-safe distant terrain generator powered by Minecraft 1.21 Xoroshiro128++
/// multi-noise biome & Overworld offset-spline math (vendored MIT `cubiomes`).
///
/// Generates unvisited terrain well beyond vanilla render distance directly from
/// the real world seed. Live-captured `BlockSource` chunks always take priority
/// over generated sections so player builds, edits, and caves remain exact.
class WorldGenLod {
public:
    explicit WorldGenLod(int64_t seed = 0, int32_t generatorType = 1);
    ~WorldGenLod();

    WorldGenLod(const WorldGenLod&) = delete;
    WorldGenLod& operator=(const WorldGenLod&) = delete;

    /// Updates the active world seed (immutable snapshot swapped safely for concurrent workers).
    void setSeed(int64_t seed, int32_t generatorType = 1);
    int64_t seed() const noexcept;
    int32_t generatorType() const noexcept;

    /// Samples a single world block column (wx, wz) for Overworld biome & surface height.
    void sampleSurface(int wx, int wz, int& outSurfaceY, int& outBiomeId,
                       uint8_t& outR, uint8_t& outG, uint8_t& outB,
                       bool& outIsFrozenWater, bool& outIsForest) const noexcept;

    /// Generates an LOD section at ANY level (0..4) with biome color blending & water depth tinting.
    /// When enableBorderStitching is true, smoothly anchors terrain heights near captured real chunks.
    LodSectionData generateSection(const SectionPos& pos, int biomeBlendRadius = 1, bool enableBorderStitching = true) const;

    /// Records the height offset between a real captured LOD0 section and the seed generator
    /// so neighboring unvisited sections stitch seamlessly without cliff walls.
    void recordRealAnchor(const LodSectionData& realSection) noexcept;

    /// Applies exact 1.21 biome colormap tinting to captured grass/foliage/water columns
    /// tagged with `kDataFlagNeedsBiomeTint` so real chunks match distant worldgen seamlessly.
    void tintCapturedSection(LodSectionData& realSection) const noexcept;

    /// Clears recorded real-chunk stitching anchors (called on world switch / cache reset).
    void clearRealAnchors() noexcept;

    /// Fast 1-cell border sampler for seamless stitching between adjacent generated sections.
    void sampleNeighborBorders(
        const SectionPos& pos,
        bool needNorth, bool needSouth, bool needWest, bool needEast,
        int16_t* northOpaqueY, int16_t* northWaterY,
        int16_t* southOpaqueY, int16_t* southWaterY,
        int16_t* westOpaqueY,  int16_t* westWaterY,
        int16_t* eastOpaqueY,  int16_t* eastWaterY) const noexcept;

    /// Returns a readable biome name for logging/tests.
    static const char* biomeName(int biomeId) noexcept;

private:
    struct Impl;
    Impl* mImpl{nullptr};
};

} // namespace bedrock_lod
