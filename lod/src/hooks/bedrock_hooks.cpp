#include "bedrock_lod/bedrock_hooks.hpp"
#include "bedrock_lod/platform_android.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#if defined(__ANDROID__)
#include <EGL/egl.h>
#include <dlfcn.h>
#include <link.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

#if defined(__ANDROID__) && defined(BEDROCK_LOD_USE_PRELOADER)
#include <pl/memory/Hook.hpp>
#include <pl/memory/Signature.hpp>
#include <pl/memory/Vtable.hpp>
#endif

namespace bedrock_lod {

bool isNonTerrainClutterName(const std::string& fullName) noexcept {
    std::string_view name = fullName;
    if (name.rfind("minecraft:", 0) == 0) {
        name.remove_prefix(10);
    }
    if (name.empty() || name == "air" || name == "cave_air" || name == "void_air" ||
        name == "structure_void" || name == "light_block") {
        return true;
    }
    return name == "tall_grass" || name == "short_grass" || name == "grass" ||
           name == "fern" || name == "large_fern" || name == "dead_bush" ||
           name == "deadbush" || name == "double_plant" || name == "snow_layer" ||
           name == "dandelion" || name == "poppy" || name == "blue_orchid" ||
           name == "allium" || name == "azure_bluet" || name == "tulip" ||
           name == "oxeye_daisy" || name == "cornflower" || name == "lily_of_the_valley" ||
           name == "wither_rose" || name == "sunflower" || name == "lilac" ||
           name == "rose_bush" || name == "peony" || name == "pink_petals" ||
           name == "wildflowers" || name == "leaf_litter" ||
           name == "short_dry_grass" || name == "tall_dry_grass" ||
           name == "bush" || name == "firefly_bush" || name == "cactus_flower" ||
           name == "eyeblossom" || name == "open_eyeblossom" || name == "closed_eyeblossom" ||
           name == "pale_hanging_moss" || name == "resin_clump" ||
           name == "icicle" || name == "ice_crystal" || name == "pointed_dripstone" ||
           name == "pitcher_plant" || name == "torchflower" || name == "spore_blossom" ||
           name == "hanging_roots" || name == "small_dripleaf" || name == "big_dripleaf" ||
           name == "azalea" || name == "flowering_azalea" ||
           name == "tall_seagrass" || name == "sculk_vein" || name == "sea_pickle" ||
           name == "nether_sprouts" || name == "warped_roots" || name == "crimson_roots" ||
           name == "cave_vines" ||
           name == "sweet_berry_bush" || name == "wheat" || name == "carrots" ||
           name == "potatoes" || name == "beetroot" || name == "sugar_cane" ||
           name == "reeds" || name == "bamboo_sapling" || name == "torch" ||
           name == "soul_torch" || name == "redstone_torch" || name == "lantern" ||
           name == "soul_lantern" || name == "rail" || name == "golden_rail" ||
           name == "detector_rail" || name == "activator_rail" || name == "vine" ||
           name == "glow_lichen" || name == "waterlily" || name == "seagrass" ||
           name == "tallgrass" || name == "kelp" || name == "red_flower" ||
           name == "yellow_flower" || name == "brown_mushroom" || name == "red_mushroom" ||
           name.find("sapling") != std::string_view::npos ||
           name.find("carpet") != std::string_view::npos ||
           name.find("pressure_plate") != std::string_view::npos ||
           name.find("button") != std::string_view::npos ||
           name.find("sign") != std::string_view::npos ||
           name.find("fence") != std::string_view::npos ||
           name.find("flower") != std::string_view::npos ||
           name.find("tulip") != std::string_view::npos ||
           name.find("coral_fan") != std::string_view::npos ||
           name.find("web") != std::string_view::npos;
}

ClassifiedBlock classifyBedrockBlockName(const std::string& fullName) noexcept {
    std::string_view name = fullName;
    if (name.rfind("minecraft:", 0) == 0) {
        name.remove_prefix(10);
    }

    if (name.empty() || name == "air" || name == "cave_air" || name == "void_air" ||
        name == "structure_void" || name == "light_block") {
        return {0, 0, 0, BlockMaterialClass::Air, 0};
    }
    if (name.find("water") != std::string_view::npos || name == "bubble_column") {
        return {54, 146, 230, BlockMaterialClass::Water, kDataFlagNeedsBiomeTint};
    }
    if (name.find("lava") != std::string_view::npos) {
        return {236, 98, 26, BlockMaterialClass::Emissive, 0};
    }
    if (name == "glowstone" || name == "sea_lantern" || name == "shroomlight" ||
        name == "magma" || name == "magma_block" || name == "jack_o_lantern" ||
        name == "ochre_froglight" || name == "verdant_froglight" || name == "pearlescent_froglight") {
        return {242, 204, 114, BlockMaterialClass::Emissive, 0};
    }
    if (name.find("brittle_ice") != std::string_view::npos) {
        return {132, 178, 232, BlockMaterialClass::OpaqueSolid, kDataFlagSnowCliff};
    }
    if (name.find("packed_ice") != std::string_view::npos) {
        return {142, 184, 236, BlockMaterialClass::OpaqueSolid, kDataFlagSnowCliff};
    }
    if (name.find("blue_ice") != std::string_view::npos) {
        return {114, 168, 244, BlockMaterialClass::OpaqueSolid, kDataFlagSnowCliff};
    }
    if (name.find("snow") != std::string_view::npos || name == "powder_snow") {
        return {238, 244, 250, BlockMaterialClass::OpaqueSolid, kDataFlagSnowCliff};
    }
    if (name.find("ice") != std::string_view::npos) {
        return {154, 198, 238, BlockMaterialClass::OpaqueSolid, kDataFlagSnowCliff};
    }
    if (name == "pale_moss_block") {
        return {108, 118, 102, BlockMaterialClass::OpaqueSolid, kDataFlagGrassSide};
    }
    if (name == "grass_block" || name == "grass" || name == "moss_block") {
        return {126, 174, 70, BlockMaterialClass::OpaqueSolid,
                static_cast<uint8_t>(kDataFlagGrassSide | kDataFlagNeedsBiomeTint)};
    }
    if (name.find("pale_oak_leaves") != std::string_view::npos) {
        return {108, 114, 102, BlockMaterialClass::Foliage, kDataFlagFoliage};
    }
    if (name.find("pale_oak") != std::string_view::npos) {
        return {214, 210, 204, BlockMaterialClass::OpaqueSolid, 0};
    }
    if (name.find("resin") != std::string_view::npos || name == "creaking_heart") {
        return {214, 114, 48, BlockMaterialClass::OpaqueSolid, 0};
    }
    if (name.find("spruce_leaves") != std::string_view::npos) {
        return {66, 108, 68, BlockMaterialClass::Foliage, kDataFlagFoliage};
    }
    if (name.find("birch_leaves") != std::string_view::npos) {
        return {112, 152, 68, BlockMaterialClass::Foliage, kDataFlagFoliage};
    }
    if (name.find("jungle_leaves") != std::string_view::npos) {
        return {66, 146, 40, BlockMaterialClass::Foliage,
                static_cast<uint8_t>(kDataFlagFoliage | kDataFlagNeedsBiomeTint)};
    }
    if (name.find("mangrove_leaves") != std::string_view::npos) {
        return {88, 128, 48, BlockMaterialClass::Foliage,
                static_cast<uint8_t>(kDataFlagFoliage | kDataFlagNeedsBiomeTint)};
    }
    if (name.find("dark_oak_leaves") != std::string_view::npos) {
        return {58, 102, 38, BlockMaterialClass::Foliage,
                static_cast<uint8_t>(kDataFlagFoliage | kDataFlagNeedsBiomeTint)};
    }
    if (name.find("acacia_leaves") != std::string_view::npos || name.find("savanna") != std::string_view::npos) {
        return {142, 144, 62, BlockMaterialClass::Foliage,
                static_cast<uint8_t>(kDataFlagFoliage | kDataFlagNeedsBiomeTint)};
    }
    if (name.find("cherry_leaves") != std::string_view::npos) {
        return {236, 164, 192, BlockMaterialClass::Foliage, kDataFlagFoliage};
    }
    if (name.find("azalea_leaves") != std::string_view::npos) {
        return {98, 140, 62, BlockMaterialClass::Foliage, kDataFlagFoliage};
    }
    if (name.find("leaves") != std::string_view::npos) {
        return {82, 138, 52, BlockMaterialClass::Foliage,
                static_cast<uint8_t>(kDataFlagFoliage | kDataFlagNeedsBiomeTint)};
    }
    if (name.find("cactus") != std::string_view::npos) {
        return {82, 128, 52, BlockMaterialClass::Foliage, kDataFlagFoliage};
    }
    if (name.find("mycelium") != std::string_view::npos) {
        return {114, 98, 106, BlockMaterialClass::OpaqueSolid, kDataFlagGrassSide};
    }
    if (name.find("podzol") != std::string_view::npos) {
        return {108, 82, 54, BlockMaterialClass::OpaqueSolid, kDataFlagGrassSide};
    }
    if (name.find("red_sandstone") != std::string_view::npos || name.find("red_sand") != std::string_view::npos) {
        return {192, 108, 62, BlockMaterialClass::OpaqueSolid, kDataFlagSandCliff};
    }
    if (name.find("sandstone") != std::string_view::npos) {
        return {208, 192, 146, BlockMaterialClass::OpaqueSolid, kDataFlagSandCliff};
    }
    if (name.find("sand") != std::string_view::npos) {
        return {214, 200, 154, BlockMaterialClass::OpaqueSolid, kDataFlagSandCliff};
    }
    if (name.find("orange_terracotta") != std::string_view::npos) {
        return {172, 86, 48, BlockMaterialClass::OpaqueSolid, 0};
    }
    if (name.find("red_terracotta") != std::string_view::npos) {
        return {148, 64, 48, BlockMaterialClass::OpaqueSolid, 0};
    }
    if (name.find("yellow_terracotta") != std::string_view::npos) {
        return {186, 134, 62, BlockMaterialClass::OpaqueSolid, 0};
    }
    if (name.find("white_terracotta") != std::string_view::npos) {
        return {206, 178, 162, BlockMaterialClass::OpaqueSolid, 0};
    }
    if (name.find("brown_terracotta") != std::string_view::npos) {
        return {92, 60, 42, BlockMaterialClass::OpaqueSolid, 0};
    }
    if (name.find("terracotta") != std::string_view::npos) {
        return {164, 98, 72, BlockMaterialClass::OpaqueSolid, 0};
    }
    if (name.find("packed_mud") != std::string_view::npos || name.find("mud_bricks") != std::string_view::npos) {
        return {136, 106, 82, BlockMaterialClass::OpaqueSolid, 0};
    }
    if (name.find("dirt") != std::string_view::npos || name.find("mud") != std::string_view::npos ||
        name.find("farmland") != std::string_view::npos || name.find("soul_soil") != std::string_view::npos) {
        return {126, 94, 66, BlockMaterialClass::OpaqueSolid, 0};
    }
    if (name.find("gravel") != std::string_view::npos) {
        return {130, 126, 122, BlockMaterialClass::OpaqueSolid, 0};
    }
    if (name.find("prismarine") != std::string_view::npos) {
        return {96, 152, 148, BlockMaterialClass::OpaqueSolid, 0};
    }
    if (name.find("copper") != std::string_view::npos) {
        return (name.find("oxidized") != std::string_view::npos || name.find("weathered") != std::string_view::npos)
            ? ClassifiedBlock{94, 152, 134, BlockMaterialClass::OpaqueSolid, 0}
            : ClassifiedBlock{186, 112, 82, BlockMaterialClass::OpaqueSolid, 0};
    }
    if (name.find("deepslate") != std::string_view::npos || name.find("basalt") != std::string_view::npos ||
        name.find("blackstone") != std::string_view::npos || name.find("obsidian") != std::string_view::npos) {
        return {78, 80, 88, BlockMaterialClass::OpaqueSolid, 0};
    }
    if (name.find("tuff") != std::string_view::npos) {
        return {108, 110, 104, BlockMaterialClass::OpaqueSolid, 0};
    }
    if (name.find("dripstone") != std::string_view::npos) {
        return {132, 108, 92, BlockMaterialClass::OpaqueSolid, 0};
    }
    if (name.find("granite") != std::string_view::npos) {
        return {148, 108, 92, BlockMaterialClass::OpaqueSolid, 0};
    }
    if (name.find("calcite") != std::string_view::npos) {
        return {224, 222, 218, BlockMaterialClass::OpaqueSolid, 0};
    }
    if (name.find("diorite") != std::string_view::npos ||
        name.find("quartz") != std::string_view::npos) {
        return {196, 196, 198, BlockMaterialClass::OpaqueSolid, 0};
    }
    if (name.find("bricks") != std::string_view::npos && name.find("stone") == std::string_view::npos) {
        return {152, 88, 72, BlockMaterialClass::OpaqueSolid, 0};
    }
    if (name.find("andesite") != std::string_view::npos || name.find("cobblestone") != std::string_view::npos ||
        name.find("stone") != std::string_view::npos || name.find("bedrock") != std::string_view::npos) {
        return {128, 129, 132, BlockMaterialClass::OpaqueSolid, 0};
    }
    if (name.find("hay_block") != std::string_view::npos) {
        return {178, 152, 54, BlockMaterialClass::OpaqueSolid, 0};
    }
    if (name.find("dark_oak") != std::string_view::npos) {
        return {74, 52, 34, BlockMaterialClass::OpaqueSolid, 0};
    }
    if (name.find("spruce") != std::string_view::npos) {
        return {92, 68, 46, BlockMaterialClass::OpaqueSolid, 0};
    }
    if (name.find("birch") != std::string_view::npos) {
        return {196, 188, 168, BlockMaterialClass::OpaqueSolid, 0};
    }
    if (name.find("acacia") != std::string_view::npos) {
        return {166, 98, 56, BlockMaterialClass::OpaqueSolid, 0};
    }
    if (name.find("cherry") != std::string_view::npos) {
        return {208, 166, 160, BlockMaterialClass::OpaqueSolid, 0};
    }
    if (name.find("mangrove") != std::string_view::npos) {
        return {114, 62, 52, BlockMaterialClass::OpaqueSolid, 0};
    }
    if (name.find("log") != std::string_view::npos || name.find("wood") != std::string_view::npos ||
        name.find("planks") != std::string_view::npos) {
        return {138, 108, 72, BlockMaterialClass::OpaqueSolid, 0};
    }
    if (name.find("clay") != std::string_view::npos) {
        return {154, 160, 174, BlockMaterialClass::OpaqueSolid, 0};
    }
    if (name.find("amethyst") != std::string_view::npos) {
        return {136, 98, 186, BlockMaterialClass::OpaqueSolid, 0};
    }
    if (name.find("netherrack") != std::string_view::npos) {
        return {112, 46, 44, BlockMaterialClass::OpaqueSolid, 0};
    }
    if (name.find("crimson") != std::string_view::npos) {
        return {126, 44, 58, BlockMaterialClass::OpaqueSolid, 0};
    }
    if (name.find("warped") != std::string_view::npos) {
        return {48, 114, 112, BlockMaterialClass::OpaqueSolid, 0};
    }
    if (name.find("end_stone") != std::string_view::npos) {
        return {212, 214, 164, BlockMaterialClass::OpaqueSolid, 0};
    }
    return {126, 128, 126, BlockMaterialClass::OpaqueSolid, 0};
}

namespace {

// Verified Android ARM64 offsets from QYCottage/BedrockTools (commit 590e49e, 2026-12-18).
namespace Offsets {
    constexpr size_t LevelRenderer_Player            = 0x440;
    constexpr size_t LRP_FogColorRed                 = 0x424;
    constexpr size_t LRP_FogColorGreen               = 0x428;
    constexpr size_t LRP_FogColorBlue                = 0x42C;
    constexpr size_t LRP_BaseFogStart                = 0x434;
    constexpr size_t LRP_BaseFogEnd                  = 0x438;
    constexpr size_t LRP_CurrentFogDensityMax        = 0x45C;
    constexpr size_t LRP_CamPos                      = 0x61C;
    // Note: 0x1030 (SelectionOverlayMaterial) uses alpha blend + depthWrite=false (causes ghosting);
    // always use opaque 0x1090 (SelectionBoxMaterial) instead.
    constexpr size_t LRP_SelectionBoxMaterial        = 0x1090;
    constexpr size_t ScreenContext_Tessellator       = 0xB0;
    constexpr size_t Actor_Dimension                 = 0x1E0;
    constexpr size_t Actor_StateVectorComponent      = 0x230;
    constexpr size_t Actor_RotationComponent         = 0x240;
    constexpr size_t Dimension_BlockSource           = 0xD0;
    constexpr size_t BlockSource_MaxHeight           = 0x40;
    constexpr size_t BlockSource_MinHeight           = 0x42;
    constexpr size_t Block_BlockType                 = 0x68;
    constexpr size_t BlockType_NameInfo              = 0x88;
    constexpr size_t NameInfo_FullName               = 0x48;
    constexpr size_t HashedString_String             = 0x8;
    constexpr size_t HashedString_Kind               = 0x20;
}

struct ChunkKey {
    int32_t x{0}, z{0};
    bool operator==(const ChunkKey& o) const noexcept { return x == o.x && z == o.z; }
};
struct ChunkKeyHash {
    size_t operator()(const ChunkKey& k) const noexcept {
        return (static_cast<uint64_t>(static_cast<uint32_t>(k.x)) << 32) ^ static_cast<uint32_t>(k.z);
    }
};

// Live snapshot of currently-loaded vanilla chunks so LodRenderer NEVER overlaps real terrain.
std::mutex gLoadedChunksMutex;
std::unordered_set<ChunkKey, ChunkKeyHash> gLoadedVanillaChunks;
LoadedChunkGrid gLoadedChunkGrid{};
std::atomic<float> gLoadedVanillaRadiusBlocks{128.0f};

std::string extractJsonStringField(const std::string& json, const std::string& key) {
    const std::string needle = "\"" + key + "\"";
    const size_t kpos = json.find(needle);
    if (kpos == std::string::npos) return {};
    const size_t colon = json.find(':', kpos + needle.size());
    if (colon == std::string::npos) return {};
    const size_t q1 = json.find('"', colon + 1);
    if (q1 == std::string::npos) return {};
    const size_t q2 = json.find('"', q1 + 1);
    if (q2 == std::string::npos) return {};
    return json.substr(q1 + 1, q2 - q1 - 1);
}

bool extractJsonBoolField(const std::string& json, const std::string& key, bool fallback) {
    const std::string needle = "\"" + key + "\"";
    const size_t kpos = json.find(needle);
    if (kpos == std::string::npos) return fallback;
    const size_t colon = json.find(':', kpos + needle.size());
    if (colon == std::string::npos) return fallback;
    const size_t nl = json.find('\n', colon + 1);
    const size_t tpos = json.find("true", colon + 1);
    const size_t fpos = json.find("false", colon + 1);
    if (tpos != std::string::npos && (nl == std::string::npos || tpos < nl)) return true;
    if (fpos != std::string::npos && (nl == std::string::npos || fpos < nl)) return false;
    return fallback;
}

int extractJsonIntField(const std::string& json, const std::string& key, int fallback) {
    const std::string needle = "\"" + key + "\"";
    const size_t kpos = json.find(needle);
    if (kpos == std::string::npos) return fallback;
    const size_t colon = json.find(':', kpos + needle.size());
    if (colon == std::string::npos) return fallback;
    char* end = nullptr;
    const long v = std::strtol(json.c_str() + colon + 1, &end, 10);
    return (end != json.c_str() + colon + 1) ? static_cast<int>(v) : fallback;
}

#if defined(__ANDROID__)
inline bool isValidPtr(const void* p) noexcept {
    return reinterpret_cast<uintptr_t>(p) >= 0x10000ULL;
}

struct BlockPos {
    int32_t x{0}, y{0}, z{0};
};

struct ChunkPos {
    int32_t x{0}, z{0};
};

struct Vec3Raw {
    float x{0}, y{0}, z{0};
};

using EglSwapBuffersFn    = EGLBoolean (*)(EGLDisplay, EGLSurface);
using RenderLevelFn       = void (*)(void* levelRenderer, void* screenContext, void* view);
using SetupFogPlayerFn    = void (*)(void* levelRendererPlayer, void* screenContext, float a3);
using ClientUpdateFn      = bool (*)(void* clientInstance, bool a1, bool a2);
using GetLocalPlayerFn    = void* (*)(void* clientInstance);
using GetRegionFn         = void* (*)(void* clientInstance);
using GetBlockFn          = const void* (*)(void* blockSource, const BlockPos& pos);
using GetChunkFn          = void* (*)(void* blockSource, const ChunkPos& pos);
using GetDimensionIdFn    = int (*)(void* blockSource);

EglSwapBuffersFn gOrigEglSwapBuffers = nullptr;
void*            gEglSwapTarget      = nullptr;

RenderLevelFn    gOrigRenderLevel    = nullptr;
void*            gRenderLevelTarget  = nullptr;

SetupFogPlayerFn gOrigSetupFog       = nullptr;
void*            gSetupFogTarget     = nullptr;

ClientUpdateFn   gOrigClientUpdate   = nullptr;
void*            gClientUpdateTarget = nullptr;
ClientUpdateFn*  gClientUpdateVtableSlot = nullptr;

GetLocalPlayerFn gGetLocalPlayer     = nullptr;
GetRegionFn      gGetRegion          = nullptr;
GetBlockFn       gGetBlock           = nullptr;
GetChunkFn       gGetChunk           = nullptr;
GetDimensionIdFn gGetDimensionId     = nullptr;

TessellatorFns   gTessFns{};

std::atomic<bool>     gFogOverrideEnabled{true};
std::atomic<bool>     gChunkCaptureEnabled{true};
std::atomic<bool>     gStrictChunkSolidCheck{true};
std::atomic<int>      gEmptyChunkRetryTicks{40};
std::atomic<bool>     gStructureScanEnabled{true};
std::atomic<int>      gCaptureBudgetPerTick{6};
std::atomic<int>      gLodMaxDistBlocks{640};
std::atomic<int>      gCurrentDimensionId{0};
std::atomic<float>    gLastVanillaFogStart{96.0f};
std::atomic<float>    gLastVanillaFogEnd{128.0f};
std::atomic<float>    gCameraFwdX{0.0f};
std::atomic<float>    gCameraFwdZ{1.0f};
std::atomic<float>    gCameraHorizWeight{1.0f};
std::atomic<bool>     gHasCameraForward{false};
std::atomic<uint64_t> gWorldRenderCount{0};
std::atomic<uint64_t> gClientTickCount{0};
std::atomic<uint64_t> gCapturedChunkCount{0};
std::atomic<const void*> gCachedAirBlock{nullptr};

BedrockHooks::FrameCallback            gFrameCb;
BedrockHooks::WorldRenderCallback      gWorldRenderCb;
BedrockHooks::ChunkSectionCallback     gChunkSectionCb;
BedrockHooks::PlayerPosCallback        gPlayerPosCb;
BedrockHooks::StructureFoundCallback   gStructureCb;
BedrockHooks::DungeonFoundCallback     gDungeonCb;
BedrockHooks::DimensionChangedCallback gDimensionCb;

struct CapturedChunkState {
    uint64_t lastTick{0};
    bool     hasTerrain{false};
};

std::mutex gCaptureMutex;
std::unordered_map<ChunkKey, CapturedChunkState, ChunkKeyHash> gCapturedStateByChunk;
std::unordered_set<ChunkKey, ChunkKeyHash> gVerifiedChunks;
std::unordered_set<ChunkKey, ChunkKeyHash> gScannedStructureChunks;

std::unordered_map<ChunkKey, uint64_t, ChunkKeyHash> gLastEmptyProbeTick;

inline bool isPlausibleBlockName(std::string_view sv) noexcept {
    if (sv.size() < 2 || sv.size() >= 192) return false;
    for (unsigned char c : sv) {
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '_' || c == ':' || c == '-' || c == '.' || c == '/')) {
            return false;
        }
    }
    return true;
}

