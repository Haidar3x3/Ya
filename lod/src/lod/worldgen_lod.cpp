#include "bedrock_lod/pack_colors.hpp"
#include "bedrock_lod/terrain_density.hpp"
#include "bedrock_lod/tex_layers.hpp"
#include "bedrock_lod/worldgen_lod.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

extern "C" {
#include "biomenoise.h"
#include "biomes.h"
}

namespace bedrock_lod {
namespace {

// ---------------------------------------------------------------------------
// Bounds-checked Little-Endian Bedrock NBT reader (for `level.dat`)
// ---------------------------------------------------------------------------
struct NbtReader {
    const uint8_t* data{nullptr};
    size_t         size{0};
    size_t         pos{0};

    bool has(size_t n) const noexcept { return n <= (size - pos) && pos <= size; }

    bool readU8(uint8_t& out) noexcept {
        if (!has(1)) return false;
        out = data[pos++];
        return true;
    }

    bool readU16(uint16_t& out) noexcept {
        if (!has(2)) return false;
        out = static_cast<uint16_t>(data[pos]) |
              (static_cast<uint16_t>(data[pos + 1]) << 8);
        pos += 2;
        return true;
    }

    bool readI32(int32_t& out) noexcept {
        if (!has(4)) return false;
        const uint32_t v = static_cast<uint32_t>(data[pos]) |
                           (static_cast<uint32_t>(data[pos + 1]) << 8) |
                           (static_cast<uint32_t>(data[pos + 2]) << 16) |
                           (static_cast<uint32_t>(data[pos + 3]) << 24);
        pos += 4;
        std::memcpy(&out, &v, sizeof(out));
        return true;
    }

    bool readI64(int64_t& out) noexcept {
        if (!has(8)) return false;
        uint64_t v = 0;
        for (int i = 0; i < 8; ++i) {
            v |= static_cast<uint64_t>(data[pos + i]) << (i * 8);
        }
        pos += 8;
        std::memcpy(&out, &v, sizeof(out));
        return true;
    }

    bool readString(std::string& out) noexcept {
        uint16_t len = 0;
        if (!readU16(len) || !has(len)) return false;
        out.assign(reinterpret_cast<const char*>(data + pos), len);
        pos += len;
        return true;
    }

    bool skip(size_t n) noexcept {
        if (!has(n)) return false;
        pos += n;
        return true;
    }

