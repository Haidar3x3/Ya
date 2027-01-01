#include "bedrock_lod/lod_manager.hpp"
#include "bedrock_lod/platform_android.hpp"

#include <cctype>
#include <algorithm>
#include <cmath>
#include <filesystem>

#if defined(__ANDROID__)
#include <sys/resource.h>
#endif

namespace bedrock_lod {

LodManager::LodManager(const LodConfig& config)
    : mConfig(config)
    , mCache(static_cast<size_t>(std::max(16, config.maxCacheMemoryMB)) * 1024ULL * 1024ULL)
{}

LodManager::~LodManager() {
    stop();
}

void LodManager::start() {
    if (mRunning.exchange(true)) return;

    int threadCount = 2;
    {
        std::lock_guard<std::mutex> lock(mConfigMutex);
        threadCount = (mConfig.workerThreads <= 0)
            ? platform::recommendedWorkerThreads()
            : std::clamp(mConfig.workerThreads, 1, 8);
    }

    mWorkers.reserve(static_cast<size_t>(threadCount));
    for (int i = 0; i < threadCount; ++i) {
        mWorkers.emplace_back([this]() { workerLoop(); });
    }
    platform::log(platform::LogLevel::Info, "LodManager started with %d background workers", threadCount);
}

void LodManager::stop() {
    if (!mRunning.exchange(false)) return;
    mQueueCv.notify_all();
    for (auto& t : mWorkers) {
        if (t.joinable()) t.join();
    }
    mWorkers.clear();
}

void LodManager::updateConfig(const LodConfig& config) {
    {
        std::lock_guard<std::mutex> lock(mConfigMutex);
        mConfig = config;
    }
    mCache.setMaxBytes(static_cast<size_t>(std::max(16, config.maxCacheMemoryMB)) * 1024ULL * 1024ULL);
}

void LodManager::setDataDir(const std::string& dataDir) {
    bool enableDisk = false;
    {
        std::lock_guard<std::mutex> lock(mConfigMutex);
        enableDisk = mConfig.enableDiskCache;
    }
    if (!dataDir.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(dataDir + "/lod_cache", ec);
        mCacheRoot = dataDir + "/lod_cache";
        mCache.setDiskCacheDir(mCacheRoot, enableDisk);
    }
}

void LodManager::setMeshReadyCallback(MeshReadyCallback cb) {
    std::lock_guard<std::mutex> lock(mCompletedMutex);
    mOnMeshReady = std::move(cb);
}

void LodManager::setSectionEvictCallback(SectionEvictCallback cb) {
    std::lock_guard<std::mutex> lock(mActiveMutex);
    mOnSectionEvict = std::move(cb);
}

void LodManager::submitSourceSection(std::shared_ptr<LodSectionData> section) {
    if (!section) return;
    bool persist = false;
    Vec3d cam{};
    {
        std::lock_guard<std::mutex> lock(mConfigMutex);
        persist = mConfig.enableDiskCache;
    }
    {
        std::lock_guard<std::mutex> lock(mActiveMutex);
        cam = mLastCameraPos;
    }

    // Real captured chunks always take priority over seed-generated sections.
    if (auto existing = mCache.get(section->pos, false)) {
        section->revision = existing->revision + 1;
    }
    section->isGenerated = false;
    mWorldGen.tintCapturedSection(*section);
    mWorldGen.recordRealAnchor(*section);
    const SectionPos pos = section->pos;
    const uint64_t rev = section->revision;
    mCache.put(section, persist);

    auto dist2For = [&](const SectionPos& p) {
        const double dx = p.worldCenterX() - cam.x;
        const double dz = p.worldCenterZ() - cam.z;
        return dx * dx + dz * dz;
    };

    const uint64_t epoch = mWorldGenEpoch.load(std::memory_order_relaxed);
    std::vector<SectionPos> toRebuild;
    toRebuild.reserve(9);
    {
        std::lock_guard<std::mutex> aLock(mActiveMutex);
        cam = mLastCameraPos;
        auto markRebuild = [&](const SectionPos& target) {
            mBuiltRevisions.erase(target);
            if (isActiveLocked(target)) {
                toRebuild.push_back(target);
            }
        };
        markRebuild(pos);
        const std::array<SectionPos, 4> neighbors = {{
            {pos.level, pos.x,     pos.z - 1},
            {pos.level, pos.x,     pos.z + 1},
            {pos.level, pos.x - 1, pos.z    },
            {pos.level, pos.x + 1, pos.z    }
        }};
        for (const auto& nb : neighbors) {
            markRebuild(nb);
        }
        // Invalidate coarse ancestor cache entries immediately, and queue active ones.
        SectionPos cur = pos;
        while (static_cast<int>(cur.level) + 1 < kMaxLodLevels) {
            auto floorDiv2 = [](int32_t v) -> int32_t {
                return (v >= 0) ? (v / 2) : ((v - 1) / 2);
            };
            SectionPos parent{
                static_cast<LodLevel>(static_cast<int>(cur.level) + 1),
                floorDiv2(cur.x),
                floorDiv2(cur.z)
            };
            mCache.remove(parent);
            markRebuild(parent);
            cur = parent;
        }
    }

    if (toRebuild.empty()) {
        return;
    }

    std::lock_guard<std::mutex> qLock(mQueueMutex);
    for (const auto& target : toRebuild) {
        uint64_t targetRev = (epoch << 32) | 1ULL;
        if (target == pos) {
            targetRev = rev;
        } else {
            mCache.revisionIfCached(target, targetRev);
        }
        enqueueJobLocked(target, dist2For(target), targetRev, epoch);
    }
    mQueueCv.notify_all();
}

void LodManager::propagateParentsLocked(const SectionPos& childPos, const Vec3d& cameraPos, uint64_t epoch) {
    // Kept for internal callers; assumes mQueueMutex is held and caller validates activity.
    SectionPos cur = childPos;
    while (static_cast<int>(cur.level) + 1 < kMaxLodLevels) {
        auto floorDiv2 = [](int32_t v) -> int32_t {
            return (v >= 0) ? (v / 2) : ((v - 1) / 2);
        };
        SectionPos parent{
            static_cast<LodLevel>(static_cast<int>(cur.level) + 1),
            floorDiv2(cur.x),
            floorDiv2(cur.z)
        };
        mCache.remove(parent);
        bool active = false;
        {
            std::lock_guard<std::mutex> aLock(mActiveMutex);
            active = isActiveLocked(parent);
        }
        if (active) {
            const double dx = parent.worldCenterX() - cameraPos.x;
            const double dz = parent.worldCenterZ() - cameraPos.z;
            enqueueJobLocked(parent, dx * dx + dz * dz, (epoch << 32) | 1ULL, epoch);
        }
        cur = parent;
    }
}

bool LodManager::useCacheFolder(const std::string& folder) {
    if (folder == mCacheFolder) return false;
    bool wanted = false;
    {
        std::lock_guard<std::mutex> lock(mConfigMutex);
        wanted = mConfig.enableDiskCache;
    }
    mCacheFolder = folder;
    const bool on = wanted && !folder.empty() && !mCacheRoot.empty();
    mCache.setDiskCacheDir(on ? mCacheRoot + "/" + folder : std::string{}, on);
    mCache.clear();
    resetGeneratedSections();
    return true;
}

std::string LodManager::cacheFolderName(const std::string& worldName, int64_t seed) {
    std::string name;
    for (size_t i = 0; i < worldName.size() && name.size() < 40; ++i) {
        const auto c = static_cast<unsigned char>(worldName[i]);
        if (c == 0xC2 && i + 2 < worldName.size() && static_cast<unsigned char>(worldName[i + 1]) == 0xA7) {
            i += 2;  // Minecraft colour code
        } else if (c >= 0x80 || std::isalnum(c) || c == '-' || c == '_') {
            name += static_cast<char>(c);
        } else if (c == ' ' && !name.empty() && name.back() != '_') {
            name += '_';
        }
    }
    return (name.empty() ? std::string("world") : name) + "_seed" + std::to_string(seed);
}

void LodManager::setWorldSeed(int64_t seed, int32_t generatorType) {
    mWorldGen.setSeed(seed, generatorType);
    resetGeneratedSections();
    platform::log(platform::LogLevel::Info,
                  "LodManager distant worldgen seed set to %lld (generator=%d)",
                  static_cast<long long>(seed), static_cast<int>(generatorType));
}

int64_t LodManager::worldSeed() const noexcept {
    return mWorldGen.seed();
}

void LodManager::resetGeneratedSections() {
    mWorldGenEpoch.fetch_add(1, std::memory_order_relaxed);
    mWorldGen.clearRealAnchors();

    {
        std::lock_guard<std::mutex> qLock(mQueueMutex);
        std::priority_queue<BuildJob> empty;
        mJobQueue.swap(empty);
        mQueuedRevs.clear();
    }
    {
        std::lock_guard<std::mutex> cLock(mCompletedMutex);
        mCompletedQueue.clear();
    }

    std::vector<SectionPos> evicted;
    SectionEvictCallback evictCb;
    {
        std::lock_guard<std::mutex> aLock(mActiveMutex);
        evicted.swap(mActiveSections);
        mActiveSet.clear();
        mBuiltRevisions.clear();
        mSplitStates.clear();
        evictCb = mOnSectionEvict;
    }
    if (evictCb) {
        for (const auto& p : evicted) {
            evictCb(p);
        }
    }
}

LodLevel LodManager::selectLodLevel(double horizontalDist, LodLevel previousLevel, bool hasPrevious) const noexcept {
    LodConfig cfg;
    {
        std::lock_guard<std::mutex> lock(mConfigMutex);
        cfg = mConfig;
    }
    const double scale = mQualityScale.load(std::memory_order_relaxed);
    const std::array<double, 4> thresholds = {
        cfg.lod0MaxDistance * scale,
        cfg.lod1MaxDistance * scale,
        cfg.lod2MaxDistance * scale,
        cfg.lod3MaxDistance * scale
    };

    const double h = cfg.transitionHysteresis;
    int chosen = 4;
    for (int i = 0; i < 4; ++i) {
        double edge = thresholds[i];
        if (hasPrevious) {
            const int prevIdx = static_cast<int>(previousLevel);
            if (prevIdx == i) edge *= (1.0 + h);       // Stay higher detail slightly longer
            else if (prevIdx == i + 1) edge *= (1.0 - h); // Wait before upgrading back
        }
        if (horizontalDist <= edge) {
            chosen = i;
            break;
        }
    }
    return static_cast<LodLevel>(chosen);
}

void LodManager::update(const Vec3d& cameraPos, float vanillaRenderDistanceBlocks, float lastFrameMs) {
    LodConfig cfg;
    {
        std::lock_guard<std::mutex> lock(mConfigMutex);
        cfg = mConfig;
    }

    // Dynamic quality scaling to protect mobile thermals & 60 FPS target.
    if (cfg.dynamicQualityScaling && lastFrameMs > 0.1f) {
        double q = mQualityScale.load(std::memory_order_relaxed);
        if (lastFrameMs > cfg.targetFrameMs * 1.15f) {
            q = std::max(0.50, q - 0.03);
        } else if (lastFrameMs < cfg.targetFrameMs * 0.85f) {
            q = std::min(1.00, q + 0.01);
        }
        mQualityScale.store(q, std::memory_order_relaxed);
    }

    const double scale = mQualityScale.load(std::memory_order_relaxed);
    const double maxDist = cfg.lodRenderDistanceBlocks * scale;
    const double vanillaBase = std::max(0.0, static_cast<double>(vanillaRenderDistanceBlocks));
    // Never leave an innerCull void inside vanilla render distance: LodRenderer masks out
    // genuinely loaded real chunks in O(1) while empty/unrendered chunks stay seamlessly filled.
    const double innerCull = 0.0;

    // Each level ends where the user set it, measured past the real chunks. Full detail always
    // reaches 16 blocks past them, so no coarse section ever overlaps real terrain.
    const double full = std::max(16.0, cfg.detailFullBlocks * scale);
    const double medium = std::max(full, cfg.detailMediumBlocks * scale);
    const double low = std::max(medium, cfg.detailLowBlocks * scale);
    const double t0 = std::min(maxDist, vanillaBase + full);
    const double t1 = std::min(maxDist, vanillaBase + medium);
    const double t2 = std::min(maxDist, vanillaBase + low);
    const double t3 = std::min(maxDist, t2 + 256.0);
    const std::array<double, 4> adaptThresh = {t0, t1, t2, t3};
    const double h = static_cast<double>(std::clamp(cfg.transitionHysteresis, 0.0f, 0.35f));

    std::unordered_map<SectionPos, bool, SectionPosHash> prevSplitStates;
    {
        std::lock_guard<std::mutex> aLock(mActiveMutex);
        prevSplitStates = mSplitStates;
    }
    std::unordered_map<SectionPos, bool, SectionPosHash> nextSplitStates;
    nextSplitStates.reserve(prevSplitStates.size() + 64);

    std::vector<SectionPos> desired;
    desired.reserve(512);

    auto aabbHorizDist = [&](const SectionPos& sp) noexcept -> double {
        const double span = static_cast<double>(sectionSpanBlocks(sp.level));
        const double minX = static_cast<double>(sp.worldMinX());
        const double minZ = static_cast<double>(sp.worldMinZ());
        const double cx = std::clamp(cameraPos.x, minX, minX + span);
        const double cz = std::clamp(cameraPos.z, minZ, minZ + span);
        const double dx = cx - cameraPos.x;
        const double dz = cz - cameraPos.z;
        return std::sqrt(dx * dx + dz * dz);
    };

    // Strict top-down quadtree partition from LOD4 roots down to LOD0 leaves:
    // every internal node either emits ITSELF OR recurses into its 4 disjoint children,
    // making overlapping LOD sections (and transition-ring Z-fighting) mathematically impossible.
    auto subdivide = [&](auto& self, const SectionPos& sp) -> void {
        const double boxDist = aabbHorizDist(sp);
        if (boxDist > maxDist) return;

        const int lvl = static_cast<int>(sp.level);
        if (lvl == 0) {
            const double dx = sp.worldCenterX() - cameraPos.x;
            const double dz = sp.worldCenterZ() - cameraPos.z;
            const double centerDist = std::sqrt(dx * dx + dz * dz);
            if (centerDist + 16.0 * 0.7 < innerCull) return;
            desired.push_back(sp);
            return;
        }

        const double edge = adaptThresh[static_cast<size_t>(lvl - 1)];
        const auto prevIt = prevSplitStates.find(sp);
        const bool wasSplit = (prevIt != prevSplitStates.end()) ? prevIt->second : false;
        const double splitH = std::min(h, 0.05);
        const double splitLimit = wasSplit ? edge * (1.0 + splitH) : edge * (1.0 - splitH * 0.5);
        const bool shouldSplit = (boxDist <= splitLimit);
        nextSplitStates[sp] = shouldSplit;

        if (shouldSplit) {
            const auto childLvl = static_cast<LodLevel>(lvl - 1);
            const int32_t cx = sp.x * 2;
            const int32_t cz = sp.z * 2;
            self(self, {childLvl, cx,     cz    });
            self(self, {childLvl, cx + 1, cz    });
            self(self, {childLvl, cx,     cz + 1});
            self(self, {childLvl, cx + 1, cz + 1});
        } else {
            desired.push_back(sp);
        }
    };

    const int span4 = sectionSpanBlocks(LodLevel::Lod4);
    const int minS4X = static_cast<int>(std::floor((cameraPos.x - maxDist) / span4));
    const int maxS4X = static_cast<int>(std::floor((cameraPos.x + maxDist) / span4));
    const int minS4Z = static_cast<int>(std::floor((cameraPos.z - maxDist) / span4));
    const int maxS4Z = static_cast<int>(std::floor((cameraPos.z + maxDist) / span4));

    for (int sx = minS4X; sx <= maxS4X; ++sx) {
        for (int sz = minS4Z; sz <= maxS4Z; ++sz) {
            subdivide(subdivide, {LodLevel::Lod4, sx, sz});
        }
    }

    std::vector<SectionPos> evicted;
    SectionEvictCallback evictCb;
    bool rekeyQueue = false;
    {
        std::lock_guard<std::mutex> aLock(mActiveMutex);
        // Compute movement delta BEFORE overwriting mLastCameraPos (fixes dead rekeyQueue bug).
        const double moveX = cameraPos.x - mLastCameraPos.x;
        const double moveZ = cameraPos.z - mLastCameraPos.z;
        rekeyQueue = (moveX * moveX + moveZ * moveZ >= 144.0);
        mLastCameraPos = cameraPos;
        std::unordered_set<SectionPos, SectionPosHash> newSet(desired.begin(), desired.end());
        for (const auto& oldPos : mActiveSections) {
            if (newSet.find(oldPos) == newSet.end()) {
                // Always clear built revision so revisiting a previously visited section rebuilds cleanly.
                mBuiltRevisions.erase(oldPos);
                // Only immediately evict sections that actually moved well out of render distance;
                // sections transitioning LOD levels stay rendered until replacements upload.
                if (aabbHorizDist(oldPos) > maxDist + 96.0) {
                    evicted.push_back(oldPos);
                }
            }
        }
        mActiveSections = desired;
        mActiveSet = std::move(newSet);
        mSplitStates = std::move(nextSplitStates);
        evictCb = mOnSectionEvict;
    }

    if (evictCb) {
        for (const auto& p : evicted) evictCb(p);
    }

    // Schedule any unbuilt or outdated active sections prioritized strictly by tier then radius.
    const uint64_t epoch = mWorldGenEpoch.load(std::memory_order_relaxed);
    std::vector<BuildJob> toEnqueue;
    toEnqueue.reserve(desired.size());
    {
        std::lock_guard<std::mutex> aLock(mActiveMutex);
        for (const auto& sp : desired) {
            uint64_t expectedRev = (epoch << 32) | 1ULL;
            const bool hasReal = mCache.revisionIfCached(sp, expectedRev);
            if (!hasReal && !cfg.enableDistantWorldGen) continue;

            const double dx = sp.worldCenterX() - cameraPos.x;
            const double dz = sp.worldCenterZ() - cameraPos.z;

            auto it = mBuiltRevisions.find(sp);
            if (it == mBuiltRevisions.end() || it->second != expectedRev) {
                toEnqueue.push_back({sp, dx * dx + dz * dz, expectedRev, epoch});
            }
        }

        if (!toEnqueue.empty() || rekeyQueue) {
            std::lock_guard<std::mutex> qLock(mQueueMutex);
            if (rekeyQueue && !mJobQueue.empty()) {
                // Prune inactive/stale jobs and re-score active queued jobs nearest-first.
                std::priority_queue<BuildJob> fresh;
                while (!mJobQueue.empty()) {
                    BuildJob j = mJobQueue.top();
                    mJobQueue.pop();
                    if (j.epoch != epoch || !isActiveLocked(j.pos)) {
                        auto rIt = mQueuedRevs.find(j.pos);
                        if (rIt != mQueuedRevs.end() && rIt->second == j.revision) {
                            mQueuedRevs.erase(rIt);
                        }
                        continue;
                    }
                    auto rIt = mQueuedRevs.find(j.pos);
                    if (rIt == mQueuedRevs.end() || rIt->second != j.revision) {
                        continue;
                    }
                    const double dx = j.pos.worldCenterX() - cameraPos.x;
                    const double dz = j.pos.worldCenterZ() - cameraPos.z;
                    j.priorityDist2 = (dx * dx + dz * dz) + static_cast<double>(static_cast<int>(j.pos.level)) * 1000000.0;
                    fresh.push(j);
                }
                mJobQueue.swap(fresh);
            }
            for (const auto& job : toEnqueue) {
                enqueueJobLocked(job.pos, job.priorityDist2, job.revision, job.epoch);
            }
        }
    }
    mQueueCv.notify_all();
}

void LodManager::populateProceduralWorld(const Vec3d& center, int radiusBlocks, uint32_t seed) {
    const int span0 = sectionSpanBlocks(LodLevel::Lod0);
    const int minSX = static_cast<int>(std::floor((center.x - radiusBlocks) / span0));
    const int maxSX = static_cast<int>(std::floor((center.x + radiusBlocks) / span0));
    const int minSZ = static_cast<int>(std::floor((center.z - radiusBlocks) / span0));
    const int maxSZ = static_cast<int>(std::floor((center.z + radiusBlocks) / span0));

    for (int sx = minSX; sx <= maxSX; ++sx) {
        for (int sz = minSZ; sz <= maxSZ; ++sz) {
            const SectionPos sp{LodLevel::Lod0, sx, sz};
            auto data = std::make_shared<LodSectionData>(
                TerrainSimplifier::generateProceduralTestSection(sp, seed));
            submitSourceSection(std::move(data));
        }
    }
}

std::vector<SectionPos> LodManager::getActiveSections() const {
    std::lock_guard<std::mutex> lock(mActiveMutex);
    return mActiveSections;
}

std::vector<std::shared_ptr<LodSectionMesh>> LodManager::drainCompletedMeshes(size_t limit) {
    std::vector<std::shared_ptr<LodSectionMesh>> out;
    if (limit == 0) return out;

    // Consistent lock order: mActiveMutex -> mCompletedMutex.
    std::lock_guard<std::mutex> aLock(mActiveMutex);
    std::lock_guard<std::mutex> cLock(mCompletedMutex);
    if (mCompletedQueue.empty()) return out;

    // Drop any stale/no-longer-active completed meshes BEFORE upload so an obsolete coarse
    // LOD2..3 build can never land on top of newly split LOD0 children near the player,
    // and obsolete LOD0 builds cannot linger in random outer spots.
    mCompletedQueue.erase(
        std::remove_if(mCompletedQueue.begin(), mCompletedQueue.end(),
                       [this](const std::shared_ptr<LodSectionMesh>& m) {
                           return !m || !isActiveLocked(m->pos);
                       }),
        mCompletedQueue.end());

    const size_t n = std::min(limit, mCompletedQueue.size());
    if (n == 0) return out;

    if (mCompletedQueue.size() > n) {
        const Vec3d cam = mLastCameraPos;
        auto score = [&cam](const std::shared_ptr<LodSectionMesh>& m) noexcept -> double {
            const double dx = m->pos.worldCenterX() - cam.x;
            const double dz = m->pos.worldCenterZ() - cam.z;
            return (dx * dx + dz * dz) + static_cast<double>(static_cast<int>(m->pos.level)) * 1000000.0;
        };
        std::partial_sort(mCompletedQueue.begin(),
                          mCompletedQueue.begin() + static_cast<ptrdiff_t>(n),
                          mCompletedQueue.end(),
                          [&score](const auto& a, const auto& b) { return score(a) < score(b); });
    }
    out.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        out.push_back(std::move(mCompletedQueue[i]));
    }
    mCompletedQueue.erase(mCompletedQueue.begin(), mCompletedQueue.begin() + static_cast<ptrdiff_t>(n));
    return out;
}

