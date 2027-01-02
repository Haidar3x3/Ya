#include "bedrock_lod/tex_layers.hpp"
#include "bedrock_lod/pack_colors.hpp"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <unordered_map>

namespace bedrock_lod::tex {
namespace {

namespace fs = std::filesystem;

uint32_t le16(const uint8_t* p) { return p[0] | (p[1] << 8); }
uint32_t le32(const uint8_t* p) { return le16(p) | (le16(p + 2) << 16); }

bool readImageFile(const fs::path& file, pack::Image& img) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return false;
    const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return pack::decodeImage(bytes.data(), bytes.size(), img);
}

// Every png / tga below dir by file name; the first one found wins.
using Index = std::unordered_map<std::string, fs::path>;

Index indexBelow(const fs::path& dir) {
    Index out;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const auto ext = it->path().extension();
        if (ext == ".png" || ext == ".tga") out.emplace(it->path().stem().string(), it->path());
    }
    return out;
}

bool load(const Index& index, const char* name, pack::Image& img) {
    const auto it = index.find(name);
    return it != index.end() && readImageFile(it->second, img);
}

bool isLeaves(int l) { return l == Leaves || (l >= LeavesSpruce && l <= LeavesPaleOak); }
// Grey textures the game colours per biome; the others already have their colour.
bool greyLeaves(int l) { return l == Leaves || (l >= LeavesSpruce && l <= LeavesMangrove); }

// Copies the first frame to kSize. tinted: every texel takes the biome colour; grass_side marks
// its own tinted texels with alpha, and holes in leaves read as shadow.
void putLayer(const pack::Image& img, int layer, uint8_t* dst) {
    const int side = std::min(img.w, img.h);
    for (int y = 0; y < kSize; ++y) {
        for (int x = 0; x < kSize; ++x) {
            const uint8_t* p = img.rgba.data() + (static_cast<size_t>(y * side / kSize) * img.w + x * side / kSize) * 4;
            uint8_t* o = dst + (y * kSize + x) * 4;
            o[0] = p[0], o[1] = p[1], o[2] = p[2];
            o[3] = 0;
            if (layer == GrassTop) o[3] = 255;
            if (layer == GrassSide) o[3] = p[3] >= 128 ? 255 : 0;
            if (greyLeaves(layer)) o[3] = 255;
            if (isLeaves(layer) && p[3] < 128) {
                // Holes read as shadow.
                if (greyLeaves(layer)) o[0] = o[1] = o[2] = 80;
                else o[0] = 70, o[1] = 60, o[2] = 50;
                if (layer == LeavesCherry) o[0] = 160, o[1] = 100, o[2] = 130;
                if (layer == LeavesPaleOak) o[0] = o[1] = o[2] = 74;
            }
        }
    }
}

struct TableTexture {
    const char* file;
    uint8_t r, g, b, cutout;
};
struct TableBlock {
    const char* name;
    uint16_t top, side;
};
#include "block_table.inc"
constexpr int kTableTextureCount = static_cast<int>(sizeof(kTableTextures) / sizeof(kTableTextures[0]));
constexpr int kTableBlockCount = static_cast<int>(sizeof(kTableBlocks) / sizeof(kTableBlocks[0]));

const TableBlock* findBlock(std::string_view name) noexcept {
    if (name.rfind("minecraft:", 0) == 0) name.remove_prefix(10);
    const auto* end = kTableBlocks + kTableBlockCount;
    const auto* it = std::lower_bound(kTableBlocks, end, name,
                                      [](const TableBlock& b, std::string_view n) { return std::string_view(b.name) < n; });
    return it != end && name == it->name ? it : nullptr;
}

