#include "bedrock_lod/textured_draw.hpp"

#if defined(__ANDROID__)

#include "bedrock_lod/tex_layers.hpp"

#include <array>
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <future>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace bedrock_lod::textured {
namespace {

// ------------------------------------------------------------ the game's imported functions

struct Lib {
    uintptr_t base{0};
    const ElfW(Dyn)* dyn{nullptr};
};

Lib findGame() {
    Lib lib;
    dl_iterate_phdr(
        [](dl_phdr_info* info, size_t, void* data) {
            const std::string_view path = info->dlpi_name ? info->dlpi_name : "";
            if (path.find("libminecraftpe.so") == std::string_view::npos) return 0;
            auto& out = *static_cast<Lib*>(data);
            out.base = info->dlpi_addr;
            for (int i = 0; i < info->dlpi_phnum; ++i) {
                if (info->dlpi_phdr[i].p_type == PT_DYNAMIC)
                    out.dyn = reinterpret_cast<const ElfW(Dyn)*>(info->dlpi_addr + info->dlpi_phdr[i].p_vaddr);
            }
            return 1;
        },
        &lib);
    return lib;
}

void** findImport(const Lib& lib, std::string_view symbol) {
    if (!lib.dyn) return nullptr;
    const ElfW(Sym)* symbols = nullptr;
    const char* strings = nullptr;
    const ElfW(Rela) *plt = nullptr, *rela = nullptr;
    size_t pltSize = 0, relaSize = 0;
    const auto address = [&](ElfW(Addr) v) { return v < lib.base ? lib.base + v : static_cast<uintptr_t>(v); };
    for (const ElfW(Dyn)* d = lib.dyn; d->d_tag != DT_NULL; ++d) {
        switch (d->d_tag) {
            case DT_SYMTAB: symbols = reinterpret_cast<const ElfW(Sym)*>(address(d->d_un.d_ptr)); break;
            case DT_STRTAB: strings = reinterpret_cast<const char*>(address(d->d_un.d_ptr)); break;
            case DT_JMPREL: plt = reinterpret_cast<const ElfW(Rela)*>(address(d->d_un.d_ptr)); break;
            case DT_PLTRELSZ: pltSize = d->d_un.d_val; break;
            case DT_RELA: rela = reinterpret_cast<const ElfW(Rela)*>(address(d->d_un.d_ptr)); break;
            case DT_RELASZ: relaSize = d->d_un.d_val; break;
            default: break;
        }
    }
    if (!symbols || !strings) return nullptr;
    for (const auto& [table, bytes] : {std::pair{plt, pltSize}, std::pair{rela, relaSize}}) {
        for (size_t i = 0; table && i < bytes / sizeof(ElfW(Rela)); ++i) {
            const auto index = ELF64_R_SYM(table[i].r_info);
            if (index && symbol == strings + symbols[index].st_name)
                return reinterpret_cast<void**>(lib.base + table[i].r_offset);
        }
    }
    return nullptr;
}

bool writePointer(void** at, void* value) {
    const auto page = static_cast<uintptr_t>(sysconf(_SC_PAGESIZE));
    const uintptr_t begin = reinterpret_cast<uintptr_t>(at) & ~(page - 1);
    if (mprotect(reinterpret_cast<void*>(begin), page, PROT_READ | PROT_WRITE) != 0) return false;
    __atomic_store_n(at, value, __ATOMIC_RELEASE);
    return true;
}

// ------------------------------------------------------------ shared between the two threads

struct Vertex {
    float x, y, z;
    uint8_t albedo[4];  // block colour, alpha = fog amount
    uint8_t top[4];     // block top colour, alpha = light / 1.25
    uint8_t look, face, steep, alpha;
    float depth;        // blocks below the quad's top edge
    uint8_t shade[4];   // soft corner shadow in r
    uint16_t layers[2]; // table blocks: top and side texture layer
};

std::mutex gMutex;
std::vector<Vertex> gBuilding;   // world thread only
std::vector<Vertex> gPublished;  // guarded by gMutex
double gCam[3]{};                // camera of gPublished, guarded
double gBuildCam[3]{};
float gFog[3]{};  // guarded
float gBuildFog[3]{};
uint64_t gGeneration{0};  // guarded
std::atomic<bool> gPlaced{false};
std::chrono::steady_clock::time_point gPublishedAt{};  // guarded
std::vector<uint8_t> gLayers;    // guarded; uploaded by the draw thread
bool gLayersDirty{false};
std::string gLogText;            // guarded
std::atomic<uint64_t> gFrame{0};
std::atomic<uint64_t> gTerrainSeenAt{0};
std::atomic<bool> gBroken{false};
std::atomic<bool> gOn{false};
std::atomic<uint32_t> gCalls[4];
std::atomic<uint32_t> gPrograms3d{0}, gTerrainPrograms{0};

void addLog(const std::string& line) {
    std::lock_guard<std::mutex> lock(gMutex);
    gLogText += (gLogText.empty() ? "" : "\n") + line;
}

// ------------------------------------------------------------ collecting quads

uint8_t toByte(float v) { return static_cast<uint8_t>(v <= 0 ? 0 : v >= 1 ? 255 : v * 255.0f + 0.5f); }

Vertex gQuad{};  // world thread: the current quad's shared values
float gTopY{0.0f};

void capBegin(void*, void*, int, int, int) {}
void capFlush(void*, void*, void*, char*) {}
void capColor(void*, float r, float, float, float a) {
    gQuad.shade[0] = toByte(r);
    gQuad.alpha = toByte(a);
}
constexpr int kTableLook = 15;
int gMaxLayers = 65535;  // lowered at upload if the GPU holds fewer layers

void capVertex(void*, float x, float y, float z) {
    if (gBuilding.size() >= 400000) return;
    Vertex v = gQuad;
    v.x = x, v.y = y, v.z = z;
    v.depth = (gTopY - y) / 1.004f;  // 1.004 = kLodDepthPush
    gBuilding.push_back(v);
}
void capInfo(void*, const QuadLook& q) {
    for (int i = 0; i < 3; ++i) {
        gQuad.albedo[i] = toByte(q.albedo[i]);
        gQuad.top[i] = toByte(q.top[i]);
        gBuildFog[i] = q.fog[i];
    }
    gQuad.albedo[3] = toByte(q.fogT);
    gQuad.top[3] = toByte(q.light / 1.25f);
    gQuad.layers[0] = gQuad.layers[1] = 0;
    if (q.look >= kTypedLook + tex::kLayers) {
        const auto t = tex::tableLayers(static_cast<uint16_t>(q.look - kTypedLook));
        gQuad.look = kTableLook;
        gQuad.layers[0] = t.top < gMaxLayers ? t.top : 0;
        gQuad.layers[1] = t.side < gMaxLayers ? t.side : 0;
    } else {
        gQuad.look = static_cast<uint8_t>(q.look);
    }
    gQuad.face = static_cast<uint8_t>(q.face);
    if (q.face == 1) {  // tops never use the side layer, so it carries the overlay
        const int over = q.overlay ? tex::tableLayers(static_cast<uint16_t>(q.overlay)).top : 0;
        gQuad.layers[1] = static_cast<uint16_t>(over < gMaxLayers ? over : 0);
    }
    // Taller than one step down per step along: a real cliff, so rock shows below the top blocks.
    gQuad.steep = q.height > static_cast<float>(q.step) * 1.5f + 1.0f ? 1 : 0;
    gTopY = q.topY;
}

// ------------------------------------------------------------ drawing

struct Terrain {
    bool is{false};
    bool instanced{false};
    GLint view{-1}, proj{-1}, viewProj{-1}, model{-1};
};
std::unordered_map<GLuint, Terrain> gPrograms;  // draw thread only

const Terrain& study(GLuint id) {
    auto it = gPrograms.find(id);
    if (it != gPrograms.end()) return it->second;
    Terrain t;
    GLint count = 0;
    glGetProgramiv(id, GL_ACTIVE_UNIFORMS, &count);
    std::unordered_map<std::string, bool> names;
    for (GLint i = 0; i < count; ++i) {
        char text[128]{};
        GLsizei length = 0;
        GLint size = 0;
        GLenum type = 0;
        glGetActiveUniform(id, static_cast<GLuint>(i), sizeof text - 1, &length, &size, &type, text);
        std::string name = text;
        if (const size_t cut = name.find('['); cut != std::string::npos) name.resize(cut);
        names[name] = true;
    }
    const auto has = [&](const char* n) { return names.count(n) != 0; };
    const auto where = [&](const char* n) { return has(n) ? glGetUniformLocation(id, n) : -1; };
    t.view = where("u_view"), t.proj = where("u_proj"), t.viewProj = where("u_viewProj"), t.model = where("u_model");
    // The game's chunk material in Simple / Fancy (not Vibrant Visuals, which writes several targets).
    t.instanced = glGetAttribLocation(id, "i_data1") >= 0;
    t.is = (t.model >= 0 || t.instanced) && has("s_MatTexture") && !has("Bones") &&
           !has("MatColor") && !has("CurrentColor") && !has("TileLightColor") && !has("TileLightIntensity") &&
           !has("UVAnimation") && !has("BlockLightColor") &&
           (has("RenderChunkFogAlpha") || has("s_LightMapTexture") || has("s_SeasonsTexture") || has("ViewPositionAndTime")) &&
           glGetFragDataLocation(id, "bgfx_FragData2") < 0;
    if (has("s_MatTexture")) ++gPrograms3d;
    if (t.is) ++gTerrainPrograms;
    return gPrograms.emplace(id, t).first->second;
}

// Looks (BlockLook): 0 plain, 1 grass, 2 snowy grass, 3 sand, 4 snow, 5 stone, 6 dirt, 7 leaves,
// 8 water, 16+n texture layer n. Layers as in tex_layers.hpp.
constexpr const char* kVertexShader = R"(#version 300 es
layout(location = 0) in highp vec3 aPos;
layout(location = 1) in lowp vec4 aAlbedo;
layout(location = 2) in lowp vec4 aTop;
layout(location = 3) in mediump vec4 aInfo;
layout(location = 4) in highp float aDepth;
layout(location = 5) in lowp vec4 aShade;
layout(location = 6) in mediump vec2 aLayers;
flat out ivec2 vLayers;
uniform highp vec2 uBase;  // build camera, modulo the fade map's width
out highp vec3 vFade;      // world x, z for the fade map, and distance from the camera
uniform highp mat4 uViewProj;
uniform highp vec3 uShift;
uniform highp vec3 uOrigin;
out lowp vec3 vAlbedo;
out lowp vec3 vTop;
out mediump vec3 vLight;  // light, fog, alpha
out highp vec2 vUv;
out highp float vDepth;
flat out ivec3 vInfo;
void main() {
    highp vec3 p = aPos - uShift;
    highp vec3 w = aPos / 1.004 + uOrigin;  // 1.004 = kLodDepthPush
    int face = int(aInfo.y + 0.5);
    vUv = (face <= 1 || face == 7) ? w.xz : vec2((face <= 3 || face == 6) ? w.x : w.z, aDepth);
    vLayers = ivec2(aLayers + 0.5);
    // Walls on a chunk edge belong to the chunk behind their face.
    highp vec2 inward = face == 2 ? vec2(0.0, 0.05) : face == 3 ? vec2(0.0, -0.05)
                      : face == 4 ? vec2(0.05, 0.0) : face == 5 ? vec2(-0.05, 0.0) : vec2(0.0);
    vFade = vec3(aPos.xz / 1.004 + uBase + inward, length(aPos.xz));
    vDepth = aDepth;
    vAlbedo = aAlbedo.rgb;
    vTop = aTop.rgb;
    vLight = vec3(aTop.a * 1.25 * aShade.r, aAlbedo.a, aInfo.w / 255.0);
    vInfo = ivec3(int(aInfo.x + 0.5), face, int(aInfo.z + 0.5));
    gl_Position = uViewProj * vec4(p, 1.0);
}
)";
constexpr const char* kFragmentShader = R"(#version 300 es
precision highp float;
uniform mediump sampler2DArray uTex;
uniform vec3 uFog;
uniform float uGrassAvg;
uniform float uLeafAvg;
in lowp vec3 vAlbedo;
in lowp vec3 vTop;
in mediump vec3 vLight;
in highp vec2 vUv;
in highp float vDepth;
flat in ivec3 vInfo;
flat in ivec2 vLayers;
uniform mediump sampler2D uFade;
in highp vec3 vFade;
out vec4 oColour;
void main() {
    // Dissolve in a 4x4 dither. Far chunks are left alone: the map wraps every 64.
    if (vFade.z < 470.0) {
        float opacity = texelFetch(uFade, ivec2(floor(vFade.xy / 16.0)) & 63, 0).r;
        if (opacity < 0.999) {
            ivec2 p = ivec2(gl_FragCoord.xy) & 3;
            int x = p.x ^ p.y;
            int rank = ((x & 1) << 3) | ((p.y & 1) << 2) | (x & 2) | ((p.y & 2) >> 1);
            if (opacity <= (float(rank) + 0.5) / 16.0) discard;
        }
    }
    int look = vInfo.x, face = vInfo.y;
    bool steep = vInfo.z == 1;
    bool side = face >= 2 && face < 6;
    float below = vDepth - 0.001;
    int layer = 0;  // flat colour
    vec3 tint = vAlbedo;
    if (look == 1 || look == 2) {
        vec3 grass = side ? vTop : vAlbedo;
        if (face == 0) layer = 3;
        else if (!side) { layer = look == 1 ? 1 : 6; tint = grass / uGrassAvg; }
        else if (below < 1.0) { layer = look == 1 ? 2 : 7; tint = grass / uGrassAvg; }
        else layer = (steep && below >= 4.0) ? 4 : 3;
    } else if (look == 15) {
        layer = side ? vLayers.y : vLayers.x;
        if (face >= 6) {  // see-through plants and petals, full resolution
            if (layer == 0) discard;  // no texture on this GPU: better nothing than a solid square
            vec4 d = textureLod(uTex, vec3(vUv, float(layer)), 0.0);
            if (d.a < 0.1) discard;
            vec3 c = d.a > 0.75 ? d.rgb * vAlbedo / uGrassAvg : d.rgb;
            oColour = vec4(mix(c * vLight.x, uFog, vLight.y), vLight.z);
            return;
        }
    } else if (look == 3) layer = (side && steep && below >= 4.0) ? 4 : 5;
    else if (look == 4) layer = (side && steep && below >= 3.0) ? 4 : 6;
    else if (look == 5) layer = 4;
    else if (look == 6) layer = 3;
    else if (look == 7) { layer = 8; tint = vAlbedo / uLeafAvg; }
    else if (look >= 16) {
        layer = look - 16;
        bool cliff = side && steep && below >= 4.0;
        if (layer >= kFirstGround && layer <= kLastGround) { if (cliff) layer = 4; }
        else if (layer == kPodzol || layer == kMycelium) {
            if (face == 1) layer = 3;
            else if (side) layer = cliff ? 4 : (below < 1.0 ? layer + 1 : 3);
        } else if ((layer == kSandstone || layer == kRedSandstone) && side) layer += 1;
        if (layer == 8 || layer >= kFirstLeaves && layer <= kLastLeaves) tint = vAlbedo / uLeafAvg;
    }
    vec4 t = texture(uTex, vec3(vUv, float(layer)));
    bool tinted = layer == 0 || t.a > (look == 15 ? 0.75 : 0.5);  // alpha marks grey texels
    vec3 colour = tinted ? t.rgb * tint : t.rgb;
    if (face == 1 && vLayers.y != 0) {  // petals, leaf litter, wildflowers
        vec4 o = textureLod(uTex, vec3(vUv, float(vLayers.y)), 0.0);
        if (o.a > 0.1) colour = o.rgb;
    }
    colour = mix(colour * vLight.x, uFog, vLight.y);
    oColour = vec4(colour, vLight.z);
}
)";

