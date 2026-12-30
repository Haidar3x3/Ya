#!/usr/bin/env bash
# Downloads the default block textures from Mojang's samples into config/textures.
set -euo pipefail
out="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/config/textures"
base=https://raw.githubusercontent.com/Mojang/bedrock-samples/8f675ac1018d3c170a8cc1027421275c7867ad2b/resource_pack/textures/blocks
for f in grass_top.png grass_side.tga grass_side_snowed.png dirt.png stone.png sand.png snow.png leaves_oak.tga; do
    curl -fsSL "$base/$f" -o "$out/$f"
done
