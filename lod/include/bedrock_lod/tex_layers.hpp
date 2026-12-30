#pragma once
// Which block textures the textured LOD uses, how a quad picks one, and how they are prepared.
#include <cstdint>
#include <string>
#include <vector>

namespace bedrock_lod::tex {

constexpr int kSize = 32;  // every layer is kSize x kSize

enum Layer : uint8_t { Flat = 0, GrassTop, GrassSide, Dirt, Stone, Sand, Snow, SnowSide, Leaves, kLayers };

/// Builds all layers with the textures' real colours. Alpha marks the grey texels that take the
/// biome tint (grass and leaves). Sources, first wins: textureDir/custom, active packs, textureDir, noise.
std::vector<uint8_t> buildLayers(const std::string& worldDir, const std::string& textureDir,
                                 std::string& report);

/// Average brightness (0..1) of a layer's tinted texels.
float tintedAverage(const std::vector<uint8_t>& layers, int layer) noexcept;

} // namespace bedrock_lod::tex
