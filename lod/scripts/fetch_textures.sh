#!/usr/bin/env bash
# Downloads every vanilla block texture listed in texture_list.txt from Mojang's samples.
set -euo pipefail
dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
out="$dir/../config/textures"
base=https://raw.githubusercontent.com/Mojang/bedrock-samples/8f675ac1018d3c170a8cc1027421275c7867ad2b/resource_pack/textures/blocks
# Block-table textures, plus the hand-picked ones the fixed layers use.
{ cat "$dir/texture_list.txt"; printf '%s\n' grass_side.tga grass_side_snowed.png; } | sort -u |
    xargs -P 16 -I{} sh -c 'curl -fsSL --retry 3 "$1/$2" -o "$3/$(basename "$2")"' _ "$base" {} "$out"
