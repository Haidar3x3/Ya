#!/usr/bin/env bash
# Downloads the default block textures from Mojang's samples into config/textures.
set -euo pipefail
out="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/config/textures"
base=https://raw.githubusercontent.com/Mojang/bedrock-samples/8f675ac1018d3c170a8cc1027421275c7867ad2b/resource_pack/textures/blocks
for f in grass_top.png grass_side.tga grass_side_snowed.png dirt.png stone.png sand.png snow.png leaves_oak.tga \
    coarse_dirt.png mud.png moss_block.png gravel.png clay.png red_sand.png \
    dirt_podzol_top.png dirt_podzol_side.png mycelium_top.png mycelium_side.png \
    sandstone_top.png sandstone_normal.png red_sandstone_top.png red_sandstone_normal.png \
    cobblestone.png cobblestone_mossy.png stone_andesite.png stone_diorite.png stone_granite.png \
    deepslate/deepslate.png tuff.png calcite.png dripstone_block.png basalt_side.png \
    hardened_clay.png hardened_clay_stained_{white,orange,yellow,brown,red,silver}.png \
    ice.png ice_packed.png blue_ice.png \
    leaves_{spruce,birch,jungle,acacia,big_oak}.tga mangrove_leaves.tga pale_oak_leaves.tga \
    cherry_leaves.png azalea_leaves.png \
    log_{oak,spruce,birch,jungle,acacia,big_oak} {mangrove,cherry,pale_oak}_log_side \
    planks_{oak,spruce,birch,jungle,acacia,big_oak} {mangrove,cherry,pale_oak}_planks; do
    if [[ $f == *.* ]]; then
        curl -fsSL "$base/$f" -o "$out/$(basename "$f")"
    else
        # logs and planks are png or tga; a failed download writes no file
        curl -fsSL "$base/$f.png" -o "$out/$f.png" 2>/dev/null || curl -fsSL "$base/$f.tga" -o "$out/$f.tga"
    fi
done
