#pragma once
// Which block textures the textured LOD uses, how a quad picks one, and how they are prepared.
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace bedrock_lod::tex {

constexpr int kSize = 32;  // every layer is kSize x kSize

enum Layer : uint16_t {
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

/// A texture id: 0 = pick by colour, below kLayers = one of the layers above, from kLayers on =
/// kLayers + an entry of the vanilla block table (block_table.inc).
uint16_t blockTexture(std::string_view name) noexcept;

/// The id of a plant or other see-through decoration (flowers, petals, grass, vines), or 0.
uint16_t decorTexture(std::string_view name) noexcept;

/// Average colour of a vanilla block that the built-in colour list does not know.
bool tableColour(std::string_view name, uint8_t& r, uint8_t& g, uint8_t& b) noexcept;

struct TableLayers { uint16_t top{0}, side{0}; };
/// Texture array layers of a table id (id >= kLayers).
TableLayers tableLayers(uint16_t id) noexcept;

/// Decorations that lie flat on the ground instead of standing up.
bool flatDecor(uint16_t id) noexcept;

/// How many layers buildLayers returns: the fixed ones, then one per table texture.
int layerCount() noexcept;

/// Builds all layers with the textures' real colours. Alpha marks the grey texels that take the
/// biome tint (grass and leaves). Sources, first wins: textureDir/custom, active packs, textureDir, noise.
std::vector<uint8_t> buildLayers(const std::string& worldDir, const std::string& textureDir,
                                 std::string& report);

/// Average brightness (0..1) of a layer's tinted texels.
float tintedAverage(const std::vector<uint8_t>& layers, int layer) noexcept;

} // namespace bedrock_lod::tex
