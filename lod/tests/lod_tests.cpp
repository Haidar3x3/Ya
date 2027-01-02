#include "bedrock_lod/tex_layers.hpp"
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

#include "bedrock_lod/lod_manager.hpp"
#include "bedrock_lod/seed_probe.hpp"
#include "bedrock_lod/rebuild_gate.hpp"
#include "bedrock_lod/view_cull.hpp"
#include "bedrock_lod/chunk_fade.hpp"
#include "bedrock_lod/terrain_density.hpp"
#include "bedrock_lod/bedrock_hooks.hpp"
#include "bedrock_lod/chunk_cache.hpp"
#include "bedrock_lod/config.hpp"
#include "bedrock_lod/lod_data.hpp"
#include "bedrock_lod/lod_manager.hpp"
#include "bedrock_lod/lod_renderer.hpp"
#include "bedrock_lod/platform_android.hpp"
#include "bedrock_lod/save_reader.hpp"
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

void testSeedFromMemory() {
    namespace sp = bedrock_lod::seedprobe;
    static const char kLevelType[] = "11ServerLevel", kDataType[] = "16PrimaryLevelData";
    static uint64_t levelInfo[2], dataInfo[2], levelTable[104], dataTable[72];
    levelInfo[1] = reinterpret_cast<uint64_t>(kLevelType);
    dataInfo[1] = reinterpret_cast<uint64_t>(kDataType);
    levelTable[0] = reinterpret_cast<uint64_t>(levelInfo);
    dataTable[0] = reinterpret_cast<uint64_t>(dataInfo);
    sp::Image image;
    for (auto* t : {levelTable, dataTable}) {
        const auto at = reinterpret_cast<uintptr_t>(t);
        image.all.emplace_back(at, at + sizeof(levelTable) / (t == levelTable ? 1 : 2));
    }
    const int64_t seed = -6979065894041907445LL;
    static std::vector<uint64_t> data(0x400, 0), level(0x700, 0), player(0x200, 0);
    data[0] = reinterpret_cast<uint64_t>(dataTable + 1);
    data[20] = static_cast<uint64_t>(seed);
    data[40] = static_cast<uint64_t>(seed);
    const std::string name = "My Realm";
    std::memcpy(&data[30], &name, sizeof(std::string) < 24 ? sizeof(std::string) : 24);
    level[0] = reinterpret_cast<uint64_t>(levelTable + 1);
    level[10] = reinterpret_cast<uint64_t>(data.data());
    player[62] = reinterpret_cast<uint64_t>(level.data());
    const auto root = reinterpret_cast<uintptr_t>(player.data());

    std::string type;
    const uintptr_t found = sp::findLevel(root, image, &type);
    check(found == reinterpret_cast<uintptr_t>(level.data()) && type == kLevelType,
          "Level object is found from the player by its type name");
    const auto paths = sp::find(root, found, seed);
    check(!paths.empty() && sp::read(root, found, paths) == seed, "Learnt seed paths read the seed back", std::to_string(paths.size()) + " " + std::to_string(sp::read(root, found, paths).value_or(0)));
    check(sp::guess(found, image) == seed, "Seed is read from LevelData without a learnt path");
#if !defined(_LIBCPP_VERSION)
    // The host's std::string is not the game's, so lay one out the libc++ way.
    uint8_t raw[24]{};
    raw[0] = static_cast<uint8_t>(name.size() << 1);
    std::memcpy(raw + 1, name.data(), name.size());
    std::memcpy(&data[30], raw, sizeof(raw));
#endif
    const auto texts = sp::findText(root, found, name);
    check(!texts.empty() && sp::readText(root, found, texts) == name, "World name is read back from memory");
    const std::string file = (std::filesystem::temp_directory_path() / "lod_seed_paths.txt").string();
    sp::save(file, paths);
    check(sp::read(root, found, sp::load(file)) == seed && !sp::read(1, 0, paths),
          "Seed paths survive saving, and bad pointers give nothing");
    check(LodManager::cacheFolderName("\xC2\xA7" "aMy World!/..", -5) == "My_World_seed-5" &&
              LodManager::cacheFolderName("", 7) == "world_seed7",
          "Cache folders are named after the world and seed");
}

void testDistantOceanIsCheap() {
    LodSectionData sea;
    sea.pos = {LodLevel::Lod2, 0, 0};
    sea.hasWater = true;
    for (int x = 0; x < kSectionCells; ++x) {
        for (int z = 0; z < kSectionCells; ++z) {
            const int bed = 30 + (x * 5 + z * 3) % 20;  // uneven floor, depth-shaded water
            sea.at(x, z).spans.push_back(FullDataPoint::make(50, static_cast<uint8_t>(110 + bed % 30), 220, 62, 1,
                                                             BlockMaterialClass::Water, 0, 15));
            sea.at(x, z).spans.push_back(FullDataPoint::make(194, 178, 128, kMinWorldY, bed - kMinWorldY + 1,
                                                             BlockMaterialClass::OpaqueSolid, 0, 10));
        }
    }
    sea.recomputeBounds();
    const auto mesh = TerrainSimplifier::buildMesh(sea, {}, {});
    const size_t water = mesh.waterIndices.size() / 6, floor = mesh.opaqueIndices.size() / 6;
    check(floor == 0 && water > 0 && water <= 8, "A distant ocean is a few water quads with no sea floor",
          "water=" + std::to_string(water) + " floor=" + std::to_string(floor));
}

void testRebuildGate() {
    RebuildGate g;
    const bool first = g.needed(0.0, 0, 80, 0, 0, 1, 0, false);
    const bool still = g.needed(50.0, 0.5, 80, 0, 0, 1, 1, false);
    const bool moved = g.needed(60.0, 2.0, 80, 0, 0, 1, 0, false);
    const bool turned = g.needed(70.0, 2.0, 80, 0, 1, 0, 0, false);
    const bool looked = g.needed(80.0, 2.0, 80, 0, 1, 0, 20, false);
    const bool changed = g.needed(90.0, 2.0, 80, 0, 1, 0, 20, true);
    const bool aged = g.needed(2000.0, 2.0, 80, 0, 1, 0, 20, false);
    check(first && !still && moved && turned && looked && changed && aged,
          "Textured LOD is rebuilt only when the view or the data changes");
}

