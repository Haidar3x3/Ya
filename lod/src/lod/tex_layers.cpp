#include "bedrock_lod/tex_layers.hpp"
#include "bedrock_lod/pack_colors.hpp"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>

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

// First file called name.png / name.tga anywhere below dir.
bool findBelow(const fs::path& dir, const std::string& name, pack::Image& img) {
    std::error_code ec;
    for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const auto ext = it->path().extension();
        if ((ext == ".png" || ext == ".tga") && it->path().stem() == name && readImageFile(it->path(), img)) {
            return true;
        }
    }
    return false;
}

// Shrinks / grows the first frame to kSize and turns it into detail around 0.5.
void putLayer(const pack::Image& img, uint8_t* dst) {
    const int side = std::min(img.w, img.h);
    double sum = 0, n = 0;
    auto lum = [](const uint8_t* p) { return 0.299 * p[0] + 0.587 * p[1] + 0.114 * p[2]; };
    for (int y = 0; y < side; ++y) {
        for (int x = 0; x < side; ++x) {
            const uint8_t* p = img.rgba.data() + (static_cast<size_t>(y) * img.w + x) * 4;
            if (p[3] < 128) continue;
            sum += lum(p);
            n += 1;
        }
    }
    const double avg = n > 0 ? std::max(sum / n, 1.0) : 128.0;
    for (int y = 0; y < kSize; ++y) {
        for (int x = 0; x < kSize; ++x) {
            const uint8_t* p = img.rgba.data() +
                (static_cast<size_t>(y * side / kSize) * img.w + x * side / kSize) * 4;
            const double d = p[3] < 128 ? 0.6 : lum(p) / avg;  // holes in leaves read as shadow
            const uint8_t v = static_cast<uint8_t>(std::clamp(d * 127.5, 0.0, 255.0));
            uint8_t* o = dst + (y * kSize + x) * 4;
            o[0] = o[1] = o[2] = v;
            o[3] = 255;
        }
    }
}

void noiseLayer(int layer, uint8_t* dst) {
    for (int y = 0; y < kSize; ++y) {
        for (int x = 0; x < kSize; ++x) {
            uint32_t h = static_cast<uint32_t>((x / 2) * 374761393 + (y / 2) * 668265263 + layer * 2246822519u);
            h = (h ^ (h >> 13)) * 1274126177u;
            const int v = 128 - 14 + static_cast<int>((h >> 16) % 29u);
            uint8_t* o = dst + (y * kSize + x) * 4;
            o[0] = o[1] = o[2] = static_cast<uint8_t>(v);
            o[3] = 255;
        }
    }
}

} // namespace

Layer layerFor(int r, int g, int b, int face, bool water) noexcept {
    if (water) return Flat;
    if (g > r * 11 / 10 && g > b * 12 / 10) return face == 1 ? Grass : Leaves;
    if (r > 210 && g > 215 && b > 215) return Snow;
    if (r > 175 && g > 160 && b < r - 30) return Sand;
    const int spread = std::max({r, g, b}) - std::min({r, g, b});
    if (spread < 22) return Stone;
    if (r > g && g > b) return (face >= 2 && r < 95) ? Log : Dirt;
    if (r > g * 13 / 10) return Leaves;  // red and orange canopies
    return Stone;
}

std::vector<uint8_t> buildLayers(const std::string& worldDir, const std::string& textureDir,
                                 std::string& report) {
    constexpr size_t kBytes = static_cast<size_t>(kSize) * kSize * 4;
    std::vector<uint8_t> out(kBytes * kLayers, 128);
    for (size_t i = 0; i < kBytes; i += 4) out[i + 3] = 255;

    static const char* const kNames[kLayers] = {"", "grass_top", "dirt", "stone", "sand", "snow", "leaves_oak", "log_oak"};
    const auto packs = worldDir.empty() ? std::vector<std::string>{} : pack::activePackDirs(worldDir);
    int fromCustom = 0, fromPack = 0, fromMod = 0, made = 0;
    for (int layer = 1; layer < kLayers; ++layer) {
        uint8_t* target = out.data() + kBytes * static_cast<size_t>(layer);
        pack::Image img;
        // Your own files first, then the active resource packs, then the ones shipped with the mod.
        if (findBelow(fs::path(textureDir) / "custom", kNames[layer], img)) {
            ++fromCustom;
        } else {
            bool found = false;
            for (const auto& dir : packs) {
                if ((found = findBelow(fs::path(dir) / "textures" / "blocks", kNames[layer], img))) break;
            }
            if (found) {
                ++fromPack;
            } else if (findBelow(textureDir, kNames[layer], img)) {
                ++fromMod;
            } else {
                noiseLayer(layer, target);
                ++made;
                continue;
            }
        }
        putLayer(img, target);
    }
    report = "textures: " + std::to_string(fromCustom) + " custom, " + std::to_string(fromPack) + " from packs, " +
             std::to_string(fromMod) + " from the mod, " + std::to_string(made) + " plain noise (folder " +
             textureDir + ")";
    return out;
}

} // namespace bedrock_lod::tex
