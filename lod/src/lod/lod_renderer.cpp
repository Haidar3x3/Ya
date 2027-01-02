#include "bedrock_lod/lod_renderer.hpp"
#include "bedrock_lod/view_cull.hpp"
#include <limits>
#include "bedrock_lod/platform_android.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <unordered_set>
#include <vector>

#if defined(__ANDROID__)
#include <GLES3/gl3.h>
#endif

namespace bedrock_lod {
namespace {

constexpr int    kPrimitiveQuadList = 1; // Verified mce::PrimitiveMode::QuadList in RenderDragon
constexpr size_t kMaxQuadsPerBatch  = 2048; // 8,192 verts per flush (well under signed 16-bit index limit)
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
    float waterLevelInset,
    int worldMinX,
    int worldMinZ)
{
    auto texNoise = [](int wx, int wy, int wz) noexcept -> float {
        uint32_t h = (static_cast<uint32_t>(wx) * 374761393u)
                   ^ (static_cast<uint32_t>(wy) * 2246822519u)
                   ^ (static_cast<uint32_t>(wz) * 668265263u);
        h = (h ^ (h >> 13)) * 1274126177u;
        h ^= (h >> 16);
        return (static_cast<float>(h & 0xFFu) / 255.0f) * 2.0f - 1.0f;
    };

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
            else if (faceDir >= 6) shade = 1.00f;  // plants and petals
            else                   shade = 0.64f;

            const float skyL   = static_cast<float>((v0.light >> 4) & 0x0Fu) / 15.0f;
            const float blockL = static_cast<float>(v0.light & 0x0Fu) / 15.0f;
            const float level  = std::max(skyL * skyBrightness, blockL);
            const float lightCurve = 0.24f + 0.76f * std::pow(0.82f, 15.0f * (1.0f - level));
            auto corner = [](uint8_t ao) { return 0.45f + 0.55f * (static_cast<float>(ao) / 255.0f); };
            // Slightly dim skirts so any edge overlap recedes cleanly behind primary terrain.
            const float skirtDim = isSkirt ? 0.94f : 1.0f;
            const float mul = shade * lightCurve * skirtDim;

            TessQuad q;
            auto at = [](const PackedLodVertex& v) {
                return Vec3f{static_cast<float>(v.x) - ((v.half & 1) ? 0.5f : 0.0f),
                             static_cast<float>(v.y) - ((v.half & 2) ? 0.5f : 0.0f),
                             static_cast<float>(v.z) - ((v.half & 4) ? 0.5f : 0.0f)};
            };
            q.pos[0] = at(v0);
            q.pos[1] = at(v1);
            q.pos[2] = at(v2);
            q.pos[3] = at(v3);
            q.feature = (v0.flagsAndNormal & kVertFeatureBit) != 0;
            if (faceDir == 7) for (auto& p : q.pos) p.y += 0.03f;  // just above the ground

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
            q.mul = mul;
            q.albedo[0] = v0.r / 255.0f, q.albedo[1] = v0.g / 255.0f, q.albedo[2] = v0.b / 255.0f;
            q.top[0] = v0.topR / 255.0f, q.top[1] = v0.topG / 255.0f, q.top[2] = v0.topB / 255.0f;
            q.corner = {corner(v0.ao), corner(v1.ao), corner(v2.ao), corner(v3.ao)};
            q.look = static_cast<BlockLook>(v0.look);
            if (v0.half & kHalfOverlayBit) {  // petals or litter painted on this top
                q.overlay = static_cast<uint16_t>(v0.topR | (v0.topG << 8));
                for (int c = 0; c < 3; ++c) q.top[c] = q.albedo[c];
            }
            // RenderDragon SelectionBoxMaterial (0x1090) is opaque; keep alpha 1.0f.
            q.a = 1.0f;
            {
                const int wxKey = static_cast<int>(std::floor(worldMinX + q.center.x));
                const int wyKey = static_cast<int>(std::floor(q.center.y));
                const int wzKey = static_cast<int>(std::floor(worldMinZ + q.center.z));
                const float fine  = texNoise(wxKey >> 1, wyKey, wzKey >> 1);
                const float patch = texNoise(wxKey >> 3, wyKey >> 2, wzKey >> 3);
                const float amp = isWater ? 0.022f : ((faceDir == 1) ? 0.036f : 0.032f);
                q.texMul = std::clamp(1.0f + fine * amp + patch * 0.014f, 0.94f, 1.035f);
            }
            q.flags = v0.flagsAndNormal;
            q.faceDir = faceDir;
            q.isWater = isWater;
            quads.push_back(q);
        }
        // Pre-sort once at upload time: skirts before vertical walls, vertical walls before tops.
        // Eliminates the expensive per-frame 48k-quad std::sort on the render thread.
        std::stable_sort(quads.begin(), quads.end(), [](const TessQuad& a, const TessQuad& b) noexcept {
            const int pa = ((a.flags & kVertSkirtBit) != 0) ? 0 : (a.faceDir != 1 ? 1 : 2);
            const int pb = ((b.flags & kVertSkirtBit) != 0) ? 0 : (b.faceDir != 1 ? 1 : 2);
            return pa < pb;
        });
    }
    return quads;
}