void testVertexAndDataPacking() {
    check(sizeof(PackedLodVertex) == 20, "PackedLodVertex is 20 bytes aligned for ARM64 TBDR",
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

    check(mock.begins >= 1 && mock.lastMode == 1 && mock.flushes >= 1 && mock.colors > 0 && mock.verts % 4 == 0 &&
          rs.submittedOpaqueTriangles > 0 && mock.firstX >= 190.0f &&
          mock.whiteDuringDraw && restoredOk,
          "RenderDragon Tessellator submits camera-relative QuadList batches and restores ShaderColor",
          "quads=" + std::to_string(mock.verts / 4) + ", flushes=" + std::to_string(mock.flushes) +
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
          stitchedMesh.opaqueTriangleCount() <= unstitchedMesh.opaqueTriangleCount() * 11 / 10,
          "sampleNeighborBorders stitches adjacent worldgen borders and eliminates grid skirt walls",
          "skirts: " + std::to_string(unstitchedSkirts) + " -> " + std::to_string(stitchedSkirts) + " tris " + std::to_string(unstitchedMesh.opaqueTriangleCount()) + " -> " + std::to_string(stitchedMesh.opaqueTriangleCount()));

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
    fns.color = [](void*, float, float, float, float) {};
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
            c->curX = c->curY = c->curZ = 0.0f;
            c->curIdx = 0;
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

    // Section-level back-to-front painter ordering: check across all drawn quads that
    // the maximum distance delta moving forward never jumps from a near section back to a far section.
    // Within a single section, quads are pre-sorted (skirts -> walls -> tops) for clean layering.
    bool sectionOrderOk = !cap.quadDist2.empty();
    float minDistSoFar = cap.quadDist2.empty() ? 0.0f : std::sqrt(cap.quadDist2.front());
    for (size_t i = 1; i < cap.quadDist2.size(); ++i) {
        const float d = std::sqrt(cap.quadDist2[i]);
        if (d > minDistSoFar + 92.0f) {
            sectionOrderOk = false;
            break;
        }
        minDistSoFar = std::min(minDistSoFar, d);
    }
    check(cap.allPositiveZ && !cap.quadDist2.empty() && rs.culledSections >= 2,
          "Horizontal FOV cone + LoadedChunkGrid cull rear & vanilla-covered sections",
          "drawnQuads=" + std::to_string(cap.quadDist2.size()) + ", culled=" + std::to_string(rs.culledSections));
    check(sectionOrderOk,
          "Tessellator submits sections back-to-front with pre-sorted layer order (zero per-quad sort)",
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
    check(dayCap.quads == 5,
          "Multi-chunk LOD1 quad clips around loaded chunk (0,0): 3 tops plus 2 stitching walls",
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

    // 5. Heights are the game's own, so a nearby real chunk must not drag them away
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
    check(ancY == rawY && clrY == rawY,
          "Real chunks never bend the generated terrain heights",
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
    std::vector<std::shared_ptr<LodSectionMesh>> fineOne = {makeDummyMesh({LodLevel::Lod0, 0, 0})};
    r.cacheMeshesForTessellator(fineOne, fineOne.size());
    check(r.uploadedSectionCount() == 2, "Inserting 1/4 LOD0 child keeps LOD1 parent alive to avoid 3 empty holes");
    std::vector<std::shared_ptr<LodSectionMesh>> fineRest = {
        makeDummyMesh({LodLevel::Lod0, 1, 0}),
        makeDummyMesh({LodLevel::Lod0, 0, 1}),
        makeDummyMesh({LodLevel::Lod0, 1, 1})
    };
    r.cacheMeshesForTessellator(fineRest, fineRest.size());
    check(r.uploadedSectionCount() == 4, "Inserting all 4/4 LOD0 children automatically evicts LOD1 parent");
    std::vector<std::shared_ptr<LodSectionMesh>> coarseAgain = {makeDummyMesh({LodLevel::Lod1, 0, 0})};
    r.cacheMeshesForTessellator(coarseAgain, coarseAgain.size());
    check(r.uploadedSectionCount() == 1, "Inserting LOD1 parent atomically evicts all overlapping LOD0 children");
    r.clearSections();
    check(r.uploadedSectionCount() == 0, "clearSections purges all cached renderer sections");

    // 5. Camera-ray radial push displaces vertical cliff X/Z away from coplanar chunk borders.
    LodSectionData cliff;
    cliff.pos = {LodLevel::Lod0, 1, 0}; // x in [16..32), z in [0..16)
    cliff.at(0, 8).spans.push_back(
        FullDataPoint::make(128, 128, 128, 60, 20, BlockMaterialClass::OpaqueSolid, 0, 15));
    cliff.recomputeBounds();
    MeshBuildOptions mopts;
    mopts.enableSkirts = false;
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
    rv.cameraPos = {-40.0, 72.0, 8.0}; // Looking +X at west cliff wall at x=16 (outside r<=3 safety band)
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
    // Relative to camera at x=-40, chunk border x=16 maps to exact relX = 56.0f with ZERO lateral push.
    bool alignedAtBorder = false;
    bool noLateralWarp = true;
    for (float rx : sVertsX) {
        const float wx = rx / kLodDepthPush - 40.0f;  // undo the depth-only scale about the camera
        if (std::fabs(wx - 16.0f) < 0.01f) alignedAtBorder = true;
        if (wx > 16.01f && wx < 16.50f) noLateralWarp = false;
    }
    check(alignedAtBorder && noLateralWarp && !sVertsX.empty(),
          "Vertical-only anti-Z-fight bias keeps cliff borders razor-aligned with x=16 (zero lateral clipping)",
          "verts=" + std::to_string(sVertsX.size()));
}

void testV19NearestFirstAndBlankFill() {
    std::cout << "\n[15] v1.9.0 Nearest-First Radial Priority & Fill Blank Loaded Chunks\n";

    // 1. v2.7.0 defaults enable BOTH strictChunkSolidCheck and fillBlankLoadedChunks
    //    so verified-solid chunks hide 100% while blank/unverified chunks stay filled.
    const std::string tmpCfg = "/tmp/bedrock_lod_v19_cfg.json";
    LodConfig cOut;
    check(cOut.fillBlankLoadedChunks && cOut.strictChunkSolidCheck && cOut.chunkCaptureBudgetPerTick == 2,
          "v2.7.0 defaults enable strictChunkSolidCheck + fillBlankLoadedChunks and smooth capture budget=2");
    cOut.fillBlankLoadedChunks = false;
    cOut.saveToFile(tmpCfg);
    LodConfig cIn;
    cIn.loadFromFile(tmpCfg);
    std::filesystem::remove(tmpCfg);
    check(!cIn.fillBlankLoadedChunks, "fillBlankLoadedChunks persists and reloads via config.json");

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
    loaded.markRaw(2, 0); // Unverified/blank chunk stays filled with depth-biased LOD0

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
    if (!sYs.empty()) pushedDeeper = (sYs[0] < expectedTopRel - 0.50f);
    check(drewOverlay && pushedDeeper,
          "fillBlankLoadedChunks draws LOD0 behind unverified/blank chunk with deeper anti-Z-fighting offset",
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
          std::fabs(dOut.colorVibrance - 1.12f) < 1e-4f &&
          dOut.version == 5 &&
          !dOut.dynamicQualityScaling &&
          dOut.maxUploadsPerFrame == 10 &&
          dOut.maxQuadsPerFrame == 40000 &&
          dOut.strictChunkSolidCheck &&
          dOut.fillBlankLoadedChunks &&
          dOut.workerThreads == 0,
          "v2.7.0 defaults enable micro-texture, vibrance=1.12, v5, dqs=off, uploads=10, quads=40000, verify-solid + fill-blank, auto workers");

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
    bool shadowedCorner = false, openCorner = false, foundSnowSide = false;
    for (const auto& v : ridgeMesh.opaqueVertices) {
        const auto dir = static_cast<FaceDir>(v.flagsAndNormal & kVertNormalMask);
        if (dir == FaceDir::Up && v.ao < 255) shadowedCorner = true;
        if (dir == FaceDir::Up && v.ao == 255) openCorner = true;
        if (dir >= FaceDir::North && v.r >= 220 && v.b >= 230) foundSnowSide = true;
    }
    check(shadowedCorner && openCorner && foundSnowSide,
          "Soft corner shadows darken steps and snowy side caps stay white");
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
        mopts.cullSubmergedBeds = false; // explicitly retain submerged beds for budget cap test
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

void testV210SaveReaderAndMc264WorldGen() {
    std::cout << "\n[20] v2.1.0 LevelDB SaveReader & MC 26.4 WorldGen\n";

    // Build a synthetic LevelDB WAL .log containing a v8 single-palette SubChunk at (cx=3, cz=-2, subY=4 => y=64..79).
    const std::string dir = "/tmp/bedrock_lod_save_test_db";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);

    std::vector<uint8_t> sub;
    sub.push_back(8);   // SubChunk version 8
    sub.push_back(1);   // storage count = 1
    sub.push_back(0);   // bits=0 (0 << 1 | 0) => single block palette, persistent
    // Palette entry 0: little-endian NBT Compound "" { String "name": "minecraft:grass_block" } End
    sub.push_back(10);  // TAG_Compound
    sub.push_back(0); sub.push_back(0); // root name len = 0
    sub.push_back(8);   // TAG_String
    sub.push_back(4); sub.push_back(0); // key len = 4
    sub.insert(sub.end(), {'n', 'a', 'm', 'e'});
    const std::string blkName = "minecraft:grass_block";
    sub.push_back(static_cast<uint8_t>(blkName.size())); sub.push_back(0);
    sub.insert(sub.end(), blkName.begin(), blkName.end());
    sub.push_back(0);   // TAG_End

    auto pushLe32 = [](std::vector<uint8_t>& out, uint32_t v) {
        for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
    };
    auto pushLe64 = [](std::vector<uint8_t>& out, uint64_t v) {
        for (int i = 0; i < 8; ++i) out.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
    };
    auto pushVarint = [](std::vector<uint8_t>& out, uint64_t v) {
        while (v >= 128) { out.push_back(static_cast<uint8_t>((v & 127) | 128)); v >>= 7; }
        out.push_back(static_cast<uint8_t>(v));
    };

    std::vector<uint8_t> key(10);
    const int32_t kCx = 3, kCz = -2;
    std::memcpy(key.data(), &kCx, 4);
    std::memcpy(key.data() + 4, &kCz, 4);
    key[8] = 47;                       // Overworld SubChunkPrefix
    key[9] = static_cast<uint8_t>(4);  // subY = 4 => maxY = 4*16 + 15 = 79

    std::vector<uint8_t> batch;
    pushLe64(batch, 100);  // seq
    pushLe32(batch, 1);    // count
    batch.push_back(1);    // kTypeValue
    pushVarint(batch, key.size());
    batch.insert(batch.end(), key.begin(), key.end());
    pushVarint(batch, sub.size());
    batch.insert(batch.end(), sub.begin(), sub.end());

    std::vector<uint8_t> logFile;
    pushLe32(logFile, 0);  // crc placeholder
    logFile.push_back(static_cast<uint8_t>(batch.size() & 0xFF));
    logFile.push_back(static_cast<uint8_t>((batch.size() >> 8) & 0xFF));
    logFile.push_back(1);  // kFullType
    logFile.insert(logFile.end(), batch.begin(), batch.end());

    {
        FILE* fp = std::fopen((dir + "/000001.log").c_str(), "wb");
        if (fp) {
            std::fwrite(logFile.data(), 1, logFile.size(), fp);
            std::fclose(fp);
        }
    }

    std::vector<std::shared_ptr<LodSectionData>> loaded;
    std::atomic<bool> cancel{false};
    const size_t n = readSavedChunks(dir, 3, -2, 4,
        [&](std::shared_ptr<LodSectionData> sec) { loaded.push_back(std::move(sec)); },
        cancel);
    std::filesystem::remove_all(dir, ec);

    check(n == 1 && loaded.size() == 1 &&
          loaded[0]->pos.x == 3 && loaded[0]->pos.z == -2 &&
          loaded[0]->at(8, 8).topOpaqueY() == 80,
          "SaveReader decodes Bedrock LevelDB .log SubChunk v8 grass chunk accurately",
          "loaded=" + std::to_string(n) +
          (loaded.empty() ? "" : " topY=" + std::to_string(loaded[0]->at(8, 8).topOpaqueY())));

    // LodManager::hasRealSection distinguishes saved/captured sections from unvisited chunks
    LodConfig cfg;
    cfg.enableDiskCache = false;
    LodManager mgr(cfg);
    check(!mgr.hasRealSection({LodLevel::Lod0, 3, -2}),
          "LodManager::hasRealSection starts false before ingest");
    if (!loaded.empty()) mgr.submitSourceSection(loaded[0]);
    check(mgr.hasRealSection({LodLevel::Lod0, 3, -2}),
          "LodManager::hasRealSection returns true after save chunk ingest");

    // Verify MC_26_4 worldgen stability & determinism
    WorldGenLod wg264(202604LL, 1);
    const auto a = wg264.generateSection({LodLevel::Lod0, 4, -3}, 1, false);
    const auto b = wg264.generateSection({LodLevel::Lod0, 4, -3}, 1, false);
    check(!a.columns[0].spans.empty() && a.columns[0].spans[0].packed == b.columns[0].spans[0].packed,
          "MC 26.4 cubiomes WorldGenLod produces deterministic terrain");
}

void testV211TransitionRetentionNoHolesAndNearDetail() {
    std::cout << "\n[21] v2.1.1 Walk-Away Retention, Partial Upgrade Masking, Near LOD0 & No Coarse Blobs\n";

    // 1. Walk-away LOD0 -> LOD1 transitions must NOT eagerly evict in-range LOD0 sections before replacement uploads;
    //    only out-of-range sections (> maxDist + 32) are immediately evicted.
    LodConfig cfg;
    cfg.lodRenderDistanceBlocks = 416;
    cfg.lod0MaxDistance = 224;
    cfg.lod1MaxDistance = 296;
    cfg.lod2MaxDistance = 360;
    cfg.lod3MaxDistance = 416;
    cfg.enableDistantWorldGen = true;
    cfg.dynamicQualityScaling = false;
    cfg.workerThreads = 1;

    LodManager mgr(cfg);
    std::unordered_set<SectionPos, SectionPosHash> evictedSet;
    mgr.setSectionEvictCallback([&](const SectionPos& p) { evictedSet.insert(p); });
    mgr.setWorldSeed(112233LL, 1);
    mgr.update({8.0, 72.0, 8.0}, 208.0f, 16.0f);

    // Verify no coarse LOD1..4 overlaps vanilla render radius near (8, 8).
    bool coarseNearVanilla = false;
    for (const auto& sp : mgr.getActiveSections()) {
        if (sp.level != LodLevel::Lod0) {
            const double d = std::hypot(sp.worldCenterX() - 8.0, sp.worldCenterZ() - 8.0);
            if (d < 208.0) {
                coarseNearVanilla = true;
                break;
            }
        }
    }
    check(!coarseNearVanilla,
          "LodManager keeps 1x1 LOD0 past vanilla render edge (zero near-player coarse blobs at maxDist=416)");

    // Build initial chunks around origin, then move camera to x=320: origin (0,0) flips from LOD0 -> LOD1,
    // remaining well inside 416 blocks so evictCb must NOT drop it prematurely while LOD1 builds.
    mgr.start();
    for (int i = 0; i < 30; ++i) {
        auto done = mgr.drainCompletedMeshes(64);
        if (mgr.snapshotStats().pendingJobs == 0 && i > 4) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    evictedSet.clear();
    mgr.update({320.0, 72.0, 8.0}, 208.0f, 16.0f);
    const SectionPos originLod0{LodLevel::Lod0, 0, 0};
    const SectionPos farWestLod4{LodLevel::Lod4, -2, 0};
    const bool originEagerlyEvicted = (evictedSet.find(originLod0) != evictedSet.end());
    check(!originEagerlyEvicted,
          "Walking away keeps in-range transitioning LOD0 alive until replacement LOD1 uploads");
    (void)farWestLod4;

    // Walking back to origin must re-enqueue originLod0 (stale mBuiltRevisions entry was cleared).
    mgr.update({8.0, 72.0, 8.0}, 208.0f, 16.0f);
    bool reQueuedOrigin = false;
    for (int i = 0; i < 40 && !reQueuedOrigin; ++i) {
        for (const auto& m : mgr.drainCompletedMeshes(64)) {
            if (m && m->pos == originLod0) { reQueuedOrigin = true; break; }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    mgr.stop();
    check(reQueuedOrigin,
          "Returning to previously exited LOD0 rebuilds & re-uploads cleanly (no permanent hole from stale revisions)");

    // 2. Partial upgrade masking: 1/4 LOD0 child uploaded + LOD1 parent retained draws zero duplicate/overlapping
    //    quads over child (0,0) while keeping unloaded sub-chunks (1,0), (0,1), (1,1) seamlessly rendered.
    auto makeFlatChunk = [](SectionPos pos, int heightY) {
        LodSectionData d;
        d.pos = pos;
        for (int x = 0; x < kSectionCells; ++x) {
            for (int z = 0; z < kSectionCells; ++z) {
                d.at(x, z).spans.push_back(
                    FullDataPoint::make(120, 170, 70, 0, heightY, BlockMaterialClass::OpaqueSolid, 0, 15));
            }
        }
        d.recomputeBounds();
        MeshBuildOptions mo;
        mo.enableSkirts = false;
        return std::make_shared<LodSectionMesh>(TerrainSimplifier::buildMesh(d, {&d, &d, &d, &d}, mo));
    };

    LodRenderer r;
    std::vector<std::shared_ptr<LodSectionMesh>> initParent = {makeFlatChunk({LodLevel::Lod1, 0, 0}, 64)};
    std::vector<std::shared_ptr<LodSectionMesh>> partialChild = {makeFlatChunk({LodLevel::Lod0, 0, 0}, 68)};
    r.cacheMeshesForTessellator(initParent, 1);
    r.cacheMeshesForTessellator(partialChild, 1);

    static int sQuadCount = 0;
    TessellatorFns fns{};
    fns.begin = [](void*, void*, int, int, int) {};
    fns.color = [](void*, float, float, float, float) { ++sQuadCount; };
    fns.vertex = [](void*, float, float, float) {};
    fns.renderMeshImmediately2 = [](void*, void*, void*, char*) {};

    alignas(16) std::array<std::byte, 64> fakeSc{};
    alignas(16) std::array<std::byte, 32> fakeCol{};
    void* colPtr = fakeCol.data();
    std::memcpy(fakeSc.data() + 0x30, &colPtr, sizeof(colPtr));
    int fakeMat = 1;

    RenderViewParams rv;
    rv.valid = true;
    rv.cameraPos = {-40.0, 90.0, -40.0};
    rv.vanillaRenderDistance = 16.0f;
    rv.fogStart = 320.0f;
    rv.fogEnd = 512.0f;
    LodConfig rCfg;
    rCfg.lodRenderDistanceBlocks = 512;
    rCfg.enableWaterPass = false;
    rCfg.fillBlankLoadedChunks = false;

    sQuadCount = 0;
    RuntimeStats rs{};
    r.renderViaTessellator(rv, rCfg, fakeSc.data(), &fakeMat, &fakeMat, fns, rs);
    // Expected: 1 quad from LOD0(0,0) + 3 clipped sub-quads from LOD1(0,0) = 4 non-overlapping quads!
    check(sQuadCount == 4,
          "Partial 1/4 LOD0 + retained LOD1 emits 4 non-overlapping quads (zero holes, zero overlap)",
          "quads=" + std::to_string(sQuadCount));

    // 3. Even if fillBlankLoadedChunks=true, coarse LOD1 sections STILL mask out loaded vanilla chunks cleanly!
    LodRenderer coarseMaskR;
    std::vector<std::shared_ptr<LodSectionMesh>> coarseOnly = {makeFlatChunk({LodLevel::Lod1, 0, 0}, 64)};
    coarseMaskR.cacheMeshesForTessellator(coarseOnly, 1);
    LoadedChunkGrid loadedAllFour;
    loadedAllFour.reset(0, 0);
    loadedAllFour.mark(0, 0);
    loadedAllFour.mark(1, 0);
    loadedAllFour.mark(0, 1);
    loadedAllFour.mark(1, 1);
    LodConfig blankOnCfg = rCfg;
    blankOnCfg.fillBlankLoadedChunks = true;
    sQuadCount = 0;
    RuntimeStats rsBlank{};
    coarseMaskR.renderViaTessellator(rv, blankOnCfg, fakeSc.data(), &fakeMat, &fakeMat, fns, rsBlank, nullptr, &loadedAllFour);
    check(sQuadCount == 0,
          "Coarse LOD1..4 sections still mask loaded vanilla chunks even when fillBlankLoadedChunks=true",
          "quads=" + std::to_string(sQuadCount));
}

void testV212RegressionFixes() {
    std::cout << "\n[22] v2.1.2 Stale Queue Filtering, Greedy Collapse, Multi-Chunk Cliff Clipping & Prune\n";

    // 1. Stale completed meshes must be dropped by drainCompletedMeshes once camera moves and deactivates them.
    LodConfig cfg;
    cfg.lodRenderDistanceBlocks = 416;
    cfg.lod0MaxDistance = 160;
    cfg.lod1MaxDistance = 240;
    cfg.lod2MaxDistance = 328;
    cfg.lod3MaxDistance = 416;
    cfg.enableDistantWorldGen = true;
    cfg.dynamicQualityScaling = false;
    cfg.workerThreads = 2;
    LodManager mgr(cfg);
    mgr.setWorldSeed(202671LL, 1);
    mgr.update({8.0, 72.0, 8.0}, 128.0f, 16.0f);
    mgr.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(160));
    // Jump camera far away so previously queued/completed meshes around (8,8) are no longer active.
    mgr.update({800.0, 72.0, 800.0}, 128.0f, 16.0f);
    const auto activeAfterJump = mgr.getActiveSections();
    std::unordered_set<SectionPos, SectionPosHash> activeSetAfterJump(activeAfterJump.begin(), activeAfterJump.end());
    auto drained = mgr.drainCompletedMeshes(64);
    mgr.stop();
    bool onlyActiveReturned = true;
    for (const auto& m : drained) {
        if (!m || activeSetAfterJump.find(m->pos) == activeSetAfterJump.end()) {
            onlyActiveReturned = false;
            break;
        }
    }
    check(onlyActiveReturned,
          "drainCompletedMeshes drops stale/inactive meshes so coarse blobs cannot overwrite near LOD0");

    // 2. Greedy quad efficiency + no coarse LOD2..3 discrete tree-crown cube blobs.
    WorldGenLod plainsWg(99999LL, 1);
    const auto flatPlainsLod0 = plainsWg.generateSection({LodLevel::Lod0, -4, -12}, 1, false);
    const auto flatPlainsMesh = TerrainSimplifier::buildMesh(flatPlainsLod0, {}, {});
    WorldGenLod wg(424242LL, 1);
    const auto coarseLod2 = wg.generateSection({LodLevel::Lod2, 0, 0}, 1, false);
    bool anyCoarseFoliageSpan = false;
    for (const auto& col : coarseLod2.columns) {
        for (const auto& sp : col.spans) {
            if (sp.material() == BlockMaterialClass::Foliage) {
                anyCoarseFoliageSpan = true;
                break;
            }
        }
    }
    check(flatPlainsMesh.opaqueTriangleCount() / 2 <= 180 && !anyCoarseFoliageSpan,
          "4x4 grain preserves greedy quad merging & suppresses coarse LOD2+ floating tree blobs",
          "lod0Quads=" + std::to_string(flatPlainsMesh.opaqueTriangleCount() / 2));

    // 3. Multi-chunk vertical cliff/wall clipping: if loaded chunk (0,0) masks west half of a greedy
    //    North-facing cliff wall in LOD1(0,0), the uncovered East half in chunk (1,0) MUST still render!
    LodSectionData cliffL1;
    cliffL1.pos = {LodLevel::Lod1, 0, 0}; // Covers chunks (0,0), (1,0), (0,1), (1,1), z in [0..32), x in [0..32)
    for (int x = 0; x < kSectionCells; ++x) {
        for (int z = 0; z < kSectionCells; ++z) {
            const int h = (z >= 8) ? 72 : 64; // East-West cliff running across z=16 (chunks (0,1) & (1,1) higher)
            cliffL1.at(x, z).spans.push_back(
                FullDataPoint::make(128, 128, 128, 0, h, BlockMaterialClass::OpaqueSolid, 0, 15));
        }
    }
    cliffL1.recomputeBounds();
    MeshBuildOptions mo;
    mo.enableSkirts = false;
    auto cliffMesh = std::make_shared<LodSectionMesh>(TerrainSimplifier::buildMesh(cliffL1, {&cliffL1, &cliffL1, &cliffL1, &cliffL1}, mo));

    LodRenderer r;
    std::vector<std::shared_ptr<LodSectionMesh>> list = {cliffMesh};
    r.cacheMeshesForTessellator(list, 1);

    LoadedChunkGrid maskLeftOnly;
    maskLeftOnly.reset(0, 1);
    maskLeftOnly.mark(0, 1); // Only chunk (0,1) is loaded; chunk (1,1) must still draw its cliff face!

    static bool sDrewNorthCliffInEastChunk = false;
    sDrewNorthCliffInEastChunk = false;
    static std::vector<Vec3f> sCurQuad;
    sCurQuad.clear();
    TessellatorFns fns{};
    fns.begin = [](void*, void*, int, int, int) {};
    fns.color = [](void*, float, float, float, float) { sCurQuad.clear(); };
    fns.vertex = [](void*, float x, float y, float z) {
        sCurQuad.push_back({x, y, z});
        if (sCurQuad.size() == 4) {
            const float minY = std::min({sCurQuad[0].y, sCurQuad[1].y, sCurQuad[2].y, sCurQuad[3].y});
            const float maxY = std::max({sCurQuad[0].y, sCurQuad[1].y, sCurQuad[2].y, sCurQuad[3].y});
            const float avgX = (sCurQuad[0].x + sCurQuad[2].x) * 0.5f;
            // Camera at z=-24 (+24 away), so world X in [16..32] maps to avgX in [16..32]
            if (maxY - minY > 4.0f && avgX > 16.0f) {
                sDrewNorthCliffInEastChunk = true;
            }
        }
    };
    fns.renderMeshImmediately2 = [](void*, void*, void*, char*) {};

    alignas(16) std::array<std::byte, 64> fakeSc{};
    alignas(16) std::array<std::byte, 32> fakeCol{};
    void* colPtr = fakeCol.data();
    std::memcpy(fakeSc.data() + 0x30, &colPtr, sizeof(colPtr));
    int fakeMat = 1;

    RenderViewParams rv;
    rv.valid = true;
    rv.cameraPos = {0.0, 76.0, -24.0}; // Looking North->South toward z=16 cliff face
    rv.vanillaRenderDistance = 16.0f;
    rv.fogStart = 320.0f;
    rv.fogEnd = 512.0f;

    LodConfig rCfg;
    rCfg.lodRenderDistanceBlocks = 512;
    rCfg.enableWaterPass = false;
    rCfg.fillBlankLoadedChunks = false;
    RuntimeStats rs{};
    r.renderViaTessellator(rv, rCfg, fakeSc.data(), &fakeMat, &fakeMat, fns, rs, nullptr, &maskLeftOnly);
    check(sDrewNorthCliffInEastChunk,
          "Multi-chunk cliff wall preserves uncovered sub-chunk portion instead of deleting entire wall");

    // 4. pruneFarSections cleans up orphaned sections beyond render distance.
    r.pruneFarSections({1200.0, 76.0, 1200.0}, 512.0f);
    check(r.uploadedSectionCount() == 0,
          "LodRenderer::pruneFarSections sweeps orphaned out-of-range sections cleanly");
}

void testV220EmptyChunkDetailAndHooks() {
    std::cout << "\n[23] v2.2.0 Empty-Chunk Classifier, Overlap Guard, r=28 Mask, Foliage-Over-Water & 1.26.71.1 Profile\n";

    // 1. classifyChunkTerrainProbe rejects deep-only placeholders in Overworld, accepts solid surface,
    //    accepts Nether/End deep surface, and falls back to pointer masking when names are unreadable.
    ChunkTerrainProbeSample deepOnly{0, 4, 0, false};
    ChunkTerrainProbeSample sparseEmpty{1, 1, 0, false};
    ChunkTerrainProbeSample realSurface{3, 0, 0, false};
    ChunkTerrainProbeSample edgeIsland{2, 0, 0, false};
    ChunkTerrainProbeSample netherDeep{0, 3, 0, true};
    ChunkTerrainProbeSample shiftedBuild{0, 0, 5, false};
    check(!classifyChunkTerrainProbe(deepOnly, false) &&
          !classifyChunkTerrainProbe(sparseEmpty, false) &&
          classifyChunkTerrainProbe(realSurface, false) &&
          classifyChunkTerrainProbe(edgeIsland, false) &&
          classifyChunkTerrainProbe(netherDeep, false) &&
          classifyChunkTerrainProbe(shiftedBuild, true),
          "classifyChunkTerrainProbe filters deep placeholders & guards real chunks on unreadable names");

    // 2. LoadedChunkGrid masks real chunks past the old r=20 cap all the way to r=28 (448 blocks).
    LoadedChunkGrid wideGrid;
    wideGrid.reset(0, 0);
    wideGrid.mark(24, -18);
    wideGrid.mark(28, 0);
    check(wideGrid.contains(24, -18) && wideGrid.contains(28, 0) && !wideGrid.contains(29, 0),
          "LoadedChunkGrid accurately tracks vanilla chunks from r=21..28 (no r=20 overlap cap)");

    // 3. SaveReader preserves overhanging foliage above water in the same column (mangrove/swamp/river).
    const std::string dir = "/tmp/bedrock_lod_v220_save_db";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);

    auto makeSingleBlockSub = [](const std::string& blockName) {
        std::vector<uint8_t> sub;
        sub.push_back(8);   // SubChunk v8
        sub.push_back(1);   // 1 storage layer
        sub.push_back(0);   // bits=0 single-palette persistent
        sub.push_back(10);  // TAG_Compound
        sub.push_back(0); sub.push_back(0);
        sub.push_back(8);   // TAG_String
        sub.push_back(4); sub.push_back(0);
        sub.insert(sub.end(), {'n', 'a', 'm', 'e'});
        sub.push_back(static_cast<uint8_t>(blockName.size())); sub.push_back(0);
        sub.insert(sub.end(), blockName.begin(), blockName.end());
        sub.push_back(0);
        return sub;
    };
    auto pushLe32 = [](std::vector<uint8_t>& out, uint32_t v) {
        for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
    };
    auto pushLe64 = [](std::vector<uint8_t>& out, uint64_t v) {
        for (int i = 0; i < 8; ++i) out.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
    };
    auto pushVarint = [](std::vector<uint8_t>& out, uint64_t v) {
        while (v >= 128) { out.push_back(static_cast<uint8_t>((v & 127) | 128)); v >>= 7; }
        out.push_back(static_cast<uint8_t>(v));
    };

    const auto leafSub  = makeSingleBlockSub("minecraft:mangrove_leaves"); // subY=5 => y=80..95
    const auto waterSub = makeSingleBlockSub("minecraft:water");           // subY=3 => y=48..63
    const auto bedSub   = makeSingleBlockSub("minecraft:mud");             // subY=2 => y=32..47

    std::vector<uint8_t> batch;
    pushLe64(batch, 10);
    pushLe32(batch, 3);
    auto appendSub = [&](int8_t subY, const std::vector<uint8_t>& payload) {
        std::vector<uint8_t> key(10);
        const int32_t kCx = 1, kCz = 1;
        std::memcpy(key.data(), &kCx, 4);
        std::memcpy(key.data() + 4, &kCz, 4);
        key[8] = 47;
        key[9] = static_cast<uint8_t>(subY);
        batch.push_back(1);
        pushVarint(batch, key.size());
        batch.insert(batch.end(), key.begin(), key.end());
        pushVarint(batch, payload.size());
        batch.insert(batch.end(), payload.begin(), payload.end());
    };
    appendSub(5, leafSub);
    appendSub(3, waterSub);
    appendSub(2, bedSub);

    std::vector<uint8_t> logFile;
    pushLe32(logFile, 0);
    logFile.push_back(static_cast<uint8_t>(batch.size() & 0xFF));
    logFile.push_back(static_cast<uint8_t>((batch.size() >> 8) & 0xFF));
    logFile.push_back(1);
    logFile.insert(logFile.end(), batch.begin(), batch.end());
    if (FILE* fp = std::fopen((dir + "/000002.log").c_str(), "wb")) {
        std::fwrite(logFile.data(), 1, logFile.size(), fp);
        std::fclose(fp);
    }

    std::vector<std::shared_ptr<LodSectionData>> saved;
    std::atomic<bool> cancel{false};
    readSavedChunks(dir, 1, 1, 2,
        [&](std::shared_ptr<LodSectionData> sec) { saved.push_back(std::move(sec)); },
        cancel);
    std::filesystem::remove_all(dir, ec);

    bool hasFoliage = false, hasWater = false, hasBed = false;
    if (!saved.empty()) {
        for (const auto& sp : saved[0]->at(8, 8).spans) {
            if (sp.material() == BlockMaterialClass::Foliage) hasFoliage = true;
            if (sp.material() == BlockMaterialClass::Water) hasWater = true;
            if (sp.material() == BlockMaterialClass::OpaqueSolid) hasBed = true;
        }
    }
    check(saved.size() == 1 && hasFoliage && hasWater && hasBed,
          "SaveReader preserves overhanging foliage above water and bed underneath");

    // 4. HookProfile JSON exposes optional 1.26.71.1 fields & struct offsets with zero fabricated hex sigs.
    const auto json = BedrockHooks::defaultHookProfilesJson();
    const auto prof = BedrockHooks::defaultProfile();
    check(prof.overworldGeneratorMultinoiseSignature.empty() &&
          prof.chunkSourceLoadChunkSignature.empty() &&
          prof.blockBlockTypeOffset == 0x68 &&
          json.find("overworld_generator_multinoise_signature") != std::string::npos &&
          json.find("block_type_name_info_offset") != std::string::npos,
          "HookProfile exposes optional 1.26.71.1 worldgen fields & BlockType offsets cleanly");

    // 5. LodConfig supports full 4096-block horizon without 1536 clamp.
    const std::string cfgPath = "/tmp/bedrock_lod_v220_cfg.json";
    LodConfig cfgOut;
    cfgOut.lodRenderDistanceBlocks = 4096;
    cfgOut.saveToFile(cfgPath);
    LodConfig cfgIn;
    cfgIn.loadFromFile(cfgPath);
    std::filesystem::remove(cfgPath);
    check(cfgIn.lodRenderDistanceBlocks == 4096,
          "LodConfig persists full 4096-block LOD render distance (no 1536 cap)");
}

void testV230Fixes() {
    std::cout << "\n[24] v2.3.0 Glass/Barrier Air, Stats, Stable Anchors, Inland Sand Guard, LOD1 Trees & SkipChunk\n";

    // 1. Glass/barrier/iron_bars classify as Air so windows/bars don't become opaque grey blocks.
    check(classifyBedrockBlockName("minecraft:glass").material == BlockMaterialClass::Air &&
          classifyBedrockBlockName("minecraft:tinted_glass").material == BlockMaterialClass::Air &&
          classifyBedrockBlockName("minecraft:glass_pane").material == BlockMaterialClass::Air &&
          classifyBedrockBlockName("minecraft:barrier").material == BlockMaterialClass::Air &&
          classifyBedrockBlockName("minecraft:iron_bars").material == BlockMaterialClass::Air,
          "Glass, panes, barrier, and iron_bars classify as Air");

    // 2. ChunkMaskStats exposes scanRadiusChunks and decodedNameCount.
    const ChunkMaskStats cstats = BedrockHooks::chunkMaskStats();
    check(cstats.scanRadiusChunks <= 64 && cstats.decodedNameCount < 1000000u,
          "ChunkMaskStats exposes scanRadiusChunks and decodedNameCount cleanly");

    // 3. RealBorderAnchor strictly caps shifts to <= 3 blocks so distant terrain stops morphing wildly.
    WorldGenLod wg(314159LL, 1);
    auto baseGen = wg.generateSection({LodLevel::Lod0, 12, 12}, 1, false);
    LodSectionData tallerReal;
    tallerReal.pos = baseGen.pos;
    tallerReal.isGenerated = false;
    for (int x = 0; x < kSectionCells; ++x) {
        for (int z = 0; z < kSectionCells; ++z) {
            const auto* op = baseGen.at(x, z).topOpaque();
            if (op) {
                tallerReal.at(x, z).spans.push_back(
                    FullDataPoint::make(op->r(), op->g(), op->b(), op->minY(), op->height() + 6,
                                        BlockMaterialClass::OpaqueSolid, 0, 15));
            }
        }
    }
    tallerReal.recomputeBounds();
    wg.recordRealAnchor(tallerReal);
    auto anchoredAdj = wg.generateSection({LodLevel::Lod0, 13, 12}, 1, true);
    auto plainAdj    = wg.generateSection({LodLevel::Lod0, 13, 12}, 1, false);
    int maxShift = 0;
    for (int i = 0; i < kSectionCells * kSectionCells; ++i) {
        const auto* a = anchoredAdj.columns[i].topOpaque();
        const auto* b = plainAdj.columns[i].topOpaque();
        if (a && b) maxShift = std::max(maxShift, std::abs(a->maxY() - b->maxY()));
    }
    check(maxShift <= 3,
          "RealBorderAnchor strictly clamps distant height shift to <= 3 blocks",
          "maxShift=" + std::to_string(maxShift));

    // 4. LOD1 suppresses floating tree canopies (only LOD0 emits discrete crowns).
    const auto lod1Sec = wg.generateSection({LodLevel::Lod1, 0, 0}, 1, false);
    bool lod1HasFoliage = false;
    for (const auto& col : lod1Sec.columns) {
        for (const auto& sp : col.spans) {
            if (sp.material() == BlockMaterialClass::Foliage) {
                lod1HasFoliage = true;
                break;
            }
        }
    }
    check(!lod1HasFoliage, "LOD1 suppresses discrete floating tree canopy slabs");

    // 5. No inland yellow sand on plains/mountains at y=61..63 unless coastal.
    int yellowInlandCount = 0;
    WorldGenLod sandWg(888777LL, 1);
    for (int wx = -256; wx <= 256; wx += 16) {
        for (int wz = -256; wz <= 256; wz += 16) {
            int sy = 0, bid = 0;
            uint8_t r = 0, g = 0, b = 0;
            bool frozen = false, forest = false;
            sandWg.sampleSurface(wx, wz, sy, bid, r, g, b, frozen, forest);
            const std::string bn = WorldGenLod::biomeName(bid);
            const bool sandyAllowed = (bn == "desert" || bn == "desert_hills" || bn == "desert_lakes" || bn == "beach");
            if (!sandyAllowed && sy >= 61 && sy <= 63 && r == 222 && g == 204 && b == 146) {
                ++yellowInlandCount;
            }
        }
    }
    check(yellowInlandCount == 0,
          "Coastal shoreline sand guard produces zero stray yellow sand at y=61..63 on non-coastal samples",
          "yellowInland=" + std::to_string(yellowInlandCount));

    // 6. SaveReader skipChunk predicate skips live-loaded chunks before decoding.
    const std::string dir = "/tmp/bedrock_lod_v230_skip_db";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    std::vector<uint8_t> sub = {8, 1, 0, 10, 0, 0, 8, 4, 0, 'n', 'a', 'm', 'e', 15, 0};
    const std::string nm = "minecraft:stone";
    sub.insert(sub.end(), nm.begin(), nm.end());
    sub.push_back(0);
    auto pushLe32 = [](std::vector<uint8_t>& out, uint32_t v) {
        for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
    };
    auto pushLe64 = [](std::vector<uint8_t>& out, uint64_t v) {
        for (int i = 0; i < 8; ++i) out.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
    };
    auto pushVarint = [](std::vector<uint8_t>& out, uint64_t v) {
        while (v >= 128) { out.push_back(static_cast<uint8_t>((v & 127) | 128)); v >>= 7; }
        out.push_back(static_cast<uint8_t>(v));
    };
    std::vector<uint8_t> key(10);
    const int32_t kCx = 2, kCz = 3;
    std::memcpy(key.data(), &kCx, 4);
    std::memcpy(key.data() + 4, &kCz, 4);
    key[8] = 47;
    key[9] = 4;
    std::vector<uint8_t> batch;
    pushLe64(batch, 1);
    pushLe32(batch, 1);
    batch.push_back(1);
    pushVarint(batch, key.size());
    batch.insert(batch.end(), key.begin(), key.end());
    pushVarint(batch, sub.size());
    batch.insert(batch.end(), sub.begin(), sub.end());
    std::vector<uint8_t> logFile;
    pushLe32(logFile, 0);
    logFile.push_back(static_cast<uint8_t>(batch.size() & 0xFF));
    logFile.push_back(static_cast<uint8_t>((batch.size() >> 8) & 0xFF));
    logFile.push_back(1);
    logFile.insert(logFile.end(), batch.begin(), batch.end());
    if (FILE* fp = std::fopen((dir + "/000001.log").c_str(), "wb")) {
        std::fwrite(logFile.data(), 1, logFile.size(), fp);
        std::fclose(fp);
    }
    std::atomic<bool> cancel{false};
    const size_t skipped = readSavedChunks(dir, 2, 3, 2,
        [](std::shared_ptr<LodSectionData>) {},
        cancel,
        [](int x, int z) { return x == 2 && z == 3; });
    std::filesystem::remove_all(dir, ec);
    check(skipped == 0, "SaveReader skipChunk predicate bypasses already-loaded live chunks");

    // 7. LodConfig v5 recommended preset defaults check.
    LodConfig d;
    check(d.version == 5 && !d.dynamicQualityScaling &&
          d.lodRenderDistanceBlocks == 512 &&
          d.maxQuadsPerFrame == 40000 && d.maxUploadsPerFrame == 10 &&
          d.strictChunkSolidCheck && d.fillBlankLoadedChunks &&
          d.chunkCaptureBudgetPerTick == 2,
          "LodConfig v5 defaults match v2.7.0 Recommended Preset");
}

void testV240WaterBudgetLandReachAndHookGuard() {
    std::cout << "\n[25] v2.4.0/v2.6.0 Pointer-Fallback Ratio Guard, Reclaimed Water Budget, Contiguous Land & Native Worldgen Hook Status\n";

    // 1. shouldActivatePointerFallback triggers when unreadable names dominate (>=8, >2x decoded or 0 decoded).
    check(!shouldActivatePointerFallback(10, 10) &&
          !shouldActivatePointerFallback(0, 7) &&
          shouldActivatePointerFallback(0, 8) &&
          shouldActivatePointerFallback(3, 8) &&
          shouldActivatePointerFallback(10, 21) &&
          !shouldActivatePointerFallback(10, 20),
          "shouldActivatePointerFallback activates cleanly at >=8 unreadable and >2x ratio");

    // 2. classifyChunkTerrainProbe masks chunks with 2+ unreadable non-air blocks when no deep-only placeholder hits exist.
    ChunkTerrainProbeSample unreadReal{0, 0, 2, false};
    ChunkTerrainProbeSample unreadSingle{0, 0, 1, false};
    check(classifyChunkTerrainProbe(unreadReal, false) &&
          !classifyChunkTerrainProbe(unreadSingle, false),
          "classifyChunkTerrainProbe masks non-null chunks with 2+ unreadable blocks to prevent real-block clipping");

    // 3. Reclaiming unused water budget + 30% far-land guarantee ensures distant LOD2..LOD4 land renders
    //    even when dense near LOD0 land + flat ocean are both present under a tight frame budget.
    LodRenderer r;
    std::vector<std::shared_ptr<LodSectionMesh>> meshes;
    // Dense near LOD0 land chunks (each ~256 quads un-greedied => 10 * 256 = 2560 > 2000 total budget!)
    for (int sx = 2; sx <= 11; ++sx) {
        LodSectionData sec;
        sec.pos = {LodLevel::Lod0, sx, 0};
        for (int x = 0; x < kSectionCells; ++x) {
            for (int z = 0; z < kSectionCells; ++z) {
                const int h = 68 + ((x + z) & 1);
                sec.at(x, z).spans.push_back(
                    FullDataPoint::make(98, 148, 68, -64, h + 64, BlockMaterialClass::OpaqueSolid, 0, 15));
            }
        }
        sec.recomputeBounds();
        MeshBuildOptions mo;
        mo.enableGreedyMeshing = false;
        meshes.push_back(std::make_shared<LodSectionMesh>(TerrainSimplifier::buildMesh(sec, {}, mo)));
    }
    // Flat ocean section at x=256..272 (only ~1 water quad!)
    {
        LodSectionData ocean;
        ocean.pos = {LodLevel::Lod1, 8, 0};
        ocean.hasWater = true;
        for (int x = 0; x < kSectionCells; ++x) {
            for (int z = 0; z < kSectionCells; ++z) {
                ocean.at(x, z).spans.push_back(
                    FullDataPoint::make(54, 148, 232, 62, 1, BlockMaterialClass::Water, 0, 15));
            }
        }
        ocean.recomputeBounds();
        meshes.push_back(std::make_shared<LodSectionMesh>(TerrainSimplifier::buildMesh(ocean, {}, {})));
    }
    // Distant LOD2 mountain land at x=320..384 (far from player — must NEVER be starved by dense near LOD0!)
    {
        LodSectionData farLand;
        farLand.pos = {LodLevel::Lod2, 5, 0};
        for (int x = 0; x < kSectionCells; ++x) {
            for (int z = 0; z < kSectionCells; ++z) {
                farLand.at(x, z).spans.push_back(
                    FullDataPoint::make(168, 168, 174, -64, 180, BlockMaterialClass::OpaqueSolid, 0, 15));
            }
        }
        farLand.recomputeBounds();
        meshes.push_back(std::make_shared<LodSectionMesh>(TerrainSimplifier::buildMesh(farLand, {}, {})));
    }
    r.cacheMeshesForTessellator(meshes, meshes.size());

    static float sMaxOpaqueX = 0.0f;
    sMaxOpaqueX = 0.0f;
    TessellatorFns fns{};
    fns.begin = [](void*, void*, int, int, int) {};
    fns.color = [](void*, float, float, float, float) {};
    fns.vertex = [](void*, float x, float y, float) {
        if (y > 0.0f && x > sMaxOpaqueX) sMaxOpaqueX = x; // farLand top sits at y=116 > camY=90
    };
    fns.renderMeshImmediately2 = [](void*, void*, void*, char*) {};

    alignas(16) std::array<std::byte, 64> fakeSc{};
    alignas(16) std::array<std::byte, 32> fakeCol{};
    void* colPtr = fakeCol.data();
    std::memcpy(fakeSc.data() + 0x30, &colPtr, sizeof(colPtr));
    int fakeMat = 1;

    RenderViewParams rv;
    rv.valid = true;
    rv.cameraPos = {0.0, 90.0, 8.0};
    rv.vanillaRenderDistance = 16.0f;
    rv.fogStart = 400.0f;
    rv.fogEnd = 640.0f;
    rv.skyBrightness = 1.0f;

    LodConfig bCfg;
    bCfg.enableWaterPass = true;
    bCfg.maxQuadsPerFrame = 2000;
    bCfg.lodRenderDistanceBlocks = 512;
    RuntimeStats stats{};
    r.renderViaTessellator(rv, bCfg, fakeSc.data(), &fakeMat, &fakeMat, fns, stats);
    const uint64_t totalSubmittedQuads = (stats.submittedOpaqueTriangles + stats.submittedWaterTriangles) / 2;
    check(sMaxOpaqueX < 320.0f && totalSubmittedQuads >= 1999 && stats.submittedWaterTriangles == 0 &&
              stats.quadLimitHit,
          "Out of quads: land stays contiguous and no ocean is drawn beyond it");

    // With room for all the land, the ocean is drawn again.
    bCfg.maxQuadsPerFrame = 8000;
    RuntimeStats roomy{};
    r.renderViaTessellator(rv, bCfg, fakeSc.data(), &fakeMat, &fakeMat, fns, roomy);
    check(!roomy.quadLimitHit && roomy.submittedWaterTriangles > 0 && roomy.landReachBlocks > roomy.waterReachBlocks,
          "Ocean inside the land's reach is drawn");

    // 4. HookStatus exposes worldgenHooked/worldgenHookMode cleanly (defaults safe fallback on host/stripped APK).
    const HookStatus hs = BedrockHooks::instance().status();
    const ChunkMaskStats cm = BedrockHooks::chunkMaskStats();
    check(!hs.worldgenHooked && hs.worldgenHookMode == "fallback_cubiomes_26_4" &&
          cm.worldgenHookCalls == 0 && cm.chunkSourceHookCalls == 0,
          "HookStatus & ChunkMaskStats expose worldgen hook state and safe cubiomes fallback cleanly");
}

void testV250MeshAndRendererOpts() {
    std::cout << "\n[26] v2.5.0 Submerged Seabed Culling, Greedy Quantization & Pre-Baked Micro-Texture\n";

    // 1. Interior submerged ocean-bed culling drops hidden seabed quads while preserving the 1-cell shoreline rim.
    LodSectionData ocean;
    ocean.pos = {LodLevel::Lod0, 0, 0};
    ocean.hasWater = true;
    for (int x = 0; x < kSectionCells; ++x) {
        for (int z = 0; z < kSectionCells; ++z) {
            ocean.at(x, z).spans.push_back(
                FullDataPoint::make(54, 148, 232, 62, 1, BlockMaterialClass::Water, 0, 15));
            ocean.at(x, z).spans.push_back(
                FullDataPoint::make(120, 124, 120, -64, 118 + ((x + z) & 1), BlockMaterialClass::OpaqueSolid, 0, 10));
        }
    }
    ocean.recomputeBounds();
    MeshBuildOptions noCull;
    noCull.enableGreedyMeshing = false;
    noCull.cullSubmergedBeds = false;
    MeshBuildOptions withCull;
    withCull.enableGreedyMeshing = false;
    withCull.cullSubmergedBeds = true;
    const auto rawOcean = TerrainSimplifier::buildMesh(ocean, {}, noCull);
    const auto culledOcean = TerrainSimplifier::buildMesh(ocean, {}, withCull);
    const size_t rawQuads = rawOcean.opaqueIndices.size() / 6;
    const size_t culledQuads = culledOcean.opaqueIndices.size() / 6;
    check(culledQuads < rawQuads && culledQuads > 0,
          "Submerged seabed culling removes invisible interior seabed quads while keeping shoreline rim",
          "rawQuads=" + std::to_string(rawQuads) + " culledQuads=" + std::to_string(culledQuads));

    // Verify 1-cell border rim vertices exist (min/max local X/Z still covered for seamless coastline joins).
    bool hasRimOpaque = false;
    for (const auto& v : culledOcean.opaqueVertices) {
        if (v.x == 0 && v.y < 60) { hasRimOpaque = true; break; }
    }
    check(hasRimOpaque,
          "Submerged seabed culling keeps outer 1-cell rim intact so shorelines never crack");

    // 2. Coarser LOD2 quantization merges more greedy quads on softly varying terrain than un-quantized LOD0.
    LodSectionData gentle0, gentle2;
    gentle0.pos = {LodLevel::Lod0, 0, 0};
    gentle2.pos = {LodLevel::Lod2, 0, 0};
    for (int x = 0; x < kSectionCells; ++x) {
        for (int z = 0; z < kSectionCells; ++z) {
            const uint8_t g = static_cast<uint8_t>(142 + ((x * 3 + z * 2) % 8));
            gentle0.at(x, z).spans.push_back(
                FullDataPoint::make(94, g, 64, -64, 132, BlockMaterialClass::OpaqueSolid, 0, 15));
            gentle2.at(x, z).spans.push_back(
                FullDataPoint::make(94, g, 64, -64, 132, BlockMaterialClass::OpaqueSolid, 0, 15));
        }
    }
    gentle0.recomputeBounds();
    gentle2.recomputeBounds();
    const auto mesh0 = TerrainSimplifier::buildMesh(gentle0, {}, {});
    const auto mesh2 = TerrainSimplifier::buildMesh(gentle2, {}, {});
    const size_t lod0Quads = mesh0.opaqueIndices.size() / 6;
    const size_t lod2Quads = mesh2.opaqueIndices.size() / 6;
    check(lod2Quads < lod0Quads && lod2Quads * 10 <= lod0Quads * 6,
          "Coarser LOD2 greedy quantization collapses gently shaded terrain into fewer quads",
          "lod0Quads=" + std::to_string(lod0Quads) +
          " lod2Quads=" + std::to_string(lod2Quads));

    // 3. buildTessQuads pre-bakes deterministic texMul in [0.94f, 1.035f] at upload time.
    const auto tessA = LodRenderer::buildTessQuads(
        mesh0.opaqueVertices, mesh0.opaqueIndices, false, 1.0f, 0.10f, 0.125f, 16, -32);
    const auto tessB = LodRenderer::buildTessQuads(
        mesh0.opaqueVertices, mesh0.opaqueIndices, false, 1.0f, 0.10f, 0.125f, 16, -32);
    bool mulOk = !tessA.empty() && tessA.size() == tessB.size();
    for (size_t i = 0; i < tessA.size() && mulOk; ++i) {
        if (tessA[i].texMul != tessB[i].texMul ||
            tessA[i].texMul < 0.94f || tessA[i].texMul > 1.035f) {
            mulOk = false;
        }
    }
    check(mulOk,
          "buildTessQuads pre-bakes deterministic micro-texture multiplier inside [0.94, 1.035]");
}

void testV260FixesAndPreset() {
    std::cout << "\n[27] v2.6.0 Recommended Preset, No Rim Walls, Unknown-Block Flag & Skirt Color Match\n";

    // 1. applyRecommendedPreset() resets tweaked config cleanly to v5 values.
    LodConfig cfg;
    cfg.lodRenderDistanceBlocks = 1280;
    cfg.maxQuadsPerFrame = 64000;
    cfg.strictChunkSolidCheck = false;
    cfg.fillBlankLoadedChunks = false;
    cfg.applyRecommendedPreset();
    check(cfg.version == 5 &&
          cfg.lodRenderDistanceBlocks == 512 &&
          cfg.lod0MaxDistance == 176 &&
          cfg.lod1MaxDistance == 272 &&
          cfg.lod2MaxDistance == 384 &&
          cfg.lod3MaxDistance == 512 &&
          cfg.maxQuadsPerFrame == 40000 &&
          cfg.maxUploadsPerFrame == 10 &&
          std::fabs(cfg.colorVibrance - 1.00f) < 1e-4f &&
          std::fabs(cfg.lodDepthBias - 0.06f) < 1e-4f &&
          std::fabs(cfg.fadeStartRatio - 0.90f) < 1e-4f &&
          cfg.strictChunkSolidCheck &&
          cfg.fillBlankLoadedChunks,
          "applyRecommendedPreset sets all v2.7.0 Recommended Preset parameters accurately");

    // 2. Submerged bed culling skips interior top faces WITHOUT generating bogus inward cliff walls on border rims.
    LodSectionData ocean;
    ocean.pos = {LodLevel::Lod0, 0, 0};
    ocean.hasWater = true;
    for (int x = 0; x < kSectionCells; ++x) {
        for (int z = 0; z < kSectionCells; ++z) {
            ocean.at(x, z).spans.push_back(
                FullDataPoint::make(54, 148, 232, 62, 1, BlockMaterialClass::Water, 0, 15));
            ocean.at(x, z).spans.push_back(
                FullDataPoint::make(180, 170, 120, -64, 118, BlockMaterialClass::OpaqueSolid, 0, 10));
        }
    }
    ocean.recomputeBounds();
    MeshBuildOptions cullOpts;
    cullOpts.enableGreedyMeshing = false;
    cullOpts.cullSubmergedBeds = true;
    const auto oceanMesh = TerrainSimplifier::buildMesh(ocean, {}, cullOpts);
    bool hasInwardWall = false;
    for (size_t i = 0; i + 3 < oceanMesh.opaqueVertices.size(); i += 4) {
        const auto& v0 = oceanMesh.opaqueVertices[i];
        const uint8_t face = v0.flagsAndNormal & kVertNormalMask;
        // Border is at x==0/16 or z==0/16; any vertical side face at x in {1,15} or z in {1,15}
        // would be a bogus inward dark cliff wall facing the culled ocean interior.
        if (face >= 2 && face <= 5) {
            if ((v0.x == 1 || v0.x == 15) && (face == 4 || face == 5)) hasInwardWall = true;
            if ((v0.z == 1 || v0.z == 15) && (face == 2 || face == 3)) hasInwardWall = true;
        }
    }
    check(!hasInwardWall,
          "Submerged bed culling emits zero inward cliff walls along ocean chunk rims");

    // 3. Unrecognized block names are tagged kDataFlagUnknownBlock so capture ignores them instead of making grey blobs.
    const auto unk = classifyBedrockBlockName("minecraft:totally_fake_unknown_xyz_block");
    const auto known = classifyBedrockBlockName("minecraft:grass_block");
    check((unk.flags & kDataFlagUnknownBlock) != 0 &&
          (known.flags & kDataFlagUnknownBlock) == 0,
          "classifyBedrockBlockName tags unrecognized blocks with kDataFlagUnknownBlock");

    // 4. Perimeter skirts keep top surface color (no dark grey outline band on green terrain).
    LodSectionData island;
    island.pos = {LodLevel::Lod0, 0, 0};
    for (int x = 0; x < kSectionCells; ++x) {
        for (int z = 0; z < kSectionCells; ++z) {
            island.at(x, z).spans.push_back(
                FullDataPoint::make(88, 172, 64, -64, 144, BlockMaterialClass::OpaqueSolid, kDataFlagGrassSide, 15));
        }
    }
    island.recomputeBounds();
    const auto islandMesh = TerrainSimplifier::buildMesh(island, {}, {});
    bool foundSkirt = false;
    bool skirtIsGreen = true;
    for (size_t i = 0; i + 3 < islandMesh.opaqueVertices.size(); i += 4) {
        const auto& v0 = islandMesh.opaqueVertices[i];
        if ((v0.flagsAndNormal & kVertSkirtBit) != 0) {
            foundSkirt = true;
            if (!(v0.g > v0.r + 30 && v0.g > v0.b + 30)) {
                skirtIsGreen = false;
            }
        }
    }
    check(foundSkirt && skirtIsGreen,
          "Perimeter skirts preserve green surface hue instead of turning into dark grey wireframe rims");
}

void testV270MaskAndGreyFixes() {
    std::cout << "\n[28] v2.7.0 Verified-Solid Hiding, Blank Fill, nearClip Dead-Code Fix & SaveReader Unknown Block Skip\n";

    auto makeFlatLod0 = [](int cx, int cz, int topY = 64) {
        LodSectionData s;
        s.pos = {LodLevel::Lod0, cx, cz};
        for (int x = 0; x < kSectionCells; ++x) {
            for (int z = 0; z < kSectionCells; ++z) {
                s.at(x, z).spans.push_back(
                    FullDataPoint::make(96, 168, 72, 0, topY, BlockMaterialClass::OpaqueSolid, 0, 15));
            }
        }
        s.recomputeBounds();
        return std::make_shared<LodSectionMesh>(TerrainSimplifier::buildMesh(s, {}, {}));
    };

    static std::vector<float> sYs27;
    TessellatorFns fns{};
    fns.begin = [](void*, void*, int, int, int) {};
    fns.color = [](void*, float, float, float, float) {};
    fns.vertex = [](void*, float, float y, float) { sYs27.push_back(y); };
    fns.renderMeshImmediately2 = [](void*, void*, void*, char*) {};

    alignas(16) std::array<std::byte, 64> fakeSc{};
    alignas(16) std::array<std::byte, 32> fakeCol{};
    void* colPtr = fakeCol.data();
    std::memcpy(fakeSc.data() + 0x30, &colPtr, sizeof(colPtr));
    int fakeMat = 1;

    // 1. nearClip dead-code fix: loadedGrid == nullptr + non-null isChunkLoaded returning false
    //    must STILL hide chunks inside vanilla render distance when fillBlankLoadedChunks == false.
    {
        LodRenderer r;
        std::vector<std::shared_ptr<LodSectionMesh>> secs = {makeFlatLod0(1, 0, 64)}; // center=(24,8), ~24m from cam
        r.cacheMeshesForTessellator(secs, 1);
        RenderViewParams rv;
        rv.valid = true;
        rv.cameraPos = {0.0, 90.0, 8.0};
        rv.vanillaRenderDistance = 128.0f;
        rv.fogStart = 256.0f;
        rv.fogEnd = 512.0f;
        LodConfig cfg;
        cfg.fillBlankLoadedChunks = false;
        cfg.lodRenderDistanceBlocks = 256;
        sYs27.clear();
        RuntimeStats rs{};
        auto alwaysFalse = [](int, int) noexcept { return false; };
        r.renderViaTessellator(rv, cfg, fakeSc.data(), &fakeMat, &fakeMat, fns, rs, alwaysFalse, nullptr);
        check(rs.submittedOpaqueTriangles == 0 && sYs27.empty(),
              "nearClip hides chunks inside vanilla radius when loadedGrid is null even with non-null callback");
    }

    // 2. With fillBlankLoadedChunks=true: verified-solid chunk (mark) is ALWAYS 100% hidden,
    //    while raw/unverified chunk (markRaw) IS drawn with deeper -Y offset (no hole!).
    {
        LodRenderer rVerified;
        std::vector<std::shared_ptr<LodSectionMesh>> vSecs = {makeFlatLod0(2, 0, 64)};
        rVerified.cacheMeshesForTessellator(vSecs, 1);

        LodRenderer rRaw;
        std::vector<std::shared_ptr<LodSectionMesh>> rSecs = {makeFlatLod0(3, 0, 64)};
        rRaw.cacheMeshesForTessellator(rSecs, 1);

        LoadedChunkGrid grid;
        grid.reset(2, 0);
        grid.mark(2, 0);    // Verified solid -> MUST hide
        grid.markRaw(3, 0); // Blank/unverified -> MUST draw with -0.55 bias

        RenderViewParams rv;
        rv.valid = true;
        rv.cameraPos = {0.0, 88.0, 8.0};
        rv.vanillaRenderDistance = 128.0f;
        rv.fogStart = 256.0f;
        rv.fogEnd = 512.0f;
        LodConfig cfg;
        cfg.fillBlankLoadedChunks = true;
        cfg.lodDepthBias = 0.06f;
        cfg.lodRenderDistanceBlocks = 256;

        sYs27.clear();
        RuntimeStats rsV{};
        rVerified.renderViaTessellator(rv, cfg, fakeSc.data(), &fakeMat, &fakeMat, fns, rsV, nullptr, &grid);

        sYs27.clear();
        RuntimeStats rsR{};
        rRaw.renderViaTessellator(rv, cfg, fakeSc.data(), &fakeMat, &fakeMat, fns, rsR, nullptr, &grid);
        const float expectedRelTop = 64.0f - 88.0f;
        check(rsV.submittedOpaqueTriangles == 0 &&
              rsR.submittedOpaqueTriangles > 0 &&
              !sYs27.empty() && sYs27[0] < expectedRelTop - 0.50f,
              "fillBlankLoadedChunks=true hides verified-solid LOD0 (0 tris) while filling raw blank LOD0 below -0.50Y",
              "verTris=" + std::to_string(rsV.submittedOpaqueTriangles) +
              " rawTris=" + std::to_string(rsR.submittedOpaqueTriangles));
    }

    // 3. Raw-only grid (valid==false, hasRaw==true) still fills blank LOD0 chunks with zero holes.
    {
        LodRenderer r;
        std::vector<std::shared_ptr<LodSectionMesh>> secs = {makeFlatLod0(2, 0, 64)};
        r.cacheMeshesForTessellator(secs, 1);
        LoadedChunkGrid rawOnly;
        rawOnly.reset(2, 0);
        rawOnly.markRaw(2, 0);
        check(!rawOnly.valid && rawOnly.hasRaw && !rawOnly.contains(2, 0) && rawOnly.isRawLoaded(2, 0),
              "LoadedChunkGrid keeps valid=false and contains()=false when only markRaw() was called");
        RenderViewParams rv;
        rv.valid = true;
        rv.cameraPos = {0.0, 88.0, 8.0};
        rv.vanillaRenderDistance = 128.0f;
        rv.fogStart = 256.0f;
        rv.fogEnd = 512.0f;
        LodConfig cfg;
        cfg.fillBlankLoadedChunks = true;
        cfg.lodRenderDistanceBlocks = 256;
        sYs27.clear();
        RuntimeStats rs{};
        r.renderViaTessellator(rv, cfg, fakeSc.data(), &fakeMat, &fakeMat, fns, rs, nullptr, &rawOnly);
        check(rs.submittedOpaqueTriangles > 0 && !sYs27.empty(),
              "Raw-only LoadedChunkGrid still fills blank LOD0 chunks with fillBlankLoadedChunks=true");
    }

    // 4. SaveReader skips kDataFlagUnknownBlock layers and captures real grass underneath (no grey pillar).
    {
        const std::string dir = "/tmp/bedrock_lod_v270_unk_db";
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        std::filesystem::create_directories(dir, ec);

        auto pushLe32 = [](std::vector<uint8_t>& out, uint32_t v) {
            for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
        };
        auto pushLe64 = [](std::vector<uint8_t>& out, uint64_t v) {
            for (int i = 0; i < 8; ++i) out.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
        };
        auto pushVarint = [](std::vector<uint8_t>& out, uint64_t v) {
            while (v >= 128) { out.push_back(static_cast<uint8_t>((v & 127) | 128)); v >>= 7; }
            out.push_back(static_cast<uint8_t>(v));
        };
        auto appendPaletteName = [&](std::vector<uint8_t>& out, const std::string& nm) {
            out.push_back(10); // TAG_Compound
            out.push_back(0); out.push_back(0); // empty compound key
            out.push_back(8); // TAG_String
            out.push_back(4); out.push_back(0); // key len = 4
            out.insert(out.end(), {'n', 'a', 'm', 'e'});
            out.push_back(static_cast<uint8_t>(nm.size() & 0xFF));
            out.push_back(static_cast<uint8_t>((nm.size() >> 8) & 0xFF));
            out.insert(out.end(), nm.begin(), nm.end());
            out.push_back(0); // TAG_End
        };

        // Version 8 sub-chunk, 1 storage, 1-bit palette: index 0 = grass_block (y=0..7), index 1 = unknown block (y=8..15)
        std::vector<uint8_t> sub;
        sub.push_back(8); // subchunk version
        sub.push_back(1); // storage count
        sub.push_back(static_cast<uint8_t>(1 << 1)); // bits=1, persistent=0
        for (int i = 0; i < 4096; i += 32) {
            uint32_t word = 0;
            for (int b = 0; b < 32; ++b) {
                const int y = (i + b) & 15;
                if (y >= 8) word |= (1u << b);
            }
            pushLe32(sub, word);
        }
        pushLe32(sub, 2); // palette count
        appendPaletteName(sub, "minecraft:grass_block");
        appendPaletteName(sub, "minecraft:mystery_unknown_12671_blob");

        std::vector<uint8_t> key(10);
        const int32_t kCx = 4, kCz = 5;
        std::memcpy(key.data(), &kCx, 4);
        std::memcpy(key.data() + 4, &kCz, 4);
        key[8] = 47;
        key[9] = 4; // subchunk Y=4 (blocks 64..79)
        std::vector<uint8_t> batch;
        pushLe64(batch, 1);
        pushLe32(batch, 1);
        batch.push_back(1);
        pushVarint(batch, key.size());
        batch.insert(batch.end(), key.begin(), key.end());
        pushVarint(batch, sub.size());
        batch.insert(batch.end(), sub.begin(), sub.end());
        std::vector<uint8_t> logFile;
        pushLe32(logFile, 0);
        logFile.push_back(static_cast<uint8_t>(batch.size() & 0xFF));
        logFile.push_back(static_cast<uint8_t>((batch.size() >> 8) & 0xFF));
        logFile.push_back(1);
        logFile.insert(logFile.end(), batch.begin(), batch.end());
        if (FILE* fp = std::fopen((dir + "/000001.log").c_str(), "wb")) {
            std::fwrite(logFile.data(), 1, logFile.size(), fp);
            std::fclose(fp);
        }
        std::atomic<bool> cancel{false};
        std::shared_ptr<LodSectionData> got;
        readSavedChunks(dir, 4, 5, 1, [&](std::shared_ptr<LodSectionData> s) { got = std::move(s); }, cancel);
        std::filesystem::remove_all(dir, ec);
        bool pickedGrass = false;
        if (got) {
            const auto* top = got->at(0, 0).topOpaque();
            pickedGrass = (top != nullptr) &&
                          (top->maxY() - 1 == 71) &&
                          ((top->flags() & kDataFlagUnknownBlock) == 0) &&
                          (top->g() > top->r() + 15);
        }
        check(pickedGrass,
              "SaveReader skips kDataFlagUnknownBlock layer and emits green grass underneath instead of grey pillar");
    }
}

} // namespace

void testVanillaTerrainHeights() {
    // Surface Y read from real Java chunk dumps (Pumpkin-MC test assets, noise stage).
    struct Sample { uint64_t seed; int x, z, y; };
    const Sample samples[] = {
        {0, 0, 0, 55}, {0, 5, 11, 62}, {0, 9, 2, 58},
        {0, -9520, 8704, 83}, {0, -9515, 8715, 78}, {0, -9505, 8719, 71}, {0, -9511, 8706, 79},
        {13579, -96, 176, 63}, {13579, -91, 187, 63},
    };
    int wrong = 0;
    std::string detail;
    for (const auto& s : samples) {
        const TerrainDensity terrain(s.seed);
        const int y = terrain.surfaceY(s.x, s.z);
        if (y != s.y) {
            ++wrong;
            detail += std::to_string(s.x) + "," + std::to_string(s.z) + " got " + std::to_string(y) + " want " + std::to_string(s.y) + "; ";
        }
    }
    check(wrong == 0, "Terrain heights match real Minecraft chunks", detail);
}

void testBlockTexturesAndTrees() {
    std::cout << "\n[2.17] Block textures, trees and detail rings\n";
    check(tex::blockTexture("minecraft:cherry_wood") == tex::LogCherry &&
              tex::blockTexture("minecraft:cherry_planks") == tex::PlanksCherry &&
              tex::blockTexture("minecraft:dark_oak_log") == tex::LogDarkOak &&
              tex::blockTexture("minecraft:pale_oak_leaves") == tex::LeavesPaleOak &&
              tex::blockTexture("minecraft:red_sandstone") == tex::RedSandstoneTop &&
              tex::blockTexture("minecraft:red_terracotta") == tex::RedTerracotta &&
              tex::blockTexture("minecraft:mud") == tex::Mud &&
              tex::blockTexture("minecraft:grass_block") == 0 && tex::blockTexture("minecraft:sand") == 0,
          "block names pick their own texture layer");

    auto saved = std::make_unique<LodSectionData>();
    saved->pos = {LodLevel::Lod0, 0, 0};
    auto& col = saved->at(3, 4);
    col.spans.push_back(FullDataPoint::make(208, 166, 160, 0, 70, BlockMaterialClass::OpaqueSolid, 0, 15));
    col.groundTex = tex::LogCherry;
    col.leafTex = tex::LeavesCherry;
    const auto bytes = lod_codec::encodeSection(*saved);
    auto back = std::make_unique<LodSectionData>();
    check(lod_codec::decodeSection(bytes.data(), bytes.size(), *back) && back->at(3, 4).groundTex == tex::LogCherry &&
              back->at(3, 4).leafTex == tex::LeavesCherry,
          "the cache keeps each column's textures");

    const WorldGenLod gen(12345, 1);
    size_t trees[4]{}, quads = 0, triangles3 = 0;
    for (int level = 0; level < 4; ++level) {
        for (int sx = -24; sx < 24; sx += 2) {
            for (int sz = -24; sz < 24; sz += 2) {
                const auto section = gen.generateSection({static_cast<LodLevel>(level), sx >> level, sz >> level}, 1, false);
                trees[level] += section.trees.size();
                if (level == 0) quads += TerrainSimplifier::buildMesh(section, {}, {}).opaqueTriangleCount() / 2;
            }
        }
    }
    (void)triangles3;
    std::cout << "  trees per level " << trees[0] << " " << trees[1] << " " << trees[2] << " " << trees[3]
              << ", LOD0 quads " << quads << "\n";
    check(trees[0] > 0 && trees[1] > 0 && trees[2] > 0 && trees[3] == 0,
          "trees stay past full detail and stop at the fourth level");
    const size_t full = trees::quads(trees::Species::Oak, 5, 0, 0).size();
    const size_t mid = trees::quads(trees::Species::Oak, 5, 0, 1).size();
    const size_t low = trees::quads(trees::Species::Oak, 5, 0, 2).size();
    check(full > mid && mid > low && low <= 10, "farther trees use fewer faces");

    check(tex::blockTexture("minecraft:white_wool") >= tex::kLayers && tex::blockTexture("minecraft:oak_stairs") >= tex::kLayers &&
              tex::blockTexture("minecraft:torch") == 0 && tex::decorTexture("minecraft:pink_petals") != 0 &&
              tex::decorTexture("minecraft:vine") != 0 && tex::decorTexture("minecraft:white_wool") == 0 &&
              tex::flatDecor(tex::decorTexture("minecraft:pink_petals")),
          "every vanilla block has its texture; plants are decorations");

    auto slab = std::make_unique<LodSectionData>();
    slab->pos = {LodLevel::Lod0, 0, 0};
    for (auto& c : slab->columns)
        c.spans.push_back(FullDataPoint::make(128, 128, 128, 0, 70, BlockMaterialClass::OpaqueSolid, 0, 15, kDataFlagHalf));
    slab->recomputeBounds();
    const auto halfMesh = TerrainSimplifier::buildMesh(*slab, {}, {});
    bool lowered = false;
    for (const auto& v : halfMesh.opaqueVertices) lowered |= v.y == 70 && (v.half & 2);
    check(lowered, "slab tops sit half a block lower");

    check(sectionBehindCamera(0, -400, 16, 0, 1, 0, 1.6f) && !sectionBehindCamera(0, -400, 16, 0, 1, 60, 1.6f) &&
              !sectionBehindCamera(400, 100, 16, 0, 1, 0, 1.6f),
          "only clearly hidden sections are skipped, and none when looking down");
    check(chunkWithinGameView(60, 0, 20, 128) && !chunkWithinGameView(60, 0, 150, 128),
          "high in the air the LOD stays under chunks the game cannot draw");

    auto fader = std::make_unique<ChunkFader>();
    LoadedChunkGrid real;
    real.reset(0, 0);
    real.mark(2, 3);
    auto frame = real;
    fader->apply(frame, 0.1f);
    const bool stillThere = !frame.contains(2, 3) && fader->texels[3 * 64 + 2] < 255 && fader->texels[3 * 64 + 2] > 0;
    for (int i = 0; i < 12; ++i) frame = real, fader->apply(frame, 0.1f);
    const bool gone = frame.contains(2, 3) && fader->texels[3 * 64 + 2] == 0;
    frame.reset(0, 0);
    fader->apply(frame, 0.1f);
    check(stillThere && gone && fader->texels[3 * 64 + 2] > 0 && fader->texels[3 * 64 + 2] < 255,
          "a chunk's LOD dissolves out when the real one arrives and back in when it leaves");

    // The sliders decide which level is used where.
    LodConfig cfg;
    cfg.lodRenderDistanceBlocks = 1024;
    cfg.detailFullBlocks = 20;
    cfg.detailMediumBlocks = 150;
    cfg.detailLowBlocks = 300;
    cfg.enableDistantWorldGen = true;
    cfg.dynamicQualityScaling = false;
    LodManager manager(cfg);
    manager.update({8.0, 80.0, 8.0}, 96.0f, 0.0f);
    double farthest[kMaxLodLevels]{}, nearest[kMaxLodLevels];
    std::fill(nearest, nearest + kMaxLodLevels, 1e9);
    for (const auto& p : manager.getActiveSections()) {
        const double span = sectionSpanBlocks(p.level);
        const double dx = std::clamp(8.0, double(p.worldMinX()), p.worldMinX() + span) - 8.0;
        const double dz = std::clamp(8.0, double(p.worldMinZ()), p.worldMinZ() + span) - 8.0;
        const int l = static_cast<int>(p.level);
        farthest[l] = std::max(farthest[l], std::hypot(dx, dz));
        nearest[l] = std::min(nearest[l], std::hypot(dx, dz));
    }
    for (int l = 0; l < kMaxLodLevels; ++l) std::cout << "  level " << l << ": " << nearest[l] << " - " << farthest[l] << "\n";
    // edges = 96 (real chunks) + 20 / 150 / 300
    check(farthest[0] < 116 + 48 && nearest[1] >= 110 && nearest[2] >= 238 && nearest[3] >= 388,
          "detail drops at the distances set by the sliders");
    cfg.detailMediumBlocks = 16;  // below full: full wins
    manager.updateConfig(cfg);
    manager.update({8.0, 80.0, 8.0}, 96.0f, 0.0f);
    check(!manager.getActiveSections().empty(), "out of order sliders still give a full ring set");
}

int main() {
    testVanillaTerrainHeights();
    std::cout << "=== BedrockLOD Standalone Unit Test & Benchmark Suite ===\n";
    testRebuildGate();
    testDistantOceanIsCheap();
    testBlockTexturesAndTrees();
    testSeedFromMemory();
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
    testV210SaveReaderAndMc264WorldGen();
    testV211TransitionRetentionNoHolesAndNearDetail();
    testV212RegressionFixes();
    testV220EmptyChunkDetailAndHooks();
    testV230Fixes();
    testV240WaterBudgetLandReachAndHookGuard();
    testV250MeshAndRendererOpts();
    testV260FixesAndPreset();
    testV270MaskAndGreyFixes();
    {
        DataColumn col;
        col.groundTex = 7;
        col.spans.push_back(FullDataPoint::make(100, 160, 60, 0, 70, BlockMaterialClass::OpaqueSolid, 0, 15, kDataFlagGrassSide));
        coverWithSnow(col);
        const auto* top = col.topOpaque();
        const bool ok = top && top->maxY() == 70 && top->r() == 238 && (top->flags() & kDataFlagSnowCliff) && col.groundTex == 0;
        if (ok) ++gPassed;
        else { ++gFailed; std::cout << "[FAIL] snow layer covers the ground\n"; }
    }
    {
        LodSectionData sec;
        sec.pos = {LodLevel::Lod0, 0, 0};
        for (int x = 0; x < 16; ++x) {
            for (int z = 0; z < 16; ++z) {
                auto& c = sec.at(x, z);
                c.spans.push_back(FullDataPoint::make(100, 160, 60, 0, 70, BlockMaterialClass::OpaqueSolid, 0, 15, kDataFlagGrassSide));
                c.decorTex = tex::decorTexture("leaf_litter");
            }
        }
        sec.recomputeBounds();
        const auto mesh = TerrainSimplifier::buildMesh(sec, {}, {});
        bool painted = false, separate = false;
        for (const auto& v : mesh.opaqueVertices) {
            const int face = v.flagsAndNormal & kVertNormalMask;
            if (face == 1 && (v.half & kHalfOverlayBit)) painted = (v.topR | (v.topG << 8)) == tex::decorTexture("leaf_litter");
            if (face == 7) separate = true;
        }
        if (painted && !separate) ++gPassed;
        else { ++gFailed; std::cout << "[FAIL] leaf litter is painted on the block top\n"; }
    }
    std::cout << "=== Results: " << gPassed << " passed, " << gFailed << " failed ===\n";
    return (gFailed == 0) ? 0 : 1;
}
