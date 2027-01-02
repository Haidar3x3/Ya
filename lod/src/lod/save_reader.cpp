#include "bedrock_lod/tex_layers.hpp"
#include "bedrock_lod/save_reader.hpp"

#include <zlib.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <stdexcept>
#include <tuple>
#include <vector>

#include "bedrock_lod/bedrock_hooks.hpp"

namespace bedrock_lod {
namespace {

// Bounds-checked little-endian reader. Any damaged input throws.
struct In {
    const uint8_t* p;
    const uint8_t* end;
    size_t left() const { return static_cast<size_t>(end - p); }
    const uint8_t* take(size_t n) {
        if (n > left()) throw std::runtime_error("truncated");
        const uint8_t* at = p;
        p += n;
        return at;
    }
    uint64_t le(int n) {
        const uint8_t* b = take(static_cast<size_t>(n));
        uint64_t v = 0;
        for (int i = 0; i < n; ++i) v |= static_cast<uint64_t>(b[i]) << (8 * i);
        return v;
    }
    uint64_t varint() {
        uint64_t v = 0;
        for (int shift = 0; shift < 64; shift += 7) {
            const uint8_t b = *take(1);
            v |= static_cast<uint64_t>(b & 127) << shift;
            if (b < 128) return v;
        }
        throw std::runtime_error("bad varint");
    }
};

using Bytes = std::vector<uint8_t>;
using Key = std::tuple<int, int, int>;  // chunk x, chunk z, sub-chunk y
struct Record { uint64_t seq{0}; Bytes data; };  // empty data = deleted

struct Scan {
    int cx, cz, radius;
    std::map<Key, Record> found;