// Shapes that are neither a cube nor a plant: too thin or small to show in the distance.
bool thinShape(std::string_view name) noexcept {
    const auto has = [&](std::string_view part) { return name.find(part) != std::string_view::npos; };
    const auto ends = [&](std::string_view part) {
        return name.size() >= part.size() && name.substr(name.size() - part.size()) == part;
    };
    return has("button") || has("pressure_plate") || has("torch") || has("_sign") || has("lever") ||
           has("banner") || has("_head") || has("skull") || has("candle") || has("rail") || has("wire") ||
           has("carpet") || has("pot") || has("fence") || ends("_wall") || has("pane") || has("door") ||
           has("chain") || has("_bars") || has("ladder") || ends("bed") || has("cake") || has("frame") ||
           has("portal") || has("fire") || has("coral_fan") || name == "lantern" || name == "soul_lantern" ||
           name == "air" || name == "barrier" || name == "structure_void" || name == "string";
}

// Grey plant textures the game colours per biome.
bool greyPlant(std::string_view file) noexcept {
    const auto has = [&](std::string_view part) { return file.find(part) != std::string_view::npos; };
    return has("tallgrass") || has("short_grass") || has("fern") || has("vine") || has("waterlily") ||
           has("double_plant_grass");
}

void putTableLayer(const pack::Image& img, const TableTexture& tex, uint8_t* dst) {
    const int side = std::min(img.w, img.h);
    const bool grey = greyPlant(tex.file);
    // Leaf litter ships grey; the game colours it a dry brown.
    const bool litter = std::string_view(tex.file) == "leaf_litter";
    for (int y = 0; y < kSize; ++y) {
        for (int x = 0; x < kSize; ++x) {
            const uint8_t* p = img.rgba.data() + (static_cast<size_t>(y * side / kSize) * img.w + x * side / kSize) * 4;
            uint8_t* o = dst + (y * kSize + x) * 4;
            const bool hole = p[3] < 128;
            o[0] = hole ? tex.r : p[0], o[1] = hole ? tex.g : p[1], o[2] = hole ? tex.b : p[2];
            if (litter && !hole) {
                o[0] = static_cast<uint8_t>(std::min(p[0] * 150 / 170, 255));
                o[1] = static_cast<uint8_t>(std::min(p[1] * 105 / 170, 255));
                o[2] = static_cast<uint8_t>(std::min(p[2] * 62 / 170, 255));
            }
            // Alpha: 0 hole (plants), 64 plain, 255 takes the biome colour.
            o[3] = grey ? (hole ? 0 : 255) : (hole && tex.cutout ? 0 : 64);
        }
    }
}

