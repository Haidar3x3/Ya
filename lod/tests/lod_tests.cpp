#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "bedrock_lod/bedrock_hooks.hpp"
#include "bedrock_lod/chunk_cache.hpp"
#include "bedrock_lod/config.hpp"
#include "bedrock_lod/lod_data.hpp"
#include "bedrock_lod/lod_manager.hpp"
#include "bedrock_lod/lod_renderer.hpp"
#include "bedrock_lod/platform_android.hpp"
#include "bedrock_lod/seed_scanner.hpp"
#include "bedrock_lod/terrain_simplifier.hpp"
#include "bedrock_lod/types.hpp"
#include "bedrock_lod/worldgen_lod.hpp"

using namespace bedrock_lod;

namespace {

int gPassed = 0;
int gFailed = 0;

void check(bool cond, const char* name, const std::string& detail = {}) {
    if (cond) {
        ++gPassed;
        std::cout << "[PASS] " << name;
        if (!detail.empty()) std::cout << " — " << detail;
        std::cout << "\n";
    } else {
        ++gFailed;
        std::cerr << "[FAIL] " << name;
        if (!detail.empty()) std::cerr << " — " << detail;
        std::cerr << "\n";
    }
}

void testVertexAndDataPacking() {
    check(sizeof(PackedLodVertex) == 16, "PackedLodVertex is 16 bytes aligned for ARM64 TBDR",
          "sizeof=" + std::to_string(sizeof(PackedLodVertex)));

    const auto pt = FullDataPoint::make(98, 152, 68, -40, 108, BlockMaterialClass::OpaqueSolid, 7, 15, 3);
    check(pt.r() == 98 && pt.g() == 152 && pt.b() == 68, "FullDataPoint RGB round-trip");
    check(pt.minY() == -40 && pt.height() == 108 && pt.maxY() == 68, "FullDataPoint negative Y & height round-trip");
    check(pt.material() == BlockMaterialClass::OpaqueSolid && pt.isOpaque(), "FullDataPoint material class round-trip");
    check(pt.blockLight() == 7 && pt.skyLight() == 15 && pt.flags() == 3, "FullDataPoint light & flags round-trip");

    const auto water = FullDataPoint::make(42, 98, 178, 52, 10, BlockMaterialClass::Water, 0, 14);
    check(water.isWater() && !water.isOpaque() && water.maxY() == 62, "FullDataPoint water classification");
}

void testGreedyMeshingAndSkirts() {
    // Build a flat grassland 16x16 section (optimal case for greedy meshing).
    LodSectionData flat;
    flat.pos = {LodLevel::Lod0, 0, 0};
    for (int x = 0; x < kSectionCells; ++x) {
        for (int z = 0; z < kSectionCells; ++z) {
            flat.at(x, z).spans.push_back(
                FullDataPoint::make(98, 152, 68, 52, 12, BlockMaterialClass::OpaqueSolid, 0, 15));
        }
    }
    flat.recomputeBounds();

    MeshBuildOptions naiveOpts;
    naiveOpts.enableGreedyMeshing = false;
    naiveOpts.enableSkirts = false;
    const auto naiveMesh = TerrainSimplifier::buildMesh(flat, {&flat, &flat, &flat, &flat}, naiveOpts);

    MeshBuildOptions greedyOpts;
    greedyOpts.enableGreedyMeshing = true;
    greedyOpts.enableSkirts = false;
    const auto greedyMesh = TerrainSimplifier::buildMesh(flat, {&flat, &flat, &flat, &flat}, greedyOpts);

    const double reduction = 100.0 * (1.0 - static_cast<double>(greedyMesh.opaqueTriangleCount()) /
                                            static_cast<double>(naiveMesh.opaqueTriangleCount()));
    check(greedyMesh.opaqueTriangleCount() == 2 && naiveMesh.opaqueTriangleCount() == 512,
          "Greedy meshing collapses flat 16x16 plane (512 -> 2 triangles)",
          "reduction=" + std::to_string(reduction).substr(0, 5) + "%");

    // Verify boundary skirts are generated when neighbors are unloaded.
    MeshBuildOptions skirtOpts;
    skirtOpts.enableGreedyMeshing = true;
    skirtOpts.enableVerticalGreedyMeshing = true;
    skirtOpts.enableSkirts = true;
    const auto skirtMesh = TerrainSimplifier::buildMesh(flat, {}, skirtOpts);
    size_t skirtVerts = 0;
    for (const auto& v : skirtMesh.opaqueVertices) {
        if ((v.flagsAndNormal & kVertSkirtBit) != 0) ++skirtVerts;
    }
    check(skirtVerts == 4 * 4, "1D vertical greedy skirts collapse flat borders cleanly",
          "skirtVerts=" + std::to_string(skirtVerts));

    MeshBuildOptions rawSkirtOpts = skirtOpts;
    rawSkirtOpts.enableVerticalGreedyMeshing = false;
    const auto rawSkirtMesh = TerrainSimplifier::buildMesh(flat, {}, rawSkirtOpts);
    size_t rawSkirtVerts = 0;
    for (const auto& v : rawSkirtMesh.opaqueVertices) {
        if ((v.flagsAndNormal & kVertSkirtBit) != 0) ++rawSkirtVerts;
    }
    check(rawSkirtVerts == 4 * kSectionCells * 4, "Non-greedy perimeter skirts emit per-cell quads on all 4 missing borders",
          "rawSkirtVerts=" + std::to_string(rawSkirtVerts));
}

void testHierarchicalDownsamplingAndWater() {
    // Generate a 16x16 grid of LOD0 sections covering 256x256 blocks.
    auto buildLevelChildren = [](LodLevel lvl, int px, int pz,
                                 const std::vector<LodSectionData>& src) {
        std::array<const LodSectionData*, 4> ch{};
        // Simple index lookup for contiguous grid
        for (int qz = 0; qz < 2; ++qz) {
            for (int qx = 0; qx < 2; ++qx) {
                const int cx = px * 2 + qx;
                const int cz = pz * 2 + qz;
                for (const auto& s : src) {
                    if (s.pos.level == lvl && s.pos.x == cx && s.pos.z == cz) {
                        ch[qz * 2 + qx] = &s;
                        break;
                    }
                }
            }
        }
        return ch;
    };

    std::vector<LodSectionData> l0;
    l0.reserve(256);
    uint64_t l0Tris = 0;
    bool anyWaterInL0 = false;
    MeshBuildOptions opts;
    for (int z = 0; z < 16; ++z) {
        for (int x = 0; x < 16; ++x) {
            auto s = TerrainSimplifier::generateProceduralTestSection({LodLevel::Lod0, x, z}, 2026u);
            if (s.hasWater) anyWaterInL0 = true;
            auto m = TerrainSimplifier::buildMesh(s, {}, opts);
            l0Tris += m.opaqueTriangleCount();
            l0.push_back(std::move(s));
        }
    }

    // Downsample 16x16 L0 -> 8x8 L1 -> 4x4 L2 -> 2x2 L3 -> 1x1 L4 (same 256x256 block world!)
    auto buildNext = [&](const std::vector<LodSectionData>& prev, LodLevel prevLvl, LodLevel nextLvl, int dim) {
        std::vector<LodSectionData> next;
        uint64_t tris = 0;
        uint64_t waterTris = 0;
        for (int z = 0; z < dim; ++z) {
            for (int x = 0; x < dim; ++x) {
                auto ch = buildLevelChildren(prevLvl, x, z, prev);
                auto s = downsampleToParent({nextLvl, x, z}, ch);
                auto m = TerrainSimplifier::buildMesh(s, {}, opts);
                tris += m.opaqueTriangleCount();
                waterTris += m.waterTriangleCount();
                next.push_back(std::move(s));
            }
        }
        return std::tuple{std::move(next), tris, waterTris};
    };

    auto [l1, l1Tris, l1Water] = buildNext(l0, LodLevel::Lod0, LodLevel::Lod1, 8);
    auto [l2, l2Tris, l2Water] = buildNext(l1, LodLevel::Lod1, LodLevel::Lod2, 4);
    auto [l3, l3Tris, l3Water] = buildNext(l2, LodLevel::Lod2, LodLevel::Lod3, 2);
    auto [l4, l4Tris, l4Water] = buildNext(l3, LodLevel::Lod3, LodLevel::Lod4, 1);

    std::cout << "  [BENCH] 256x256 block region opaque triangles by LOD level:\n"
              << "    LOD0 (1x1):   " << l0Tris << " tris (100.0%)\n"
              << "    LOD1 (2x2):   " << l1Tris << " tris (" << std::fixed << std::setprecision(1) << (100.0 * l1Tris / l0Tris) << "%)\n"
              << "    LOD2 (4x4):   " << l2Tris << " tris (" << (100.0 * l2Tris / l0Tris) << "%)\n"
              << "    LOD3 (8x8):   " << l3Tris << " tris (" << (100.0 * l3Tris / l0Tris) << "%)\n"
              << "    LOD4 (16x16): " << l4Tris << " tris (" << (100.0 * l4Tris / l0Tris) << "%)\n"
              << "    Water pass preserved at L4: " << l4Water << " tris\n";

    check(l1Tris < l0Tris && l2Tris < l1Tris && l3Tris < l2Tris && l4Tris < l3Tris,
          "Monotonic triangle reduction across LOD 0 -> LOD 4");
    check(!anyWaterInL0 || (l1Water > 0 && l2Water > 0),
          "Dual-layer water preserved through 2x2 hierarchical downsampling");
}

void testCodecAndLruCache() {
    auto original = TerrainSimplifier::generateProceduralTestSection({LodLevel::Lod1, -3, 7}, 99u);
    original.revision = 42;
    const auto encoded = lod_codec::encodeSection(original);

    LodSectionData decoded;
    const bool ok = lod_codec::decodeSection(encoded.data(), encoded.size(), decoded);
    check(ok && decoded.pos == original.pos && decoded.revision == 42 &&
          decoded.columns[0].topOpaqueY() == original.columns[0].topOpaqueY(),
          "Binary .blod codec round-trip intact",
          "bytes=" + std::to_string(encoded.size()));

    // Flip 1 byte in payload -> checksum must reject corruption.
    auto corrupted = encoded;
    corrupted.back() ^= 0x5Au;
    LodSectionData rejected;
    check(!lod_codec::decodeSection(corrupted.data(), corrupted.size(), rejected),
          "FNV-1a checksum rejects corrupted .blod payload");

    // LRU memory eviction test
    const std::string tmpDir = "/tmp/bedrock_lod_test_cache";
    std::filesystem::remove_all(tmpDir);
    ChunkCache cache(120 * 1024); // Very tight 120 KB cap
    cache.setDiskCacheDir(tmpDir, true);
    for (int i = 0; i < 20; ++i) {
        auto s = std::make_shared<LodSectionData>(
            TerrainSimplifier::generateProceduralTestSection({LodLevel::Lod0, i, 0}, 55u));
        cache.put(s, true);
    }
    check(cache.memoryBytes() <= cache.maxBytes() && cache.evictionCount() > 0,
          "LRU ChunkCache enforces strict memory cap",
          "evictions=" + std::to_string(cache.evictionCount()) + ", mem=" + std::to_string(cache.memoryBytes()) + "B");

    // Evicted section 0 should reload cleanly from disk cache.
    auto reloaded = cache.get({LodLevel::Lod0, 0, 0}, true);
    check(reloaded != nullptr && reloaded->pos.x == 0,
          "Evicted section transparently reloads from .blod disk cache");
    std::filesystem::remove_all(tmpDir);
}

void testFrustumCulling() {
    // Simple identity-like perspective test using a standard column-major projection (looking down -Z).
    const float f = 1.0f / std::tan(60.0f * 3.14159265f / 360.0f);
    const float aspect = 16.0f / 9.0f;
    const float zn = 0.1f, zf = 1000.0f;
    std::array<float, 16> proj = {
        f / aspect, 0, 0, 0,
        0, f, 0, 0,
        0, 0, -(zf + zn) / (zf - zn), -1,
        0, 0, -(2 * zf * zn) / (zf - zn), 0
    };
    const auto fr = Frustum5::fromColumnMajorVP(proj);
    check(fr.valid, "Frustum5 constructed cleanly from column-major VP");
    check(fr.intersectsAabb({-8, 0, -100}, {8, 80, -84}), "Frustum5 accepts box in front of camera");
    check(!fr.intersectsAabb({-8, 0, 50}, {8, 80, 66}), "Frustum5 culls box behind camera");
    check(!fr.intersectsAabb({300, 0, -100}, {316, 80, -84}), "Frustum5 culls box far outside right plane");
}

void testLodManagerAsyncAndHysteresis() {
    LodConfig cfg;
    cfg.workerThreads = 2;
    cfg.lod0MaxDistance = 128;
    cfg.lod1MaxDistance = 224;
    cfg.lod2MaxDistance = 352;
    cfg.lod3MaxDistance = 480;
    cfg.lodRenderDistanceBlocks = 512;
    cfg.transitionHysteresis = 0.12f;
    cfg.dynamicQualityScaling = true;
    cfg.targetFrameMs = 16.6f;
    cfg.enableDiskCache = false;

    LodManager mgr(cfg);
    // Hysteresis prevents flapping right around 128-block ring boundary.
    const auto stayLod0 = mgr.selectLodLevel(136.0, LodLevel::Lod0, true);
    const auto stayLod1 = mgr.selectLodLevel(120.0, LodLevel::Lod1, true);
    check(stayLod0 == LodLevel::Lod0 && stayLod1 == LodLevel::Lod1,
          "Hysteresis band eliminates LOD0/LOD1 ring thrashing");

    mgr.start();
    const double t0 = platform::nowMs();
    mgr.populateProceduralWorld({0.0, 72.0, 0.0}, 160, 777u);
    mgr.update({0.0, 72.0, 0.0}, 64.0f, 16.0f);

    // Wait briefly for background threads to produce meshes.
    size_t drained = 0;
    for (int i = 0; i < 40; ++i) {
        auto batch = mgr.drainCompletedMeshes(64);
        drained += batch.size();
        const auto st = mgr.snapshotStats();
        if (st.pendingJobs == 0 && drained > 0) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    const double elapsedMs = platform::nowMs() - t0;
    const auto stats = mgr.snapshotStats();
    check(drained > 0 && stats.completedMeshes > 0,
          "Background worker pool built terrain meshes without blocking",
          "meshes=" + std::to_string(stats.completedMeshes) + ", avgBuild=" +
          std::to_string(stats.avgMeshBuildMs).substr(0, 5) + "ms, totalWall=" +
          std::to_string(elapsedMs).substr(0, 6) + "ms");

    // Simulate heavy mobile frame times (28ms > 16.6ms) -> qualityScale must reduce.
    const double qBefore = mgr.qualityScale();
    for (int i = 0; i < 5; ++i) mgr.update({0.0, 72.0, 0.0}, 64.0f, 28.0f);
    const double qAfter = mgr.qualityScale();
    check(qAfter < qBefore, "Dynamic quality scaling lowers LOD radius under slow frame budget",
          std::to_string(qBefore).substr(0, 4) + " -> " + std::to_string(qAfter).substr(0, 4));

    // Verify dynamic chunk update does not corrupt existing geometry and increments revision.
    auto updated = std::make_shared<LodSectionData>(
        TerrainSimplifier::generateProceduralTestSection({LodLevel::Lod0, 0, 0}, 888u));
    mgr.submitSourceSection(updated);
    const auto updatedStored = mgr.cache().get({LodLevel::Lod0, 0, 0}, false);
    check(updatedStored && updatedStored->revision >= 2,
          "Live chunk update increments revision and schedules safe rebuild",
          "revision=" + std::to_string(updatedStored ? updatedStored->revision : 0));

    // Verify LodRenderer cull accounting headless.
    LodRenderer renderer;
    renderer.init();
    auto testMesh = std::make_shared<LodSectionMesh>(
        TerrainSimplifier::buildMesh(*updatedStored, {}, {}));
    std::vector<std::shared_ptr<LodSectionMesh>> uploadVec = {testMesh};
    renderer.uploadPending(uploadVec, 4);
    check(renderer.uploadedSectionCount() == 1, "LodRenderer tracks uploaded GPU section state");

    RenderViewParams rv;
    rv.valid = true;
    rv.cameraPos = {0, 80, 120};
    const float f = 1.0f / std::tan(60.0f * 3.14159265f / 360.0f);
    rv.viewProjColumnMajor = {
        f / (16.0f / 9.0f), 0, 0, 0,
        0, f, 0, 0,
        0, 0, -1.0002f, -1,
        0, 0, -0.2f, 0
    };
    RuntimeStats rs;
    renderer.render(rv, cfg, rs);
    check(rs.visibleOpaqueSections == 1 && rs.drawCalls >= 1,
          "LodRenderer frustum-passes visible section and records draw calls",
          "opaqueTris=" + std::to_string(rs.submittedOpaqueTriangles) + ", draws=" + std::to_string(rs.drawCalls));

    mgr.stop();
}

void testRenderDragonTessellatorAndBlocks() {
    const auto air   = classifyBedrockBlockName("minecraft:air");
    const auto water = classifyBedrockBlockName("minecraft:flowing_water");
    const auto grass = classifyBedrockBlockName("minecraft:grass_block");
    const auto snow  = classifyBedrockBlockName("minecraft:snow_block");
    const auto stone = classifyBedrockBlockName("minecraft:deepslate");
    check(air.material == BlockMaterialClass::Air &&
          water.material == BlockMaterialClass::Water &&
          grass.material == BlockMaterialClass::OpaqueSolid &&
          snow.r > 220 && stone.r < 100,
          "Bedrock block classifier maps water/grass/snow/deepslate/air correctly");

    const float f0 = LodRenderer::computeFogFactor(100.0f, 200.0f, 500.0f);
    const float fMid = LodRenderer::computeFogFactor(350.0f, 200.0f, 500.0f);
    const float f1 = LodRenderer::computeFogFactor(600.0f, 200.0f, 500.0f);
    check(f0 == 0.0f && fMid > 0.49f && fMid < 0.51f && f1 == 1.0f,
          "Smoothstep fog handover computes exact [0..1] blend");

    // Build one LOD2 section at distance ~200 blocks (beyond 128-block vanilla render distance).
    const auto section = std::make_shared<LodSectionData>(
        TerrainSimplifier::generateProceduralTestSection({LodLevel::Lod2, 3, 0}, 4242u));
    const auto mesh = std::make_shared<LodSectionMesh>(
        TerrainSimplifier::buildMesh(*section, {}, {}));
    LodRenderer renderer;
    std::vector<std::shared_ptr<LodSectionMesh>> list = {mesh};
    renderer.cacheMeshesForTessellator(list, 1);

    // Mock ScreenContext with ShaderColor at +0x30 and dirty byte at +0x10.
    alignas(16) std::byte shaderColor[0x20]{};
    const float origRgba[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    std::memcpy(shaderColor, origRgba, sizeof(origRgba));
    alignas(16) std::byte screenCtx[0xC0]{};
    std::byte* holderPtr = shaderColor;
    std::memcpy(screenCtx + 0x30, &holderPtr, sizeof(holderPtr));

    struct MockTess {
        int begins{0};
        int colors{0};
        int verts{0};
        int flushes{0};
        int lastMode{0};
        float firstX{0.0f}, firstZ{0.0f};
        bool whiteDuringDraw{false};
        std::byte* colorBuf{nullptr};
    } mock;

    TessellatorFns fns{};
    fns.begin = [](void* t, void*, int mode, int, int) {
        auto* m = static_cast<MockTess*>(t);
        ++m->begins;
        m->lastMode = mode;
    };
    fns.color = [](void* t, float, float, float, float) {
        ++static_cast<MockTess*>(t)->colors;
    };
    fns.vertex = [](void* t, float x, float, float z) {
        auto* m = static_cast<MockTess*>(t);
        if (m->verts == 0) { m->firstX = x; m->firstZ = z; }
        ++m->verts;
    };
    fns.renderMeshImmediately2 = [](void*, void* t, void*, char*) {
        auto* m = static_cast<MockTess*>(t);
        ++m->flushes;
        float rgba[4]{};
        std::memcpy(rgba, m->colorBuf, sizeof(rgba));
        m->whiteDuringDraw = (rgba[0] == 1.0f && rgba[1] == 1.0f && rgba[2] == 1.0f && rgba[3] == 1.0f);
    };
    mock.colorBuf = shaderColor;

    LodConfig cfg;
    cfg.lodRenderDistanceBlocks = 512;
    cfg.fadeStartRatio = 0.82f;
    RenderViewParams rv;
    rv.valid = true;
    rv.cameraPos = {0.0, 80.0, 0.0};
    rv.vanillaRenderDistance = 128.0f;
    rv.fogStart = 256.0f;
    rv.fogEnd = 512.0f;

    RuntimeStats rs;
    int fakeMaterial = 1;
    renderer.renderViaTessellator(rv, cfg, screenCtx, &mock, &fakeMaterial, fns, rs);

    float restoredRgba[4]{};
    std::memcpy(restoredRgba, shaderColor, sizeof(restoredRgba));
    const bool restoredOk = std::fabs(restoredRgba[0] - origRgba[0]) < 1e-5f &&
                            std::fabs(restoredRgba[1] - origRgba[1]) < 1e-5f &&
                            std::fabs(restoredRgba[2] - origRgba[2]) < 1e-5f;

    check(mock.begins >= 1 && mock.lastMode == 1 && mock.flushes >= 1 && mock.verts == mock.colors * 4 &&
          rs.submittedOpaqueTriangles > 0 && mock.firstX >= 190.0f &&
          mock.whiteDuringDraw && restoredOk,
          "RenderDragon Tessellator submits camera-relative QuadList batches and restores ShaderColor",
          "quads=" + std::to_string(mock.colors) + ", flushes=" + std::to_string(mock.flushes) +
          ", firstX=" + std::to_string(static_cast<int>(mock.firstX)));

    // Verify exact loaded-vanilla-chunk suppression prevents flat LOD overlapping real terrain.
    MockTess maskedMock{};
    maskedMock.colorBuf = shaderColor;
    RuntimeStats maskedStats{};
    LodConfig maskCfg = cfg;
    maskCfg.fillBlankLoadedChunks = false;
    renderer.renderViaTessellator(
        rv, maskCfg, screenCtx, &maskedMock, &fakeMaterial, fns, maskedStats,
        [](int, int) noexcept { return true; });
    check(maskedMock.colors == 0 && maskedStats.submittedOpaqueTriangles == 0,
          "Loaded-vanilla-chunk mask suppresses 100% of overlapping LOD quads");

    // Verify surface clutter filter skips flowers/tall grass/snow layers while keeping real blocks.
    check(isNonTerrainClutterName("minecraft:tall_grass") &&
          isNonTerrainClutterName("minecraft:dandelion") &&
          isNonTerrainClutterName("minecraft:snow_layer") &&
          !isNonTerrainClutterName("minecraft:grass_block") &&
          !isNonTerrainClutterName("minecraft:stone"),
          "Clutter filter skips flowers/grass/snow layers without skipping terrain");

    // Verify natural dirt/stone cliff side colors on steep grass slopes.
    LodSectionData cliff;
    cliff.pos = {LodLevel::Lod0, 0, 0};
    for (int x = 0; x < kSectionCells; ++x) {
        for (int z = 0; z < kSectionCells; ++z) {
            const int h = (x < 8) ? 72 : 64;
            cliff.at(x, z).spans.push_back(
                FullDataPoint::make(104, 142, 74, -64, h + 64, BlockMaterialClass::OpaqueSolid, 0, 15));
        }
    }
    cliff.recomputeBounds();
    const auto cliffMesh = TerrainSimplifier::buildMesh(cliff, {}, {});
    bool foundStoneCliff = false;
    for (const auto& v : cliffMesh.opaqueVertices) {
        if ((v.flagsAndNormal & kVertNormalMask) == static_cast<uint8_t>(FaceDir::East) &&
            v.r >= 115 && v.r <= 140 && v.g >= 115 && v.g <= 140 && v.b >= 115 && v.b <= 142 &&
            std::abs(static_cast<int>(v.g) - static_cast<int>(v.r)) <= 6) {
            foundStoneCliff = true;
            break;
        }
    }
    check(foundStoneCliff, "Tall grass slopes emit natural stone cliff sides instead of green walls");
}

void testConfigRoundTrip() {
    const std::string path = "/tmp/bedrock_lod_test_config.json";
    LodConfig out;
    out.lodRenderDistanceBlocks = 768;
    out.enableSkirts = false;
    out.workerThreads = 3;
    out.enableRenderDragonWorldHook = true;
    out.enableFogOverride = false;
    out.enableDemoTerrainFeed = true;
    check(out.saveToFile(path), "LodConfig saves JSON cleanly");

    LodConfig in;
    check(in.loadFromFile(path) &&
          in.lodRenderDistanceBlocks == 768 &&
          !in.enableSkirts &&
          in.workerThreads == 3 &&
          in.enableRenderDragonWorldHook &&
          !in.enableFogOverride &&
          in.enableDemoTerrainFeed,
          "LodConfig reloads JSON accurately");
    std::filesystem::remove(path);
}

void testLevelDatAndWorldGen() {
    // 1. Construct a valid Bedrock level.dat (8-byte LE header + uncompressed LE NBT).
    std::vector<uint8_t> nbt;
    auto pushU8 = [&](uint8_t v) { nbt.push_back(v); };
    auto pushU16 = [&](uint16_t v) {
        nbt.push_back(static_cast<uint8_t>(v & 0xFF));
        nbt.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    };
    auto pushI32 = [&](int32_t v) {
        uint32_t u = 0; std::memcpy(&u, &v, 4);
        for (int i = 0; i < 4; ++i) nbt.push_back(static_cast<uint8_t>((u >> (i * 8)) & 0xFF));
    };
    auto pushI64 = [&](int64_t v) {
        uint64_t u = 0; std::memcpy(&u, &v, 8);
        for (int i = 0; i < 8; ++i) nbt.push_back(static_cast<uint8_t>((u >> (i * 8)) & 0xFF));
    };
    auto pushStr = [&](const std::string& s) {
        pushU16(static_cast<uint16_t>(s.size()));
        nbt.insert(nbt.end(), s.begin(), s.end());
    };

    const int64_t expectedSeed = -123456789012345LL;
    pushU8(10); pushStr("");                         // Root compound
    pushU8(8);  pushStr("LevelName"); pushStr("My Test World");
    pushU8(3);  pushStr("Generator"); pushI32(1);
    pushU8(4);  pushStr("LastPlayed"); pushI64(1735000000LL);
    pushU8(10); pushStr("nested"); pushU8(3); pushStr("foo"); pushI32(42); pushU8(0); // nested compound skip
    pushU8(4);  pushStr("RandomSeed"); pushI64(expectedSeed);
    pushU8(0);                                       // End root compound

    std::vector<uint8_t> fileBytes;
    auto pushHeaderI32 = [&](int32_t v) {
        uint32_t u = 0; std::memcpy(&u, &v, 4);
        for (int i = 0; i < 4; ++i) fileBytes.push_back(static_cast<uint8_t>((u >> (i * 8)) & 0xFF));
    };
    pushHeaderI32(10);
    pushHeaderI32(static_cast<int32_t>(nbt.size()));
    fileBytes.insert(fileBytes.end(), nbt.begin(), nbt.end());

    BedrockLevelDatInfo parsed{};
    check(parseBedrockLevelDat(fileBytes.data(), fileBytes.size(), parsed) &&
          parsed.seed == expectedSeed &&
          parsed.levelName == "My Test World" &&
          parsed.lastPlayed == 1735000000LL &&
          parsed.generatorType == 1,
          "Bedrock level.dat parser extracts RandomSeed, LevelName, LastPlayed & Generator");

    BedrockLevelDatInfo bad{};
    check(!parseBedrockLevelDat(fileBytes.data(), 10, bad),
          "Bedrock level.dat parser rejects truncated buffer safely");

    // 2. Seed string parser
    int64_t sOut = 0;
    check(!parseSeedString("auto", sOut) &&
          parseSeedString("-987654321", sOut) && sOut == -987654321LL &&
          parseSeedString("42", sOut) && sOut == 42LL,
          "Seed string parser handles auto, negative, and positive seeds");

    // 3. cubiomes 1.21 Overworld worldgen determinism & diversity
    WorldGenLod wgA(12345LL, 1);
    WorldGenLod wgA2(12345LL, 1);
    WorldGenLod wgB(98765LL, 1);

    int y1 = 0, y2 = 0, y3 = 0, b1 = -1, b2 = -1, b3 = -1;
    uint8_t r = 0, g = 0, b = 0;
    bool fw = false, fo = false;
    wgA.sampleSurface(320, -240, y1, b1, r, g, b, fw, fo);
    wgA2.sampleSurface(320, -240, y2, b2, r, g, b, fw, fo);
    wgB.sampleSurface(320, -240, y3, b3, r, g, b, fw, fo);
    check(y1 == y2 && b1 == b2, "cubiomes 1.21 WorldGenLod is 100% deterministic for same seed");

    int diffCount = 0;
    int minYSeen = 999, maxYSeen = -999;
    bool sawWater = false;
    for (int gx = -6; gx <= 6; ++gx) {
        for (int gz = -6; gz <= 6; ++gz) {
            int ya = 0, yb = 0, ba = -1, bb = -1;
            wgA.sampleSurface(gx * 96, gz * 96, ya, ba, r, g, b, fw, fo);
            wgB.sampleSurface(gx * 96, gz * 96, yb, bb, r, g, b, fw, fo);
            if (ya != yb || ba != bb) ++diffCount;
            minYSeen = std::min(minYSeen, ya);
            maxYSeen = std::max(maxYSeen, ya);
            if (ya < 62) sawWater = true;
        }
    }
    check(diffCount > 80, "Different world seeds produce distinct Overworld terrain & biomes");
    check(minYSeen < 62 && maxYSeen > 78 && sawWater,
          "Seed-generated Overworld covers realistic ocean (<62) to hill/mountain (>78) elevations");
    std::cout << "  [info] cubiomes 1.21 seed=12345 sampled range: Y=[" << minYSeen
              << ".." << maxYSeen << "], diffs=" << diffCount << "/169\n";

    // 4. Native-scale section generation + superflat preset
    const auto sec = wgA.generateSection({LodLevel::Lod2, 4, -3}, 2);
    check(sec.isGenerated && sec.maxY > sec.minY,
          "WorldGenLod generates native LOD2 sections flagged as generated");

    WorldGenLod wgFlat(12345LL, 2);
    int yf = 0, bf = -1;
    wgFlat.sampleSurface(100, 100, yf, bf, r, g, b, fw, fo);
    check(yf == -60, "Superflat generatorType=2 flattens distant terrain to Y=-60");

    // 5. Real captured chunk priority over generated terrain in LodManager
    LodConfig cfg;
    cfg.enableDiskCache = false;
    cfg.enableDistantWorldGen = true;
    cfg.workerThreads = 2;
    cfg.lodRenderDistanceBlocks = 384;
    cfg.lod0MaxDistance = 96;
    cfg.lod1MaxDistance = 192;
    cfg.lod2MaxDistance = 288;
    cfg.lod3MaxDistance = 360;
    LodManager mgr(cfg);
    mgr.setWorldSeed(12345LL, 1);
    mgr.start();
    mgr.update({0.0, 80.0, 0.0}, 16.0f, 16.0f);
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    auto builtMeshes = mgr.drainCompletedMeshes(64);
    check(!builtMeshes.empty(),
          "LodManager generates unvisited distant meshes on-demand with zero pre-captured chunks");
    std::cout << "  [info] unvisited worldgen drained " << builtMeshes.size()
              << " meshes around (0,80,0)\n";
    mgr.stop();
}

void testSeedScannerAndCracker() {
    // 1. Geyser / BDS spoofed seed rejection
    check(!SeedScanner::isUsableSeed(0) && !SeedScanner::isUsableSeed(-1) &&
          SeedScanner::isUsableSeed(123456789LL) && SeedScanner::isUsableSeed(-987654321LL),
          "SeedScanner rejects spoofed Geyser/BDS seeds (0, -1)");

    // 2. Construct a secret 48-bit structure seed and 5 real MC 1.21 liftable structures (45.85 bits)
    const uint64_t secret48 = (19ULL << 20) | 0x5B2C7ULL;
    const int64_t  secret64 = static_cast<int64_t>((0x04A2ULL << 48) | secret48);

    SeedScanner sc;
    const std::vector<std::tuple<ScannedStructureType, int32_t, int32_t>> regs{
        {ScannedStructureType::DesertPyramid,    0,  0},
        {ScannedStructureType::Igloo,           -1,  2},
        {ScannedStructureType::JunglePyramid,    2, -1},
        {ScannedStructureType::SwampHut,         1,  1},
        {ScannedStructureType::PillagerOutpost, -2, -2},
    };
    for (const auto& [type, rx, rz] : regs) {
        const auto& spec = getStructureSpec(type);
        const auto [ox, oz] = SeedScanner::featureOffsetInRegion(spec, secret48, rx, rz);
        const int32_t cx = rx * spec.regionSize + ox;
        const int32_t cz = rz * spec.regionSize + oz;
        const auto obs = StructureObservation::fromChunk(type, cx, cz);
        sc.addStructure(obs);
    }
    check(sc.structureCount() == 5 && sc.liftingBits() > 45.0,
          "SeedScanner collects 5 MC 1.21 liftable structures (>45 lifting bits)",
          sc.summaryLine());

    // Add duplicate — must deduplicate by (type, region).
    check(!sc.addStructure(sc.structures().front()),
          "SeedScanner deduplicates repeated structures in same region");

    // 3. Collect real MC 1.21 biome samples from secret64 via WorldGenLod (cubiomes)
    WorldGenLod wg(secret64, 1);
    for (int i = 0; i < 10; ++i) {
        const int wx = (i - 5) * 192;
        const int wz = ((i * 3) % 7 - 3) * 192;
        int y = 0, bid = -1;
        uint8_t r, g, b;
        bool fw, fo;
        wg.sampleSurface(wx, wz, y, bid, r, g, b, fw, fo);
        sc.addBiomeSample(wx, y, wz, bid);
    }
    check(SeedScanner::matchesBiomes(secret64, sc.biomes()),
          "cubiomes MC 1.21 biome samples match originating 64-bit world seed");

    // 4. Run SeedcrackerX-style 20-bit (%8) lifting solver over shard covering secret48
    SeedCrackOptions opts;
    opts.maxThreads = 2;
    opts.maxElapsedMs = 5000;
    const auto res = sc.solveLifting(opts, nullptr, 31ULL);
    bool found48 = false;
    for (uint64_t c : res.structureSeeds48) {
        if (c == secret48) found48 = true;
    }
    check(res.completed && found48,
          "SeedcrackerX-style 20-bit LCG lifter recovers exact secret 48-bit structure seed",
          res.message);

    // 5. Verify pre-1.18 dungeon floor pattern entropy & Java LCG state verifier
    const uint64_t rngState = 0x123456789ABCULL & SeedScanner::kJavaLcgMask;
    DungeonObservation dung;
    dung.blockX = 120; dung.blockY = 28; dung.blockZ = -64;
    dung.halfSizeX = 3; dung.halfSizeZ = 3;
    uint64_t sim = rngState;
    for (int i = 0; i < 49; ++i) {
        sim = (sim * SeedScanner::kJavaLcgMul + SeedScanner::kJavaLcgAdd) & SeedScanner::kJavaLcgMask;
        dung.floorCalls.push_back(((sim >> 17) & 3ULL) == 0 ? 0 : 1);
    }
    dung.floorBits = DungeonObservation::computeFloorBits(dung.floorCalls);
    check(dung.matchesPre118DecoratorState(rngState) &&
          !dung.matchesPre118DecoratorState(rngState ^ 0x55555ULL) &&
          dung.floorBits >= 20.0f,
          "Dungeon floor LCG verifier accepts matching state and rejects wrong state",
          "floorBits=" + std::to_string(static_cast<int>(dung.floorBits)));
    sc.addDungeon(dung);

    // 6. Save & reload seed_observations.json round-trip
    const auto tmpPath = (std::filesystem::temp_directory_path() / "bedrock_lod_seed_obs_test.json").string();
    check(sc.saveToFile(tmpPath), "SeedScanner saves observations to JSON");
    SeedScanner loaded;
    check(loaded.loadFromFile(tmpPath) &&
          loaded.structureCount() == sc.structureCount() &&
          loaded.dungeonCount() == 1 &&
          loaded.biomeCount() == sc.biomeCount(),
          "SeedScanner reloads structures, dungeons, and biome samples cleanly");
    std::error_code ec;
    std::filesystem::remove(tmpPath, ec);
}

void testV15VisualAndPerfUpgrades() {
    // 1. LoadedChunkGrid fast O(1) lookup + intersectsChunkRange + Tessellator suppression.
    LoadedChunkGrid grid;
    grid.reset(0, 0);
    for (int cx = -2; cx <= 2; ++cx) {
        for (int cz = -2; cz <= 2; ++cz) {
            grid.mark(cx, cz);
        }
    }
    check(grid.valid && grid.contains(0, 0) && grid.contains(-2, 2) && !grid.contains(3, 0) &&
          grid.intersectsChunkRange(-1, 1, -1, 1) && !grid.intersectsChunkRange(4, 7, 4, 7),
          "LoadedChunkGrid enforces O(1) chunk containment and bounding-box range test");

    // 2. Seamless worldgen neighbor borders eliminate interior skirt walls between adjacent generated sections.
    WorldGenLod wg(54321LL, 1);
    const SectionPos sPos{LodLevel::Lod2, 2, 1};
    const auto secA = wg.generateSection(sPos, 1);
    NeighborSections stitchedNeighbors{};
    stitchedNeighbors.hasGenNorth = stitchedNeighbors.hasGenSouth = true;
    stitchedNeighbors.hasGenWest  = stitchedNeighbors.hasGenEast  = true;
    wg.sampleNeighborBorders(
        sPos, true, true, true, true,
        stitchedNeighbors.genNorthY.data(), stitchedNeighbors.genNorthWaterY.data(),
        stitchedNeighbors.genSouthY.data(), stitchedNeighbors.genSouthWaterY.data(),
        stitchedNeighbors.genWestY.data(),  stitchedNeighbors.genWestWaterY.data(),
        stitchedNeighbors.genEastY.data(),  stitchedNeighbors.genEastWaterY.data());

    const auto unstitchedMesh = TerrainSimplifier::buildMesh(secA, NeighborSections{}, {});
    const auto stitchedMesh   = TerrainSimplifier::buildMesh(secA, stitchedNeighbors, {});
    size_t unstitchedSkirts = 0, stitchedSkirts = 0;
    for (const auto& v : unstitchedMesh.opaqueVertices) {
        if ((v.flagsAndNormal & kVertSkirtBit) != 0) ++unstitchedSkirts;
    }
    for (const auto& v : stitchedMesh.opaqueVertices) {
        if ((v.flagsAndNormal & kVertSkirtBit) != 0) ++stitchedSkirts;
    }
    check(unstitchedSkirts > 0 && stitchedSkirts == 0 &&
          stitchedMesh.opaqueTriangleCount() < unstitchedMesh.opaqueTriangleCount(),
          "sampleNeighborBorders stitches adjacent worldgen borders and eliminates grid skirt walls",
          "skirts: " + std::to_string(unstitchedSkirts) + " -> " + std::to_string(stitchedSkirts));

    // 3. FOV cone culling, LoadedChunkGrid suppression, CPU back-face culling, and back-to-front painter sort.
    // Put two identical LOD2 sections: frontSec at +Z (dist ~224), rearSec at -Z (dist ~224), plus one inside vanilla grid at (0,0).
    auto frontSec = std::make_shared<LodSectionData>(
        TerrainSimplifier::generateProceduralTestSection({LodLevel::Lod2, 0, 3}, 111u));
    auto rearSec = std::make_shared<LodSectionData>(
        TerrainSimplifier::generateProceduralTestSection({LodLevel::Lod2, 0, -4}, 111u));
    auto nearSec = std::make_shared<LodSectionData>(
        TerrainSimplifier::generateProceduralTestSection({LodLevel::Lod0, 0, 0}, 111u));

    std::vector<std::shared_ptr<LodSectionMesh>> meshes = {
        std::make_shared<LodSectionMesh>(TerrainSimplifier::buildMesh(*frontSec, {}, {})),
        std::make_shared<LodSectionMesh>(TerrainSimplifier::buildMesh(*rearSec,  {}, {})),
        std::make_shared<LodSectionMesh>(TerrainSimplifier::buildMesh(*nearSec,  {}, {})),
    };
    LodRenderer renderer;
    renderer.cacheMeshesForTessellator(meshes, 4);

    alignas(16) std::byte shaderColor[0x20]{};
    const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    std::memcpy(shaderColor, white, sizeof(white));
    alignas(16) std::byte screenCtx[0xC0]{};
    std::byte* holderPtr = shaderColor;
    std::memcpy(screenCtx + 0x30, &holderPtr, sizeof(holderPtr));

    struct CaptureTess {
        std::vector<float> quadDist2;
        std::vector<float> quadZ;
        float curX{0}, curY{0}, curZ{0};
        int curIdx{0};
        bool allPositiveZ{true};
    } cap;

    TessellatorFns fns{};
    fns.begin = [](void*, void*, int, int, int) {};
    fns.color = [](void* t, float, float, float, float) {
        auto* c = static_cast<CaptureTess*>(t);
        c->curX = c->curY = c->curZ = 0.0f;
        c->curIdx = 0;
    };
    fns.vertex = [](void* t, float x, float y, float z) {
        auto* c = static_cast<CaptureTess*>(t);
        c->curX += x; c->curY += y; c->curZ += z;
        if (++c->curIdx == 4) {
            const float cx = c->curX * 0.25f;
            const float cy = c->curY * 0.25f;
            const float cz = c->curZ * 0.25f;
            if (cz < 0.0f) c->allPositiveZ = false;
            c->quadZ.push_back(cz);
            c->quadDist2.push_back(cx * cx + cy * cy + cz * cz);
        }
    };
    fns.renderMeshImmediately2 = [](void*, void*, void*, char*) {};

    LodConfig cfg;
    cfg.lodRenderDistanceBlocks = 512;
    cfg.maxQuadsPerFrame = 2000;
    cfg.enableWaterPass = false;

    RenderViewParams rv;
    rv.valid = true;
    rv.cameraPos = {8.0, 80.0, 8.0};
    rv.cameraForward = {0.0f, 0.0f, 1.0f}; // Looking strictly toward +Z
    rv.cameraHorizWeight = 1.0f;
    rv.hasCameraForward = true;
    rv.vanillaRenderDistance = 128.0f;
    rv.fogStart = 320.0f;
    rv.fogEnd = 512.0f;

    RuntimeStats rs;
    int fakeMat = 1;
    cfg.fillBlankLoadedChunks = false;
    renderer.renderViaTessellator(rv, cfg, screenCtx, &cap, &fakeMat, fns, rs, nullptr, &grid);

    bool nonIncreasingDist2 = true;
    for (size_t i = 1; i < cap.quadDist2.size(); ++i) {
        if (cap.quadDist2[i] > cap.quadDist2[i - 1] + 1e-2f) {
            nonIncreasingDist2 = false;
            break;
        }
    }
    check(cap.allPositiveZ && !cap.quadDist2.empty() && rs.culledSections >= 2,
          "Horizontal FOV cone + LoadedChunkGrid cull rear & vanilla-covered sections",
          "drawnQuads=" + std::to_string(cap.quadDist2.size()) + ", culled=" + std::to_string(rs.culledSections));
    check(nonIncreasingDist2,
          "Tessellator submits quads sorted strictly back-to-front (dist^2 descending)",
          "quads=" + std::to_string(cap.quadDist2.size()));

    // Verify maxQuadsPerFrame budget cap truncates >2000 candidate quads cleanly (nearest-first).
    {
        LodRenderer capRenderer;
        std::vector<std::shared_ptr<LodSectionMesh>> manyMeshes;
        for (int sx = 10; sx < 20; ++sx) {
            for (int sz = 10; sz < 16; ++sz) {
                auto s = std::make_shared<LodSectionData>(
                    TerrainSimplifier::generateProceduralTestSection({LodLevel::Lod0, sx, sz}, static_cast<uint32_t>(sx * 31 + sz)));
                manyMeshes.push_back(std::make_shared<LodSectionMesh>(
                    TerrainSimplifier::buildMesh(*s, {}, {})));
            }
        }
        capRenderer.cacheMeshesForTessellator(manyMeshes, manyMeshes.size());
        CaptureTess capMany{};
        RuntimeStats rsMany{};
        LodConfig capCfg = cfg;
        capCfg.maxQuadsPerFrame = 2000;
        RenderViewParams capRv = rv;
        capRv.hasCameraForward = false;
        capRv.vanillaRenderDistance = 16.0f;
        capRenderer.renderViaTessellator(capRv, capCfg, screenCtx, &capMany, &fakeMat, fns, rsMany);
        check(capMany.quadDist2.size() == 2000,
              "Submitted quads respect configured maxQuadsPerFrame frame budget",
              "submitted=" + std::to_string(capMany.quadDist2.size()) + "/2000");
    }

    // 4. Quantized worldgen RGB + LatticeNodeCache determinism check (step-4 at LOD2+, step-2 at LOD0-1)
    bool quantizedRgb = true;
    for (int x = 0; x < kSectionCells && quantizedRgb; ++x) {
        for (int z = 0; z < kSectionCells && quantizedRgb; ++z) {
            const auto& col = secA.at(x, z);
            if (!col.spans.empty()) {
                const auto& top = col.spans.front();
                if ((top.r() % 4) != 0 || (top.g() % 4) != 0 || (top.b() % 4) != 0) {
                    quantizedRgb = false;
                }
            }
        }
    }
    const auto secNear = wg.generateSection({LodLevel::Lod0, 2, 1}, 1);
    for (int x = 0; x < kSectionCells && quantizedRgb; ++x) {
        for (int z = 0; z < kSectionCells && quantizedRgb; ++z) {
            const auto& col = secNear.at(x, z);
            if (!col.spans.empty()) {
                const auto& top = col.spans.front();
                if ((top.r() % 2) != 0 || (top.g() % 2) != 0 || (top.b() % 2) != 0) {
                    quantizedRgb = false;
                }
            }
        }
    }
    check(quantizedRgb, "WorldGenLod uses step-2 quantization at LOD0-1 and step-4 at LOD2-4");
}

void testV16AntiZFightingAndDetail() {
    // 1. Strict non-overlapping quadtree partitioning & adaptive LOD0 halo past vanilla distance.
    LodConfig cfg;
    cfg.enableDiskCache = false;
    cfg.enableDistantWorldGen = true;
    cfg.lodRenderDistanceBlocks = 576;
    cfg.lod0MaxDistance = 128; // Smaller than vanillaRenderDistanceBlocks=160 -> adaptive halo must expand LOD0!
    cfg.lod1MaxDistance = 240;
    cfg.lod2MaxDistance = 384;
    cfg.lod3MaxDistance = 496;

    LodManager mgr(cfg);
    mgr.update({8.0, 72.0, 8.0}, 160.0f, 16.0f);
    // Run second frame with slight camera move to exercise split-state hysteresis as well.
    mgr.update({24.0, 72.0, 12.0}, 160.0f, 16.0f);
    const auto active = mgr.getActiveSections();

    struct ChunkCoord {
        int32_t cx, cz;
        bool operator==(const ChunkCoord& o) const noexcept { return cx == o.cx && cz == o.cz; }
    };
    struct ChunkCoordHash {
        size_t operator()(const ChunkCoord& c) const noexcept {
            return (static_cast<uint64_t>(static_cast<uint32_t>(c.cx)) << 32) ^ static_cast<uint32_t>(c.cz);
        }
    };
    std::unordered_map<ChunkCoord, SectionPos, ChunkCoordHash> seenChunks;
    bool overlapFound = false;
    double maxLod0CenterDist = 0.0;
    for (const auto& sp : active) {
        if (sp.level == LodLevel::Lod0) {
            const double dx = sp.worldCenterX() - 24.0;
            const double dz = sp.worldCenterZ() - 12.0;
            maxLod0CenterDist = std::max(maxLod0CenterDist, std::sqrt(dx * dx + dz * dz));
        }
        const int spanChunks = std::max(1, sectionSpanBlocks(sp.level) >> 4);
        const int baseCX = sp.worldMinX() >> 4;
        const int baseCZ = sp.worldMinZ() >> 4;
        for (int dx = 0; dx < spanChunks && !overlapFound; ++dx) {
            for (int dz = 0; dz < spanChunks; ++dz) {
                const ChunkCoord cc{baseCX + dx, baseCZ + dz};
                auto [it, inserted] = seenChunks.emplace(cc, sp);
                if (!inserted) {
                    overlapFound = true;
                    break;
                }
            }
        }
    }
    check(!active.empty() && !overlapFound,
          "Quadtree LodManager::update emits strictly disjoint sections with zero chunk overlap",
          "sections=" + std::to_string(active.size()) + ", uniqueChunks=" + std::to_string(seenChunks.size()));
    check(maxLod0CenterDist >= 180.0,
          "Adaptive LOD0 halo guarantees full 1x1 detail beyond vanilla render distance",
          "maxLod0Dist=" + std::to_string(static_cast<int>(maxLod0CenterDist)));

    // 2. Zero coplanar water vs solid Y in shoreline merge & BuildMesh output.
    std::array<LodSectionData, 4> shoreChildren{};
    for (int i = 0; i < 4; ++i) {
        shoreChildren[i].pos = {LodLevel::Lod0, i & 1, (i >> 1) & 1};
        for (int x = 0; x < kSectionCells; ++x) {
            for (int z = 0; z < kSectionCells; ++z) {
                auto& col = shoreChildren[i].at(x, z);
                // Mix shallow submerged bed (Y=61, water Y=62) and adjacent bank (Y=62) across 2x2 cells!
                if (((x + z) & 1) == 0) {
                    shoreChildren[i].hasWater = true;
                    col.spans.push_back(FullDataPoint::make(60, 140, 196, 62, 1, BlockMaterialClass::Water, 0, 15));
                    col.spans.push_back(FullDataPoint::make(200, 190, 140, -64, 126, BlockMaterialClass::OpaqueSolid, 0, 10)); // maxY=61
                } else {
                    col.spans.push_back(FullDataPoint::make(200, 190, 140, -64, 127, BlockMaterialClass::OpaqueSolid, 0, 15)); // maxY=62
                }
            }
        }
        shoreChildren[i].recomputeBounds();
    }
    const std::array<const LodSectionData*, 4> ptrs = {
        &shoreChildren[0], &shoreChildren[1], &shoreChildren[2], &shoreChildren[3]
    };
    const auto mergedShore = downsampleToParent({LodLevel::Lod1, 0, 0}, ptrs);
    bool coplanarShoreCol = false;
    for (int x = 0; x < kSectionCells && !coplanarShoreCol; ++x) {
        for (int z = 0; z < kSectionCells; ++z) {
            const auto& col = mergedShore.at(x, z);
            const auto* o = col.topOpaque();
            const auto* w = col.topWater();
            if (o && w && w->maxY() <= o->maxY()) {
                coplanarShoreCol = true;
                break;
            }
        }
    }
    check(!coplanarShoreCol, "Downsampled shoreline columns never place water topY <= solid bed topY");

    // 3. Multi-chunk greedy quad vanilla mask + skirt inset + skyBrightness shading.
    LodSectionData flatL1;
    flatL1.pos = {LodLevel::Lod1, 0, 0}; // Spans chunk (0,0)..(1,1) -> 32x32 blocks
    for (int x = 0; x < kSectionCells; ++x) {
        for (int z = 0; z < kSectionCells; ++z) {
            flatL1.at(x, z).spans.push_back(
                FullDataPoint::make(120, 160, 80, -64, 128, BlockMaterialClass::OpaqueSolid, 0, 15));
        }
    }
    flatL1.recomputeBounds();
    const auto l1Mesh = std::make_shared<LodSectionMesh>(TerrainSimplifier::buildMesh(flatL1, {}, {}));
    const auto l1Quads = LodRenderer::buildTessQuads(l1Mesh->opaqueVertices, l1Mesh->opaqueIndices, false, 1.0f);
    bool skirtInsetApplied = false;
    for (const auto& q : l1Quads) {
        if ((q.flags & kVertSkirtBit) != 0) {
            if (q.faceDir == 2 && q.pos[0].z > 0.08f && q.pos[0].z < 0.12f) skirtInsetApplied = true;
            if (q.faceDir == 4 && q.pos[0].x > 0.08f && q.pos[0].x < 0.12f) skirtInsetApplied = true;
        }
    }
    check(skirtInsetApplied, "Perimeter boundary skirts apply 0.10f inward inset away from coplanar planes");

    MeshBuildOptions noSkirtOpts;
    noSkirtOpts.enableSkirts = false;
    const auto l1TopOnlyMesh = std::make_shared<LodSectionMesh>(
        TerrainSimplifier::buildMesh(flatL1, {&flatL1, &flatL1, &flatL1, &flatL1}, noSkirtOpts));
    LodRenderer maskRenderer;
    std::vector<std::shared_ptr<LodSectionMesh>> oneList = {l1TopOnlyMesh};
    maskRenderer.cacheMeshesForTessellator(oneList, 1);

    LoadedChunkGrid partialGrid;
    partialGrid.reset(0, 0);
    partialGrid.mark(0, 0); // Mark chunk (0,0) only; quad center (16,16) sits in unloaded chunk (1,1)

    alignas(16) std::byte scCol[0x20]{};
    const float w4[4] = {1, 1, 1, 1};
    std::memcpy(scCol, w4, sizeof(w4));
    alignas(16) std::byte sCtx[0xC0]{};
    std::byte* hPtr = scCol;
    std::memcpy(sCtx + 0x30, &hPtr, sizeof(hPtr));

    struct ColorCapTess {
        int quads{0};
        float firstR{0.0f};
    } dayCap, nightCap;
    TessellatorFns fns{};
    fns.begin = [](void*, void*, int, int, int) {};
    fns.color = [](void* t, float r, float, float, float) {
        auto* c = static_cast<ColorCapTess*>(t);
        if (c->quads == 0) c->firstR = r;
        ++c->quads;
    };
    fns.vertex = [](void*, float, float, float) {};
    fns.renderMeshImmediately2 = [](void*, void*, void*, char*) {};

    LodConfig rCfg;
    rCfg.lodRenderDistanceBlocks = 512;
    rCfg.enableWaterPass = false;
    RenderViewParams rv;
    rv.valid = true;
    rv.cameraPos = {-40.0, 90.0, -40.0};
    rv.vanillaRenderDistance = 128.0f;
    rv.fogStart = 320.0f;
    rv.fogEnd = 512.0f;
    rv.skyBrightness = 1.0f;

    RuntimeStats rsMasked{};
    int fakeMat = 1;
    rCfg.fillBlankLoadedChunks = false;
    rCfg.enableMicroTexture = false;
    maskRenderer.renderViaTessellator(rv, rCfg, sCtx, &dayCap, &fakeMat, fns, rsMasked, nullptr, &partialGrid);
    check(dayCap.quads == 3,
          "Multi-chunk LOD1 greedy quad clips around loaded chunk (0,0) keeping 3 unloaded sub-chunks",
          "remainingQuads=" + std::to_string(dayCap.quads));

    // Verify skyBrightness dims terrain colors at night vs day on a non-masked section.
    LoadedChunkGrid emptyFarGrid;
    emptyFarGrid.reset(20, 20);
    emptyFarGrid.mark(20, 20);
    dayCap = {};
    nightCap = {};
    maskRenderer.renderViaTessellator(rv, rCfg, sCtx, &dayCap, &fakeMat, fns, rsMasked, nullptr, &emptyFarGrid);
    rv.skyBrightness = 0.25f;
    maskRenderer.renderViaTessellator(rv, rCfg, sCtx, &nightCap, &fakeMat, fns, rsMasked, nullptr, &emptyFarGrid);
    check(dayCap.quads > 0 && nightCap.quads == dayCap.quads && nightCap.firstR < dayCap.firstR * 0.5f,
          "Live skyBrightness modulates LOD quad luminance smoothly from day to night");
}

void testV17Upgrades() {
    // 1. v1.7.0 config round-trip
    const std::string cfgPath = "/tmp/bedrock_lod_v17_config.json";
    LodConfig out;
    out.enableVerticalGreedyMeshing = false;
    out.lodDepthBias = 0.14f;
    out.waterLevelInset = 0.10f;
    out.skirtInsetBlocks = 0.08f;
    out.enableBorderStitching = false;
    out.strictChunkSolidCheck = false;
    out.emptyChunkRetryTicks = 25;
    out.saveToFile(cfgPath);

    LodConfig in;
    check(in.loadFromFile(cfgPath) &&
          !in.enableVerticalGreedyMeshing &&
          std::fabs(in.lodDepthBias - 0.14f) < 1e-4f &&
          std::fabs(in.waterLevelInset - 0.10f) < 1e-4f &&
          std::fabs(in.skirtInsetBlocks - 0.08f) < 1e-4f &&
          !in.enableBorderStitching &&
          !in.strictChunkSolidCheck &&
          in.emptyChunkRetryTicks == 25,
          "v1.7.0 LodConfig fields persist and reload accurately");
    std::filesystem::remove(cfgPath);

    // 2. Depth bias returns negative downward Y offset scaling with distance and extra water separation
    const float biasNear = LodRenderer::computeDepthBiasY(0.09f, 128.0f, false, 0.125f);
    const float biasFar  = LodRenderer::computeDepthBiasY(0.09f, 512.0f, false, 0.125f);
    const float biasWat  = LodRenderer::computeDepthBiasY(0.09f, 128.0f, true,  0.125f);
    check(biasNear <= -0.09f && biasFar < biasNear && biasWat < biasNear - 0.02f,
          "computeDepthBiasY increases downward magnitude with distance and waterInset");

    // 3. Water top vertices are inset by waterLevelInset (0.125f)
    LodSectionData watSec;
    watSec.pos = {LodLevel::Lod0, 0, 0};
    watSec.hasWater = true;
    for (int x = 0; x < kSectionCells; ++x) {
        for (int z = 0; z < kSectionCells; ++z) {
            auto& col = watSec.at(x, z);
            col.spans.push_back(FullDataPoint::make(60, 140, 196, 62, 1, BlockMaterialClass::Water, 0, 15));
            col.spans.push_back(FullDataPoint::make(120, 120, 120, -64, 124, BlockMaterialClass::OpaqueSolid, 0, 10));
        }
    }
    watSec.recomputeBounds();
    const auto watMesh = TerrainSimplifier::buildMesh(watSec, {}, {});
    const auto watQuads = LodRenderer::buildTessQuads(watMesh.waterVertices, watMesh.waterIndices, true, 1.0f, 0.10f, 0.125f);
    check(!watQuads.empty() && std::fabs(watQuads.front().pos[0].y - (63.0f - 0.125f)) < 1e-3f,
          "Water top faces inset cleanly by waterLevelInset (0.125f)");

    // 4. Vertical greedy cliff merging reduces quad count on wide cliff step
    LodSectionData cliffSec;
    cliffSec.pos = {LodLevel::Lod0, 0, 0};
    for (int x = 0; x < kSectionCells; ++x) {
        for (int z = 0; z < kSectionCells; ++z) {
            const int h = (x < 8) ? 74 : 64;
            cliffSec.at(x, z).spans.push_back(
                FullDataPoint::make(104, 142, 74, -64, h + 64, BlockMaterialClass::OpaqueSolid, 0, 15, kDataFlagGrassSide));
        }
    }
    cliffSec.recomputeBounds();
    MeshBuildOptions gOpts{};
    gOpts.enableSkirts = false;
    gOpts.enableVerticalGreedyMeshing = true;
    MeshBuildOptions rOpts = gOpts;
    rOpts.enableVerticalGreedyMeshing = false;
    const auto gMesh = TerrainSimplifier::buildMesh(cliffSec, {}, gOpts);
    const auto rMesh = TerrainSimplifier::buildMesh(cliffSec, {}, rOpts);
    check(gMesh.opaqueTriangleCount() < rMesh.opaqueTriangleCount(),
          "1D vertical greedy cliff meshing slashes cliff triangle count",
          std::to_string(rMesh.opaqueTriangleCount()) + " -> " + std::to_string(gMesh.opaqueTriangleCount()));

    // 5. RealBorderAnchor stitching lifts nearby generated terrain and clears cleanly
    WorldGenLod wg(424242LL, 1);
    const SectionPos nearPos{LodLevel::Lod0, 0, 0};
    const auto baseGen = wg.generateSection(nearPos, 1, true);
    int baseY = baseGen.at(8, 8).spans.front().maxY();

    LodSectionData fakeReal;
    fakeReal.pos = nearPos;
    fakeReal.isGenerated = false;
    const int targetY = std::clamp(baseY + 8, 70, 180);
    for (int x = 0; x < kSectionCells; ++x) {
        for (int z = 0; z < kSectionCells; ++z) {
            fakeReal.at(x, z).spans.push_back(
                FullDataPoint::make(104, 142, 74, kMinWorldY, targetY - kMinWorldY, BlockMaterialClass::OpaqueSolid, 0, 15));
        }
    }
    fakeReal.recomputeBounds();
    wg.recordRealAnchor(fakeReal);
    const auto anchoredGen = wg.generateSection({LodLevel::Lod0, 1, 0}, 1, true);
    const auto unanchoredGen = wg.generateSection({LodLevel::Lod0, 1, 0}, 1, false);
    const int ancY = anchoredGen.at(2, 8).spans.front().maxY();
    const int rawY = unanchoredGen.at(2, 8).spans.front().maxY();
    wg.clearRealAnchors();
    const auto clearedGen = wg.generateSection({LodLevel::Lod0, 1, 0}, 1, true);
    const int clrY = clearedGen.at(2, 8).spans.front().maxY();
    check(ancY > rawY && clrY == rawY,
          "RealBorderAnchor smoothly stitches adjacent generated heights and resets on clearRealAnchors",
          "raw=" + std::to_string(rawY) + " anchored=" + std::to_string(ancY) + " cleared=" + std::to_string(clrY));
}

void testV18SeamlessAndDisjoint() {
    std::cout << "\n[14] v1.8.0 Seamless Empty Chunks, No Coarse Blobs, Disjoint Renderer & Ray Push\n";

    // 1. update() must emit LOD0 inside vanillaRenderDistance (innerCull == 0.0) so empty chunks connect seamlessly.
    LodConfig cfg;
    cfg.lodRenderDistanceBlocks = 384;
    cfg.lod0MaxDistance = 128;
    cfg.lod1MaxDistance = 192;
    cfg.lod2MaxDistance = 256;
    cfg.lod3MaxDistance = 320;
    cfg.enableDistantWorldGen = true;
    cfg.dynamicQualityScaling = false;
    cfg.workerThreads = 2;

    LodManager mgr(cfg);
    std::vector<SectionPos> evicted;
    mgr.setSectionEvictCallback([&](const SectionPos& p) { evicted.push_back(p); });
    mgr.update({8.0, 72.0, 8.0}, 128.0f, 16.0f);
    const auto active = mgr.getActiveSections();
    bool hasOriginLod0 = false;
    bool hasCoarseOverlapOrigin = false;
    for (const auto& sp : active) {
        if (sp == SectionPos{LodLevel::Lod0, 0, 0}) hasOriginLod0 = true;
        if (sp.level != LodLevel::Lod0 &&
            sp.worldMinX() <= 0 && sp.worldMinX() + sectionSpanBlocks(sp.level) > 0 &&
            sp.worldMinZ() <= 0 && sp.worldMinZ() + sectionSpanBlocks(sp.level) > 0) {
            hasCoarseOverlapOrigin = true;
        }
    }
    check(hasOriginLod0 && !hasCoarseOverlapOrigin,
          "Quadtree emits LOD0 inside vanilla radius for seamless empty-chunk fill with zero coarse overlap");

    // 2. submitSourceSection near player must NEVER enqueue/emit inactive coarse LOD1..LOD4 parent blobs.
    mgr.start();
    auto src = std::make_shared<LodSectionData>(
        TerrainSimplifier::generateProceduralTestSection({LodLevel::Lod0, 0, 0}, 999u));
    mgr.submitSourceSection(src);
    bool emittedInactiveCoarse = false;
    std::unordered_set<SectionPos, SectionPosHash> activeSet(active.begin(), active.end());
    for (int i = 0; i < 30; ++i) {
        auto batch = mgr.drainCompletedMeshes(64);
        for (const auto& m : batch) {
            if (activeSet.find(m->pos) == activeSet.end()) {
                emittedInactiveCoarse = true;
            }
        }
        if (mgr.snapshotStats().pendingJobs == 0 && i > 4) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(!emittedInactiveCoarse,
          "submitSourceSection never builds or emits inactive coarse parent blobs over LOD0");

    // 3. resetGeneratedSections() clears queued/completed meshes and fires eviction for old active sections.
    evicted.clear();
    mgr.resetGeneratedSections();
    check(!evicted.empty() && mgr.getActiveSections().empty() && mgr.drainCompletedMeshes(64).empty(),
          "resetGeneratedSections evicts stale active sections and purges pending queues",
          "evicted=" + std::to_string(evicted.size()));
    mgr.stop();

    // 4. LodRenderer enforces strict disjointness: inserting LOD0 evicts ancestor LOD1; inserting LOD1 evicts descendant LOD0.
    auto makeDummyMesh = [](SectionPos pos) {
        auto data = TerrainSimplifier::generateProceduralTestSection(pos, 123u);
        return std::make_shared<LodSectionMesh>(TerrainSimplifier::buildMesh(data, {}, {}));
    };
    LodRenderer r;
    std::vector<std::shared_ptr<LodSectionMesh>> coarse = {makeDummyMesh({LodLevel::Lod1, 0, 0})};
    r.cacheMeshesForTessellator(coarse, coarse.size());
    check(r.uploadedSectionCount() == 1, "Renderer cached initial LOD1 parent");
    std::vector<std::shared_ptr<LodSectionMesh>> fine = {makeDummyMesh({LodLevel::Lod0, 0, 0})};
    r.cacheMeshesForTessellator(fine, fine.size());
    check(r.uploadedSectionCount() == 1, "Inserting LOD0 child evicts overlapping LOD1 parent");
    std::vector<std::shared_ptr<LodSectionMesh>> coarseAgain = {makeDummyMesh({LodLevel::Lod1, 0, 0})};
    r.cacheMeshesForTessellator(coarseAgain, coarseAgain.size());
    check(r.uploadedSectionCount() == 1, "Inserting LOD1 parent evicts overlapping LOD0 child");
    r.clearSections();
    check(r.uploadedSectionCount() == 0, "clearSections purges all cached renderer sections");

    // 5. Camera-ray radial push displaces vertical cliff X/Z away from coplanar chunk borders.
    LodSectionData cliff;
    cliff.pos = {LodLevel::Lod0, 1, 0}; // x in [16..32), z in [0..16)
    cliff.at(0, 8).spans.push_back(
        FullDataPoint::make(128, 128, 128, 60, 20, BlockMaterialClass::OpaqueSolid, 0, 15));
    cliff.recomputeBounds();
    MeshBuildOptions mopts;
    mopts.enableSkirts = true;
    auto cliffMesh = std::make_shared<LodSectionMesh>(TerrainSimplifier::buildMesh(cliff, {}, mopts));
    std::vector<std::shared_ptr<LodSectionMesh>> cliffVec = {cliffMesh};
    r.cacheMeshesForTessellator(cliffVec, 1);

    static std::vector<float> sVertsX;
    sVertsX.clear();
    TessellatorFns fns{};
    fns.begin = [](void*, void*, int, int, int) {};
    fns.color = [](void*, float, float, float, float) {};
    fns.vertex = [](void*, float x, float, float) { sVertsX.push_back(x); };
    fns.renderMeshImmediately2 = [](void*, void*, void*, char*) {};

    RenderViewParams rv;
    rv.valid = true;
    rv.cameraPos = {0.0, 72.0, 8.0}; // Looking +X at west cliff wall at x=16
    rv.vanillaRenderDistance = 16.0f;
    rv.fogStart = 128.0f;
    rv.fogEnd = 256.0f;
    LodConfig rcfg;
    rcfg.enabled = true;
    rcfg.lodDepthBias = 0.09f;
    rcfg.lodRenderDistanceBlocks = 256;
    rcfg.maxQuadsPerFrame = 8000;
    RuntimeStats stats{};
    alignas(16) std::array<std::byte, 64> fakeScreenContext{};
    alignas(16) std::array<std::byte, 32> fakeShaderColor{};
    void* colorPtr = fakeShaderColor.data();
    std::memcpy(fakeScreenContext.data() + 0x30, &colorPtr, sizeof(colorPtr));
    int dummy = 0;
    r.renderViaTessellator(rv, rcfg, fakeScreenContext.data(), &dummy, &dummy, fns, stats);
    bool pushedPast16 = false;
    for (float rx : sVertsX) {
        if (rx > 16.01f && rx < 16.50f) { pushedPast16 = true; break; }
    }
    check(pushedPast16,
          "Camera-ray radial push separates vertical chunk-border walls from coplanar x=16 plane",
          "verts=" + std::to_string(sVertsX.size()));
}

void testV19NearestFirstAndBlankFill() {
    std::cout << "\n[15] v1.9.0 Nearest-First Radial Priority & Fill Blank Loaded Chunks\n";

    // 1. v2.0.2 defaults to fillBlankLoadedChunks=false (strictChunkSolidCheck handles blank chunks cleanly)
    //    and smooth capture budget=2, while persisting fillBlankLoadedChunks=true round-trips cleanly.
    const std::string tmpCfg = "/tmp/bedrock_lod_v19_cfg.json";
    LodConfig cOut;
    check(!cOut.fillBlankLoadedChunks && cOut.chunkCaptureBudgetPerTick == 2,
          "v2.0.2 defaults disable risky spawn fillBlankLoadedChunks and smooth capture budget=2");
    cOut.fillBlankLoadedChunks = true;
    cOut.saveToFile(tmpCfg);
    LodConfig cIn;
    cIn.loadFromFile(tmpCfg);
    std::filesystem::remove(tmpCfg);
    check(cIn.fillBlankLoadedChunks, "fillBlankLoadedChunks persists and reloads via config.json");

    // 2. fillBlankLoadedChunks=true renders LOD0 behind loaded chunks with deeper -Y offset.
    LodSectionData flat;
    flat.pos = {LodLevel::Lod0, 2, 0}; // x in [32..48), z in [0..16)
    for (int x = 0; x < kSectionCells; ++x) {
        for (int z = 0; z < kSectionCells; ++z) {
            flat.at(x, z).spans.push_back(
                FullDataPoint::make(104, 142, 74, 0, 64, BlockMaterialClass::OpaqueSolid, 0, 15));
        }
    }
    flat.recomputeBounds();
    auto flatMesh = std::make_shared<LodSectionMesh>(TerrainSimplifier::buildMesh(flat, {}, {}));
    LodRenderer r;
    std::vector<std::shared_ptr<LodSectionMesh>> vec = {flatMesh};
    r.cacheMeshesForTessellator(vec, 1);

    LoadedChunkGrid loaded;
    loaded.reset(2, 0);
    loaded.mark(2, 0);

    static std::vector<float> sYs;
    sYs.clear();
    TessellatorFns fns{};
    fns.begin = [](void*, void*, int, int, int) {};
    fns.color = [](void*, float, float, float, float) {};
    fns.vertex = [](void*, float, float y, float) { sYs.push_back(y); };
    fns.renderMeshImmediately2 = [](void*, void*, void*, char*) {};

    alignas(16) std::array<std::byte, 64> fakeSc{};
    alignas(16) std::array<std::byte, 32> fakeCol{};
    void* colPtr = fakeCol.data();
    std::memcpy(fakeSc.data() + 0x30, &colPtr, sizeof(colPtr));

    RenderViewParams rv;
    rv.valid = true;
    rv.cameraPos = {0.0, 80.0, 8.0}; // Above terrain (64) looking at chunk (2,0)
    rv.vanillaRenderDistance = 128.0f;
    rv.fogStart = 256.0f;
    rv.fogEnd = 512.0f;

    LodConfig rCfg;
    rCfg.enabled = true;
    rCfg.fillBlankLoadedChunks = true;
    rCfg.lodDepthBias = 0.09f;
    rCfg.lodRenderDistanceBlocks = 256;
    int fakeMat = 1;
    RuntimeStats rs{};
    r.renderViaTessellator(rv, rCfg, fakeSc.data(), &fakeMat, &fakeMat, fns, rs, nullptr, &loaded);
    const bool drewOverlay = !sYs.empty() && rs.submittedOpaqueTriangles > 0;
    const float expectedTopRel = 64.0f - 80.0f; // -16.0
    bool pushedDeeper = false;
    if (!sYs.empty()) pushedDeeper = (sYs[0] < expectedTopRel - 0.30f);
    check(drewOverlay && pushedDeeper,
          "fillBlankLoadedChunks draws LOD0 behind loaded chunk with extra anti-Z-fighting offset",
          "verts=" + std::to_string(sYs.size()) + " y0=" + (sYs.empty() ? "none" : std::to_string(sYs[0])));

    // 3. Nearest-first ring priority: first drained meshes from LodManager are LOD0 before LOD1..LOD4.
    LodConfig mCfg;
    mCfg.lodRenderDistanceBlocks = 512;
    mCfg.lod0MaxDistance = 128;
    mCfg.lod1MaxDistance = 224;
    mCfg.lod2MaxDistance = 320;
    mCfg.lod3MaxDistance = 416;
    mCfg.enableDistantWorldGen = true;
    mCfg.dynamicQualityScaling = false;
    mCfg.workerThreads = 1; // deterministic build order
    LodManager mgr(mCfg);
    mgr.setWorldSeed(12345LL, 1);
    mgr.update({0.0, 80.0, 0.0}, 64.0f, 16.0f);
    mgr.start();
    std::vector<std::shared_ptr<LodSectionMesh>> firstBatch;
    for (int i = 0; i < 40 && firstBatch.size() < 8; ++i) {
        auto b = mgr.drainCompletedMeshes(8 - firstBatch.size());
        for (auto& m : b) firstBatch.push_back(std::move(m));
        if (firstBatch.size() < 8) std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    mgr.stop();
    bool allLod0AndNear = !firstBatch.empty();
    for (const auto& m : firstBatch) {
        const double d = std::hypot(m->pos.worldCenterX(), m->pos.worldCenterZ());
        if (m->pos.level != LodLevel::Lod0 || d > 128.0) allLod0AndNear = false;
    }
    check(allLod0AndNear,
          "LodManager prioritizes nearest LOD0 ring before any distant LOD1..LOD4 sections",
          "firstBatch=" + std::to_string(firstBatch.size()));
}

void testV20VisualsAndHorizon() {
    std::cout << "\n[16] v2.0.0 Biome-Tinted Capture, Micro-Texture Sub-Tiling, Vibrance & Faster Horizon\n";

    // 1. Config defaults & JSON round-trip
    LodConfig dOut;
    check(dOut.enableMicroTexture &&
          std::fabs(dOut.colorVibrance - 1.14f) < 1e-4f &&
          dOut.maxUploadsPerFrame == 14 &&
          dOut.maxQuadsPerFrame == 24000 &&
          dOut.workerThreads == 0,
          "v2.0.2 defaults enable micro-texture, vibrance=1.14, uploads=14, quads=24000, auto workers");

    const std::string tmpCfg = "/tmp/bedrock_lod_v20_cfg.json";
    dOut.enableMicroTexture = false;
    dOut.colorVibrance = 1.28f;
    dOut.saveToFile(tmpCfg);
    LodConfig dIn;
    dIn.loadFromFile(tmpCfg);
    std::filesystem::remove(tmpCfg);
    check(!dIn.enableMicroTexture && std::fabs(dIn.colorVibrance - 1.28f) < 1e-4f,
          "v2.0.0 enableMicroTexture and colorVibrance persist and reload cleanly");

    // 2. Biome-matched tinting replaces untinted placeholder flag on captured grass/water.
    WorldGenLod wg(777777LL, 1);
    LodSectionData captured;
    captured.pos = {LodLevel::Lod0, 0, 0};
    captured.isGenerated = false;
    for (int x = 0; x < kSectionCells; ++x) {
        for (int z = 0; z < kSectionCells; ++z) {
            captured.at(x, z).spans.push_back(
                FullDataPoint::make(126, 174, 70, 0, 68, BlockMaterialClass::OpaqueSolid, 0, 15,
                                    static_cast<uint8_t>(kDataFlagGrassSide | kDataFlagNeedsBiomeTint)));
        }
    }
    captured.recomputeBounds();
    wg.tintCapturedSection(captured);
    const auto* sp = captured.at(8, 8).topOpaque();
    check(sp && (sp->flags() & kDataFlagNeedsBiomeTint) == 0 && (sp->flags() & kDataFlagGrassSide) != 0,
          "tintCapturedSection applies biome colormap tint and clears kDataFlagNeedsBiomeTint");

    // 3. Watertight per-quad micro-texture adds deterministic grain variation without T-junction splits.
    LodSectionData varied;
    varied.pos = {LodLevel::Lod0, 2, 0};
    for (int x = 0; x < kSectionCells; ++x) {
        for (int z = 0; z < kSectionCells; ++z) {
            const uint8_t shade = static_cast<uint8_t>(((x + z) & 1) ? 132 : 134);
            varied.at(x, z).spans.push_back(
                FullDataPoint::make(shade, 178, 70, 0, 64, BlockMaterialClass::OpaqueSolid, 0, 15));
        }
    }
    varied.recomputeBounds();
    auto variedMesh = std::make_shared<LodSectionMesh>(TerrainSimplifier::buildMesh(varied, {}, {}));
    LodRenderer r;
    std::vector<std::shared_ptr<LodSectionMesh>> vec = {variedMesh};
    r.cacheMeshesForTessellator(vec, 1);

    static int sColorCalls = 0;
    static std::vector<float> sReds;
    sColorCalls = 0;
    sReds.clear();
    TessellatorFns fns{};
    fns.begin = [](void*, void*, int, int, int) {};
    fns.color = [](void*, float red, float, float, float) { ++sColorCalls; sReds.push_back(red); };
    fns.vertex = [](void*, float, float, float) {};
    fns.renderMeshImmediately2 = [](void*, void*, void*, char*) {};

    alignas(16) std::array<std::byte, 64> fakeSc{};
    alignas(16) std::array<std::byte, 32> fakeCol{};
    void* colPtr = fakeCol.data();
    std::memcpy(fakeSc.data() + 0x30, &colPtr, sizeof(colPtr));

    RenderViewParams rv;
    rv.valid = true;
    rv.cameraPos = {0.0, 80.0, 8.0};
    rv.vanillaRenderDistance = 16.0f;
    rv.fogStart = 400.0f;
    rv.fogEnd = 640.0f;
    rv.skyBrightness = 1.0f;

    LodConfig texOn;
    texOn.enableMicroTexture = true;
    texOn.colorVibrance = 1.14f;
    texOn.lodRenderDistanceBlocks = 512;
    int fakeMat = 1;
    RuntimeStats rsOn{};
    r.renderViaTessellator(rv, texOn, fakeSc.data(), &fakeMat, &fakeMat, fns, rsOn);
    const int microQuads = sColorCalls;
    bool hasColorVariation = false;
    bool noBlownOutWhite = true;
    for (float rvVal : sReds) {
        if (std::fabs(rvVal - sReds.front()) > 0.005f) hasColorVariation = true;
        if (rvVal >= 0.999f) noBlownOutWhite = false;
    }

    sColorCalls = 0;
    LodConfig texOff = texOn;
    texOff.enableMicroTexture = false;
    RuntimeStats rsOff{};
    r.renderViaTessellator(rv, texOff, fakeSc.data(), &fakeMat, &fakeMat, fns, rsOff);
    check(microQuads == sColorCalls && microQuads > 0 && hasColorVariation && noBlownOutWhite,
          "Watertight micro-texture adds deterministic grain without T-junction splits or white blowout",
          "quads=" + std::to_string(microQuads));

    // 4. classifyBedrockBlockName tags grass_block & water with kDataFlagNeedsBiomeTint.
    const auto grassCls = classifyBedrockBlockName("minecraft:grass_block");
    const auto waterCls = classifyBedrockBlockName("minecraft:water");
    check((grassCls.flags & kDataFlagNeedsBiomeTint) != 0 &&
          (waterCls.flags & kDataFlagNeedsBiomeTint) != 0,
          "classifyBedrockBlockName flags grass_block and water for live biome tinting");
}

void testMc12671BlockAndProfileSupport() {
    std::cout << "[17] MC 1.26.71 (26.71 Deep Freeze & Spring to Life) Clutter, Blocks & Profile\n";

    // 1. Modern surface clutter (1.21.50 - 1.26.71) must NOT generate solid gray blocks over grass/sand.
    const bool clutterFiltered =
        isNonTerrainClutterName("minecraft:leaf_litter") &&
        isNonTerrainClutterName("minecraft:wildflowers") &&
        isNonTerrainClutterName("minecraft:short_dry_grass") &&
        isNonTerrainClutterName("minecraft:tall_dry_grass") &&
        isNonTerrainClutterName("minecraft:bush") &&
        isNonTerrainClutterName("minecraft:firefly_bush") &&
        isNonTerrainClutterName("minecraft:cactus_flower") &&
        isNonTerrainClutterName("minecraft:pale_hanging_moss") &&
        isNonTerrainClutterName("minecraft:open_eyeblossom") &&
        isNonTerrainClutterName("minecraft:icicle") &&
        isNonTerrainClutterName("minecraft:ice_crystal");
    check(clutterFiltered, "MC 1.26.71 surface & Deep Freeze clutter blocks are skipped cleanly");

    // 2. Deep Freeze (26.70/26.71) + Pale Garden solid terrain blocks resolve crisp distinct palettes.
    const auto brittleIce = classifyBedrockBlockName("minecraft:brittle_ice");
    const auto calcite    = classifyBedrockBlockName("minecraft:calcite_bricks");
    const auto paleOak    = classifyBedrockBlockName("minecraft:pale_oak_planks");
    const auto paleMoss   = classifyBedrockBlockName("minecraft:pale_moss_block");
    const auto resin      = classifyBedrockBlockName("minecraft:resin_bricks");
    check(brittleIce.b > brittleIce.r && (brittleIce.flags & kDataFlagSnowCliff) != 0 &&
          calcite.r >= 220 &&
          paleOak.r >= 205 &&
          (paleMoss.flags & kDataFlagGrassSide) != 0 &&
          resin.r > 200 && resin.b < 80,
          "Deep Freeze (26.70/26.71) and Pale Garden blocks map to distinct colors");

    // 3. Default hook profile explicitly targets 1.26.71 / 26.71 arm64.
    const auto prof = BedrockHooks::defaultProfile();
    check(prof.verified && prof.minecraftVersion.find("1.26.71") != std::string::npos,
          "BedrockHooks::defaultProfile targets verified 1.26.71 / 26.71 arm64 signatures");
}

void test3lrCanopyHillshadeAndSnowSide() {
    std::cout << "[18] LLLayerRidge-Style Floating 3D Tree Canopies, Sun Hillshading & Snowy Side Grass\n";

    // 1. Multi-span floating Foliage canopy over solid forest floor emits Down underside + Top + bounded Side faces.
    LodSectionData sec;
    sec.pos = {LodLevel::Lod0, 0, 0};
    for (int x = 0; x < kSectionCells; ++x) {
        for (int z = 0; z < kSectionCells; ++z) {
            auto& col = sec.at(x, z);
            if (x >= 4 && x <= 7 && z >= 4 && z <= 7) {
                col.spans.push_back(FullDataPoint::make(84, 152, 48, 67, 4,
                                                        BlockMaterialClass::Foliage, 0, 15, kDataFlagFoliage));
            }
            col.spans.push_back(FullDataPoint::make(120, 168, 64, 0, 64,
                                                    BlockMaterialClass::OpaqueSolid, 0, 12, kDataFlagGrassSide));
        }
    }
    sec.recomputeBounds();
    const auto mesh = TerrainSimplifier::buildMesh(sec, {}, {});
    bool hasCanopyTop = false, hasCanopyUnderside = false, hasShortSideOnly = false;
    for (const auto& v : mesh.opaqueVertices) {
        const auto dir = static_cast<FaceDir>(v.flagsAndNormal & kVertNormalMask);
        if (dir == FaceDir::Up && v.y == 71) hasCanopyTop = true;
        if (dir == FaceDir::Down && v.y == 67) hasCanopyUnderside = true;
        if (dir == FaceDir::North && v.y == 67) hasShortSideOnly = true;
    }
    check(hasCanopyTop && hasCanopyUnderside && hasShortSideOnly,
          "Floating 3D foliage canopy preserves top, underside, and forest-floor separation");

    // 2. Snowy side cap (1-block snow drop) & directional hillshading contrast on sloped ridge.
    LodSectionData ridge;
    ridge.pos = {LodLevel::Lod0, 1, 0};
    for (int x = 0; x < kSectionCells; ++x) {
        for (int z = 0; z < kSectionCells; ++z) {
            const int h = (x == 8) ? 79 : ((x < 8) ? (64 + x * 2) : (64 + (15 - x) * 2));
            const uint8_t fl = (h >= 78) ? kDataFlagSnowCliff : kDataFlagGrassSide;
            const uint8_t cr = (h >= 78) ? 236 : 124;
            const uint8_t cg = (h >= 78) ? 240 : 172;
            const uint8_t cb = (h >= 78) ? 248 : 68;
            ridge.at(x, z).spans.push_back(FullDataPoint::make(cr, cg, cb, 0, h,
                                                               BlockMaterialClass::OpaqueSolid, 0, 15, fl));
        }
    }
    ridge.recomputeBounds();
    const auto ridgeMesh = TerrainSimplifier::buildMesh(ridge, {}, {});
    uint8_t eastSlopeR = 0, westSlopeR = 255;
    bool foundSnowSide = false;
    for (const auto& v : ridgeMesh.opaqueVertices) {
        const auto dir = static_cast<FaceDir>(v.flagsAndNormal & kVertNormalMask);
        if (dir == FaceDir::Up && v.x == 4) eastSlopeR = std::max(eastSlopeR, v.r);
        if (dir == FaceDir::Up && v.x == 12) westSlopeR = std::min(westSlopeR, v.r);
        if (dir >= FaceDir::North && v.r >= 220 && v.b >= 230) foundSnowSide = true;
    }
    check(westSlopeR > eastSlopeR && foundSnowSide,
          "Sun-lit hillshading distinguishes opposite slopes and preserves crisp snowy side caps");
}

void testV202GreyCubeWaterBudgetAndStitching() {
    std::cout << "\n[19] v2.0.2 Anti-Grey-Cube, Independent Water Budget & Border Stitching\n";

    // 1. Empty/invalid block names map to Air (never grey solid cube).
    check(classifyBedrockBlockName("").material == BlockMaterialClass::Air &&
          isNonTerrainClutterName(""),
          "Empty/unreadable block name resolves safely to Air instead of solid grey cube");

    // 2. Independent water budget ensures water renders even when opaque queue hits cap.
    LodRenderer r;
    std::vector<std::shared_ptr<LodSectionMesh>> meshes;
    for (int sx = 2; sx <= 16; ++sx) {
        LodSectionData sec;
        sec.pos = {LodLevel::Lod0, sx, 0};
        sec.hasWater = true;
        for (int x = 0; x < kSectionCells; ++x) {
            for (int z = 0; z < kSectionCells; ++z) {
                const int h = 54 + ((x + z) & 1); // noisy bed emits ~256 opaque quads per chunk
                sec.at(x, z).spans.push_back(
                    FullDataPoint::make(54, 148, 232, 62, 1, BlockMaterialClass::Water, 0, 15));
                sec.at(x, z).spans.push_back(
                    FullDataPoint::make(120, 124, 120, -64, h + 64, BlockMaterialClass::OpaqueSolid, 0, 10));
            }
        }
        sec.recomputeBounds();
        MeshBuildOptions mopts;
        mopts.enableGreedyMeshing = false;
        meshes.push_back(std::make_shared<LodSectionMesh>(TerrainSimplifier::buildMesh(sec, {}, mopts)));
    }
    r.cacheMeshesForTessellator(meshes, meshes.size());

    TessellatorFns fns{};
    fns.begin = [](void*, void*, int, int, int) {};
    fns.color = [](void*, float, float, float, float) {};
    fns.vertex = [](void*, float, float, float) {};
    fns.renderMeshImmediately2 = [](void*, void*, void*, char*) {};

    alignas(16) std::array<std::byte, 64> fakeSc{};
    alignas(16) std::array<std::byte, 32> fakeCol{};
    void* colPtr = fakeCol.data();
    std::memcpy(fakeSc.data() + 0x30, &colPtr, sizeof(colPtr));

    RenderViewParams rv;
    rv.valid = true;
    rv.cameraPos = {0.0, 90.0, 8.0};
    rv.vanillaRenderDistance = 16.0f;
    rv.fogStart = 400.0f;
    rv.fogEnd = 640.0f;
    rv.skyBrightness = 0.8f;

    LodConfig wCfg;
    wCfg.enableWaterPass = true;
    wCfg.maxQuadsPerFrame = 2000; // tight budget: opaque = 1600, water >= 400 reserved
    wCfg.lodRenderDistanceBlocks = 512;
    int dummy = 1;
    RuntimeStats stats{};
    r.renderViaTessellator(rv, wCfg, fakeSc.data(), &dummy, &dummy, fns, stats);
    check(stats.submittedOpaqueTriangles == 3200 && stats.submittedWaterTriangles > 0,
          "Protected water budget renders ocean even when opaque queue hits its 80% cap",
          "opaqueTris=" + std::to_string(stats.submittedOpaqueTriangles) +
          " waterTris=" + std::to_string(stats.submittedWaterTriangles));

    // 3. Zero +1 anchor bias: recording real chunk matching worldgen must yield ~0 height shift & smooth border match.
    WorldGenLod wg(555555LL, 1);
    auto genChunk = wg.generateSection({LodLevel::Lod0, 10, 10}, 1, false);
    LodSectionData exactReal;
    exactReal.pos = genChunk.pos;
    exactReal.isGenerated = false;
    for (int x = 0; x < kSectionCells; ++x) {
        for (int z = 0; z < kSectionCells; ++z) {
            const auto* op = genChunk.at(x, z).topOpaque();
            if (op) {
                exactReal.at(x, z).spans.push_back(
                    FullDataPoint::make(op->r(), op->g(), op->b(), op->minY(), op->height(),
                                        BlockMaterialClass::OpaqueSolid, 0, 15));
            }
        }
    }
    exactReal.recomputeBounds();
    wg.recordRealAnchor(exactReal);
    auto stitched = wg.generateSection({LodLevel::Lod0, 11, 10}, 1, true);
    auto refUnanchored = wg.generateSection({LodLevel::Lod0, 11, 10}, 1, false);
    int maxDiff = 0;
    for (int i = 0; i < kSectionCells * kSectionCells; ++i) {
        const auto* a = stitched.columns[i].topOpaque();
        const auto* b = refUnanchored.columns[i].topOpaque();
        if (a && b) maxDiff = std::max(maxDiff, std::abs(a->maxY() - b->maxY()));
    }
    check(maxDiff == 0,
          "RealBorderAnchor has zero +1 block seam bias against matching terrain",
          "maxDiff=" + std::to_string(maxDiff));

    // 4. sampleNeighborBorders aligns exact ground opaque height even inside forested sections (no leaf height leak).
    auto northGen = wg.generateSection({LodLevel::Lod0, 20, 19}, 1, true);
    std::array<int16_t, kSectionCells> nbOpaque{};
    std::array<int16_t, kSectionCells> nbWater{};
    wg.sampleNeighborBorders({LodLevel::Lod0, 20, 20},
                             true, false, false, false,
                             nbOpaque.data(), nbWater.data(),
                             nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
    int borderMismatch = 0;
    for (int x = 0; x < kSectionCells; ++x) {
        const int actualEdge = northGen.at(x, kSectionCells - 1).topOpaqueY();
        if (nbOpaque[x] != actualEdge) {
            borderMismatch = std::max(borderMismatch, std::abs(nbOpaque[x] - actualEdge));
        }
    }
    check(borderMismatch == 0,
          "sampleNeighborBorders matches neighbor opaque ground height with zero foliage-height leak",
          "mismatch=" + std::to_string(borderMismatch));
}

} // namespace

int main() {
    std::cout << "=== BedrockLOD Standalone Unit Test & Benchmark Suite ===\n";
    testVertexAndDataPacking();
    testGreedyMeshingAndSkirts();
    testHierarchicalDownsamplingAndWater();
    testCodecAndLruCache();
    testFrustumCulling();
    testLodManagerAsyncAndHysteresis();
    testRenderDragonTessellatorAndBlocks();
    testConfigRoundTrip();
    testLevelDatAndWorldGen();
    testSeedScannerAndCracker();
    testV15VisualAndPerfUpgrades();
    testV16AntiZFightingAndDetail();
    testV17Upgrades();
    testV18SeamlessAndDisjoint();
    testV19NearestFirstAndBlankFill();
    testV20VisualsAndHorizon();
    testMc12671BlockAndProfileSupport();
    test3lrCanopyHillshadeAndSnowSide();
    testV202GreyCubeWaterBudgetAndStitching();
    std::cout << "=== Results: " << gPassed << " passed, " << gFailed << " failed ===\n";
    return (gFailed == 0) ? 0 : 1;
}