GLuint gProg = 0, gVao = 0, gVbo = 0, gIbo = 0, gTex = 0;
GLint gUViewProj = -1, gUShift = -1, gUOrigin = -1, gUFog = -1, gUGrass = -1, gULeaf = -1;
GLint gUBase = -1, gUFade = -1;
GLuint gFadeTex = 0;
std::array<uint8_t, 64 * 64> gFade = [] { std::array<uint8_t, 64 * 64> a{}; a.fill(255); return a; }();  // guarded by gMutex
float gGrassAvg = 0.576f, gLeafAvg = 0.55f;
size_t gIndexed = 0;

GLuint compile(GLenum kind, const char* source) {
    const GLuint s = glCreateShader(kind);
    glShaderSource(s, 1, &source, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char text[512]{};
        glGetShaderInfoLog(s, sizeof text - 1, nullptr, text);
        addLog(std::string("[tex] shader failed: ") + text);
    }
    return s;
}

bool makeObjects() {
    if (gProg) return true;
    // The layer numbers the shader needs, from the enum so they cannot drift apart.
    std::string fragment = kFragmentShader;
    std::string defines;
    for (const auto& [name, value] : {std::pair{"kFirstGround", tex::CoarseDirt}, std::pair{"kLastGround", tex::RedSand},
                                      std::pair{"kPodzol", tex::PodzolTop}, std::pair{"kMycelium", tex::MyceliumTop},
                                      std::pair{"kSandstone", tex::SandstoneTop},
                                      std::pair{"kRedSandstone", tex::RedSandstoneTop},
                                      std::pair{"kFirstLeaves", tex::LeavesSpruce},
                                      std::pair{"kLastLeaves", tex::LeavesPaleOak}}) {
        defines += std::string("#define ") + name + " " + std::to_string(static_cast<int>(value)) + "\n";
    }
    fragment.insert(fragment.find('\n') + 1, defines);
    const GLuint v = compile(GL_VERTEX_SHADER, kVertexShader), f = compile(GL_FRAGMENT_SHADER, fragment.c_str());
    const GLuint p = glCreateProgram();
    glAttachShader(p, v);
    glAttachShader(p, f);
    glLinkProgram(p);
    glDeleteShader(v);
    glDeleteShader(f);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) return false;
    gProg = p;
    gUViewProj = glGetUniformLocation(p, "uViewProj");
    gUShift = glGetUniformLocation(p, "uShift");
    gUOrigin = glGetUniformLocation(p, "uOrigin");
    gUFog = glGetUniformLocation(p, "uFog");
    gUGrass = glGetUniformLocation(p, "uGrassAvg");
    gULeaf = glGetUniformLocation(p, "uLeafAvg");
    gUBase = glGetUniformLocation(p, "uBase");
    gUFade = glGetUniformLocation(p, "uFade");
    glGenTextures(1, &gFadeTex);
    glGenVertexArrays(1, &gVao);
    glGenBuffers(1, &gVbo);
    glGenBuffers(1, &gIbo);
    glGenTextures(1, &gTex);
    return true;
}