struct Source {
    const char* file;
    uint8_t r, g, b;  // stand-in colour when no image can be found
};
constexpr Source kSources[] = {
    {"", 255, 255, 255}, {"grass_top", 147, 147, 147}, {"grass_side", 134, 96, 67}, {"dirt", 134, 96, 67},
    {"stone", 125, 125, 125}, {"sand", 219, 207, 163}, {"snow", 240, 246, 250},
    {"grass_side_snowed", 170, 151, 133}, {"leaves_oak", 132, 132, 132},
    {"coarse_dirt", 119, 85, 59}, {"mud", 60, 57, 61}, {"moss_block", 89, 109, 45}, {"gravel", 131, 127, 126},
    {"clay", 160, 166, 179}, {"red_sand", 190, 102, 33},
    {"dirt_podzol_top", 91, 63, 24}, {"dirt_podzol_side", 122, 87, 57}, {"mycelium_top", 111, 98, 101},
    {"mycelium_side", 113, 87, 71},
    {"sandstone_top", 224, 214, 170}, {"sandstone_normal", 216, 203, 156}, {"red_sandstone_top", 181, 98, 31},
    {"red_sandstone_normal", 186, 99, 29},
    {"cobblestone", 127, 127, 127}, {"cobblestone_mossy", 110, 118, 95}, {"stone_andesite", 136, 136, 137},
    {"stone_diorite", 189, 188, 189}, {"stone_granite", 149, 103, 86}, {"deepslate", 80, 80, 83},
    {"tuff", 108, 109, 103}, {"calcite", 223, 224, 220}, {"dripstone_block", 134, 108, 93},
    {"basalt_side", 73, 73, 77},
    {"hardened_clay", 152, 94, 68}, {"hardened_clay_stained_white", 210, 178, 161},
    {"hardened_clay_stained_orange", 162, 84, 38}, {"hardened_clay_stained_yellow", 186, 133, 35},
    {"hardened_clay_stained_brown", 77, 51, 36}, {"hardened_clay_stained_red", 143, 61, 47},
    {"hardened_clay_stained_silver", 135, 107, 98},
    {"ice", 145, 184, 253}, {"ice_packed", 142, 180, 250}, {"blue_ice", 116, 168, 253},
    {"leaves_spruce", 126, 126, 126}, {"leaves_birch", 132, 132, 132}, {"leaves_jungle", 150, 150, 150},
    {"leaves_acacia", 140, 140, 140}, {"leaves_big_oak", 140, 140, 140}, {"mangrove_leaves", 130, 130, 130},
    {"cherry_leaves", 229, 172, 194}, {"azalea_leaves", 90, 115, 44}, {"pale_oak_leaves", 116, 122, 112},
    {"log_oak", 109, 85, 50}, {"log_spruce", 58, 37, 16}, {"log_birch", 216, 215, 210},
    {"log_jungle", 85, 68, 25}, {"log_acacia", 103, 96, 86}, {"log_big_oak", 60, 46, 26},
    {"mangrove_log_side", 83, 66, 41}, {"cherry_log_side", 54, 33, 44}, {"pale_oak_log_side", 87, 77, 71},
    {"planks_oak", 162, 130, 78}, {"planks_spruce", 114, 84, 48}, {"planks_birch", 192, 175, 121},
    {"planks_jungle", 160, 115, 80}, {"planks_acacia", 168, 90, 50}, {"planks_big_oak", 66, 43, 20},
    {"mangrove_planks", 117, 54, 48}, {"cherry_planks", 226, 178, 172}, {"pale_oak_planks", 227, 217, 216}};
static_assert(sizeof(kSources) / sizeof(kSources[0]) == kLayers, "one source per layer");

// Flat stand-in in the block's usual colour.
void noiseLayer(int layer, uint8_t* dst) {
    const Source& source = kSources[layer];
    const uint8_t base[3] = {source.r, source.g, source.b};
    const bool tinted = layer == Flat || layer == GrassTop || greyLeaves(layer);
    for (int y = 0; y < kSize; ++y) {
        for (int x = 0; x < kSize; ++x) {
            uint32_t h = static_cast<uint32_t>((x / 2) * 374761393 + (y / 2) * 668265263 + layer * 2246822519u);
            h = (h ^ (h >> 13)) * 1274126177u;
            const int grain = layer == Flat ? 0 : static_cast<int>((h >> 16) % 29u) - 14;
            uint8_t* o = dst + (y * kSize + x) * 4;
            for (int c = 0; c < 3; ++c) o[c] = static_cast<uint8_t>(std::clamp(base[c] + grain, 0, 255));
            o[3] = tinted ? 255 : 0;
        }
    }
}

} // namespace