std::string tryReadLibcxxString(const void* addr) noexcept {
    if (!isValidPtr(addr)) return {};
    const auto* raw = static_cast<const uint8_t*>(addr);

    // 1. Standard libc++ little-endian ABI v1: bit 0 of byte 0 is __is_long_.
    const uint8_t b0 = raw[0];
    if ((b0 & 1u) == 0u) {
        const size_t ssoLen = static_cast<size_t>(b0 >> 1);
        if (ssoLen >= 2 && ssoLen <= 22 && raw[1 + ssoLen] == 0) {
            std::string_view sv(reinterpret_cast<const char*>(raw + 1), ssoLen);
            if (isPlausibleBlockName(sv)) return std::string(sv);
        }
    } else {
        uint64_t cap = 0, len = 0;
        const char* ptr = nullptr;
        std::memcpy(&cap, raw, 8);
        std::memcpy(&len, raw + 8, 8);
        std::memcpy(&ptr, raw + 16, 8);
        if (len >= 2 && len < 192 && cap >= len && isValidPtr(ptr)) {
            std::string_view sv(ptr, static_cast<size_t>(len));
            if (isPlausibleBlockName(sv)) return std::string(sv);
        }
    }

    // 2. Alternate libc++ layout: bit 7 of byte 23 is __is_long_.
    const uint8_t b23 = raw[23];
    if ((b23 & 0x80u) == 0u) {
        if (b23 >= 2 && b23 <= 22 && raw[b23] == 0) {
            std::string_view sv(reinterpret_cast<const char*>(raw), b23);
            if (isPlausibleBlockName(sv)) return std::string(sv);
        }
    } else {
        const char* ptr = nullptr;
        uint64_t len = 0;
        std::memcpy(&ptr, raw, 8);
        std::memcpy(&len, raw + 8, 8);
        if (len >= 2 && len < 192 && isValidPtr(ptr)) {
            std::string_view sv(ptr, static_cast<size_t>(len));
            if (isPlausibleBlockName(sv)) return std::string(sv);
        }
    }
    return {};
}