    bool skipPayload(uint8_t tagType, int depth) noexcept {
        if (depth > 32) return false;
        switch (tagType) {
            case 0: return true;                         // End
            case 1: return skip(1);                      // Byte
            case 2: return skip(2);                      // Short
            case 3: return skip(4);                      // Int
            case 4: return skip(8);                      // Long
            case 5: return skip(4);                      // Float
            case 6: return skip(8);                      // Double
            case 7: {                                    // ByteArray
                int32_t len = 0;
                if (!readI32(len) || len < 0) return false;
                return skip(static_cast<size_t>(len));
            }
            case 8: {                                    // String
                uint16_t len = 0;
                if (!readU16(len)) return false;
                return skip(len);
            }
            case 9: {                                    // List
                uint8_t elemType = 0;
                int32_t count = 0;
                if (!readU8(elemType) || !readI32(count) || count < 0 || count > 100000) return false;
                for (int32_t i = 0; i < count; ++i) {
                    if (!skipPayload(elemType, depth + 1)) return false;
                }
                return true;
            }
            case 10: {                                   // Compound
                while (true) {
                    uint8_t childType = 0;
                    if (!readU8(childType)) return false;
                    if (childType == 0) return true;
                    uint16_t nameLen = 0;
                    if (!readU16(nameLen) || !skip(nameLen)) return false;
                    if (!skipPayload(childType, depth + 1)) return false;
                }
            }
            case 11: {                                   // IntArray
                int32_t len = 0;
                if (!readI32(len) || len < 0) return false;
                return skip(static_cast<size_t>(len) * 4);
            }
            case 12: {                                   // LongArray
                int32_t len = 0;
                if (!readI32(len) || len < 0) return false;
                return skip(static_cast<size_t>(len) * 8);
            }
            default:
                return false;
        }
    }
};

// ---------------------------------------------------------------------------
// Deterministic subtle detail noise for mountains/trees/beaches
// ---------------------------------------------------------------------------
inline uint32_t hashCoord(int x, int z, uint32_t seed) noexcept {
    uint32_t h = seed ^ (static_cast<uint32_t>(x) * 374761393u) ^ (static_cast<uint32_t>(z) * 668265263u);
    h = (h ^ (h >> 13)) * 1274126177u;
    return h ^ (h >> 16);
}

inline float hashFloat01(int x, int z, uint32_t seed) noexcept {
    return static_cast<float>(hashCoord(x, z, seed) & 0xFFFFu) / 65535.0f;
}

inline float valueNoise2D(float x, float z, uint32_t seed) noexcept {
    const int xi = static_cast<int>(std::floor(x));
    const int zi = static_cast<int>(std::floor(z));
    const float fx = x - xi;
    const float fz = z - zi;
    const float ux = fx * fx * (3.0f - 2.0f * fx);
    const float uz = fz * fz * (3.0f - 2.0f * fz);
    const float a = hashFloat01(xi,     zi,     seed);
    const float b = hashFloat01(xi + 1, zi,     seed);
    const float c = hashFloat01(xi,     zi + 1, seed);
    const float d = hashFloat01(xi + 1, zi + 1, seed);
    return a + (b - a) * ux + (c - a) * uz + (a - b - c + d) * ux * uz;
}

inline float fbm2D(float x, float z, uint32_t seed, int octaves = 3) noexcept {
    float sum = 0.0f;
    float amp = 0.5f;
    float norm = 0.0f;
    float freq = 1.0f;
    for (int i = 0; i < octaves; ++i) {
        sum += amp * valueNoise2D(x * freq, z * freq, seed + static_cast<uint32_t>(i) * 1013u);
        norm += amp;
        amp *= 0.5f;
        freq *= 2.07f;
    }
    return norm > 0.0f ? (sum / norm) : 0.0f;
}

struct Rgb {
    uint8_t r{104}, g{142}, b{74};
    uint8_t tex{0};  // texture layer, 0 = pick by colour
};

// The game's own grass and leaf tints per biome (colormap values).
void biomeTint(int biomeId, Rgb& grass, Rgb& leaves) noexcept {
    auto set = [&](uint32_t g, uint32_t l) {
        grass = {static_cast<uint8_t>(g >> 16), static_cast<uint8_t>(g >> 8), static_cast<uint8_t>(g)};
        leaves = {static_cast<uint8_t>(l >> 16), static_cast<uint8_t>(l >> 8), static_cast<uint8_t>(l)};
    };
    switch (biomeId) {
        case plains: case sunflower_plains: case beach: set(0x91BD59, 0x77AB2F); break;
        case forest: case flower_forest: case wooded_hills: set(0x79C05A, 0x59AE30); break;
        case birch_forest: case birch_forest_hills: case tall_birch_forest: case tall_birch_hills:
        case dappled_forest: set(0x88BB67, 0x6BA941); break;
        case dark_forest: case dark_forest_hills: set(0x507A32, 0x59AE30); break;
        case pale_garden: set(0x778272, 0x878D76); break;
        case taiga: case taiga_hills: case taiga_mountains: case giant_spruce_taiga:
        case giant_spruce_taiga_hills: set(0x86B783, 0x68A464); break;
        case giant_tree_taiga: case giant_tree_taiga_hills: set(0x86B87F, 0x68A55F); break;
        case snowy_taiga: case snowy_taiga_hills: case snowy_taiga_mountains: case grove:
        case snowy_tundra: case snowy_mountains: case ice_spikes: case snowy_slopes:
        case frozen_peaks: case jagged_peaks: set(0x80B497, 0x60A17B); break;
        case swamp: case swamp_hills: set(0x6A7039, 0x6A7039); break;
        case mangrove_swamp: set(0x6A7039, 0x8DB127); break;
        case jungle: case jungle_hills: case modified_jungle: case bamboo_jungle:
        case bamboo_jungle_hills: set(0x59C93C, 0x30BB0B); break;
        case jungle_edge: case modified_jungle_edge: set(0x64C73F, 0x3EB80F); break;
        case savanna: case savanna_plateau: case shattered_savanna: case shattered_savanna_plateau:
        case desert: case desert_hills: case desert_lakes: set(0xBFB755, 0xAEA42A); break;
        case badlands: case eroded_badlands: case badlands_plateau: case wooded_badlands_plateau:
        case modified_badlands_plateau: case modified_wooded_badlands_plateau: set(0x90814D, 0x9E814D); break;
        case mountains: case mountain_edge: case wooded_mountains: case gravelly_mountains:
        case modified_gravelly_mountains: set(0x8AB689, 0x6DA36B); break;
        case meadow: set(0x83BB6D, 0x63A948); break;
        case cherry_grove: set(0xB6DB61, 0xB6DB61); break;
        case stony_peaks: set(0x9ABE4B, 0x82AC1E); break;
        case mushroom_fields: case mushroom_field_shore: set(0x55C93F, 0x2BBB0F); break;
        default: set(0x8EB971, 0x71A74D); break;
    }
}

bool isGreenTone(const Rgb& c) noexcept { return c.g > c.r && c.g > c.b; }

// A tint times the average grey of the texture it colours.
Rgb tinted(const Rgb& t, int grey) noexcept {
    return {static_cast<uint8_t>(t.r * grey / 255), static_cast<uint8_t>(t.g * grey / 255),
            static_cast<uint8_t>(t.b * grey / 255)};
}
constexpr int kGrassGrey = 147, kLeafGrey = 132;

// Saturated Minecraft Bedrock-matched surface palette per real 1.21 biome ID.
void biomeSurfacePalette(int biomeId, int y, uint32_t seedHash, int wx, int wz,
                         Rgb& outRgb, bool& outFrozenWater, bool& outForest,
                         float continentalness = 0.0f) noexcept
{
    outFrozenWater = false;
    outForest = false;

    const float n = fbm2D(static_cast<float>(wx) * 0.045f, static_cast<float>(wz) * 0.045f, seedHash ^ 0x5A3Cu, 2);

    switch (biomeId) {
        case plains:
        case sunflower_plains:
            outRgb = {132, 178, 70};
            break;
        case meadow:
            outRgb = {118, 168, 86};
            break;
        case forest:
        case flower_forest:
        case wooded_hills:
            outRgb = {98, 158, 60};
            outForest = true;
            break;
        case birch_forest:
        case birch_forest_hills:
        case dappled_forest:
        case tall_birch_forest:
        case tall_birch_hills:
            outRgb = {120, 162, 74};
            outForest = true;
            break;
        case dark_forest:
        case dark_forest_hills:
            outRgb = {68, 114, 42};
            outForest = true;
            break;
        case pale_garden:
            outRgb = {112, 120, 108};
            outForest = true;
            break;
        case taiga:
        case taiga_hills:
        case taiga_mountains:
            outRgb = {88, 132, 86};
            outForest = true;
            break;
        case giant_tree_taiga:
        case giant_tree_taiga_hills:
        case giant_spruce_taiga:
        case giant_spruce_taiga_hills:
            // Old growth taiga: patches of podzol and coarse dirt in the grass.
            outRgb = n > 0.55f ? Rgb{96, 68, 40, tex::PodzolTop}
                     : n < 0.36f ? Rgb{119, 85, 59, tex::CoarseDirt} : Rgb{96, 118, 68};
            outForest = true;
            break;
        case snowy_taiga:
        case snowy_taiga_hills:
        case snowy_taiga_mountains:
        case grove:
            outRgb = (y >= 74 || n > 0.42f) ? Rgb{236, 242, 248} : Rgb{74, 116, 78};
            outForest = true;
            break;
        case snowy_tundra:
        case snowy_mountains:
        case ice_spikes:
        case snowy_beach:
            outRgb = {238, 244, 250};
            break;
        case snowy_slopes:
            outRgb = (y >= 84 || n > 0.32f) ? Rgb{240, 246, 252} : Rgb{152, 168, 184};
            break;
        case frozen_peaks:
            outRgb = (y >= 82 || n > 0.28f) ? Rgb{240, 246, 252} : Rgb{152, 168, 184};
            break;
        case jagged_peaks:
            outRgb = (y >= 100) ? Rgb{242, 246, 252} : Rgb{132, 136, 142};
            break;
        case stony_peaks:
            outRgb = (n > 0.62f) ? Rgb{176, 176, 172, tex::Calcite} : Rgb{126, 126, 130};
            break;
        case mountains:
        case mountain_edge:
        case wooded_mountains:
            outRgb = (y >= 104) ? Rgb{234, 240, 246}
                   : (y >= 88)  ? Rgb{126, 128, 130}
                                : Rgb{108, 152, 80};
            outForest = (biomeId == wooded_mountains && y < 94);
            break;
        case gravelly_mountains:
        case modified_gravelly_mountains:
            outRgb = (n > 0.48f) ? Rgb{132, 128, 124, tex::Gravel} : Rgb{104, 138, 82};
            break;
        case savanna:
        case savanna_plateau:
        case shattered_savanna:
        case shattered_savanna_plateau:
            outRgb = {176, 168, 76};
            break;
        case desert:
        case desert_hills:
        case desert_lakes:
            outRgb = {226, 206, 148};
            break;
        case badlands:
        case eroded_badlands:
        case badlands_plateau:
        case modified_badlands_plateau:
        case wooded_badlands_plateau:
        case modified_wooded_badlands_plateau: {
            // Classic layered terracotta mesa strata by elevation.
            const int band = (std::abs(y) + static_cast<int>(n * 3.0f)) % 8;
            if (biomeId == wooded_badlands_plateau && y >= 90) {
                outRgb = {132, 136, 68, tex::CoarseDirt};
            } else if (band == 0 || band == 4) {
                outRgb = {198, 92, 50, tex::OrangeTerracotta};
            } else if (band == 1) {
                outRgb = {174, 70, 44, tex::RedTerracotta};
            } else if (band == 2 || band == 6) {
                outRgb = {218, 168, 112, tex::YellowTerracotta};
            } else if (band == 3) {
                outRgb = {142, 74, 46, tex::BrownTerracotta};
            } else {
                outRgb = {206, 126, 74, tex::Terracotta};
            }
            break;
        }
        case jungle:
        case jungle_hills:
        case modified_jungle:
        case bamboo_jungle:
        case bamboo_jungle_hills:
            outRgb = {82, 166, 44};
            outForest = true;
            break;
        case jungle_edge:
        case modified_jungle_edge:
            outRgb = {104, 170, 56};
            outForest = true;
            break;
        case swamp:
        case swamp_hills:
            outRgb = {94, 122, 62};
            break;
        case mangrove_swamp:
            outRgb = n > 0.4f ? Rgb{62, 58, 60, tex::Mud} : Rgb{86, 114, 56};
            outForest = true;
            break;
        case cherry_grove:
            outRgb = (n > 0.54f) ? Rgb{238, 164, 194} : Rgb{148, 186, 86};
            outForest = true;
            break;
        case mushroom_fields:
        case mushroom_field_shore:
            outRgb = {124, 102, 114, tex::MyceliumTop};
            break;
        case beach:
            outRgb = {224, 206, 146};
            break;
        case stone_shore:
            outRgb = {132, 132, 136};
            break;
        case frozen_ocean:
        case deep_frozen_ocean:
        case frozen_river:
            outRgb = {164, 200, 236, tex::Ice};
            outFrozenWater = true;
            break;
        case warm_ocean:
        case deep_warm_ocean:
        case lukewarm_ocean:
        case deep_lukewarm_ocean:
            outRgb = {196, 184, 134}; // Warm sandy seabed
            break;
        case ocean:
        case deep_ocean:
        case cold_ocean:
        case deep_cold_ocean:
        case river:
            outRgb = {112, 118, 112, tex::Gravel};
            break;
        default:
            outRgb = {124, 170, 72};
            break;
    }

    // Grassy ground takes the biome's real tint.
    if (isGreenTone(outRgb) || biomeId == cherry_grove) {
        Rgb grass{}, leaves{};
        biomeTint(biomeId, grass, leaves);
        outRgb = tinted(grass, kGrassGrey);
    }

    // Leave shoreline sand strictly to real beach and desert biomes so plains, forests,
    // meadows, and mountain bases never show stray yellow sand blotches.
    (void)continentalness;
}

struct ClimateSnapshot {
    explicit ClimateSnapshot(int64_t seedIn, int32_t genType)
        : seed(seedIn)
        , generatorType(genType)
        , seedHash(static_cast<uint32_t>(static_cast<uint64_t>(seedIn) ^ (static_cast<uint64_t>(seedIn) >> 32)))
    {
        initBiomeNoise(&bn, MC_26_4);
        setBiomeSeed(&bn, static_cast<uint64_t>(seedIn), 0);
        terrain = std::make_unique<TerrainDensity>(static_cast<uint64_t>(seedIn));
    }

