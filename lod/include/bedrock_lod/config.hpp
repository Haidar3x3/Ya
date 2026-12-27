#pragma once

#include <cstdint>
#include <string>

namespace bedrock_lod {

struct LodConfig {
    int         version{1};
    bool        enabled{true};

    // Distance rings in blocks (radius from player camera).
    // Vanilla render distance acts as inner clip boundary.
    int         lodRenderDistanceBlocks{640};
    int         lod0MaxDistance{224};
    int         lod1MaxDistance{336};
    int         lod2MaxDistance{464};
    int         lod3MaxDistance{576};
    float       transitionHysteresis{0.12f}; // +/-12% hysteresis prevents ring thrashing

    // Visual quality, anti-Z-fighting & transitions
    bool        enableSkirts{true};                // Eliminates T-junction cracks between LOD levels
    bool        enableGreedyMeshing{true};         // Merges adjacent coplanar identical-material top faces
    bool        enableVerticalGreedyMeshing{true}; // Merges adjacent cliff/wall faces to cut quad count
    bool        enableCaveCulling{true};           // Skips buried strata below caveCullingHeight
    int         caveCullingHeight{48};             // World Y threshold for deep underground culling
    bool        enableWaterPass{true};             // Separate water pass
    bool        enableFogHandover{true};           // Smooth fog blend matching Bedrock sky fog
    bool        enableHeightFog{true};               // Elevation haze: misty valleys, crisp peaks
    bool        enableNoiseTexture{true};            // Distance-faded block-grid noise
    bool        enableDitherTransition{true};      // 4x4 Bayer ordered dither at vanilla hand-off
    bool        enableMicroTexture{true};          // Procedural voxel pixel-grain sub-texturing on greedy quads
    float       colorVibrance{1.14f};              // Chroma boost (0.80..1.40) so vertex-color LOD matches Bedrock vibrancy
    float       fadeStartRatio{0.88f};             // Fraction of vanilla render distance to begin fade
    float       fadeEndRatio{1.02f};               // Full LOD opacity at this ratio
    float       lodDepthBias{0.09f};               // Base downward depth bias (blocks) to prevent Z-fighting
    float       waterLevelInset{0.125f};           // Water top inset below integer block top (1/8 block)
    float       skirtInsetBlocks{0.05f};           // Tight inward border skirt inset to avoid coplanar Z-fighting without seam slits
    int         biomeBlendRadius{1};               // 0..2 box smooth across neighboring biome colors

    // Mobile performance budgets
    int         workerThreads{0};            // 0 = auto (half of cores, clamped 1..4)
    int         maxUploadsPerFrame{14};      // GPU/tessellator upload budget per frame (avoids empty holes)
    int         maxQuadsPerFrame{24000};     // Render-thread Tessellator quad cap per frame (headroom + smooth FPS)
    int         maxCacheMemoryMB{96};        // CPU LOD cache budget in megabytes
    bool        dynamicQualityScaling{true}; // Adapt LOD distances to stay under targetFrameMs
    float       targetFrameMs{16.6f};        // 60 FPS target (set 33.3 for 30 FPS battery saver)
    bool        enableDiskCache{true};       // Persist captured real chunks (.blod files)

    // Distant world generation (unvisited terrain beyond vanilla render distance)
    bool        enableDistantWorldGen{true}; // Generate unvisited terrain using cubiomes 1.21 seed math
    bool        enableBorderStitching{true}; // Smoothly anchor generated terrain to real captured edges
    bool        autoPauseNonOverworld{true}; // Pause Overworld cubiomes gen in Nether/End
    std::string worldSeedOverride{"auto"};   // "auto" reads active world level.dat RandomSeed; or enter seed

    // Java crossplay passive seed scanner (SeedcrackerX-style structure + spawner scan)
    bool        enableStructureScan{true};     // Passively scan loaded chunks for structures & spawners
    bool        autoCrackWhenEnoughBits{true}; // Launch time-bounded lifter once >= 40 lifting bits are found

    // Hooks & diagnostics
    bool        enableRenderDragonWorldHook{true}; // Hook LevelRenderer::render + Tessellator world pass
    bool        enableFogOverride{true};           // Push vanilla fog end outward so distant LODs are visible
    bool        enableChunkCapture{true};          // Sample real BlockSource terrain into .blod cache
    bool        strictChunkSolidCheck{true};       // Verify a chunk has real solid/water blocks before masking LOD
    bool        fillBlankLoadedChunks{false};      // Optional depth-offset LOD0 behind loaded chunks (off by default to prevent spawn overdraw)
    int         emptyChunkRetryTicks{40};          // Retry unpopulated/empty chunks after N ticks (not 1200)
    int         chunkCaptureBudgetPerTick{2};      // Max loaded chunks scanned per client tick (smooth frame times)
    bool        enableEglHook{false};               // Fallback/lifecycle eglSwapBuffers hook
    bool        enableDemoTerrainFeed{false};      // Legacy smoke-test ring (superseded by enableDistantWorldGen)
    std::string hookProfilePath{"hook_profiles.json"};
    std::string logLevel{"info"};

    bool loadFromFile(const std::string& path);
    bool saveToFile(const std::string& path) const;
    static std::string defaultConfigJson();
    static std::string defaultSchemaJson();
};

} // namespace bedrock_lod
