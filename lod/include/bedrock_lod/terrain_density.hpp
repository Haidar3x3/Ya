#pragma once
#include <cstdint>
#include <memory>

namespace bedrock_lod {

/// Surface height from Minecraft's own overworld density functions (the same
/// formula the game uses to place stone, including cave openings at the surface).
/// Thread safe; each thread keeps its own cache of terrain cell corners.
class TerrainDensity {
public:
    explicit TerrainDensity(uint64_t seed);
    ~TerrainDensity();
    /// Y of the highest solid block at (x, z), ignoring water, trees and structures.
    int surfaceY(int x, int z) const;

private:
    struct Impl;
    std::unique_ptr<Impl> mImpl;
};

}  // namespace bedrock_lod
