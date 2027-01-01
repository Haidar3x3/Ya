#pragma once
// Vanilla tree shapes, built block by block and turned into quads.
#include <cstdint>
#include <vector>

namespace bedrock_lod::trees {

enum class Species : uint8_t { Oak, Birch, Spruce, Jungle, Acacia, DarkOak, Cherry, PaleOak, Mangrove, SwampOak, FancyOak };

struct Instance {
    int16_t x{0}, z{0};  // trunk block, section-local
    int16_t y{0};        // first trunk block (ground surface + 1 is y)
    Species species{Species::Oak};
    uint8_t height{5};   // trunk blocks
    uint8_t variant{0};  // 0..3
    uint8_t r{72}, g{114}, b{52};  // leaf colour
};

enum class Part : uint8_t { Log, Leaf, Vine };

/// One face, in blocks relative to the trunk block's low corner. face uses FaceDir numbering.
struct Quad {
    Part part;
    uint8_t face;
    int8_t x0, y0, z0, x1, y1, z1;
};

/// detail 0 = every block, 1 = trunk and canopy boxes, 2 = one canopy box. Thread safe.
const std::vector<Quad>& quads(Species species, int height, int variant, int detail);

int minHeight(Species species) noexcept;
int extraHeight(Species species) noexcept;  // height = minHeight + [0, extraHeight)

} // namespace bedrock_lod::trees