// column-major 4x4
void multiply(const float* a, const float* b, float* out) {
    for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 4; ++r)
            out[c * 4 + r] = a[r] * b[c * 4] + a[4 + r] * b[c * 4 + 1] + a[8 + r] * b[c * 4 + 2] + a[12 + r] * b[c * 4 + 3];
}

/// Called right after a terrain draw of the game, with its state still set.
void drawLod(GLuint gameProgram, const Terrain& t) {
    GLboolean mask[4]{};
    glGetBooleanv(GL_COLOR_WRITEMASK, mask);
    if (!mask[0] && !mask[1] && !mask[2]) return;

    float joined[16];
    if (t.view >= 0 && t.proj >= 0) {
        float view[16], proj[16];
        glGetUniformfv(gameProgram, t.view, view);
        glGetUniformfv(gameProgram, t.proj, proj);
        if (std::fabs(proj[11]) < 0.5f) return;  // not the player's perspective camera
        multiply(proj, view, joined);
    } else if (t.viewProj >= 0) {
        glGetUniformfv(gameProgram, t.viewProj, joined);
        if (std::fabs(joined[3]) + std::fabs(joined[7]) + std::fabs(joined[11]) < 0.5f) return;
    } else {
        return;
    }
    float model[16]{};
    const bool placed = t.model >= 0 && !t.instanced;
    if (placed) glGetUniformfv(gameProgram, t.model, model);
    gTerrainSeenAt.store(gFrame.load());

    static std::vector<Vertex> mine;
    static uint64_t mineGeneration = 0;
    bool fresh = false;
    std::vector<uint8_t> layers;
    double cam[3];
    float fog[3];
    std::array<uint8_t, 64 * 64> fade;
    {
        std::lock_guard<std::mutex> lock(gMutex);
        // Nothing new for a while means the LOD is switched off or in another dimension.
        if (std::chrono::steady_clock::now() - gPublishedAt >= std::chrono::milliseconds(500)) {
            mine.clear();
            mineGeneration = 0;
        } else if (mineGeneration != gGeneration) {
            mine = gPublished;
            mineGeneration = gGeneration;
            fresh = true;
        }
        std::memcpy(cam, gCam, sizeof cam);
        std::memcpy(fog, gFog, sizeof fog);
        fade = gFade;
        if (gLayersDirty) {
            layers = gLayers;
            gLayersDirty = false;
        }
    }

    // Chunk sections stand on multiples of 16, which shows where exactly this frame's camera is.
    float shift[3]{0, 0, 0};
    float off[3];
    bool good = placed;
    for (int i = 0; i < 3; ++i) {
        const double at = model[12 + i] + cam[i];
        off[i] = static_cast<float>(std::round(at / 16.0) * 16.0 - at);
        good = good && std::fabs(off[i]) < 6.0f;
    }
    if (good) std::memcpy(shift, off, sizeof shift);
    gPlaced = good;

    GLint program = 0, vao = 0, buffer = 0, unit = 0, texture = 0, sampler = 0, unpack = 0, align = 4, rowLen = 0;
    glGetIntegerv(GL_CURRENT_PROGRAM, &program);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &buffer);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &unit);
    glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &unpack);
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &align);
    glGetIntegerv(GL_UNPACK_ROW_LENGTH, &rowLen);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D_ARRAY, &texture);
    glGetIntegerv(GL_SAMPLER_BINDING, &sampler);
    const GLboolean cull = glIsEnabled(GL_CULL_FACE), blend = glIsEnabled(GL_BLEND);
    GLint blendSrc = 0, blendDst = 0, blendSrcA = 0, blendDstA = 0;
    glGetIntegerv(GL_BLEND_SRC_RGB, &blendSrc);
    glGetIntegerv(GL_BLEND_DST_RGB, &blendDst);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &blendSrcA);
    glGetIntegerv(GL_BLEND_DST_ALPHA, &blendDstA);

    if (makeObjects()) {
        if (!layers.empty()) {
            gGrassAvg = tex::tintedAverage(layers, tex::GrassTop);
            gLeafAvg = tex::tintedAverage(layers, tex::Leaves);
            glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
            glBindTexture(GL_TEXTURE_2D_ARRAY, gTex);
            GLint limit = 256;
            glGetIntegerv(GL_MAX_ARRAY_TEXTURE_LAYERS, &limit);
            gMaxLayers = std::min<int>(limit, tex::layerCount());
            addLog("[tex] uploading " + std::to_string(gMaxLayers) + " of " + std::to_string(tex::layerCount()) +
                   " texture layers (GPU limit " + std::to_string(limit) + ")");
            glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA8, tex::kSize, tex::kSize, gMaxLayers, 0, GL_RGBA,
                         GL_UNSIGNED_BYTE, layers.data());
            glGenerateMipmap(GL_TEXTURE_2D_ARRAY);
            glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_LINEAR);
            glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_REPEAT);
            glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_REPEAT);
        }
        const size_t quads = mine.size() / 4;
        if (quads > 0) {
            glUseProgram(gProg);
            glBindVertexArray(gVao);
            glBindBuffer(GL_ARRAY_BUFFER, gVbo);
            if (fresh) {
                glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(mine.size() * sizeof(Vertex)), mine.data(), GL_DYNAMIC_DRAW);
            }
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, gIbo);
            if (quads > gIndexed) {
                std::vector<uint32_t> idx;
                idx.reserve(quads * 6);
                for (uint32_t q = 0; q < quads; ++q)
                    for (uint32_t k : {0u, 1u, 2u, 0u, 2u, 3u}) idx.push_back(q * 4 + k);
                glBufferData(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLsizeiptr>(idx.size() * 4), idx.data(), GL_STATIC_DRAW);
                gIndexed = quads;
            }
            auto attribute = [](GLuint at, GLint n, GLenum type, GLboolean normalise, size_t offset) {
                glEnableVertexAttribArray(at);
                glVertexAttribPointer(at, n, type, normalise, sizeof(Vertex), reinterpret_cast<void*>(offset));
            };
            attribute(0, 3, GL_FLOAT, GL_FALSE, offsetof(Vertex, x));
            attribute(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, offsetof(Vertex, albedo));
            attribute(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, offsetof(Vertex, top));
            attribute(3, 4, GL_UNSIGNED_BYTE, GL_FALSE, offsetof(Vertex, look));
            attribute(4, 1, GL_FLOAT, GL_FALSE, offsetof(Vertex, depth));
            attribute(5, 4, GL_UNSIGNED_BYTE, GL_TRUE, offsetof(Vertex, shade));
            attribute(6, 2, GL_UNSIGNED_SHORT, GL_FALSE, offsetof(Vertex, layers));
            glUniform3f(gUFog, fog[0], fog[1], fog[2]);
            glUniform1f(gUGrass, gGrassAvg);
            glUniform1f(gULeaf, gLeafAvg);
            glBindTexture(GL_TEXTURE_2D_ARRAY, gTex);
            glBindSampler(0, 0);
            // The fade map sits on unit 1; whatever the game had there is put back.
            glActiveTexture(GL_TEXTURE1);
            GLint fadeBound = 0, fadeSampler = 0;
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &fadeBound);
            glGetIntegerv(GL_SAMPLER_BINDING, &fadeSampler);
            glBindSampler(1, 0);
            glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
            glBindTexture(GL_TEXTURE_2D, gFadeTex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, 64, 64, 0, GL_RED, GL_UNSIGNED_BYTE, fade.data());
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glUniform1i(gUFade, 1);
            auto base = [](double v) { return static_cast<float>(v - std::floor(v / 1024.0) * 1024.0); };
            glUniform2f(gUBase, base(cam[0]), base(cam[2]));
            glUniformMatrix4fv(gUViewProj, 1, GL_FALSE, joined);
            glUniform3f(gUShift, shift[0], shift[1], shift[2]);
            // Camera position within one block, so textures stay fixed to the world.
            auto wrap = [](double v) { return static_cast<float>(v - std::floor(v / 16.0) * 16.0); };
            glUniform3f(gUOrigin, wrap(cam[0]), wrap(cam[1]), wrap(cam[2]));
            glDisable(GL_CULL_FACE);
            glEnable(GL_BLEND);  // only water has alpha below one
            glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
            // Depth test, depth write and depth direction stay as the game set them for terrain.
            glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(quads * 6), GL_UNSIGNED_INT, nullptr);
            glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(fadeBound));
            glBindSampler(1, static_cast<GLuint>(fadeSampler));
            glActiveTexture(GL_TEXTURE0);
        }
    } else {
        gBroken = true;
    }

    cull ? glEnable(GL_CULL_FACE) : glDisable(GL_CULL_FACE);
    blend ? glEnable(GL_BLEND) : glDisable(GL_BLEND);
    glBlendFuncSeparate(blendSrc, blendDst, blendSrcA, blendDstA);
    glBindVertexArray(static_cast<GLuint>(vao));
    glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(buffer));
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, static_cast<GLuint>(unpack));
    glPixelStorei(GL_UNPACK_ALIGNMENT, align);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, rowLen);
    glBindTexture(GL_TEXTURE_2D_ARRAY, static_cast<GLuint>(texture));
    glBindSampler(0, static_cast<GLuint>(sampler));
    glActiveTexture(static_cast<GLenum>(unit));
    glUseProgram(static_cast<GLuint>(program));
}

