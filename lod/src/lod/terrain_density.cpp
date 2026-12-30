#include "bedrock_lod/terrain_density.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <unordered_map>
#include <vector>

extern "C" {
#include "noise.h"
}

namespace bedrock_lod {
namespace {

struct NoiseParam {
    uint64_t lo, hi;  // md5 of the noise name
    int      firstOctave, len;
    double   amplitudes[16];
};

inline double lerp(double t, double a, double b) { return a + t * (b - a); }
inline double op_abs(double v) { return std::fabs(v); }
inline double op_square(double v) { return v * v; }
inline double op_cube(double v) { return v * v * v; }
inline double op_half_negative(double v) { return v > 0 ? v : v * 0.5; }
inline double op_quarter_negative(double v) { return v > 0 ? v : v * 0.25; }
inline double op_squeeze(double v) {
    const double c = std::clamp(v, -1.0, 1.0);
    return c / 2.0 - c * c * c / 24.0;
}
inline double gradient(double y, double y0, double y1, double v0, double v1) {
    return lerp(std::clamp((y - y0) / (y1 - y0), 0.0, 1.0), v0, v1);
}
template <class In, class Out>
inline double rangeChoice(double v, double lo, double hi, In&& in, Out&& out) {
    return (v >= lo && v < hi) ? in() : out();
}
template <class V>
inline float evalSpline(float x, const float* loc, const float* der, int n, V&& value) {
    if (x < loc[0]) return value(0) + der[0] * (x - loc[0]);
    if (x >= loc[n - 1]) return value(n - 1) + der[n - 1] * (x - loc[n - 1]);
    int i = 0;
    while (i + 1 < n && loc[i + 1] <= x) ++i;
    const float d = loc[i + 1] - loc[i];
    const float t = (x - loc[i]) / d;
    const float a = value(i), b = value(i + 1);
    const float p = der[i] * d - (b - a);
    const float q = -der[i + 1] * d + (b - a);
    return a + t * (b - a) + t * (1.0f - t) * (p + t * (q - p));
}

inline double wrap(double v) { return v - std::floor(v / 33554432.0 + 0.5) * 33554432.0; }


struct Noises {
    DoublePerlinNoise                     dpn[64];
    std::vector<std::vector<PerlinNoise>> storage;
    PerlinNoise                           minOct[16], maxOct[16], mainOct[8];
    OctaveNoise                           minN{}, maxN{}, mainN{};

    Noises(uint64_t seed, const NoiseParam* params, int count, uint64_t terrainLo, uint64_t terrainHi) {
        Xoroshiro r;
        xSetSeed(&r, seed);
        const uint64_t lo = xNextLong(&r), hi = xNextLong(&r);
        storage.resize(static_cast<size_t>(count));
        for (int i = 0; i < count; ++i) {
            const NoiseParam& np = params[i];
            Xoroshiro x;
            x.lo = lo ^ np.lo;
            x.hi = hi ^ np.hi;
            storage[static_cast<size_t>(i)].resize(static_cast<size_t>(np.len) * 2);
            xDoublePerlinInit(&dpn[i], &x, storage[static_cast<size_t>(i)].data(), np.amplitudes, np.firstOctave, np.len, -1);
        }
        Xoroshiro t;
        t.lo = lo ^ terrainLo;
        t.hi = hi ^ terrainHi;
        xOctaveLegacyInit(&minN, &t, minOct, -15, 16);
        xOctaveLegacyInit(&maxN, &t, maxOct, -15, 16);
        xOctaveLegacyInit(&mainN, &t, mainOct, -7, 8);
    }

    double at(int i, double x, double y, double z) const { return sampleDoublePerlin(&dpn[i], x, y, z); }

    // The game's "old_blended_noise" (xz_scale .25, y_scale .125, factors 80 / 160, smear 8).
    double blended(double x, double y, double z) const {
        const double xzMul = 684.412 * 0.25, yMul = 684.412 * 0.125;
        const double lx = x * xzMul, ly = y * yMul, lz = z * xzMul;
        const double mx = lx / 80.0, my = ly / 160.0, mz = lz / 80.0;
        const double limitSmear = yMul * 8.0, mainSmear = limitSmear / 160.0;

        double mainValue = 0, pow = 1.0;
        for (int i = 0; i < 8; ++i, pow /= 2) {
            mainValue += samplePerlin117(&mainOct[i], wrap(mx * pow), wrap(my * pow), wrap(mz * pow),
                                         mainSmear * pow, my * pow) / pow;
        }
        const double factor = (mainValue / 10.0 + 1.0) / 2.0;
        double lower = 0, upper = 0;
        pow = 1.0;
        for (int i = 0; i < 16; ++i, pow /= 2) {
            const double wx = wrap(lx * pow), wy = wrap(ly * pow), wz = wrap(lz * pow);
            if (factor < 1.0) lower += samplePerlin117(&minOct[i], wx, wy, wz, limitSmear * pow, ly * pow) / pow;
            if (factor > 0.0) upper += samplePerlin117(&maxOct[i], wx, wy, wz, limitSmear * pow, ly * pow) / pow;
        }
        return lerp(std::clamp(factor, 0.0, 1.0), lower / 512.0, upper / 512.0) / 128.0;
    }
};

#include "terrain_functions.inc"

constexpr int   kBottomY = -64, kTopY = 256, kCellY = 8;
constexpr int   kLevels = (kTopY - kBottomY) / kCellY + 1;
constexpr float kUnset = 1.0e30f;

struct Corner {
    Flat  flat;
    int   firstLevel{0};  // above this level the column is certainly air
    float density[kLevels];
};

std::atomic<uint64_t> gNextId{1};

}  // namespace

struct TerrainDensity::Impl {
    Noises   noises;
    uint64_t id;