std::string readHashedBlockName(const void* block) {
    if (!isValidPtr(block)) return {};
    const auto* bbytes = static_cast<const std::byte*>(block);
    const void* blockType = *reinterpret_cast<void* const*>(bbytes + Offsets::Block_BlockType);
    if (!isValidPtr(blockType)) return {};
    const auto* tbytes = static_cast<const std::byte*>(blockType);
    const auto* namePtr = tbytes + Offsets::BlockType_NameInfo + Offsets::NameInfo_FullName;
    const uint32_t kind = *reinterpret_cast<const uint32_t*>(namePtr + Offsets::HashedString_Kind);
    if (kind == 1) {
        const auto* sv = reinterpret_cast<const std::string_view*>(namePtr + Offsets::HashedString_String);
        if (sv->size() >= 2 && sv->size() < 192 && isValidPtr(sv->data()) && isPlausibleBlockName(*sv)) {
            return std::string(*sv);
        }
    }
    // Note: in Bedrock HashedString, +0x20 is often mLastMatch* (non-0/non-1 pointer at runtime),
    // NOT an enum tag. Always attempt validated libc++ std::string extraction from +0x08.
    return tryReadLibcxxString(namePtr + Offsets::HashedString_String);
}

bool isAirOrNullBlock(const void* block, const void* airHint) {
    if (!isValidPtr(block)) return true;
    if (airHint && block == airHint) return true;
    const std::string name = readHashedBlockName(block);
    // Critical anti-grey-cube guard: never treat an unreadable/empty block name as solid terrain!
    if (name.empty()) return true;
    return name == "minecraft:air" || name == "air" ||
           name == "minecraft:cave_air" || name == "cave_air" ||
           name == "minecraft:void_air" || name == "void_air" ||
           name == "minecraft:structure_void" || name == "structure_void" ||
           name == "minecraft:light_block" || name == "light_block";
}

const void* probeAirHint(void* region, int sampleX = 0, int sampleY = 319, int sampleZ = 0) {
    const void* cached = gCachedAirBlock.load(std::memory_order_relaxed);
    if (isValidPtr(cached)) return cached;
    if (!isValidPtr(region) || !gGetBlock) return nullptr;
    const void* sky = gGetBlock(region, {sampleX, std::clamp(sampleY, 200, 319), sampleZ});
    if (isValidPtr(sky)) {
        const std::string name = readHashedBlockName(sky);
        if (name.find("air") != std::string::npos) {
            gCachedAirBlock.store(sky, std::memory_order_relaxed);
            return sky;
        }
    }
    return nullptr;
}

// Fast 5-column sparse probe verifying a chunk pointer actually holds generated/populated
// terrain rather than an empty placeholder (which previously punched blank holes in LOD!).
bool probeChunkHasRealTerrain(void* region, const void* air, int cx, int cz) {
    if (!isValidPtr(region) || !gGetBlock) return false;
    const int baseX = cx * kSectionCells;
    const int baseZ = cz * kSectionCells;
    static constexpr int kProbeCoords[5][2] = {{8, 8}, {3, 3}, {12, 3}, {3, 12}, {12, 12}};
    static constexpr int kProbeYs[10] = {64, 88, 120, 160, 200, 48, 24, 0, -32, -60};
    int hits = 0;
    for (const auto& pt : kProbeCoords) {
        const int wx = baseX + pt[0];
        const int wz = baseZ + pt[1];
        for (int y : kProbeYs) {
            const void* blk = gGetBlock(region, {wx, y, wz});
            if (!isAirOrNullBlock(blk, air)) {
                ++hits;
                if (hits >= 2) return true;
                break;
            }
        }
    }
    return false;
}

// Fast top-down + binary-refinement surface probe for one (wx, wz) column.
int findSurfaceY(void* region, const void* air, int wx, int wz, int minY, int maxY, int hintY) {
    if (hintY >= minY && hintY <= maxY) {
        const int top = std::min(maxY, hintY + 18);
        const int bot = std::max(minY, hintY - 18);
        const bool topIsAir = isAirOrNullBlock(gGetBlock(region, {wx, top, wz}), air);
        const bool botIsAir = isAirOrNullBlock(gGetBlock(region, {wx, bot, wz}), air);
        if (topIsAir && !botIsAir) {
            int lo = bot, hi = top;
            while (hi - lo > 1) {
                const int mid = (lo + hi) >> 1;
                if (isAirOrNullBlock(gGetBlock(region, {wx, mid, wz}), air)) hi = mid;
                else lo = mid;
            }
            return lo;
        }
    }

    constexpr int kStep = 16;
    int prevY = maxY;
    for (int y = maxY; y >= minY; y -= kStep) {
        if (!isAirOrNullBlock(gGetBlock(region, {wx, y, wz}), air)) {
            int lo = y;
            int hi = prevY;
            while (hi - lo > 1) {
                const int mid = (lo + hi) >> 1;
                if (isAirOrNullBlock(gGetBlock(region, {wx, mid, wz}), air)) hi = mid;
                else lo = mid;
            }
            return lo;
        }
        prevY = y;
    }
    return minY - 1;
}

