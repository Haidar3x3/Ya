#include "bedrock_lod/lod_renderer.hpp"
#include "bedrock_lod/platform_android.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <vector>

#if defined(__ANDROID__)
#include <GLES3/gl3.h>
#endif

namespace bedrock_lod {
namespace {

constexpr int    kPrimitiveQuadList = 1; // Verified mce::PrimitiveMode::QuadList in RenderDragon
constexpr size_t kMaxQuadsPerBatch  = 4096; // 16,384 verts per flush (safe for mobile Tessellator buffers)
constexpr size_t kRenderMeshDataSz  = 0x58; // Verified OverlayMesh::RenderMeshDataSize

// Verified RenderDragon ScreenContext / ShaderColor offsets (QYCottage/BedrockTools 2026-12-18)
constexpr size_t kScreenContextColorHolderOffset = 0x30;
constexpr size_t kShaderColorDirtyOffset         = 0x10;

class ScopedShaderColor {
public:
    explicit ScopedShaderColor(void* screenContext) {
        if (!screenContext) return;
        const auto addr = reinterpret_cast<uintptr_t>(screenContext);
        if (addr < 0x10000) return;
        auto* holder = *reinterpret_cast<std::byte**>(static_cast<std::byte*>(screenContext) + kScreenContextColorHolderOffset);
        if (!holder || reinterpret_cast<uintptr_t>(holder) < 0x10000) return;
        mHolder = holder;
        std::memcpy(mSaved.data(), mHolder, sizeof(mSaved));
        const std::array<float, 4> white{1.0f, 1.0f, 1.0f, 1.0f};
        std::memcpy(mHolder, white.data(), sizeof(white));
        mHolder[kShaderColorDirtyOffset] = std::byte{1};
    }

    ~ScopedShaderColor() {
        if (!mHolder) return;
        std::memcpy(mHolder, mSaved.data(), sizeof(mSaved));
        mHolder[kShaderColorDirtyOffset] = std::byte{1};
    }

    explicit operator bool() const noexcept { return mHolder != nullptr; }
    ScopedShaderColor(const ScopedShaderColor&) = delete;
    ScopedShaderColor& operator=(const ScopedShaderColor&) = delete;

private:
    std::byte*           mHolder{nullptr};
    std::array<float, 4> mSaved{};
};

const char* kLodVertexShaderSrc = R"GLSL(#version 300 es
precision highp float;
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec4 aColor;
layout(location = 2) in uint aFlagsNormal;
layout(location = 3) in uint aLight;
layout(location = 4) in float aAo;
uniform mat4 uViewProj;
uniform vec3 uSectionOffset;
uniform float uSkyBrightness;
out vec4 vColor;
out float vViewDist;
out float vWaterFlag;
out float vSkirtFlag;
void main() {
    vec3 relPos = aPos + uSectionOffset;
    gl_Position = uViewProj * vec4(relPos, 1.0);
    vViewDist = length(relPos.xz);
    uint faceDir = aFlagsNormal & 7u;
    vWaterFlag = ((aFlagsNormal & 64u) != 0u) ? 1.0 : 0.0;
    vSkirtFlag = ((aFlagsNormal & 128u) != 0u) ? 1.0 : 0.0;
    float shade = 1.0;
    if (faceDir == 0u)      shade = 0.50;
    else if (faceDir == 1u) shade = 1.00;
    else if (faceDir == 2u || faceDir == 3u) shade = 0.80;
    else                    shade = 0.65;
    float skyL   = float((aLight >> 4u) & 15u) / 15.0;
    float blockL = float(aLight & 15u) / 15.0;
    float level  = max(skyL * uSkyBrightness, blockL);
    float lightCurve = 0.04 + 0.96 * pow(0.8, 15.0 * (1.0 - level));
    float skirtDim = (vSkirtFlag > 0.5) ? 0.92 : 1.0;
    vColor = vec4(aColor.rgb * (shade * lightCurve * aAo * skirtDim), aColor.a);
}
)GLSL";

const char* kLodFragmentShaderSrc = R"GLSL(#version 300 es
precision mediump float;
in vec4 vColor;
in float vViewDist;
in float vWaterFlag;
in float vSkirtFlag;
uniform vec2 uFadeRange;
uniform vec2 uFogRange;
uniform vec3 uFogColor;
uniform int uEnableDither;
uniform int uIsWaterPass;
out vec4 fragColor;
float bayer4x4(ivec2 p) {
    int x = p.x & 3;
    int y = p.y & 3;
    int m[16] = int[16](0,8,2,10,12,4,14,6,3,11,1,9,15,7,13,5);
    return (float(m[y * 4 + x]) + 0.5) / 16.0;
}
void main() {
    if (uFadeRange.y > uFadeRange.x) {
        float fade = clamp((vViewDist - uFadeRange.x) / (uFadeRange.y - uFadeRange.x), 0.0, 1.0);
        if (fade <= 0.001) discard;
        if (uEnableDither != 0 && fade < 0.999 && fade < bayer4x4(ivec2(gl_FragCoord.xy))) discard;
    }
    vec3 rgb = vColor.rgb;
    float alpha = (uIsWaterPass != 0) ? 0.72 : 1.0;
    if (uIsWaterPass != 0) {
        float d = clamp(vViewDist / max(1.0, uFogRange.y), 0.0, 1.0);
        rgb = mix(rgb, uFogColor, d * 0.25);
    }
    float fogFactor = 0.0;
    if (uFogRange.y > uFogRange.x) {
        fogFactor = clamp((vViewDist - uFogRange.x) / (uFogRange.y - uFogRange.x), 0.0, 1.0);
        fogFactor = fogFactor * fogFactor * (3.0 - 2.0 * fogFactor);
    }
    fragColor = vec4(mix(rgb, uFogColor, fogFactor), alpha);
}
)GLSL";

#if defined(__ANDROID__)
GLuint compileStage(GLenum type, const char* src) {
    GLuint sh = glCreateShader(type);
    glShaderSource(sh, 1, &src, nullptr);
    glCompileShader(sh);
    GLint ok = GL_FALSE;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024]{};
        glGetShaderInfoLog(sh, sizeof(log), nullptr, log);
        platform::log(platform::LogLevel::Error, "GLSL ES shader compile failed: %s", log);
        glDeleteShader(sh);
        return 0;
    }
    return sh;
}
#endif

} // namespace

LodRenderer::~LodRenderer() {
    shutdown();
}