    void add(const uint8_t* k, size_t n, uint64_t seq, bool deleted, const uint8_t* v, size_t vn) {
        if (n != 10 || k[8] != 47) return;  // Overworld sub-chunk keys only
        int32_t x, z;
        std::memcpy(&x, k, 4);
        std::memcpy(&z, k + 4, 4);
        if (std::abs(static_cast<int64_t>(x) - cx) > radius || std::abs(static_cast<int64_t>(z) - cz) > radius) return;
        Record& r = found[{x, z, static_cast<int8_t>(k[9])}];
        if (seq < r.seq) return;
        r.seq = seq;
        if (deleted) r.data.clear();
        else r.data.assign(v, v + vn);
    }
};

Bytes readFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    const auto size = in ? static_cast<long long>(in.tellg()) : -1;
    if (size <= 0 || size > 64LL * 1024 * 1024) return {};
    Bytes data(static_cast<size_t>(size));
    in.seekg(0);
    if (!in.read(reinterpret_cast<char*>(data.data()), size)) return {};
    return data;
}

Bytes inflateBytes(const uint8_t* data, size_t size, bool raw) {
    z_stream s{};
    if (inflateInit2(&s, raw ? -MAX_WBITS : MAX_WBITS) != Z_OK) throw std::runtime_error("zlib");
    s.next_in = const_cast<Bytef*>(data);
    s.avail_in = static_cast<uInt>(size);
    Bytes out;
    std::array<uint8_t, 16384> buf{};
    int rc = Z_OK;
    while (rc == Z_OK && out.size() < 32u * 1024 * 1024) {
        s.next_out = buf.data();
        s.avail_out = static_cast<uInt>(buf.size());
        rc = inflate(&s, Z_NO_FLUSH);
        out.insert(out.end(), buf.data(), buf.data() + (buf.size() - s.avail_out));
    }
    inflateEnd(&s);
    if (rc != Z_STREAM_END) throw std::runtime_error("bad zlib block");
    return out;
}

Bytes readBlock(const Bytes& file, uint64_t offset, uint64_t size) {
    if (offset > file.size() || size + 5 > file.size() - offset) throw std::runtime_error("bad block");
    const uint8_t* at = file.data() + offset;
    const uint8_t type = at[size];
    if (type == 0) return Bytes(at, at + size);
    if (type == 2 || type == 4) return inflateBytes(at, size, type == 4);
    throw std::runtime_error("unsupported compression");
}

template <class F>
void forEachEntry(const Bytes& block, F&& visit) {
    if (block.size() < 4) throw std::runtime_error("short block");
    In tail{block.data() + block.size() - 4, block.data() + block.size()};
    const uint64_t restarts = tail.le(4);
    if (restarts > (block.size() - 4) / 4) throw std::runtime_error("bad restarts");
    In in{block.data(), block.data() + block.size() - 4 - restarts * 4};
    Bytes key;
    while (in.left()) {
        const uint64_t shared = in.varint(), suffix = in.varint(), valueLen = in.varint();
        if (shared > key.size()) throw std::runtime_error("bad key");
        const uint8_t* s = in.take(suffix);
        key.resize(shared);
        key.insert(key.end(), s, s + suffix);
        const uint8_t* v = in.take(valueLen);
        visit(key, v, static_cast<size_t>(valueLen));
    }
}

void scanTable(const Bytes& file, Scan& scan) {
    if (file.size() < 48) return;
    In footer{file.data() + file.size() - 48, file.data() + file.size()};
    footer.varint();
    footer.varint();  // metaindex handle
    const uint64_t indexOff = footer.varint(), indexSize = footer.varint();
    forEachEntry(readBlock(file, indexOff, indexSize), [&](const Bytes&, const uint8_t* v, size_t n) {
        In handle{v, v + n};
        const uint64_t off = handle.varint(), size = handle.varint();
        forEachEntry(readBlock(file, off, size), [&](const Bytes& key, const uint8_t* value, size_t len) {
            if (key.size() < 8) return;
            In t{key.data() + key.size() - 8, key.data() + key.size()};
            const uint64_t tag = t.le(8);
            scan.add(key.data(), key.size() - 8, tag >> 8, (tag & 0xFF) == 0, value, len);
        });
    });
}

void applyBatch(const Bytes& batch, Scan& scan) {
    In in{batch.data(), batch.data() + batch.size()};
    uint64_t seq = in.le(8);
    const uint64_t count = in.le(4);
    for (uint64_t i = 0; i < count; ++i, ++seq) {
        const uint8_t type = static_cast<uint8_t>(in.le(1));
        const uint64_t keyLen = in.varint();
        const uint8_t* key = in.take(keyLen);
        uint64_t len = 0;
        const uint8_t* value = nullptr;
        if (type == 1) {
            len = in.varint();
            value = in.take(len);
        }
        scan.add(key, keyLen, seq, type != 1, value, len);
    }
}

void scanLog(const Bytes& file, Scan& scan) {
    constexpr size_t kBlock = 32768;
    Bytes joined;
    bool openRecord = false;
    for (size_t base = 0; base < file.size(); base += kBlock) {
        In in{file.data() + base, file.data() + std::min(file.size(), base + kBlock)};
        while (in.left() >= 7) {
            in.take(4);  // checksum
            const size_t len = in.le(2);
            const uint8_t type = static_cast<uint8_t>(in.le(1));
            if (type == 0 || len > in.left()) break;  // padding or unfinished tail
            const uint8_t* data = in.take(len);
            if (type == 1) {
                joined.assign(data, data + len);
                openRecord = false;
                try { applyBatch(joined, scan); } catch (const std::exception&) {}
            } else if (type == 2) {
                joined.assign(data, data + len);
                openRecord = true;
            } else if (type == 3) {
                if (openRecord) joined.insert(joined.end(), data, data + len);
            } else if (type == 4) {
                if (openRecord) {
                    joined.insert(joined.end(), data, data + len);
                    openRecord = false;
                    try { applyBatch(joined, scan); } catch (const std::exception&) {}
                }
            }
        }
    }
}

// Minimal little-endian NBT walk that returns a palette entry's "name".
void walkNbt(In& in, uint8_t type, int depth, std::string* name) {
    if (depth > 16) throw std::runtime_error("nbt too deep");
    switch (type) {
        case 1: in.take(1); break;
        case 2: in.take(2); break;
        case 3: case 5: in.take(4); break;
        case 4: case 6: in.take(8); break;
        case 7: in.take(in.le(4)); break;
        case 8: in.take(in.le(2)); break;
        case 9: {
            const auto child = static_cast<uint8_t>(in.le(1));
            const uint64_t n = in.le(4);
            if (n > in.left()) throw std::runtime_error("bad list");
            for (uint64_t i = 0; i < n; ++i) walkNbt(in, child, depth + 1, nullptr);
            break;
        }
        case 10:
            for (;;) {
                const auto child = static_cast<uint8_t>(in.le(1));
                if (child == 0) break;
                const size_t len = in.le(2);
                const std::string key(reinterpret_cast<const char*>(in.take(len)), len);
                if (name && child == 8 && key == "name") {
                    const size_t n = in.le(2);
                    name->assign(reinterpret_cast<const char*>(in.take(n)), n);
                } else {
                    walkNbt(in, child, depth + 1, nullptr);
                }
            }
            break;
        case 11: in.take(in.le(4) * 4); break;
        case 12: in.take(in.le(4) * 8); break;
        default: throw std::runtime_error("bad nbt tag");
    }
}

struct SubChunk {
    std::vector<std::string> palette;
    std::array<uint16_t, 4096> blocks{};  // index = x*256 + z*16 + y
};

bool decodeSubChunk(const Bytes& data, SubChunk& out) {
    In in{data.data(), data.data() + data.size()};
    const uint64_t version = in.le(1);
    if (version != 8 && version != 9 && version != 1) return false;
    if (version != 1 && in.le(1) == 0) return false;  // storage count
    if (version == 9) in.le(1);                       // y index
    const auto header = static_cast<uint8_t>(in.le(1));
    const int bits = header >> 1;
    if ((header & 1) || bits > 16) return false;  // runtime ids are not saved worlds
    uint64_t count = 1;
    if (bits > 0) {
        const int perWord = 32 / bits;
        uint32_t word = 0;
        for (int i = 0; i < 4096; ++i) {
            if (i % perWord == 0) word = static_cast<uint32_t>(in.le(4));
            out.blocks[i] = static_cast<uint16_t>((word >> ((i % perWord) * bits)) & ((1u << bits) - 1));
        }
        count = in.le(4);
    }
    if (count == 0 || count > 4096) return false;
    out.palette.assign(count, {});
    for (auto& name : out.palette) {
        const auto type = static_cast<uint8_t>(in.le(1));
        in.take(in.le(2));
        walkNbt(in, type, 0, &name);
    }
    for (auto b : out.blocks)
        if (b >= count) return false;
    return true;
}

bool isAirName(const std::string& n) {
    return n.empty() || n == "minecraft:air" || n == "minecraft:cave_air" || n == "minecraft:void_air" ||
           n == "minecraft:structure_void" || n.rfind("minecraft:light_block", 0) == 0 ||
           n == "minecraft:barrier" || n.find("glass") != std::string::npos ||
           n == "minecraft:iron_bars";
}

uint8_t shade(uint8_t c, float m) { return static_cast<uint8_t>(std::clamp(static_cast<int>(c * m), 0, 255)); }

// Same span layout as the live capture: canopy over ground, water over its bed.
std::shared_ptr<LodSectionData> buildSection(int cx, int cz, const std::map<int, SubChunk>& subs) {
    auto section = std::make_shared<LodSectionData>();
    section->pos = {LodLevel::Lod0, cx, cz};
    int filled = 0;
    for (int x = 0; x < 16; ++x) {
        for (int z = 0; z < 16; ++z) {
            auto& col = section->at(x, z);
            int waterTop = kMinWorldY - 1, leafTop = kMinWorldY - 1, leafBottom = 0;
            ClassifiedBlock water{}, leaf{}, ground{};
            int groundY = kMinWorldY - 1;
            bool snowed = false;
            for (auto it = subs.rbegin(); it != subs.rend() && groundY < kMinWorldY; ++it) {
                for (int y = 15; y >= 0; --y) {
                    const std::string& name = it->second.palette[it->second.blocks[x * 256 + z * 16 + y]];
                    if (isAirName(name)) continue;
                    if (isNonTerrainClutterName(name)) {
                        if (const uint16_t d = tex::decorTexture(name); d && groundY < kMinWorldY) col.decorTex = d;
                        if (name == "minecraft:snow_layer") snowed = true;
                        continue;
                    }
                    const auto cls = classifyBedrockBlockName(name);
                    if (cls.material == BlockMaterialClass::Air ||
                        (cls.flags & kDataFlagUnknownBlock) != 0) continue;
                    const int wy = it->first * 16 + y;
                    if (cls.material == BlockMaterialClass::Water) {
                        if (waterTop < kMinWorldY) { waterTop = wy; water = cls; }
                    } else if (cls.material == BlockMaterialClass::Foliage) {
                        if (leafTop < kMinWorldY) { leafTop = wy; leaf = cls; col.leafTex = tex::blockTexture(name); }
                        leafBottom = wy;
                    } else {
                        ground = cls;
                        col.groundTex = tex::blockTexture(name);
                        if (name.find("_slab") != std::string::npos && name.find("double") == std::string::npos) ground.flags |= kDataFlagHalf;
                        if (name.find("_stairs") != std::string::npos) ground.flags |= kDataFlagStair;
                        groundY = wy;
                        break;
                    }
                }
            }
            if (groundY < kMinWorldY && waterTop < kMinWorldY && leafTop < kMinWorldY) continue;
            ++filled;
            if (leafTop >= kMinWorldY && leafTop > waterTop) {
                col.spans.push_back(FullDataPoint::make(leaf.r, leaf.g, leaf.b, leafBottom, leafTop - leafBottom + 1,
                                                        BlockMaterialClass::Foliage, 0, 15, leaf.flags));
            }
            if (waterTop >= kMinWorldY) {
                section->hasWater = true;
                const float depth = std::clamp((waterTop - std::max(groundY, waterTop - 14)) / 14.0f, 0.0f, 1.0f);
                col.spans.push_back(FullDataPoint::make(shade(water.r, 1.0f - 0.3f * depth), shade(water.g, 1.0f - 0.3f * depth),
                                                        shade(water.b, 1.0f - 0.15f * depth), waterTop, 1,
                                                        BlockMaterialClass::Water, 0, 15, water.flags));
            }
            if (groundY >= kMinWorldY) {
                const float hMul = std::clamp(0.96f + static_cast<float>(groundY - 64) * 0.0014f, 0.90f, 1.10f);
                col.spans.push_back(FullDataPoint::make(shade(ground.r, hMul), shade(ground.g, hMul), shade(ground.b, hMul),
                                                        kMinWorldY, groundY - kMinWorldY + 1,
                                                        BlockMaterialClass::OpaqueSolid, 0, 15, ground.flags));
                if (snowed) coverWithSnow(col);
            }
        }
    }
    if (filled < 8) return nullptr;
    section->recomputeBounds();
    return section;
}

} // namespace

