#include "bedrock_lod/chunk_cache.hpp"

#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace bedrock_lod {

namespace lod_codec {

uint32_t fnv1a32(const uint8_t* data, size_t size) noexcept {
    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < size; ++i) {
        hash ^= static_cast<uint32_t>(data[i]);
        hash *= 16777619u;
    }
    return hash;
}

namespace {
void appendU8(std::vector<uint8_t>& out, uint8_t v) { out.push_back(v); }
void appendU16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
}
void appendU32(std::vector<uint8_t>& out, uint32_t v) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
}
void appendU64(std::vector<uint8_t>& out, uint64_t v) {
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
}
bool readU8(const uint8_t* p, size_t size, size_t& off, uint8_t& out) {
    if (off + 1 > size) return false;
    out = p[off++];
    return true;
}
bool readU16(const uint8_t* p, size_t size, size_t& off, uint16_t& out) {
    if (off + 2 > size) return false;
    out = static_cast<uint16_t>(p[off]) | (static_cast<uint16_t>(p[off + 1]) << 8);
    off += 2;
    return true;
}
bool readU32(const uint8_t* p, size_t size, size_t& off, uint32_t& out) {
    if (off + 4 > size) return false;
    out = static_cast<uint32_t>(p[off])
        | (static_cast<uint32_t>(p[off + 1]) << 8)
        | (static_cast<uint32_t>(p[off + 2]) << 16)
        | (static_cast<uint32_t>(p[off + 3]) << 24);
    off += 4;
    return true;
}
bool readU64(const uint8_t* p, size_t size, size_t& off, uint64_t& out) {
    if (off + 8 > size) return false;
    out = 0;
    for (int i = 0; i < 8; ++i) out |= (static_cast<uint64_t>(p[off + i]) << (i * 8));
    off += 8;
    return true;
}
} // namespace

std::vector<uint8_t> encodeSection(const LodSectionData& section) {
    std::vector<uint8_t> buf;
    buf.reserve(4096);
    appendU32(buf, kMagic);
    appendU16(buf, kVersion);
    appendU8(buf, static_cast<uint8_t>(section.pos.level));
    appendU8(buf, section.hasWater ? 1u : 0u);
    appendU32(buf, static_cast<uint32_t>(section.pos.x));
    appendU32(buf, static_cast<uint32_t>(section.pos.z));
    appendU64(buf, section.revision);

    // Reserve checksum slot (offset 24..28)
    const size_t checksumPos = buf.size();
    appendU32(buf, 0u);

    const size_t payloadStart = buf.size();
    // Run-length encode column span counts (zero-span empty runs shrink drastically in air/void).
    uint32_t idx = 0;
    const uint32_t totalCols = static_cast<uint32_t>(section.columns.size());
    while (idx < totalCols) {
        const auto count = static_cast<uint16_t>(std::min<size_t>(section.columns[idx].spans.size(), 65535u));
        if (count == 0) {
            uint32_t run = 1;
            while (idx + run < totalCols && run < 255u && section.columns[idx + run].spans.empty()) {
                ++run;
            }
            appendU8(buf, 0x00u); // Empty-run marker
            appendU8(buf, static_cast<uint8_t>(run));
            idx += run;
        } else {
            appendU8(buf, 0x01u); // Non-empty column marker
            appendU16(buf, count);
            appendU16(buf, section.columns[idx].groundTex);
            appendU16(buf, section.columns[idx].leafTex);
            appendU16(buf, section.columns[idx].decorTex);
            for (uint16_t s = 0; s < count; ++s) {
                appendU64(buf, section.columns[idx].spans[s].packed);
            }
            ++idx;
        }
    }

    const uint32_t checksum = fnv1a32(buf.data() + payloadStart, buf.size() - payloadStart);
    for (int i = 0; i < 4; ++i) {
        buf[checksumPos + i] = static_cast<uint8_t>((checksum >> (i * 8)) & 0xFFu);
    }
    return buf;
}