// Full 1x1 block capture with clutter filtering, depth-tinted water, step-2 quantization,
// and strict solid-column verification so empty placeholders never get cached or mask LOD.
std::shared_ptr<LodSectionData> captureChunkColumns(void* region, int cx, int cz) {
    if (!isValidPtr(region) || !gGetBlock) return nullptr;
    if (gGetChunk) {
        void* chunk = gGetChunk(region, {cx, cz});
        if (!isValidPtr(chunk)) return nullptr;
    }

    const auto* rbytes = static_cast<const std::byte*>(region);
    int minY = static_cast<int>(*reinterpret_cast<const int16_t*>(rbytes + Offsets::BlockSource_MinHeight));
    int maxY = static_cast<int>(*reinterpret_cast<const int16_t*>(rbytes + Offsets::BlockSource_MaxHeight));
    if (minY < kMinWorldY || minY > 0) minY = kMinWorldY;
    if (maxY < 64 || maxY > kMaxWorldY) maxY = 256;
    else maxY = std::min(maxY - 1, kMaxWorldY - 1);

    const int baseX = cx * kSectionCells;
    const int baseZ = cz * kSectionCells;
    const void* air = probeAirHint(region, baseX + 8, maxY, baseZ + 8);

    auto section = std::make_shared<LodSectionData>();
    section->pos = {LodLevel::Lod0, cx, cz};
    section->revision = 1;

    int hintY = 72;
    int solidCols = 0;

    for (int lx = 0; lx < kSectionCells; ++lx) {
        for (int lz = 0; lz < kSectionCells; ++lz) {
            const int wx = baseX + lx;
            const int wz = baseZ + lz;
            int topY = findSurfaceY(region, air, wx, wz, minY, maxY, hintY);
            if (topY < minY) continue;

            // Skip up to 8 layers of surface clutter (flowers, tall grass, snow layers, fences, etc.)
            std::string name;
            ClassifiedBlock cls{};
            for (int skip = 0; skip < 8 && topY >= minY; ++skip) {
                const void* topBlock = gGetBlock(region, {wx, topY, wz});
                if (isAirOrNullBlock(topBlock, air)) { --topY; continue; }
                name = readHashedBlockName(topBlock);
                if (name.empty() || isNonTerrainClutterName(name)) {
                    --topY;
                    continue;
                }
                cls = classifyBedrockBlockName(name);
                if (cls.material == BlockMaterialClass::Air) {
                    --topY;
                    continue;
                }
                break;
            }
            if (topY < minY || cls.material == BlockMaterialClass::Air) continue;
            hintY = topY;
            ++solidCols;

            // Subtle deterministic voxel grain + step-2 quantization preserves crisp real-chunk detail.
            uint32_t gh = (static_cast<uint32_t>(wx) * 374761393u) ^ (static_cast<uint32_t>(wz) * 668265263u);
            gh = (gh ^ (gh >> 13)) * 1274126177u;
            const int grain = static_cast<int>((gh >> 16) % 9u) - 4;
            const float hMul = std::clamp(0.96f + static_cast<float>(topY - 64) * 0.0012f, 0.92f, 1.06f);
            const uint8_t cr = static_cast<uint8_t>(std::clamp(((static_cast<int>(cls.r * hMul) + grain) / 2) * 2, 0, 255));
            const uint8_t cg = static_cast<uint8_t>(std::clamp(((static_cast<int>(cls.g * hMul) + grain) / 2) * 2, 0, 255));
            const uint8_t cb = static_cast<uint8_t>(std::clamp(((static_cast<int>(cls.b * hMul) + (grain / 2)) / 2) * 2, 0, 255));

            auto& col = section->at(lx, lz);
            col.spans.clear();

            if (cls.material == BlockMaterialClass::Water) {
                section->hasWater = true;
                int bedY = topY - 1;
                int depth = 1;
                for (; depth < 16 && bedY > minY; ++depth, --bedY) {
                    const void* below = gGetBlock(region, {wx, bedY, wz});
                    if (isAirOrNullBlock(below, air)) continue;
                    const std::string bname = readHashedBlockName(below);
                    if (bname.find("water") == std::string::npos && !isNonTerrainClutterName(bname)) {
                        break;
                    }
                }
                const float df = std::clamp(static_cast<float>(depth) / 14.0f, 0.0f, 1.0f);
                const uint8_t wr = static_cast<uint8_t>(std::clamp((static_cast<int>(54.0f * (1.0f - df) + 30.0f * df) / 2) * 2, 0, 255));
                const uint8_t wg = static_cast<uint8_t>(std::clamp((static_cast<int>(146.0f * (1.0f - df) + 96.0f * df) / 2) * 2, 0, 255));
                const uint8_t wb = static_cast<uint8_t>(std::clamp((static_cast<int>(230.0f * (1.0f - df) + 198.0f * df) / 2) * 2, 0, 255));
                col.spans.push_back(FullDataPoint::make(wr, wg, wb, topY, 1, BlockMaterialClass::Water, 0, 15, cls.flags));

                const int bedTop = std::min(topY - 1, std::max(minY, bedY));
                const int bedSpan = std::max(1, bedTop - minY + 1);
                col.spans.push_back(FullDataPoint::make(84, 92, 92, minY, bedSpan, BlockMaterialClass::OpaqueSolid, 0, 10, 0));
            } else if (cls.material == BlockMaterialClass::Foliage) {
                // Separate floating leaf crown from the solid ground floor underneath.
                int leafBot = topY;
                int floorY = topY - 1;
                bool foundFloor = false;
                for (int stepY = 1; stepY <= 26 && floorY > minY; ++stepY, --floorY) {
                    const void* below = gGetBlock(region, {wx, floorY, wz});
                    if (isAirOrNullBlock(below, air)) continue;
                    const std::string bname = readHashedBlockName(below);
                    if (bname.empty() || isNonTerrainClutterName(bname)) continue;
                    const auto bcls = classifyBedrockBlockName(bname);
                    if (bcls.material == BlockMaterialClass::Foliage) {
                        leafBot = floorY;
                        continue;
                    }
                    if (bcls.material == BlockMaterialClass::OpaqueSolid || bcls.material == BlockMaterialClass::Emissive) {
                        const int crownSpan = std::max(1, topY - leafBot + 1);
                        col.spans.push_back(FullDataPoint::make(cr, cg, cb, leafBot, crownSpan,
                                                                BlockMaterialClass::Foliage, 0, 15, cls.flags));
                        const uint8_t fr = static_cast<uint8_t>((std::clamp(static_cast<int>(bcls.r * 0.90f), 0, 255) / 2) * 2);
                        const uint8_t fg = static_cast<uint8_t>((std::clamp(static_cast<int>(bcls.g * 0.90f), 0, 255) / 2) * 2);
                        const uint8_t fb = static_cast<uint8_t>((std::clamp(static_cast<int>(bcls.b * 0.90f), 0, 255) / 2) * 2);
                        const int floorSpan = std::max(2, floorY - minY + 1);
                        col.spans.push_back(FullDataPoint::make(fr, fg, fb, minY, floorSpan,
                                                                BlockMaterialClass::OpaqueSolid, 0, 12, bcls.flags));
                        foundFloor = true;
                        break;
                    }
                }
                if (!foundFloor) {
                    // Never turn an overhanging/floating canopy into a solid column spike down to -64.
                    const int crownBot = std::max(minY + 4, leafBot);
                    const int crownSpan = std::max(1, topY - crownBot + 1);
                    col.spans.push_back(FullDataPoint::make(cr, cg, cb, crownBot, crownSpan,
                                                            BlockMaterialClass::Foliage, 0, 15, cls.flags));
                    const int estFloorY = std::clamp(crownBot - 4, minY + 1, 63);
                    const int floorSpan = std::max(2, estFloorY - minY + 1);
                    col.spans.push_back(FullDataPoint::make(104, 140, 68, minY, floorSpan,
                                                            BlockMaterialClass::OpaqueSolid, 0, 12, kDataFlagGrassSide));
                }
            } else {
                const int spanH = std::max(2, topY - minY + 1);
                col.spans.push_back(FullDataPoint::make(cr, cg, cb, minY, spanH,
                                                        BlockMaterialClass::OpaqueSolid, 0, 15, cls.flags));
            }
        }
    }

    if (solidCols < 8) return nullptr;

    // Suppress isolated 1x1 vertical spike needles sticking >10 blocks above all 4 neighbors.
    std::array<int, kSectionCells * kSectionCells> baseHeights{};
    for (int lx = 0; lx < kSectionCells; ++lx) {
        for (int lz = 0; lz < kSectionCells; ++lz) {
            const auto* top = section->at(lx, lz).topOpaque();
            baseHeights[lx * kSectionCells + lz] = top ? (top->maxY() - 1) : kMinWorldY;
        }
    }
    for (int lx = 1; lx < kSectionCells - 1; ++lx) {
        for (int lz = 1; lz < kSectionCells - 1; ++lz) {
            const int curH = baseHeights[lx * kSectionCells + lz];
            if (curH <= kMinWorldY) continue;
            const int maxNb = std::max({
                baseHeights[(lx - 1) * kSectionCells + lz],
                baseHeights[(lx + 1) * kSectionCells + lz],
                baseHeights[lx * kSectionCells + (lz - 1)],
                baseHeights[lx * kSectionCells + (lz + 1)]
            });
            if (maxNb > kMinWorldY && curH > maxNb + 10) {
                auto& col = section->at(lx, lz);
                for (auto& sp : col.spans) {
                    if (sp.isOpaque() && sp.maxY() - 1 == curH) {
                        const int newSpan = std::max(2, maxNb - sp.minY() + 1);
                        sp = FullDataPoint::make(sp.r(), sp.g(), sp.b(), sp.minY(), newSpan,
                                                 sp.material(), sp.blockLight(), sp.skyLight(), sp.flags());
                        break;
                    }
                }
            }
        }
    }

    section->recomputeBounds();
    return section;
}

// Lightweight passive signature scan on an already-loaded chunk (zero extra packets).
// Detects Overworld surface structures (DesertPyramid, Igloo, JunglePyramid, SwampHut,
// PillagerOutpost, Shipwreck, OceanRuin) and mob_spawner dungeon floors (SeedcrackerX geometry).
void passiveScanChunkForStructures(void* region, const void* air, int cx, int cz, int topAvgY) {
    if (!gStructureScanEnabled.load(std::memory_order_relaxed)) return;
    if (!gStructureCb && !gDungeonCb) return;
    if (gCurrentDimensionId.load(std::memory_order_relaxed) != 0) return;

    const ChunkKey ck{cx, cz};
    if (gScannedStructureChunks.find(ck) != gScannedStructureChunks.end()) return;
    gScannedStructureChunks.insert(ck);

    const int baseX = cx * 16;
    const int baseZ = cz * 16;
    const int yLo = std::max(-58, topAvgY - 10);
    const int yHi = std::min(180, topAvgY + 18);

    // Coarse 4x4 grid probe for structure signature blocks.
    int cSandstone = 0, cBlueOrOrangeTerracotta = 0, cChiseledSand = 0;
    int cSnowBlock = 0, cRedOrWhiteCarpet = 0, cIronTrapdoor = 0;
    int cMossyCobble = 0, cChiseledStone = 0;
    int cSprucePlanks = 0, cCauldron = 0;
    int cDarkOakLog = 0, cBirchPlanks = 0;
    int cPrismarine = 0, cSeaLantern = 0;
    int cPlanksAny = 0, cChest = 0, cUnderwater = 0;

    if (gStructureCb) {
        for (int lx = 2; lx < 16; lx += 4) {
            for (int lz = 2; lz < 16; lz += 4) {
                for (int y = yLo; y <= yHi; y += 2) {
                    const void* blk = gGetBlock(region, {baseX + lx, y, baseZ + lz});
                    if (!isValidPtr(blk) || blk == air) continue;
                    const std::string n = readHashedBlockName(blk);
                    if (n.empty()) continue;
                    if (n.find("water") != std::string::npos) ++cUnderwater;
                    else if (n.find("chiseled_sandstone") != std::string::npos) ++cChiseledSand;
                    else if (n.find("cut_sandstone") != std::string::npos || n.find("sandstone") != std::string::npos) ++cSandstone;
                    else if (n.find("blue_terracotta") != std::string::npos || n.find("orange_terracotta") != std::string::npos) ++cBlueOrOrangeTerracotta;
                    else if (n.find("snow") != std::string::npos) ++cSnowBlock;
                    else if (n.find("red_carpet") != std::string::npos || n.find("white_carpet") != std::string::npos) ++cRedOrWhiteCarpet;
                    else if (n.find("iron_trapdoor") != std::string::npos) ++cIronTrapdoor;
                    else if (n.find("mossy_cobblestone") != std::string::npos) ++cMossyCobble;
                    else if (n.find("chiseled_stone_bricks") != std::string::npos) ++cChiseledStone;
                    else if (n.find("spruce_planks") != std::string::npos) { ++cSprucePlanks; ++cPlanksAny; }
                    else if (n.find("cauldron") != std::string::npos) ++cCauldron;
                    else if (n.find("dark_oak_log") != std::string::npos) ++cDarkOakLog;
                    else if (n.find("birch_planks") != std::string::npos) { ++cBirchPlanks; ++cPlanksAny; }
                    else if (n.find("prismarine") != std::string::npos) ++cPrismarine;
                    else if (n.find("sea_lantern") != std::string::npos) ++cSeaLantern;
                    else if (n.find("planks") != std::string::npos) ++cPlanksAny;
                    else if (n.find("chest") != std::string::npos) ++cChest;
                }
            }
        }

        auto emit = [&](ScannedStructureType t) {
            gStructureCb(StructureObservation::fromChunk(t, cx, cz));
        };
        if (cSandstone >= 6 && cBlueOrOrangeTerracotta >= 1 && cChiseledSand >= 1) emit(ScannedStructureType::DesertPyramid);
        else if (cSnowBlock >= 6 && cRedOrWhiteCarpet >= 1 && cIronTrapdoor >= 1) emit(ScannedStructureType::Igloo);
        else if (cMossyCobble >= 5 && cChiseledStone >= 1) emit(ScannedStructureType::JunglePyramid);
        else if (cSprucePlanks >= 4 && cCauldron >= 1) emit(ScannedStructureType::SwampHut);
        else if (cDarkOakLog >= 4 && cBirchPlanks >= 3) emit(ScannedStructureType::PillagerOutpost);
        else if (cPrismarine >= 6 && cSeaLantern >= 1) emit(ScannedStructureType::OceanRuin);
        else if (cUnderwater >= 4 && cPlanksAny >= 4 && cChest >= 1) emit(ScannedStructureType::Shipwreck);
    }

    // Light sparse spawner scan (every 2x2x2 step around typical dungeon Y bands) for dungeon floors.
    if (gDungeonCb) {
        const int syLo = std::max(-56, topAvgY - 40);
        const int syHi = std::min(72, topAvgY - 4);
        for (int lx = 1; lx < 16; lx += 3) {
            for (int lz = 1; lz < 16; lz += 3) {
                for (int y = syLo; y <= syHi; y += 2) {
                    const void* blk = gGetBlock(region, {baseX + lx, y, baseZ + lz});
                    if (!isValidPtr(blk) || blk == air) continue;
                    const std::string n = readHashedBlockName(blk);
                    if (n.find("mob_spawner") == std::string::npos) continue;

                    const int sx = baseX + lx;
                    const int sz = baseZ + lz;
                    int wallPosX = 0, wallPosZ = 0;
                    for (int dz = -4; dz <= 4; ++dz) {
                        const void* wb = gGetBlock(region, {sx + 4, y + 3, sz + dz});
                        if (isValidPtr(wb) && readHashedBlockName(wb).find("cobblestone") != std::string::npos) ++wallPosX;
                    }
                    for (int dx = -4; dx <= 4; ++dx) {
                        const void* wb = gGetBlock(region, {sx + dx, y + 3, sz + 4});
                        if (isValidPtr(wb) && readHashedBlockName(wb).find("cobblestone") != std::string::npos) ++wallPosZ;
                    }
                    DungeonObservation d;
                    d.blockX = sx;
                    d.blockY = y;
                    d.blockZ = sz;
                    d.halfSizeX = (wallPosX > 2) ? 4 : 3;
                    d.halfSizeZ = (wallPosZ > 2) ? 4 : 3;
                    d.isModernXoroshiro = true;
                    d.floorCalls.reserve(static_cast<size_t>((d.halfSizeX * 2 + 1) * (d.halfSizeZ * 2 + 1)));
                    for (int dx = -d.halfSizeX; dx <= d.halfSizeX; ++dx) {
                        for (int dz = -d.halfSizeZ; dz <= d.halfSizeZ; ++dz) {
                            const void* fb = gGetBlock(region, {sx + dx, y - 1, sz + dz});
                            if (!isValidPtr(fb) || fb == air) {
                                d.floorCalls.push_back(3);
                                continue;
                            }
                            const std::string fn = readHashedBlockName(fb);
                            if (fn.find("mossy_cobblestone") != std::string::npos) d.floorCalls.push_back(1);
                            else if (fn.find("cobblestone") != std::string::npos) d.floorCalls.push_back(0);
                            else d.floorCalls.push_back(2);
                        }
                    }
                    d.floorBits = DungeonObservation::computeFloorBits(d.floorCalls);
                    if (d.floorBits >= 16.0f) {
                        gDungeonCb(d);
                        return;
                    }
                }
            }
        }
    }
}