    int64_t    seed{0};
    int32_t    generatorType{1};
    uint32_t   seedHash{0};
    BiomeNoise bn{};
    std::unique_ptr<TerrainDensity> terrain;
};

} // namespace

// ---------------------------------------------------------------------------
// Bedrock `level.dat` parser & scanner
// ---------------------------------------------------------------------------
bool parseBedrockLevelDat(const uint8_t* data, size_t size, BedrockLevelDatInfo& out) noexcept {
    out = {};
    if (!data || size < 16) return false;

    NbtReader r{data, size, 0};
    int32_t formatVer = 0;
    int32_t payloadLen = 0;
    if (!r.readI32(formatVer) || !r.readI32(payloadLen)) return false;
    if (formatVer < 1 || formatVer > 32) return false;
    if (payloadLen <= 0 || static_cast<size_t>(payloadLen) > size - 8) return false;

    // Limit reader view to the declared NBT payload.
    r.size = 8 + static_cast<size_t>(payloadLen);

    uint8_t rootType = 0;
    if (!r.readU8(rootType) || rootType != 10) return false;
    std::string rootName;
    if (!r.readString(rootName)) return false;

    bool foundSeed = false;
    while (r.pos < r.size) {
        uint8_t tagType = 0;
        if (!r.readU8(tagType)) break;
        if (tagType == 0) break;

        std::string key;
        if (!r.readString(key)) break;

        if (tagType == 4 && key == "RandomSeed") {
            if (!r.readI64(out.seed)) break;
            foundSeed = true;
        } else if (tagType == 8 && key == "LevelName") {
            if (!r.readString(out.levelName)) break;
        } else if (tagType == 4 && key == "LastPlayed") {
            if (!r.readI64(out.lastPlayed)) break;
        } else if (tagType == 3 && key == "Generator") {
            if (!r.readI32(out.generatorType)) break;
        } else {
            if (!r.skipPayload(tagType, 1)) break;
        }
    }

    out.valid = foundSeed;
    return out.valid;
}

bool readBedrockLevelDatFile(const std::string& filePath, BedrockLevelDatInfo& out) {
    out = {};
    std::ifstream in(filePath, std::ios::binary | std::ios::ate);
    if (!in.is_open()) return false;
    const std::streamsize sz = in.tellg();
    if (sz < 16 || sz > 16 * 1024 * 1024) return false;
    std::vector<uint8_t> buf(static_cast<size_t>(sz));
    in.seekg(0, std::ios::beg);
    if (!in.read(reinterpret_cast<char*>(buf.data()), sz)) return false;
    if (!parseBedrockLevelDat(buf.data(), buf.size(), out)) return false;
    out.path = filePath;
    return true;
}

// The game keeps the open world's LevelDB files open, so /proc/self/fd names it exactly,
// wherever the launcher stores it.
static std::string openWorldDir() {
    std::error_code ec;
    for (std::filesystem::directory_iterator it("/proc/self/fd", ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code linkEc;
        const std::string target = std::filesystem::read_symlink(it->path(), linkEc).string();
        if (linkEc || target.find("minecraftWorlds/") == std::string::npos) continue;
        const size_t db = target.rfind("/db/");
        if (db != std::string::npos) return target.substr(0, db);
    }
    return {};
}

std::string openMinecraftWorldDir() {
    return openWorldDir();
}

std::vector<std::string> candidateMinecraftWorldsDirs(const std::string& modConfigDir,
                                                      const std::string& modDataDir) {
    std::vector<std::string> dirs;
    auto pushUnique = [&](const std::string& p) {
        if (p.empty()) return;
        if (std::find(dirs.begin(), dirs.end(), p) == dirs.end()) dirs.push_back(p);
    };

    // Walk up from LeviLauncher mod dirs to discover scoped `games/com.mojang/minecraftWorlds`.
    auto walkAncestors = [&](const std::string& start) {
        if (start.empty()) return;
        std::filesystem::path cur(start);
        for (int i = 0; i < 8; ++i) {
            pushUnique((cur / "games" / "com.mojang" / "minecraftWorlds").string());
            pushUnique((cur / "minecraftWorlds").string());
            if (!cur.has_parent_path() || cur.parent_path() == cur) break;
            cur = cur.parent_path();
        }
    };
    const std::string open = openWorldDir();
    if (!open.empty()) pushUnique(std::filesystem::path(open).parent_path().string());
    walkAncestors(modDataDir);
    walkAncestors(modConfigDir);

    // Well-known Android LeviLauncher & standard Bedrock paths.
    pushUnique("/storage/emulated/0/Android/data/org.levimc.launcher/files/games/com.mojang/minecraftWorlds");
    pushUnique("/sdcard/Android/data/org.levimc.launcher/files/games/com.mojang/minecraftWorlds");
    pushUnique("/storage/emulated/0/Android/data/com.mojang.minecraftpe/files/games/com.mojang/minecraftWorlds");
    pushUnique("/storage/emulated/0/games/com.mojang/minecraftWorlds");
    pushUnique("/sdcard/games/com.mojang/minecraftWorlds");
    return dirs;
}

BedrockLevelDatInfo detectLatestWorldLevelDat(const std::vector<std::string>& worldsDirs) {
    BedrockLevelDatInfo best{};
    std::filesystem::file_time_type bestMtime{};
    bool hasBest = false;

    const std::string open = openWorldDir();
    if (!open.empty() && readBedrockLevelDatFile(open + "/level.dat", best)) return best;
    best = {};

    for (const auto& dir : worldsDirs) {
        std::error_code ec;
        if (!std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec)) continue;

        for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
            if (ec || !entry.is_directory(ec)) continue;
            const auto dbPath = entry.path() / "db";
            if (!std::filesystem::is_directory(dbPath, ec)) continue;
            const auto datPath = entry.path() / "level.dat";
            if (!std::filesystem::exists(datPath, ec)) continue;

            BedrockLevelDatInfo info{};
            if (!readBedrockLevelDatFile(datPath.string(), info)) continue;

            std::filesystem::file_time_type mtime{};
            mtime = std::filesystem::last_write_time(datPath, ec);

            bool better = !hasBest;
            if (!better) {
                if (info.lastPlayed != best.lastPlayed) {
                    better = info.lastPlayed > best.lastPlayed;
                } else {
                    better = mtime > bestMtime;
                }
            }
            if (better) {
                best = std::move(info);
                bestMtime = mtime;
                hasBest = true;
            }
        }
    }
    return best;
}

bool parseSeedString(const std::string& text, int64_t& outSeed) noexcept {
    size_t a = 0;
    while (a < text.size() && (text[a] == ' ' || text[a] == '\t' || text[a] == '\n' || text[a] == '\r')) ++a;
    size_t b = text.size();
    while (b > a && (text[b - 1] == ' ' || text[b - 1] == '\t' || text[b - 1] == '\n' || text[b - 1] == '\r')) --b;
    if (a == b) return false;
    const std::string trimmed = text.substr(a, b - a);
    if (trimmed == "auto" || trimmed == "AUTO") return false;

    char* end = nullptr;
    const long long val = std::strtoll(trimmed.c_str(), &end, 10);
    if (end == trimmed.c_str() + trimmed.size()) {
        outSeed = static_cast<int64_t>(val);
        return true;
    }
    // Match Java/Bedrock string-seed hash (32-bit signed Java String.hashCode).
    int32_t h = 0;
    for (unsigned char ch : trimmed) {
        h = static_cast<int32_t>(static_cast<uint32_t>(h) * 31u + ch);
    }
    outSeed = static_cast<int64_t>(h);
    return true;
}

// ---------------------------------------------------------------------------
// WorldGenLod implementation
// ---------------------------------------------------------------------------
struct RealBorderAnchor {
    int32_t worldX{0};
    int32_t worldZ{0};
    float   deltaY{0.0f}; // avgRealY - avgGenY
};

constexpr size_t kMaxRealAnchors = 256;