// ------------------------------------------------------------ hooks

bool gDrawnThisFrame = false;  // draw thread
std::chrono::steady_clock::time_point gLastDraw{};
bool gHaveSwapHook = false;

using Elements = void (*)(GLenum, GLsizei, GLenum, const void*);
using Arrays = void (*)(GLenum, GLint, GLsizei);
using Swap = EGLBoolean (*)(EGLDisplay, EGLSurface);
Elements oElements{};
Arrays oArrays{};
Swap oSwap{};

void afterDraw() {
    if (!gOn.load(std::memory_order_relaxed) || gBroken.load(std::memory_order_relaxed)) return;
    if (gDrawnThisFrame) {
        if (gHaveSwapHook) return;
        if (std::chrono::steady_clock::now() - gLastDraw < std::chrono::milliseconds(6)) return;
    }
    GLint id = 0;
    glGetIntegerv(GL_CURRENT_PROGRAM, &id);
    if (id <= 0) return;
    const Terrain& t = study(static_cast<GLuint>(id));
    if (!t.is) return;
    const uint64_t before = gTerrainSeenAt.load();
    drawLod(static_cast<GLuint>(id), t);
    if (gTerrainSeenAt.load() != before || before == gFrame.load()) {
        gDrawnThisFrame = true;
        gLastDraw = std::chrono::steady_clock::now();
    }
}