namespace {
uint16_t naturalTexture(std::string_view name) noexcept {
    if (name.rfind("minecraft:", 0) == 0) name.remove_prefix(10);
    const auto has = [&](std::string_view part) { return name.find(part) != std::string_view::npos; };
    // oak spruce birch jungle acacia dark_oak mangrove cherry pale_oak
    const int species = has("pale_oak") ? 8 : has("dark_oak") ? 5 : has("spruce") ? 1 : has("birch") ? 2
                        : has("jungle") ? 3 : has("acacia") ? 4 : has("mangrove") ? 6 : has("cherry") ? 7 : 0;
    if (has("leaves")) {
        static constexpr Layer kLeaf[] = {Leaves, LeavesSpruce, LeavesBirch, LeavesJungle, LeavesAcacia,
                                          LeavesDarkOak, LeavesMangrove, LeavesCherry, LeavesPaleOak};
        return has("azalea") ? LeavesAzalea : kLeaf[species];
    }
    const bool netherWood = has("crimson") || has("warped");
    const bool bark = has("_log") || has("_wood") || name == "log" || name == "log2" || name == "wood";
    if (!netherWood && (has("planks") || (bark && has("stripped")))) return static_cast<uint8_t>(PlanksOak + species);
    if (!netherWood && bark) return static_cast<uint8_t>(LogOak + species);

    if (name == "coarse_dirt") return CoarseDirt;
    if (name == "podzol") return PodzolTop;
    if (name == "mycelium") return MyceliumTop;
    if (name == "mud") return Mud;
    if (name == "moss_block") return Moss;
    if (name == "gravel") return Gravel;
    if (name == "clay") return Clay;
    if (name == "red_sand") return RedSand;
    if (has("red_sandstone")) return RedSandstoneTop;
    if (has("sandstone")) return SandstoneTop;
    if (has("glazed")) return 0;
    if (has("terracotta") || has("hardened_clay")) {
        if (has("white")) return WhiteTerracotta;
        if (has("orange")) return OrangeTerracotta;
        if (has("yellow")) return YellowTerracotta;
        if (has("brown")) return BrownTerracotta;
        if (has("red_")) return RedTerracotta;
        if (has("light_gray") || has("silver")) return LightGrayTerracotta;
        return Terracotta;
    }
    if (has("mossy_cobblestone")) return MossyCobble;
    if (has("deepslate")) return Deepslate;
    if (has("cobblestone")) return Cobble;
    if (has("andesite")) return Andesite;
    if (has("diorite")) return Diorite;
    if (has("granite")) return Granite;
    if (has("tuff")) return Tuff;
    if (name == "calcite") return Calcite;
    if (name == "dripstone_block") return Dripstone;
    if (has("basalt")) return Basalt;
    if (name == "blue_ice") return BlueIce;
    if (name == "packed_ice") return PackedIce;
    if (name == "ice" || name == "frosted_ice") return Ice;
    return 0;
}
} // namespace

uint16_t blockTexture(std::string_view name) noexcept {
    if (name.rfind("minecraft:", 0) == 0) name.remove_prefix(10);
    const auto has = [&](std::string_view part) { return name.find(part) != std::string_view::npos; };
    // Slabs and stairs share the texture of their full block, which the table knows.
    const bool shaped = has("_slab") || has("_stairs");
    if (!shaped) {
        if (const uint16_t natural = naturalTexture(name)) return natural;
    }
    // The colour-based look already draws these, with biome tint.
    if (name == "grass_block" || name == "grass" || name == "sand" || name == "snow" || name == "snow_layer" ||
        name == "stone" || name == "dirt" || name == "water" || name == "flowing_water") return 0;
    const TableBlock* block = findBlock(name);
    if (!block || thinShape(name) || kTableTextures[block->top].cutout) return shaped ? naturalTexture(name) : 0;
    return static_cast<uint16_t>(kLayers + (block - kTableBlocks));
}

uint16_t decorTexture(std::string_view name) noexcept {
    if (name.rfind("minecraft:", 0) == 0) name.remove_prefix(10);
    const TableBlock* block = findBlock(name);
    if (!block || thinShape(name) || !kTableTextures[block->top].cutout) return 0;
    if (name.find("leaves") != std::string_view::npos || name.find("glass") != std::string_view::npos) return 0;
    return static_cast<uint16_t>(kLayers + (block - kTableBlocks));
}

bool tableColour(std::string_view name, uint8_t& r, uint8_t& g, uint8_t& b) noexcept {
    const TableBlock* block = findBlock(name);
    if (!block || thinShape(block->name) || kTableTextures[block->top].cutout) return false;
    const TableTexture& t = kTableTextures[block->top];
    r = t.r, g = t.g, b = t.b;
    return true;
}