bool decodeSection(const uint8_t* bytes, size_t size, LodSectionData& outSection) {
    if (!bytes || size < 28) return false;
    size_t off = 0;
    uint32_t magic = 0;
    uint16_t version = 0;
    uint8_t level = 0, flags = 0;
    uint32_t sx = 0, sz = 0, expectedCsum = 0;
    uint64_t rev = 0;

    if (!readU32(bytes, size, off, magic) || magic != kMagic) return false;
    if (!readU16(bytes, size, off, version) || version != kVersion) return false;
    if (!readU8(bytes, size, off, level) || level >= kMaxLodLevels) return false;
    if (!readU8(bytes, size, off, flags)) return false;
    if (!readU32(bytes, size, off, sx)) return false;
    if (!readU32(bytes, size, off, sz)) return false;
    if (!readU64(bytes, size, off, rev)) return false;
    if (!readU32(bytes, size, off, expectedCsum)) return false;

    const uint32_t actualCsum = fnv1a32(bytes + off, size - off);
    if (actualCsum != expectedCsum) return false;

    LodSectionData decoded;
    decoded.pos = {static_cast<LodLevel>(level), static_cast<int32_t>(sx), static_cast<int32_t>(sz)};
    decoded.hasWater = (flags & 1u) != 0;
    decoded.revision = rev;

    size_t colIdx = 0;
    const size_t totalCols = decoded.columns.size();
    while (colIdx < totalCols) {
        uint8_t tag = 0;
        if (!readU8(bytes, size, off, tag)) return false;
        if (tag == 0x00u) {
            uint8_t run = 0;
            if (!readU8(bytes, size, off, run) || run == 0 || colIdx + run > totalCols) return false;
            colIdx += run;
        } else if (tag == 0x01u) {
            uint16_t count = 0;
            if (!readU16(bytes, size, off, count) || count > 4096u) return false;
            if (!readU16(bytes, size, off, decoded.columns[colIdx].groundTex) ||
                !readU16(bytes, size, off, decoded.columns[colIdx].leafTex) ||
                !readU16(bytes, size, off, decoded.columns[colIdx].decorTex)) return false;
            auto& spans = decoded.columns[colIdx].spans;
            spans.reserve(count);
            for (uint16_t s = 0; s < count; ++s) {
                uint64_t packed = 0;
                if (!readU64(bytes, size, off, packed)) return false;
                spans.push_back({packed});
            }
            ++colIdx;
        } else {
            return false;
        }
    }

    if (off != size) return false;
    decoded.recomputeBounds();
    outSection = std::move(decoded);
    return true;
}

} // namespace lod_codec

ChunkCache::ChunkCache(size_t maxBytes) : mMaxBytes(maxBytes) {}

void ChunkCache::setMaxBytes(size_t maxBytes) {
    std::lock_guard<std::mutex> lock(mMutex);
    mMaxBytes = maxBytes;
    evictIfNeededLocked();
}

void ChunkCache::setDiskCacheDir(const std::string& dir, bool enabled) {
    std::lock_guard<std::mutex> lock(mMutex);
    mDiskDir = dir;
    mDiskEnabled = enabled && !dir.empty();
    if (mDiskEnabled) {
        std::error_code ec;
        std::filesystem::create_directories(mDiskDir, ec);
    }
}

void ChunkCache::enableDisk(bool enabled) {
    std::lock_guard<std::mutex> lock(mMutex);
    mDiskEnabled = enabled && !mDiskDir.empty();
}

void ChunkCache::put(std::shared_ptr<LodSectionData> section, bool persistToDisk) {
    if (!section) return;
    const SectionPos key = section->pos;
    const size_t bytes = section->estimateMemoryBytes();
    bool writeDisk = false;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        auto it = mEntries.find(key);
        if (it != mEntries.end()) {
            mCurrentBytes -= it->second.bytes;
            mLru.erase(it->second.lruIt);
            mEntries.erase(it);
        }
        mLru.push_front(key);
        mEntries.emplace(key, Entry{section, bytes, mLru.begin()});
        mCurrentBytes += bytes;
        evictIfNeededLocked();
        writeDisk = persistToDisk && mDiskEnabled;
    }
    if (writeDisk) {
        saveToDisk(*section);
    }
}