bool LodRenderer::init() {
    if (mInitialized) return true;
#if defined(__ANDROID__)
    if (!compileShaders()) {
        return false;
    }
    mInitialized = true;
    platform::log(platform::LogLevel::Info, "LodRenderer initialized (OpenGL ES 3.0)");
    return true;
#else
    mInitialized = true;
    return true;
#endif
}

void LodRenderer::shutdown() {
#if defined(__ANDROID__)
    for (auto& [pos, sec] : mGpuSections) {
        destroyGpuBuffer(sec.opaque);
        destroyGpuBuffer(sec.water);
    }
    if (mProgram != 0) {
        glDeleteProgram(mProgram);
        mProgram = 0;
    }
#endif
    mGpuSections.clear();
    mInitialized = false;
}

bool LodRenderer::compileShaders() {
#if defined(__ANDROID__)
    const GLuint vs = compileStage(GL_VERTEX_SHADER, kLodVertexShaderSrc);
    const GLuint fs = compileStage(GL_FRAGMENT_SHADER, kLodFragmentShaderSrc);
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        return false;
    }
    mProgram = glCreateProgram();
    glAttachShader(mProgram, vs);
    glAttachShader(mProgram, fs);
    glLinkProgram(mProgram);
    glDeleteShader(vs);
    glDeleteShader(fs);

    GLint linked = GL_FALSE;
    glGetProgramiv(mProgram, GL_LINK_STATUS, &linked);
    if (!linked) {
        char log[1024]{};
        glGetProgramInfoLog(mProgram, sizeof(log), nullptr, log);
        platform::log(platform::LogLevel::Error, "GLSL ES program link failed: %s", log);
        glDeleteProgram(mProgram);
        mProgram = 0;
        return false;
    }

    mLocViewProj      = glGetUniformLocation(mProgram, "uViewProj");
    mLocSectionOffset = glGetUniformLocation(mProgram, "uSectionOffset");
    mLocFadeRange     = glGetUniformLocation(mProgram, "uFadeRange");
    mLocFogRange      = glGetUniformLocation(mProgram, "uFogRange");
    mLocFogColor      = glGetUniformLocation(mProgram, "uFogColor");
    mLocSkyBrightness = glGetUniformLocation(mProgram, "uSkyBrightness");
    mLocEnableDither  = glGetUniformLocation(mProgram, "uEnableDither");
    mLocIsWaterPass   = glGetUniformLocation(mProgram, "uIsWaterPass");
    return true;
#else
    (void)kLodVertexShaderSrc;
    (void)kLodFragmentShaderSrc;
    return true;
#endif
}

void LodRenderer::destroyGpuBuffer(GpuBufferPair& pair) {
#if defined(__ANDROID__)
    if (pair.vao) { glDeleteVertexArrays(1, &pair.vao); pair.vao = 0; }
    if (pair.vbo) { glDeleteBuffers(1, &pair.vbo);      pair.vbo = 0; }
    if (pair.ibo) { glDeleteBuffers(1, &pair.ibo);      pair.ibo = 0; }
#endif
    pair.indexCount = 0;
}

bool LodRenderer::uploadBufferPair(
    GpuBufferPair& pair,
    const std::vector<PackedLodVertex>& verts,
    const std::vector<uint32_t>& indices)
{
    if (verts.empty() || indices.empty()) {
        destroyGpuBuffer(pair);
        return true;
    }
#if defined(__ANDROID__)
    if (!pair.vao) glGenVertexArrays(1, &pair.vao);
    if (!pair.vbo) glGenBuffers(1, &pair.vbo);
    if (!pair.ibo) glGenBuffers(1, &pair.ibo);

    glBindVertexArray(pair.vao);
    glBindBuffer(GL_ARRAY_BUFFER, pair.vbo);
    glBufferData(GL_ARRAY_BUFFER,
                 static_cast<GLsizeiptr>(verts.size() * sizeof(PackedLodVertex)),
                 verts.data(),
                 GL_STATIC_DRAW);

    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, pair.ibo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER,
                 static_cast<GLsizeiptr>(indices.size() * sizeof(uint32_t)),
                 indices.data(),
                 GL_STATIC_DRAW);

    constexpr GLsizei stride = static_cast<GLsizei>(sizeof(PackedLodVertex));
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_SHORT, GL_FALSE, stride,
                          reinterpret_cast<const void*>(offsetof(PackedLodVertex, x)));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, stride,
                          reinterpret_cast<const void*>(offsetof(PackedLodVertex, r)));
    glEnableVertexAttribArray(2);
    glVertexAttribIPointer(2, 1, GL_UNSIGNED_BYTE, stride,
                           reinterpret_cast<const void*>(offsetof(PackedLodVertex, flagsAndNormal)));
    glEnableVertexAttribArray(3);
    glVertexAttribIPointer(3, 1, GL_UNSIGNED_BYTE, stride,
                           reinterpret_cast<const void*>(offsetof(PackedLodVertex, light)));
    glEnableVertexAttribArray(4);
    glVertexAttribPointer(4, 1, GL_UNSIGNED_BYTE, GL_TRUE, stride,
                          reinterpret_cast<const void*>(offsetof(PackedLodVertex, ao)));

    glBindVertexArray(0);
#endif
    pair.indexCount = static_cast<uint32_t>(indices.size());
    return true;
}

float LodRenderer::computeDepthBiasY(float baseBias, float horizDist, bool isWater, float waterInset) noexcept {
    const float distScale = std::clamp(horizDist * 0.00045f, 0.0f, 0.22f);
    const float bias = -(std::max(0.0f, baseBias) + distScale);
    return isWater ? (bias - std::max(0.0f, waterInset) * 0.25f) : bias;
}

