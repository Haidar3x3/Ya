#pragma once
// Dissolves a chunk's LOD as the real chunk takes over, and brings it back when that one leaves.
#include "bedrock_lod/types.hpp"
#include <algorithm>
#include <array>
#include <climits>
#include <cstdint>

namespace bedrock_lod {

class ChunkFader {
public:
    static constexpr int   kSide = 64;        // wraps around; wider than the loaded-chunk grid
    static constexpr float kOutSeconds = 0.8f;
    static constexpr float kInSeconds = 0.25f; // short: the real chunk is already gone

    /// How much of each chunk's LOD to draw (255 = all), at [(z & 63) * 64 + (x & 63)].
    std::array<uint8_t, kSide * kSide> texels{};

    ChunkFader() {
        texels.fill(255);
        mValue.fill(1.0f);
        mX.fill(INT32_MIN);
        mZ.fill(INT32_MIN);
    }

    /// Steps every fade and keeps chunks unhidden in the grid until they have faded out.
    void apply(LoadedChunkGrid& grid, float seconds) noexcept {
        constexpr int kR = LoadedChunkGrid::kRadius, kD = LoadedChunkGrid::kDim;
        const float dt = std::clamp(seconds, 0.0f, 0.1f);
        for (int i = 0; i < kD * kD; ++i) {
            auto& cell = grid.cells[static_cast<size_t>(i)];
            const int cx = grid.centerChunkX + i / kD - kR, cz = grid.centerChunkZ + i % kD - kR;
            const auto slot = static_cast<size_t>((cz & (kSide - 1)) * kSide + (cx & (kSide - 1)));
            if (mX[slot] != cx || mZ[slot] != cz) mX[slot] = cx, mZ[slot] = cz, mValue[slot] = 1.0f;
            const bool real = (cell & LoadedChunkGrid::kCellVerified) != 0;
            float& v = mValue[slot];
            v = std::clamp(v + (real ? -dt / kOutSeconds : dt / kInSeconds), 0.0f, 1.0f);
            texels[slot] = static_cast<uint8_t>(v * 255.0f + 0.5f);
            if (real && v > 0.0f) cell = static_cast<uint8_t>(cell & ~LoadedChunkGrid::kCellVerified);
        }
    }

private:
    std::array<float, kSide * kSide> mValue{};
    std::array<int32_t, kSide * kSide> mX{}, mZ{};
};

} // namespace bedrock_lod