using ElementsN = void (*)(GLenum, GLsizei, GLenum, const void*, GLsizei);
using ArraysN = void (*)(GLenum, GLint, GLsizei, GLsizei);
ElementsN oElementsN{};
ArraysN oArraysN{};

void hElementsN(GLenum mode, GLsizei count, GLenum type, const void* indices, GLsizei n) {
    oElementsN(mode, count, type, indices, n);
    ++gCalls[2];
    if (n > 0) afterDraw();
}
void hArraysN(GLenum mode, GLint first, GLsizei count, GLsizei n) {
    oArraysN(mode, first, count, n);
    ++gCalls[3];
    if (n > 0) afterDraw();
}
void hElements(GLenum mode, GLsizei count, GLenum type, const void* indices) {
    oElements(mode, count, type, indices);
    ++gCalls[0];
    afterDraw();
}
void hArrays(GLenum mode, GLint first, GLsizei count) {
    oArrays(mode, first, count);
    ++gCalls[1];
    afterDraw();
}
EGLBoolean hSwap(EGLDisplay d, EGLSurface s) {
    gDrawnThisFrame = false;
    return oSwap(d, s);
}

bool gHooked = false;

bool hook(const Lib& lib, const char* name, void* mine, void** original) {
    void** at = findImport(lib, name);
    if (!at || !*at) return false;
    if (*at == mine) return true;
    *original = *at;
    return writePointer(at, mine);
}