static float evalAnchorOffset(const std::vector<RealBorderAnchor>& anchors, int wx, int wz) noexcept {
    if (anchors.empty()) return 0.0f;
    constexpr float kMaxRadius = 24.0f;
    constexpr float kMaxRadius2 = kMaxRadius * kMaxRadius;
    float weightedSum = 0.0f;
    float weightTotal = 0.0f;
    for (const auto& a : anchors) {
        const float dx = static_cast<float>(wx - a.worldX);
        const float dz = static_cast<float>(wz - a.worldZ);
        const float d2 = dx * dx + dz * dz;
        if (d2 >= kMaxRadius2) continue;
        const float t = 1.0f - (std::sqrt(d2) / kMaxRadius);
        const float w = t * t * (3.0f - 2.0f * t); // smoothstep falloff
        weightedSum += a.deltaY * w;
        weightTotal += w;
    }
    if (weightTotal <= 1e-4f) return 0.0f;
    return std::clamp(weightedSum / weightTotal, -3.0f, 3.0f);
}

struct WorldGenLod::Impl {
    mutable std::mutex               mutex;
    std::shared_ptr<ClimateSnapshot> snap;
    std::vector<RealBorderAnchor>    anchors;

    std::shared_ptr<ClimateSnapshot> current() const {
        std::lock_guard<std::mutex> lock(mutex);
        return snap;
    }

    std::vector<RealBorderAnchor> copyAnchors() const {
        std::lock_guard<std::mutex> lock(mutex);
        return anchors;
    }
};

WorldGenLod::WorldGenLod(int64_t seed, int32_t generatorType)
    : mImpl(new Impl())
{
    setSeed(seed, generatorType);
}

WorldGenLod::~WorldGenLod() {
    delete mImpl;
}

void WorldGenLod::setSeed(int64_t seed, int32_t generatorType) {
    auto next = std::make_shared<ClimateSnapshot>(seed, generatorType);
    std::lock_guard<std::mutex> lock(mImpl->mutex);
    mImpl->snap = std::move(next);
    mImpl->anchors.clear();
}

void WorldGenLod::clearRealAnchors() noexcept {
    if (!mImpl) return;
    std::lock_guard<std::mutex> lock(mImpl->mutex);
    mImpl->anchors.clear();
}

int64_t WorldGenLod::seed() const noexcept {
    auto s = mImpl->current();
    return s ? s->seed : 0;
}

int32_t WorldGenLod::generatorType() const noexcept {
    auto s = mImpl->current();
    return s ? s->generatorType : 1;
}

namespace {

struct LatticeNodeCache {
    struct Node {
        int32_t qx{0};
        int32_t qz{0};
        std::array<int64_t, 6> np{};
    };

    const ClimateSnapshot& snap;
    int32_t minQx{0}, minQz{0};
    int32_t width{0}, height{0};
    std::vector<int32_t> indexGrid;
    std::vector<Node>    nodes;

    LatticeNodeCache(const ClimateSnapshot& s, int minWx, int maxWx, int minWz, int maxWz)
        : snap(s)
    {
        if (snap.generatorType == 2) return;
        const int x0 = static_cast<int>(std::floor(static_cast<float>(minWx) * 0.25f));
        const int x1 = static_cast<int>(std::floor(static_cast<float>(maxWx) * 0.25f)) + 1;
        const int z0 = static_cast<int>(std::floor(static_cast<float>(minWz) * 0.25f));
        const int z1 = static_cast<int>(std::floor(static_cast<float>(maxWz) * 0.25f)) + 1;
        minQx = x0;
        minQz = z0;
        width = std::max(1, x1 - x0 + 1);
        height = std::max(1, z1 - z0 + 1);
        indexGrid.assign(static_cast<size_t>(width * height), -1);
        nodes.reserve(static_cast<size_t>(std::min(width * height, 1024)));
    }

