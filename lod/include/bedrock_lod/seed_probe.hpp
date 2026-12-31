#pragma once

// Finds the world seed (and name) the game client holds in memory.
//  1. In a local world both are known from level.dat, so we learn which pointer paths lead to them.
//     On a Realm or server the same paths give what the server sent.
//  2. Without learnt paths, guess() looks inside the Level and LevelData objects, identified by their
//     C++ type names (the method of the MapDownloader mod).
// All reads go through a pipe, so a bad pointer is an error and never a crash.

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace bedrock_lod::seedprobe {

/// Offsets to follow: all but the last are pointers, the last holds the value.
struct Path {
    bool fromLevel{false}; ///< starts at the Level object, otherwise at the local player
    std::vector<uint32_t> offsets;
};

/// Address ranges of the game library.
struct Image {
    std::vector<std::pair<uintptr_t, uintptr_t>> all, code;
    bool contains(uintptr_t p) const noexcept;
    bool isCode(uintptr_t p) const noexcept;
    static Image game(); ///< libminecraftpe.so, from /proc/self/maps
};

/// The Level object the player points to, or 0. `typeName` receives its C++ type name.
uintptr_t findLevel(uintptr_t player, const Image& image, std::string* typeName = nullptr);

std::vector<Path> find(uintptr_t player, uintptr_t level, int64_t seed, size_t maxPaths = 24);
/// Paths to a std::string equal to `text`.
std::vector<Path> findText(uintptr_t player, uintptr_t level, const std::string& text, size_t maxPaths = 12);

/// The value most paths agree on. Zero and -1 (hidden seed) are ignored.
std::optional<int64_t> read(uintptr_t player, uintptr_t level, const std::vector<Path>& paths);
std::optional<std::string> readText(uintptr_t player, uintptr_t level, const std::vector<Path>& paths);

/// A seed read from the Level's simple getters and the LevelData fields.
std::optional<int64_t> guess(uintptr_t level, const Image& image);

bool save(const std::string& file, const std::vector<Path>& paths);
std::vector<Path> load(const std::string& file);

} // namespace bedrock_lod::seedprobe
