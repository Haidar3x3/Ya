#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include "bedrock_lod/config.hpp"
#include "bedrock_lod/lod_renderer.hpp"
#include "bedrock_lod/seed_scanner.hpp"
#include "bedrock_lod/types.hpp"

namespace bedrock_lod {

/// External version-keyed hook signature / offset profile.
/// Defaults ship with ARM64 signatures derived from QYCottage/BedrockTools (2026-12-18).
/// Any signature or offset can be overridden in config/hook_profiles.json.
struct HookProfile {
    std::string minecraftVersion{"1.26.71 / 26.71-arm64"};
    std::string renderLevelSignature;
    std::string setupFogPlayerSignature;
    std::string tessellatorBeginSignature;
    std::string tessellatorColorSignature;
    std::string tessellatorVertexSignature;
    int         tessellatorVertexOffset{-32};
    std::string renderMeshImmediately2Signature;
    std::string clientInstanceUpdateSignature;
    int         clientInstanceUpdateOffset{-36};
    std::string clientInstanceVtableSignature;
    int         clientInstanceUpdateSlot{11};
    std::string clientInstanceGetLocalPlayerSignature;
    std::string clientInstanceGetRegionSignature;
    std::string blockSourceGetBlockSignature;
    std::string blockSourceGetChunkSignature;
    std::string blockSourceGetDimensionIdSignature;
    std::string clientInstanceTypeInfo{"14ClientInstance"};
    int         getRenderDistanceVtableSlot{-1};
    int         getCameraPosVtableSlot{-1};
    bool        verified{true};
    std::string notes;
};

struct WorldRenderContext {
    void*          levelRenderer{nullptr};
    void*          levelRendererPlayer{nullptr};
    void*          screenContext{nullptr};
    void*          tessellator{nullptr};
    void*          material{nullptr};
    RenderViewParams view{};
    TessellatorFns tessFns{};
};

struct HookStatus {
    bool        eglSwapHooked{false};
    bool        bedrockProfileLoaded{false};
    bool        renderLevelHooked{false};
    bool        setupFogHooked{false};
    bool        tessellatorReady{false};
    bool        clientUpdateHooked{false};
    bool        chunkCaptureReady{false};
    bool        chunkCaptureHooked{false};
    bool        dimensionIdReady{false};
    int         currentDimensionId{0};
    uint64_t    worldRenderFrames{0};
    uint64_t    clientTicks{0};
    uint64_t    capturedChunks{0};
    float       lastVanillaFogStart{96.0f};
    float       lastVanillaFogEnd{128.0f};
    std::string detectedGameVersion{"unknown"};
    std::string statusDetail;
};

/// Real Minecraft Bedrock block color + material classification helper (host-testable).
struct ClassifiedBlock {
    uint8_t            r{128};
    uint8_t            g{128};
    uint8_t            b{128};
    BlockMaterialClass material{BlockMaterialClass::OpaqueSolid};
    uint8_t            flags{0};
};

/// Classifies a Bedrock namespaced block name (e.g. "minecraft:grass_block") into LOD color & class.
ClassifiedBlock classifyBedrockBlockName(const std::string& fullName) noexcept;

/// Returns true for tiny surface clutter (flowers, tall grass, snow layers, rails, etc.)
/// that should be skipped during top-surface LOD probing to avoid floating spikes.
bool isNonTerrainClutterName(const std::string& fullName) noexcept;

/// Checks if world block coordinate (wx, wz) belongs to a chunk currently loaded in vanilla Minecraft.
using LoadedChunkPredicate = std::function<bool(int chunkX, int chunkZ)>;

/// Installs safe runtime hooks via LeviLauncher PreLoader (`pl::memory::hook` / GlossHook):
///   - `LevelRenderer::render`: renders 3D LOD terrain inside RenderDragon's actual world pass
///   - `SetupFogPlayer`: reads vanilla fog distance & pushes fog outward for distant LOD visibility
///   - `ClientInstance::update` + `BlockSource`: incrementally captures real terrain into LodManager
///   - `eglSwapBuffers`: lifecycle / fallback hook when RenderDragon world hook is unavailable
class BedrockHooks {
public:
    using FrameCallback        = std::function<void(int width, int height)>;
    using WorldRenderCallback  = std::function<void(const WorldRenderContext& ctx)>;
    using ChunkSectionCallback = std::function<void(std::shared_ptr<LodSectionData> section)>;
    using PlayerPosCallback    = std::function<void(const Vec3d& playerPos)>;
    using StructureFoundCallback = std::function<void(const StructureObservation& obs)>;
    using DungeonFoundCallback   = std::function<void(const DungeonObservation& obs)>;
    using DimensionChangedCallback = std::function<void(int dimId)>;

    static BedrockHooks& instance();

    bool install(
        const LodConfig& config,
        const std::string& configDir,
        const std::string& dataDir,
        FrameCallback onFrame,
        WorldRenderCallback onWorldRender = {},
        ChunkSectionCallback onChunkSection = {},
        PlayerPosCallback onPlayerPos = {},
        StructureFoundCallback onStructure = {},
        DungeonFoundCallback onDungeon = {},
        DimensionChangedCallback onDimensionChanged = {});

    void uninstall();

    /// Returns true if chunk (chunkX, chunkZ) is currently loaded in vanilla Minecraft.
    static bool isChunkLoadedInVanilla(int chunkX, int chunkZ) noexcept;

    /// Copies the latest vanilla loaded-chunk occupancy grid in 1 lock for fast lock-free rendering.
    static bool copyLoadedChunkGrid(LoadedChunkGrid& outGrid) noexcept;

    /// Returns approximate loaded vanilla chunk radius (in blocks) around player.
    static float loadedVanillaRadiusBlocks() noexcept;

    /// Returns last detected Bedrock dimension id (0=Overworld, 1=Nether, 2=End).
    static int currentDimensionId() noexcept;

    /// Updates live runtime hook settings (called when user changes sliders/toggles in ModMenu).
    static void applyLiveConfig(const LodConfig& config) noexcept;

    /// Clears captured-chunk scan history so nearby chunks will be re-sampled fresh.
    static void resetCapturedHistory() noexcept;

    HookStatus status() const noexcept { return mStatus; }
    static HookProfile defaultProfile();
    static std::string defaultHookProfilesJson();
    void appendDiagLog(const std::string& line) const;

private:
    BedrockHooks() = default;

    bool loadMatchingProfile(const std::string& path, HookProfile& outProfile);
    bool installEglSwapHook();
    bool installBedrockProfileHooks(const LodConfig& config, const HookProfile& profile);

    HookStatus               mStatus{};
    FrameCallback            mOnFrame{};
    WorldRenderCallback      mOnWorldRender{};
    ChunkSectionCallback     mOnChunkSection{};
    PlayerPosCallback        mOnPlayerPos{};
    StructureFoundCallback   mOnStructure{};
    DungeonFoundCallback     mOnDungeon{};
    DimensionChangedCallback mOnDimensionChanged{};
    std::string              mDiagLogPath;
    bool                     mInstalled{false};
};

} // namespace bedrock_lod
