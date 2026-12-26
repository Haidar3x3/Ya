#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace bedrock_lod {

/// MC 1.21 Overworld Uniform structure types supported by the SeedcrackerX-style lifter.
/// Constants verified directly against Cubitect/cubiomes `finders.c::getStructureConfig`.
enum class ScannedStructureType : uint8_t {
    DesertPyramid = 0,
    Igloo,
    JunglePyramid,
    SwampHut,
    PillagerOutpost,
    Shipwreck,
    OceanRuin,
    Count
};

struct StructureSpec {
    ScannedStructureType type;
    const char*          name;
    uint32_t             salt;
    int32_t              regionSize;   ///< Spacing in chunks
    int32_t              chunkRange;   ///< Spacing - separation (offset bound)
    double               bits;         ///< log2(chunkRange^2)
    uint32_t             liftModMask;  ///< 8 for range % 8 == 0, else 4 for range % 4 == 0
};

/// Returns the verified MC 1.18–1.21+ structure config (exact match to cubiomes/finders.c).
const StructureSpec& getStructureSpec(ScannedStructureType type) noexcept;
const char* structureTypeName(ScannedStructureType type) noexcept;

/// Represents a single observed structure placed by Java's 48-bit region LCG.
struct StructureObservation {
    ScannedStructureType type{ScannedStructureType::DesertPyramid};
    int32_t              chunkX{0};
    int32_t              chunkZ{0};
    int32_t              regionX{0};
    int32_t              regionZ{0};
    int32_t              offsetX{0};
    int32_t              offsetZ{0};

    static StructureObservation fromChunk(ScannedStructureType type, int32_t chunkX, int32_t chunkZ) noexcept;
};

/// Observed Overworld dungeon (mob spawner + cobblestone/mossy cobblestone floor pattern),
/// matching SeedcrackerX `DungeonFinder.java` geometry.
///
/// NOTE: On Java 1.18–1.21+ servers (including Geyser crossplay), Mojang switched dungeon
/// decorators to Xoroshiro128++, so floor-pattern reversal only cracks pre-1.18 servers.
/// We still record & persist dungeon floors for completeness and provide a pre-1.18 LCG checker.
struct DungeonObservation {
    int32_t              blockX{0};
    int32_t              blockY{0};
    int32_t              blockZ{0};
    int8_t               halfSizeX{3};      ///< 3 (7 wide) or 4 (9 wide)
    int8_t               halfSizeZ{3};      ///< 3 (7 deep) or 4 (9 deep)
    std::vector<uint8_t> floorCalls;        ///< 0=cobble, 1=mossy, 2=other solid, 3=air
    float                floorBits{0.0f};   ///< Information bits (cobble=2 bits, mossy~0.415 bits)
    bool                 isModernXoroshiro{true}; ///< True for 1.18–1.21+ servers

    /// Computes exact Shannon information bits of the cobble/mossy floor pattern.
    static float computeFloorBits(const std::vector<uint8_t>& calls) noexcept;

    /// Verifies whether a candidate Java 48-bit decorator RNG state reproduces this floor.
    /// (Matches pre-1.18 `ChunkRand.nextInt(4) == 0 -> cobble, else mossy`.)
    bool matchesPre118DecoratorState(uint64_t javaRngState48) const noexcept;
};

/// Observed biome sample used to narrow the upper 16 bits of the 64-bit world seed via cubiomes.
struct BiomeObservation {
    int32_t blockX{0};
    int32_t blockY{64};
    int32_t blockZ{0};
    int32_t cubiomesBiomeId{-1}; ///< cubiomes BiomeID (e.g. plains=1, desert=2, taiga=5...)
};

/// Result of running the SeedcrackerX-style structure-lifting solver.
struct SeedCrackResult {
    bool                  completed{false};
    bool                  timedOut{false};
    bool                  cancelled{false};
    std::vector<uint64_t> structureSeeds48; ///< Matching 48-bit structure seeds
    std::vector<int64_t>  worldSeeds64;     ///< Matching 64-bit world seeds after biome filter
    uint64_t              lowerCandidatesChecked{0};
    uint64_t              lowerCandidatesMatched{0};
    uint64_t              totalProbes{0};
    double                elapsedMs{0.0};
    std::string           message;
};

