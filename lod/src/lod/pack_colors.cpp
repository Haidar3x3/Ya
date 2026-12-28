#include "bedrock_lod/pack_colors.hpp"

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_PNG
#define STBI_ONLY_TGA
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "stb/stb_image.h"
#pragma GCC diagnostic pop

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <unordered_map>
#include <vector>

namespace bedrock_lod::pack {
namespace {

namespace fs = std::filesystem;

struct Rgb { float r{0}, g{0}, b{0}; };
using Textures = std::unordered_map<std::string, Rgb>;

std::mutex gMutex;
std::shared_ptr<const Textures> gTextures;
std::atomic<bool> gActive{false};

std::shared_ptr<const Textures> current() noexcept {
    if (!gActive.load(std::memory_order_acquire)) return nullptr;
    std::lock_guard<std::mutex> lock(gMutex);
    return gTextures;
}

std::string readText(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// Finds every "key": "<36 character uuid>" without std::regex.
std::vector<std::string> matches(const std::string& text, const char* key) {
    const std::string quoted = std::string("\"") + key + "\"";
    std::vector<std::string> out;
    for (size_t at = text.find(quoted); at != std::string::npos; at = text.find(quoted, at + 1)) {
        size_t i = text.find_first_not_of(" \t\r\n", at + quoted.size());
        if (i == std::string::npos || text[i] != ':') continue;
        i = text.find_first_not_of(" \t\r\n", i + 1);
        if (i == std::string::npos || text[i] != '"' || i + 37 >= text.size() || text[i + 37] != '"') continue;
        std::string id = text.substr(i + 1, 36);
        std::transform(id.begin(), id.end(), id.begin(), [](unsigned char c) { return std::tolower(c); });
        out.push_back(std::move(id));
    }
    return out;
}

fs::path comMojang(const std::string& worldDir) {
    return fs::path(worldDir).parent_path().parent_path();
}

// Highest priority first: global packs sit on top of the world's own packs.
std::vector<std::string> activeIds(const std::string& worldDir) {
    std::vector<std::string> ids =
        matches(readText(comMojang(worldDir) / "minecraftpe" / "global_resource_packs.json"), "pack_id");
    for (auto& id : matches(readText(fs::path(worldDir) / "world_resource_packs.json"), "pack_id")) {
        ids.push_back(std::move(id));
    }
    return ids;
}

fs::path findPack(const std::string& worldDir, const std::string& id) {
    const fs::path roots[] = {
        fs::path(worldDir) / "resource_packs",
        comMojang(worldDir) / "resource_packs",
        comMojang(worldDir) / "development_resource_packs",
    };
    for (const auto& root : roots) {
        std::error_code ec;
        for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
            // Some imports nest the pack one folder down.
            std::vector<fs::path> dirs{it->path()};
            std::error_code subEc;
            for (fs::directory_iterator sub(it->path(), subEc), se; !subEc && sub != se; sub.increment(subEc)) {
                if (sub->is_directory(subEc)) dirs.push_back(sub->path());
            }
            for (const auto& dir : dirs) {
                const auto uuids = matches(readText(dir / "manifest.json"), "uuid");
                if (std::find(uuids.begin(), uuids.end(), id) != uuids.end()) return dir;
            }
        }
    }
    return {};
}

bool averageImage(const fs::path& file, Rgb& out) {
    int w = 0, h = 0, n = 0;
    const std::string path = file.string();
    if (!stbi_info(path.c_str(), &w, &h, &n) || w <= 0 || h <= 0 || w > 2048 || h > 16384) return false;
    unsigned char* px = stbi_load(path.c_str(), &w, &h, &n, 4);
    if (!px) return false;
    if (h > w) h = w; // animated textures: first frame only
    double r = 0, g = 0, b = 0, weight = 0;
    // TGA block textures (grass side etc.) use alpha as a tint mask, so count every pixel there.
    const bool useAlpha = file.extension() != ".tga";
    for (long i = 0; i < static_cast<long>(w) * h; ++i) {
        const double a = useAlpha ? px[i * 4 + 3] / 255.0 : 1.0;
        r += px[i * 4] * a;
        g += px[i * 4 + 1] * a;
        b += px[i * 4 + 2] * a;
        weight += a;
    }
    stbi_image_free(px);
    if (weight < 1.0) return false;
    out = {static_cast<float>(r / weight), static_cast<float>(g / weight), static_cast<float>(b / weight)};
    return true;
}

uint8_t toByte(float v) noexcept { return static_cast<uint8_t>(std::clamp(v, 0.0f, 255.0f)); }
float lum(const Rgb& c) noexcept { return 0.299f * c.r + 0.587f * c.g + 0.114f * c.b; }

const Rgb* find(const Textures& t, const std::string& key) noexcept {
    const auto it = t.find(key);
    return it == t.end() ? nullptr : &it->second;
}

bool endsWith(const std::string& s, std::string_view suffix) noexcept {
    return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string woodName(std::string w) {
    return w == "dark_oak" ? "big_oak" : w;
}

// Maps a block name to the texture that shows from above.
const Rgb* textureFor(const Textures& t, const std::string& n) {
    std::vector<std::string> keys;
    if (n == "grass_block" || n == "grass") keys = {"grass_top"};
    else if (endsWith(n, "_leaves")) keys = {"leaves_" + woodName(n.substr(0, n.size() - 7)), n};
    else if (endsWith(n, "_log")) keys = {"log_" + woodName(n.substr(0, n.size() - 4)) + "_top", n + "_top"};
    else if (endsWith(n, "_planks")) keys = {"planks_" + woodName(n.substr(0, n.size() - 7)), n};
    else if (endsWith(n, "_terracotta")) {
        std::string c = n.substr(0, n.size() - 11);
        if (c == "light_gray") c = "silver";
        keys = {"hardened_clay_stained_" + c};
    }
    else if (n == "terracotta" || n == "hardened_clay") keys = {"hardened_clay"};
    else if (n == "andesite" || n == "granite" || n == "diorite") keys = {"stone_" + n};
    else if (n == "snow_layer" || n == "snow_block") keys = {"snow"};
    else if (n == "podzol") keys = {"dirt_podzol_top"};
    else if (n == "packed_ice") keys = {"ice_packed"};
    else if (n == "lava" || n == "flowing_lava") keys = {"lava_still"};
    else if (n == "magma" || n == "magma_block") keys = {"magma"};
    else keys = {n + "_top", n};
    for (const auto& k : keys) {
        if (const Rgb* c = find(t, k)) return c;
    }
    return nullptr;
}

// Vanilla brightness of the greyscale textures that get biome tinted (approximate).
constexpr float kVanillaGrassLum = 147.0f;
constexpr float kVanillaLeafLum  = 132.0f;

float tintFactor(const Textures& t, bool foliage) noexcept {
    const Rgb* c = find(t, foliage ? "leaves_oak" : "grass_top");
    if (!c) return 1.0f;
    return std::clamp(lum(*c) / (foliage ? kVanillaLeafLum : kVanillaGrassLum), 0.55f, 1.6f);
}

} // namespace

std::string signature(const std::string& worldDir) try {
    if (worldDir.empty()) return {};
    std::string sig;
    for (const auto& id : activeIds(worldDir)) sig += id + ";";
    return sig;
}
catch (...) {
    return {};
}

int load(const std::string& worldDir) try {
    auto textures = std::make_shared<Textures>();
    if (!worldDir.empty()) {
        for (const auto& id : activeIds(worldDir)) {
            const fs::path pack = findPack(worldDir, id);
            if (pack.empty()) continue;
            std::error_code ec;
            for (fs::recursive_directory_iterator it(pack / "textures" / "blocks", ec), end;
                 !ec && it != end; it.increment(ec)) {
                const auto ext = it->path().extension();
                if (ext != ".png" && ext != ".tga") continue;
                const std::string key = it->path().stem().string();
                Rgb c{};
                // Packs are visited highest priority first, so the first texture wins.
                if (!textures->count(key) && averageImage(it->path(), c)) textures->emplace(key, c);
            }
        }
    }
    const int count = static_cast<int>(textures->size());
    {
        std::lock_guard<std::mutex> lock(gMutex);
        gTextures = std::move(textures);
    }
    gActive.store(count > 0, std::memory_order_release);
    return count;
}
catch (...) {
    return -1;
}

std::vector<std::string> activePackDirs(const std::string& worldDir) {
    std::vector<std::string> out;
    if (worldDir.empty()) return out;
    for (const auto& id : activeIds(worldDir)) {
        const fs::path p = findPack(worldDir, id);
        if (!p.empty()) out.push_back(p.string());
    }
    return out;
}

bool decodeImage(const uint8_t* data, size_t size, Image& out) {
    int w = 0, h = 0, n = 0;
    if (size > (16u << 20) || !stbi_info_from_memory(data, static_cast<int>(size), &w, &h, &n) ||
        w <= 0 || h <= 0 || w > 2048 || h > 16384) {
        return false;
    }
    unsigned char* px = stbi_load_from_memory(data, static_cast<int>(size), &w, &h, &n, 4);
    if (!px) return false;
    out.w = w;
    out.h = h;
    out.rgba.assign(px, px + static_cast<size_t>(w) * h * 4);
    stbi_image_free(px);
    return true;
}

void overrideBlock(std::string_view blockName, uint8_t& r, uint8_t& g, uint8_t& b,
                   BlockMaterialClass material, uint8_t flags) noexcept {
    const auto t = current();
    if (!t || material == BlockMaterialClass::Air || material == BlockMaterialClass::Water) return;
    // Biome-tinted blocks are handled by scaleTinted() after the tint is applied.
    if ((flags & kDataFlagNeedsBiomeTint) != 0) return;
    if (blockName.rfind("minecraft:", 0) == 0) blockName.remove_prefix(10);
    if (const Rgb* c = textureFor(*t, std::string(blockName))) {
        r = toByte(c->r);
        g = toByte(c->g);
        b = toByte(c->b);
    }
}

void scaleTinted(bool foliage, uint8_t& r, uint8_t& g, uint8_t& b) noexcept {
    const auto t = current();
    if (!t) return;
    const float f = tintFactor(*t, foliage);
    r = toByte(r * f);
    g = toByte(g * f);
    b = toByte(b * f);
}

void recolorGenerated(LodSectionData& section) noexcept {
    const auto t = current();
    if (!t) return;

    // Ratio of the pack's colour to the built-in colour for each terrain category.
    auto ratio = [&](const char* key, float r, float g, float b) {
        const Rgb* c = find(*t, key);
        if (!c) return Rgb{1.0f, 1.0f, 1.0f};
        return Rgb{std::clamp(c->r / r, 0.4f, 2.0f), std::clamp(c->g / g, 0.4f, 2.0f),
                   std::clamp(c->b / b, 0.4f, 2.0f)};
    };
    const Rgb stone = ratio("stone", 128, 129, 132);
    const Rgb dirt  = ratio("dirt", 126, 94, 66);
    const Rgb sand  = ratio("sand", 214, 200, 154);
    const Rgb snow  = ratio("snow", 238, 244, 250);
    const float grassF = tintFactor(*t, false);
    const float leafF  = tintFactor(*t, true);
    const Rgb grass{grassF, grassF, grassF};
    const Rgb leaf{leafF, leafF, leafF};

    for (auto& col : section.columns) {
        for (auto& sp : col.spans) {
            if (sp.isWater()) continue;
            const int r = sp.r(), g = sp.g(), b = sp.b();
            const int spread = std::max({r, g, b}) - std::min({r, g, b});
            const Rgb* m = nullptr;
            if ((sp.flags() & kDataFlagFoliage) != 0) m = &leaf;
            else if (g > r && g > b) m = &grass;
            else if (r > 210 && g > 215 && b > 220) m = &snow;
            else if ((sp.flags() & kDataFlagSandCliff) != 0 && r > 180 && g > 165) m = &sand;
            else if (spread < 18) m = &stone;
            else if (r > g && g > b && r < 160) m = &dirt;
            if (!m) continue;
            sp = FullDataPoint::make(toByte(r * m->r), toByte(g * m->g), toByte(b * m->b),
                                     sp.minY(), sp.height(), sp.material(),
                                     sp.blockLight(), sp.skyLight(), sp.flags());
        }
    }
}

} // namespace bedrock_lod::pack