// The renderer (bgfx) keeps its own pointers for instanced draws. These offsets are for
// Minecraft 1.26.71.1 (from IsoScreenshots); a pointer is only replaced if it really leads
// into the graphics driver.
bool hookPointer(const Lib& lib, uintptr_t offset, void* mine, void** original) {
    bool writable = false;
    struct Ctx { uintptr_t at; bool* ok; } ctx{lib.base + offset, &writable};
    dl_iterate_phdr(
        [](dl_phdr_info* info, size_t, void* data) {
            auto& c = *static_cast<Ctx*>(data);
            for (int i = 0; i < info->dlpi_phnum; ++i) {
                const auto& p = info->dlpi_phdr[i];
                const uintptr_t a = info->dlpi_addr + p.p_vaddr;
                if (p.p_type == PT_LOAD && (p.p_flags & PF_W) && c.at >= a && c.at + 8 <= a + p.p_memsz) *c.ok = true;
            }
            return 0;
        },
        &ctx);
    if (!writable) return false;
    void** at = reinterpret_cast<void**>(lib.base + offset);
    Dl_info info{};
    if (!*at || !dladdr(*at, &info) || !info.dli_fname) return false;
    const std::string_view from = info.dli_fname;
    if (from.find("GLES") == std::string_view::npos && from.find("libEGL") == std::string_view::npos &&
        from.find("/vendor/") == std::string_view::npos) {
        return false;
    }
    if (*at == mine) return true;
    *original = *at;
    return writePointer(at, mine);
}
bool gHookedN[2]{};

