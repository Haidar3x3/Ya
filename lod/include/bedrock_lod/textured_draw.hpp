#pragma once
// Experimental: draws the LOD quads with OpenGL and block textures, right after the game's
// first terrain draw of a frame, so the game's own depth buffer applies. Android only.
// The way the game's draws are recognised follows IsoScreenshots (MIT), third_party/isoscreenshots.
#include "bedrock_lod/lod_renderer.hpp"

#include <cstdint>
#include <string>

namespace bedrock_lod::textured {

/// Puts the draw hooks in or takes them out. Returns false when the game cannot be followed.
bool setEnabled(bool on);
/// Folder holding the shipped block textures and the custom/ overrides.
void setTextureDir(const std::string& dir);

/// Call once per world frame. True when textured drawing works right now; the caller then
/// renders with captureFns() and calls publish().
bool beginFrame(const std::string& worldDir, const std::string& packs, double cameraX, double cameraY, double cameraZ);

/// Stand-ins for the game's tessellator that only collect the quads.
const TessellatorFns& captureFns();
void publish();
/// Per-chunk LOD opacity (ChunkFader::texels), read by the next draws.
void setFade(const uint8_t* texels);
/// Keeps drawing the last published quads this frame.
void keepAlive();
/// True when the draw can follow the camera, so published quads may be reused.
bool canReuse();

/// Lines to be written to the diagnostics log (empty when there is nothing new).
std::string takeLog();

} // namespace bedrock_lod::textured
