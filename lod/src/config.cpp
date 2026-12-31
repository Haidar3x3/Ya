#include "bedrock_lod/config.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace bedrock_lod {
namespace {

std::string trim(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

bool findJsonValue(const std::string& json, const std::string& key, std::string& outRaw) {
    const std::string needle = "\"" + key + "\"";
    const size_t kpos = json.find(needle);
    if (kpos == std::string::npos) return false;
    const size_t colon = json.find(':', kpos + needle.size());
    if (colon == std::string::npos) return false;
    size_t start = colon + 1;
    while (start < json.size() && std::isspace(static_cast<unsigned char>(json[start]))) ++start;
    if (start >= json.size()) return false;

    if (json[start] == '"') {
        size_t end = start + 1;
        while (end < json.size()) {
            if (json[end] == '\\') { end += 2; continue; }
            if (json[end] == '"') break;
            ++end;
        }
        outRaw = json.substr(start + 1, end - start - 1);
        return true;
    }

    size_t end = start;
    while (end < json.size() && json[end] != ',' && json[end] != '}' && json[end] != '\n') ++end;
    outRaw = trim(json.substr(start, end - start));
    return true;
}

void parseBool(const std::string& json, const std::string& key, bool& target) {
    std::string raw;
    if (!findJsonValue(json, key, raw)) return;
    if (raw == "true") target = true;
    else if (raw == "false") target = false;
}

void parseInt(const std::string& json, const std::string& key, int& target, int lo, int hi) {
    std::string raw;
    if (!findJsonValue(json, key, raw)) return;
    char* end = nullptr;
    const long v = std::strtol(raw.c_str(), &end, 10);
    if (end != raw.c_str()) {
        target = static_cast<int>(std::clamp<long>(v, lo, hi));
    }
}

void parseFloat(const std::string& json, const std::string& key, float& target, float lo, float hi) {
    std::string raw;
    if (!findJsonValue(json, key, raw)) return;
    char* end = nullptr;
    const float v = std::strtof(raw.c_str(), &end);
    if (end != raw.c_str()) {
        target = std::clamp(v, lo, hi);
    }
}

void parseString(const std::string& json, const std::string& key, std::string& target) {
    std::string raw;
    if (!findJsonValue(json, key, raw)) return;
    target = raw;
}

} // namespace

void LodConfig::applyRecommendedPreset() noexcept {
    version                     = 5;
    enabled                     = true;
    lodRenderDistanceBlocks     = 512;
    lod0MaxDistance             = 176;
    lod1MaxDistance             = 272;
    lod2MaxDistance             = 384;
    lod3MaxDistance             = 512;
    detailFullBlocks            = 48;
    detailMediumBlocks          = 128;
    detailLowBlocks             = 240;
    transitionHysteresis        = 0.08f;
    enableSkirts                = true;
    enableGreedyMeshing         = true;
    enableVerticalGreedyMeshing = true;
    enableCaveCulling           = true;
    caveCullingHeight           = 48;
    enableWaterPass             = true;
    enableFogHandover           = true;
    enableDitherTransition      = true;
    enableMicroTexture          = true;
    colorVibrance               = 1.00f;
    fadeStartRatio              = 0.90f;
    hideRadiusChunks            = 0;
    lodBrightnessPercent        = 100;
    fadeEndRatio                = 1.02f;
    lodDepthBias                = 0.06f;
    waterLevelInset             = 0.125f;
    skirtInsetBlocks            = 0.08f;
    biomeBlendRadius            = 1;
    maxUploadsPerFrame          = 10;
    maxQuadsPerFrame            = 40000;
    dynamicQualityScaling       = false;
    enableDiskCache             = true;
    enableDistantWorldGen       = true;
    enableBorderStitching       = true;
    autoPauseNonOverworld       = true;
    enableStructureScan         = true;
    autoCrackWhenEnoughBits     = true;
    enableRenderDragonWorldHook = true;
    enableFogOverride           = true;
    enableChunkCapture          = true;
    strictChunkSolidCheck       = true;
    fillBlankLoadedChunks       = true;
    emptyChunkRetryTicks        = 40;
    chunkCaptureBudgetPerTick   = 2;
}

bool LodConfig::loadFromFile(const std::string& path) {
    std::ifstream in(path);
    if (!in.is_open()) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string json = ss.str();

    parseInt(json, "version", version, 1, 100);
    parseBool(json, "enabled", enabled);
    parseInt(json, "lodRenderDistanceBlocks", lodRenderDistanceBlocks, 128, 4096);
    parseInt(json, "lod0MaxDistance", lod0MaxDistance, 64, 1024);
    parseInt(json, "lod1MaxDistance", lod1MaxDistance, 128, 1536);
    parseInt(json, "lod2MaxDistance", lod2MaxDistance, 192, 2048);
    parseInt(json, "lod3MaxDistance", lod3MaxDistance, 256, 3072);
    parseInt(json, "detailFullBlocks", detailFullBlocks, 16, 512);
    parseInt(json, "detailMediumBlocks", detailMediumBlocks, 16, 1024);
    parseInt(json, "detailLowBlocks", detailLowBlocks, 16, 2048);
    parseFloat(json, "transitionHysteresis", transitionHysteresis, 0.0f, 0.4f);

    parseBool(json, "enableSkirts", enableSkirts);
    parseBool(json, "enableGreedyMeshing", enableGreedyMeshing);
    parseBool(json, "enableVerticalGreedyMeshing", enableVerticalGreedyMeshing);
    parseBool(json, "enableCaveCulling", enableCaveCulling);
    parseInt(json, "caveCullingHeight", caveCullingHeight, -64, 256);
    parseBool(json, "enableWaterPass", enableWaterPass);
    parseInt(json, "lodBrightnessPercent", lodBrightnessPercent, 50, 130);
    parseInt(json, "hideRadiusChunks", hideRadiusChunks, 0, 28);
    parseBool(json, "enableFogHandover", enableFogHandover);
    parseBool(json, "enableDitherTransition", enableDitherTransition);
    parseBool(json, "enableMicroTexture", enableMicroTexture);
    parseFloat(json, "colorVibrance", colorVibrance, 0.80f, 1.40f);
    parseFloat(json, "fadeStartRatio", fadeStartRatio, 0.2f, 1.5f);
    parseFloat(json, "fadeEndRatio", fadeEndRatio, 0.3f, 2.0f);
    parseFloat(json, "lodDepthBias", lodDepthBias, 0.0f, 0.45f);
    parseFloat(json, "waterLevelInset", waterLevelInset, 0.02f, 0.30f);
    parseFloat(json, "skirtInsetBlocks", skirtInsetBlocks, 0.02f, 0.25f);
    parseInt(json, "biomeBlendRadius", biomeBlendRadius, 0, 2);

    parseInt(json, "workerThreads", workerThreads, 0, 8);
    parseInt(json, "maxUploadsPerFrame", maxUploadsPerFrame, 1, 64);
    parseInt(json, "maxQuadsPerFrame", maxQuadsPerFrame, 2000, 80000);
    parseInt(json, "maxCacheMemoryMB", maxCacheMemoryMB, 16, 512);
    parseBool(json, "dynamicQualityScaling", dynamicQualityScaling);
    parseFloat(json, "targetFrameMs", targetFrameMs, 8.0f, 66.7f);
    parseBool(json, "enableDiskCache", enableDiskCache);

    parseBool(json, "enableDistantWorldGen", enableDistantWorldGen);
    parseBool(json, "enableBorderStitching", enableBorderStitching);
    parseBool(json, "autoPauseNonOverworld", autoPauseNonOverworld);
    parseString(json, "worldSeedOverride", worldSeedOverride);
    parseBool(json, "enableStructureScan", enableStructureScan);
    parseBool(json, "autoCrackWhenEnoughBits", autoCrackWhenEnoughBits);

    parseBool(json, "enableRenderDragonWorldHook", enableRenderDragonWorldHook);
    parseBool(json, "enableFogOverride", enableFogOverride);
    parseBool(json, "enableChunkCapture", enableChunkCapture);
    parseBool(json, "strictChunkSolidCheck", strictChunkSolidCheck);
    parseBool(json, "fillBlankLoadedChunks", fillBlankLoadedChunks);
    parseBool(json, "realTextures", realTextures);
    parseInt(json, "emptyChunkRetryTicks", emptyChunkRetryTicks, 10, 400);
    parseInt(json, "chunkCaptureBudgetPerTick", chunkCaptureBudgetPerTick, 1, 16);
    parseBool(json, "enableEglHook", enableEglHook);
    parseBool(json, "enableDemoTerrainFeed", enableDemoTerrainFeed);
    parseString(json, "hookProfilePath", hookProfilePath);
    parseString(json, "logLevel", logLevel);

    // Ensure monotonic ring thresholds.
    lod1MaxDistance = std::max(lod1MaxDistance, lod0MaxDistance + 32);
    lod2MaxDistance = std::max(lod2MaxDistance, lod1MaxDistance + 32);
    lod3MaxDistance = std::max(lod3MaxDistance, lod2MaxDistance + 32);
    lodRenderDistanceBlocks = std::max(lodRenderDistanceBlocks, lod3MaxDistance);
    return true;
}

bool LodConfig::saveToFile(const std::string& path) const {
    std::ofstream out(path, std::ios::trunc);
    if (!out.is_open()) return false;
    out << "{\n"
        << "  \"version\": " << version << ",\n"
        << "  \"enabled\": " << (enabled ? "true" : "false") << ",\n"
        << "  \"lodRenderDistanceBlocks\": " << lodRenderDistanceBlocks << ",\n"
        << "  \"lod0MaxDistance\": " << lod0MaxDistance << ",\n"
        << "  \"lod1MaxDistance\": " << lod1MaxDistance << ",\n"
        << "  \"lod2MaxDistance\": " << lod2MaxDistance << ",\n"
        << "  \"lod3MaxDistance\": " << lod3MaxDistance << ",\n"
        << "  \"detailFullBlocks\": " << detailFullBlocks << ",\n"
        << "  \"detailMediumBlocks\": " << detailMediumBlocks << ",\n"
        << "  \"detailLowBlocks\": " << detailLowBlocks << ",\n"
        << "  \"transitionHysteresis\": " << transitionHysteresis << ",\n"
        << "  \"enableSkirts\": " << (enableSkirts ? "true" : "false") << ",\n"
        << "  \"enableGreedyMeshing\": " << (enableGreedyMeshing ? "true" : "false") << ",\n"
        << "  \"enableVerticalGreedyMeshing\": " << (enableVerticalGreedyMeshing ? "true" : "false") << ",\n"
        << "  \"enableCaveCulling\": " << (enableCaveCulling ? "true" : "false") << ",\n"
        << "  \"caveCullingHeight\": " << caveCullingHeight << ",\n"
        << "  \"enableWaterPass\": " << (enableWaterPass ? "true" : "false") << ",\n"
        << "  \"lodBrightnessPercent\": " << lodBrightnessPercent << ",\n"
        << "  \"hideRadiusChunks\": " << hideRadiusChunks << ",\n"
        << "  \"enableFogHandover\": " << (enableFogHandover ? "true" : "false") << ",\n"
        << "  \"enableDitherTransition\": " << (enableDitherTransition ? "true" : "false") << ",\n"
        << "  \"enableMicroTexture\": " << (enableMicroTexture ? "true" : "false") << ",\n"
        << "  \"colorVibrance\": " << colorVibrance << ",\n"
        << "  \"fadeStartRatio\": " << fadeStartRatio << ",\n"
        << "  \"fadeEndRatio\": " << fadeEndRatio << ",\n"
        << "  \"lodDepthBias\": " << lodDepthBias << ",\n"
        << "  \"waterLevelInset\": " << waterLevelInset << ",\n"
        << "  \"skirtInsetBlocks\": " << skirtInsetBlocks << ",\n"
        << "  \"biomeBlendRadius\": " << biomeBlendRadius << ",\n"
        << "  \"workerThreads\": " << workerThreads << ",\n"
        << "  \"maxUploadsPerFrame\": " << maxUploadsPerFrame << ",\n"
        << "  \"maxQuadsPerFrame\": " << maxQuadsPerFrame << ",\n"
        << "  \"maxCacheMemoryMB\": " << maxCacheMemoryMB << ",\n"
        << "  \"dynamicQualityScaling\": " << (dynamicQualityScaling ? "true" : "false") << ",\n"
        << "  \"targetFrameMs\": " << targetFrameMs << ",\n"
        << "  \"enableDiskCache\": " << (enableDiskCache ? "true" : "false") << ",\n"
        << "  \"enableDistantWorldGen\": " << (enableDistantWorldGen ? "true" : "false") << ",\n"
        << "  \"enableBorderStitching\": " << (enableBorderStitching ? "true" : "false") << ",\n"
        << "  \"autoPauseNonOverworld\": " << (autoPauseNonOverworld ? "true" : "false") << ",\n"
        << "  \"worldSeedOverride\": \"" << worldSeedOverride << "\",\n"
        << "  \"enableStructureScan\": " << (enableStructureScan ? "true" : "false") << ",\n"
        << "  \"autoCrackWhenEnoughBits\": " << (autoCrackWhenEnoughBits ? "true" : "false") << ",\n"
        << "  \"enableRenderDragonWorldHook\": " << (enableRenderDragonWorldHook ? "true" : "false") << ",\n"
        << "  \"enableFogOverride\": " << (enableFogOverride ? "true" : "false") << ",\n"
        << "  \"enableChunkCapture\": " << (enableChunkCapture ? "true" : "false") << ",\n"
        << "  \"strictChunkSolidCheck\": " << (strictChunkSolidCheck ? "true" : "false") << ",\n"
        << "  \"realTextures\": " << (realTextures ? "true" : "false") << ",\n"
        << "  \"fillBlankLoadedChunks\": " << (fillBlankLoadedChunks ? "true" : "false") << ",\n"
        << "  \"emptyChunkRetryTicks\": " << emptyChunkRetryTicks << ",\n"
        << "  \"chunkCaptureBudgetPerTick\": " << chunkCaptureBudgetPerTick << ",\n"
        << "  \"enableEglHook\": " << (enableEglHook ? "true" : "false") << ",\n"
        << "  \"enableDemoTerrainFeed\": " << (enableDemoTerrainFeed ? "true" : "false") << ",\n"
        << "  \"hookProfilePath\": \"" << hookProfilePath << "\",\n"
        << "  \"logLevel\": \"" << logLevel << "\"\n"
        << "}\n";
    return out.good();
}

std::string LodConfig::defaultConfigJson() {
    LodConfig cfg;
    std::ostringstream ss;
    ss << "{\n"
       << "  \"version\": " << cfg.version << ",\n"
       << "  \"enabled\": true,\n"
       << "  \"lodRenderDistanceBlocks\": " << cfg.lodRenderDistanceBlocks << ",\n"
       << "  \"lod0MaxDistance\": " << cfg.lod0MaxDistance << ",\n"
       << "  \"lod1MaxDistance\": " << cfg.lod1MaxDistance << ",\n"
       << "  \"lod2MaxDistance\": " << cfg.lod2MaxDistance << ",\n"
       << "  \"lod3MaxDistance\": " << cfg.lod3MaxDistance << ",\n"
       << "  \"detailFullBlocks\": " << cfg.detailFullBlocks << ",\n"
       << "  \"detailMediumBlocks\": " << cfg.detailMediumBlocks << ",\n"
       << "  \"detailLowBlocks\": " << cfg.detailLowBlocks << ",\n"
       << "  \"transitionHysteresis\": " << cfg.transitionHysteresis << ",\n"
       << "  \"enableSkirts\": true,\n"
       << "  \"enableGreedyMeshing\": true,\n"
       << "  \"enableVerticalGreedyMeshing\": true,\n"
       << "  \"enableCaveCulling\": true,\n"
       << "  \"caveCullingHeight\": 48,\n"
       << "  \"enableWaterPass\": true,\n"
       << "  \"enableFogHandover\": true,\n"
       << "  \"enableDitherTransition\": true,\n"
       << "  \"enableMicroTexture\": true,\n"
       << "  \"colorVibrance\": " << cfg.colorVibrance << ",\n"
       << "  \"fadeStartRatio\": " << cfg.fadeStartRatio << ",\n"
       << "  \"fadeEndRatio\": " << cfg.fadeEndRatio << ",\n"
       << "  \"lodDepthBias\": " << cfg.lodDepthBias << ",\n"
       << "  \"waterLevelInset\": " << cfg.waterLevelInset << ",\n"
       << "  \"skirtInsetBlocks\": " << cfg.skirtInsetBlocks << ",\n"
       << "  \"biomeBlendRadius\": " << cfg.biomeBlendRadius << ",\n"
       << "  \"workerThreads\": " << cfg.workerThreads << ",\n"
       << "  \"maxUploadsPerFrame\": " << cfg.maxUploadsPerFrame << ",\n"
       << "  \"maxQuadsPerFrame\": " << cfg.maxQuadsPerFrame << ",\n"
       << "  \"maxCacheMemoryMB\": 96,\n"
       << "  \"dynamicQualityScaling\": " << (cfg.dynamicQualityScaling ? "true" : "false") << ",\n"
       << "  \"targetFrameMs\": 16.6,\n"
       << "  \"enableDiskCache\": true,\n"
       << "  \"enableDistantWorldGen\": true,\n"
       << "  \"enableBorderStitching\": true,\n"
       << "  \"autoPauseNonOverworld\": true,\n"
       << "  \"worldSeedOverride\": \"auto\",\n"
       << "  \"enableStructureScan\": true,\n"
       << "  \"autoCrackWhenEnoughBits\": true,\n"
       << "  \"enableRenderDragonWorldHook\": true,\n"
       << "  \"enableFogOverride\": true,\n"
       << "  \"enableChunkCapture\": true,\n"
       << "  \"strictChunkSolidCheck\": " << (cfg.strictChunkSolidCheck ? "true" : "false") << ",\n"
       << "  \"realTextures\": " << (cfg.realTextures ? "true" : "false") << ",\n"
       << "  \"fillBlankLoadedChunks\": " << (cfg.fillBlankLoadedChunks ? "true" : "false") << ",\n"
       << "  \"emptyChunkRetryTicks\": " << cfg.emptyChunkRetryTicks << ",\n"
       << "  \"chunkCaptureBudgetPerTick\": " << cfg.chunkCaptureBudgetPerTick << ",\n"
       << "  \"enableEglHook\": true,\n"
       << "  \"enableDemoTerrainFeed\": false,\n"
       << "  \"hookProfilePath\": \"hook_profiles.json\",\n"
       << "  \"logLevel\": \"info\"\n"
       << "}\n";
    return ss.str();
}

std::string LodConfig::defaultSchemaJson() {
    return R"JSON({
  "$schema": "https://json-schema.org/draft/2020-12/schema",
  "title": "BedrockLOD Settings",
  "description": "Mobile Terrain Level-of-Detail system for LeviLauncher (RenderDragon Tessellator + GLES 3.0).",
  "type": "object",
  "properties": {
    "version": { "type": "integer", "title": "Config Version", "readOnly": true },
    "enabled": { "type": "boolean", "title": "Enable LOD Rendering", "description": "Master toggle for distant terrain LOD rendering." },
    "lodRenderDistanceBlocks": { "type": "integer", "title": "Max LOD Distance (blocks)", "minimum": 128, "maximum": 4096 },
    "lod0MaxDistance": { "type": "integer", "title": "LOD 0 Max Distance", "minimum": 64, "maximum": 1024 },
    "lod1MaxDistance": { "type": "integer", "title": "LOD 1 Max Distance", "minimum": 128, "maximum": 1536 },
    "lod2MaxDistance": { "type": "integer", "title": "LOD 2 Max Distance", "minimum": 192, "maximum": 2048 },
    "detailFullBlocks": { "type": "integer", "title": "Full Detail Up To", "minimum": 16, "maximum": 512 },
    "detailMediumBlocks": { "type": "integer", "title": "Medium Detail Up To", "minimum": 16, "maximum": 1024 },
    "detailLowBlocks": { "type": "integer", "title": "Low Detail Up To", "minimum": 16, "maximum": 2048 },
    "lod3MaxDistance": { "type": "integer", "title": "LOD 3 Max Distance", "minimum": 256, "maximum": 3072 },
    "transitionHysteresis": { "type": "number", "title": "Transition Hysteresis", "minimum": 0.0, "maximum": 0.4 },
    "enableSkirts": { "type": "boolean", "title": "Boundary Skirts", "description": "Eliminates T-junction cracks between neighboring LOD levels." },
    "enableGreedyMeshing": { "type": "boolean", "title": "Greedy Quad Meshing", "description": "Merges coplanar matching top faces to slash triangle counts." },
    "enableVerticalGreedyMeshing": { "type": "boolean", "title": "Vertical Cliff Greedy Meshing", "description": "Merges adjacent cliff and skirt walls to keep more detail within frame budget." },
    "enableCaveCulling": { "type": "boolean", "title": "Cave / Underground Culling" },
    "caveCullingHeight": { "type": "integer", "title": "Cave Cull Height (Y)", "minimum": -64, "maximum": 256 },
    "enableWaterPass": { "type": "boolean", "title": "Water Surface Pass" },
    "enableFogHandover": { "type": "boolean", "title": "Atmospheric Fog Hand-over" },
    "enableDitherTransition": { "type": "boolean", "title": "Ordered Dither Fade" },
    "enableMicroTexture": { "type": "boolean", "title": "Voxel Micro-Texture Detail", "description": "Adds crisp procedural voxel grain to greedy quads so terrain looks textured instead of flat." },
    "colorVibrance": { "type": "number", "title": "Color Vibrance", "minimum": 0.80, "maximum": 1.40 },
    "lodDepthBias": { "type": "number", "title": "Depth Bias (Anti Z-Fight)", "minimum": 0.0, "maximum": 0.45 },
    "waterLevelInset": { "type": "number", "title": "Water Level Inset", "minimum": 0.02, "maximum": 0.30 },
    "skirtInsetBlocks": { "type": "number", "title": "Skirt Inset (Anti Z-Fight)", "minimum": 0.02, "maximum": 0.25 },
    "workerThreads": { "type": "integer", "title": "Background Worker Threads", "minimum": 0, "maximum": 8 },
    "maxUploadsPerFrame": { "type": "integer", "title": "GPU Uploads / Frame", "minimum": 1, "maximum": 64 },
    "maxQuadsPerFrame": { "type": "integer", "title": "Max Quads / Frame", "minimum": 2000, "maximum": 80000 },
    "maxCacheMemoryMB": { "type": "integer", "title": "Cache Memory Budget (MB)", "minimum": 16, "maximum": 512 },
    "dynamicQualityScaling": { "type": "boolean", "title": "Dynamic Quality Scaling" },
    "targetFrameMs": { "type": "number", "title": "Target Frame Time (ms)", "minimum": 8.0, "maximum": 66.7 },
    "enableDiskCache": { "type": "boolean", "title": "Persistent Disk Cache (.blod)" },
    "enableDistantWorldGen": { "type": "boolean", "title": "Generate Distant Terrain", "description": "Generates unvisited Overworld terrain beyond vanilla render distance using Minecraft 26.4 seed noise math (cubiomes)." },
    "enableBorderStitching": { "type": "boolean", "title": "Real Chunk Border Stitching", "description": "Smoothly anchors distant generated heights to real captured chunks." },
    "autoPauseNonOverworld": { "type": "boolean", "title": "Pause Gen in Nether/End", "description": "Automatically pauses Overworld cubiomes generation when inside the Nether or End." },
    "worldSeedOverride": { "type": "string", "title": "World Seed Override", "description": "Set to 'auto' to read RandomSeed from active world level.dat, or enter a numeric/text seed." },
    "enableStructureScan": { "type": "boolean", "title": "Scan Structures & Spawners", "description": "Passively scans loaded client chunks for structures and dungeons (SeedcrackerX-style) on crossplay servers." },
    "autoCrackWhenEnoughBits": { "type": "boolean", "title": "Auto-Crack Seed (>= 40 bits)", "description": "Runs the time-bounded lifter once 5+ liftable structures are gathered." },
    "biomeBlendRadius": { "type": "integer", "title": "Biome Color Blending", "minimum": 0, "maximum": 2 },
    "enableRenderDragonWorldHook": { "type": "boolean", "title": "RenderDragon World Pass Hook", "description": "Hooks LevelRenderer::render to draw 3D LOD terrain with Bedrock's camera and depth buffer." },
    "enableFogOverride": { "type": "boolean", "title": "Extend Vanilla Fog", "description": "Pushes Bedrock's near fog wall outward so distant LOD terrain remains visible." },
    "enableChunkCapture": { "type": "boolean", "title": "Live Terrain Capture", "description": "Samples loaded chunks from BlockSource and saves them to the .blod cache (overrides generated terrain)." },
    "strictChunkSolidCheck": { "type": "boolean", "title": "Verify Solid Chunks", "description": "Verifies real solid terrain before hiding LOD so empty/unmeshed chunks do not leave holes." },
    "fillBlankLoadedChunks": { "type": "boolean", "title": "Fill Blank Loaded Chunks", "description": "Draws depth-biased LOD0 only under unverified/blank chunks while ALWAYS hiding verified-solid real chunks." },
    "emptyChunkRetryTicks": { "type": "integer", "title": "Empty Chunk Retry Ticks", "minimum": 10, "maximum": 400 },
    "chunkCaptureBudgetPerTick": { "type": "integer", "title": "Chunk Capture Budget / Tick", "minimum": 1, "maximum": 16 },
    "enableEglHook": { "type": "boolean", "title": "Hook eglSwapBuffers (Fallback)" },
    "enableDemoTerrainFeed": { "type": "boolean", "title": "Legacy Smoke-Test Ring" }
  }
}
)JSON";
}

} // namespace bedrock_lod