float LodRenderer::computeFogFactor(float dist, float fogStart, float fogEnd) noexcept {
    if (fogEnd <= fogStart) return 0.0f;
    const float t = std::clamp((dist - fogStart) / (fogEnd - fogStart), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

namespace {
inline int32_t floorDiv2Coord(int32_t v) noexcept {
    return (v >= 0) ? (v / 2) : ((v - 1) / 2);
}
} // namespace

bool LodRenderer::isAreaCoveredByFiner(const SectionPos& area) const noexcept {
    if (area.level == LodLevel::Lod0) {
        return mGpuSections.find(area) != mGpuSections.end();
    }
    const auto childLvl = static_cast<LodLevel>(static_cast<int>(area.level) - 1);
    const int32_t cx = area.x * 2;
    const int32_t cz = area.z * 2;
    for (int ox = 0; ox < 2; ++ox) {
        for (int oz = 0; oz < 2; ++oz) {
            const SectionPos child{childLvl, cx + ox, cz + oz};
            if (mGpuSections.find(child) != mGpuSections.end()) {
                continue;
            }
            if (childLvl == LodLevel::Lod0 || !isAreaCoveredByFiner(child)) {
                return false;
            }
        }
    }
    return true;
}

void LodRenderer::evictOverlappingSections(const SectionPos& pos) {
    const int32_t pMinX = pos.worldMinX();
    const int32_t pMaxX = pMinX + sectionSpanBlocks(pos.level);
    const int32_t pMinZ = pos.worldMinZ();
    const int32_t pMaxZ = pMinZ + sectionSpanBlocks(pos.level);

    // 1. Only evict an overlapping coarser ancestor once ALL 4 of its quadrants are covered
    // by finer uploaded sections (prevents 3 empty holes when 1/4 LOD0 child uploads first).
    SectionPos anc = pos;
    while (static_cast<int>(anc.level) + 1 < kMaxLodLevels) {
        anc = {
            static_cast<LodLevel>(static_cast<int>(anc.level) + 1),
            floorDiv2Coord(anc.x),
            floorDiv2Coord(anc.z)
        };
        auto it = mGpuSections.find(anc);
        if (it != mGpuSections.end() && isAreaCoveredByFiner(anc)) {
            destroyGpuBuffer(it->second.opaque);
            destroyGpuBuffer(it->second.water);
            mGpuSections.erase(it);
        }
    }

    // 2. If inserting a coarser level (LOD1..LOD4), atomically remove all finer descendants
    // now that the parent replacement mesh is ready in mGpuSections.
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

void LodRenderer::keepLodOutOfGameView(LoadedChunkGrid& grid, const Vec3d& camera, float viewBlocks) const {
    constexpr int kR = LoadedChunkGrid::kRadius, kD = LoadedChunkGrid::kDim;
    for (int i = 0; i < kD * kD; ++i) {
        auto& cell = grid.cells[static_cast<size_t>(i)];
        if (!(cell & LoadedChunkGrid::kCellVerified)) continue;
        const int cx = grid.centerChunkX + i / kD - kR, cz = grid.centerChunkZ + i % kD - kR;
        const auto it = mGpuSections.find({LodLevel::Lod0, cx, cz});
        const float ground = it != mGpuSections.end() ? it->second.localMax.y : 80.0f;
        if (!chunkWithinGameView(static_cast<float>(cx * 16 + 8 - camera.x), static_cast<float>(cz * 16 + 8 - camera.z),
                                 static_cast<float>(camera.y) - ground, viewBlocks + 16.0f)) {
            cell = static_cast<uint8_t>(cell & ~LoadedChunkGrid::kCellVerified);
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
        GpuSection& sec = mGpuSections[mesh->pos];
        sec.pos = mesh->pos;
        sec.worldOrigin = {
            static_cast<float>(mesh->pos.worldMinX()),
            0.0f,
            static_cast<float>(mesh->pos.worldMinZ())
        };
        sec.localMin = mesh->localMin;
        sec.localMax = mesh->localMax;
        const int baseWX = mesh->pos.worldMinX();
        const int baseWZ = mesh->pos.worldMinZ();
        sec.opaqueQuads = buildTessQuads(mesh->opaqueVertices, mesh->opaqueIndices, false, 1.0f, skirtInsetBlocks, waterLevelInset, baseWX, baseWZ);
        sec.waterQuads  = buildTessQuads(mesh->waterVertices,  mesh->waterIndices,  true,  1.0f, skirtInsetBlocks, waterLevelInset, baseWX, baseWZ);
        sec.ground.clear();
        if (mesh->pos.level == LodLevel::Lod0) {
            sec.ground.assign(256, std::numeric_limits<int16_t>::max());
            for (const auto& q : sec.opaqueQuads) {
                if (q.faceDir != 1 || q.feature) continue;
                const auto y = static_cast<int16_t>(std::floor(q.pos[0].y));
                for (int x = std::max(0, static_cast<int>(q.minX)); x < std::min(16, static_cast<int>(q.maxX + 0.5f)); ++x)
                    for (int z = std::max(0, static_cast<int>(q.minZ)); z < std::min(16, static_cast<int>(q.maxZ + 0.5f)); ++z)
                        sec.ground[static_cast<size_t>(x * 16 + z)] = std::min(sec.ground[static_cast<size_t>(x * 16 + z)], y);
            }
        }
        evictOverlappingSections(mesh->pos);
        mSectionsDirty = true;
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
        GpuSection& sec = mGpuSections[mesh->pos];
        sec.pos = mesh->pos;
        sec.worldOrigin = {
            static_cast<float>(mesh->pos.worldMinX()),
            0.0f,
            static_cast<float>(mesh->pos.worldMinZ())
        };
        sec.localMin = mesh->localMin;
        sec.localMax = mesh->localMax;
        const int baseWX = mesh->pos.worldMinX();
        const int baseWZ = mesh->pos.worldMinZ();
        sec.opaqueQuads = buildTessQuads(mesh->opaqueVertices, mesh->opaqueIndices, false, 1.0f, skirtInsetBlocks, waterLevelInset, baseWX, baseWZ);
        sec.waterQuads  = buildTessQuads(mesh->waterVertices,  mesh->waterIndices,  true,  1.0f, skirtInsetBlocks, waterLevelInset, baseWX, baseWZ);
        if (mInitialized) {
            uploadBufferPair(sec.opaque, mesh->opaqueVertices, mesh->opaqueIndices);
            uploadBufferPair(sec.water,  mesh->waterVertices,  mesh->waterIndices);
        }
        evictOverlappingSections(mesh->pos);
        mSectionsDirty = true;
    }
    return count;
}

void LodRenderer::removeSection(const SectionPos& pos) {
    auto it = mGpuSections.find(pos);
    if (it != mGpuSections.end()) {
        destroyGpuBuffer(it->second.opaque);
        destroyGpuBuffer(it->second.water);
        mGpuSections.erase(it);
        mSectionsDirty = true;
    }
}

void LodRenderer::pruneFarSections(const Vec3d& cameraPos, float maxRadiusBlocks) {
    if (maxRadiusBlocks <= 0.0f) return;
    const double maxR = static_cast<double>(maxRadiusBlocks);
    for (auto it = mGpuSections.begin(); it != mGpuSections.end(); ) {
        const SectionPos& sp = it->first;
        const double span = static_cast<double>(sectionSpanBlocks(sp.level));
        const double minX = static_cast<double>(sp.worldMinX());
        const double minZ = static_cast<double>(sp.worldMinZ());
        const double cx = std::clamp(cameraPos.x, minX, minX + span);
        const double cz = std::clamp(cameraPos.z, minZ, minZ + span);
        const double dx = cx - cameraPos.x;
        const double dz = cz - cameraPos.z;
        if (dx * dx + dz * dz > maxR * maxR) {
            destroyGpuBuffer(it->second.opaque);
            destroyGpuBuffer(it->second.water);
            it = mGpuSections.erase(it);
            mSectionsDirty = true;
        } else {
            ++it;
        }
    }
}

void LodRenderer::clearSections() {
    for (auto& [pos, sec] : mGpuSections) {
        destroyGpuBuffer(sec.opaque);
        destroyGpuBuffer(sec.water);
    }
    mGpuSections.clear();
    mPartialAncestors.clear();
    mSectionsDirty = false;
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

    // Rebuild partial ancestor set only when sections change (instead of every frame).
    if (mSectionsDirty) {
        mPartialAncestors.clear();
        for (const auto& [pos, sec] : mGpuSections) {
            (void)sec;
            SectionPos anc = pos;
            while (static_cast<int>(anc.level) + 1 < kMaxLodLevels) {
                anc = {
                    static_cast<LodLevel>(static_cast<int>(anc.level) + 1),
                    floorDiv2Coord(anc.x),
                    floorDiv2Coord(anc.z)
                };
                if (mGpuSections.find(anc) != mGpuSections.end()) {
                    mPartialAncestors.insert(anc);
                }
            }
        }
        mSectionsDirty = false;
    }

    auto& opaqueSections = mOpaqueSections;
    auto& waterSections  = mWaterSections;
    opaqueSections.clear();
    waterSections.clear();

    const bool hasVerifiedGrid = (loadedGrid && loadedGrid->valid);
    const bool hasRawGrid      = (loadedGrid && loadedGrid->hasRaw);
    const bool useGrid         = hasVerifiedGrid;
    const bool hasAnyMask      = hasVerifiedGrid;
    const bool fillBlank       = config.fillBlankLoadedChunks;
    const float nearClip  = (!fillBlank && !hasAnyMask)
        ? std::max(48.0f, view.vanillaRenderDistance * config.fadeStartRatio)
        : std::max(0.0f, view.vanillaRenderDistance * config.fadeStartRatio);
    const float nearClip2 = nearClip * nearClip;
    const float farClip   = static_cast<float>(config.lodRenderDistanceBlocks) + 64.0f;
    const float farClip2  = farClip * farClip;
    const float fogStart  = config.enableFogHandover ? view.fogStart : 1e6f;
    const float fogEnd    = config.enableFogHandover ? view.fogEnd   : 2e6f;
    const float fogStart2 = (fogStart < 1e5f) ? (fogStart * fogStart) : 1e12f;

    uint64_t culled = 0;

    for (const auto& [pos, sec] : mGpuSections) {
        // Verified-solid real chunks MUST always hide LOD0, even when fillBlankLoadedChunks=true.
        // Only raw/unverified (blank or still-settling) chunks may draw a depth-biased LOD0 overlay.
        bool isVerifiedLoaded = false;
        if (pos.level == LodLevel::Lod0) {
            if (useGrid) isVerifiedLoaded = loadedGrid->contains(pos.x, pos.z);
            else if (isChunkLoaded) isVerifiedLoaded = isChunkLoaded(pos.x, pos.z);
            if (isVerifiedLoaded) {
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

        if (view.hasCameraForward && sectionBehindCamera(cx, cz, span, view.cameraForward.x, view.cameraForward.z,
                                                         view.cameraPitchDeg, view.tanHalfFovX)) {
            ++culled;
            continue;
        }

        if (!fillBlank && !hasAnyMask && dist + halfDiag < nearClip) {
            ++culled;
            continue;
        }

        // Coarse LOD1..LOD4 sections must ALWAYS mask out verified-solid vanilla chunks so large coarse
        // cells never overlap near vanilla terrain, even when fillBlankLoadedChunks is toggled on.
        const bool allowBlankOverlayForSec = fillBlank && (pos.level == LodLevel::Lod0);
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
            if (allowBlankOverlayForSec) {
                isLoadedOverlay = hasRawGrid && loadedGrid->isRawLoaded(pos.x, pos.z);
            } else {
                needsMask = overlapsLoaded;
            }
        } else if (hasRawGrid && allowBlankOverlayForSec) {
            isLoadedOverlay = loadedGrid->isRawLoaded(pos.x, pos.z);
        } else if (isChunkLoaded) {
            const bool nearVanilla = (dist - halfDiag <= view.vanillaRenderDistance + 64.0f);
            if (allowBlankOverlayForSec) {
                isLoadedOverlay = nearVanilla;
            } else {
                needsMask = nearVanilla;
            }
        } else if (allowBlankOverlayForSec && !hasVerifiedGrid && !hasRawGrid) {
            isLoadedOverlay = (dist - halfDiag <= view.vanillaRenderDistance + 64.0f);
        }

        // Cave/house interior safety: skip drawing an unverified surface cap overhead when camera is below terrain surface.
        if (fillBlank && isLoadedOverlay && dist <= 20.0f &&
            view.cameraPos.y < static_cast<double>(sec.localMax.y) - 2.5) {
            ++culled;
            continue;
        }

        const bool needsFinerMask = (pos.level != LodLevel::Lod0) &&
                                    (mPartialAncestors.find(pos) != mPartialAncestors.end());

        if (!sec.opaqueQuads.empty()) {
            opaqueSections.push_back({&sec, relOrigin, dist, needsMask, needsFinerMask, isLoadedOverlay});
        }
        if (config.enableWaterPass && !sec.waterQuads.empty()) {
            waterSections.push_back({&sec, relOrigin, dist, needsMask, needsFinerMask, isLoadedOverlay});
        }
    }

    // Collect closest visible sections first so any per-frame quad cap preserves foreground detail cleanly.
    std::sort(opaqueSections.begin(), opaqueSections.end(),
              [](const DrawSection& a, const DrawSection& b) { return a.dist < b.dist; });
    std::sort(waterSections.begin(), waterSections.end(),
              [](const DrawSection& a, const DrawSection& b) { return a.dist < b.dist; });

    const size_t totalBudget = static_cast<size_t>(std::clamp(config.maxQuadsPerFrame, 2000, 80000));
    const size_t waterCap    = config.enableWaterPass
        ? std::min(totalBudget / 2, std::max<size_t>(400u, (totalBudget * 12) / 100))
        : 0u;

    auto isChunkCoveredByFiner = [&](int cx, int cz, LodLevel maxParentLvl) noexcept -> bool {
        int32_t sx = cx;
        int32_t sz = cz;
        const int maxLvl = static_cast<int>(maxParentLvl);
        for (int lvl = 0; lvl < maxLvl; ++lvl) {
            if (mGpuSections.find({static_cast<LodLevel>(lvl), sx, sz}) != mGpuSections.end()) {
                return true;
            }
            sx = floorDiv2Coord(sx);
            sz = floorDiv2Coord(sz);
        }
        return false;
    };

    auto collectPassQuads = [&](const std::vector<DrawSection>& sections,
                                size_t quadBudget,
                                std::vector<QuadDrawItem>& outQueue,
                                std::vector<SectionSlice>& outSlices,
                                bool clearOutput,
                                size_t* outFirstUnconsumedIdx = nullptr) {
        if (clearOutput) {
            outQueue.clear();
            outSlices.clear();
        }
        const bool isWater = (&outQueue == &mWaterDrawQueue);
        std::array<uint8_t, 256> excludedMask{};
        size_t secIdx = 0;
        for (; secIdx < sections.size(); ++secIdx) {
            if (outQueue.size() >= quadBudget) break;
            const auto& ds = sections[secIdx];
            const size_t sliceStart = outQueue.size();
            const auto& quads = isWater ? ds.sec->waterQuads : ds.sec->opaqueQuads;
            const int baseWX = ds.sec->pos.worldMinX();
            const int baseWZ = ds.sec->pos.worldMinZ();
            const int baseCX = baseWX >> 4;
            const int baseCZ = baseWZ >> 4;
            const int spanChunks = std::clamp(sectionSpanBlocks(ds.sec->pos.level) >> 4, 1, 16);
            const bool checkAnyMask = ds.needsChunkMask || ds.needsFinerMask;

            if (checkAnyMask) {
                for (int oz = 0; oz < spanChunks; ++oz) {
                    const int cz = baseCZ + oz;
                    for (int ox = 0; ox < spanChunks; ++ox) {
                        const int cx = baseCX + ox;
                        uint8_t ex = 0;
                        if (ds.needsChunkMask) {
                            if (useGrid) {
                                if (loadedGrid->contains(cx, cz)) ex = 1;
                            } else if (isChunkLoaded && isChunkLoaded(cx, cz)) {
                                ex = 1;
                            }
                        }
                        if (!ex && ds.needsFinerMask && isChunkCoveredByFiner(cx, cz, ds.sec->pos.level)) {
                            ex = 1;
                        }
                        excludedMask[static_cast<size_t>(oz * spanChunks + ox)] = ex;
                    }
                }
            }

            auto isSubChunkExcluded = [&](int cx, int cz) noexcept -> bool {
                const int ox = cx - baseCX;
                const int oz = cz - baseCZ;
                if (ox < 0 || ox >= spanChunks || oz < 0 || oz >= spanChunks) return false;
                return excludedMask[static_cast<size_t>(oz * spanChunks + ox)] != 0;
            };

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

                if (checkAnyMask) {
                    // Bias vertical wall lookup slightly inward opposite the face normal so walls sitting on
                    // exact chunk boundaries (x=16 / z=16) map to their owning chunk rather than the neighbor.
                    float refMinX = q.minX, refMaxX = q.maxX;
                    float refMinZ = q.minZ, refMaxZ = q.maxZ;
                    if (q.faceDir == 2) {
                        refMinX = std::min(q.minX + 0.05f, q.center.x);
                        refMaxX = std::max(q.maxX - 0.05f, q.center.x);
                        refMinZ = q.minZ + 0.05f;
                        refMaxZ = refMinZ;
                    } else if (q.faceDir == 3) {
                        refMinX = std::min(q.minX + 0.05f, q.center.x);
                        refMaxX = std::max(q.maxX - 0.05f, q.center.x);
                        refMaxZ = q.maxZ - 0.05f;
                        refMinZ = refMaxZ;
                    } else if (q.faceDir == 4) {
                        refMinX = q.minX + 0.05f;
                        refMaxX = refMinX;
                        refMinZ = std::min(q.minZ + 0.05f, q.center.z);
                        refMaxZ = std::max(q.maxZ - 0.05f, q.center.z);
                    } else if (q.faceDir == 5) {
                        refMaxX = q.maxX - 0.05f;
                        refMinX = refMaxX;
                        refMinZ = std::min(q.minZ + 0.05f, q.center.z);
                        refMaxZ = std::max(q.maxZ - 0.05f, q.center.z);
                    } else {
                        refMinX = std::min(q.minX + 0.05f, q.center.x);
                        refMaxX = std::max(q.maxX - 0.05f, q.center.x);
                        refMinZ = std::min(q.minZ + 0.05f, q.center.z);
                        refMaxZ = std::max(q.maxZ - 0.05f, q.center.z);
                    }

                    const int qMinCX = static_cast<int>(std::floor(static_cast<double>(baseWX) + static_cast<double>(refMinX))) >> 4;
                    const int qMaxCX = static_cast<int>(std::floor(static_cast<double>(baseWX) + static_cast<double>(refMaxX))) >> 4;
                    const int qMinCZ = static_cast<int>(std::floor(static_cast<double>(baseWZ) + static_cast<double>(refMinZ))) >> 4;
                    const int qMaxCZ = static_cast<int>(std::floor(static_cast<double>(baseWZ) + static_cast<double>(refMaxZ))) >> 4;
                    const bool multiChunk = (qMinCX != qMaxCX) || (qMinCZ != qMaxCZ);

                    bool anyExcluded = false;
                    for (int cx = qMinCX; cx <= qMaxCX && !anyExcluded; ++cx) {
                        for (int cz = qMinCZ; cz <= qMaxCZ; ++cz) {
                            if (isSubChunkExcluded(cx, cz)) {
                                anyExcluded = true;
                                break;
                            }
                        }
                    }

                    if (anyExcluded) {
                        // Exact chunk-boundary clipping for BOTH multi-chunk top quads AND greedy
                        // cliff/skirt walls so uncovered sub-chunks keep their cliffs intact.
                        if (q.faceDir == 1 && multiChunk) {
                            for (int cx = qMinCX; cx <= qMaxCX && outQueue.size() < quadBudget; ++cx) {
                                for (int cz = qMinCZ; cz <= qMaxCZ && outQueue.size() < quadBudget; ++cz) {
                                    if (isSubChunkExcluded(cx, cz)) continue;
                                    const float subMinX = std::max(q.minX, static_cast<float>(cx * 16 - baseWX));
                                    const float subMaxX = std::min(q.maxX, static_cast<float>((cx + 1) * 16 - baseWX));
                                    const float subMinZ = std::max(q.minZ, static_cast<float>(cz * 16 - baseWZ));
                                    const float subMaxZ = std::min(q.maxZ, static_cast<float>((cz + 1) * 16 - baseWZ));
                                    if (subMaxX <= subMinX + 0.05f || subMaxZ <= subMinZ + 0.05f) continue;
                                    const float scx = ds.relOrigin.x + (subMinX + subMaxX) * 0.5f;
                                    const float scz = ds.relOrigin.z + (subMinZ + subMaxZ) * 0.5f;
                                    const float sHoriz2 = scx * scx + scz * scz;
                                    const float sDist = (sHoriz2 > fogStart2) ? std::sqrt(sHoriz2) : 0.0f;
                                    outQueue.push_back({ds.sec, &q, ds.relOrigin, sHoriz2 + qcy * qcy, sDist,
                                                        true, false, subMinX, subMaxX, subMinZ, subMaxZ});
                                }
                            }
                        } else if ((q.faceDir == 2 || q.faceDir == 3) && (qMinCX != qMaxCX)) {
                            const int cz = qMinCZ;
                            for (int cx = qMinCX; cx <= qMaxCX && outQueue.size() < quadBudget; ++cx) {
                                if (isSubChunkExcluded(cx, cz)) continue;
                                const float subMinX = std::max(q.minX, static_cast<float>(cx * 16 - baseWX));
                                const float subMaxX = std::min(q.maxX, static_cast<float>((cx + 1) * 16 - baseWX));
                                if (subMaxX <= subMinX + 0.05f) continue;
                                const float scx = ds.relOrigin.x + (subMinX + subMaxX) * 0.5f;
                                const float scz = ds.relOrigin.z + q.center.z;
                                const float sHoriz2 = scx * scx + scz * scz;
                                const float sDist = (sHoriz2 > fogStart2) ? std::sqrt(sHoriz2) : 0.0f;
                                outQueue.push_back({ds.sec, &q, ds.relOrigin, sHoriz2 + qcy * qcy, sDist,
                                                    true, false, subMinX, subMaxX, q.minZ, q.maxZ});
                            }
                        } else if ((q.faceDir == 4 || q.faceDir == 5) && (qMinCZ != qMaxCZ)) {
                            const int cx = qMinCX;
                            for (int cz = qMinCZ; cz <= qMaxCZ && outQueue.size() < quadBudget; ++cz) {
                                if (isSubChunkExcluded(cx, cz)) continue;
                                const float subMinZ = std::max(q.minZ, static_cast<float>(cz * 16 - baseWZ));
                                const float subMaxZ = std::min(q.maxZ, static_cast<float>((cz + 1) * 16 - baseWZ));
                                if (subMaxZ <= subMinZ + 0.05f) continue;
                                const float scx = ds.relOrigin.x + q.center.x;
                                const float scz = ds.relOrigin.z + (subMinZ + subMaxZ) * 0.5f;
                                const float sHoriz2 = scx * scx + scz * scz;
                                const float sDist = (sHoriz2 > fogStart2) ? std::sqrt(sHoriz2) : 0.0f;
                                outQueue.push_back({ds.sec, &q, ds.relOrigin, sHoriz2 + qcy * qcy, sDist,
                                                    true, false, q.minX, q.maxX, subMinZ, subMaxZ});
                            }
                        }
                        continue;
                    }
                } else if (!fillBlank && !hasAnyMask && horiz2 < nearClip2) {
                    continue;
                }

                const float dist3Sq = horiz2 + qcy * qcy;
                const float qDist = (horiz2 > fogStart2) ? std::sqrt(horiz2) : 0.0f;
                outQueue.push_back({ds.sec, &q, ds.relOrigin, dist3Sq, qDist, false, ds.isLoadedOverlay});
                if (outQueue.size() >= quadBudget) break;
            }
            if (outQueue.size() > sliceStart) {
                outSlices.push_back({ds.dist, sliceStart, outQueue.size()});
            }
        }
        if (outFirstUnconsumedIdx) {
            *outFirstUnconsumedIdx = secIdx;
        }
        // Sort only the surviving section slices strictly back-to-front (farthest first):
        // ~100-200 slices instead of 24k-48k individual quads every frame!
        std::sort(outSlices.begin(), outSlices.end(),
                  [](const SectionSlice& a, const SectionSlice& b) { return a.dist > b.dist; });
    };

    // 1. Collect water pass first (capped at 12%, min 400) so ALL unused water quads
    //    are reclaimed back into land instead of letting flat ocean hog the horizon budget.
    if (config.enableWaterPass && !waterSections.empty()) {
        collectPassQuads(waterSections, waterCap, mWaterDrawQueue, mWaterSlices, true);
    } else {
        mWaterDrawQueue.clear();
        mWaterSlices.clear();
    }

    const size_t opaqueBudget = (totalBudget > mWaterDrawQueue.size())
        ? (totalBudget - mWaterDrawQueue.size())
        : 0u;

    // 2. Collect opaque land strictly nearest-first so distant LOD2..LOD4 can NEVER form a
    //    floating disconnected ring while intermediate LOD1 chunks are starved out.
    mOpaqueDrawQueue.clear();
    mOpaqueSlices.clear();
    if (opaqueBudget > 0 && !opaqueSections.empty()) {
        size_t consumed = 0;
        collectPassQuads(opaqueSections, opaqueBudget, mOpaqueDrawQueue, mOpaqueSlices, false, &consumed);
        // Out of quads: land stops here, so water has to stop here too.
        if (mOpaqueDrawQueue.size() >= opaqueBudget && consumed > 0) {
            const float reach = opaqueSections[consumed - 1].dist;
            std::erase_if(mWaterSlices, [reach](const SectionSlice& slice) { return slice.dist > reach; });
            outStats.quadLimitHit = true;
        }
    }
    // Slices are sorted farthest first.
    outStats.landReachBlocks  = mOpaqueSlices.empty() ? 0.0f : mOpaqueSlices.front().dist;
    outStats.waterReachBlocks = mWaterSlices.empty() ? 0.0f : mWaterSlices.front().dist;

    if (mOpaqueDrawQueue.empty() && mWaterDrawQueue.empty()) {
        outStats.visibleOpaqueSections = opaqueSections.size();
        outStats.visibleWaterSections  = waterSections.size();
        outStats.culledSections        = culled;
        return;
    }

    ScopedShaderColor shaderColor(screenContext);
    if (!shaderColor) return;

    uint64_t opaqueTris = 0;
    uint64_t waterTris  = 0;
    uint64_t draws      = 0;

    auto emitQueue = [&](const std::vector<QuadDrawItem>& queue,
                         const std::vector<SectionSlice>& slices,
                         bool isWater) {
        if (queue.empty() || slices.empty()) return;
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
        const size_t passQuadBudget = queue.size();
        size_t emittedPassQuads = 0;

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
            if (fogT > 0.0f) {
                const float invF = 1.0f - fogT;
                outR = rr * invF + view.fogColor.x * fogT;
                outG = gg * invF + view.fogColor.y * fogT;
                outB = bb * invF + view.fogColor.z * fogT;
            } else {
                outR = rr;
                outG = gg;
                outB = bb;
            }
        };

        for (const auto& slice : slices) {
            if (emittedPassQuads >= passQuadBudget) break;
            // Hoist distance-scaled depth bias per section slice (saves 24k clamp/math calls/frame).
            const float sliceBaseYBias = computeDepthBiasY(config.lodDepthBias, 0.0f, isWater, config.waterLevelInset);
            const float overlayYBias   = sliceBaseYBias - (isWater ? 0.0f : 0.55f);

            for (size_t qi = slice.start; qi < slice.end; ++qi) {
                if (emittedPassQuads >= passQuadBudget) break;
                const auto& item = queue[qi];
                const TessQuad& q = *item.quad;
                if (q.faceDir >= 6 && fns.quadInfo == nullptr) continue;  // see-through needs textures
                // Fast-skip fog math for ~80% of quads strictly inside fogStart (item.dist == 0).
                const float fogT = (item.dist > 0.0f)
                    ? std::clamp(computeFogFactor(item.dist, fogStart, fogEnd), 0.0f, 1.0f)
                    : 0.0f;
                const float ca = 1.0f;
                const float yBias = item.isLoadedOverlay ? overlayYBias : sliceBaseYBias;
                const float hx = item.relOrigin.x + q.center.x;
                const float hz = item.relOrigin.z + q.center.z;
                // A hair of overlap so sky cannot sparkle between merged quads.
                const float grow = std::clamp(0.002f + std::sqrt(hx * hx + hz * hz) * 0.00002f, 0.002f, 0.012f);
                auto push = [grow](float v, float mid) {
                    return v > mid + 0.001f ? v + grow : (v < mid - 0.001f ? v - grow : v);
                };
                const float midY = (q.pos[0].y + q.pos[2].y) * 0.5f;
                float midX = q.center.x, midZ = q.center.z;
                if (item.hasOverrideBounds && q.faceDir == 1) {
                    midX = (item.ovMinX + item.ovMaxX) * 0.5f;
                    midZ = (item.ovMinZ + item.ovMaxZ) * 0.5f;
                }
                auto emitVert = [&](float lx, float ly, float lz) {
                    fns.vertex(tessellator,
                               (item.relOrigin.x + push(lx, midX)) * kLodDepthPush,
                               (item.relOrigin.y + push(ly, midY) + yBias) * kLodDepthPush,
                               (item.relOrigin.z + push(lz, midZ)) * kLodDepthPush);
                };

                const float topLy = q.pos[0].y;
                const float brightness = static_cast<float>(config.lodBrightnessPercent) / 100.0f;
                const float texMul = (doMicroTex ? q.texMul : 1.0f) * brightness;

                float cr = 0.0f, cg = 0.0f, cb = 0.0f;
                applyVibranceAndFog(q.r, q.g, q.b, fogT, texMul, cr, cg, cb);

                ensureOpen();
                const bool textured = fns.quadInfo != nullptr;
                auto sendLook = [&](int face, float topY, float height, float dim = 1.0f) {
                    const QuadLook look{{q.albedo[0], q.albedo[1], q.albedo[2]},
                                        {q.top[0], q.top[1], q.top[2]},
                                        q.mul * skyScale * brightness * dim,
                                        {view.fogColor.x, view.fogColor.y, view.fogColor.z},
                                        fogT,
                                        (item.relOrigin.y + topY + yBias) * kLodDepthPush,
                                        height,
                                        blockStepForLevel(item.sec->pos.level),
                                        face,
                                        static_cast<int>(q.look), static_cast<int>(q.overlay)};
                    fns.quadInfo(tessellator, look);
                };
                if (textured) {
                    sendLook(static_cast<int>(q.faceDir), std::max(q.pos[0].y, q.pos[1].y),
                             std::fabs(q.pos[0].y - q.pos[1].y));
                }
                // Soft shadow goes on per vertex; the colour stays set until it changes.
                auto shadeCorner = [&](int k) {
                    const float s = q.corner[static_cast<size_t>(k)];
                    if (k > 0 && s == q.corner[static_cast<size_t>(k - 1)]) return;
                    if (textured) fns.color(tessellator, s, s, s, ca);
                    else fns.color(tessellator, cr * s, cg * s, cb * s, ca);
                };
            if (item.hasOverrideBounds) {
                if (q.faceDir == 1) {
                    shadeCorner(0); emitVert(item.ovMinX, topLy, item.ovMinZ);
                    shadeCorner(1); emitVert(item.ovMinX, topLy, item.ovMaxZ);
                    shadeCorner(2); emitVert(item.ovMaxX, topLy, item.ovMaxZ);
                    shadeCorner(3); emitVert(item.ovMaxX, topLy, item.ovMinZ);
                } else {
                    for (int k = 0; k < 4; ++k) {
                        const float lx = std::clamp(q.pos[k].x, item.ovMinX, item.ovMaxX);
                        const float lz = std::clamp(q.pos[k].z, item.ovMinZ, item.ovMaxZ);
                        shadeCorner(k); emitVert(lx, q.pos[k].y, lz);
                    }
                }
            } else {
                for (int k = 0; k < 4; ++k) {
                    shadeCorner(k); emitVert(q.pos[k].x, q.pos[k].y, q.pos[k].z);
                }
            }

            ++batchQuads;
            ++emittedPassQuads;
            if (isWater) waterTris += 2;
            else         opaqueTris += 2;

            if (batchQuads >= kMaxQuadsPerBatch) {
                flushBatch();
            }

            // Stitch to real terrain: wherever a LOD top ends against a chunk the game is drawing,
            // hang a short wall from that edge so a height mismatch cannot show the void.
            if (!isWater && useGrid && q.faceDir == 1 && !q.feature) {
                const int bx = item.sec->pos.worldMinX();
                const int bz = item.sec->pos.worldMinZ();
                const float x0 = item.hasOverrideBounds ? item.ovMinX : q.minX;
                const float x1 = item.hasOverrideBounds ? item.ovMaxX : q.maxX;
                const float z0 = item.hasOverrideBounds ? item.ovMinZ : q.minZ;
                const float z1 = item.hasOverrideBounds ? item.ovMaxZ : q.maxZ;
                auto wall = [&](float ax, float az, float cx2, float cz2, float high, float low) {
                    ensureOpen();
                    if (textured) {
                        sendLook(2, high, high - low, 0.8f);
                        fns.color(tessellator, 1.0f, 1.0f, 1.0f, ca);
                    } else {
                        fns.color(tessellator, cr * 0.8f, cg * 0.8f, cb * 0.8f, ca);
                    }
                    // Both windings, so it is visible whichever way the material culls.
                    emitVert(ax, high, az);   emitVert(ax, low, az);
                    emitVert(cx2, low, cz2);  emitVert(cx2, high, cz2);
                    emitVert(cx2, high, cz2); emitVert(cx2, low, cz2);
                    emitVert(ax, low, az);    emitVert(ax, high, az);
                    batchQuads += 2;
                    opaqueTris += 4;
                    if (batchQuads + 2 >= kMaxQuadsPerBatch) flushBatch();
                };
                // The wall spans both heights: down to lower real ground, up to higher real ground.
                auto stitch = [&](bool alongZ, float fixed, float a, float b, int wx, int wz) {
                    float high = topLy, low = topLy - 4.0f;
                    const auto it = mGpuSections.find({LodLevel::Lod0, wx >> 4, wz >> 4});
                    bool known = false;
                    if (it != mGpuSections.end() && !it->second.ground.empty()) {
                        for (int k = 0; k < static_cast<int>(b - a); ++k) {
                            const int lx = (alongZ ? wx : wx + k) & 15, lz = (alongZ ? wz + k : wz) & 15;
                            const int16_t y = it->second.ground[static_cast<size_t>(lx * 16 + lz)];
                            if (y == std::numeric_limits<int16_t>::max()) continue;
                            known = true;
                            high = std::max(high, std::min(static_cast<float>(y), topLy + 48.0f));
                            low = std::min(low, std::max(static_cast<float>(y) - 2.0f, topLy - 48.0f));
                        }
                    }
                    if (!known) low = topLy - 12.0f;
                    if (alongZ) wall(fixed, a, fixed, b, high, low);
                    else        wall(a, fixed, b, fixed, high, low);
                };
                // Walk an edge in chunk-sized pieces; 'fixed' is the edge, 'out' the block beyond it.
                auto edge = [&](bool alongZ, float fixed, float out, float from, float to) {
                    if (std::fabs(fixed / 16.0f - std::round(fixed / 16.0f)) > 0.01f) return;
                    for (float a = from; a < to - 0.05f;) {
                        const float b = std::min(to, (std::floor(a / 16.0f) + 1.0f) * 16.0f);
                        const int wx = (alongZ ? bx + static_cast<int>(std::floor(fixed + out)) : bx + static_cast<int>(std::floor(a + 0.1f)));
                        const int wz = (alongZ ? bz + static_cast<int>(std::floor(a + 0.1f)) : bz + static_cast<int>(std::floor(fixed + out)));
                        if (loadedGrid->contains(wx >> 4, wz >> 4)) stitch(alongZ, fixed, a, b, wx, wz);
                        a = b;
                    }
                };
                edge(true,  x0, -0.5f, z0, z1);
                edge(true,  x1,  0.5f, z0, z1);
                edge(false, z0, -0.5f, x0, x1);
                edge(false, z1,  0.5f, x0, x1);
            }
            }
        }
        flushBatch();
    };

    emitQueue(mOpaqueDrawQueue, mOpaqueSlices, false);
    if (!mWaterDrawQueue.empty()) {
        emitQueue(mWaterDrawQueue, mWaterSlices, true);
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