TableLayers tableLayers(uint16_t id) noexcept {
    const int i = static_cast<int>(id) - kLayers;
    if (i < 0 || i >= kTableBlockCount) return {};
    return {static_cast<uint16_t>(kLayers + kTableBlocks[i].top), static_cast<uint16_t>(kLayers + kTableBlocks[i].side)};
}

bool flatDecor(uint16_t id) noexcept {
    const int i = static_cast<int>(id) - kLayers;
    if (i < 0 || i >= kTableBlockCount) return false;
    const std::string_view name = kTableBlocks[i].name;
    return name == "pink_petals" || name == "leaf_litter" || name == "wildflowers" || name == "waterlily" ||
           name == "lily_pad";
}

int layerCount() noexcept { return kLayers + kTableTextureCount; }


float tintedAverage(const std::vector<uint8_t>& layers, int layer) noexcept {
    const size_t bytes = static_cast<size_t>(kSize) * kSize * 4;
    double sum = 0, n = 0;
    for (size_t i = bytes * static_cast<size_t>(layer); i < bytes * static_cast<size_t>(layer + 1); i += 4) {
        if (layers[i + 3] < 128) continue;
        sum += 0.299 * layers[i] + 0.587 * layers[i + 1] + 0.114 * layers[i + 2];
        n += 1;
    }
    return n > 0 ? static_cast<float>(std::max(sum / n, 1.0) / 255.0) : 0.576f;
}

std::vector<uint8_t> buildLayers(const std::string& worldDir, const std::string& textureDir,
                                 std::string& report) {
    constexpr size_t kBytes = static_cast<size_t>(kSize) * kSize * 4;
    std::vector<uint8_t> out(kBytes * static_cast<size_t>(layerCount()), 255);
    noiseLayer(Flat, out.data());

    const Index custom = indexBelow(fs::path(textureDir) / "custom");
    const Index shipped = indexBelow(textureDir);
    std::vector<Index> packs;
    if (!worldDir.empty()) {
        for (const auto& dir : pack::activePackDirs(worldDir)) {
            packs.push_back(indexBelow(fs::path(dir) / "textures" / "blocks"));
        }
    }
    int fromCustom = 0, fromPack = 0, fromMod = 0, made = 0;
    for (int layer = 1; layer < kLayers; ++layer) {
        uint8_t* target = out.data() + kBytes * static_cast<size_t>(layer);
        const char* name = kSources[layer].file;
        pack::Image img;
        // Your own files first, then the active resource packs, then the ones shipped with the mod.
        if (load(custom, name, img)) {
            ++fromCustom;
        } else {
            bool found = false;
            for (const auto& index : packs) {
                if ((found = load(index, name, img))) break;
            }
            if (found) {
                ++fromPack;
            } else if (load(shipped, name, img)) {
                ++fromMod;
            } else {
                noiseLayer(layer, target);
                ++made;
                continue;
            }
        }
        putLayer(img, layer, target);
    }
    for (int i = 0; i < kTableTextureCount; ++i) {
        const TableTexture& t = kTableTextures[i];
        uint8_t* target = out.data() + kBytes * static_cast<size_t>(kLayers + i);
        pack::Image img;
        bool found = load(custom, t.file, img);
        if (found) ++fromCustom;
        for (size_t p = 0; !found && p < packs.size(); ++p) {
            if ((found = load(packs[p], t.file, img))) ++fromPack;
        }
        if (!found && (found = load(shipped, t.file, img))) ++fromMod;
        if (found) {
            putTableLayer(img, t, target);
        } else {
            for (size_t p = 0; p < kBytes; p += 4) {
                target[p] = t.r, target[p + 1] = t.g, target[p + 2] = t.b, target[p + 3] = 64;
            }
            ++made;
        }
    }
    report = "textures: " + std::to_string(fromCustom) + " custom, " + std::to_string(fromPack) + " from packs, " +
             std::to_string(fromMod) + " from the mod, " + std::to_string(made) + " plain noise (folder " +
             textureDir + ")";
    return out;
}

} // namespace bedrock_lod::tex