size_t readSavedChunks(const std::string& dbDir, int centerChunkX, int centerChunkZ, int radiusChunks,
                       const std::function<void(std::shared_ptr<LodSectionData>)>& emit,
                       const std::atomic<bool>& cancel,
                       const std::function<bool(int chunkX, int chunkZ)>& skipChunk) {
    Scan scan{centerChunkX, centerChunkZ, radiusChunks, {}};
    std::error_code ec;
    for (std::filesystem::directory_iterator it(dbDir, ec), end; !ec && it != end; it.increment(ec)) {
        if (cancel.load()) return 0;
        const auto ext = it->path().extension();
        if (ext != ".ldb" && ext != ".log") continue;
        try {
            const Bytes file = readFile(it->path());
            if (ext == ".ldb") scanTable(file, scan);
            else scanLog(file, scan);
        } catch (const std::exception&) {
            // The game may be rewriting this file; the next scan picks it up.
        }
    }

    std::vector<std::pair<int, int>> chunks;
    for (const auto& [key, record] : scan.found) {
        const std::pair<int, int> c{std::get<0>(key), std::get<1>(key)};
        if (chunks.empty() || chunks.back() != c) chunks.push_back(c);
    }
    auto dist = [&](const std::pair<int, int>& c) {
        const int64_t dx = c.first - centerChunkX, dz = c.second - centerChunkZ;
        return dx * dx + dz * dz;
    };
    std::sort(chunks.begin(), chunks.end(), [&](const auto& a, const auto& b) { return dist(a) < dist(b); });

    size_t emitted = 0;
    for (const auto& [x, z] : chunks) {
        if (cancel.load()) break;
        if (skipChunk && skipChunk(x, z)) continue;
        std::map<int, SubChunk> subs;
        for (auto it = scan.found.lower_bound({x, z, -128});
             it != scan.found.end() && std::get<0>(it->first) == x && std::get<1>(it->first) == z; ++it) {
            if (it->second.data.empty()) continue;
            try {
                SubChunk sub;
                if (decodeSubChunk(it->second.data, sub)) subs.emplace(std::get<2>(it->first), std::move(sub));
            } catch (const std::exception&) {
            }
        }
        if (subs.empty()) continue;
        if (auto section = buildSection(x, z, subs)) {
            emit(std::move(section));
            ++emitted;
        }
    }
    return emitted;
}

} // namespace bedrock_lod
