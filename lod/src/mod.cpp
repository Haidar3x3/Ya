#include <chrono>
#include <fstream>
#include <algorithm>
#include "bedrock_lod/chunk_fade.hpp"
#include "bedrock_lod/rebuild_gate.hpp"
#include "bedrock_lod/pack_colors.hpp"
#include "bedrock_lod/textured_draw.hpp"
#include "bedrock_lod/save_reader.hpp"
#include "bedrock_lod/mod.hpp"
#include "bedrock_lod/bedrock_hooks.hpp"
#include "bedrock_lod/platform_android.hpp"
#include "bedrock_lod/worldgen_lod.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <map>
#include <sstream>

#if defined(__ANDROID__) && defined(BEDROCK_LOD_USE_PRELOADER)
#include <dlfcn.h>
#include <pl/ModMenu.hpp>
#include <pl/ModMenuConfig.hpp>
#endif

namespace bedrock_lod {
namespace {

#if defined(__ANDROID__) && defined(BEDROCK_LOD_USE_PRELOADER)
constexpr const char* kModMenuModuleId = "bedrock_lod.terrain";

bool parseBoolStr(std::string_view v) noexcept {
    return v == "true" || v == "1" || v == "True" || v == "TRUE";
}

std::string formatFloatShort(float v) {
    std::ostringstream os;
    os << std::fixed << std::setprecision(2) << v;
    return os.str();
}

// Resolve pl::modmenu::setConfigSchemaJson dynamically so libbedrock_lod.so still loads
// cleanly on older libpreloader.so builds that do not export the V2 schema setter.
bool pushModMenuSchemaV2IfAvailable(std::string_view moduleId, std::string_view schemaJson) {
    using SetSchemaFn = bool (*)(std::string_view, std::string_view);
    static constexpr const char* kSym =
        "_ZN2pl7modmenu19setConfigSchemaJsonENSt6__ndk117basic_string_viewIcNS1_11char_traitsIcEEEES4_";
    void* sym = dlsym(RTLD_DEFAULT, kSym);
    if (!sym) {
        void* handle = dlopen("libpreloader.so", RTLD_NOLOAD | RTLD_LAZY);
        if (handle) sym = dlsym(handle, kSym);
    }
    if (!sym) return false;
    auto fn = reinterpret_cast<SetSchemaFn>(sym);
    return fn(moduleId, schemaJson);
}

std::string buildModMenuSchemaJsonV2(const LodConfig& cfg) {
    using pl::modmenu::ConfigControlTypeV2;
    using pl::modmenu::ConfigNodeV2;
    pl::modmenu::ConfigSchemaBuilder b;
    b.defaultCategory("general")
     .category("general", "Terrain & Distance", "LOD range rings, world generation, and seed controls.")
     .category("visuals", "Visuals & Z-Fighting", "Depth bias, water inset, skirts, cliffs, and fog blend.")
     .category("capture", "Chunk Capture", "Live BlockSource capture and empty-chunk filtering.")
     .category("performance", "Performance", "Mobile frame budgets and caching.");

    auto makeNode = [](const char* key, const char* cat, const char* title, const char* desc,
                       ConfigControlTypeV2 type, std::string curVal,
                       const char* minV = "", const char* maxV = "", const char* stepV = "") {
        ConfigNodeV2 n;
        n.id = key;
        n.key = key;
        n.category = cat;
        n.title = title;
        n.description = desc;
        n.type = type;
        n.defaultValue = curVal;
        n.currentValue = std::move(curVal);
        n.hasCurrentValue = true;
        if (minV[0]) n.minValue = minV;
        if (maxV[0]) n.maxValue = maxV;
        if (stepV[0]) n.step = stepV;
        return n;
    };

    b.node(makeNode("lodBrightnessPercent", "general", "LOD Brightness (%)", "Match LOD colour to real terrain.",
                    ConfigControlTypeV2::SliderInt, std::to_string(cfg.lodBrightnessPercent), "50", "130", "1"));
    b.node(makeNode("hideRadiusChunks", "general", "Hide LOD Within (0 = auto)", "0 = follow your render distance.",
                    ConfigControlTypeV2::SliderInt, std::to_string(cfg.hideRadiusChunks), "0", "28", "1"));
    b.node(makeNode("realTextures", "general", "Real Textures (experimental)", "Block textures on LOD. Simple / Fancy graphics only.",
                    ConfigControlTypeV2::Toggle, cfg.realTextures ? "true" : "false"));
    b.node(makeNode("applyRecommendedPreset", "general", "Apply Recommended Preset", "Sets balanced v2.7.0 defaults (512m, 40k quads, verify solid + fill blank).",
                    ConfigControlTypeV2::Button, "true"));
    b.node(makeNode("lodRenderDistanceBlocks", "general", "Max LOD Distance", "Maximum horizon radius in blocks (up to 4096).",
                    ConfigControlTypeV2::SliderInt, std::to_string(cfg.lodRenderDistanceBlocks), "128", "4096", "32"));
    b.node(makeNode("detailFullBlocks", "general", "Full Detail Up To", "Blocks past your real chunks. Plants only show in full detail.",
                    ConfigControlTypeV2::SliderInt, std::to_string(cfg.detailFullBlocks), "16", "512", "2"));
    b.node(makeNode("detailMediumBlocks", "general", "Medium Detail Up To", "2-block detail until here.",
                    ConfigControlTypeV2::SliderInt, std::to_string(cfg.detailMediumBlocks), "16", "1024", "2"));
    b.node(makeNode("detailLowBlocks", "general", "Low Detail Up To", "4-block detail until here, very low beyond.",
                    ConfigControlTypeV2::SliderInt, std::to_string(cfg.detailLowBlocks), "16", "2048", "2"));
    b.node(makeNode("enableDistantWorldGen", "general", "Generate Distant Terrain", "Synthesize unvisited Overworld terrain with cubiomes 26.4.",
                    ConfigControlTypeV2::Toggle, cfg.enableDistantWorldGen ? "true" : "false"));
    b.node(makeNode("enableBorderStitching", "general", "Stitch Real Chunk Borders", "Smoothly anchor generated height near real captured chunks.",
                    ConfigControlTypeV2::Toggle, cfg.enableBorderStitching ? "true" : "false"));
    b.node(makeNode("autoPauseNonOverworld", "general", "Pause Gen in Nether/End", "Disable Overworld generation outside the Overworld.",
                    ConfigControlTypeV2::Toggle, cfg.autoPauseNonOverworld ? "true" : "false"));
    b.node(makeNode("worldSeedOverride", "general", "World Seed", "Set to 'auto' or enter a numeric/text seed.",
                    ConfigControlTypeV2::Text, cfg.worldSeedOverride));
    b.node(makeNode("rescanWorldSeed", "general", "Auto-detect Seed / Regenerate", "Re-read level.dat and refresh horizon.",
                    ConfigControlTypeV2::Button, "true"));

    b.node(makeNode("lodDepthBias", "visuals", "Anti-Z-Fighting Depth Bias", "Downward bias (blocks) preventing coplanar flicker.",
                    ConfigControlTypeV2::SliderFloat, formatFloatShort(cfg.lodDepthBias), "0.00", "0.50", "0.01"));
    b.node(makeNode("waterLevelInset", "visuals", "Water Surface Inset", "Drops water slightly below integer block top.",
                    ConfigControlTypeV2::SliderFloat, formatFloatShort(cfg.waterLevelInset), "0.00", "0.25", "0.01"));
    b.node(makeNode("skirtInsetBlocks", "visuals", "Skirt Inward Inset", "Pulls boundary skirts inward from chunk edges.",
                    ConfigControlTypeV2::SliderFloat, formatFloatShort(cfg.skirtInsetBlocks), "0.00", "0.25", "0.01"));
    b.node(makeNode("enableVerticalGreedyMeshing", "visuals", "Vertical Greedy Cliffs", "1D-merges adjacent cliff walls and skirts.",
                    ConfigControlTypeV2::Toggle, cfg.enableVerticalGreedyMeshing ? "true" : "false"));
    b.node(makeNode("enableGreedyMeshing", "visuals", "Greedy Top Meshing", "Merges coplanar matching top faces.",
                    ConfigControlTypeV2::Toggle, cfg.enableGreedyMeshing ? "true" : "false"));
    b.node(makeNode("enableSkirts", "visuals", "Boundary Skirts", "Closes cracks between neighboring LOD levels.",
                    ConfigControlTypeV2::Toggle, cfg.enableSkirts ? "true" : "false"));
    b.node(makeNode("enableWaterPass", "visuals", "Water Pass", "Renders separate distant water layer.",
                    ConfigControlTypeV2::Toggle, cfg.enableWaterPass ? "true" : "false"));
    b.node(makeNode("biomeBlendRadius", "visuals", "Biome Color Blend", "0..2 neighbor biome color smoothing.",
                    ConfigControlTypeV2::SliderInt, std::to_string(cfg.biomeBlendRadius), "0", "2", "1"));
    b.node(makeNode("enableMicroTexture", "visuals", "Voxel Micro-Texture", "Adds crisp procedural voxel grain to greedy quads.",
                    ConfigControlTypeV2::Toggle, cfg.enableMicroTexture ? "true" : "false"));
    b.node(makeNode("colorVibrance", "visuals", "Color Vibrance", "Boosts chroma (0.80-1.40) so distant terrain isn't washed out.",
                    ConfigControlTypeV2::SliderFloat, formatFloatShort(cfg.colorVibrance), "0.80", "1.40", "0.02"));
    b.node(makeNode("enableFogOverride", "visuals", "Extend Vanilla Fog", "Pushes Bedrock near fog outward.",
                    ConfigControlTypeV2::Toggle, cfg.enableFogOverride ? "true" : "false"));
    b.node(makeNode("enableFogHandover", "visuals", "Atmospheric Fog Blend", "Blends distant quads into sky fog.",
                    ConfigControlTypeV2::Toggle, cfg.enableFogHandover ? "true" : "false"));
    b.node(makeNode("fadeStartRatio", "visuals", "Near Fade Start Ratio", "Handover fade ratio outside vanilla distance.",
                    ConfigControlTypeV2::SliderFloat, formatFloatShort(cfg.fadeStartRatio), "0.50", "1.30", "0.02"));

    b.node(makeNode("enableChunkCapture", "capture", "Live Terrain Capture", "Captures real loaded BlockSource chunks.",
                    ConfigControlTypeV2::Toggle, cfg.enableChunkCapture ? "true" : "false"));
    b.node(makeNode("strictChunkSolidCheck", "capture", "Verify Solid Chunks", "Verify real terrain before hiding LOD so blank chunks never leave holes.",
                    ConfigControlTypeV2::Toggle, cfg.strictChunkSolidCheck ? "true" : "false"));
    b.node(makeNode("fillBlankLoadedChunks", "capture", "Fill Blank Loaded Chunks", "Draws depth-biased LOD0 under blank/unverified chunks while always hiding verified real chunks.",
                    ConfigControlTypeV2::Toggle, cfg.fillBlankLoadedChunks ? "true" : "false"));
    b.node(makeNode("emptyChunkRetryTicks", "capture", "Empty Chunk Retry (ticks)", "Delay before retrying unpopulated chunks.",
                    ConfigControlTypeV2::SliderInt, std::to_string(cfg.emptyChunkRetryTicks), "10", "200", "10"));
    b.node(makeNode("chunkCaptureBudgetPerTick", "capture", "Chunks Scanned / Tick", "Max chunks captured each tick.",
                    ConfigControlTypeV2::SliderInt, std::to_string(cfg.chunkCaptureBudgetPerTick), "1", "8", "1"));
    b.node(makeNode("enableStructureScan", "capture", "Scan Structures & Spawners", "Passive crossplay structure detection.",
                    ConfigControlTypeV2::Toggle, cfg.enableStructureScan ? "true" : "false"));
    b.node(makeNode("autoCrackWhenEnoughBits", "capture", "Auto-Crack Java Seed (40b)", "Runs lifter when >= 40 bits collected.",
                    ConfigControlTypeV2::Toggle, cfg.autoCrackWhenEnoughBits ? "true" : "false"));
    b.node(makeNode("runSeedCracker", "capture", "Run Crossplay Seed Cracker", "Start solver manually.",
                    ConfigControlTypeV2::Button, "true"));
    b.node(makeNode("clearSeedScan", "capture", "Clear Seed Observations", "Delete saved structure observations.",
                    ConfigControlTypeV2::Button, "true"));

    b.node(makeNode("maxQuadsPerFrame", "performance", "Max Quads / Frame", "Caps submitted RenderDragon quads per frame.",
                    ConfigControlTypeV2::SliderInt, std::to_string(cfg.maxQuadsPerFrame), "4000", "80000", "2000"));
    b.node(makeNode("clearLodCache", "performance", "Clear Saved LOD Cache", "Deletes .blod cache and regenerates horizon.",
                    ConfigControlTypeV2::Button, "true"));
    return b.toJson();
}
#endif

} // namespace

namespace {

// Settings the user changed in the menu live next to the worlds, outside the mod folder,
// so they survive updating or deleting the mod. Untouched settings follow the new defaults.
std::string gUserSettingsPath;

std::map<std::string, std::string> readUserSettings() {
    std::map<std::string, std::string> out;
    std::ifstream in(gUserSettingsPath);
    for (std::string line; std::getline(in, line);) {
        const size_t q1 = line.find('"');
        const size_t q2 = (q1 == std::string::npos) ? q1 : line.find('"', q1 + 1);
        const size_t colon = (q2 == std::string::npos) ? q2 : line.find(':', q2);
        if (colon == std::string::npos) continue;
        std::string value = line.substr(colon + 1);
        while (!value.empty() && (value.back() == ',' || value.back() == ' ' || value.back() == '\r')) value.pop_back();
        while (!value.empty() && value.front() == ' ') value.erase(0, 1);
        out[line.substr(q1 + 1, q2 - q1 - 1)] = value;
    }
    return out;
}

void rememberUserSetting(std::string_view key, std::string_view value) {
    auto all = readUserSettings();
    const std::string v(value);
    const bool raw = v == "true" || v == "false" ||
                     (!v.empty() && v.find_first_not_of("-.0123456789") == std::string::npos &&
                      key != "worldSeedOverride");
    all[std::string(key)] = raw ? v : "\"" + v + "\"";
    std::ofstream out(gUserSettingsPath, std::ios::trunc);
    out << "{\n";
    size_t n = 0;
    for (const auto& [k, val] : all) {
        out << "  \"" << k << "\": " << val << (++n < all.size() ? ",\n" : "\n");
    }
    out << "}\n";
}

int readFieldOfView(const std::vector<std::string>& worldsDirs) {
    for (const auto& worlds : worldsDirs) {
        std::ifstream in(std::filesystem::path(worlds).parent_path() / "minecraftpe" / "options.txt");
        for (std::string line; std::getline(in, line);) {
            if (line.rfind("gfx_field_of_view:", 0) == 0) return std::atoi(line.c_str() + 18);
        }
    }
    return 0;
}

int readViewDistanceChunks(const std::vector<std::string>& worldsDirs) {
    for (const auto& worlds : worldsDirs) {
        std::ifstream in(std::filesystem::path(worlds).parent_path() / "minecraftpe" / "options.txt");
        for (std::string line; std::getline(in, line);) {
            if (line.rfind("gfx_viewdistance:", 0) != 0) continue;
            const int v = std::atoi(line.c_str() + 17);
            const int chunks = v > 96 ? v / 16 : v;  // stored in blocks
            return (chunks >= 4 && chunks <= 96) ? chunks : 0;
        }
    }
    return 0;
}

} // namespace

BedrockLodMod& BedrockLodMod::instance() {
    static BedrockLodMod inst;
    return inst;
}

BedrockLodMod::BedrockLodMod() = default;

BedrockLodMod::~BedrockLodMod() {
    stopSeedCrackAsync();
    stopSaveScan();
}

bool BedrockLodMod::load() {
#if defined(__ANDROID__) && defined(BEDROCK_LOD_USE_PRELOADER)
    auto* self = ll::mod::NativeMod::current();
    if (self) {
        mConfigDir = self->getConfigDir().string();
        mDataDir   = self->getDataDir().string();
    }
#endif
    if (mConfigDir.empty()) mConfigDir = "config";
    if (mDataDir.empty())   mDataDir   = "data";

    std::error_code ec;
    std::filesystem::create_directories(mConfigDir, ec);
    std::filesystem::create_directories(mDataDir, ec);

    const std::string cfgPath = mConfigDir + "/config.json";
    if (!mConfig.loadFromFile(cfgPath)) {
        mConfig.applyRecommendedPreset();
        mConfig.maxCacheMemoryMB = static_cast<int>(platform::recommendedCacheBudgetMB());
        mConfig.workerThreads    = platform::recommendedWorkerThreads();
        mConfig.saveToFile(cfgPath);
    } else if (mConfig.version < 5) {
        // Migrate older v1..v4 configs to the v2.7.0 Recommended Preset while preserving
        // user seed override and master toggle, and wipe stale .blod cache that may hold
        // old grey unknown-block pillars from earlier versions.
        const std::string savedSeed = mConfig.worldSeedOverride;
        const bool savedEnabled = mConfig.enabled;
        mConfig.applyRecommendedPreset();
        mConfig.worldSeedOverride = savedSeed;
        mConfig.enabled = savedEnabled;
        mConfig.maxCacheMemoryMB = static_cast<int>(platform::recommendedCacheBudgetMB());
        mConfig.workerThreads    = platform::recommendedWorkerThreads();
        mConfig.saveToFile(cfgPath);
        std::filesystem::remove_all(mDataDir + "/lod_cache", ec);
    }

    // Cached far terrain from before 2.12.0 has the old colours baked in.
    const std::string terrainStamp = mDataDir + "/terrain_v5.stamp";
    if (!std::filesystem::exists(terrainStamp, ec)) {
        std::filesystem::remove_all(mDataDir + "/lod_cache", ec);
        std::filesystem::create_directories(mDataDir, ec);
        std::ofstream(terrainStamp) << "3\n";
    }

    for (const auto& entry : std::filesystem::directory_iterator(mDataDir + "/lod_cache", ec)) {
        if (entry.path().extension() == ".blod") std::filesystem::remove(entry.path(), ec);
    }

    gUserSettingsPath = mDataDir + "/user_settings.json";
    for (const auto& worlds : candidateMinecraftWorldsDirs(mConfigDir, mDataDir)) {
        if (std::filesystem::is_directory(worlds, ec)) {
            gUserSettingsPath =
                (std::filesystem::path(worlds).parent_path() / "bedrock_lod_settings.json").string();
            break;
        }
    }
    {
        const auto user = readUserSettings();
        if (!user.empty()) {
            mConfig.loadFromFile(gUserSettingsPath);
            const auto it = user.find("lodRenderDistanceBlocks");
            if (it != user.end()) {
                mConfig.lodRenderDistanceBlocks = std::clamp(std::atoi(it->second.c_str()), 128, 4096);
            }
        }
    }
    // If the game died shortly after real textures were switched on, start with them off.
    {
        std::error_code guardEc;
        const std::string strikesPath = mDataDir + "/textures_strikes";
        int strikes = 0;
        if (std::filesystem::remove(mDataDir + "/textures_guard", guardEc)) {
            std::ifstream(strikesPath) >> strikes;
            std::ofstream(strikesPath) << ++strikes;
        }
        // Closing the game right after launch looks like a crash once; twice in a row is a pattern.
        if (strikes >= 2 && mConfig.realTextures) {
            std::filesystem::remove(strikesPath, guardEc);
            mConfig.realTextures = false;
            rememberUserSetting("realTextures", "false");
            mTexturesDisabledByGuard = true;
        }
    }
    // eglSwapBuffers is unsafe next to RenderDragon/Vulkan.
    mConfig.enableEglHook = false;

    const std::string profilePath = mConfigDir + "/" + mConfig.hookProfilePath;
    bool rewriteProfile = !std::filesystem::exists(profilePath);
    if (!rewriteProfile) {
        std::ifstream in(profilePath);
        std::ostringstream ss;
        ss << in.rdbuf();
        const std::string existing = ss.str();
        if (existing.find("unverified-template") != std::string::npos ||
            existing.find("\"render_level_signature\": \"\"") != std::string::npos) {
            rewriteProfile = true;
        }
    }
    if (rewriteProfile) {
        std::ofstream out(profilePath, std::ios::trunc);
        if (out.is_open()) out << BedrockHooks::defaultHookProfilesJson();
    }

    mManager  = std::make_unique<LodManager>(mConfig);
    mRenderer = std::make_unique<LodRenderer>();
    mManager->setDataDir(mDataDir);
    mManager->useCacheFolder(mCacheFolder = {});  // until the world is known
    mManager->setSectionEvictCallback([this](const SectionPos& p) {
        if (mRenderer) mRenderer->removeSection(p);
    });

    {
        std::lock_guard<std::mutex> lock(mSeedScanMutex);
        if (mSeedScanner.loadFromFile(mDataDir + "/seed_observations.json")) {
            platform::log(platform::LogLevel::Info, "Loaded saved seed scan: %s",
                          mSeedScanner.summaryLine().c_str());
        }
    }

    platform::log(platform::LogLevel::Info,
                  "BedrockLOD v2.21.0 (MC 1.26.71 / 1.26.71.1, cubiomes MC_26_4) loaded (RAM=%d MB, workers=%d, maxDist=%d blocks, maxQuads=%d, worldGen=%d, seedScan=%d, seedMode=%s)",
                  mConfig.maxCacheMemoryMB, mConfig.workerThreads,
                  mConfig.lodRenderDistanceBlocks, mConfig.maxQuadsPerFrame,
                  mConfig.enableDistantWorldGen ? 1 : 0,
                  mConfig.enableStructureScan ? 1 : 0,
                  mConfig.worldSeedOverride.c_str());
    return true;
}

LodConfig BedrockLodMod::effectiveConfig() const {
    LodConfig effective = mConfig;
    if (mConfig.autoPauseNonOverworld && mCurrentDimensionId != 0) effective.enableDistantWorldGen = false;
    // Without the world files the seed is unknown, unless the player typed it in.
    int64_t typed = 0;
    if (mRemoteWorld && !mServerSeed && !parseSeedString(mConfig.worldSeedOverride, typed)) {
        effective.enableDistantWorldGen = false;
    }
    return effective;
}

void BedrockLodMod::setRemoteWorld(bool remote) {
    if (remote == mRemoteWorld || !mManager) return;
    mRemoteWorld = remote;
    mServerSeed.reset();
    mServerName.reset();
    mGuessedLevel = 0;
    mProbedWorld.clear();
    stopSaveScan();
    mLastSaveScanMs = 0.0;
    mManager->updateConfig(effectiveConfig());
    // Every world has its own folder; it is chosen again once this one is known.
    mManager->useCacheFolder(mCacheFolder = {});
    BedrockHooks::resetCapturedHistory();
    refreshWorldSeed(false);
    BedrockHooks::instance().appendDiagLog(remote
        ? "[world] Realm or server: showing only terrain you have visited (type the seed to generate more)"
        : "[world] local world");
}

void BedrockLodMod::updateSeedProbe(const std::string& worldDir) {
    const std::string seedFile = mDataDir + "/seed_path.txt";
    const std::string nameFile = mDataDir + "/name_path.txt";
    const auto log = [](const std::string& line) { BedrockHooks::instance().appendDiagLog(line); };
    if (mSeedProbe.valid()) {
        if (mSeedProbe.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        const SeedLearning learnt = mSeedProbe.get();
        if (!learnt.seed.empty()) seedprobe::save(seedFile, learnt.seed);
        if (!learnt.name.empty()) seedprobe::save(nameFile, learnt.name);
        log("[seed] places holding this world's seed: " + std::to_string(learnt.seed.size()) +
            ", its name: " + std::to_string(learnt.name.size()));
    }
    const uintptr_t player = BedrockHooks::localPlayer();
    if (!player) return;
    const auto image = seedprobe::Image::game();
    std::string type;
    const uintptr_t level = seedprobe::findLevel(player, image, &type);
    if (!worldDir.empty()) {
        // A local world: learn where the game keeps the seed and the name.
        if (worldDir != mProbedWorld) mProbedWorld = worldDir, mProbeTries = 0;
        std::error_code ec;
        if (mProbeTries >= 3 || (mProbeTries > 0 && std::filesystem::exists(seedFile, ec) &&
                                 !seedprobe::load(seedFile).empty())) {
            return;
        }
        BedrockLevelDatInfo info{};
        if (!readBedrockLevelDatFile(worldDir + "/level.dat", info)) return;
        ++mProbeTries;
        log("[seed] looking in memory, level object: " + (level ? type : std::string("not found")));
        mSeedProbe = std::async(std::launch::async, [player, level, info] {
            SeedLearning learnt;
            // Small numbers are too common to search for.
            if (info.seed > 0xFFFF || info.seed < -0xFFFF) learnt.seed = seedprobe::find(player, level, info.seed);
            learnt.name = seedprobe::findText(player, level, info.levelName);
            return learnt;
        });
        return;
    }
    if (!mRemoteWorld) return;
    mServerName = seedprobe::readText(player, level, seedprobe::load(nameFile));
    const auto paths = seedprobe::load(seedFile);
    auto seed = seedprobe::read(player, level, paths);
    const char* how = "learnt path";
    if (!seed) {
        if (mServerSeed && level == mGuessedLevel) return;  // keep the first guess for this world
        seed = seedprobe::guess(level, image);
        how = "guessed from game memory";
        mGuessedLevel = level;
    }
    const std::string report = seed ? "[seed] server seed " + std::to_string(*seed) + " (" + how + ")"
                                    : "[seed] no server seed: level object " + (level ? type : std::string("not found")) +
                                          ", learnt paths " + std::to_string(paths.size());
    if (report != mSeedReport) log(mSeedReport = report);
    if (!seed || seed == mServerSeed) return;  // checked again in case they switched servers
    mServerSeed = seed;
    mManager->updateConfig(effectiveConfig());
    refreshWorldSeed(false);
}

// lod_cache/<world name>_seed<seed>/ with an info.txt, so saved LOD can be told apart.
void BedrockLodMod::updateCacheFolder(const std::string& worldDir) {
    std::string name, folder;
    int64_t seed = 0;
    BedrockLevelDatInfo info{};
    if (!worldDir.empty() && readBedrockLevelDatFile(worldDir + "/level.dat", info)) {
        name = info.levelName;
        seed = mManager->worldSeed();
        folder = LodManager::cacheFolderName(name, seed);
    } else if (worldDir.empty() && mRemoteWorld && mManager->worldSeed() != 0) {
        name = mServerName.value_or("server");
        seed = mManager->worldSeed();
        folder = LodManager::cacheFolderName(name, seed);
    }
    if (folder.empty() && !worldDir.empty()) return;  // level.dat busy: keep what we have
    if (folder == mCacheFolder) return;
    mCacheFolder = folder;
    stopSaveScan();
    mManager->useCacheFolder(folder);
    mLastSaveScanMs = 0.0;
    BedrockHooks::resetCapturedHistory();
    if (folder.empty()) return;
    const std::string dir = mDataDir + "/lod_cache/" + folder;
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    std::ofstream(dir + "/info.txt") << "world: " << name << "\nseed: " << seed
                                     << "\ntype: " << (worldDir.empty() ? "Realm or server" : "local world")
                                     << "\nfolder: " << (worldDir.empty() ? std::string("-") : worldDir)
                                     << "\nlast played (unix time): " << std::time(nullptr) << "\n";
    BedrockHooks::instance().appendDiagLog("[cache] saving LOD in " + dir);
}

void BedrockLodMod::refreshWorldSeed(bool forceLog) {
    if (!mManager) return;

    int64_t resolvedSeed = 0;
    int32_t genType = 1;
    std::string source = "default(0)";

    std::string sourcePath;
    if (parseSeedString(mConfig.worldSeedOverride, resolvedSeed)) {
        source = "manual override";
    } else if (mRemoteWorld) {
        // Never borrow the seed of the last local world.
        resolvedSeed = mServerSeed.value_or(0);
        source = mServerSeed ? "sent by the server" : "unknown";
    } else {
        const auto dirs = candidateMinecraftWorldsDirs(mConfigDir, mDataDir);
        const auto info = detectLatestWorldLevelDat(dirs);
        if (info.valid) {
            resolvedSeed = info.seed;
            genType = info.generatorType;
            sourcePath = info.path;
            source = "level.dat (" + (info.levelName.empty() ? "unnamed" : info.levelName) + ")";
        } else if (forceLog) {
            BedrockHooks::instance().appendDiagLog(
                "[worldgen] No readable level.dat with db/ folder found yet; enter a seed in ModMenu or open a local world (using seed 0).");
        }
    }

    mManager->setWorldSeed(resolvedSeed, genType);
    if (forceLog) {
        const int sx = mHasPlayerPos ? static_cast<int>(std::floor(mLastPlayerPos.x)) : 0;
        const int sz = mHasPlayerPos ? static_cast<int>(std::floor(mLastPlayerPos.z)) : 0;
        WorldGenLod probe(resolvedSeed, genType);
        int sy = 64, biomeId = 0;
        uint8_t pr = 0, pg = 0, pb = 0;
        bool frozen = false, forest = false;
        probe.sampleSurface(sx, sz, sy, biomeId, pr, pg, pb, frozen, forest);
        BedrockHooks::instance().appendDiagLog(
            "[worldgen] Distant Overworld seed=" + std::to_string(resolvedSeed) +
            " generator=" + std::to_string(genType) +
            " source=" + source +
            (sourcePath.empty() ? "" : (" path=" + sourcePath)) +
            " sampleBiome(" + std::to_string(sx) + "," + std::to_string(sz) + ")=" +
            WorldGenLod::biomeName(biomeId) + " y=" + std::to_string(sy) +
            " (MC 26.4 cubiomes; saved & live captured chunks always override)");
    }
}

bool BedrockLodMod::enable() {
    if (mManager) {
        mManager->start();
    }

    BedrockHooks::instance().install(
        mConfig,
        mConfigDir,
        mDataDir,
        [this](int w, int h) { onRenderFrame(w, h); },
        [this](const WorldRenderContext& ctx) { onWorldRender(ctx); },
        [this](std::shared_ptr<LodSectionData> sec) { onCapturedSection(std::move(sec)); },
        [this](const Vec3d& pos) { onPlayerPosUpdate(pos); },
        [this](const StructureObservation& obs) { onStructureFound(obs); },
        [this](const DungeonObservation& obs) { onDungeonFound(obs); },
        [this](int dimId) { onDimensionChanged(dimId); });

    // Auto-detect the active world's real RandomSeed from level.dat (or use manual override).
    refreshWorldSeed(true);

    // Register inside LeviLauncher's official in-game ModMenu so users can tune settings live!
    registerModMenu();

    mEnabled = mConfig.enabled;
    return true;
}

bool BedrockLodMod::disable() {
    mEnabled = false;
    stopSeedCrackAsync();
    stopSaveScan();
    unregisterModMenu();
    BedrockHooks::instance().uninstall();
    if (mManager) mManager->stop();
    if (mRenderer) mRenderer->shutdown();
    platform::log(platform::LogLevel::Info, "BedrockLOD disabled");
    return true;
}

bool BedrockLodMod::unload() {
    disable();
    mRenderer.reset();
    mManager.reset();
    return true;
}

void BedrockLodMod::applyConfigChange(bool rescaleRings) {
    // Keep ring thresholds monotonic whenever Max LOD Distance is dragged in-game.
    const int maxD = std::clamp(mConfig.lodRenderDistanceBlocks, 128, 4096);
    mConfig.lodRenderDistanceBlocks = maxD;
    mConfig.biomeBlendRadius = std::clamp(mConfig.biomeBlendRadius, 0, 2);
    mConfig.colorVibrance = std::clamp(mConfig.colorVibrance, 0.80f, 1.40f);
    mConfig.lodDepthBias = std::clamp(mConfig.lodDepthBias, 0.0f, 0.50f);
    mConfig.waterLevelInset = std::clamp(mConfig.waterLevelInset, 0.0f, 0.25f);
    mConfig.skirtInsetBlocks = std::clamp(mConfig.skirtInsetBlocks, 0.0f, 0.25f);
    mConfig.emptyChunkRetryTicks = std::clamp(mConfig.emptyChunkRetryTicks, 10, 600);

    mConfig.saveToFile(mConfigDir + "/config.json");
    if (mManager) {
        const LodConfig effective = effectiveConfig();
        mManager->updateConfig(effective);
    }
    BedrockHooks::applyLiveConfig(mConfig);
    mEnabled = mConfig.enabled;
    mLastWorldUpdateMs = 0.0; // Force prompt ring refresh next frame.
}

void BedrockLodMod::registerModMenu() {
#if defined(__ANDROID__) && defined(BEDROCK_LOD_USE_PRELOADER)
    if (mModMenuRegistered) return;
    using pl::modmenu::ConfigType;

    // Crucial fix: PreLoader's ModMenuBridge rejects registration if modId != CurrentOwnerModId().
    // Derive the exact owning mod ID from NativeMod::current()->getId() (which equals the directory name).
    std::string ownerModId;
    if (auto* self = ll::mod::NativeMod::current()) {
        ownerModId = self->getId();
    }

    auto onToggleFn = [this](std::string_view, bool enabled) {
        mConfig.enabled = enabled;
        rememberUserSetting("enabled", enabled ? "true" : "false");
        applyConfigChange(false);
        BedrockHooks::instance().appendDiagLog(
            std::string("[modmenu] enabled -> ") + (enabled ? "true" : "false"));
    };

    auto onConfigFn = [this](std::string_view, std::string_view key, std::string_view value) {
        bool rescaleRings = false;
        if (key == "applyRecommendedPreset") {
            std::error_code removeEc;
            std::filesystem::remove(gUserSettingsPath, removeEc);
        } else if (key != "clearLodCache") {
            rememberUserSetting(key, value);
        }
        if (key == "lodBrightnessPercent") {
            mConfig.lodBrightnessPercent = std::clamp(std::atoi(std::string(value).c_str()), 50, 130);
        } else if (key == "hideRadiusChunks") {
            mConfig.hideRadiusChunks = std::clamp(std::atoi(std::string(value).c_str()), 0, 28);
        } else if (key == "lodRenderDistanceBlocks") {
            mConfig.lodRenderDistanceBlocks = std::clamp(std::atoi(std::string(value).c_str()), 128, 4096);
            rescaleRings = true;
        } else if (key == "detailFullBlocks") {
            mConfig.detailFullBlocks = std::clamp(std::atoi(std::string(value).c_str()), 16, 512);
        } else if (key == "detailMediumBlocks") {
            mConfig.detailMediumBlocks = std::clamp(std::atoi(std::string(value).c_str()), 16, 1024);
        } else if (key == "detailLowBlocks") {
            mConfig.detailLowBlocks = std::clamp(std::atoi(std::string(value).c_str()), 16, 2048);
        } else if (key == "maxQuadsPerFrame") {
            mConfig.maxQuadsPerFrame = std::clamp(std::atoi(std::string(value).c_str()), 4000, 80000);
        } else if (key == "enableDistantWorldGen") {
            mConfig.enableDistantWorldGen = parseBoolStr(value);
            if (mManager) mManager->resetGeneratedSections();
        } else if (key == "enableBorderStitching") {
            mConfig.enableBorderStitching = parseBoolStr(value);
            if (mManager) mManager->resetGeneratedSections();
        } else if (key == "autoPauseNonOverworld") {
            mConfig.autoPauseNonOverworld = parseBoolStr(value);
            if (mManager) mManager->resetGeneratedSections();
        } else if (key == "worldSeedOverride") {
            mConfig.worldSeedOverride = value.empty() ? "auto" : std::string(value);
            refreshWorldSeed(true);
        } else if (key == "enableStructureScan") {
            mConfig.enableStructureScan = parseBoolStr(value);
        } else if (key == "autoCrackWhenEnoughBits") {
            mConfig.autoCrackWhenEnoughBits = parseBoolStr(value);
        } else if (key == "biomeBlendRadius") {
            mConfig.biomeBlendRadius = std::clamp(std::atoi(std::string(value).c_str()), 0, 2);
            if (mManager) mManager->resetGeneratedSections();
        } else if (key == "enableMicroTexture") {
            mConfig.enableMicroTexture = parseBoolStr(value);
        } else if (key == "colorVibrance") {
            mConfig.colorVibrance = std::clamp(std::strtof(std::string(value).c_str(), nullptr), 0.80f, 1.40f);
        } else if (key == "enableFogOverride") {
            mConfig.enableFogOverride = parseBoolStr(value);
        } else if (key == "enableFogHandover") {
            mConfig.enableFogHandover = parseBoolStr(value);
        } else if (key == "enableWaterPass") {
            mConfig.enableWaterPass = parseBoolStr(value);
        } else if (key == "enableSkirts") {
            mConfig.enableSkirts = parseBoolStr(value);
            if (mManager) mManager->resetGeneratedSections();
        } else if (key == "enableGreedyMeshing") {
            mConfig.enableGreedyMeshing = parseBoolStr(value);
            if (mManager) mManager->resetGeneratedSections();
        } else if (key == "enableVerticalGreedyMeshing") {
            mConfig.enableVerticalGreedyMeshing = parseBoolStr(value);
            if (mManager) mManager->resetGeneratedSections();
        } else if (key == "lodDepthBias") {
            mConfig.lodDepthBias = std::clamp(std::strtof(std::string(value).c_str(), nullptr), 0.0f, 0.50f);
        } else if (key == "waterLevelInset") {
            mConfig.waterLevelInset = std::clamp(std::strtof(std::string(value).c_str(), nullptr), 0.0f, 0.25f);
            if (mManager) mManager->resetGeneratedSections();
        } else if (key == "skirtInsetBlocks") {
            mConfig.skirtInsetBlocks = std::clamp(std::strtof(std::string(value).c_str(), nullptr), 0.0f, 0.25f);
            if (mManager) mManager->resetGeneratedSections();
        } else if (key == "enableChunkCapture") {
            mConfig.enableChunkCapture = parseBoolStr(value);
        } else if (key == "strictChunkSolidCheck") {
            mConfig.strictChunkSolidCheck = parseBoolStr(value);
            BedrockHooks::resetCapturedHistory();
        } else if (key == "realTextures") {
            mConfig.realTextures = parseBoolStr(value);
        } else if (key == "fillBlankLoadedChunks") {
            mConfig.fillBlankLoadedChunks = parseBoolStr(value);
        } else if (key == "emptyChunkRetryTicks") {
            mConfig.emptyChunkRetryTicks = std::clamp(std::atoi(std::string(value).c_str()), 10, 600);
        } else if (key == "chunkCaptureBudgetPerTick") {
            mConfig.chunkCaptureBudgetPerTick = std::clamp(std::atoi(std::string(value).c_str()), 1, 8);
        } else if (key == "fadeStartRatio") {
            mConfig.fadeStartRatio = std::clamp(std::strtof(std::string(value).c_str(), nullptr), 0.50f, 1.30f);
        } else if (key == "rescanWorldSeed") {
            refreshWorldSeed(true);
            mLastWorldUpdateMs = 0.0;
            return;
        } else if (key == "runSeedCracker") {
            startSeedCrackAsync(true);
            return;
        } else if (key == "clearSeedScan") {
            stopSeedCrackAsync();
            {
                std::lock_guard<std::mutex> lock(mSeedScanMutex);
                mSeedScanner.clear();
            }
            std::error_code ec;
            std::filesystem::remove(mDataDir + "/seed_observations.json", ec);
            BedrockHooks::resetCapturedHistory();
            BedrockHooks::instance().appendDiagLog("[seedscan] Cleared saved structure/spawner observations");
            return;
        } else if (key == "applyRecommendedPreset") {
            const std::string savedSeed = mConfig.worldSeedOverride;
            const bool savedEnabled = mConfig.enabled;
            mConfig.applyRecommendedPreset();
            mConfig.worldSeedOverride = savedSeed;
            mConfig.enabled = savedEnabled;
            mConfig.maxCacheMemoryMB = static_cast<int>(platform::recommendedCacheBudgetMB());
            mConfig.workerThreads    = platform::recommendedWorkerThreads();
            BedrockHooks::resetCapturedHistory();
            if (mManager) mManager->resetGeneratedSections();
            mDemoSeeded = false;
            applyConfigChange(false);
            BedrockHooks::instance().appendDiagLog(
                "[modmenu] Applied v2.7.0 Recommended Preset (512m, 40k quads, verify solid + fill blank, vibrance=1.12)");
            return;
        } else if (key == "clearLodCache") {
            BedrockHooks::resetCapturedHistory();
            std::error_code ec;
            std::filesystem::remove_all(mDataDir + "/lod_cache", ec);
            if (mManager) mManager->resetGeneratedSections();
            mDemoSeeded = false;
            BedrockHooks::instance().appendDiagLog("[modmenu] Cleared saved .blod cache & regenerated horizon");
            return;
        }
        applyConfigChange(rescaleRings);
        BedrockHooks::instance().appendDiagLog(
            "[modmenu] " + std::string(key) + " -> " + std::string(value));
    };

    auto builder = pl::modmenu::ModuleBuilder(kModMenuModuleId, "BedrockLOD");
    if (!ownerModId.empty()) {
        builder.modId(ownerModId);
    }
    bool ok = builder
        .description("v2.21.0 (MC 1.26.71.1) Fixes see-through plants and snow layers; Real Textures no longer turns itself off so easily.")
        .defaultEnabled(mConfig.enabled)
        .hideInHudEditor(true)
        .config("realTextures", "Real Textures (experimental)", ConfigType::Toggle,
                mConfig.realTextures ? "true" : "false")
        .config("applyRecommendedPreset", "Apply Recommended Preset (flip)", ConfigType::Toggle, "false")
        .config("lodBrightnessPercent", "LOD Brightness (%)", ConfigType::SliderInt,
                std::to_string(mConfig.lodBrightnessPercent), "50", "130")
        .config("hideRadiusChunks", "Hide LOD Within (0 = auto)", ConfigType::SliderInt,
                std::to_string(mConfig.hideRadiusChunks), "0", "28")
        .config("lodRenderDistanceBlocks", "Max LOD Distance (blocks)", ConfigType::SliderInt,
                std::to_string(mConfig.lodRenderDistanceBlocks), "128", "4096")
        .config("detailFullBlocks", "Full Detail Up To", ConfigType::SliderInt,
                std::to_string(mConfig.detailFullBlocks), "16", "512")
        .config("detailMediumBlocks", "Medium Detail Up To", ConfigType::SliderInt,
                std::to_string(mConfig.detailMediumBlocks), "16", "1024")
        .config("detailLowBlocks", "Low Detail Up To", ConfigType::SliderInt,
                std::to_string(mConfig.detailLowBlocks), "16", "2048")
        .config("maxQuadsPerFrame", "Max Quads / Frame", ConfigType::SliderInt,
                std::to_string(mConfig.maxQuadsPerFrame), "4000", "80000")
        .config("enableDistantWorldGen", "Generate Distant Terrain", ConfigType::Toggle,
                mConfig.enableDistantWorldGen ? "true" : "false")
        .config("enableBorderStitching", "Stitch Real Chunk Borders", ConfigType::Toggle,
                mConfig.enableBorderStitching ? "true" : "false")
        .config("autoPauseNonOverworld", "Pause Gen in Nether/End", ConfigType::Toggle,
                mConfig.autoPauseNonOverworld ? "true" : "false")
        .config("worldSeedOverride", "World Seed (auto or number)", ConfigType::Text,
                mConfig.worldSeedOverride)
        .config("lodDepthBias", "Anti-Z-Fighting Depth Bias", ConfigType::SliderFloat,
                formatFloatShort(mConfig.lodDepthBias), "0.00", "0.50")
        .config("waterLevelInset", "Water Surface Inset", ConfigType::SliderFloat,
                formatFloatShort(mConfig.waterLevelInset), "0.00", "0.25")
        .config("skirtInsetBlocks", "Skirt Inward Inset", ConfigType::SliderFloat,
                formatFloatShort(mConfig.skirtInsetBlocks), "0.00", "0.25")
        .config("enableVerticalGreedyMeshing", "Vertical Greedy Cliffs", ConfigType::Toggle,
                mConfig.enableVerticalGreedyMeshing ? "true" : "false")
        .config("enableGreedyMeshing", "Greedy Quad Meshing", ConfigType::Toggle,
                mConfig.enableGreedyMeshing ? "true" : "false")
        .config("enableSkirts", "Boundary Skirts", ConfigType::Toggle,
                mConfig.enableSkirts ? "true" : "false")
        .config("enableWaterPass", "Translucent Water Pass", ConfigType::Toggle,
                mConfig.enableWaterPass ? "true" : "false")
        .config("biomeBlendRadius", "Biome Color Blending", ConfigType::SliderInt,
                std::to_string(mConfig.biomeBlendRadius), "0", "2")
        .config("enableMicroTexture", "Voxel Micro-Texture", ConfigType::Toggle,
                mConfig.enableMicroTexture ? "true" : "false")
        .config("colorVibrance", "Color Vibrance", ConfigType::SliderFloat,
                formatFloatShort(mConfig.colorVibrance), "0.80", "1.40")
        .config("enableFogOverride", "Extend Vanilla Fog", ConfigType::Toggle,
                mConfig.enableFogOverride ? "true" : "false")
        .config("enableFogHandover", "Atmospheric Fog Blend", ConfigType::Toggle,
                mConfig.enableFogHandover ? "true" : "false")
        .config("fadeStartRatio", "Near Fade Start Ratio", ConfigType::SliderFloat,
                formatFloatShort(mConfig.fadeStartRatio), "0.50", "1.30")
        .config("enableChunkCapture", "Live Terrain Capture", ConfigType::Toggle,
                mConfig.enableChunkCapture ? "true" : "false")
        .config("strictChunkSolidCheck", "Verify Solid Chunks", ConfigType::Toggle,
                mConfig.strictChunkSolidCheck ? "true" : "false")
        .config("fillBlankLoadedChunks", "Fill Blank Loaded Chunks", ConfigType::Toggle,
                mConfig.fillBlankLoadedChunks ? "true" : "false")
        .config("emptyChunkRetryTicks", "Empty Chunk Retry (ticks)", ConfigType::SliderInt,
                std::to_string(mConfig.emptyChunkRetryTicks), "10", "200")
        .config("chunkCaptureBudgetPerTick", "Chunks Scanned / Tick", ConfigType::SliderInt,
                std::to_string(mConfig.chunkCaptureBudgetPerTick), "1", "8")
        .config("enableStructureScan", "Scan Structures & Spawners", ConfigType::Toggle,
                mConfig.enableStructureScan ? "true" : "false")
        .config("autoCrackWhenEnoughBits", "Auto-Crack Java Seed (40b)", ConfigType::Toggle,
                mConfig.autoCrackWhenEnoughBits ? "true" : "false")
        .config("rescanWorldSeed", "Auto-detect Seed / Regenerate", ConfigType::Button, "")
        .config("runSeedCracker", "Run Crossplay Seed Cracker", ConfigType::Button, "")
        .config("clearSeedScan", "Clear Seed Observations", ConfigType::Button, "")
        .config("clearLodCache", "Clear Saved LOD Cache", ConfigType::Button, "")
        .onToggle(onToggleFn)
        .onConfigChanged(onConfigFn)
        .registerModule();

    if (!ok) {
        // Core minimal fallback retry (in case an older PreLoader rejects extended count/fields).
        auto fb = pl::modmenu::ModuleBuilder(kModMenuModuleId, "BedrockLOD");
        if (!ownerModId.empty()) fb.modId(ownerModId);
        ok = fb.description("Distant Overworld LOD settings")
               .defaultEnabled(mConfig.enabled)
               .hideInHudEditor(true)
               .config("realTextures", "Real Textures (experimental)", ConfigType::Toggle,
                       mConfig.realTextures ? "true" : "false")
               .config("applyRecommendedPreset", "Apply Recommended Preset (flip)", ConfigType::Toggle, "false")
               .config("lodBrightnessPercent", "LOD Brightness (%)", ConfigType::SliderInt,
                       std::to_string(mConfig.lodBrightnessPercent), "50", "130")
               .config("hideRadiusChunks", "Hide LOD Within (0 = auto)", ConfigType::SliderInt,
                       std::to_string(mConfig.hideRadiusChunks), "0", "28")
               .config("lodRenderDistanceBlocks", "Max LOD Distance", ConfigType::SliderInt,
                       std::to_string(mConfig.lodRenderDistanceBlocks), "128", "4096")
               .config("detailFullBlocks", "Full Detail Up To", ConfigType::SliderInt,
                std::to_string(mConfig.detailFullBlocks), "16", "512")
        .config("detailMediumBlocks", "Medium Detail Up To", ConfigType::SliderInt,
                std::to_string(mConfig.detailMediumBlocks), "16", "1024")
        .config("detailLowBlocks", "Low Detail Up To", ConfigType::SliderInt,
                std::to_string(mConfig.detailLowBlocks), "16", "2048")
        .config("enableDistantWorldGen", "Generate Distant Terrain", ConfigType::Toggle,
                       mConfig.enableDistantWorldGen ? "true" : "false")
               .config("strictChunkSolidCheck", "Verify Solid Chunks", ConfigType::Toggle,
                       mConfig.strictChunkSolidCheck ? "true" : "false")
               .config("fillBlankLoadedChunks", "Fill Blank Loaded Chunks", ConfigType::Toggle,
                       mConfig.fillBlankLoadedChunks ? "true" : "false")
               .config("enableMicroTexture", "Voxel Micro-Texture", ConfigType::Toggle,
                       mConfig.enableMicroTexture ? "true" : "false")
               .config("lodDepthBias", "Depth Bias", ConfigType::SliderFloat,
                       formatFloatShort(mConfig.lodDepthBias), "0.00", "0.50")
               .config("clearLodCache", "Clear Saved LOD Cache", ConfigType::Button, "")
               .onToggle(onToggleFn)
               .onConfigChanged(onConfigFn)
               .registerModule();
    }

    bool schemaOk = false;
    if (ok) {
        const std::string schemaJson = buildModMenuSchemaJsonV2(mConfig);
        schemaOk = pushModMenuSchemaV2IfAvailable(kModMenuModuleId, schemaJson);
    }

    mModMenuRegistered = ok;
    BedrockHooks::instance().appendDiagLog(
        std::string("[modmenu] ownerModId=") + (ownerModId.empty() ? "<empty>" : ownerModId) +
        " register=" + (ok ? "OK" : "FAILED") +
        " schemaV2=" + (schemaOk ? "OK" : "FALLBACK_V1"));
#endif
}

void BedrockLodMod::unregisterModMenu() {
#if defined(__ANDROID__) && defined(BEDROCK_LOD_USE_PRELOADER)
    if (mModMenuRegistered) {
        pl::modmenu::unregisterModule(kModMenuModuleId);
        mModMenuRegistered = false;
    }
#endif
}

void BedrockLodMod::onPlayerPosUpdate(const Vec3d& pos) {
    mLastPlayerPos = pos;
    mHasPlayerPos = true;
}

void BedrockLodMod::onCapturedSection(std::shared_ptr<LodSectionData> section) {
    if (!mManager || !section) return;
    mManager->submitSourceSection(std::move(section));
}

// Fills explored terrain from the world's save files on a background thread.
void BedrockLodMod::updateSaveScan(const Vec3d& cameraPos, double nowMs) {
    if (mSaveRunning.load() || mCurrentDimensionId != 0) return;
    if (mRemoteWorld || openMinecraftWorldDir().empty()) return;  // never read another world's save
    if (mLastSaveScanMs > 0.0) {
        if (nowMs - mLastSaveScanMs < 60000.0) return;
        const double dx = cameraPos.x - mLastSaveScanPos.x, dz = cameraPos.z - mLastSaveScanPos.z;
        if (dx * dx + dz * dz < 192.0 * 192.0) return;
    }
    stopSaveScan();
    mLastSaveScanMs = nowMs;
    mLastSaveScanPos = cameraPos;
    mSaveCancel.store(false);
    mSaveRunning.store(true);
    const int cx = static_cast<int>(std::floor(cameraPos.x / 16.0));
    const int cz = static_cast<int>(std::floor(cameraPos.z / 16.0));
    const int radius = mConfig.lodRenderDistanceBlocks / 16 + 1;
    mSaveThread = std::thread([this, cx, cz, radius]() {
        std::vector<int> errors, highErrors;  // estimated minus saved surface height
        const auto info = detectLatestWorldLevelDat(candidateMinecraftWorldsDirs(mConfigDir, mDataDir));
        if (!info.valid) {
            BedrockHooks::instance().appendDiagLog("[save] no world found; terrain will use the wrong seed");
        }
        if (info.valid) {
            BedrockHooks::instance().appendDiagLog("[save] world=" + info.path + " seed=" + std::to_string(info.seed));
            std::filesystem::path world(info.path);
            if (world.filename() == "level.dat") world = world.parent_path();
            const WorldGenLod estimate(info.seed, info.generatorType);
            const size_t n = readSavedChunks((world / "db").string(), cx, cz, radius,
                [this, &estimate, &errors, &highErrors](std::shared_ptr<LodSectionData> section) {
                    if (const FullDataPoint* real = section->at(8, 8).topOpaque(); real && errors.size() < 4000) {
                        int y = 0, biome = 0;
                        uint8_t r = 0, g = 0, b = 0;
                        bool frozen = false, forest = false;
                        estimate.sampleSurface(section->pos.worldMinX() + 8, section->pos.worldMinZ() + 8, y, biome,
                                               r, g, b, frozen, forest);
                        errors.push_back(y - real->maxY());
                        if (y > 100) highErrors.push_back(y - real->maxY());
                    }
                    if (mManager->hasRealSection(section->pos)) return;  // live capture wins
                    mManager->submitSourceSection(std::move(section));
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                },
                mSaveCancel,
                [this](int x, int z) {
                    return mManager && mManager->hasRealSection({LodLevel::Lod0, x, z});
                });
            BedrockHooks::instance().appendDiagLog("[save] loaded " + std::to_string(n) + " explored chunks from the world");
            auto median = [](std::vector<int>& v) {
                if (v.empty()) return std::string("n/a");
                std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(v.size() / 2), v.end());
                return std::to_string(v[v.size() / 2]) + " (" + std::to_string(v.size()) + " chunks)";
            };
            if (!errors.empty()) {
                BedrockHooks::instance().appendDiagLog("[height] estimate minus real, median: " + median(errors) +
                                                       ", on high ground: " + median(highErrors));
            }
        }
        mSaveRunning.store(false);
    });
}

void BedrockLodMod::stopSaveScan() {
    mSaveCancel.store(true);
    if (mSaveThread.joinable()) mSaveThread.join();
    mSaveRunning.store(false);
}

void BedrockLodMod::onStructureFound(const StructureObservation& obs) {
    bool added = false;
    std::string summary;
    double bits = 0.0;
    {
        std::lock_guard<std::mutex> lock(mSeedScanMutex);
        added = mSeedScanner.addStructure(obs);
        if (added) {
            mSeedScanner.saveToFile(mDataDir + "/seed_observations.json");
            summary = mSeedScanner.summaryLine();
            bits = mSeedScanner.liftingBits();
        }
    }
    if (!added) return;
    BedrockHooks::instance().appendDiagLog(
        std::string("[seedscan] Found ") + structureTypeName(obs.type) +
        " at chunk (" + std::to_string(obs.chunkX) + "," + std::to_string(obs.chunkZ) +
        ") — " + summary);
    if (mConfig.autoCrackWhenEnoughBits && bits >= SeedScanner::kMinLiftingBits &&
        !SeedScanner::isUsableSeed(mManager ? mManager->worldSeed() : 0)) {
        startSeedCrackAsync(false);
    }
}

void BedrockLodMod::onDungeonFound(const DungeonObservation& obs) {
    bool added = false;
    std::string summary;
    {
        std::lock_guard<std::mutex> lock(mSeedScanMutex);
        added = mSeedScanner.addDungeon(obs);
        if (added) {
            mSeedScanner.saveToFile(mDataDir + "/seed_observations.json");
            summary = mSeedScanner.summaryLine();
        }
    }
    if (!added) return;
    BedrockHooks::instance().appendDiagLog(
        "[seedscan] Found mob_spawner dungeon at (" +
        std::to_string(obs.blockX) + "," + std::to_string(obs.blockY) + "," + std::to_string(obs.blockZ) +
        ") floorBits=" + std::to_string(static_cast<int>(obs.floorBits)) +
        " (1.18+ uses Xoroshiro; use structures for lifting) — " + summary);
}

void BedrockLodMod::onDimensionChanged(int dimId) {
    if (dimId == mCurrentDimensionId) return;
    mCurrentDimensionId = dimId;
    const char* name = (dimId == 0) ? "Overworld" : (dimId == 1 ? "Nether" : (dimId == 2 ? "End" : "Custom"));
    BedrockHooks::instance().appendDiagLog(
        std::string("[dim] Dimension changed -> ") + name +
        ((mConfig.autoPauseNonOverworld && dimId != 0) ? " (pausing Overworld cubiomes gen)" : " (active)"));
    if (mManager) {
        mManager->updateConfig(effectiveConfig());
        mManager->resetGeneratedSections();
    }
}

void BedrockLodMod::startSeedCrackAsync(bool forceRun) {
    if (mSeedCrackRunning.exchange(true)) return;
    if (mSeedCrackThread.joinable()) mSeedCrackThread.join();
    mSeedCrackCancel.store(false, std::memory_order_relaxed);

    SeedScanner snapshot;
    {
        std::lock_guard<std::mutex> lock(mSeedScanMutex);
        snapshot = mSeedScanner;
    }
    if (!forceRun && snapshot.liftingBits() < SeedScanner::kMinLiftingBits) {
        mSeedCrackRunning.store(false, std::memory_order_relaxed);
        return;
    }

    BedrockHooks::instance().appendDiagLog(
        "[cracker] Starting SeedcrackerX-style lifting solver: " + snapshot.summaryLine());

    mSeedCrackThread = std::thread([this, snapshot = std::move(snapshot)]() {
        SeedCrackOptions opts;
        opts.maxThreads = std::clamp(mConfig.workerThreads, 1, 2);
        opts.maxElapsedMs = 20000;
        const auto res = snapshot.solveLifting(opts, &mSeedCrackCancel);
        BedrockHooks::instance().appendDiagLog("[cracker] " + res.message);

        if (!res.worldSeeds64.empty() && mManager) {
            const int64_t found = res.worldSeeds64.front();
            mManager->setWorldSeed(found, 1);
            BedrockHooks::instance().appendDiagLog(
                "[cracker] Applied cracked 64-bit Overworld seed: " + std::to_string(found));
        } else if (res.structureSeeds48.size() == 1 && mManager) {
            const int64_t found = static_cast<int64_t>(res.structureSeeds48.front());
            mManager->setWorldSeed(found, 1);
            BedrockHooks::instance().appendDiagLog(
                "[cracker] Found unique 48-bit structure seed (add biome samples to confirm top 16 bits): " +
                std::to_string(found));
        }
        mSeedCrackRunning.store(false, std::memory_order_relaxed);
    });
}

void BedrockLodMod::stopSeedCrackAsync() {
    mSeedCrackCancel.store(true, std::memory_order_relaxed);
    if (mSeedCrackThread.joinable()) {
        mSeedCrackThread.join();
    }
    mSeedCrackRunning.store(false, std::memory_order_relaxed);
}

void BedrockLodMod::onWorldRender(const WorldRenderContext& ctx) {
    if (!mEnabled || !mConfig.enabled || !mManager || !mRenderer || !ctx.view.valid) return;

    const double now = platform::nowMs();
    const float frameMs = (mLastFrameTimestampMs > 0.0)
        ? static_cast<float>(now - mLastFrameTimestampMs)
        : mConfig.targetFrameMs;
    mLastFrameTimestampMs = now;

    // Follow the active resource packs so LOD colours match the textures in use.
    // Textures are decoded on a background thread so the game never waits on it.
    if (mPackLoad.valid()) {
        if (mPackLoad.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            const int textures = mPackLoad.get();
            BedrockHooks::instance().appendDiagLog("[pack] block textures read=" + std::to_string(textures));
            // Saved LOD stores colours, so drop it when the packs differ from last time.
            const std::string sigFile = mDataDir + "/pack_signature.txt";
            std::string previous;
            if (std::ifstream in{sigFile}) std::getline(in, previous);
            // The prefix changes when the built-in colours do, so old saved LOD is rebuilt.
            const std::string stamp = "colours3|" + mPackSignature;
            if (previous != stamp) {
                std::ofstream(sigFile, std::ios::trunc) << stamp;
                std::error_code ec;
                std::filesystem::remove_all(mDataDir + "/lod_cache", ec);
                mManager->resetGeneratedSections();
                BedrockHooks::instance().appendDiagLog("[pack] packs changed: cleared saved LOD");
            }
            BedrockHooks::resetCapturedHistory();
        }
    } else if (mLastPackCheckMs <= 0.0) {
        mLastPackCheckMs = now + 5000.0; // first check ~10 s after the world starts drawing
    } else if (now - mLastPackCheckMs >= 5000.0) {
        mLastPackCheckMs = now;
        const std::string worldDir = openMinecraftWorldDir();
        mNoLocalWorldChecks = worldDir.empty() ? mNoLocalWorldChecks + 1 : 0;
        if (mNoLocalWorldChecks >= 2) setRemoteWorld(true);
        else if (!worldDir.empty()) setRemoteWorld(false);
        updateSeedProbe(worldDir);
        updateCacheFolder(worldDir);
        if (!worldDir.empty()) {
            const std::string sig = pack::signature(worldDir);
            if (sig != mPackSignature || worldDir != mPackWorldDir) {
                mPackSignature = sig;
                mPackWorldDir = worldDir;
                BedrockHooks::instance().appendDiagLog(
                    "[pack] loading, active packs=" + std::to_string(std::count(sig.begin(), sig.end(), ';')));
                mPackLoad = std::async(std::launch::async, [worldDir] { return pack::load(worldDir); });
            }
        }
    }

    // Periodically re-check level.dat seed in auto mode (handles switching worlds in one session).
    if (!mRemoteWorld && mConfig.enableDistantWorldGen &&
        (mConfig.worldSeedOverride.empty() || mConfig.worldSeedOverride == "auto") &&
        (now - mLastSeedCheckMs >= 15000.0)) {
        mLastSeedCheckMs = now;
        const auto dirs = candidateMinecraftWorldsDirs(mConfigDir, mDataDir);
        const auto info = detectLatestWorldLevelDat(dirs);
        if (info.valid && info.seed != mManager->worldSeed()) {
            mManager->setWorldSeed(info.seed, info.generatorType);
            BedrockHooks::instance().appendDiagLog(
                "[worldgen] Switched active world seed -> " + std::to_string(info.seed) +
                " (" + (info.levelName.empty() ? "unnamed" : info.levelName) + ")");
        }
    }

    // Read the real render distance from the game's own options file.
    static double lastViewReadMs = -1.0e9;
    if (now - lastViewReadMs >= 5000.0) {
        lastViewReadMs = now;
        static int lastChunks = -1;
        BedrockHooks::setFieldOfView(readFieldOfView(candidateMinecraftWorldsDirs(mConfigDir, mDataDir)));
        const int chunks = readViewDistanceChunks(candidateMinecraftWorldsDirs(mConfigDir, mDataDir));
        if (chunks != lastChunks) {
            lastChunks = chunks;
            BedrockHooks::setGameViewChunks(chunks);
            BedrockHooks::instance().appendDiagLog("[view] game render distance = " + std::to_string(chunks) + " chunks (0 = not found)");
        }
    }

    updateSaveScan(ctx.view.cameraPos, now);

    // Legacy optional smoke-test ring only if explicitly enabled and distant worldgen disabled.
    if (mConfig.enableDemoTerrainFeed && !mConfig.enableDistantWorldGen && !mDemoSeeded) {
        mDemoSeeded = true;
        const int radius = std::min(mConfig.lodRenderDistanceBlocks, 480);
        mManager->populateProceduralWorld(ctx.view.cameraPos, radius, 1337u);
    }

    if (now - mLastWorldUpdateMs >= 120.0) {
        mLastWorldUpdateMs = now;
        mManager->update(ctx.view.cameraPos, ctx.view.vanillaRenderDistance, frameMs);
        mRenderer->pruneFarSections(ctx.view.cameraPos,
                                    static_cast<float>(mConfig.lodRenderDistanceBlocks) + 96.0f);
    }

    const size_t baseUploads = static_cast<size_t>(std::max(1, mConfig.maxUploadsPerFrame));
    const size_t burstUploads = (mRenderer->uploadedSectionCount() < 160)
        ? std::max(baseUploads, static_cast<size_t>(16))
        : baseUploads;
    auto pending = mManager->drainCompletedMeshes(burstUploads);
    if (!pending.empty()) {
        mRenderer->cacheMeshesForTessellator(pending, pending.size(),
                                             mConfig.skirtInsetBlocks, mConfig.waterLevelInset);
    }

    const bool hasGrid = BedrockHooks::copyLoadedChunkGrid(mLoadedGrid);
    if (hasGrid) {
        // Flying high: chunks out of the game's straight-line reach keep their LOD.
        mRenderer->keepLodOutOfGameView(mLoadedGrid, ctx.view.cameraPos, ctx.view.vanillaRenderDistance);
    }
    RuntimeStats stats{};
    // The LOD is built from Overworld terrain, so draw nothing in the End or the Nether.
    if (mCurrentDimensionId != 0 || BedrockHooks::currentDimensionId() != 0) return;

    bool textures = false;
#if defined(__ANDROID__)
    if (mTexturesDisabledByGuard) {
        mTexturesDisabledByGuard = false;
        BedrockHooks::instance().appendDiagLog("[tex] the game closed last time with Real Textures on, so it is off now");
    }
    if (mConfig.realTextures) {
        const std::string guard = mDataDir + "/textures_guard";
        textured::setTextureDir(mConfigDir + "/textures");
        if (textured::setEnabled(true)) {
            textures = textured::beginFrame(mPackWorldDir, mPackSignature, ctx.view.cameraPos.x,
                                            ctx.view.cameraPos.y, ctx.view.cameraPos.z);
        }
        if (textures && mTextureFrames < 600) {  // watch the first ten seconds of textured drawing
            if (mTextureFrames == 0) std::ofstream(guard) << "on";
            if (++mTextureFrames == 600) {
                std::error_code ec;
                std::filesystem::remove(guard, ec);
                std::filesystem::remove(mDataDir + "/textures_strikes", ec);
            }
        }
    } else if (mTextureFrames != 0) {
        mTextureFrames = 0;
        textured::setEnabled(false);
        std::error_code ec;
        std::filesystem::remove(mDataDir + "/textures_guard", ec);
    }
    if (const std::string lines = textured::takeLog(); !lines.empty()) {
        BedrockHooks::instance().appendDiagLog(lines);
    }
#endif

#if defined(__ANDROID__)
    // Chunks dissolve into the real ones instead of vanishing. Needs the textured shader.
    if (textures && hasGrid) {
        static ChunkFader fader;
        static double lastFadeMs = now;
        fader.apply(mLoadedGrid, static_cast<float>((now - lastFadeMs) / 1000.0));
        lastFadeMs = now;
        textured::setFade(fader.texels.data());
    }
#endif

    // Textured quads stay on the GPU, so they are only rebuilt when the view or the LOD changed.
    auto view = ctx.view;
    bool rebuild = true;
#if defined(__ANDROID__)
    if (textures) {
        static RebuildGate gate;
        static uint64_t lastMask = 0;
        uint64_t mask = 1469598103934665603ULL;
        if (hasGrid) for (const auto cell : mLoadedGrid.cells) mask = (mask ^ static_cast<uint64_t>(cell)) * 1099511628211ULL;
        const bool changed = !pending.empty() || !textured::canReuse() || mask != lastMask;
        lastMask = mask;
        rebuild = gate.needed(now, view.cameraPos.x, view.cameraPos.y, view.cameraPos.z, view.cameraForward.x,
                              view.cameraForward.z, view.cameraPitchDeg, changed);
        view.tanHalfFovX *= RebuildGate::kFovPad;
        view.tanHalfFovY *= RebuildGate::kFovPad;
    }
#endif
    static RuntimeStats lastStats{};
    if (rebuild) {
        mRenderer->renderViaTessellator(
            view,
            mConfig,
            ctx.screenContext,
            ctx.tessellator,
            ctx.material,
#if defined(__ANDROID__)
            textures ? textured::captureFns() : ctx.tessFns,
#else
            ctx.tessFns,
#endif
            stats,
            &BedrockHooks::isChunkLoadedInVanilla,
            hasGrid ? &mLoadedGrid : nullptr);
        lastStats = stats;
#if defined(__ANDROID__)
        if (textures) textured::publish();
#endif
    } else {
        stats = lastStats;
#if defined(__ANDROID__)
        textured::keepAlive();
#endif
    }
    (void)textures;

    if (now - mLastDiagDumpMs >= 5000.0) {
        mLastDiagDumpMs = now;
        const auto mstats = mManager->snapshotStats();
        const auto cstats = BedrockHooks::chunkMaskStats();
        const auto hstatus = BedrockHooks::instance().status();
        std::ostringstream os;
        os << "[render] cam=(" << static_cast<int>(ctx.view.cameraPos.x) << ","
           << static_cast<int>(ctx.view.cameraPos.y) << ","
           << static_cast<int>(ctx.view.cameraPos.z) << ")"
           << " dim=" << mCurrentDimensionId
           << " seed=" << mManager->worldSeed()
           << " vanillaLoadedR=" << static_cast<int>(BedrockHooks::loadedVanillaRadiusBlocks())
           << " cached=" << mstats.cachedSections
           << " uploaded=" << mRenderer->uploadedSectionCount()
           << " visOpaque=" << stats.visibleOpaqueSections
           << " opaqueTris=" << stats.submittedOpaqueTriangles
           << " waterTris=" << stats.submittedWaterTriangles
           << " draws=" << stats.drawCalls
           << " landReach=" << static_cast<int>(stats.landReachBlocks)
           << " waterReach=" << static_cast<int>(stats.waterReachBlocks)
           << " quadLimitHit=" << stats.quadLimitHit
           << " | [chunks] masked=" << cstats.loadedMasked
           << " verified=" << cstats.verifiedChunks
           << " scanR=" << cstats.scanRadiusChunks
           << " emptySkipped=" << cstats.emptyChunksSkipped
           << " decoded=" << cstats.decodedNameCount
           << " unreadNames=" << cstats.unreadableNameCount
           << " airHint=" << (cstats.airHintReady ? 1 : 0)
           << " ptrFallback=" << (cstats.pointerFallbackActive ? 1 : 0)
           << " wgMode=" << hstatus.worldgenHookMode
           << " wgHook=" << (hstatus.worldgenHooked ? 1 : 0)
           << " wgCalls=" << cstats.worldgenHookCalls
           << " csHook=" << (hstatus.chunkSourceHooked ? 1 : 0)
           << " sample=\"" << (cstats.sampleBlockName.empty() ? "none" : cstats.sampleBlockName) << "\"";
        BedrockHooks::instance().appendDiagLog(os.str());
    }
}

void BedrockLodMod::onRenderFrame(int width, int height) {
    if (!mEnabled || !mManager || !mRenderer) return;
    if (BedrockHooks::instance().status().renderLevelHooked) return;
    if (!mRenderer->isInitialized()) {
        mRenderer->init();
    }
    auto pending = mManager->drainCompletedMeshes(static_cast<size_t>(std::max(1, mConfig.maxUploadsPerFrame)));
    if (!pending.empty()) {
        mRenderer->uploadPending(pending, pending.size(),
                                 mConfig.skirtInsetBlocks, mConfig.waterLevelInset);
    }
    (void)width;
    (void)height;
}

} // namespace bedrock_lod
