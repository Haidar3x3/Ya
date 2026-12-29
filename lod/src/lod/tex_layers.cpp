#include "bedrock_lod/tex_layers.hpp"
#include "bedrock_lod/pack_colors.hpp"

#include <zlib.h>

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

struct GameFiles {
    std::vector<std::string> apks;
    std::vector<std::string> folders;  // unpacked .../resource_packs/vanilla/textures/blocks
};

GameFiles findGameFiles(const std::string& worldDir, const std::string& launcherFiles) {
    std::set<std::string> apks, folders;
    std::vector<std::string> first;  // the game's own APKs, tried before everything else
    // LeviLauncher keeps the game as <version>/base.apk.levi, with the world under <version>/external or internal.
    for (const char* mark : {"/external/games/", "/internal/games/", "/games/com.mojang/"}) {
        const size_t at = worldDir.find(mark);
        if (at == std::string::npos) continue;
        const fs::path version = worldDir.substr(0, at);
        std::error_code ec;
        if (fs::exists(version / "base.apk.levi", ec)) first.push_back((version / "base.apk.levi").string());
        for (fs::directory_iterator it(version / "splits", ec), end; !ec && it != end; it.increment(ec)) {
            first.push_back(it->path().string());
        }
        break;
    }
    // Whatever APK the game has open right now.
    std::error_code fdEc;
    for (fs::directory_iterator it("/proc/self/fd", fdEc), end; !fdEc && it != end; it.increment(fdEc)) {
        std::error_code linkEc;
        const std::string target = fs::read_symlink(it->path(), linkEc).string();
        if (!linkEc && target.find(".apk") != std::string::npos && target.rfind("/system", 0) != 0) {
            apks.insert(target);
        }
    }
    std::ifstream maps("/proc/self/maps");
    for (std::string line; std::getline(maps, line);) {
        const size_t at = line.find('/');
        if (at != std::string::npos && line.find(".apk", at) != std::string::npos) {
            std::string path = line.substr(at);
            const size_t bang = path.find('!');
            if (bang != std::string::npos) path.resize(bang);
            if (path.rfind("/system", 0) != 0 && path.rfind("/apex", 0) != 0) apks.insert(path);
        }
    }
    const std::string roots[] = {launcherFiles,
                                 "/data/data/org.levimc.launcher",
                                 "/storage/emulated/0/Android/media/org.levimc.launcher",
                                 "/storage/emulated/0/Android/data/org.levimc.launcher"};
    int budget = 150000;  // entries looked at, so a huge folder cannot stall the search
    for (const auto& root : roots) {
        if (root.empty()) continue;
        std::error_code ec;
        for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
             !ec && it != end && budget > 0; it.increment(ec), --budget) {
            const std::string name = it->path().filename().string();
            std::error_code typeEc;
            if (it->is_directory(typeEc)) {
                if (name == "minecraftWorlds" || it.depth() >= 9) it.disable_recursion_pending();
                const std::string path = it->path().string();
                const std::string tail = "resource_packs/vanilla/textures/blocks";
                if (path.size() >= tail.size() && path.compare(path.size() - tail.size(), tail.size(), tail) == 0) {
                    folders.insert(path);
                }
            } else if (name.find(".apk") != std::string::npos) {
                apks.insert(it->path().string());
            }
        }
    }
    std::vector<std::string> ordered = first;
    for (const bool wanted : {true, false}) {
        for (const auto& apk : apks) {
            const bool likely = apk.find("mojang") != std::string::npos || apk.find("minecraft") != std::string::npos;
            const bool other = apk.find("com.google.") != std::string::npos || apk.find("resource-cache") != std::string::npos;
            if (!other && likely == wanted && std::find(first.begin(), first.end(), apk) == first.end()) {
                ordered.push_back(apk);
            }
        }
    }
    return {ordered, {folders.begin(), folders.end()}};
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