    const int64_t* getNode(int qx, int qz) noexcept {
        const int lx = qx - minQx;
        const int lz = qz - minQz;
        if (lx < 0 || lx >= width || lz < 0 || lz >= height) {
            static thread_local int64_t scratch[6];
            sampleBiomeNoise(&snap.bn, scratch, qx, 0, qz, nullptr, SAMPLE_NO_BIOME);
            return scratch;
        }
        int32_t& slot = indexGrid[static_cast<size_t>(lx * height + lz)];
        if (slot < 0) {
            slot = static_cast<int32_t>(nodes.size());
            Node n{};
            n.qx = qx;
            n.qz = qz;
            sampleBiomeNoise(&snap.bn, n.np.data(), qx, 0, qz, nullptr, SAMPLE_NO_BIOME);
            nodes.push_back(n);
        }
        return nodes[static_cast<size_t>(slot)].np.data();
    }
};

inline int floorDivInt(int a, int b) noexcept {
    return (a >= 0) ? (a / b) : ((a - b + 1) / b);
}

inline void evalColumnFromClimate(
    const ClimateSnapshot& snap,
    int wx, int wz,
    float tx, float tz,
    const int64_t* np00, const int64_t* np10,
    const int64_t* np01, const int64_t* np11,
    int& outSurfaceY, int& outBiomeId,
    Rgb& outRgb, bool& outFrozenWater, bool& outForest) noexcept
{
    auto bilerp = [&](int idx) -> float {
        const float a = static_cast<float>(np00[idx]) * (1.0f - tx) + static_cast<float>(np10[idx]) * tx;
        const float b = static_cast<float>(np01[idx]) * (1.0f - tx) + static_cast<float>(np11[idx]) * tx;
        return (a * (1.0f - tz) + b * tz) / 10000.0f;
    };

    const float t = bilerp(NP_TEMPERATURE);
    const float h = bilerp(NP_HUMIDITY);
    const float c = bilerp(NP_CONTINENTALNESS);
    const float e = bilerp(NP_EROSION);
    const float d = bilerp(NP_DEPTH);
    const float w = bilerp(NP_WEIRDNESS);

    // The height comes from the game's own density functions, not from the biome noise.
    const int surfaceY = std::clamp(snap.terrain->surfaceY(wx, wz), -60, 256);

    const float surfaceDepth = d - static_cast<float>(surfaceY) / 128.0f;
    int64_t npSurface[6] = {
        static_cast<int64_t>(t * 10000.0f),
        static_cast<int64_t>(h * 10000.0f),
        static_cast<int64_t>(c * 10000.0f),
        static_cast<int64_t>(e * 10000.0f),
        static_cast<int64_t>(surfaceDepth * 10000.0f),
        static_cast<int64_t>(w * 10000.0f)
    };
    outBiomeId = climateToBiome(MC_26_4, reinterpret_cast<const uint64_t*>(npSurface), nullptr);

    outSurfaceY = surfaceY;
    biomeSurfacePalette(outBiomeId, surfaceY, snap.seedHash, wx, wz, outRgb, outFrozenWater, outForest, c);
}

void sampleWithCache(const ClimateSnapshot& snap, LatticeNodeCache* cache, int wx, int wz,
                     int& outSurfaceY, int& outBiomeId,
                     Rgb& outRgb, bool& outFrozenWater, bool& outForest) noexcept
{
    if (snap.generatorType == 2) {
        outSurfaceY = -60;
        outBiomeId = plains;
        outRgb = {112, 148, 74};
        outFrozenWater = false;
        outForest = false;
        return;
    }

    const float qxF = static_cast<float>(wx) * 0.25f;
    const float qzF = static_cast<float>(wz) * 0.25f;
    const int qx0 = static_cast<int>(std::floor(qxF));
    const int qz0 = static_cast<int>(std::floor(qzF));
    const float tx = qxF - static_cast<float>(qx0);
    const float tz = qzF - static_cast<float>(qz0);

    if (cache) {
        const int64_t* np00 = cache->getNode(qx0,     qz0    );
        const int64_t* np10 = cache->getNode(qx0 + 1, qz0    );
        const int64_t* np01 = cache->getNode(qx0,     qz0 + 1);
        const int64_t* np11 = cache->getNode(qx0 + 1, qz0 + 1);
        evalColumnFromClimate(snap, wx, wz, tx, tz, np00, np10, np01, np11,
                              outSurfaceY, outBiomeId, outRgb, outFrozenWater, outForest);
    } else {
        int64_t np00[6]{}, np10[6]{}, np01[6]{}, np11[6]{};
        sampleBiomeNoise(&snap.bn, np00, qx0,     0, qz0,     nullptr, SAMPLE_NO_BIOME);
        sampleBiomeNoise(&snap.bn, np10, qx0 + 1, 0, qz0,     nullptr, SAMPLE_NO_BIOME);
        sampleBiomeNoise(&snap.bn, np01, qx0,     0, qz0 + 1, nullptr, SAMPLE_NO_BIOME);
        sampleBiomeNoise(&snap.bn, np11, qx0 + 1, 0, qz0 + 1, nullptr, SAMPLE_NO_BIOME);
        evalColumnFromClimate(snap, wx, wz, tx, tz, np00, np10, np01, np11,
                              outSurfaceY, outBiomeId, outRgb, outFrozenWater, outForest);
    }
}

struct TreeCrownSample {
    bool active{false};  // this column has leaves
    bool trunk{false};   // ... and the trunk
    int  bottom{0}, top{0};  // world Y of the leaves (top exclusive)
    int  trunkTop{0};
    Rgb  canopyRgb{};
    uint8_t leafTex{0}, logTex{0};
};

enum class TreeShape { Round, Cone, Flat, Jungle, Dome };

// The leaves of one column of a tree of trunk height h, as heights above the ground at the trunk.
// (dx, dz) is the offset from the trunk; false = no leaves there.
bool crownColumn(TreeShape shape, int h, int dx, int dz, int& lo, int& hi) noexcept {
    const int ax = std::abs(dx), az = std::abs(dz);
    const int ring = std::max(ax, az);
    const bool corner = ax == az;
    switch (shape) {
        case TreeShape::Round:  // oak, birch: two wide layers, two narrow ones on top
            if (ring > 2 || (ring == 2 && corner)) return false;
            lo = h - 2;
            hi = ring == 2 ? h : (ring == 1 && corner ? h + 1 : h + 2);
            return true;
        case TreeShape::Cone:  // spruce: a tapering spire
            if (ring > 2 || (ring == 2 && corner)) return false;
            lo = std::max(2, h / 3);
            hi = ring == 0 ? h + 2 : ring == 1 ? (corner ? h - 3 : h - 1) : lo + 2;
            return hi > lo;
        case TreeShape::Flat:  // acacia: a thin wide disc
            if (ax + az > 4) return false;
            lo = h - 1;
            hi = ax + az <= 2 ? h + 1 : h;
            return true;
        case TreeShape::Jungle:
            if (ax * ax + az * az > 10) return false;
            lo = h - 2;
            hi = ring <= 1 ? h + 2 : h;
            return true;
        case TreeShape::Dome:  // cherry, dark oak: broad and low
            if (ax * ax + az * az > 10) return false;
            lo = ring <= 1 ? h - 2 : h - 1;
            hi = ring <= 1 ? h + 2 : h + 1;
            return true;
    }
    return false;
}

// Deterministic jittered-grid trees: one trunk and species-shaped crown per chosen cell (LOD0 only).
template <class GroundAt>
TreeCrownSample sampleTreeCrown(
    LodLevel level, int biomeId, bool isForest, bool isFrozen,
    int surfaceY, uint32_t seedHash, int wx, int wz, GroundAt&& groundAt) noexcept
{
    TreeCrownSample out{};
    if (level > LodLevel::Lod0 || isFrozen || surfaceY < 58 || surfaceY > 152) {
        return out;
    }

    int densityPct = 0;
    int minH = 4, extraH = 3;
    TreeShape shape = TreeShape::Round;
    Rgb leafRgb{72, 114, 52};
    uint8_t leafTex = tex::Leaves, logTex = tex::LogOak;
    bool autumn = false;  // poplars: red, orange or yellow

    switch (biomeId) {
        case jungle:
        case jungle_hills:
        case modified_jungle:
        case bamboo_jungle:
        case bamboo_jungle_hills:
            densityPct = 62; minH = 7; extraH = 4; shape = TreeShape::Jungle;
            leafTex = tex::LeavesJungle; logTex = tex::LogJungle;
            break;
        case jungle_edge:
        case modified_jungle_edge:
            densityPct = 36; minH = 6; shape = TreeShape::Jungle;
            leafTex = tex::LeavesJungle; logTex = tex::LogJungle;
            break;
        case dark_forest:
        case dark_forest_hills:
            densityPct = 68; minH = 5; extraH = 2; shape = TreeShape::Dome;
            leafTex = tex::LeavesDarkOak; logTex = tex::LogDarkOak;
            break;
        case taiga:
        case taiga_hills:
        case taiga_mountains:
        case giant_tree_taiga:
        case giant_tree_taiga_hills:
        case giant_spruce_taiga:
        case giant_spruce_taiga_hills:
        case snowy_taiga:
        case snowy_taiga_hills:
        case snowy_taiga_mountains:
        case grove:
            densityPct = 50; minH = 6; extraH = 4; shape = TreeShape::Cone;
            leafTex = tex::LeavesSpruce; logTex = tex::LogSpruce;
            break;
        case dappled_forest:
            densityPct = 52; minH = 5;
            logTex = tex::LogBirch;
            autumn = true;  // colour is picked per tree below
            break;
        case cherry_grove:
            densityPct = 34; minH = 4; shape = TreeShape::Dome;
            leafRgb = {226, 168, 192};
            leafTex = tex::LeavesCherry; logTex = tex::LogCherry;
            break;
        case birch_forest:
        case birch_forest_hills:
        case tall_birch_forest:
        case tall_birch_hills:
            densityPct = 48; minH = 5;
            leafTex = tex::LeavesBirch; logTex = tex::LogBirch;
            break;
        case forest:
        case flower_forest:
        case wooded_hills:
        case wooded_mountains:
            densityPct = 46;
            break;
        case pale_garden:
            densityPct = 52; minH = 5; shape = TreeShape::Dome;
            leafRgb = {112, 120, 108};
            leafTex = tex::LeavesPaleOak; logTex = tex::LogPaleOak;
            break;
        case savanna:
        case savanna_plateau:
        case shattered_savanna:
        case shattered_savanna_plateau:
            densityPct = 16; minH = 4; extraH = 2; shape = TreeShape::Flat;
            leafTex = tex::LeavesAcacia; logTex = tex::LogAcacia;
            break;
        case swamp:
        case swamp_hills:
            densityPct = 28;
            break;
        case mangrove_swamp:
            densityPct = 40; minH = 5;
            leafTex = tex::LeavesMangrove; logTex = tex::LogMangrove;
            break;
        case plains:
        case sunflower_plains:
        case meadow:
            densityPct = 3;
            break;
        default:
            if (isForest) densityPct = 40;
            break;
    }

    if (densityPct <= 0) return out;

    // Real leaf colours: biome tint, except the leaves that have their own.
    if (biomeId != cherry_grove && biomeId != pale_garden) {
        Rgb grass{}, leaves{};
        biomeTint(biomeId, grass, leaves);
        if (leafTex == tex::LeavesSpruce) leaves = {0x61, 0x99, 0x61};
        if (leafTex == tex::LeavesBirch) leaves = {0x80, 0xA7, 0x55};
        leafRgb = tinted(leaves, kLeafGrey);
    }

    constexpr int kCell = 7;
    const int baseCX = floorDivInt(wx, kCell);
    const int baseCZ = floorDivInt(wz, kCell);

    for (int ox = -1; ox <= 1; ++ox) {
        for (int oz = -1; oz <= 1; ++oz) {
            const int cx = baseCX + ox;
            const int cz = baseCZ + oz;
            const uint32_t h = hashCoord(cx, cz, seedHash ^ 0xBEEF42u);
            if (static_cast<int>(h % 100u) >= densityPct) continue;

            const int tx = cx * kCell + 1 + static_cast<int>((h >> 8) % 5u);
            const int tz = cz * kCell + 1 + static_cast<int>((h >> 12) % 5u);
            const int height = minH + static_cast<int>((h >> 16) % static_cast<uint32_t>(extraH));
            int lo = 0, hi = 0;
            const bool trunk = wx == tx && wz == tz;
            if (!crownColumn(shape, height, wx - tx, wz - tz, lo, hi)) continue;

            // The whole tree stands on the ground under its trunk, so it stays one shape on slopes.
            const int base = trunk ? surfaceY : groundAt(tx, tz);
            if (base < 62) continue;
            const int bottom = std::max(base + 1 + lo, surfaceY + 1);
            const int top = base + 1 + hi;
            if (top <= bottom) continue;
            if (trunk) {
                out.trunk = true;
                out.trunkTop = base + height;
                out.logTex = logTex;
            }
            const bool highest = !out.active || top > out.top;
            out.bottom = out.active ? std::min(out.bottom, bottom) : bottom;
            out.active = true;
            if (!highest) continue;
            out.top = top;
            out.leafTex = leafTex;
            if (autumn) {
                const uint32_t pick = (h >> 20) % 3u;
                leafRgb = pick == 0 ? Rgb{150, 52, 40} : pick == 1 ? Rgb{200, 112, 36} : Rgb{204, 168, 50};
            }
            out.canopyRgb = leafRgb;
        }
    }
    return out;
}

} // namespace