RuntimeStats LodManager::snapshotStats() const {
    RuntimeStats s;
    s.cachedSections = mCache.size();
    s.cacheMemoryBytes = mCache.memoryBytes();
    s.completedMeshes = mCompletedMeshes.load(std::memory_order_relaxed);
    s.avgMeshBuildMs = mAvgBuildMs.load(std::memory_order_relaxed);
    s.qualityScale = mQualityScale.load(std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(mQueueMutex);
        s.pendingJobs = mJobQueue.size();
    }
    return s;
}

bool LodManager::isActiveLocked(const SectionPos& pos) const noexcept {
    return mActiveSet.find(pos) != mActiveSet.end();
}

void LodManager::enqueueJobLocked(const SectionPos& pos, double dist2, uint64_t revision, uint64_t epoch) {
    auto it = mQueuedRevs.find(pos);
    if (it != mQueuedRevs.end() && it->second == revision) return;
    mQueuedRevs[pos] = revision;
    // Strict tier priority (1e6 per LOD level) ensures all close LOD0 chunks finish
    // radially nearest-first before coarse LOD1..LOD4 sections.
    const double tieredPriority = dist2 + static_cast<double>(static_cast<int>(pos.level)) * 1000000.0;
    mJobQueue.push({pos, tieredPriority, revision, epoch});
}