namespace {

uint64_t le64(const uint8_t* p) { return le32(p) | (static_cast<uint64_t>(le32(p + 4)) << 32); }

// Finds the central directory, including the ZIP64 form big APKs can use. Empty string = found.
std::string findDirectory(std::ifstream& in, uint64_t& dirAt, uint64_t& dirSize) {
    if (!in) return "cannot open";
    const int64_t total = in.tellg();
    const int64_t tail = std::min<int64_t>(total, 65557);
    if (tail < 22) return "too small";
    std::vector<uint8_t> end(static_cast<size_t>(tail));
    in.seekg(total - tail);
    in.read(reinterpret_cast<char*>(end.data()), tail);
    int64_t at = tail - 22;
    while (at >= 0 && le32(end.data() + at) != 0x06054b50u) --at;
    if (at < 0) return "no zip directory";
    dirSize = le32(end.data() + at + 12);
    dirAt = le32(end.data() + at + 16);
    if ((dirSize == 0xFFFFFFFFu || dirAt == 0xFFFFFFFFu) && at >= 20 && le32(end.data() + at - 20) == 0x07064b50u) {
        uint8_t record[56];
        in.seekg(static_cast<int64_t>(le64(end.data() + at - 12)));
        in.read(reinterpret_cast<char*>(record), sizeof record);
        if (!in || le32(record) != 0x06064b50u) return "bad zip64 directory";
        dirSize = le64(record + 40);
        dirAt = le64(record + 48);
    }
    if (dirSize > (256ull << 20) || dirAt + dirSize > static_cast<uint64_t>(total)) return "directory out of range";
    return {};
}

} // namespace

std::string describeZip(const std::string& zip) {
    std::ifstream in(zip, std::ios::binary | std::ios::ate);
    uint64_t dirAt = 0, dirSize = 0;
    if (const std::string error = findDirectory(in, dirAt, dirSize); !error.empty()) return error;
    std::vector<uint8_t> dir(static_cast<size_t>(dirSize));
    in.seekg(static_cast<int64_t>(dirAt));
    in.read(reinterpret_cast<char*>(dir.data()), static_cast<std::streamsize>(dirSize));
    size_t entries = 0, blockFiles = 0;
    std::string samples;
    int shown = 0;
    for (size_t p = 0; p + 46 <= dir.size() && le32(&dir[p]) == 0x02014b50u;) {
        const uint32_t nameLen = le16(&dir[p + 28]), extra = le16(&dir[p + 30]), comment = le16(&dir[p + 32]);
        if (p + 46 + nameLen > dir.size()) break;
        const std::string name(reinterpret_cast<const char*>(&dir[p + 46]), nameLen);
        ++entries;
        if (name.find("textures/blocks") != std::string::npos) ++blockFiles;
        if (shown < 6 && (name.find("grass_top") != std::string::npos || name.find("textures/blocks.") != std::string::npos ||
                          name.find("textures/blocks/dirt") != std::string::npos)) {
            samples += "\n[tex]   " + name;
            ++shown;
        }
        p += 46 + nameLen + extra + comment;
    }
    return std::to_string(entries) + " files, " + std::to_string(blockFiles) + " under textures/blocks" + samples;
}

bool readZipEntry(const std::string& zip, const std::string& name, std::vector<uint8_t>& out,
                  const std::string& mustContain) {
    std::ifstream in(zip, std::ios::binary | std::ios::ate);
    uint64_t dirAt = 0, dirSize = 0;
    if (!findDirectory(in, dirAt, dirSize).empty()) return false;
    // The directory of the last APK is kept, since several names are looked up in a row.
    static std::string cachedZip;
    static std::vector<uint8_t> dir;
    if (cachedZip != zip) {
        dir.assign(static_cast<size_t>(dirSize), 0);
        in.seekg(static_cast<int64_t>(dirAt));
        in.read(reinterpret_cast<char*>(dir.data()), static_cast<std::streamsize>(dirSize));
        cachedZip = zip;
    }
    for (size_t p = 0; p + 46 <= dir.size() && le32(&dir[p]) == 0x02014b50u;) {
        const uint32_t method = le16(&dir[p + 10]), packed = le32(&dir[p + 20]), size = le32(&dir[p + 24]);
        const uint32_t nameLen = le16(&dir[p + 28]), extra = le16(&dir[p + 30]), comment = le16(&dir[p + 32]);
        const uint32_t local = le32(&dir[p + 42]);
        if (p + 46 + nameLen > dir.size()) return false;
        if (nameLen >= name.size() &&
            std::memcmp(&dir[p + 46 + nameLen - name.size()], name.data(), name.size()) == 0 &&
            (nameLen == name.size() || dir[p + 46 + nameLen - name.size() - 1] == '/') &&
            std::string(reinterpret_cast<const char*>(&dir[p + 46]), nameLen).find(mustContain) != std::string::npos) {
            if (size > (16u << 20) || packed > (16u << 20)) return false;
            uint8_t head[30];
            in.seekg(local);
            in.read(reinterpret_cast<char*>(head), 30);
            if (!in || le32(head) != 0x04034b50u) return false;
            in.seekg(local + 30 + le16(head + 26) + le16(head + 28));
            std::vector<uint8_t> raw(packed);
            in.read(reinterpret_cast<char*>(raw.data()), packed);
            if (!in) return false;
            if (method == 0) {
                out = std::move(raw);
                return true;
            }
            if (method != 8) return false;
            out.assign(size, 0);
            z_stream z{};
            if (inflateInit2(&z, -MAX_WBITS) != Z_OK) return false;
            z.next_in = raw.data();
            z.avail_in = packed;
            z.next_out = out.data();
            z.avail_out = size;
            const int rc = inflate(&z, Z_FINISH);
            inflateEnd(&z);
            return rc == Z_STREAM_END;
        }
        p += 46 + nameLen + extra + comment;
    }
    return false;
}

