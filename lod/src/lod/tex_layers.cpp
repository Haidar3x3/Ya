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
            if (layer == Leaves) {
                o[3] = 255;
                if (p[3] < 128) o[0] = o[1] = o[2] = 80;
            }
        }
    }
}

// Flat stand-in in the block's usual colour when no image can be found.
void noiseLayer(int layer, uint8_t* dst) {
    static const uint8_t kBase[kLayers][3] = {{255, 255, 255}, {147, 147, 147}, {134, 96, 67},  {134, 96, 67},
                                              {125, 125, 125}, {219, 207, 163}, {240, 246, 250}, {170, 151, 133},
                                              {132, 132, 132}};
    const bool tinted = layer == Flat || layer == GrassTop || layer == Leaves;
    for (int y = 0; y < kSize; ++y) {
        for (int x = 0; x < kSize; ++x) {
            uint32_t h = static_cast<uint32_t>((x / 2) * 374761393 + (y / 2) * 668265263 + layer * 2246822519u);
            h = (h ^ (h >> 13)) * 1274126177u;
            const int grain = layer == Flat ? 0 : static_cast<int>((h >> 16) % 29u) - 14;
            uint8_t* o = dst + (y * kSize + x) * 4;
            for (int c = 0; c < 3; ++c) o[c] = static_cast<uint8_t>(std::clamp(kBase[layer][c] + grain, 0, 255));
            o[3] = tinted ? 255 : 0;
        }
    }
}

} // namespace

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
    std::vector<uint8_t> out(kBytes * kLayers, 255);
    noiseLayer(Flat, out.data());

    static const char* const kNames[kLayers] = {"",     "grass_top",         "grass_side", "dirt",      "stone",
                                                "sand", "snow",              "grass_side_snowed", "leaves_oak"};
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
        putLayer(img, layer, target);
    }
    report = "textures: " + std::to_string(fromCustom) + " custom, " + std::to_string(fromPack) + " from packs, " +
             std::to_string(fromMod) + " from the mod, " + std::to_string(made) + " plain noise (folder " +
             textureDir + ")";
    return out;
}

} // namespace bedrock_lod::tex