std::shared_ptr<const LodSectionData> LodManager::fetchOrDownsampleSection(const SectionPos& pos) {
    // 1. Live-captured BlockSource chunks or disk-cached .blod sections ALWAYS win!
    if (auto existing = mCache.get(pos, true)) {
        return existing;
    }

    bool allowWorldGen = false;
    bool borderStitch = true;
    int blendRadius = 1;
    {
        std::lock_guard<std::mutex> lock(mConfigMutex);
        allowWorldGen = mConfig.enableDistantWorldGen;
        borderStitch  = mConfig.enableBorderStitching;
        blendRadius   = mConfig.biomeBlendRadius;
    }

    // 2. For coarser levels (LOD 1..4), prefer downsampling existing REAL captured children if present.
    if (pos.level != LodLevel::Lod0) {
        const auto childLevel = static_cast<LodLevel>(static_cast<int>(pos.level) - 1);
        const std::array<SectionPos, 4> childPos = {{
            {childLevel, pos.x * 2,     pos.z * 2    },
            {childLevel, pos.x * 2 + 1, pos.z * 2    },
            {childLevel, pos.x * 2,     pos.z * 2 + 1},
            {childLevel, pos.x * 2 + 1, pos.z * 2 + 1}
        }};

        std::array<std::shared_ptr<const LodSectionData>, 4> held{};
        std::array<const LodSectionData*, 4> ptrs{};
        int realChildCount = 0;
        for (int i = 0; i < 4; ++i) {
            held[i] = mCache.get(childPos[i], false);
            ptrs[i] = held[i].get();
            if (ptrs[i] && !ptrs[i]->isGenerated) ++realChildCount;
        }
        if (realChildCount == 4) {
            auto parent = std::make_shared<LodSectionData>(downsampleToParent(pos, ptrs));
            mCache.put(parent, false);
            return parent;
        }
        // Partially captured coarse cell: blend real children over generated base so explored builds show up even far away!
        if (allowWorldGen) {
            auto gen = std::make_shared<LodSectionData>(mWorldGen.generateSection(pos, blendRadius, borderStitch));
            if (realChildCount > 0) {
                auto realPart = downsampleToParent(pos, ptrs);
                for (int i = 0; i < kSectionCells * kSectionCells; ++i) {
                    if (!realPart.columns[i].spans.empty()) {
                        gen->columns[i] = std::move(realPart.columns[i]);
                        // Real blocks replace the invented tree standing there.
                        const int step = blockStepForLevel(pos.level);
                        auto& list = gen->trees;
                        list.erase(std::remove_if(list.begin(), list.end(), [&](const trees::Instance& t) {
                                       return (t.x / step) * kSectionCells + t.z / step == i;
                                   }), list.end());
                    }
                }
                gen->hasWater = gen->hasWater || realPart.hasWater;
                gen->recomputeBounds();
            }
            return gen;
        }
        if (realChildCount > 0) {
            auto parent = std::make_shared<LodSectionData>(downsampleToParent(pos, ptrs));
            mCache.put(parent, false);
            return parent;
        }
        return nullptr;
    }

    // 3. Unvisited LOD0 section: generate on-demand from real world seed (never bloats .blod disk cache).
    if (allowWorldGen) {
        return std::make_shared<LodSectionData>(mWorldGen.generateSection(pos, blendRadius, borderStitch));
    }
    return nullptr;
}