std::future<void> gLoad;
std::string gWorld;
std::string gTextureDir;

} // namespace

void setTextureDir(const std::string& dir) { gTextureDir = dir; }

bool setEnabled(bool on) {
    gOn = on;
    if (!on || gHooked) return true;
    // The hooks stay once in place; switched off they only pass calls through.
    const Lib lib = findGame();
    gHaveSwapHook = hook(lib, "eglSwapBuffers", reinterpret_cast<void*>(&hSwap), reinterpret_cast<void**>(&oSwap));
    const bool a = hook(lib, "glDrawElements", reinterpret_cast<void*>(&hElements), reinterpret_cast<void**>(&oElements));
    const bool b = hook(lib, "glDrawArrays", reinterpret_cast<void*>(&hArrays), reinterpret_cast<void**>(&oArrays));
    gHooked = a || b;
    addLog(std::string("[tex] draw hooks: elements=") + (a ? "OK" : "no") + " arrays=" + (b ? "OK" : "no") +
           " swap=" + (gHaveSwapHook ? "OK" : "no"));
    return gHooked;
}

bool beginFrame(const std::string& worldDir, const std::string& packs, double x, double y, double z) {
    if (!gOn.load() || !gHooked || gBroken.load()) return false;
    const uint64_t frame = ++gFrame;
    if ((!gHookedN[0] || !gHookedN[1]) && frame % 60 == 1) {
        const Lib lib = findGame();
        if (!gHookedN[0])
            gHookedN[0] = hookPointer(lib, 0x14415a78, reinterpret_cast<void*>(&hElementsN), reinterpret_cast<void**>(&oElementsN));
        if (!gHookedN[1])
            gHookedN[1] = hookPointer(lib, 0x14415a80, reinterpret_cast<void*>(&hArraysN), reinterpret_cast<void**>(&oArraysN));
    }
    if (frame == 900) {
        addLog("[tex] status: calls elements=" + std::to_string(gCalls[0].load()) + " arrays=" +
               std::to_string(gCalls[1].load()) + " elementsInstanced=" + std::to_string(gCalls[2].load()) +
               " arraysInstanced=" + std::to_string(gCalls[3].load()) + " instancedHooks=" +
               std::to_string(gHookedN[0]) + std::to_string(gHookedN[1]) + " matPrograms=" +
               std::to_string(gPrograms3d.load()) + " terrainPrograms=" + std::to_string(gTerrainPrograms.load()));
    }
    gBuildCam[0] = x, gBuildCam[1] = y, gBuildCam[2] = z;
    const std::string key = worldDir + "|" + packs;
    if (key != gWorld || !gLoad.valid()) {
        const bool busy = gLoad.valid() && gLoad.wait_for(std::chrono::seconds(0)) != std::future_status::ready;
        if (!busy) {  // no world folder on a Realm; the mod's textures still load
            gWorld = key;
            gLoad = std::async(std::launch::async, [worldDir, textureDir = gTextureDir] {
                try {
                    std::string report;
                    auto layers = tex::buildLayers(worldDir, textureDir, report);
                    {
                        std::lock_guard<std::mutex> lock(gMutex);
                        gLayers = std::move(layers);
                        gLayersDirty = true;
                    }
                    addLog("[tex] " + report);
                } catch (...) {
                    addLog("[tex] could not read textures");
                }
            });
        }
    }
    const bool loaded = gLoad.valid() && gLoad.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
    const uint64_t seen = gTerrainSeenAt.load();
    const bool ready = loaded && seen != 0 && frame - seen < 30;
    static bool was = false;
    static uint64_t since = 0;
    if (since == 0) since = frame;
    if (ready != was) {
        was = ready;
        addLog(ready ? "[tex] textured drawing is on" : "[tex] textured drawing paused (game terrain not seen)");
    }
    if (!ready && frame - since == 600) {
        addLog("[tex] no chunk draw recognised yet (Vibrant Visuals is not supported); using plain LOD");
    }
    return ready;
}

