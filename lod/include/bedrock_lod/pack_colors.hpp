#pragma once
// Block colours taken from the active resource packs (average colour of each block texture).
// With no pack loaded every function here leaves colours untouched.

#include "bedrock_lod/lod_data.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace bedrock_lod::pack {

/// Cheap fingerprint of which packs are active for this world ("" when none).
std::string signature(const std::string& worldDir);

/// Reads the active packs' block textures. Returns the number of textures found.
int load(const std::string& worldDir);

/// Replaces the built-in colour of a block with the pack's colour, when the pack has its texture.
void overrideBlock(std::string_view blockName, uint8_t& r, uint8_t& g, uint8_t& b,
                   BlockMaterialClass material, uint8_t flags) noexcept;

/// Brightness change for biome-tinted grass / leaves (their textures are greyscale).
void scaleTinted(bool foliage, uint8_t& r, uint8_t& g, uint8_t& b) noexcept;

/// Recolours a seed-generated (unexplored) section by terrain category.
void recolorGenerated(LodSectionData& section) noexcept;

} // namespace bedrock_lod::pack
