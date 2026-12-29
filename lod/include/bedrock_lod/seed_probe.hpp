#pragma once

// Finds the world seed the game client holds in memory. In a local world the seed is known from
// level.dat, so we learn which pointer path from the player leads to it; on a Realm or server the
// same path gives the seed the server sent. All reads go through /proc/self/mem, so a bad pointer
// is an error and never a crash.

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace bedrock_lod::seedprobe {

/// Offsets to follow from the root: all but the last are pointers, the last holds the seed.
using Path = std::vector<uint32_t>;

std::vector<Path> find(uintptr_t root, int64_t seed, size_t maxPaths = 24);
/// The value most paths agree on. Zero and -1 (hidden seed) are ignored.
std::optional<int64_t> read(uintptr_t root, const std::vector<Path>& paths);

bool save(const std::string& file, const std::vector<Path>& paths);
std::vector<Path> load(const std::string& file);

} // namespace bedrock_lod::seedprobe
