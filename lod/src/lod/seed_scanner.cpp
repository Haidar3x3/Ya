#include "bedrock_lod/seed_scanner.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>

extern "C" {
#include "biomes.h"
#include "biomenoise.h"
}

namespace bedrock_lod {
namespace {

constexpr std::array<StructureSpec, static_cast<size_t>(ScannedStructureType::Count)> kSpecs{{
    {ScannedStructureType::DesertPyramid,   "desert_pyramid",   14357617u,  32, 24, 9.169925, 8u},
    {ScannedStructureType::Igloo,           "igloo",            14357618u,  32, 24, 9.169925, 8u},
    {ScannedStructureType::JunglePyramid,   "jungle_pyramid",   14357619u,  32, 24, 9.169925, 8u},
    {ScannedStructureType::SwampHut,        "swamp_hut",        14357620u,  32, 24, 9.169925, 8u},
    {ScannedStructureType::PillagerOutpost, "pillager_outpost", 165745296u, 32, 24, 9.169925, 8u},
    {ScannedStructureType::Shipwreck,       "shipwreck",        165745295u, 24, 20, 8.643856, 4u},
    {ScannedStructureType::OceanRuin,       "ocean_ruin",       14357621u,  20, 12, 7.169925, 4u},
}};

inline int32_t floorDiv(int32_t a, int32_t b) noexcept {
    int32_t q = a / b;
    int32_t r = a % b;
    if (r != 0 && ((r < 0) != (b < 0))) --q;
    return q;
}

inline int parseJsonInt(const std::string& obj, const char* key, int fallback = 0) {
    const std::string needle = std::string("\"") + key + "\"";
    const size_t k = obj.find(needle);
    if (k == std::string::npos) return fallback;
    const size_t c = obj.find(':', k + needle.size());
    if (c == std::string::npos) return fallback;
    char* end = nullptr;
    const long v = std::strtol(obj.c_str() + c + 1, &end, 10);
    return (end != obj.c_str() + c + 1) ? static_cast<int>(v) : fallback;
}

inline bool parseJsonBool(const std::string& obj, const char* key, bool fallback = false) {
    const std::string needle = std::string("\"") + key + "\"";
    const size_t k = obj.find(needle);
    if (k == std::string::npos) return fallback;
    const size_t c = obj.find(':', k + needle.size());
    if (c == std::string::npos) return fallback;
    const size_t end = obj.find_first_of(",}\n", c + 1);
    const std::string slice = obj.substr(c + 1, end == std::string::npos ? std::string::npos : end - c - 1);
    if (slice.find("true") != std::string::npos) return true;
    if (slice.find("false") != std::string::npos) return false;
    return fallback;
}

} // namespace

const StructureSpec& getStructureSpec(ScannedStructureType type) noexcept {
    const size_t idx = static_cast<size_t>(type);
    return kSpecs[idx < kSpecs.size() ? idx : 0];
}

const char* structureTypeName(ScannedStructureType type) noexcept {
    return getStructureSpec(type).name;
}

StructureObservation StructureObservation::fromChunk(
    ScannedStructureType type,
    int32_t chunkX,
    int32_t chunkZ) noexcept
{
    const auto& spec = getStructureSpec(type);
    StructureObservation obs;
    obs.type = type;
    obs.chunkX = chunkX;
    obs.chunkZ = chunkZ;
    obs.regionX = floorDiv(chunkX, spec.regionSize);
    obs.regionZ = floorDiv(chunkZ, spec.regionSize);
    obs.offsetX = chunkX - obs.regionX * spec.regionSize;
    obs.offsetZ = chunkZ - obs.regionZ * spec.regionSize;
    return obs;
}

float DungeonObservation::computeFloorBits(const std::vector<uint8_t>& calls) noexcept {
    // Matches SeedcrackerX Dungeon.Data: cobble=1/4 (-log2(0.25)=2.0 bits),
    // mossy=3/4 (-log2(0.75)=0.4150375 bits). Capped to 48 bits.
    double bits = 0.0;
    for (uint8_t c : calls) {
        if (c == 0) bits += 2.0;
        else if (c == 1) bits += 0.4150374992788438;
    }
    return static_cast<float>(std::min(bits, 48.0));
}

bool DungeonObservation::matchesPre118DecoratorState(uint64_t javaRngState48) const noexcept {
    uint64_t s = javaRngState48 & SeedScanner::kJavaLcgMask;
    for (uint8_t c : floorCalls) {
        if (c == 3) continue; // air skips nextInt(4)
        s = (s * SeedScanner::kJavaLcgMul + SeedScanner::kJavaLcgAdd) & SeedScanner::kJavaLcgMask;
        if (c == 2) continue; // non-cobble/mossy consumes call without constraining result
        const uint32_t val = static_cast<uint32_t>((s >> 17) & 3ULL);
        if (c == 0 && val != 0) return false; // cobblestone requires nextInt(4) == 0
        if (c == 1 && val == 0) return false; // mossy cobblestone requires nextInt(4) != 0
    }
    return true;
}

std::pair<int32_t, int32_t> SeedScanner::featureOffsetInRegion(
    const StructureSpec& spec,
    uint64_t seed48,
    int32_t regX,
    int32_t regZ) noexcept
{
    uint64_t s = (seed48 & kJavaLcgMask)
        + static_cast<uint64_t>(static_cast<int64_t>(regX)) * 341873128712ULL
        + static_cast<uint64_t>(static_cast<int64_t>(regZ)) * 132897987541ULL
        + static_cast<uint64_t>(spec.salt);
    s = (s ^ kJavaLcgMul) & kJavaLcgMask;
    s = (s * kJavaLcgMul + kJavaLcgAdd) & kJavaLcgMask;
    const uint64_t r = static_cast<uint64_t>(spec.chunkRange);
    const int32_t ox = static_cast<int32_t>((s >> 17) % r);
    s = (s * kJavaLcgMul + kJavaLcgAdd) & kJavaLcgMask;
    const int32_t oz = static_cast<int32_t>((s >> 17) % r);
    return {ox, oz};
}

bool SeedScanner::matchesStructure(uint64_t seed48, const StructureObservation& obs) noexcept {
    const auto& spec = getStructureSpec(obs.type);
    if (obs.offsetX < 0 || obs.offsetX >= spec.chunkRange ||
        obs.offsetZ < 0 || obs.offsetZ >= spec.chunkRange) {
        return false;
    }
    const auto [ox, oz] = featureOffsetInRegion(spec, seed48, obs.regionX, obs.regionZ);
    return ox == obs.offsetX && oz == obs.offsetZ;
}

bool SeedScanner::matchesBiomes(int64_t worldSeed, const std::vector<BiomeObservation>& biomes) noexcept {
    if (biomes.empty()) return true;
    BiomeNoise bn;
    initBiomeNoise(&bn, MC_1_21_WD);
    setBiomeSeed(&bn, static_cast<uint64_t>(worldSeed), 0);

    for (const auto& b : biomes) {
        if (b.cubiomesBiomeId < 0) continue;
        // Sample at 1:4 biome coordinates with slight tolerance for surface blend edges.
        const int bx = b.blockX >> 2;
        const int by = std::clamp(b.blockY >> 2, -16, 80);
        const int bz = b.blockZ >> 2;
        int64_t npSigned[6];
        sampleBiomeNoise(&bn, npSigned, bx, by, bz, nullptr, SAMPLE_NO_DEPTH);
        uint64_t np[6];
        for (int k = 0; k < 6; ++k) np[k] = static_cast<uint64_t>(npSigned[k]);
        const int got = climateToBiome(MC_1_21_WD, np, nullptr);
        if (got != b.cubiomesBiomeId) {
            return false;
        }
    }
    return true;
}

bool SeedScanner::addStructure(const StructureObservation& obs) {
    const auto& spec = getStructureSpec(obs.type);
    if (obs.offsetX < 0 || obs.offsetX >= spec.chunkRange ||
        obs.offsetZ < 0 || obs.offsetZ >= spec.chunkRange) {
        return false;
    }
    for (const auto& existing : mStructures) {
        if (existing.type == obs.type &&
            existing.regionX == obs.regionX &&
            existing.regionZ == obs.regionZ) {
            return false;
        }
    }
    mStructures.push_back(obs);
    return true;
}

bool SeedScanner::addDungeon(const DungeonObservation& obs) {
    for (const auto& existing : mDungeons) {
        if (existing.blockX == obs.blockX &&
            existing.blockY == obs.blockY &&
            existing.blockZ == obs.blockZ) {
            return false;
        }
    }
    DungeonObservation copy = obs;
    if (copy.floorBits <= 0.0f && !copy.floorCalls.empty()) {
        copy.floorBits = DungeonObservation::computeFloorBits(copy.floorCalls);
    }
    mDungeons.push_back(std::move(copy));
    return true;
}

bool SeedScanner::addBiomeSample(int32_t blockX, int32_t blockY, int32_t blockZ, int32_t cubiomesBiomeId) {
    if (cubiomesBiomeId < 0) return false;
    const int cx = blockX >> 4;
    const int cz = blockZ >> 4;
    for (const auto& b : mBiomes) {
        if ((b.blockX >> 4) == cx && (b.blockZ >> 4) == cz) return false;
    }
    mBiomes.push_back({blockX, blockY, blockZ, cubiomesBiomeId});
    return true;
}

void SeedScanner::clear() {
    mStructures.clear();
    mDungeons.clear();
    mBiomes.clear();
}

double SeedScanner::liftingBits() const noexcept {
    double total = 0.0;
    for (const auto& s : mStructures) {
        total += getStructureSpec(s.type).bits;
    }
    return total;
}

size_t SeedScanner::structureCount() const noexcept { return mStructures.size(); }
size_t SeedScanner::dungeonCount() const noexcept { return mDungeons.size(); }
size_t SeedScanner::biomeCount() const noexcept { return mBiomes.size(); }

std::vector<StructureObservation> SeedScanner::structures() const { return mStructures; }
std::vector<DungeonObservation> SeedScanner::dungeons() const { return mDungeons; }
std::vector<BiomeObservation> SeedScanner::biomes() const { return mBiomes; }

std::vector<int64_t> SeedScanner::filterUpper16BitsWithBiomes(
    uint64_t structureSeed48,
    const std::vector<BiomeObservation>& biomes,
    std::atomic<bool>* cancelFlag)
{
    std::vector<int64_t> out;
    if (biomes.empty()) return out;

    const uint64_t base48 = structureSeed48 & kJavaLcgMask;
    BiomeNoise bn;
    initBiomeNoise(&bn, MC_1_21_WD);

    for (uint64_t hi = 0; hi < 65536ULL; ++hi) {
        if (cancelFlag && (hi & 0xFFULL) == 0 && cancelFlag->load(std::memory_order_relaxed)) {
            break;
        }
        const uint64_t candidate = (hi << 48) | base48;
        setBiomeSeed(&bn, candidate, 0);
        bool ok = true;
        for (const auto& b : biomes) {
            if (b.cubiomesBiomeId < 0) continue;
            const int bx = b.blockX >> 2;
            const int by = std::clamp(b.blockY >> 2, -16, 80);
            const int bz = b.blockZ >> 2;
            int64_t npSigned[6];
            sampleBiomeNoise(&bn, npSigned, bx, by, bz, nullptr, SAMPLE_NO_DEPTH);
            uint64_t np[6];
            for (int k = 0; k < 6; ++k) np[k] = static_cast<uint64_t>(npSigned[k]);
            if (climateToBiome(MC_1_21_WD, np, nullptr) != b.cubiomesBiomeId) {
                ok = false;
                break;
            }
        }
        if (ok) {
            out.push_back(static_cast<int64_t>(candidate));
            if (out.size() >= 16) break;
        }
    }
    return out;
}

SeedCrackResult SeedScanner::solveLifting(
    const SeedCrackOptions& opts,
    std::atomic<bool>* cancelFlag,
    uint64_t debugUpperMaskOverride) const
{
    using Clock = std::chrono::steady_clock;
    const auto t0 = Clock::now();
    SeedCrackResult res;

    if (mStructures.empty()) {
        res.message = "No structures collected yet; explore to gather at least 5 structures (>= 40 lifting bits).";
        return res;
    }

    const double bits = liftingBits();
    if (debugUpperMaskOverride == 0 && bits < kMinLiftingBits) {
        std::ostringstream os;
        os << "Need >= 40 lifting bits (currently " << static_cast<int>(bits)
           << " bits from " << mStructures.size() << " structures).";
        res.message = os.str();
        return res;
    }

    // Choose 20-bit lift (mod 8) when EVERY structure has chunkRange % 8 == 0,
    // otherwise fall back to 19-bit lift (mod 4) to match SeedcrackerX TimeMachine.
    bool canLift20 = true;
    for (const auto& s : mStructures) {
        if (getStructureSpec(s.type).liftModMask < 8u) {
            canLift20 = false;
            break;
        }
    }
    const int liftBits = canLift20 ? 20 : 19;
    const uint64_t modMask = canLift20 ? 7ULL : 3ULL;
    const uint64_t lowerCount = 1ULL << liftBits;

    struct PrecompStruct {
        uint64_t regionAdd;
        uint64_t range;
        uint64_t ox;
        uint64_t oz;
        uint64_t oxMod;
        uint64_t ozMod;
    };
    std::vector<PrecompStruct> pre;
    pre.reserve(mStructures.size());
    for (const auto& s : mStructures) {
        const auto& spec = getStructureSpec(s.type);
        PrecompStruct p;
        p.regionAdd = static_cast<uint64_t>(static_cast<int64_t>(s.regionX)) * 341873128712ULL
                    + static_cast<uint64_t>(static_cast<int64_t>(s.regionZ)) * 132897987541ULL
                    + static_cast<uint64_t>(spec.salt);
        p.range = static_cast<uint64_t>(spec.chunkRange);
        p.ox = static_cast<uint64_t>(s.offsetX);
        p.oz = static_cast<uint64_t>(s.offsetZ);
        p.oxMod = p.ox & modMask;
        p.ozMod = p.oz & modMask;
        pre.push_back(p);
    }

    // Stage 1: Exact lower-bit LCG lift (matches SeedcrackerX pokeLifting()).
    std::vector<uint64_t> lowerMatches;
    lowerMatches.reserve(256);
    for (uint64_t lo = 0; lo < lowerCount; ++lo) {
        if (cancelFlag && (lo & 0x3FFFULL) == 0 && cancelFlag->load(std::memory_order_relaxed)) {
            res.cancelled = true;
            res.message = "Cancelled during lower-bit lift.";
            return res;
        }
        bool ok = true;
        for (const auto& p : pre) {
            uint64_t s = ((lo + p.regionAdd) ^ kJavaLcgMul) & kJavaLcgMask;
            s = (s * kJavaLcgMul + kJavaLcgAdd) & kJavaLcgMask;
            if (((s >> 17) & modMask) != p.oxMod) { ok = false; break; }
            s = (s * kJavaLcgMul + kJavaLcgAdd) & kJavaLcgMask;
            if (((s >> 17) & modMask) != p.ozMod) { ok = false; break; }
        }
        if (ok) lowerMatches.push_back(lo);
    }

    res.lowerCandidatesChecked = lowerCount;
    res.lowerCandidatesMatched = lowerMatches.size();

    if (lowerMatches.empty()) {
        res.completed = true;
        res.elapsedMs = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        res.message = "No lower-bit match; verify server MC version/structure observations.";
        return res;
    }

    // Stage 2: Lift remaining upper bits across worker threads with time guard.
    const int upperShift = liftBits;
    const uint64_t maxUpper = (debugUpperMaskOverride > 0)
        ? (debugUpperMaskOverride + 1ULL)
        : (1ULL << (48 - upperShift));

    const int nThreads = std::clamp(opts.maxThreads, 1, 4);
    std::atomic<size_t> nextLoIdx{0};
    std::atomic<bool> stopNow{false};
    std::atomic<uint64_t> probes{0};
    std::mutex matchMutex;
    std::vector<uint64_t> found48;

    auto worker = [&]() {
        uint64_t localProbes = 0;
        while (!stopNow.load(std::memory_order_relaxed)) {
            if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
                stopNow.store(true, std::memory_order_relaxed);
                break;
            }
            const size_t idx = nextLoIdx.fetch_add(1, std::memory_order_relaxed);
            if (idx >= lowerMatches.size()) break;
            const uint64_t lo = lowerMatches[idx];

            for (uint64_t hi = 0; hi < maxUpper; ++hi) {
                if ((hi & 0xFFFFULL) == 0) {
                    const double elapsed = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
                    if (elapsed > static_cast<double>(opts.maxElapsedMs)) {
                        stopNow.store(true, std::memory_order_relaxed);
                        break;
                    }
                    if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
                        stopNow.store(true, std::memory_order_relaxed);
                        break;
                    }
                }

                const uint64_t seed48 = (hi << upperShift) | lo;
                ++localProbes;
                bool ok = true;
                for (const auto& p : pre) {
                    uint64_t s = ((seed48 + p.regionAdd) ^ kJavaLcgMul) & kJavaLcgMask;
                    s = (s * kJavaLcgMul + kJavaLcgAdd) & kJavaLcgMask;
                    if (((s >> 17) % p.range) != p.ox) { ok = false; break; }
                    s = (s * kJavaLcgMul + kJavaLcgAdd) & kJavaLcgMask;
                    if (((s >> 17) % p.range) != p.oz) { ok = false; break; }
                }
                if (ok) {
                    std::lock_guard<std::mutex> lock(matchMutex);
                    found48.push_back(seed48);
                    if (found48.size() >= opts.maxStructureSeeds) {
                        stopNow.store(true, std::memory_order_relaxed);
                        break;
                    }
                }
            }
        }
        probes.fetch_add(localProbes, std::memory_order_relaxed);
    };

    if (nThreads <= 1) {
        worker();
    } else {
        std::vector<std::thread> pool;
        pool.reserve(static_cast<size_t>(nThreads));
        for (int i = 0; i < nThreads; ++i) pool.emplace_back(worker);
        for (auto& t : pool) t.join();
    }

    res.totalProbes = probes.load(std::memory_order_relaxed);
    res.elapsedMs = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    res.cancelled = cancelFlag && cancelFlag->load(std::memory_order_relaxed);
    res.timedOut = !res.cancelled && (res.elapsedMs > static_cast<double>(opts.maxElapsedMs));
    res.completed = !res.cancelled && !res.timedOut;
    res.structureSeeds48 = std::move(found48);

    // Stage 3: Narrow 48-bit structure seed(s) to 64-bit world seed(s) using cubiomes biomes.
    if (!res.structureSeeds48.empty() && !mBiomes.empty() && !res.cancelled) {
        for (uint64_t s48 : res.structureSeeds48) {
            auto ws = filterUpper16BitsWithBiomes(s48, mBiomes, cancelFlag);
            for (int64_t w : ws) {
                res.worldSeeds64.push_back(w);
                if (res.worldSeeds64.size() >= 16) break;
            }
            if (res.worldSeeds64.size() >= 16) break;
        }
    }

    std::ostringstream msg;
    msg << "lift=" << liftBits << "b lower=" << res.lowerCandidatesMatched << "/" << res.lowerCandidatesChecked
        << " probes=" << res.totalProbes
        << " structSeeds=" << res.structureSeeds48.size()
        << " worldSeeds=" << res.worldSeeds64.size()
        << " (" << static_cast<int>(res.elapsedMs) << " ms"
        << (res.timedOut ? ", timed out" : (res.cancelled ? ", cancelled" : "")) << ")";
    res.message = msg.str();
    return res;
}

