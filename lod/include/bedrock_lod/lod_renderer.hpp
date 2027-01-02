#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "bedrock_lod/config.hpp"
#include "bedrock_lod/terrain_simplifier.hpp"
#include "bedrock_lod/types.hpp"

namespace bedrock_lod {

/// What the textured backend needs about one quad. With it, the colour calls that follow carry
/// only the soft corner shadow of each vertex.
struct QuadLook {
    float albedo[3];  // unlit block colour, 0..1
    float top[3];     // colour of the block's top (grass fringe on sides)
    float light;      // face shade and sky / block light
    float fog[3];
    float fogT;
    float topY;       // top edge in submitted vertex space
    float height;     // blocks from top to bottom edge
    int   step;       // block size of this detail level
    int   face;
    int   look;       // BlockLook
    int   overlay;    // texture id painted over a top face, 0 = none
};

/// Function pointers resolved from libminecraftpe.so for RenderDragon world-pass drawing.
struct TessellatorFns {
    void (*begin)(void* tessellator, void* debugCallback, int primitiveMode, int vertexCount, int noIndices){nullptr};
    void (*color)(void* tessellator, float r, float g, float b, float a){nullptr};
    void (*vertex)(void* tessellator, float x, float y, float z){nullptr};
    void (*renderMeshImmediately2)(void* screenContext, void* tessellator, void* material, char* renderData){nullptr};

    /// Optional: told each quad's base colour and face before its color() call.
    void (*quadInfo)(void* tessellator, const struct QuadLook& look){nullptr};

    bool isComplete() const noexcept {
        return begin && color && vertex && renderMeshImmediately2;
    }
};

// LOD vertices are pushed this much further from the camera: same pixels on screen, but real
// terrain always wins the depth test where the two overlap. No gaps, no distortion.
inline constexpr float kLodDepthPush = 1.004f;

struct RenderViewParams {
    Vec3d                 cameraPos{};
    Vec3f                 cameraForward{0.0f, 0.0f, 1.0f}; // Normalized horizontal or 3D look direction
    float                 cameraHorizWeight{1.0f};         // cos(pitch) — disables horizontal cone cull when looking straight up/down
    bool                  hasCameraForward{false};
    float                 cameraPitchDeg{0.0f};              // positive looks down
    float                 tanHalfFovX{0.0f};                 // 0 = unknown, use the wide cone
    float                 tanHalfFovY{0.0f};
    std::array<float, 16> viewProjColumnMajor{
        1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1
    };
    float vanillaRenderDistance{128.0f};
    float fogStart{192.0f};
    float fogEnd{512.0f};
    Vec3f fogColor{0.68f, 0.80f, 0.96f};
    float skyBrightness{1.0f};
    int   viewportWidth{1280};
    int   viewportHeight{720};
    bool  valid{false};
};

/// Single camera-relative shaded quad ready for RenderDragon Tessellator::QuadList submission.
struct TessQuad {
    std::array<Vec3f, 4> pos{}; // Section-local coordinates
    Vec3f center{};             // Section-local quad centroid
    bool feature{false};        // tree, plant or step
    float minX{0.0f}, maxX{0.0f};
    float minZ{0.0f}, maxZ{0.0f};
    float r{1.0f}, g{1.0f}, b{1.0f}, a{1.0f};
    float texMul{1.0f};         // Pre-baked world-space voxel grain multiplier (zero per-frame hash cost)
    uint8_t flags{0};
    uint8_t faceDir{1};         // FaceDir (0..5) for O(1) CPU back-face culling
    bool isWater{false};
    float mul{1.0f};                          // face shade and light already applied to r, g, b
    float albedo[3]{1.0f, 1.0f, 1.0f};
    float top[3]{1.0f, 1.0f, 1.0f};
    std::array<float, 4> corner{1.0f, 1.0f, 1.0f, 1.0f};  // soft shadow per vertex
    BlockLook look{BlockLook::Plain};
    uint16_t overlay{0};                      // texture painted over a top face
};

/// Dual-backend Mobile LOD Renderer:
///   1. RenderDragon In-World Path (`renderViaTessellator`):
///      Runs directly inside `LevelRenderer::render` using Bedrock's real camera matrix,
///      depth buffer, and precompiled material (works on both GLES3 and Vulkan/ANGLE).
///   2. Direct OpenGL ES 3.0 Path (`render`):
///      Standalone VAO/VBO/IBO shader renderer with 16-byte PackedLodVertex & Bayer dither.
class LodRenderer {
public:
    LodRenderer() = default;
    ~LodRenderer();

    LodRenderer(const LodRenderer&) = delete;
    LodRenderer& operator=(const LodRenderer&) = delete;

    /// Initializes shaders & GL objects on the active EGL/GLES3 context.
    bool init();

    /// Releases all GPU buffers and shader programs on the active GL context.
    void shutdown();

    bool isInitialized() const noexcept { return mInitialized; }

    /// Uploads up to maxUploads pending meshes into GPU VAO/VBO/IBO objects AND CPU quad cache
    /// (CPU cache feeds the RenderDragon Tessellator world-pass renderer).
    size_t uploadPending(std::vector<std::shared_ptr<LodSectionMesh>>& meshes, size_t maxUploads,
                         float skirtInsetBlocks = 0.10f, float waterLevelInset = 0.125f);

    /// Stores pending meshes into the CPU-only RenderDragon quad cache (no GL context required).
    size_t cacheMeshesForTessellator(std::vector<std::shared_ptr<LodSectionMesh>>& meshes, size_t maxUploads,
                                     float skirtInsetBlocks = 0.10f, float waterLevelInset = 0.125f);