struct SeedCrackOptions {
    int      maxThreads{2};         ///< Worker threads (clamped 1..4 on mobile)
    uint64_t maxElapsedMs{15000};   ///< Soft wall-time guard so mobile phones don't overheat
    size_t   maxStructureSeeds{32}; ///< Stop collecting once more than this many match
    int      cubiomesVersion{0};    ///< 0 = MC_1_21_WD (default)
};

/// Thread-safe passive observation store & SeedcrackerX-style solver for crossplay servers
/// where `level.dat` is unavailable and `StartGamePacket` sends `-1` or `0` (e.g. Geyser).
class SeedScanner {
public:
    static constexpr double kMinLiftingBits = 40.0;
    static constexpr uint64_t kJavaLcgMul   = 0x5DEECE66DULL;
    static constexpr uint64_t kJavaLcgAdd   = 0xBULL;
    static constexpr uint64_t kJavaLcgMask  = (1ULL << 48) - 1ULL;

    /// Exact Java/cubiomes 48-bit feature chunk offset inside a region `(regX, regZ)`.
    static std::pair<int32_t, int32_t> featureOffsetInRegion(
        const StructureSpec& spec,
        uint64_t seed48,
        int32_t regX,
        int32_t regZ) noexcept;

    /// Returns true if `seed48` places the given structure at its exact observed chunk.
    static bool matchesStructure(uint64_t seed48, const StructureObservation& obs) noexcept;

    /// Returns true if a candidate `worldSeed` reproduces all recorded biome observations
    /// using cubiomes MC 1.21 Winter Drop noise.
    static bool matchesBiomes(int64_t worldSeed, const std::vector<BiomeObservation>& biomes) noexcept;

    /// Returns true if `rawSeed` looks like a real world seed rather than a Geyser/BDS spoof.
    static bool isUsableSeed(int64_t rawSeed) noexcept {
        return rawSeed != 0 && rawSeed != -1;
    }

    /// Adds a structure observation (deduplicated by type + region). Returns true if new.
    bool addStructure(const StructureObservation& obs);

    /// Adds a dungeon/spawner observation (deduplicated by spawner block pos). Returns true if new.
    bool addDungeon(const DungeonObservation& obs);

    /// Adds a biome observation (deduplicated per 16x16 chunk). Returns true if new.
    bool addBiomeSample(int32_t blockX, int32_t blockY, int32_t blockZ, int32_t cubiomesBiomeId);

    void clear();

    double liftingBits() const noexcept;
    size_t structureCount() const noexcept;
    size_t dungeonCount() const noexcept;
    size_t biomeCount() const noexcept;

    std::vector<StructureObservation> structures() const;
    std::vector<DungeonObservation> dungeons() const;
    std::vector<BiomeObservation> biomes() const;

    /// Runs SeedcrackerX `TimeMachine::pokeLifting()` in parallel C++20:
    ///   - Uses `% 8` (20-bit lift) when all observations have `chunkRange % 8 == 0`,
    ///     else `% 4` (19-bit lift).
    ///   - Optionally restricts search to `[startUpper, endUpper)` for unit tests & sharding.
    ///   - Filters the remaining upper 16 bits (`0..65535`) with cubiomes when biomes exist.
    SeedCrackResult solveLifting(
        const SeedCrackOptions& opts = {},
        std::atomic<bool>* cancelFlag = nullptr,
        uint64_t debugUpperMaskOverride = 0) const;

    /// Exhaustively checks upper 16 bits (`0..65535`) over a known 48-bit structure seed
    /// against recorded cubiomes biome samples.
    static std::vector<int64_t> filterUpper16BitsWithBiomes(
        uint64_t structureSeed48,
        const std::vector<BiomeObservation>& biomes,
        std::atomic<bool>* cancelFlag = nullptr);

    /// Persists gathered structures, dungeons, and biome samples to JSON.
    bool saveToFile(const std::string& path) const;
    bool loadFromFile(const std::string& path);

    /// Returns a compact human-readable status summary for logs / ModMenu.
    std::string summaryLine() const;

private:
    std::vector<StructureObservation> mStructures;
    std::vector<DungeonObservation>   mDungeons;
    std::vector<BiomeObservation>     mBiomes;
};

} // namespace bedrock_lod