void refreshLoadedVanillaChunks(void* region, int pcx, int pcz, uint64_t tick) {
    if (!gGetChunk || !isValidPtr(region)) return;
    std::unordered_set<ChunkKey, ChunkKeyHash> fresh;
    fresh.reserve(1024);
    LoadedChunkGrid freshGrid{};
    freshGrid.reset(pcx, pcz);

    const bool strictCheck = gStrictChunkSolidCheck.load(std::memory_order_relaxed);
    const void* air = strictCheck ? probeAirHint(region, pcx * 16 + 8, 319, pcz * 16 + 8) : nullptr;
    const float fogEnd = gLastVanillaFogEnd.load(std::memory_order_relaxed);
    const int fogChunks = std::clamp(static_cast<int>(std::ceil(fogEnd / 16.0f)) + 1, 6, 20);
    const int scanRadius = fogChunks;
    const uint64_t retryInterval = static_cast<uint64_t>(std::max(10, gEmptyChunkRetryTicks.load(std::memory_order_relaxed)));

    int maxChunkR = 0;
    int probeBudget = 24; // Cap per-refresh full sparse probes so moving chunks never stutter FPS.
    for (int dx = -scanRadius; dx <= scanRadius; ++dx) {
        for (int dz = -scanRadius; dz <= scanRadius; ++dz) {
            const ChunkKey key{pcx + dx, pcz + dz};
            if (!isValidPtr(gGetChunk(region, {key.x, key.z}))) continue;

            if (strictCheck) {
                bool verified = false;
                bool allowProbe = true;
                {
                    std::lock_guard<std::mutex> cLock(gCaptureMutex);
                    if (gVerifiedChunks.find(key) != gVerifiedChunks.end()) {
                        verified = true;
                    } else {
                        auto pe = gLastEmptyProbeTick.find(key);
                        if (pe != gLastEmptyProbeTick.end() && (tick - pe->second) < retryInterval) {
                            allowProbe = false;
                        }
                    }
                }
                if (!verified && allowProbe && probeBudget > 0) {
                    --probeBudget;
                    if (probeChunkHasRealTerrain(region, air, key.x, key.z)) {
                        std::lock_guard<std::mutex> cLock(gCaptureMutex);
                        gVerifiedChunks.insert(key);
                        gLastEmptyProbeTick.erase(key);
                        verified = true;
                    } else {
                        std::lock_guard<std::mutex> cLock(gCaptureMutex);
                        gLastEmptyProbeTick[key] = tick;
                    }
                }
                if (!verified) {
                    // Empty placeholder chunk — do NOT mark as loaded so LOD stays visible!
                    continue;
                }
            }

            fresh.insert(key);
            freshGrid.mark(key.x, key.z);
            const int r = std::max(std::abs(dx), std::abs(dz));
            if (r > maxChunkR) maxChunkR = r;
        }
    }
    if (maxChunkR > 0) {
        gLoadedVanillaRadiusBlocks.store(static_cast<float>((maxChunkR + 1) * 16), std::memory_order_relaxed);
    }
    std::lock_guard<std::mutex> lock(gLoadedChunksMutex);
    gLoadedVanillaChunks.swap(fresh);
    gLoadedChunkGrid = freshGrid;
}

void updateCameraStateFromPlayer(void* player, Vec3Raw& outPos) {
    const auto* pbytes = static_cast<const std::byte*>(player);
    void* rotComp = *reinterpret_cast<void* const*>(pbytes + Offsets::Actor_RotationComponent);
    if (isValidPtr(rotComp)) {
        const float* rot = reinterpret_cast<const float*>(rotComp);
        const float pitchDeg = rot[0];
        const float yawDeg   = rot[1];
        if (std::isfinite(pitchDeg) && std::isfinite(yawDeg)) {
            constexpr float kDegToRad = 3.1415926535f / 180.0f;
            const float pitchRad = pitchDeg * kDegToRad;
            const float yawRad   = yawDeg * kDegToRad;
            const float hfx = -std::sin(yawRad);
            const float hfz =  std::cos(yawRad);
            gCameraFwdX.store(hfx, std::memory_order_relaxed);
            gCameraFwdZ.store(hfz, std::memory_order_relaxed);
            gCameraHorizWeight.store(std::cos(pitchRad), std::memory_order_relaxed);
            gHasCameraForward.store(true, std::memory_order_relaxed);
        }
    }
    if (gPlayerPosCb) {
        gPlayerPosCb({outPos.x, outPos.y, outPos.z});
    }
}

void sampleNearbyChunks(void* clientInstance, uint64_t tick) {
    if (!isValidPtr(clientInstance) || !gGetLocalPlayer || !gGetBlock) return;

    void* player = gGetLocalPlayer(clientInstance);
    if (!isValidPtr(player)) return;

    const auto* pbytes = static_cast<const std::byte*>(player);
    void* svc = *reinterpret_cast<void* const*>(pbytes + Offsets::Actor_StateVectorComponent);
    if (!isValidPtr(svc)) return;
    const Vec3Raw pos = *reinterpret_cast<const Vec3Raw*>(svc);
    if (!std::isfinite(pos.x) || !std::isfinite(pos.y) || !std::isfinite(pos.z)) return;

    updateCameraStateFromPlayer(player, const_cast<Vec3Raw&>(pos));

    // Only run heavier BlockSource queries every 3rd tick (~20 Hz) to keep frame times crisp.
    if ((tick % 3) != 0) return;

    void* region = gGetRegion ? gGetRegion(clientInstance) : nullptr;
    if (!isValidPtr(region)) {
        void* dim = *reinterpret_cast<void* const*>(pbytes + Offsets::Actor_Dimension);
        if (isValidPtr(dim)) {
            region = *reinterpret_cast<void* const*>(static_cast<const std::byte*>(dim) + Offsets::Dimension_BlockSource);
        }
    }
    if (!isValidPtr(region)) return;

    const int pcx = static_cast<int>(std::floor(pos.x / 16.0f));
    const int pcz = static_cast<int>(std::floor(pos.z / 16.0f));

    // Poll current Bedrock dimension (0=Overworld, 1=Nether, 2=End) every ~1s.
    if (gGetDimensionId && (tick % 24 == 0)) {
        const int dim = gGetDimensionId(region);
        if (dim >= 0 && dim <= 2) {
            const int prev = gCurrentDimensionId.exchange(dim, std::memory_order_relaxed);
            if (prev != dim && gDimensionCb) {
                gDimensionCb(dim);
            }
        }
    }

    // Refresh exact loaded-vanilla-chunk bitmap every 8 ticks (~0.4s) so fast flying/movement never overlaps.
    if ((tick % 8 == 0) || !gLoadedChunkGrid.valid) {
        refreshLoadedVanillaChunks(region, pcx, pcz, tick);
    }

    if (!gChunkCaptureEnabled.load(std::memory_order_relaxed) || !gChunkSectionCb) return;

    const int budget = std::max(1, gCaptureBudgetPerTick.load(std::memory_order_relaxed));
    const uint64_t retryInterval = static_cast<uint64_t>(std::max(10, gEmptyChunkRetryTicks.load(std::memory_order_relaxed)));
    int scanned = 0;
    std::lock_guard<std::mutex> lock(gCaptureMutex);
    const int maxR = std::clamp(static_cast<int>(gLoadedVanillaRadiusBlocks.load(std::memory_order_relaxed) / 16.0f) + 1, 6, 22);
    // Scan NEAREST-FIRST (r = 0 -> maxR) so chunks closest to the player capture full 1x1 detail immediately!
    for (int r = 0; r <= maxR && scanned < budget; ++r) {
        for (int dx = -r; dx <= r && scanned < budget; ++dx) {
            for (int dz = -r; dz <= r && scanned < budget; ++dz) {
                if (std::max(std::abs(dx), std::abs(dz)) != r) continue;
                const ChunkKey key{pcx + dx, pcz + dz};
                auto it = gCapturedStateByChunk.find(key);
                if (it != gCapturedStateByChunk.end()) {
                    const uint64_t cooldown = it->second.hasTerrain ? 1200ULL : retryInterval;
                    if ((tick - it->second.lastTick) < cooldown) continue;
                }
                if (gGetChunk && !isValidPtr(gGetChunk(region, {key.x, key.z}))) {
                    continue;
                }
                auto section = captureChunkColumns(region, key.x, key.z);
                ++scanned;
                if (section) {
                    gCapturedStateByChunk[key] = {tick, true};
                    gVerifiedChunks.insert(key);
                    gCapturedChunkCount.fetch_add(1, std::memory_order_relaxed);
                    if (gStructureScanEnabled.load(std::memory_order_relaxed)) {
                        const void* air = probeAirHint(region, key.x * 16 + 8, 319, key.z * 16 + 8);
                        const int avgY = std::clamp((section->minY + section->maxY) / 2, 32, 140);
                        passiveScanChunkForStructures(region, air, key.x, key.z, section->maxY > 40 ? section->maxY : avgY);
                    }
                    gChunkSectionCb(std::move(section));
                } else {
                    // Empty / unpopulated chunk: retry rapidly instead of waiting 1200 ticks!
                    gCapturedStateByChunk[key] = {tick, false};
                }
            }
        }
    }
}