    /// Removes cached/GPU buffers for an evicted section.
    void removeSection(const SectionPos& pos);

    /// Removes any uploaded/cached sections farther than maxRadiusBlocks from cameraPos.
    void pruneFarSections(const Vec3d& cameraPos, float maxRadiusBlocks);

    /// Unhides the LOD of chunks the game cannot be drawing from where the camera is.
    void keepLodOutOfGameView(LoadedChunkGrid& grid, const Vec3d& camera, float viewBlocks) const;

    /// Removes all cached/GPU section buffers.
    void clearSections();

    /// Renders visible opaque and water LOD terrain passes into the current GLES3 framebuffer.
    void render(const RenderViewParams& view, const LodConfig& config, RuntimeStats& outStats);

    /// Renders visible LOD terrain directly inside Minecraft's `LevelRenderer::render` pass
    /// using RenderDragon's Tessellator (camera-relative QuadList batches).
    /// Prefer supplying `loadedGrid` (1 lock/frame) to skip vanilla chunks lock-free;
    /// falls back to `isChunkLoaded` predicate if `loadedGrid` is null/invalid.
    void renderViaTessellator(
        const RenderViewParams& view,
        const LodConfig& config,
        void* screenContext,
        void* tessellator,
        void* material,
        const TessellatorFns& fns,
        RuntimeStats& outStats,
        bool (*isChunkLoaded)(int chunkX, int chunkZ) noexcept = nullptr,
        const LoadedChunkGrid* loadedGrid = nullptr);

    /// Helper: builds shaded TessQuad list from a LodSectionMesh (host-testable).
    static std::vector<TessQuad> buildTessQuads(
        const std::vector<PackedLodVertex>& verts,
        const std::vector<uint32_t>& indices,
        bool isWater,
        float skyBrightness = 1.0f,
        float skirtInsetBlocks = 0.10f,
        float waterLevelInset = 0.125f,
        int worldMinX = 0,
        int worldMinZ = 0);

    /// Helper: computes distance-scaled downward depth bias for Z-fighting prevention.
    static float computeDepthBiasY(float baseBias, float horizDist, bool isWater, float waterInset) noexcept;

    /// Helper: computes smooth atmospheric fog blend factor [0..1].
    static float computeFogFactor(float dist, float fogStart, float fogEnd) noexcept;

    size_t uploadedSectionCount() const noexcept { return mGpuSections.size(); }

private:
    struct GpuBufferPair {
        uint32_t vao{0};
        uint32_t vbo{0};
        uint32_t ibo{0};
        uint32_t indexCount{0};
    };

    struct GpuSection {
        SectionPos            pos{};
        Vec3f                 worldOrigin{};
        Vec3f                 localMin{};
        Vec3f                 localMax{};
        GpuBufferPair         opaque{};
        GpuBufferPair         water{};
        std::vector<TessQuad> opaqueQuads;
        std::vector<TessQuad> waterQuads;
        std::vector<int16_t>  ground;  // LOD0 only: lowest top face per block, for stitching
    };

    struct QuadDrawItem {
        const GpuSection* sec{nullptr};
        const TessQuad*   quad{nullptr};
        Vec3f             relOrigin{};
        float             dist2{0.0f};
        float             dist{0.0f};
        bool              hasOverrideBounds{false};
        bool              isLoadedOverlay{false};
        float             ovMinX{0.0f}, ovMaxX{0.0f}, ovMinZ{0.0f}, ovMaxZ{0.0f};
    };

    bool compileShaders();
    bool isAreaCoveredByFiner(const SectionPos& area) const noexcept;
    void evictOverlappingSections(const SectionPos& pos);
    void destroyGpuBuffer(GpuBufferPair& pair);
    bool uploadBufferPair(
        GpuBufferPair& pair,
        const std::vector<PackedLodVertex>& verts,
        const std::vector<uint32_t>& indices);

    bool     mInitialized{false};
    uint32_t mProgram{0};

    // Cached uniform locations
    int mLocViewProj{-1};
    int mLocSectionOffset{-1};
    int mLocFadeRange{-1};
    int mLocFogRange{-1};
    int mLocFogColor{-1};
    int mLocSkyBrightness{-1};
    int mLocEnableDither{-1};
    int mLocIsWaterPass{-1};

    std::unordered_map<SectionPos, GpuSection, SectionPosHash> mGpuSections;
    bool                                                       mSectionsDirty{true};
    std::unordered_set<SectionPos, SectionPosHash>             mPartialAncestors;

    struct SectionSlice {
        float  dist{0.0f};
        size_t start{0};
        size_t end{0};
    };

    struct DrawSection {
        const GpuSection* sec{nullptr};
        Vec3f relOrigin{};
        float dist{0.0f};
        bool  needsChunkMask{false};
        bool  needsFinerMask{false};
        bool  isLoadedOverlay{false};
    };

    // Reusable per-frame scratch queues (zero heap allocations after warmup).
    std::vector<DrawSection>  mOpaqueSections;
    std::vector<DrawSection>  mWaterSections;
    std::vector<DrawSection>  mNearOpaque;
    std::vector<DrawSection>  mFarOpaque;
    std::vector<DrawSection>  mRemainingFar;
    std::vector<QuadDrawItem> mOpaqueDrawQueue;
    std::vector<QuadDrawItem> mWaterDrawQueue;
    std::vector<SectionSlice> mOpaqueSlices;
    std::vector<SectionSlice> mWaterSlices;
};

} // namespace bedrock_lod
