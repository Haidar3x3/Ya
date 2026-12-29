#pragma once
// Which block textures the textured LOD uses, how a quad picks one, and how they are prepared.
#include <cstdint>
#include <string>
#include <vector>

namespace bedrock_lod::tex {

constexpr int kSize = 32;  // every layer is kSize x kSize

enum Layer : uint8_t { Flat = 0, Grass, Dirt, Stone, Sand, Snow, Leaves, Log, kLayers };

/// Picks a texture from a quad's own colour. face: 1 = top, 0 = bottom, 2..5 = sides.
Layer layerFor(int r, int g, int b, int face, bool water) noexcept;

/// Builds all layers as brightness detail around 0.5, so the quad's colour is kept:
/// final = colour * texel * 2. Sources: active packs, then the game's APK, then plain noise.
std::vector<uint8_t> buildLayers(const std::string& worldDir, const std::string& launcherFiles,
                                 std::string& report);

/// Reads one file out of a zip / APK. Exposed for tests.
bool readZipEntry(const std::string& zip, const std::string& name, std::vector<uint8_t>& out,
                  const std::string& mustContain = "");

/// One-line summary of what a zip holds, for the log when textures are not found.
std::string describeZip(const std::string& zip);

} // namespace bedrock_lod::tex