std::vector<uint8_t> buildLayers(const std::string& worldDir, const std::string& launcherFiles,
                                 std::string& report) {
    constexpr size_t kBytes = static_cast<size_t>(kSize) * kSize * 4;
    std::vector<uint8_t> out(kBytes * kLayers, 128);
    for (size_t i = 0; i < kBytes; i += 4) out[i + 3] = 255;

    static const char* const kNames[kLayers] = {"", "grass_top", "dirt", "stone", "sand", "snow", "leaves_oak", "log_oak"};
    const auto packs = pack::activePackDirs(worldDir);
    const GameFiles game = findGameFiles(worldDir, launcherFiles);
    int fromPack = 0, fromGame = 0, made = 0;
    bool done[kLayers]{};
    auto finish = [&](int layer, const pack::Image& img, int& counter) {
        putLayer(img, out.data() + kBytes * static_cast<size_t>(layer));
        done[layer] = true;
        ++counter;
    };
    for (int layer = 1; layer < kLayers; ++layer) {
        pack::Image img;
        for (const auto& dir : packs) {
            if (findBelow(fs::path(dir) / "textures" / "blocks", kNames[layer], img)) {
                finish(layer, img, fromPack);
                break;
            }
        }
        for (const auto& folder : game.folders) {
            if (done[layer]) break;
            if (findBelow(folder, kNames[layer], img)) finish(layer, img, fromGame);
        }
    }
    // One APK at a time, so each file list is read only once.
    for (const auto& apk : game.apks) {
        for (int layer = 1; layer < kLayers; ++layer) {
            if (done[layer]) continue;
            for (const char* ext : {".png", ".tga"}) {
                std::vector<uint8_t> bytes;
                pack::Image img;
                if ((readZipEntry(apk, std::string("resource_packs/vanilla/textures/blocks/") + kNames[layer] + ext, bytes) ||
                     readZipEntry(apk, std::string("textures/blocks/") + kNames[layer] + ext, bytes, "vanilla")) &&
                    pack::decodeImage(bytes.data(), bytes.size(), img)) {
                    finish(layer, img, fromGame);
                    break;
                }
            }
        }
    }
    for (int layer = 1; layer < kLayers; ++layer) {
        if (!done[layer]) {
            noiseLayer(layer, out.data() + kBytes * static_cast<size_t>(layer));
            ++made;
        }
    }
    report = "textures: " + std::to_string(fromPack) + " from packs, " + std::to_string(fromGame) +
             " from the game, " + std::to_string(made) + " plain noise (APKs: " + std::to_string(game.apks.size()) +
             ", unpacked folders: " + std::to_string(game.folders.size()) + ")";
    if (made > 0) {
        for (size_t i = 0; i < game.apks.size() && i < 3; ++i) {
            report += "\n[tex] apk " + game.apks[i] + ": " + describeZip(game.apks[i]);
        }
    }
    return out;
}

} // namespace bedrock_lod::tex