bool SeedScanner::saveToFile(const std::string& path) const {
    std::ofstream out(path, std::ios::trunc);
    if (!out.is_open()) return false;
    out << "{\n  \"structures\": [\n";
    for (size_t i = 0; i < mStructures.size(); ++i) {
        const auto& s = mStructures[i];
        out << "    {\"type\": " << static_cast<int>(s.type)
            << ", \"name\": \"" << structureTypeName(s.type)
            << "\", \"cx\": " << s.chunkX
            << ", \"cz\": " << s.chunkZ << "}"
            << (i + 1 < mStructures.size() ? "," : "") << "\n";
    }
    out << "  ],\n  \"dungeons\": [\n";
    for (size_t i = 0; i < mDungeons.size(); ++i) {
        const auto& d = mDungeons[i];
        out << "    {\"x\": " << d.blockX << ", \"y\": " << d.blockY << ", \"z\": " << d.blockZ
            << ", \"hx\": " << static_cast<int>(d.halfSizeX) << ", \"hz\": " << static_cast<int>(d.halfSizeZ)
            << ", \"bits\": " << d.floorBits
            << ", \"modern\": " << (d.isModernXoroshiro ? "true" : "false")
            << ", \"floor\": \"";
        for (uint8_t c : d.floorCalls) out << static_cast<char>('0' + (c & 3));
        out << "\"}" << (i + 1 < mDungeons.size() ? "," : "") << "\n";
    }
    out << "  ],\n  \"biomes\": [\n";
    for (size_t i = 0; i < mBiomes.size(); ++i) {
        const auto& b = mBiomes[i];
        out << "    {\"x\": " << b.blockX << ", \"y\": " << b.blockY << ", \"z\": " << b.blockZ
            << ", \"id\": " << b.cubiomesBiomeId << "}"
            << (i + 1 < mBiomes.size() ? "," : "") << "\n";
    }
    out << "  ]\n}\n";
    return out.good();
}