void WorldGenLod::sampleSurface(int wx, int wz, int& outSurfaceY, int& outBiomeId,
                                uint8_t& outR, uint8_t& outG, uint8_t& outB,
                                bool& outIsFrozenWater, bool& outIsForest) const noexcept {
    auto snap = mImpl->current();
    if (!snap) {
        outSurfaceY = 64;
        outBiomeId = plains;
        outR = 104; outG = 142; outB = 74;
        outIsFrozenWater = false;
        outIsForest = false;
        return;
    }
    Rgb rgb{};
    sampleWithCache(*snap, nullptr, wx, wz, outSurfaceY, outBiomeId, rgb, outIsFrozenWater, outIsForest);
    outR = rgb.r; outG = rgb.g; outB = rgb.b;
}

void WorldGenLod::recordRealAnchor(const LodSectionData& realSection) noexcept {
    if (!mImpl || realSection.isGenerated || realSection.pos.level != LodLevel::Lod0) return;
    auto snap = mImpl->current();
    if (!snap || snap->generatorType == 2) return;

    const int baseX = realSection.pos.worldMinX();
    const int baseZ = realSection.pos.worldMinZ();
    double sumDiff = 0.0;
    int samples = 0;

    // Sample a sparse 4x4 grid inside the real LOD0 chunk to estimate macro height delta.
    for (int lx = 2; lx < kSectionCells; lx += 4) {
        for (int lz = 2; lz < kSectionCells; lz += 4) {
            const auto& col = realSection.at(lx, lz);
            const auto* top = col.topOpaque();
            if (!top) continue;
            const auto* water = col.topWater();
            if (water && water->maxY() >= top->maxY()) continue; // skip deep ocean columns

            int genY = 64, biome = plains;
            Rgb rgb{};
            bool frozen = false, forest = false;
            sampleWithCache(*snap, nullptr, baseX + lx, baseZ + lz, genY, biome, rgb, frozen, forest);
            // top->maxY() is exclusive (surfaceY + 1), while genY is inclusive surfaceY.
            const int realSurfaceY = top->maxY() - 1;
            const int diff = realSurfaceY - genY;
            if (std::abs(diff) > 8) continue;
            sumDiff += static_cast<double>(diff);
            ++samples;
        }
    }
    if (samples < 4) return;

    const float avgDelta = std::clamp(static_cast<float>(sumDiff / samples), -3.0f, 3.0f);
    const int32_t cx = baseX + kSectionCells / 2;
    const int32_t cz = baseZ + kSectionCells / 2;

    std::lock_guard<std::mutex> lock(mImpl->mutex);
    // Update nearby anchor if one already exists within 12 blocks.
    for (auto& a : mImpl->anchors) {
        const int dx = a.worldX - cx;
        const int dz = a.worldZ - cz;
        if (dx * dx + dz * dz <= 144) {
            a.worldX = cx;
            a.worldZ = cz;
            a.deltaY = a.deltaY * 0.5f + avgDelta * 0.5f;
            return;
        }
    }
    if (mImpl->anchors.size() >= kMaxRealAnchors) {
        mImpl->anchors.erase(mImpl->anchors.begin());
    }
    mImpl->anchors.push_back({cx, cz, avgDelta});
}

void WorldGenLod::tintCapturedSection(LodSectionData& realSection) const noexcept {
    if (!mImpl || realSection.isGenerated || realSection.pos.level != LodLevel::Lod0) return;
    auto snap = mImpl->current();
    if (!snap) return;

    const int baseX = realSection.pos.worldMinX();
    const int baseZ = realSection.pos.worldMinZ();
    LatticeNodeCache lattice(*snap, baseX, baseX + kSectionCells - 1, baseZ, baseZ + kSectionCells - 1);

    for (int lx = 0; lx < kSectionCells; ++lx) {
        const int wx = baseX + lx;
        for (int lz = 0; lz < kSectionCells; ++lz) {
            auto& col = realSection.at(lx, lz);
            if (col.spans.empty()) continue;

            bool anyTint = false;
            for (const auto& sp : col.spans) {
                if ((sp.flags() & kDataFlagNeedsBiomeTint) != 0) {
                    anyTint = true;
                    break;
                }
            }
            if (!anyTint) continue;

            const int wz = baseZ + lz;
            int sy = 64, biomeId = plains;
            Rgb biomeRgb{};
            bool frozen = false, forest = false;
            sampleWithCache(*snap, &lattice, wx, wz, sy, biomeId, biomeRgb, frozen, forest);

            for (auto& sp : col.spans) {
                const uint8_t fl = sp.flags();
                if ((fl & kDataFlagNeedsBiomeTint) == 0) continue;

                uint8_t nr = sp.r(), ng = sp.g(), nb = sp.b();
                if (sp.isWater()) {
                    const bool warm = (biomeId == warm_ocean || biomeId == deep_warm_ocean ||
                                       biomeId == lukewarm_ocean || biomeId == deep_lukewarm_ocean);
                    const bool cold = (biomeId == cold_ocean || biomeId == deep_cold_ocean ||
                                       biomeId == frozen_ocean || biomeId == deep_frozen_ocean);
                    const bool swampW = (biomeId == swamp || biomeId == swamp_hills || biomeId == mangrove_swamp);
                    if (warm) { nr = 58; ng = 186; nb = 212; }
                    else if (swampW) { nr = 86; ng = 124; nb = 98; }
                    else if (cold) { nr = 48; ng = 110; nb = 186; }
                    else { nr = 52; ng = 138; nb = 224; }
                } else {
                    Rgb grassTint{}, leafTint{};
                    biomeTint(biomeId, grassTint, leafTint);
                    if ((fl & kDataFlagFoliage) != 0) {
                        const Rgb c = tinted(leafTint, kLeafGrey);
                        nr = c.r, ng = c.g, nb = c.b;
                    } else if (!(nr > 210 && ng > 215 && nb > 220)) {
                        const Rgb c = tinted(grassTint, kGrassGrey);
                        nr = c.r, ng = c.g, nb = c.b;
                    }
                }

                if (!sp.isWater()) pack::scaleTinted((fl & kDataFlagFoliage) != 0, nr, ng, nb);

                const uint8_t cleanFlags = static_cast<uint8_t>(fl & ~kDataFlagNeedsBiomeTint);
                sp = FullDataPoint::make(nr, ng, nb, sp.minY(), sp.height(),
                                         sp.material(), sp.blockLight(), sp.skyLight(), cleanFlags);
            }
        }
    }
}