void LodManager::workerLoop() {
#if defined(__ANDROID__)
    // Building terrain must never take a core away from the game's own render thread.
    setpriority(PRIO_PROCESS, 0, 10);
#endif
    while (mRunning.load(std::memory_order_relaxed)) {
        BuildJob job{};
        {
            std::unique_lock<std::mutex> lock(mQueueMutex);
            mQueueCv.wait(lock, [this]() {
                return !mRunning.load(std::memory_order_relaxed) || !mJobQueue.empty();
            });
            if (!mRunning.load(std::memory_order_relaxed)) break;
            job = mJobQueue.top();
            mJobQueue.pop();
            auto qIt = mQueuedRevs.find(job.pos);
            if (qIt == mQueuedRevs.end() || job.revision != qIt->second) {
                continue; // Superseded by newer revision already queued
            }
            mQueuedRevs.erase(qIt);
        }

        // Drop stale-epoch or no-longer-active jobs before spending CPU meshing them.
        if (job.epoch != mWorldGenEpoch.load(std::memory_order_relaxed)) continue;
        {
            std::lock_guard<std::mutex> aLock(mActiveMutex);
            if (!isActiveLocked(job.pos)) continue;
        }

        const double t0 = platform::nowMs();
        auto self = fetchOrDownsampleSection(job.pos);
        if (!self) continue;

        auto north = mCache.get({job.pos.level, job.pos.x,     job.pos.z - 1}, false);
        auto south = mCache.get({job.pos.level, job.pos.x,     job.pos.z + 1}, false);
        auto west  = mCache.get({job.pos.level, job.pos.x - 1, job.pos.z    }, false);
        auto east  = mCache.get({job.pos.level, job.pos.x + 1, job.pos.z    }, false);

        MeshBuildOptions opts;
        bool allowWorldGen = false;
        {
            std::lock_guard<std::mutex> lock(mConfigMutex);
            opts.enableGreedyMeshing         = mConfig.enableGreedyMeshing;
            opts.enableVerticalGreedyMeshing = mConfig.enableVerticalGreedyMeshing;
            opts.enableSkirts                = mConfig.enableSkirts;
            opts.enableCaveCulling           = mConfig.enableCaveCulling;
            opts.caveCullingHeight           = mConfig.caveCullingHeight;
            opts.enableWaterPass             = mConfig.enableWaterPass;
            allowWorldGen                    = mConfig.enableDistantWorldGen;
        }

        NeighborSections neighbors{north.get(), south.get(), west.get(), east.get()};
        if (allowWorldGen && (!north || !south || !west || !east)) {
            neighbors.hasGenNorth = (!north);
            neighbors.hasGenSouth = (!south);
            neighbors.hasGenWest  = (!west);
            neighbors.hasGenEast  = (!east);
            mWorldGen.sampleNeighborBorders(
                job.pos,
                neighbors.hasGenNorth, neighbors.hasGenSouth, neighbors.hasGenWest, neighbors.hasGenEast,
                neighbors.genNorthY.data(), neighbors.genNorthWaterY.data(),
                neighbors.genSouthY.data(), neighbors.genSouthWaterY.data(),
                neighbors.genWestY.data(),  neighbors.genWestWaterY.data(),
                neighbors.genEastY.data(),  neighbors.genEastWaterY.data());
        }

        auto mesh = std::make_shared<LodSectionMesh>(
            TerrainSimplifier::buildMesh(*self, neighbors, opts));

        const double elapsed = platform::nowMs() - t0;
        const uint64_t done = mCompletedMeshes.fetch_add(1, std::memory_order_relaxed) + 1;
        const double prevAvg = mAvgBuildMs.load(std::memory_order_relaxed);
        const double nextAvg = (done == 1) ? elapsed : (prevAvg * 0.9 + elapsed * 0.1);
        mAvgBuildMs.store(nextAvg, std::memory_order_relaxed);

        // Re-check epoch and active membership before publishing so coarse stale meshes
        // can NEVER land on top of newly split LOD0 sections near the player.
        const uint64_t curEpoch = mWorldGenEpoch.load(std::memory_order_relaxed);
        if (job.epoch != curEpoch) continue;
        {
            std::lock_guard<std::mutex> aLock(mActiveMutex);
            if (!isActiveLocked(job.pos)) continue;
            const uint64_t builtRev = self->isGenerated
                ? ((curEpoch << 32) | 1ULL)
                : self->revision;
            mBuiltRevisions[job.pos] = builtRev;
        }

        MeshReadyCallback cb;
        {
            std::lock_guard<std::mutex> cLock(mCompletedMutex);
            mCompletedQueue.push_back(mesh);
            cb = mOnMeshReady;
        }
        if (cb) cb(mesh);
    }
}

} // namespace bedrock_lod