void hook_renderLevel(void* levelRenderer, void* screenContext, void* view) {
    if (gOrigRenderLevel) {
        gOrigRenderLevel(levelRenderer, screenContext, view);
    }
    if (!gWorldRenderCb || !isValidPtr(levelRenderer) || !isValidPtr(screenContext)) return;
    if (!gTessFns.isComplete()) return;

    const auto* lrBytes = static_cast<const std::byte*>(levelRenderer);
    void* lrp = *reinterpret_cast<void* const*>(lrBytes + Offsets::LevelRenderer_Player);
    if (!isValidPtr(lrp)) return;

    const auto* lrpBytes = static_cast<const std::byte*>(lrp);
    const Vec3Raw cam = *reinterpret_cast<const Vec3Raw*>(lrpBytes + Offsets::LRP_CamPos);
    if (!std::isfinite(cam.x) || !std::isfinite(cam.y) || !std::isfinite(cam.z)) return;

    const auto* scBytes = static_cast<const std::byte*>(screenContext);
    void* tess = *reinterpret_cast<void* const*>(scBytes + Offsets::ScreenContext_Tessellator);
    if (!isValidPtr(tess)) return;

    // ALWAYS use LRP_SelectionBoxMaterial (0x1090): opaque depth-tested vertex color with zero
    // translucent ghost overlay shader (0x1030 SelectionOverlayMaterial washed colors & bled far over near).
    void* mat = static_cast<void*>(const_cast<std::byte*>(lrpBytes + Offsets::LRP_SelectionBoxMaterial));
    if (!isValidPtr(*reinterpret_cast<void* const*>(mat))) return;

    const float fogR = std::clamp(*reinterpret_cast<const float*>(lrpBytes + Offsets::LRP_FogColorRed),   0.0f, 1.0f);
    const float fogG = std::clamp(*reinterpret_cast<const float*>(lrpBytes + Offsets::LRP_FogColorGreen), 0.0f, 1.0f);
    const float fogB = std::clamp(*reinterpret_cast<const float*>(lrpBytes + Offsets::LRP_FogColorBlue),  0.0f, 1.0f);
    const float loadedR = gLoadedVanillaRadiusBlocks.load(std::memory_order_relaxed);
    const float vanillaFogEnd = std::clamp(std::max(loadedR, gLastVanillaFogEnd.load(std::memory_order_relaxed)), 64.0f, 1024.0f);
    const float lodMax = static_cast<float>(gLodMaxDistBlocks.load(std::memory_order_relaxed));

    WorldRenderContext ctx;
    ctx.levelRenderer       = levelRenderer;
    ctx.levelRendererPlayer = lrp;
    ctx.screenContext       = screenContext;
    ctx.tessellator         = tess;
    ctx.material            = mat;
    ctx.tessFns             = gTessFns;
    ctx.view.cameraPos      = {cam.x, cam.y, cam.z};
    ctx.view.cameraForward  = {
        gCameraFwdX.load(std::memory_order_relaxed),
        0.0f,
        gCameraFwdZ.load(std::memory_order_relaxed)
    };
    ctx.view.cameraHorizWeight = gCameraHorizWeight.load(std::memory_order_relaxed);
    ctx.view.hasCameraForward  = gHasCameraForward.load(std::memory_order_relaxed);
    const float fogLum = 0.2126f * fogR + 0.7152f * fogG + 0.0722f * fogB;
    ctx.view.vanillaRenderDistance = vanillaFogEnd;
    ctx.view.fogStart       = std::max(vanillaFogEnd, lodMax * 0.80f);
    ctx.view.fogEnd         = lodMax * 1.06f;
    ctx.view.fogColor       = {fogR, fogG, fogB};
    ctx.view.skyBrightness  = std::clamp(fogLum / 0.52f, 0.34f, 1.0f);
    ctx.view.valid          = true;

    gWorldRenderCount.fetch_add(1, std::memory_order_relaxed);
    gWorldRenderCb(ctx);
}

void hook_setupFogPlayer(void* levelRendererPlayer, void* screenContext, float a3) {
    if (gOrigSetupFog) {
        gOrigSetupFog(levelRendererPlayer, screenContext, a3);
    }
    if (!isValidPtr(levelRendererPlayer)) return;
    auto* base = static_cast<std::byte*>(levelRendererPlayer);
    float* fogStart = reinterpret_cast<float*>(base + Offsets::LRP_BaseFogStart);
    float* fogEnd   = reinterpret_cast<float*>(base + Offsets::LRP_BaseFogEnd);
    float* fogMax   = reinterpret_cast<float*>(base + Offsets::LRP_CurrentFogDensityMax);

    const float targetEnd = static_cast<float>(gLodMaxDistBlocks.load(std::memory_order_relaxed));
    if (std::isfinite(*fogStart) && *fogStart > 8.0f && *fogStart < targetEnd * 0.65f) {
        gLastVanillaFogStart.store(*fogStart, std::memory_order_relaxed);
    }
    if (std::isfinite(*fogEnd) && *fogEnd > 16.0f && *fogEnd < targetEnd * 0.85f) {
        gLastVanillaFogEnd.store(*fogEnd, std::memory_order_relaxed);
    }

    if (gFogOverrideEnabled.load(std::memory_order_relaxed)) {
        *fogStart = std::max(*fogStart, targetEnd * 0.78f);
        *fogEnd   = std::max(*fogEnd,   targetEnd * 1.15f);
        *fogMax   = 0.0f;
    }
}

bool hook_clientUpdate(void* clientInstance, bool a1, bool a2) {
    const bool res = gOrigClientUpdate ? gOrigClientUpdate(clientInstance, a1, a2) : false;
    const uint64_t tick = gClientTickCount.fetch_add(1, std::memory_order_relaxed);
    sampleNearbyChunks(clientInstance, tick);
    return res;
}

EGLBoolean hook_eglSwapBuffers(EGLDisplay dpy, EGLSurface surface) {
    if (gFrameCb) {
        EGLint w = 0, h = 0;
        eglQuerySurface(dpy, surface, EGL_WIDTH, &w);
        eglQuerySurface(dpy, surface, EGL_HEIGHT, &h);
        if (w > 0 && h > 0) {
            gFrameCb(static_cast<int>(w), static_cast<int>(h));
        }
    }
    return gOrigEglSwapBuffers ? gOrigEglSwapBuffers(dpy, surface) : EGL_FALSE;
}
#endif

} // namespace

bool BedrockHooks::isChunkLoadedInVanilla(int chunkX, int chunkZ) noexcept {
    std::lock_guard<std::mutex> lock(gLoadedChunksMutex);
    return gLoadedVanillaChunks.find({chunkX, chunkZ}) != gLoadedVanillaChunks.end();
}

bool BedrockHooks::copyLoadedChunkGrid(LoadedChunkGrid& outGrid) noexcept {
    std::lock_guard<std::mutex> lock(gLoadedChunksMutex);
    if (!gLoadedChunkGrid.valid) return false;
    outGrid = gLoadedChunkGrid;
    return true;
}

float BedrockHooks::loadedVanillaRadiusBlocks() noexcept {
    return gLoadedVanillaRadiusBlocks.load(std::memory_order_relaxed);
}

int BedrockHooks::currentDimensionId() noexcept {
#if defined(__ANDROID__)
    return gCurrentDimensionId.load(std::memory_order_relaxed);
#else
    return 0;
#endif
}

void BedrockHooks::applyLiveConfig(const LodConfig& config) noexcept {
#if defined(__ANDROID__)
    gFogOverrideEnabled.store(config.enableFogOverride, std::memory_order_relaxed);
    gChunkCaptureEnabled.store(config.enableChunkCapture, std::memory_order_relaxed);
    gStrictChunkSolidCheck.store(config.strictChunkSolidCheck, std::memory_order_relaxed);
    gEmptyChunkRetryTicks.store(std::clamp(config.emptyChunkRetryTicks, 10, 600), std::memory_order_relaxed);
    gStructureScanEnabled.store(config.enableStructureScan, std::memory_order_relaxed);
    gCaptureBudgetPerTick.store(std::clamp(config.chunkCaptureBudgetPerTick, 1, 16), std::memory_order_relaxed);
    gLodMaxDistBlocks.store(std::clamp(config.lodRenderDistanceBlocks, 128, 4096), std::memory_order_relaxed);
#else
    (void)config;
#endif
}

void BedrockHooks::resetCapturedHistory() noexcept {
#if defined(__ANDROID__)
    std::lock_guard<std::mutex> lock(gCaptureMutex);
    gCapturedStateByChunk.clear();
    gVerifiedChunks.clear();
    gLastEmptyProbeTick.clear();
    gScannedStructureChunks.clear();
    gCachedAirBlock.store(nullptr, std::memory_order_relaxed);
#endif
}

HookProfile BedrockHooks::defaultProfile() {
    HookProfile p;
    p.minecraftVersion = "1.26.71 / 26.71-arm64 (QYCottage/BedrockTools 2026-12-18)";
    p.verified = true;
    p.renderLevelSignature =
        "? ? ? D1 ? ? ? FD ? ? ? 6D ? ? ? 6D ? ? ? 6D ? ? ? A9 ? ? ? F9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? 91 57 D0 3B D5 F3 03 00 AA";
    p.setupFogPlayerSignature =
        "? ? ? D1 ? ? ? FD ? ? ? 6D ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? 91 57 D0 3B D5 F3 03 00 AA E0 03 01 AA ? ? ? F9";
    p.tessellatorBeginSignature =
        "? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 FD 03 00 91 ? ? ? 39 ? ? ? 39 08 01 09 2A";
    p.tessellatorColorSignature =
        "? ? ? 52 ? ? ? 39 04 01 27 1E 00 08 24 1E 21 08 24 1E 42 08 24 1E 63 08 24 1E 08 00 38 1E";
    p.tessellatorVertexSignature =
        "? ? ? A9 FD 43 01 91 5B D0 3B D5 68 17 40 F9 E8 17 00 F9 08 90 42 B9 09 94 42 B9 1F 01 09 6B";
    p.tessellatorVertexOffset = -32;
    p.renderMeshImmediately2Signature =
        "? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 FD 03 00 91 ? ? ? D1 57 D0 3B D5 F6 03 00 AA E0 03 01 AA ? ? ? F9 F4 03 03 AA F5 03 02 AA";
    p.clientInstanceVtableSignature =
        "? ? ? ? ? ? ? 91 FC 03 13 AA ? ? ? 91 ? ? ? 91 68 02 00 F9 69 AA 01 A9 ? ? ? 91 ? ? ? 91 69 2A 06 A9";
    p.clientInstanceUpdateSignature =
        "59 D0 3B D5 ? ? ? 52 F5 03 02 2A 28 17 40 F9 F4 03 01 2A F3 03 00 AA";
    p.clientInstanceUpdateOffset = -36;
    p.clientInstanceGetLocalPlayerSignature =
        "? ? ? D1 ? ? ? A9 ? ? ? F9 ? ? ? 91 53 D0 3B D5 E8 03 00 AA ? ? ? 91 ? ? ? F9 ? ? ? 91 ? ? ? F8 ? ? ? ? ? ? ? 91 ? ? ? ? ? ? ? 36 ? ? ? 91 ? ? ? 52 ? ? ? ? ? ? ? ? E0 03 1F AA ? ? ? F9 ? ? ? F8 1F 01 09 EB ? ? ? 54 ? ? ? A9 ? ? ? F9 ? ? ? 91 C0 03 5F D6 ? ? ? ? C0 03 5F D6 C0 03 5F D6 ? ? ? A9 ? ? ? F9";
    p.clientInstanceGetRegionSignature =
        "? ? ? D1 ? ? ? A9 ? ? ? F9 ? ? ? 91 53 D0 3B D5 E8 03 00 AA ? ? ? 91 ? ? ? F9 ? ? ? 91 ? ? ? F8 ? ? ? ? ? ? ? 91 ? ? ? ? ? ? ? 36 ? ? ? 91 ? ? ? 52 ? ? ? ? ? ? ? B4 ? ? ? F9";
    p.blockSourceGetBlockSignature =
        "? ? ? D1 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? 91 56 D0 3B D5 ? ? ? F9 ? ? ? F9 ? ? ? B9 ? ? ? 79 1F 01 09 6B ? ? ? 54 ? ? ? 79 F3 03 00 AA 1F 01 09 6B ? ? ? 54 E0 03 00 91 F4 03 01 AA ? ? ? ?";
    p.blockSourceGetChunkSignature =
        "? ? ? D1 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? 91 56 D0 3B D5 F3 03 00 AA ? ? ? F9 ? ? ? F8 ? ? ? F9 ? ? ? F9 1F 01 09 EB";
    p.blockSourceGetDimensionIdSignature =
        "? ? ? F9 ? ? ? F9 ? ? ? F9 20 00 1F D6 ? ? ? F9 C0 03 5F D6 ? ? ? A9 ? ? ? F9 ? ? ? A9 FD 03 00 91";
    p.notes = "Verified ARM64 libminecraftpe.so signatures adapted from QYCottage/BedrockTools (2026-12-18). Override individual fields here if a newer/older Minecraft APK fails to resolve.";
    return p;
}

BedrockHooks& BedrockHooks::instance() {
    static BedrockHooks inst;
    return inst;
}

void BedrockHooks::appendDiagLog(const std::string& line) const {
    platform::log(platform::LogLevel::Info, "%s", line.c_str());
    if (mDiagLogPath.empty()) return;
    std::ofstream out(mDiagLogPath, std::ios::app);
    if (out.is_open()) {
        out << line << '\n';
    }
}