    explicit Impl(uint64_t seed)
        : noises(seed, kNoiseParams, kNoiseCount, kTerrainLo, kTerrainHi), id(gNextId++) {}

    using Cache = std::unordered_map<uint64_t, Corner>;

    // Only trimmed here, between columns, so corner references stay valid within one.
    Cache& threadCache() const {
        thread_local Cache    cache;
        thread_local uint64_t owner = 0;
        if (owner != id || cache.size() > 12000) {
            cache.clear();
            owner = id;
        }
        return cache;
    }

    Corner& corner(Cache& cache, int cx, int cz) const {
        const uint64_t key = (static_cast<uint64_t>(static_cast<uint32_t>(cx)) << 32) | static_cast<uint32_t>(cz);
        auto [it, fresh] = cache.try_emplace(key);
        Corner& c = it->second;
        if (fresh) {
            computeFlat(noises, cx, cz, c.flat);
            std::fill(c.density, c.density + kLevels, kUnset);
            const double jag = c.flat.jaggedness *
                               op_half_negative(noises.at(kJaggedNoise, cx * 1500.0, 0.0, cz * 1500.0));
            int level = kLevels - 1;
            for (; level > 0; --level) {
                const double y = kBottomY + level * kCellY;
                const double depth = gradient(y, -64, 320, 1.5, -1.5) + c.flat.offset;
                // The 3D noise never adds as much as 2, so below -2 this is air.
                if (4.0 * op_quarter_negative((depth + jag) * c.flat.factor) > -2.0) break;
            }
            c.firstLevel = std::min(kLevels - 1, level + 1);
        }
        return c;
    }

    double density(Corner& c, int cx, int cz, int level) const {
        float& d = c.density[level];
        if (d == kUnset) {
            Point p{noises, c.flat, static_cast<double>(cx), static_cast<double>(kBottomY + level * kCellY),
                    static_cast<double>(cz)};
            d = static_cast<float>(terrainDensity(p));
        }
        return d;
    }
};

TerrainDensity::TerrainDensity(uint64_t seed) : mImpl(std::make_unique<Impl>(seed)) {}
TerrainDensity::~TerrainDensity() = default;

int TerrainDensity::surfaceY(int x, int z) const {
    const int x0 = x & ~3, z0 = z & ~3;
    const double tx = (x - x0) / 4.0, tz = (z - z0) / 4.0;
    Corner* c[4]{};
    int     cx[4] = {x0, x0 + 4, x0, x0 + 4};
    int     cz[4] = {z0, z0, z0 + 4, z0 + 4};
    double  w[4] = {(1 - tx) * (1 - tz), tx * (1 - tz), (1 - tx) * tz, tx * tz};
    int     top = 0;
    Impl::Cache& cache = mImpl->threadCache();
    for (int i = 0; i < 4; ++i) {
        if (w[i] == 0.0) continue;
        c[i] = &mImpl->corner(cache, cx[i], cz[i]);
        top = std::max(top, c[i]->firstLevel);
    }
    auto column = [&](int level) {
        double d = 0;
        for (int i = 0; i < 4; ++i) {
            if (c[i]) d += w[i] * mImpl->density(*c[i], cx[i], cz[i], level);
        }
        return d;
    };
    double above = column(top);
    if (above > 0) return std::min(kTopY, kBottomY + top * kCellY);
    for (int level = top - 1; level >= 0; --level) {
        const double below = column(level);
        for (int yy = kCellY - 1; yy >= 0; --yy) {
            if (lerp(yy / static_cast<double>(kCellY), below, above) > 0) return kBottomY + level * kCellY + yy;
        }
        above = below;
    }
    return kBottomY;
}

}  // namespace bedrock_lod