bool SeedScanner::loadFromFile(const std::string& path) {
    std::ifstream in(path);
    if (!in.is_open()) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string json = ss.str();

    clear();
    auto parseArray = [&](const char* key, auto&& onObj) {
        const std::string needle = std::string("\"") + key + "\"";
        const size_t k = json.find(needle);
        if (k == std::string::npos) return;
        const size_t lb = json.find('[', k + needle.size());
        const size_t rb = json.find(']', lb == std::string::npos ? 0 : lb);
        if (lb == std::string::npos || rb == std::string::npos) return;
        size_t pos = lb + 1;
        while (pos < rb) {
            const size_t o1 = json.find('{', pos);
            if (o1 == std::string::npos || o1 >= rb) break;
            const size_t o2 = json.find('}', o1 + 1);
            if (o2 == std::string::npos || o2 > rb) break;
            onObj(json.substr(o1, o2 - o1 + 1));
            pos = o2 + 1;
        }
    };

    parseArray("structures", [&](const std::string& obj) {
        const int t = parseJsonInt(obj, "type", -1);
        if (t >= 0 && t < static_cast<int>(ScannedStructureType::Count)) {
            addStructure(StructureObservation::fromChunk(
                static_cast<ScannedStructureType>(t),
                parseJsonInt(obj, "cx", 0),
                parseJsonInt(obj, "cz", 0)));
        }
    });

    parseArray("dungeons", [&](const std::string& obj) {
        DungeonObservation d;
        d.blockX = parseJsonInt(obj, "x", 0);
        d.blockY = parseJsonInt(obj, "y", 0);
        d.blockZ = parseJsonInt(obj, "z", 0);
        d.halfSizeX = static_cast<int8_t>(std::clamp(parseJsonInt(obj, "hx", 3), 3, 4));
        d.halfSizeZ = static_cast<int8_t>(std::clamp(parseJsonInt(obj, "hz", 3), 3, 4));
        d.isModernXoroshiro = parseJsonBool(obj, "modern", true);
        const size_t fk = obj.find("\"floor\"");
        if (fk != std::string::npos) {
            const size_t q1 = obj.find('"', obj.find(':', fk));
            const size_t q2 = (q1 == std::string::npos) ? std::string::npos : obj.find('"', q1 + 1);
            if (q1 != std::string::npos && q2 != std::string::npos) {
                for (size_t i = q1 + 1; i < q2; ++i) {
                    const char ch = obj[i];
                    if (ch >= '0' && ch <= '3') d.floorCalls.push_back(static_cast<uint8_t>(ch - '0'));
                }
            }
        }
        d.floorBits = DungeonObservation::computeFloorBits(d.floorCalls);
        addDungeon(d);
    });

    parseArray("biomes", [&](const std::string& obj) {
        addBiomeSample(
            parseJsonInt(obj, "x", 0),
            parseJsonInt(obj, "y", 64),
            parseJsonInt(obj, "z", 0),
            parseJsonInt(obj, "id", -1));
    });

    return true;
}

std::string SeedScanner::summaryLine() const {
    std::ostringstream os;
    os << mStructures.size() << " structures (" << static_cast<int>(liftingBits()) << "/40 lifting bits), "
       << mDungeons.size() << " spawners/dungeons, "
       << mBiomes.size() << " biome samples";
    return os.str();
}

} // namespace bedrock_lod