bool BedrockHooks::install(
    const LodConfig& config,
    const std::string& configDir,
    const std::string& dataDir,
    FrameCallback onFrame,
    WorldRenderCallback onWorldRender,
    ChunkSectionCallback onChunkSection,
    PlayerPosCallback onPlayerPos,
    StructureFoundCallback onStructure,
    DungeonFoundCallback onDungeon,
    DimensionChangedCallback onDimensionChanged)
{
    if (mInstalled) return true;
    mOnFrame            = std::move(onFrame);
    mOnWorldRender      = std::move(onWorldRender);
    mOnChunkSection     = std::move(onChunkSection);
    mOnPlayerPos        = std::move(onPlayerPos);
    mOnStructure        = std::move(onStructure);
    mOnDungeon          = std::move(onDungeon);
    mOnDimensionChanged = std::move(onDimensionChanged);
    mDiagLogPath        = dataDir.empty() ? "bedrock_lod.log" : (dataDir + "/bedrock_lod.log");
    mStatus.detectedGameVersion = platform::detectMinecraftVersionHint();

    {
        std::ofstream reset(mDiagLogPath, std::ios::trunc);
        if (reset.is_open()) reset << "=== BedrockLOD v2.0.2 diagnostics (target: MC 1.26.71 / 26.71 arm64) ===\n";
    }

#if defined(__ANDROID__)
    gFrameCb        = mOnFrame;
    gWorldRenderCb  = mOnWorldRender;
    gChunkSectionCb = mOnChunkSection;
    gPlayerPosCb    = mOnPlayerPos;
    gStructureCb    = mOnStructure;
    gDungeonCb      = mOnDungeon;
    gDimensionCb    = mOnDimensionChanged;
    gFogOverrideEnabled.store(config.enableFogOverride, std::memory_order_relaxed);
    gChunkCaptureEnabled.store(config.enableChunkCapture, std::memory_order_relaxed);
    gStrictChunkSolidCheck.store(config.strictChunkSolidCheck, std::memory_order_relaxed);
    gEmptyChunkRetryTicks.store(std::clamp(config.emptyChunkRetryTicks, 10, 600), std::memory_order_relaxed);
    gStructureScanEnabled.store(config.enableStructureScan, std::memory_order_relaxed);
    gCaptureBudgetPerTick.store(config.chunkCaptureBudgetPerTick, std::memory_order_relaxed);
    gLodMaxDistBlocks.store(config.lodRenderDistanceBlocks, std::memory_order_relaxed);
#endif

    if (config.enableEglHook) {
        mStatus.eglSwapHooked = installEglSwapHook();
        appendDiagLog(std::string("[hook] eglSwapBuffers: ") + (mStatus.eglSwapHooked ? "OK" : "FAILED"));
    }

    const std::string profilePath = configDir.empty()
        ? config.hookProfilePath
        : (configDir + "/" + config.hookProfilePath);

    HookProfile profile = defaultProfile();
    if (loadMatchingProfile(profilePath, profile)) {
        mStatus.bedrockProfileLoaded = true;
    }
    appendDiagLog("[profile] " + profile.minecraftVersion +
                  " | runtime=" + mStatus.detectedGameVersion);

    if (config.enableRenderDragonWorldHook) {
        if (profile.verified) {
            installBedrockProfileHooks(config, profile);
        } else {
            mStatus.statusDetail = "hook_profiles.json has verified=false; RenderDragon hooks skipped.";
            appendDiagLog("[hook] " + mStatus.statusDetail);
        }
    } else {
        appendDiagLog("[hook] RenderDragon world hook disabled by config.");
    }

    mInstalled = true;
    return mStatus.renderLevelHooked || mStatus.eglSwapHooked;
}

void BedrockHooks::uninstall() {
#if defined(__ANDROID__) && defined(BEDROCK_LOD_USE_PRELOADER)
    auto unhookOne = [](void*& target, auto detour) {
        if (target) {
            pl::memory::unhook(reinterpret_cast<pl::memory::FuncPtr>(target),
                               reinterpret_cast<pl::memory::FuncPtr>(detour));
            target = nullptr;
        }
    };
    unhookOne(gRenderLevelTarget,  hook_renderLevel);
    unhookOne(gSetupFogTarget,     hook_setupFogPlayer);
    unhookOne(gClientUpdateTarget, hook_clientUpdate);
#if defined(__ANDROID__) && defined(BEDROCK_LOD_USE_PRELOADER)
    if (gClientUpdateVtableSlot && gOrigClientUpdate) {
        const long pageSize = ::sysconf(_SC_PAGESIZE);
        const uintptr_t addr = reinterpret_cast<uintptr_t>(gClientUpdateVtableSlot);
        if (pageSize > 0) {
            void* page = reinterpret_cast<void*>(addr - addr % static_cast<uintptr_t>(pageSize));
            if (::mprotect(page, static_cast<size_t>(pageSize), PROT_READ | PROT_WRITE) == 0) {
                __atomic_store_n(gClientUpdateVtableSlot, gOrigClientUpdate, __ATOMIC_RELEASE);
                ::mprotect(page, static_cast<size_t>(pageSize), PROT_READ);
            }
        }
        gClientUpdateVtableSlot = nullptr;
    }
#endif
    unhookOne(gEglSwapTarget,      hook_eglSwapBuffers);

    gOrigRenderLevel    = nullptr;
    gOrigSetupFog       = nullptr;
    gOrigClientUpdate   = nullptr;
    gOrigEglSwapBuffers = nullptr;
    gGetLocalPlayer     = nullptr;
    gGetRegion          = nullptr;
    gGetBlock           = nullptr;
    gGetChunk           = nullptr;
    gGetDimensionId     = nullptr;
    gTessFns            = {};
    gFrameCb            = nullptr;
    gWorldRenderCb      = nullptr;
    gChunkSectionCb     = nullptr;
    gPlayerPosCb        = nullptr;
    gStructureCb        = nullptr;
    gDungeonCb          = nullptr;
    gDimensionCb        = nullptr;
#endif
    {
        std::lock_guard<std::mutex> lock(gLoadedChunksMutex);
        gLoadedVanillaChunks.clear();
        gLoadedChunkGrid.reset(0, 0);
    }
    mStatus = {};
    mInstalled = false;
}

bool BedrockHooks::loadMatchingProfile(const std::string& path, HookProfile& outProfile) {
    std::ifstream in(path);
    if (!in.is_open()) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string json = ss.str();

    const std::string ver = extractJsonStringField(json, "minecraft_version");
    if (ver.empty()) return false;

    outProfile.minecraftVersion = ver;
    outProfile.verified = extractJsonBoolField(json, "verified", outProfile.verified);

    auto overrideStr = [&](const char* key, std::string& dst) {
        const std::string v = extractJsonStringField(json, key);
        if (!v.empty()) dst = v;
    };
    overrideStr("render_level_signature",            outProfile.renderLevelSignature);
    overrideStr("setup_fog_player_signature",        outProfile.setupFogPlayerSignature);
    overrideStr("tessellator_begin_signature",       outProfile.tessellatorBeginSignature);
    overrideStr("tessellator_color_signature",       outProfile.tessellatorColorSignature);
    overrideStr("tessellator_vertex_signature",      outProfile.tessellatorVertexSignature);
    overrideStr("render_mesh_immediately2_signature",outProfile.renderMeshImmediately2Signature);
    overrideStr("client_instance_vtable_signature",  outProfile.clientInstanceVtableSignature);
    overrideStr("client_instance_update_signature",  outProfile.clientInstanceUpdateSignature);
    overrideStr("client_get_local_player_signature", outProfile.clientInstanceGetLocalPlayerSignature);
    overrideStr("client_get_region_signature",       outProfile.clientInstanceGetRegionSignature);
    overrideStr("block_source_get_block_signature",        outProfile.blockSourceGetBlockSignature);
    overrideStr("block_source_get_chunk_signature",        outProfile.blockSourceGetChunkSignature);
    overrideStr("block_source_get_dimension_id_signature", outProfile.blockSourceGetDimensionIdSignature);
    overrideStr("client_instance_typeinfo",                outProfile.clientInstanceTypeInfo);
    outProfile.tessellatorVertexOffset    = extractJsonIntField(json, "tessellator_vertex_offset", outProfile.tessellatorVertexOffset);
    outProfile.clientInstanceUpdateOffset = extractJsonIntField(json, "client_instance_update_offset", outProfile.clientInstanceUpdateOffset);
    outProfile.clientInstanceUpdateSlot = extractJsonIntField(json, "client_instance_update_slot", outProfile.clientInstanceUpdateSlot);
    outProfile.notes = extractJsonStringField(json, "notes");
    return true;
}

bool BedrockHooks::installEglSwapHook() {
#if defined(__ANDROID__) && defined(BEDROCK_LOD_USE_PRELOADER)
    void* sym = dlsym(RTLD_DEFAULT, "eglSwapBuffers");
    if (!sym) {
        void* eglLib = dlopen("libEGL.so", RTLD_LAZY);
        if (eglLib) sym = dlsym(eglLib, "eglSwapBuffers");
    }
    if (!sym) return false;
    pl::memory::FuncPtr orig = nullptr;
    if (pl::memory::hook(reinterpret_cast<pl::memory::FuncPtr>(sym),
                         reinterpret_cast<pl::memory::FuncPtr>(hook_eglSwapBuffers),
                         &orig) != 0) {
        return false;
    }
    gEglSwapTarget = sym;
    gOrigEglSwapBuffers = reinterpret_cast<EglSwapBuffersFn>(orig);
    return true;
#else
    return false;
#endif
}