LodSectionData WorldGenLod::generateSection(const SectionPos& pos, int biomeBlendRadius, bool enableBorderStitching) const {
    LodSectionData section;
    section.pos = pos;
    section.revision = 1;
    section.isGenerated = true;

    auto snap = mImpl->current();
    if (!snap) return section;

    // Heights are the game's own, so they are no longer nudged toward nearby real chunks.
    (void)enableBorderStitching;
    const auto anchors = std::vector<RealBorderAnchor>{};

    const int step = blockStepForLevel(pos.level);
    const int baseX = pos.worldMinX();
    const int baseZ = pos.worldMinZ();
    constexpr int kSeaLevel = 62;

    // Sample at least a 1-cell border so accurate surface slope & cliff detection work even if blend=0.
    const int samplePad = std::max(1, std::clamp(biomeBlendRadius, 0, 2));
    const int blendPad  = std::clamp(biomeBlendRadius, 0, 2);
    const int gridW = kSectionCells + samplePad * 2;
    const int minWx = baseX - samplePad * step + step / 2;
    const int maxWx = baseX + (gridW - 1 - samplePad) * step + step / 2;
    const int minWz = baseZ - samplePad * step + step / 2;
    const int maxWz = baseZ + (gridW - 1 - samplePad) * step + step / 2;
    LatticeNodeCache lattice(*snap, minWx, maxWx, minWz, maxWz);

    struct SampleCell {
        int  y{64};
        int  biome{plains};
        Rgb  rgb{};
        bool frozen{false};
        bool forest{false};
    };

    std::vector<SampleCell> grid(static_cast<size_t>(gridW * gridW));
    std::unordered_map<uint64_t, int> trunkGround;  // ground height under each tree met
    auto isMountainPeakBiome = [](int b) noexcept -> bool {
        return b == jagged_peaks || b == frozen_peaks || b == snowy_slopes ||
               b == stony_peaks || b == grove || b == mountains || b == wooded_mountains;
    };
    const bool peakPreserve = false;  // inflated mountains
    const int subOff = step / 4;
    for (int gx = 0; gx < gridW; ++gx) {
        const int cellMinX = baseX + (gx - samplePad) * step;
        const int wxCenter = cellMinX + step / 2;
        for (int gz = 0; gz < gridW; ++gz) {
            const int cellMinZ = baseZ + (gz - samplePad) * step;
            const int wzCenter = cellMinZ + step / 2;
            auto& sc = grid[static_cast<size_t>(gx * gridW + gz)];
            int bestWx = wxCenter;
            int bestWz = wzCenter;
            sampleWithCache(*snap, &lattice, wxCenter, wzCenter, sc.y, sc.biome, sc.rgb, sc.frozen, sc.forest);
            if (peakPreserve) {
                // Only preserve highest sub-cell on true mountain/peak biomes so rolling hills
                // and plains are never inflated into blocky flat-topped mesa plateaus.
                for (int sx = 0; sx < 2; ++sx) {
                    const int swx = cellMinX + (sx == 0 ? subOff : (step - subOff));
                    for (int sz = 0; sz < 2; ++sz) {
                        const int swz = cellMinZ + (sz == 0 ? subOff : (step - subOff));
                        SampleCell cand{};
                        sampleWithCache(*snap, &lattice, swx, swz, cand.y, cand.biome, cand.rgb, cand.frozen, cand.forest);
                        if (isMountainPeakBiome(cand.biome) && (!isMountainPeakBiome(sc.biome) || cand.y > sc.y)) {
                            sc = cand;
                            bestWx = swx;
                            bestWz = swz;
                        }
                    }
                }
            }
            if (!anchors.empty()) {
                const float seaFade = std::clamp(static_cast<float>(sc.y - (kSeaLevel - 8)) / 10.0f, 0.0f, 1.0f);
                if (seaFade > 0.01f) {
                    const float off = evalAnchorOffset(anchors, bestWx, bestWz) * seaFade;
                    if (std::fabs(off) > 0.25f) {
                        sc.y = std::clamp(static_cast<int>(std::lround(sc.y + off)), kMinWorldY + 4, 238);
                    }
                }
            }
        }
    }

    auto cellAt = [&](int gx, int gz) -> const SampleCell& {
        return grid[static_cast<size_t>(gx * gridW + gz)];
    };

    // Crisp step-2 quantization at near rings (LOD0-1) and step-4 at far rings (LOD2-4)
    // preserves subtle biome & slope detail while still enabling strong greedy merging.
    const int qStep = (pos.level == LodLevel::Lod0) ? 2 : 4;

    for (int x = 0; x < kSectionCells; ++x) {
        const int wx = baseX + x * step + step / 2;
        const int cxGrid = x + samplePad;
        for (int z = 0; z < kSectionCells; ++z) {
            const int czGrid = z + samplePad;
            const auto& sc = cellAt(cxGrid, czGrid);
            const int wz = baseZ + z * step + step / 2;

            int sr = 0, sg = 0, sb = 0, count = 0;
            for (int dx = -blendPad; dx <= blendPad; ++dx) {
                for (int dz = -blendPad; dz <= blendPad; ++dz) {
                    const auto& nb = cellAt(cxGrid + dx, czGrid + dz);
                    if (nb.frozen != sc.frozen) continue;
                    sr += nb.rgb.r;
                    sg += nb.rgb.g;
                    sb += nb.rgb.b;
                    ++count;
                }
            }
            if (count == 0) { sr = sc.rgb.r; sg = sc.rgb.g; sb = sc.rgb.b; count = 1; }
            int r = sr / count;
            int g = sg / count;
            int b = sb / count;

            const int dxH = std::abs(cellAt(cxGrid + 1, czGrid).y - cellAt(cxGrid - 1, czGrid).y);
            const int dzH = std::abs(cellAt(cxGrid, czGrid + 1).y - cellAt(cxGrid, czGrid - 1).y);
            const float slope = static_cast<float>(std::max(dxH, dzH)) / static_cast<float>(2 * step);

            int surfaceY = sc.y;
            bool onCliff = false;
            uint8_t surfaceFlags = 0;
            const bool sandyBiome = (sc.biome == desert || sc.biome == desert_hills ||
                                     sc.biome == desert_lakes || sc.biome == beach);
            const bool snowyBiome = (sc.biome == snowy_tundra || sc.biome == snowy_mountains ||
                                     sc.biome == snowy_slopes || sc.biome == frozen_peaks ||
                                     sc.biome == snowy_taiga || sc.biome == grove ||
                                     sc.biome == ice_spikes || sc.biome == snowy_beach);

            if (sandyBiome) {
                surfaceFlags |= kDataFlagSandCliff;
            } else if (snowyBiome && surfaceY >= 68) {
                surfaceFlags |= kDataFlagSnowCliff;
            } else if (!sc.frozen && surfaceY >= 63 &&
                       sc.biome != badlands && sc.biome != eroded_badlands &&
                       sc.biome != stone_shore && sc.biome != stony_peaks) {
                surfaceFlags |= kDataFlagGrassSide;
            }

            onCliff = slope >= 1.45f;  // no trees on a cliff face

            TreeCrownSample crown;
            if (!onCliff && (snap->generatorType == 2 || surfaceY >= kSeaLevel - 4)) {
                crown = sampleTreeCrown(pos.level, sc.biome, sc.forest, sc.frozen, surfaceY, snap->seedHash, wx, wz,
                                        [&](int tx, int tz) {
                                            if (snap->generatorType == 2) return surfaceY;
                                            const uint64_t key = (static_cast<uint64_t>(static_cast<uint32_t>(tx)) << 32) |
                                                                 static_cast<uint32_t>(tz);
                                            const auto found = trunkGround.find(key);
                                            if (found != trunkGround.end()) return found->second;
                                            const int y = std::clamp(snap->terrain->surfaceY(tx, tz), -60, 256);
                                            trunkGround.emplace(key, y);
                                            return y;
                                        });
            }
            // Trees only on land; swamp water keeps its surface.
            const bool hasCanopy = crown.active && (snap->generatorType == 2 || surfaceY >= kSeaLevel);
            if (hasCanopy && !crown.trunk) {
                // Forest floor underneath canopy stays slightly shaded.
                r = static_cast<int>(r * 0.90f);
                g = static_cast<int>(g * 0.92f);
                b = static_cast<int>(b * 0.90f);
            }

            const uint8_t cr = static_cast<uint8_t>((std::clamp(r, 0, 255) / qStep) * qStep);
            const uint8_t cg = static_cast<uint8_t>((std::clamp(g, 0, 255) / qStep) * qStep);
            const uint8_t cb = static_cast<uint8_t>((std::clamp(b, 0, 255) / qStep) * qStep);

            DataColumn& col = section.at(x, z);
            col.spans.clear();
            col.groundTex = sc.rgb.tex;
            col.leafTex = 0;

            if (snap->generatorType != 2 && surfaceY < kSeaLevel) {
                const int depth = kSeaLevel - surfaceY;
                if (sc.frozen) {
                    col.groundTex = tex::Ice;
                    const int spanH = std::max(2, kSeaLevel - kMinWorldY + 1);
                    col.spans.push_back(FullDataPoint::make(164, 200, 236, kMinWorldY, spanH,
                                                            BlockMaterialClass::OpaqueSolid, 0, 15, kDataFlagSnowCliff));
                } else {
                    section.hasWater = true;
                    const float df = std::clamp(static_cast<float>(depth) / 18.0f, 0.0f, 1.0f);
                    const bool warm = (sc.biome == warm_ocean || sc.biome == deep_warm_ocean ||
                                       sc.biome == lukewarm_ocean || sc.biome == deep_lukewarm_ocean);
                    const float shallowR = warm ? 58.0f : 54.0f;
                    const float shallowG = warm ? 186.0f : 148.0f;
                    const float shallowB = warm ? 212.0f : 232.0f;
                    const uint8_t wr = static_cast<uint8_t>((std::clamp(static_cast<int>(shallowR * (1.0f - df) + (warm ? 36.0f : 30.0f) * df), 0, 255) / qStep) * qStep);
                    const uint8_t wg = static_cast<uint8_t>((std::clamp(static_cast<int>(shallowG * (1.0f - df) + (warm ? 134.0f : 96.0f) * df), 0, 255) / qStep) * qStep);
                    const uint8_t wb = static_cast<uint8_t>((std::clamp(static_cast<int>(shallowB * (1.0f - df) + (warm ? 178.0f : 198.0f) * df), 0, 255) / qStep) * qStep);
                    col.spans.push_back(FullDataPoint::make(wr, wg, wb, kSeaLevel, 1,
                                                            BlockMaterialClass::Water, 0, 15, 0));

                    const int clampedBed = std::min(kSeaLevel - 1, surfaceY);
                    const int bedSpan = std::max(1, clampedBed - kMinWorldY + 1);
                    col.spans.push_back(FullDataPoint::make(cr, cg, cb, kMinWorldY, bedSpan,
                                                            BlockMaterialClass::OpaqueSolid, 0, 10, 0));
                }
            } else {
                int solidTop = surfaceY;
                uint8_t solidR = cr, solidG = cg, solidB = cb;
                if (hasCanopy) {
                    col.leafTex = crown.leafTex;
                    col.spans.push_back(FullDataPoint::make(crown.canopyRgb.r, crown.canopyRgb.g, crown.canopyRgb.b,
                                                            crown.bottom, crown.top - crown.bottom,
                                                            BlockMaterialClass::Foliage, 0, 15, kDataFlagFoliage));
                    if (crown.trunk) {
                        // The trunk is the ground column grown upwards, textured as the log.
                        solidTop = crown.trunkTop;
                        col.groundTex = crown.logTex;
                        solidR = 104, solidG = 80, solidB = 52;
                        surfaceFlags = 0;
                    }
                }
                const int spanH = std::max(2, solidTop - kMinWorldY + 1);
                col.spans.push_back(FullDataPoint::make(solidR, solidG, solidB, kMinWorldY, spanH,
                                                        BlockMaterialClass::OpaqueSolid, 0, hasCanopy ? 12 : 15, surfaceFlags));
            }
        }
    }

    section.recomputeBounds();
    pack::recolorGenerated(section);
    return section;
}

