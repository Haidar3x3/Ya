#pragma once

#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include "bedrock_lod/types.hpp"
#include "bedrock_lod/lod_data.hpp"

namespace bedrock_lod {

/// Binary codec v1 for persisting LOD sections to disk (.blod files) on Android internal storage.
/// Uses compact RLE + little-endian framing + FNV-1a 32-bit integrity checksum.
namespace lod_codec {
    constexpr uint32_t kMagic = 0x444F4C42u; // 'BLOD'
    constexpr uint16_t kVersion = 3;

    uint32_t fnv1a32(const uint8_t* data, size_t size) noexcept;
    std::vector<uint8_t> encodeSection(const LodSectionData& section);
    bool decodeSection(const uint8_t* bytes, size_t size, LodSectionData& outSection);
}

/// Thread-safe, memory-budgeted LRU cache storing LodSectionData instances.
/// Automatically evicts least-recently-used sections when memory exceeds maxBytes.
class ChunkCache {
public:
    explicit ChunkCache(size_t maxBytes = 96ULL * 1024 * 1024);

    void setMaxBytes(size_t maxBytes);
    void enableDisk(bool enabled);
    void setDiskCacheDir(const std::string& dir, bool enabled);

    /// Inserts or replaces section data, bumping its revision and propagating parent dirty flags.
    void put(std::shared_ptr<LodSectionData> section, bool persistToDisk = false);

    /// Retrieves a section (and optionally loads from disk cache on miss).
    std::shared_ptr<const LodSectionData> get(const SectionPos& pos, bool allowDiskLoad = false);

    bool contains(const SectionPos& pos) const;
    bool revisionIfCached(const SectionPos& pos, uint64_t& outRevision) const;
    void remove(const SectionPos& pos);
    void clear();

    size_t size() const;
    size_t memoryBytes() const;
    size_t maxBytes() const;
    uint64_t hitCount() const;
    uint64_t missCount() const;
    uint64_t evictionCount() const;

private:
    struct Entry {
        std::shared_ptr<LodSectionData> data;
        size_t bytes{0};
        std::list<SectionPos>::iterator lruIt;
    };

    void evictIfNeededLocked();
    std::string diskPathFor(const SectionPos& pos) const;
    bool saveToDisk(const LodSectionData& section) const;
    std::shared_ptr<LodSectionData> loadFromDisk(const SectionPos& pos) const;

    mutable std::mutex mMutex;
    std::list<SectionPos> mLru; // front = most recently used, back = least recently used
    std::unordered_map<SectionPos, Entry, SectionPosHash> mEntries;
    size_t mMaxBytes;
    size_t mCurrentBytes{0};
    uint64_t mHits{0};
    uint64_t mMisses{0};
    uint64_t mEvictions{0};
    std::string mDiskDir;
    bool mDiskEnabled{false};
};

} // namespace bedrock_lod