std::shared_ptr<const LodSectionData> ChunkCache::get(const SectionPos& pos, bool allowDiskLoad) {
    bool shouldLoadDisk = false;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        auto it = mEntries.find(pos);
        if (it != mEntries.end()) {
            ++mHits;
            mLru.splice(mLru.begin(), mLru, it->second.lruIt);
            return it->second.data;
        }
        ++mMisses;
        shouldLoadDisk = allowDiskLoad && mDiskEnabled;
    }

    if (shouldLoadDisk) {
        auto loaded = loadFromDisk(pos);
        if (loaded) {
            put(loaded, false);
            return loaded;
        }
    }
    return nullptr;
}

bool ChunkCache::contains(const SectionPos& pos) const {
    std::lock_guard<std::mutex> lock(mMutex);
    return mEntries.find(pos) != mEntries.end();
}

bool ChunkCache::revisionIfCached(const SectionPos& pos, uint64_t& outRevision) const {
    std::lock_guard<std::mutex> lock(mMutex);
    auto it = mEntries.find(pos);
    if (it == mEntries.end() || !it->second.data) return false;
    outRevision = it->second.data->revision;
    return true;
}

void ChunkCache::remove(const SectionPos& pos) {
    std::lock_guard<std::mutex> lock(mMutex);
    auto it = mEntries.find(pos);
    if (it != mEntries.end()) {
        mCurrentBytes -= it->second.bytes;
        mLru.erase(it->second.lruIt);
        mEntries.erase(it);
    }
}

void ChunkCache::clear() {
    std::lock_guard<std::mutex> lock(mMutex);
    mEntries.clear();
    mLru.clear();
    mCurrentBytes = 0;
}

size_t ChunkCache::size() const {
    std::lock_guard<std::mutex> lock(mMutex);
    return mEntries.size();
}

size_t ChunkCache::memoryBytes() const {
    std::lock_guard<std::mutex> lock(mMutex);
    return mCurrentBytes;
}

size_t ChunkCache::maxBytes() const {
    std::lock_guard<std::mutex> lock(mMutex);
    return mMaxBytes;
}

uint64_t ChunkCache::hitCount() const {
    std::lock_guard<std::mutex> lock(mMutex);
    return mHits;
}

uint64_t ChunkCache::missCount() const {
    std::lock_guard<std::mutex> lock(mMutex);
    return mMisses;
}

uint64_t ChunkCache::evictionCount() const {
    std::lock_guard<std::mutex> lock(mMutex);
    return mEvictions;
}

void ChunkCache::evictIfNeededLocked() {
    while (mCurrentBytes > mMaxBytes && !mLru.empty()) {
        const SectionPos victim = mLru.back();
        mLru.pop_back();
        auto it = mEntries.find(victim);
        if (it != mEntries.end()) {
            mCurrentBytes -= it->second.bytes;
            mEntries.erase(it);
            ++mEvictions;
        }
    }
}

std::string ChunkCache::diskPathFor(const SectionPos& pos) const {
    std::ostringstream ss;
    std::lock_guard<std::mutex> lock(mMutex);  // the folder changes with the world
    ss << mDiskDir << "/L" << static_cast<int>(pos.level)
       << "_x" << pos.x << "_z" << pos.z << ".blod";
    return ss.str();
}

bool ChunkCache::saveToDisk(const LodSectionData& section) const {
    const auto bytes = lod_codec::encodeSection(section);
    std::ofstream out(diskPathFor(section.pos), std::ios::binary | std::ios::trunc);
    if (!out.is_open()) return false;
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    return out.good();
}

std::shared_ptr<LodSectionData> ChunkCache::loadFromDisk(const SectionPos& pos) const {
    std::ifstream in(diskPathFor(pos), std::ios::binary);
    if (!in.is_open()) return nullptr;
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    auto section = std::make_shared<LodSectionData>();
    if (!lod_codec::decodeSection(bytes.data(), bytes.size(), *section)) {
        return nullptr;
    }
    return section;
}

} // namespace bedrock_lod