bool BedrockHooks::installBedrockProfileHooks(const LodConfig& config, const HookProfile& profile) {
#if defined(__ANDROID__) && defined(BEDROCK_LOD_USE_PRELOADER)
    if (!platform::isLibraryLoaded("libminecraftpe.so")) {
        appendDiagLog("[hook] libminecraftpe.so not loaded yet; cannot resolve ARM64 signatures.");
        return false;
    }

    auto resolveSig = [&](const char* label, const std::string& sig, int offset = 0) -> uintptr_t {
        if (sig.empty()) return 0;
        const uintptr_t raw = pl::memory::resolveSignature(sig, "libminecraftpe.so");
        const uintptr_t addr = raw ? static_cast<uintptr_t>(static_cast<intptr_t>(raw) + offset) : 0;
        std::ostringstream os;
        os << "[sig] " << label << ": " << (addr ? "OK 0x" : "MISSING")
           << (addr ? [&]() { std::ostringstream h; h << std::hex << addr; return h.str(); }() : "");
        appendDiagLog(os.str());
        return addr;
    };

    const uintptr_t tbAddr  = resolveSig("Tessellator::begin", profile.tessellatorBeginSignature);
    const uintptr_t tcAddr  = resolveSig("Tessellator::color", profile.tessellatorColorSignature);
    const uintptr_t tvAddr  = resolveSig("Tessellator::vertex", profile.tessellatorVertexSignature, profile.tessellatorVertexOffset);
    const uintptr_t rmiAddr = resolveSig("MeshHelpers::renderMeshImmediately2", profile.renderMeshImmediately2Signature);

    gTessFns.begin                  = reinterpret_cast<decltype(gTessFns.begin)>(tbAddr);
    gTessFns.color                  = reinterpret_cast<decltype(gTessFns.color)>(tcAddr);
    gTessFns.vertex                 = reinterpret_cast<decltype(gTessFns.vertex)>(tvAddr);
    gTessFns.renderMeshImmediately2 = reinterpret_cast<decltype(gTessFns.renderMeshImmediately2)>(rmiAddr);
    mStatus.tessellatorReady = gTessFns.isComplete();

    if (mStatus.tessellatorReady) {
        const uintptr_t rlAddr = resolveSig("LevelRenderer::render", profile.renderLevelSignature);
        if (rlAddr) {
            pl::memory::FuncPtr orig = nullptr;
            if (pl::memory::hook(reinterpret_cast<pl::memory::FuncPtr>(rlAddr),
                                 reinterpret_cast<pl::memory::FuncPtr>(hook_renderLevel),
                                 &orig) == 0) {
                gRenderLevelTarget = reinterpret_cast<void*>(rlAddr);
                gOrigRenderLevel   = reinterpret_cast<RenderLevelFn>(orig);
                mStatus.renderLevelHooked = true;
                appendDiagLog("[hook] LevelRenderer::render: HOOKED");
            } else {
                appendDiagLog("[hook] LevelRenderer::render: pl::memory::hook FAILED");
            }
        }
    } else {
        appendDiagLog("[hook] Skipping LevelRenderer::render hook because Tessellator signatures are incomplete.");
    }

    const uintptr_t fogAddr = resolveSig("SetupFogPlayer", profile.setupFogPlayerSignature);
    if (fogAddr) {
        pl::memory::FuncPtr orig = nullptr;
        if (pl::memory::hook(reinterpret_cast<pl::memory::FuncPtr>(fogAddr),
                             reinterpret_cast<pl::memory::FuncPtr>(hook_setupFogPlayer),
                             &orig) == 0) {
            gSetupFogTarget = reinterpret_cast<void*>(fogAddr);
            gOrigSetupFog   = reinterpret_cast<SetupFogPlayerFn>(orig);
            mStatus.setupFogHooked = true;
            appendDiagLog("[hook] SetupFogPlayer: HOOKED");
        }
    }

    if (config.enableChunkCapture) {
        gGetLocalPlayer = reinterpret_cast<GetLocalPlayerFn>(
            resolveSig("ClientInstance::getLocalPlayer", profile.clientInstanceGetLocalPlayerSignature));
        gGetRegion = reinterpret_cast<GetRegionFn>(
            resolveSig("ClientInstance::getRegion", profile.clientInstanceGetRegionSignature));
        gGetBlock = reinterpret_cast<GetBlockFn>(
            resolveSig("BlockSource::getBlock", profile.blockSourceGetBlockSignature));
        gGetChunk = reinterpret_cast<GetChunkFn>(
            resolveSig("BlockSource::getChunk", profile.blockSourceGetChunkSignature));
        gGetDimensionId = reinterpret_cast<GetDimensionIdFn>(
            resolveSig("BlockSource::getDimensionId", profile.blockSourceGetDimensionIdSignature));
        mStatus.dimensionIdReady = (gGetDimensionId != nullptr);
        mStatus.chunkCaptureReady = (gGetLocalPlayer && gGetBlock);

        if (mStatus.chunkCaptureReady) {
            auto formatHex = [](uintptr_t v) {
                std::ostringstream h;
                h << "0x" << std::hex << v;
                return h.str();
            };
            auto resolveArm64AdrpAdd = [](uintptr_t addr) noexcept -> uintptr_t {
                if (!addr) return 0;
                uint32_t insns[2]{0, 0};
                std::memcpy(insns, reinterpret_cast<const void*>(addr), sizeof(insns));
                const uint32_t page = insns[0];
                const uint32_t add  = insns[1];
                const uint32_t reg  = page & 31u;
                if ((page & 0x9F000000u) != 0x90000000u ||
                    (add & 0xFFC00000u) != 0x91000000u ||
                    ((add >> 5) & 31u) != reg ||
                    (add & 31u) != reg) {
                    return 0;
                }
                const int64_t imm = static_cast<int64_t>(((page >> 29) & 3u) | ((page >> 3) & 0x1FFFFCu));
                const int64_t off = (imm >= 0x100000 ? imm - 0x200000 : imm) * 4096;
                return static_cast<uintptr_t>(
                    static_cast<intptr_t>(addr & ~uintptr_t{4095}) + off + ((add >> 10) & 4095u));
            };
            auto isRelroSlot = [](uintptr_t moduleAddr, uintptr_t slotAddr) noexcept -> bool {
                Dl_info info{};
                if (::dladdr(reinterpret_cast<const void*>(moduleAddr), &info) == 0 || !info.dli_fbase) {
                    return false;
                }
                struct RelroQuery {
                    uintptr_t base;
                    uintptr_t slot;
                } query{reinterpret_cast<uintptr_t>(info.dli_fbase), slotAddr};
                return ::dl_iterate_phdr(
                           [](dl_phdr_info* phdr, size_t, void* data) -> int {
                               const auto* q = static_cast<const RelroQuery*>(data);
                               if (phdr->dlpi_addr != q->base) return 0;
                               for (size_t i = 0; i < phdr->dlpi_phnum; ++i) {
                                   const auto& h = phdr->dlpi_phdr[i];
                                   const uintptr_t start = q->base + h.p_vaddr;
                                   if (h.p_type == PT_GNU_RELRO &&
                                       h.p_memsz >= sizeof(ClientUpdateFn) &&
                                       q->slot >= start &&
                                       (q->slot - start) <= (h.p_memsz - sizeof(ClientUpdateFn))) {
                                       return 1;
                                   }
                               }
                               return 0;
                           },
                           &query) != 0;
            };
            auto isCleanPrologue = [](uintptr_t addr) noexcept -> bool {
                if (addr < 0x10000ULL) return false;
                const auto* w = reinterpret_cast<const uint32_t*>(addr);
                const uint32_t w0 = w[0];
                const uint32_t w1 = w[1];
                // SUB SP, SP, #imm
                if ((w0 & 0xFF8003FFu) == 0xD10003FFu) return true;
                // BTI / PACIASP / PACIBSP followed by SUB SP, SP, #imm or STP x29, x30
                if (w0 == 0xD503245Fu || w0 == 0xD503233Fu || w0 == 0xD503237Fu) {
                    if ((w1 & 0xFF8003FFu) == 0xD10003FFu) return true;
                    if ((w1 & 0xFFC07FFFu) == 0xA9807BFDu) return true;
                }
                // STP x29, x30, [SP, #-imm]! or STP D..., [SP, #-imm]!
                if ((w0 & 0xFFC07FFFu) == 0xA9807BFDu) return true;
                return false;
            };

            const uintptr_t cuBody = profile.clientInstanceUpdateSignature.empty()
                ? 0
                : pl::memory::resolveSignature(profile.clientInstanceUpdateSignature, "libminecraftpe.so");
            const uintptr_t cuAddr = cuBody
                ? static_cast<uintptr_t>(static_cast<intptr_t>(cuBody) + profile.clientInstanceUpdateOffset)
                : 0;
            const uintptr_t vtableAddr = resolveArm64AdrpAdd(profile.clientInstanceVtableSignature.empty()
                ? 0
                : pl::memory::resolveSignature(profile.clientInstanceVtableSignature, "libminecraftpe.so"));

            // 1. Preferred: swap one read-only vtable pointer, only if it points at the expected function.
            if (vtableAddr && cuAddr && profile.clientInstanceUpdateSlot >= 0) {
                const uintptr_t slotAddr =
                    vtableAddr + static_cast<size_t>(profile.clientInstanceUpdateSlot) * sizeof(ClientUpdateFn);
                if ((slotAddr % alignof(ClientUpdateFn)) == 0 && isRelroSlot(cuBody, slotAddr)) {
                    auto* slot = reinterpret_cast<ClientUpdateFn*>(slotAddr);
                    const ClientUpdateFn cur = *slot;
                    const uintptr_t target = reinterpret_cast<uintptr_t>(cur);
                    const long pageSize = ::sysconf(_SC_PAGESIZE);
                    if (pageSize > 0 && (target == cuAddr || (target <= cuBody && cuBody - target <= 128))) {
                        void* page = reinterpret_cast<void*>(slotAddr - slotAddr % static_cast<uintptr_t>(pageSize));
                        if (::mprotect(page, static_cast<size_t>(pageSize), PROT_READ | PROT_WRITE) == 0) {
                            gOrigClientUpdate = cur;  // set before the swap: the game thread may call at once
                            __atomic_store_n(slot, &hook_clientUpdate, __ATOMIC_RELEASE);
                            ::mprotect(page, static_cast<size_t>(pageSize), PROT_READ);
                            gClientUpdateVtableSlot = slot;
                            mStatus.clientUpdateHooked = true;
                            mStatus.chunkCaptureHooked = true;
                            appendDiagLog("[hook] ClientInstance::update: VTABLE_HOOKED at " + formatHex(slotAddr));
                        }
                    }
                }
            }

            // 2. Fallback: inline hook, only on something that looks like a function start.
            if (!mStatus.clientUpdateHooked && cuAddr) {
                pl::memory::FuncPtr orig = nullptr;
                if (!isCleanPrologue(cuAddr)) {
                    appendDiagLog("[sig] ClientInstance::update prologue check failed at " + formatHex(cuAddr));
                } else if (pl::memory::hook(reinterpret_cast<pl::memory::FuncPtr>(cuAddr),
                                            reinterpret_cast<pl::memory::FuncPtr>(hook_clientUpdate),
                                            &orig) == 0) {
                    gClientUpdateTarget = reinterpret_cast<void*>(cuAddr);
                    gOrigClientUpdate   = reinterpret_cast<ClientUpdateFn>(orig);
                    mStatus.clientUpdateHooked = true;
                    mStatus.chunkCaptureHooked = true;
                    appendDiagLog("[hook] ClientInstance::update: INLINE_HOOKED");
                }
            }
        }
    }

    mStatus.statusDetail = mStatus.renderLevelHooked
        ? "RenderDragon world-pass hook active"
        : "Signature mismatch for this Minecraft APK build; check bedrock_lod.log";
    return mStatus.renderLevelHooked || mStatus.setupFogHooked || mStatus.chunkCaptureHooked;
#else
    (void)config;
    (void)profile;
    return false;
#endif
}

std::string BedrockHooks::defaultHookProfilesJson() {
    const HookProfile p = defaultProfile();
    std::ostringstream ss;
    ss << "{\n"
       << "  \"minecraft_version\": \"" << p.minecraftVersion << "\",\n"
       << "  \"verified\": true,\n"
       << "  \"client_instance_typeinfo\": \"" << p.clientInstanceTypeInfo << "\",\n"
       << "  \"render_level_signature\": \"" << p.renderLevelSignature << "\",\n"
       << "  \"setup_fog_player_signature\": \"" << p.setupFogPlayerSignature << "\",\n"
       << "  \"tessellator_begin_signature\": \"" << p.tessellatorBeginSignature << "\",\n"
       << "  \"tessellator_color_signature\": \"" << p.tessellatorColorSignature << "\",\n"
       << "  \"tessellator_vertex_signature\": \"" << p.tessellatorVertexSignature << "\",\n"
       << "  \"tessellator_vertex_offset\": " << p.tessellatorVertexOffset << ",\n"
       << "  \"render_mesh_immediately2_signature\": \"" << p.renderMeshImmediately2Signature << "\",\n"
       << "  \"client_instance_vtable_signature\": \"" << p.clientInstanceVtableSignature << "\",\n"
       << "  \"client_instance_update_slot\": " << p.clientInstanceUpdateSlot << ",\n"
       << "  \"client_instance_update_signature\": \"" << p.clientInstanceUpdateSignature << "\",\n"
       << "  \"client_instance_update_offset\": " << p.clientInstanceUpdateOffset << ",\n"
       << "  \"client_get_local_player_signature\": \"" << p.clientInstanceGetLocalPlayerSignature << "\",\n"
       << "  \"client_get_region_signature\": \"" << p.clientInstanceGetRegionSignature << "\",\n"
       << "  \"block_source_get_block_signature\": \"" << p.blockSourceGetBlockSignature << "\",\n"
       << "  \"block_source_get_chunk_signature\": \"" << p.blockSourceGetChunkSignature << "\",\n"
       << "  \"block_source_get_dimension_id_signature\": \"" << p.blockSourceGetDimensionIdSignature << "\",\n"
       << "  \"notes\": \"" << p.notes << "\"\n"
       << "}\n";
    return ss.str();
}

} // namespace bedrock_lod