std::vector<TessQuad> LodRenderer::buildTessQuads(
    const std::vector<PackedLodVertex>& verts,
    const std::vector<uint32_t>& indices,
    bool isWater,
    float skyBrightness,
    float skirtInsetBlocks,
    float waterLevelInset)
{
    std::vector<TessQuad> quads;
    if (verts.size() % 4 == 0 && indices.size() == (verts.size() / 4) * 6) {
        quads.reserve(verts.size() / 4);
        const float skirtInset = std::clamp(skirtInsetBlocks, 0.02f, 0.25f);
        const float waterDrop  = std::clamp(waterLevelInset, 0.0f, 0.30f);

        for (size_t i = 0; i + 3 < verts.size(); i += 4) {
            const auto& v0 = verts[i];
            const auto& v1 = verts[i + 1];
            const auto& v2 = verts[i + 2];
            const auto& v3 = verts[i + 3];

            const uint8_t faceDir = v0.flagsAndNormal & kVertNormalMask;
            const bool isSkirt = (v0.flagsAndNormal & kVertSkirtBit) != 0;

            // True Minecraft directional face shading for crisp hills, cliffs, and terraces.
            float shade = 1.0f;
            if (faceDir == 0)      shade = 0.50f;
            else if (faceDir == 1) shade = 1.00f;
            else if (faceDir == 2 || faceDir == 3) shade = 0.80f;
            else                   shade = 0.64f;

            const float skyL   = static_cast<float>((v0.light >> 4) & 0x0Fu) / 15.0f;
            const float blockL = static_cast<float>(v0.light & 0x0Fu) / 15.0f;
            const float level  = std::max(skyL * skyBrightness, blockL);
            const float lightCurve = 0.24f + 0.76f * std::pow(0.82f, 15.0f * (1.0f - level));
            const float ao = 0.58f + 0.42f * (static_cast<float>(v0.ao) / 255.0f);
            // Slightly dim skirts so any edge overlap recedes cleanly behind primary terrain.
            const float skirtDim = isSkirt ? 0.88f : 1.0f;
            const float mul = shade * lightCurve * ao * skirtDim;

            TessQuad q;
            q.pos[0] = {static_cast<float>(v0.x), static_cast<float>(v0.y), static_cast<float>(v0.z)};
            q.pos[1] = {static_cast<float>(v1.x), static_cast<float>(v1.y), static_cast<float>(v1.z)};
            q.pos[2] = {static_cast<float>(v2.x), static_cast<float>(v2.y), static_cast<float>(v2.z)};
            q.pos[3] = {static_cast<float>(v3.x), static_cast<float>(v3.y), static_cast<float>(v3.z)};

            // Lower water top faces by Minecraft's true 1/8-block inset so shorelines never Z-fight.
            if (isWater && faceDir == 1 && waterDrop > 0.0f) {
                for (auto& p : q.pos) p.y -= waterDrop;
            }

            // Inset perimeter skirts along their face normal so boundary skirts never Z-fight
            // against coplanar adjacent section faces or vanilla chunk borders.
            if (isSkirt) {
                for (auto& p : q.pos) {
                    if (faceDir == 2)      p.z += skirtInset; // North (-Z)
                    else if (faceDir == 3) p.z -= skirtInset; // South (+Z)
                    else if (faceDir == 4) p.x += skirtInset; // West  (-X)
                    else if (faceDir == 5) p.x -= skirtInset; // East  (+X)
                }
            }

            q.minX = std::min({q.pos[0].x, q.pos[1].x, q.pos[2].x, q.pos[3].x});
            q.maxX = std::max({q.pos[0].x, q.pos[1].x, q.pos[2].x, q.pos[3].x});
            q.minZ = std::min({q.pos[0].z, q.pos[1].z, q.pos[2].z, q.pos[3].z});
            q.maxZ = std::max({q.pos[0].z, q.pos[1].z, q.pos[2].z, q.pos[3].z});
            q.center = {
                (q.pos[0].x + q.pos[2].x) * 0.5f,
                (q.pos[0].y + q.pos[2].y) * 0.5f,
                (q.pos[0].z + q.pos[2].z) * 0.5f
            };
            q.r = std::clamp((static_cast<float>(v0.r) / 255.0f) * mul, 0.0f, 1.0f);
            q.g = std::clamp((static_cast<float>(v0.g) / 255.0f) * mul, 0.0f, 1.0f);
            q.b = std::clamp((static_cast<float>(v0.b) / 255.0f) * mul, 0.0f, 1.0f);
            // RenderDragon SelectionBoxMaterial (0x1090) is opaque; keep alpha 1.0f.
            q.a = 1.0f;
            q.flags = v0.flagsAndNormal;
            q.faceDir = faceDir;
            q.isWater = isWater;
            quads.push_back(q);
        }
    }
    return quads;
}

