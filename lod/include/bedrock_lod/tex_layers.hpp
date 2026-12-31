#pragma once
// Which block textures the textured LOD uses, how a quad picks one, and how they are prepared.
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace bedrock_lod::tex {

constexpr int kSize = 32;  // every layer is kSize x kSize

enum Layer : uint8_t {
    Flat = 0, GrassTop, GrassSide, Dirt, Stone, Sand, Snow, SnowSide, Leaves,  // Leaves = oak
    CoarseDirt, Mud, Moss, Gravel, Clay, RedSand,  // ground that shows rock on tall cliffs
    PodzolTop, PodzolSide, MyceliumTop, MyceliumSide,
    SandstoneTop, Sandstone, RedSandstoneTop, RedSandstone,
    Cobble, MossyCobble, Andesite, Diorite, Granite, Deepslate, Tuff, Calcite, Dripstone, Basalt,
    Terracotta, WhiteTerracotta, OrangeTerracotta, YellowTerracotta, BrownTerracotta, RedTerracotta,
    LightGrayTerracotta, Ice, PackedIce, BlueIce,
    LeavesSpruce, LeavesBirch, LeavesJungle, LeavesAcacia, LeavesDarkOak, LeavesMangrove, LeavesCherry,
    LeavesAzalea, LeavesPaleOak,
    // species order from here on: oak spruce birch jungle acacia dark_oak mangrove cherry pale_oak
    LogOak, LogSpruce, LogBirch, LogJungle, LogAcacia, LogDarkOak, LogMangrove, LogCherry, LogPaleOak,
    PlanksOak, PlanksSpruce, PlanksBirch, PlanksJungle, PlanksAcacia, PlanksDarkOak, PlanksMangrove,
    PlanksCherry, PlanksPaleOak,
    kLayers
};

/// The layer for a block name, or 0 when the colour-based look should pick it (grass, sand, ...).
uint8_t blockTexture(std::string_view name) noexcept;

/// Builds all layers with the textures' real colours. Alpha marks the grey texels that take the
/// biome tint (grass and leaves). Sources, first wins: textureDir/custom, active packs, textureDir, noise.
std::vector<uint8_t> buildLayers(const std::string& worldDir, const std::string& textureDir,
                                 std::string& report);

/// Average brightness (0..1) of a layer's tinted texels.
float tintedAverage(const std::vector<uint8_t>& layers, int layer) noexcept;

} // namespace bedrock_lod::tex
