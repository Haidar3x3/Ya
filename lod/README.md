# BedrockLOD v1.9.0 — Mobile Terrain LOD Native Mod for LeviLauncher

A compiled **ARM64 (`arm64-v8a`) native `.so` / `.levipack` mod** bringing multi-ring Level-of-Detail (LOD 0–4) distant terrain rendering to **Minecraft Bedrock Edition on Android** via **LeviLauncher / PreLoader**.

## What Changed in v1.9.0

1. **Fixes Farther Chunks Getting Higher Detail First**:
   - Reverses live chunk capture in `sampleNearbyChunks` from outward-in (`r = maxR -> 0`) to **nearest-first (`r = 0 -> maxR`)** and bumps default `chunkCaptureBudgetPerTick` from `3` to `5`.
   - Adds strict radial ring-tier priority (`lodLevel * 1e8 + dist²`) to `LodManager`'s job queue, re-keys queued priorities when moving, and drains completed meshes **nearest-first** instead of FIFO so `100%` of the nearest `LOD0` radius fills in before distant rings.
2. **Fills Loaded-But-Blank Chunks Automatically**:
   - Adds `fillBlankLoadedChunks` (default `true`, toggleable in ModMenu): instead of CPU-culling chunks merely because `BlockSource::getChunk()` returned non-null, `LodRenderer` submits them with a deeper hardware depth offset (`-0.28f` opaque / `-0.35f` water + `2×` camera-ray push capped at `0.85f` blocks). Real rendered chunks strictly win the hardware depth test, while loaded-but-blank sky holes are filled seamlessly with `LOD0` terrain.

## What Changed in v1.8.0

1. **Fixes Coarse Blocky Blobs Near Real Chunks**:
   - Stops `LodManager::submitSourceSection` from enqueueing inactive coarse `LOD1..LOD4` parent meshes on top of active `LOD0` chunks near the player (only invalidates cache entries; builds parents strictly when active in the quadtree).
   - Background workers now verify both `epoch` and active quadtree membership before meshing and before publishing, and `resetGeneratedSections()` purges queued/completed jobs and evicts stale sections.
   - `LodRenderer` enforces strict quadtree disjointness (`evictOverlappingSections`) on every insert so an ancestor and descendant can never overlap in `mGpuSections`.
   - Expands the `LOD0` (1x1) halo past real rendered chunks to at least 5 chunks (`80` blocks).
2. **Seamless Connection Across Empty/Unrendered Chunks**:
   - Removes the `innerCull = 0.65 * vanillaRenderDistance` void so empty placeholder chunks inside vanilla render distance seamlessly render as `1x1` `LOD0` until Bedrock populates them, while genuinely loaded chunks stay masked out in O(1) via `LoadedChunkGrid`.
   - Expands terrain verification Y probes (`-32..160`) so tall mountains and deep deepslate chunks aren't misclassified as empty.
3. **Eliminates Remaining Z-Fighting**:
   - Adds a camera-ray radial vertex push in `renderViaTessellator` that separates vertical chunk-border cliffs AND horizontal tops behind coplanar vanilla geometry while keeping adjacent LOD seams 100% watertight.
   - Fixes the `std::sort` quad comparator to a guaranteed strict weak ordering (eliminates undefined draw-order flipping).

## What Changed in v1.7.0

1. **Anti-Z-Fighting Depth Bias & Sub-Rect Clipping**:
   - Adds configurable distance-scaled downward depth bias (`lodDepthBias`, default `0.09f`), `waterLevelInset` (`0.125f`), and `skirtInsetBlocks` (`0.10f`).
   - Exact chunk-boundary sub-rect clipping splits multi-chunk greedy top quads around loaded vanilla chunks instead of letting distant quads overlap or vanish completely.
   - Deterministic back-to-front draw tie-breaking (`skirts < vertical walls < top faces`) and strict opaque `alpha = 1.0f` for RenderDragon `SelectionBoxMaterial (0x1090)`.
2. **Real Terrain Matching & Border Stitching**:
   - Re-tunes `WorldGenLod` relief noise to match Minecraft 1.21's true Cubiomes `NP_DEPTH` macro-elevation spline without exaggerated synthetic spikes.
   - Records real-chunk anchor offsets (`RealBorderAnchor`, max 192 FIFO) and smoothly IDW-blends unvisited terrain near captured chunks (`enableBorderStitching`).
3. **Eliminates Blank/Empty Chunk Holes**:
   - Probes loaded chunks for real terrain (`strictChunkSolidCheck`, 5-column sparse probe requiring >= 2 non-air hits) before allowing them to mask distant LOD.
   - Caches verified air pointer instead of trusting `{0, 32767, 0}`, clamps chunk scans to active fog distance, and retries empty/unpopulated chunks after `emptyChunkRetryTicks` (default `40` ticks).
4. **Richer Terrain Details & Faster Cliff Meshing**:
   - 1D vertical greedy meshing (`enableVerticalGreedyMeshing`) merges cliff walls and skirts.
   - 60+ block families with material cliff flags (`kDataFlagGrassSide`, `kDataFlagFoliage`, `kDataFlagSandCliff`, `kDataFlagSnowCliff`), elevation strata, grass/dirt collars, tree crowns out to `LOD3`, and step-2 color quantization at `LOD0–LOD1`.
5. **Fixes Missing LeviLauncher In-Game Options Menu**:
   - Fixes the `ModMenuBridge` rejection caused by hardcoded `.modId("bedrock_lod")` mismatching `CurrentOwnerModId()`. Resolves the owning mod ID dynamically via `ll::mod::NativeMod::current()->getId()` with fallback retry.
   - Dynamically `dlsym`-resolves `pl::modmenu::setConfigSchemaJson` to publish a categorized ModMenu V2 settings schema without introducing a hard link dependency on newer `libpreloader.so` builds.