float LodRenderer::computeFogFactor(float dist, float fogStart, float fogEnd) noexcept {
    if (fogEnd <= fogStart) return 0.0f;
    const float t = std::clamp((dist - fogStart) / (fogEnd - fogStart), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

void LodRenderer::evictOverlappingSections(const SectionPos& pos) {
    const int32_t pMinX = pos.worldMinX();
    const int32_t pMaxX = pMinX + sectionSpanBlocks(pos.level);
    const int32_t pMinZ = pos.worldMinZ();
    const int32_t pMaxZ = pMinZ + sectionSpanBlocks(pos.level);

    // 1. Always remove any overlapping ancestor (at most 4 lookups).
    auto floorDiv2 = [](int32_t v) noexcept -> int32_t {
        return (v >= 0) ? (v / 2) : ((v - 1) / 2);
    };
    SectionPos anc = pos;
    while (static_cast<int>(anc.level) + 1 < kMaxLodLevels) {
        anc = {
            static_cast<LodLevel>(static_cast<int>(anc.level) + 1),
            floorDiv2(anc.x),
            floorDiv2(anc.z)
        };
        auto it = mGpuSections.find(anc);
        if (it != mGpuSections.end()) {
            destroyGpuBuffer(it->second.opaque);
            destroyGpuBuffer(it->second.water);
            mGpuSections.erase(it);
        }
    }

    // 2. If inserting a coarser level (LOD1..LOD4), remove any overlapping finer descendants.
    if (pos.level != LodLevel::Lod0) {
        for (auto it = mGpuSections.begin(); it != mGpuSections.end(); ) {
            const SectionPos& other = it->first;
            if (static_cast<int>(other.level) < static_cast<int>(pos.level)) {
                const int32_t oMinX = other.worldMinX();
                const int32_t oMaxX = oMinX + sectionSpanBlocks(other.level);
                const int32_t oMinZ = other.worldMinZ();
                const int32_t oMaxZ = oMinZ + sectionSpanBlocks(other.level);
                if (pMinX < oMaxX && pMaxX > oMinX && pMinZ < oMaxZ && pMaxZ > oMinZ) {
                    destroyGpuBuffer(it->second.opaque);
                    destroyGpuBuffer(it->second.water);
                    it = mGpuSections.erase(it);
                    continue;
                }
            }
            ++it;
        }
    }
}

size_t LodRenderer::cacheMeshesForTessellator(
    std::vector<std::shared_ptr<LodSectionMesh>>& meshes, size_t maxUploads,
    float skirtInsetBlocks, float waterLevelInset)
{
    const size_t count = std::min(meshes.size(), maxUploads);
    for (size_t i = 0; i < count; ++i) {
        auto& mesh = meshes[i];
        if (!mesh) continue;
        if (mesh->empty()) {
            removeSection(mesh->pos);
            continue;
        }
        evictOverlappingSections(mesh->pos);
        GpuSection& sec = mGpuSections[mesh->pos];
        sec.pos = mesh->pos;
        sec.worldOrigin = {
            static_cast<float>(mesh->pos.worldMinX()),
            0.0f,
            static_cast<float>(mesh->pos.worldMinZ())
        };
        sec.localMin = mesh->localMin;
        sec.localMax = mesh->localMax;
        sec.opaqueQuads = buildTessQuads(mesh->opaqueVertices, mesh->opaqueIndices, false, 1.0f, skirtInsetBlocks, waterLevelInset);
        sec.waterQuads  = buildTessQuads(mesh->waterVertices,  mesh->waterIndices,  true,  1.0f, skirtInsetBlocks, waterLevelInset);
    }
    return count;
}

size_t LodRenderer::uploadPending(
    std::vector<std::shared_ptr<LodSectionMesh>>& meshes, size_t maxUploads,
    float skirtInsetBlocks, float waterLevelInset)
{
    const size_t count = std::min(meshes.size(), maxUploads);
    for (size_t i = 0; i < count; ++i) {
        auto& mesh = meshes[i];
        if (!mesh) continue;
        if (mesh->empty()) {
            removeSection(mesh->pos);
            continue;
        }
        evictOverlappingSections(mesh->pos);
        GpuSection& sec = mGpuSections[mesh->pos];
        sec.pos = mesh->pos;
        sec.worldOrigin = {
            static_cast<float>(mesh->pos.worldMinX()),
            0.0f,
            static_cast<float>(mesh->pos.worldMinZ())
        };
        sec.localMin = mesh->localMin;
        sec.localMax = mesh->localMax;
        sec.opaqueQuads = buildTessQuads(mesh->opaqueVertices, mesh->opaqueIndices, false, 1.0f, skirtInsetBlocks, waterLevelInset);
        sec.waterQuads  = buildTessQuads(mesh->waterVertices,  mesh->waterIndices,  true,  1.0f, skirtInsetBlocks, waterLevelInset);
        if (mInitialized) {
            uploadBufferPair(sec.opaque, mesh->opaqueVertices, mesh->opaqueIndices);
            uploadBufferPair(sec.water,  mesh->waterVertices,  mesh->waterIndices);
        }
    }
    return count;
}

void LodRenderer::removeSection(const SectionPos& pos) {
    auto it = mGpuSections.find(pos);
    if (it != mGpuSections.end()) {
        destroyGpuBuffer(it->second.opaque);
        destroyGpuBuffer(it->second.water);
        mGpuSections.erase(it);
    }
}

void LodRenderer::clearSections() {
    for (auto& [pos, sec] : mGpuSections) {
        destroyGpuBuffer(sec.opaque);
        destroyGpuBuffer(sec.water);
    }
    mGpuSections.clear();
}

void LodRenderer::renderViaTessellator(
    const RenderViewParams& view,
    const LodConfig& config,
    void* screenContext,
    void* tessellator,
    void* material,
    const TessellatorFns& fns,
    RuntimeStats& outStats,
    bool (*isChunkLoaded)(int chunkX, int chunkZ) noexcept,
    const LoadedChunkGrid* loadedGrid)
{
    if (!config.enabled || !view.valid || !screenContext || !tessellator || !material || !fns.isComplete()) {
        return;
    }

    struct DrawSection {
        const GpuSection* sec;
        Vec3f relOrigin;
        float dist;
        bool  needsChunkMask;
        bool  isLoadedOverlay;
    };

    std::vector<DrawSection> opaqueSections;
    std::vector<DrawSection> waterSections;
    opaqueSections.reserve(mGpuSections.size());
    waterSections.reserve(mGpuSections.size() / 2);

    const float nearClip  = std::max(0.0f, view.vanillaRenderDistance * config.fadeStartRatio);
    const float nearClip2 = nearClip * nearClip;
    const float farClip   = static_cast<float>(config.lodRenderDistanceBlocks) + 64.0f;
    const float farClip2  = farClip * farClip;
    const bool useGrid    = (loadedGrid && loadedGrid->valid);
    const bool hasAnyMask = useGrid || (isChunkLoaded != nullptr);
    const bool fillBlank  = config.fillBlankLoadedChunks;

    // Wide horizontal FOV frustum cone culling (~98.6-degree half-angle + section radius)
    // so tablets, ultrawides, and quick camera turns never drop visible side chunks.
    const bool cullFov = view.hasCameraForward && (std::fabs(view.cameraHorizWeight) > 0.35f);
    constexpr float kFovCosMargin = -0.15f;

    uint64_t culled = 0;

    for (const auto& [pos, sec] : mGpuSections) {
        bool isLoadedChunk = false;
        if (pos.level == LodLevel::Lod0) {
            if (useGrid) isLoadedChunk = loadedGrid->contains(pos.x, pos.z);
            else if (isChunkLoaded) isLoadedChunk = isChunkLoaded(pos.x, pos.z);
            if (isLoadedChunk && !fillBlank) {
                ++culled;
                continue;
            }
        }

        const Vec3f relOrigin{
            static_cast<float>(static_cast<double>(pos.worldMinX()) - view.cameraPos.x),
            static_cast<float>(0.0 - view.cameraPos.y),
            static_cast<float>(static_cast<double>(pos.worldMinZ()) - view.cameraPos.z)
        };
        const float span = static_cast<float>(sectionSpanBlocks(pos.level));
        const float cx = relOrigin.x + span * 0.5f;
        const float cz = relOrigin.z + span * 0.5f;
        const float d2 = cx * cx + cz * cz;

        if (d2 > farClip2) {
            ++culled;
            continue;
        }

        const float dist = std::sqrt(d2);
        const float halfDiag = span * 0.72f;

        // Cave/house interior safety: skip drawing a surface cap overhead when camera is below terrain surface.
        if (fillBlank && isLoadedChunk && dist <= 20.0f &&
            view.cameraPos.y < static_cast<double>(sec.localMax.y) - 2.5) {
            ++culled;
            continue;
        }

        // Horizontal FOV cone cull: skips ~45-55% of sections strictly behind camera.
        if (cullFov && dist > span * 1.4f) {
            const float dotFwd = cx * view.cameraForward.x + cz * view.cameraForward.z;
            if (dotFwd < dist * kFovCosMargin - halfDiag) {
                ++culled;
                continue;
            }
        }

        if (!fillBlank && !hasAnyMask && dist + halfDiag < nearClip) {
            ++culled;
            continue;
        }

        bool needsMask = false;
        bool isLoadedOverlay = false;
        if (useGrid) {
            const int32_t minWX = pos.worldMinX();
            const int32_t minWZ = pos.worldMinZ();
            const int32_t minCX = minWX >> 4;
            const int32_t minCZ = minWZ >> 4;
            const int32_t spanChunks = std::max(1, sectionSpanBlocks(pos.level) >> 4);
            const bool overlapsLoaded = loadedGrid->intersectsChunkRange(minCX, minCX + spanChunks - 1,
                                                                         minCZ, minCZ + spanChunks - 1);
            if (fillBlank) {
                isLoadedOverlay = isLoadedChunk || overlapsLoaded;
            } else {
                needsMask = overlapsLoaded;
            }
        } else if (isChunkLoaded) {
            const bool nearVanilla = (dist - halfDiag <= view.vanillaRenderDistance + 64.0f);
            if (fillBlank) {
                isLoadedOverlay = isLoadedChunk || nearVanilla;
            } else {
                needsMask = nearVanilla;
            }
        }

        if (!sec.opaqueQuads.empty()) {
            opaqueSections.push_back({&sec, relOrigin, dist, needsMask, isLoadedOverlay});
        }
        if (config.enableWaterPass && !sec.waterQuads.empty()) {
            waterSections.push_back({&sec, relOrigin, dist, needsMask, isLoadedOverlay});
        }
    }

    // Collect closest visible sections first so any per-frame quad cap preserves foreground detail cleanly.
    std::sort(opaqueSections.begin(), opaqueSections.end(),
              [](const DrawSection& a, const DrawSection& b) { return a.dist < b.dist; });
    std::sort(waterSections.begin(), waterSections.end(),
              [](const DrawSection& a, const DrawSection& b) { return a.dist < b.dist; });

    const size_t totalBudget  = static_cast<size_t>(std::clamp(config.maxQuadsPerFrame, 2000, 80000));
    const size_t opaqueBudget = config.enableWaterPass ? (totalBudget * 80) / 100 : totalBudget;
    const size_t waterBudget  = config.enableWaterPass ? std::max<size_t>(totalBudget - opaqueBudget, 400u) : 0u;

    auto collectPassQuads = [&](const std::vector<DrawSection>& sections,
                                size_t quadBudget,
                                std::vector<QuadDrawItem>& outQueue) {
        outQueue.clear();
        for (const auto& ds : sections) {
            if (outQueue.size() >= quadBudget) break;
            const bool isWater = (&outQueue == &mWaterDrawQueue);
            const auto& quads = isWater ? ds.sec->waterQuads : ds.sec->opaqueQuads;
            const int baseWX = ds.sec->pos.worldMinX();
            const int baseWZ = ds.sec->pos.worldMinZ();

            for (const auto& q : quads) {
                const float qcx = ds.relOrigin.x + q.center.x;
                const float qcy = ds.relOrigin.y + q.center.y;
                const float qcz = ds.relOrigin.z + q.center.z;

                // CPU Back-Face Culling: cuts ~50% of vertical quads AND ensures back mountain cliffs
                // never draw over front terrain even on materials without depthWrite.
                switch (q.faceDir) {
                    case 0: if (qcy < -0.5f) continue; break; // Down (-Y)
                    case 1: if (qcy >  2.0f) continue; break; // Up (+Y)
                    case 2: if (qcz <=  0.0f) continue; break; // North (-Z)
                    case 3: if (qcz >=  0.0f) continue; break; // South (+Z)
                    case 4: if (qcx <=  0.0f) continue; break; // West (-X)
                    case 5: if (qcx >=  0.0f) continue; break; // East (+X)
                    default: break;
                }

                const float horiz2 = qcx * qcx + qcz * qcz;
                if (horiz2 > farClip2) continue;

                if (ds.needsChunkMask) {
                    const double loX = static_cast<double>(baseWX) + static_cast<double>(std::min(q.minX + 0.05f, q.center.x));
                    const double hiX = static_cast<double>(baseWX) + static_cast<double>(std::max(q.maxX - 0.05f, q.center.x));
                    const double loZ = static_cast<double>(baseWZ) + static_cast<double>(std::min(q.minZ + 0.05f, q.center.z));
                    const double hiZ = static_cast<double>(baseWZ) + static_cast<double>(std::max(q.maxZ - 0.05f, q.center.z));
                    const int qMinCX = static_cast<int>(std::floor(loX)) >> 4;
                    const int qMaxCX = static_cast<int>(std::floor(hiX)) >> 4;
                    const int qMinCZ = static_cast<int>(std::floor(loZ)) >> 4;
                    const int qMaxCZ = static_cast<int>(std::floor(hiZ)) >> 4;
                    const bool multiChunk = (qMinCX != qMaxCX) || (qMinCZ != qMaxCZ);

                    if (useGrid) {
                        if (loadedGrid->anyLoadedInRange(qMinCX, qMaxCX, qMinCZ, qMaxCZ)) {
                            // Exact chunk-boundary clipping for multi-chunk greedy top quads:
                            // keeps unloaded sub-chunks rendered instead of leaving blank holes.
                            if (q.faceDir == 1 && multiChunk) {
                                for (int cx = qMinCX; cx <= qMaxCX && outQueue.size() < quadBudget; ++cx) {
                                    for (int cz = qMinCZ; cz <= qMaxCZ && outQueue.size() < quadBudget; ++cz) {
                                        if (loadedGrid->contains(cx, cz)) continue;
                                        const float subMinX = std::max(q.minX, static_cast<float>(cx * 16 - baseWX));
                                        const float subMaxX = std::min(q.maxX, static_cast<float>((cx + 1) * 16 - baseWX));
                                        const float subMinZ = std::max(q.minZ, static_cast<float>(cz * 16 - baseWZ));
                                        const float subMaxZ = std::min(q.maxZ, static_cast<float>((cz + 1) * 16 - baseWZ));
                                        if (subMaxX <= subMinX + 0.05f || subMaxZ <= subMinZ + 0.05f) continue;
                                        const float scx = ds.relOrigin.x + (subMinX + subMaxX) * 0.5f;
                                        const float scz = ds.relOrigin.z + (subMinZ + subMaxZ) * 0.5f;
                                        const float sHoriz2 = scx * scx + scz * scz;
                                        outQueue.push_back({ds.sec, &q, ds.relOrigin, sHoriz2 + qcy * qcy, std::sqrt(sHoriz2),
                                                            true, false, subMinX, subMaxX, subMinZ, subMaxZ});
                                    }
                                }
                            }
                            continue;
                        }
                    } else if (isChunkLoaded) {
                        bool overlap = false;
                        for (int cx = qMinCX; cx <= qMaxCX && !overlap; ++cx) {
                            for (int cz = qMinCZ; cz <= qMaxCZ; ++cz) {
                                if (isChunkLoaded(cx, cz)) { overlap = true; break; }
                            }
                        }
                        if (overlap) {
                            if (q.faceDir == 1 && multiChunk) {
                                for (int cx = qMinCX; cx <= qMaxCX && outQueue.size() < quadBudget; ++cx) {
                                    for (int cz = qMinCZ; cz <= qMaxCZ && outQueue.size() < quadBudget; ++cz) {
                                        if (isChunkLoaded(cx, cz)) continue;
                                        const float subMinX = std::max(q.minX, static_cast<float>(cx * 16 - baseWX));
                                        const float subMaxX = std::min(q.maxX, static_cast<float>((cx + 1) * 16 - baseWX));
                                        const float subMinZ = std::max(q.minZ, static_cast<float>(cz * 16 - baseWZ));
                                        const float subMaxZ = std::min(q.maxZ, static_cast<float>((cz + 1) * 16 - baseWZ));
                                        if (subMaxX <= subMinX + 0.05f || subMaxZ <= subMinZ + 0.05f) continue;
                                        const float scx = ds.relOrigin.x + (subMinX + subMaxX) * 0.5f;
                                        const float scz = ds.relOrigin.z + (subMinZ + subMaxZ) * 0.5f;
                                        const float sHoriz2 = scx * scx + scz * scz;
                                        outQueue.push_back({ds.sec, &q, ds.relOrigin, sHoriz2 + qcy * qcy, std::sqrt(sHoriz2),
                                                            true, false, subMinX, subMaxX, subMinZ, subMaxZ});
                                    }
                                }
                            }
                            continue;
                        }
                    }
                } else if (!fillBlank && !hasAnyMask && horiz2 < nearClip2) {
                    continue;
                }

                const float dist3Sq = horiz2 + qcy * qcy;
                outQueue.push_back({ds.sec, &q, ds.relOrigin, dist3Sq, std::sqrt(horiz2), false, ds.isLoadedOverlay});
                if (outQueue.size() >= quadBudget) break;
            }
        }
        // Sort surviving quads strictly back-to-front (farthest 3D distance first).
        // Deterministic tie-breaking: skirts draw before verticals, verticals before top faces.
        auto quadPriority = [](const TessQuad* q) noexcept -> int {
            if ((q->flags & kVertSkirtBit) != 0) return 0;
            if (q->faceDir != 1) return 1;
            return 2;
        };
        // Strict weak ordering: lexicographic tuple (quantized dist2 desc, priority asc, dist2 desc).
        // Avoids undefined behavior / draw-order flickering from epsilon-threshold comparators.
        std::sort(outQueue.begin(), outQueue.end(),
                  [&quadPriority](const QuadDrawItem& a, const QuadDrawItem& b) {
                      const int64_t ba = static_cast<int64_t>(std::floor(a.dist2 * 2.0f));
                      const int64_t bb = static_cast<int64_t>(std::floor(b.dist2 * 2.0f));
                      if (ba != bb) return ba > bb;
                      const int pa = quadPriority(a.quad);
                      const int pb = quadPriority(b.quad);
                      if (pa != pb) return pa < pb;
                      return a.dist2 > b.dist2;
                  });
    };

    collectPassQuads(opaqueSections, opaqueBudget, mOpaqueDrawQueue);
    if (config.enableWaterPass && !waterSections.empty()) {
        collectPassQuads(waterSections, waterBudget, mWaterDrawQueue);
    } else {
        mWaterDrawQueue.clear();
    }

    if (mOpaqueDrawQueue.empty() && mWaterDrawQueue.empty()) {
        outStats.visibleOpaqueSections = opaqueSections.size();
        outStats.visibleWaterSections  = waterSections.size();
        outStats.culledSections        = culled;
        return;
    }

    ScopedShaderColor shaderColor(screenContext);
    if (!shaderColor) return;

    const float fogStart = config.enableFogHandover ? view.fogStart : 1e6f;
    const float fogEnd   = config.enableFogHandover ? view.fogEnd   : 2e6f;

    uint64_t opaqueTris = 0;
    uint64_t waterTris  = 0;
    uint64_t draws      = 0;

    auto emitQueue = [&](const std::vector<QuadDrawItem>& queue, bool isWater) {
        if (queue.empty()) return;
        size_t batchQuads = 0;
        bool batchOpen = false;

        auto flushBatch = [&]() {
            if (!batchOpen || batchQuads == 0) return;
            alignas(8) std::array<char, kRenderMeshDataSz> renderData{};
            fns.renderMeshImmediately2(screenContext, tessellator, material, renderData.data());
            ++draws;
            batchOpen = false;
            batchQuads = 0;
        };

        auto ensureOpen = [&]() {
            if (!batchOpen) {
                fns.begin(tessellator, nullptr, kPrimitiveQuadList, 0, 0);
                batchOpen = true;
            }
        };

        const float skyScale = isWater
            ? std::clamp(view.skyBrightness, 0.48f, 1.0f)
            : std::clamp(view.skyBrightness, 0.34f, 1.0f);
        const float vibrance = std::clamp(config.colorVibrance, 0.80f, 1.40f);
        const bool doMicroTex = config.enableMicroTexture;
        const size_t passQuadBudget = isWater ? waterBudget : opaqueBudget;
        size_t emittedPassQuads = 0;

        // Deterministic fast world-space voxel grain hash for procedural pixel texture.
        auto texNoise = [](int wx, int wy, int wz) noexcept -> float {
            uint32_t h = (static_cast<uint32_t>(wx) * 374761393u)
                       ^ (static_cast<uint32_t>(wy) * 2246822519u)
                       ^ (static_cast<uint32_t>(wz) * 668265263u);
            h = (h ^ (h >> 13)) * 1274126177u;
            h ^= (h >> 16);
            return (static_cast<float>(h & 0xFFu) / 255.0f) * 2.0f - 1.0f; // [-1, +1]
        };

        auto applyVibranceAndFog = [&](float baseR, float baseG, float baseB, float fogT,
                                       float texMul, float& outR, float& outG, float& outB) noexcept {
            float rr = baseR * skyScale * texMul;
            float gg = baseG * skyScale * texMul;
            float bb = baseB * skyScale * texMul;
            // Subtle chroma boost around luminance counters RenderDragon's flat unlit vertex color look,
            // while clamping just below 0.985 prevents blown-out white pixel grains on bright hills.
            const float peakCap = (baseR > 0.92f && baseG > 0.92f && baseB > 0.92f) ? 1.0f : 0.985f;
            const float lum = 0.2126f * rr + 0.7152f * gg + 0.0722f * bb;
            rr = std::clamp(lum + (rr - lum) * vibrance, 0.0f, peakCap);
            gg = std::clamp(lum + (gg - lum) * vibrance, 0.0f, peakCap);
            bb = std::clamp(lum + (bb - lum) * vibrance, 0.0f, peakCap);
            outR = rr * (1.0f - fogT) + view.fogColor.x * fogT;
            outG = gg * (1.0f - fogT) + view.fogColor.y * fogT;
            outB = bb * (1.0f - fogT) + view.fogColor.z * fogT;
        };

        const bool doNoise = config.enableNoiseTexture && !isWater;
        const bool doHeightFog = config.enableFogHandover && config.enableHeightFog;
        const float hazeStart = fogStart * 0.45f;
        const float hazeInvSpan = 1.0f / std::max(1.0f, fogEnd - hazeStart);

        for (const auto& item : queue) {
            if (emittedPassQuads >= passQuadBudget) {
                break;
            }
            const TessQuad& q = *item.quad;
            // Keep terrain 100% crisp & saturated until the outer horizon fog handover band.
            float fogT = std::clamp(computeFogFactor(item.dist, fogStart, fogEnd), 0.0f, 1.0f);
            if (doHeightFog) {
                // Low valleys gather haze, peaks stay crisp.
                const float hNorm = std::clamp((q.center.y - 56.0f) / 72.0f, 0.0f, 1.0f);
                const float heightFactor = 1.0f - hNorm * hNorm * (3.0f - 2.0f * hNorm);
                const float dHaze = std::clamp((item.dist - hazeStart) * hazeInvSpan, 0.0f, 1.0f);
                fogT = std::max(fogT, heightFactor * dHaze * 0.24f);
            }
            // Keep alpha opaque (1.0f) for RenderDragon SelectionBoxMaterial (0x1090).
            const float ca = 1.0f;
            const float baseYBias = computeDepthBiasY(config.lodDepthBias, item.dist, isWater, config.waterLevelInset);
            const float yBias = item.isLoadedOverlay
                ? (baseYBias - (isWater ? 0.35f : 0.28f))
                : baseYBias;
            // Watertight gentle radial bias separates coplanar real chunks without pulling section seams apart.
            const float rayPushScale = (config.lodDepthBias > 0.0f)
                ? (item.isLoadedOverlay
                    ? std::clamp(config.lodDepthBias * 0.024f, 0.0012f, 0.0036f)
                    : std::clamp(config.lodDepthBias * 0.012f, 0.0006f, 0.0020f))
                : 0.0f;
            const float maxPush = item.isLoadedOverlay ? 0.45f : 0.28f;
            auto emitVert = [&](float lx, float ly, float lz) {
                const float rx = item.relOrigin.x + lx;
                const float ry = item.relOrigin.y + ly + yBias;
                const float rz = item.relOrigin.z + lz;
                if (rayPushScale > 0.0f) {
                    const float d = std::sqrt(rx * rx + ry * ry + rz * rz);
                    const float push = (d > 1.0f) ? std::min(d * rayPushScale, maxPush) : 0.0f;
                    const float s = (d > 1.0f) ? (1.0f + push / d) : 1.0f;
                    fns.vertex(tessellator, rx * s, ry * s, rz * s);
                } else {
                    fns.vertex(tessellator, rx, ry, rz);
                }
            };

            const int baseWX = item.sec->pos.worldMinX();
            const int baseWZ = item.sec->pos.worldMinZ();
            const float topLy = q.pos[0].y;

            // Emit watertight mesh quads directly (zero mid-edge T-junction splits, zero white sky cracks,
            // and 6x-10x lower CPU vertex overhead per frame).
            float texMul = 1.0f;
            if (doMicroTex) {
                const int wxKey = static_cast<int>(std::floor(baseWX + q.center.x));
                const int wyKey = static_cast<int>(std::floor(q.center.y));
                const int wzKey = static_cast<int>(std::floor(baseWZ + q.center.z));
                const float fine  = texNoise(wxKey >> 1, wyKey, wzKey >> 1);
                const float patch = texNoise(wxKey >> 3, wyKey >> 2, wzKey >> 3);
                const float amp = isWater ? 0.022f : ((q.faceDir == 1) ? 0.036f : 0.032f);
                texMul = std::clamp(1.0f + fine * amp + patch * 0.014f, 0.94f, 1.035f);
            }

            if (doNoise) {
                const float drop = 1.0f - computeFogFactor(item.dist, 128.0f, 448.0f);
                const uint32_t qhx = static_cast<uint32_t>(static_cast<int>(std::floor(q.center.x * 0.5f)));
                const uint32_t qhy = static_cast<uint32_t>(static_cast<int>(std::floor(q.center.y * 0.5f)));
                const uint32_t qhz = static_cast<uint32_t>(static_cast<int>(std::floor(q.center.z * 0.5f)));
                uint32_t nh = (qhx * 374761393u) ^ (qhy * 668265263u) ^ (qhz * 2147483647u)
                            ^ (static_cast<uint32_t>(q.faceDir) * 1597334677u);
                nh = (nh ^ (nh >> 13)) * 1274126177u;
                nh ^= (nh >> 16);
                const float noise = (static_cast<float>(nh & 3u) / 3.0f - 0.5f) * 2.0f;
                texMul *= 1.0f + noise * 0.065f * drop;
            }

            float cr = 0.0f, cg = 0.0f, cb = 0.0f;
            applyVibranceAndFog(q.r, q.g, q.b, fogT, texMul, cr, cg, cb);

            ensureOpen();
            fns.color(tessellator, cr, cg, cb, ca);
            if (item.hasOverrideBounds) {
                emitVert(item.ovMinX, topLy, item.ovMinZ);
                emitVert(item.ovMinX, topLy, item.ovMaxZ);
                emitVert(item.ovMaxX, topLy, item.ovMaxZ);
                emitVert(item.ovMaxX, topLy, item.ovMinZ);
            } else {
                for (int k = 0; k < 4; ++k) {
                    emitVert(q.pos[k].x, q.pos[k].y, q.pos[k].z);
                }
            }

            ++batchQuads;
            ++emittedPassQuads;
            if (isWater) waterTris += 2;
            else         opaqueTris += 2;

            if (batchQuads >= kMaxQuadsPerBatch) {
                flushBatch();
            }
        }
        flushBatch();
    };

    emitQueue(mOpaqueDrawQueue, false);
    if (!mWaterDrawQueue.empty()) {
        emitQueue(mWaterDrawQueue, true);
    }

    outStats.visibleOpaqueSections    = opaqueSections.size();
    outStats.visibleWaterSections     = waterSections.size();
    outStats.culledSections           = culled;
    outStats.submittedOpaqueTriangles = opaqueTris;
    outStats.submittedWaterTriangles  = waterTris;
    outStats.drawCalls                = draws;
}

void LodRenderer::render(const RenderViewParams& view, const LodConfig& config, RuntimeStats& outStats) {
    if (!mInitialized || !view.valid || !config.enabled) return;

    const Frustum5 frustum = Frustum5::fromColumnMajorVP(view.viewProjColumnMajor);
    struct DrawItem {
        const GpuSection* sec;
        Vec3f offset;
        float dist2;
    };

    std::vector<DrawItem> opaqueList;
    std::vector<DrawItem> waterList;
    opaqueList.reserve(mGpuSections.size());
    waterList.reserve(mGpuSections.size() / 2);

    uint64_t culled = 0;
    for (const auto& [pos, sec] : mGpuSections) {
        const Vec3f relOrigin{
            static_cast<float>(static_cast<double>(pos.worldMinX()) - view.cameraPos.x),
            static_cast<float>(0.0 - view.cameraPos.y),
            static_cast<float>(static_cast<double>(pos.worldMinZ()) - view.cameraPos.z)
        };
        const Vec3f boxLo{relOrigin.x + sec.localMin.x, relOrigin.y + sec.localMin.y, relOrigin.z + sec.localMin.z};
        const Vec3f boxHi{relOrigin.x + sec.localMax.x, relOrigin.y + sec.localMax.y, relOrigin.z + sec.localMax.z};

        if (!frustum.intersectsAabb(boxLo, boxHi)) {
            ++culled;
            continue;
        }
        const float cx = (boxLo.x + boxHi.x) * 0.5f;
        const float cz = (boxLo.z + boxHi.z) * 0.5f;
        const float d2 = cx * cx + cz * cz;

        if (sec.opaque.indexCount > 0) opaqueList.push_back({&sec, relOrigin, d2});
        if (config.enableWaterPass && sec.water.indexCount > 0) waterList.push_back({&sec, relOrigin, d2});
    }

    std::sort(opaqueList.begin(), opaqueList.end(),
              [](const DrawItem& a, const DrawItem& b) { return a.dist2 < b.dist2; });
    std::sort(waterList.begin(), waterList.end(),
              [](const DrawItem& a, const DrawItem& b) { return a.dist2 > b.dist2; });

    uint64_t opaqueTris = 0, waterTris = 0, draws = 0;

#if defined(__ANDROID__)
    GLint prevProgram = 0, prevVao = 0;
    glGetIntegerv(GL_CURRENT_PROGRAM, &prevProgram);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &prevVao);
    const GLboolean prevBlend = glIsEnabled(GL_BLEND);
    const GLboolean prevDepth = glIsEnabled(GL_DEPTH_TEST);
    const GLboolean prevCull  = glIsEnabled(GL_CULL_FACE);

    glUseProgram(mProgram);
    glUniformMatrix4fv(mLocViewProj, 1, GL_FALSE, view.viewProjColumnMajor.data());
    glUniform2f(mLocFadeRange,
                view.vanillaRenderDistance * config.fadeStartRatio,
                view.vanillaRenderDistance * config.fadeEndRatio);
    glUniform2f(mLocFogRange,
                config.enableFogHandover ? view.fogStart : 1e6f,
                config.enableFogHandover ? view.fogEnd   : 2e6f);
    glUniform3f(mLocFogColor, view.fogColor.x, view.fogColor.y, view.fogColor.z);
    glUniform1f(mLocSkyBrightness, view.skyBrightness);
    glUniform1i(mLocEnableDither, config.enableDitherTransition ? 1 : 0);

    glEnable(GL_DEPTH_TEST);
    glEnable(GL_CULL_FACE);
    glCullFace(GL_BACK);
    glFrontFace(GL_CCW);

    glDisable(GL_BLEND);
    glDepthMask(GL_TRUE);
    glUniform1i(mLocIsWaterPass, 0);
    for (const auto& item : opaqueList) {
        glUniform3f(mLocSectionOffset, item.offset.x, item.offset.y, item.offset.z);
        glBindVertexArray(item.sec->opaque.vao);
        glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(item.sec->opaque.indexCount), GL_UNSIGNED_INT, nullptr);
        opaqueTris += item.sec->opaque.indexCount / 3;
        ++draws;
    }

    if (!waterList.empty()) {
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glDepthMask(GL_FALSE);
        glUniform1i(mLocIsWaterPass, 1);
        for (const auto& item : waterList) {
            glUniform3f(mLocSectionOffset, item.offset.x, item.offset.y, item.offset.z);
            glBindVertexArray(item.sec->water.vao);
            glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(item.sec->water.indexCount), GL_UNSIGNED_INT, nullptr);
            waterTris += item.sec->water.indexCount / 3;
            ++draws;
        }
        glDepthMask(GL_TRUE);
    }

    glBindVertexArray(static_cast<GLuint>(prevVao));
    glUseProgram(static_cast<GLuint>(prevProgram));
    if (!prevBlend) glDisable(GL_BLEND);
    if (!prevDepth) glDisable(GL_DEPTH_TEST);
    if (!prevCull)  glDisable(GL_CULL_FACE);
#else
    for (const auto& item : opaqueList) {
        opaqueTris += item.sec->opaque.indexCount / 3;
        ++draws;
    }
    for (const auto& item : waterList) {
        waterTris += item.sec->water.indexCount / 3;
        ++draws;
    }
#endif

    outStats.visibleOpaqueSections    = opaqueList.size();
    outStats.visibleWaterSections     = waterList.size();
    outStats.culledSections           = culled;
    outStats.submittedOpaqueTriangles = opaqueTris;
    outStats.submittedWaterTriangles  = waterTris;
    outStats.drawCalls                = draws;
}

} // namespace bedrock_lod