const TessellatorFns& captureFns() {
    static const TessellatorFns fns = [] {
        TessellatorFns f;
        f.begin = capBegin;
        f.color = capColor;
        f.vertex = capVertex;
        f.renderMeshImmediately2 = capFlush;
        f.quadInfo = capInfo;
        return f;
    }();
    gBuilding.clear();
    return fns;
}

void setFade(const uint8_t* texels) {
    std::lock_guard<std::mutex> lock(gMutex);
    std::copy(texels, texels + gFade.size(), gFade.begin());
}

void publish() {
    std::lock_guard<std::mutex> lock(gMutex);
    gPublished.swap(gBuilding);
    ++gGeneration;
    std::memcpy(gCam, gBuildCam, sizeof gCam);
    std::memcpy(gFog, gBuildFog, sizeof gFog);
    gPublishedAt = std::chrono::steady_clock::now();
}

void keepAlive() {
    std::lock_guard<std::mutex> lock(gMutex);
    gPublishedAt = std::chrono::steady_clock::now();
}

bool canReuse() { return gPlaced.load(); }

std::string takeLog() {
    std::lock_guard<std::mutex> lock(gMutex);
    std::string out;
    out.swap(gLogText);
    return out;
}

} // namespace bedrock_lod::textured

#endif // __ANDROID__
