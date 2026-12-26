#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include "bedrock_lod/lod_data.hpp"

namespace bedrock_lod {

// Reads explored Overworld chunks from a Bedrock world's LevelDB folder (read-only).
// Calls `emit` with one LOD0 section per saved chunk inside the radius, nearest first.
// Returns the number of sections emitted.
size_t readSavedChunks(const std::string& dbDir, int centerChunkX, int centerChunkZ, int radiusChunks,
                       const std::function<void(std::shared_ptr<LodSectionData>)>& emit,
                       const std::atomic<bool>& cancel);

} // namespace bedrock_lod