void WorldGenLod::sampleNeighborBorders(
    const SectionPos& pos,
    bool needNorth, bool needSouth, bool needWest, bool needEast,
    int16_t* northOpaqueY, int16_t* northWaterY,
    int16_t* southOpaqueY, int16_t* southWaterY,
    int16_t* westOpaqueY,  int16_t* westWaterY,
    int16_t* eastOpaqueY,  int16_t* eastWaterY) const noexcept
{
    if (!needNorth && !needSouth && !needWest && !needEast) return;
    auto snap = mImpl->current();
    if (!snap) return;
    const auto anchors = std::vector<RealBorderAnchor>{};

    const int step = blockStepForLevel(pos.level);
    const int baseX = pos.worldMinX();
    const int baseZ = pos.worldMinZ();
    constexpr int kSeaLevel = 62;

    const int minWx = baseX - (needWest ? step : 0) + step / 2 - step;
    const int maxWx = baseX + (needEast ? kSectionCells : kSectionCells - 1) * step + step / 2 + step;
    const int minWz = baseZ - (needNorth ? step : 0) + step / 2 - step;
    const int maxWz = baseZ + (needSouth ? kSectionCells : kSectionCells - 1) * step + step / 2 + step;
    LatticeNodeCache lattice(*snap, minWx, maxWx, minWz, maxWz);

    auto sampleEdgeCol = [&](int wx, int wz, int16_t& outOpaque, int16_t& outWater) {
        int sy = 64, biome = plains;
        Rgb rgb{};
        bool frozen = false, forest = false;
        sampleWithCache(*snap, &lattice, wx, wz, sy, biome, rgb, frozen, forest);
        if (!anchors.empty()) {
            const float seaFade = std::clamp(static_cast<float>(sy - (kSeaLevel - 8)) / 10.0f, 0.0f, 1.0f);
            if (seaFade > 0.01f) {
                const float off = evalAnchorOffset(anchors, wx, wz) * seaFade;
                if (std::fabs(off) > 0.25f) {
                    sy = std::clamp(static_cast<int>(std::lround(sy + off)), kMinWorldY + 4, 238);
                }
            }
        }
        (void)forest;

        if (snap->generatorType != 2 && sy < kSeaLevel) {
            if (frozen) {
                outOpaque = static_cast<int16_t>(kSeaLevel + 1);
                outWater  = static_cast<int16_t>(kMinWorldY);
            } else {
                outOpaque = static_cast<int16_t>(std::min(kSeaLevel - 1, sy) + 1);
                outWater  = static_cast<int16_t>(kSeaLevel + 1);
            }
        } else {
            outOpaque = static_cast<int16_t>(sy + 1);
            outWater  = static_cast<int16_t>(kMinWorldY);
        }
    };

    if (needNorth && northOpaqueY && northWaterY) {
        const int wz = baseZ - step + step / 2;
        for (int x = 0; x < kSectionCells; ++x) {
            sampleEdgeCol(baseX + x * step + step / 2, wz, northOpaqueY[x], northWaterY[x]);
        }
    }
    if (needSouth && southOpaqueY && southWaterY) {
        const int wz = baseZ + kSectionCells * step + step / 2;
        for (int x = 0; x < kSectionCells; ++x) {
            sampleEdgeCol(baseX + x * step + step / 2, wz, southOpaqueY[x], southWaterY[x]);
        }
    }
    if (needWest && westOpaqueY && westWaterY) {
        const int wx = baseX - step + step / 2;
        for (int z = 0; z < kSectionCells; ++z) {
            sampleEdgeCol(wx, baseZ + z * step + step / 2, westOpaqueY[z], westWaterY[z]);
        }
    }
    if (needEast && eastOpaqueY && eastWaterY) {
        const int wx = baseX + kSectionCells * step + step / 2;
        for (int z = 0; z < kSectionCells; ++z) {
            sampleEdgeCol(wx, baseZ + z * step + step / 2, eastOpaqueY[z], eastWaterY[z]);
        }
    }
}

const char* WorldGenLod::biomeName(int biomeId) noexcept {
    switch (biomeId) {
        case ocean: return "ocean";
        case deep_ocean: return "deep_ocean";
        case frozen_ocean: return "frozen_ocean";
        case deep_frozen_ocean: return "deep_frozen_ocean";
        case cold_ocean: return "cold_ocean";
        case deep_cold_ocean: return "deep_cold_ocean";
        case lukewarm_ocean: return "lukewarm_ocean";
        case deep_lukewarm_ocean: return "deep_lukewarm_ocean";
        case warm_ocean: return "warm_ocean";
        case plains: return "plains";
        case sunflower_plains: return "sunflower_plains";
        case desert: return "desert";
        case desert_hills: return "desert_hills";
        case desert_lakes: return "desert_lakes";
        case forest: return "forest";
        case flower_forest: return "flower_forest";
        case birch_forest: return "birch_forest";
        case tall_birch_forest: return "old_growth_birch_forest";
        case dark_forest: return "dark_forest";
        case pale_garden: return "pale_garden";
        case taiga: return "taiga";
        case snowy_taiga: return "snowy_taiga";
        case giant_tree_taiga: return "old_growth_pine_taiga";
        case giant_spruce_taiga: return "old_growth_spruce_taiga";
        case swamp: return "swamp";
        case mangrove_swamp: return "mangrove_swamp";
        case river: return "river";
        case frozen_river: return "frozen_river";
        case beach: return "beach";
        case snowy_beach: return "snowy_beach";
        case stone_shore: return "stony_shore";
        case snowy_tundra: return "snowy_plains";
        case ice_spikes: return "ice_spikes";
        case savanna: return "savanna";
        case savanna_plateau: return "savanna_plateau";
        case shattered_savanna: return "windswept_savanna";
        case badlands: return "badlands";
        case eroded_badlands: return "eroded_badlands";
        case wooded_badlands_plateau: return "wooded_badlands";
        case jungle: return "jungle";
        case jungle_edge: return "sparse_jungle";
        case bamboo_jungle: return "bamboo_jungle";
        case cherry_grove: return "cherry_grove";
        case meadow: return "meadow";
        case grove: return "grove";
        case snowy_slopes: return "snowy_slopes";
        case jagged_peaks: return "jagged_peaks";
        case frozen_peaks: return "frozen_peaks";
        case stony_peaks: return "stony_peaks";
        case mountains: return "windswept_hills";
        case wooded_mountains: return "windswept_forest";
        case gravelly_mountains: return "windswept_gravelly_hills";
        case mushroom_fields: return "mushroom_fields";
        case sulfur_caves: return "sulfur_caves";
        case dappled_forest: return "dappled_forest";
        case ice_caves: return "ice_caves";
        default: return "unknown";
    }
}

} // namespace bedrock_lod
