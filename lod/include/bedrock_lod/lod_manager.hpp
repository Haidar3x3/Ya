#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "bedrock_lod/chunk_cache.hpp"
#include "bedrock_lod/config.hpp"
#include "bedrock_lod/terrain_simplifier.hpp"
#include "bedrock_lod/types.hpp"
#include "bedrock_lod/worldgen_lod.hpp"

namespace bedrock_lod {

/// Manages distance-ring LOD selection (LOD 0..4), hysteresis transitions, dirty propagation,
/// background multithreaded meshing, and dynamic mobile quality scaling.
class LodManager {
public:
    using MeshReadyCallback = std::function<void(std::shared_ptr<LodSectionMesh>)>;
    using SectionEvictCallback = std::function<void(const SectionPos&)>;

    explicit LodManager(const LodConfig& config);
    ~LodManager();

    LodManager(const LodManager&) = delete;
    LodManager& operator=(const LodManager&) = delete;

    void start();
    void stop();
    bool isRunning() const noexcept { return mRunning.load(std::memory_order_relaxed); }

    void updateConfig(const LodConfig& config);
    void setDataDir(const std::string& dataDir);
    /// Turns saved LOD off (Realms) or back on, and drops everything held in memory.
    /// Saves and loads LOD in lod_cache/<folder>; an empty name switches the disk off.
    /// Returns true when the folder changed, which also drops the LOD held in memory.
    bool useCacheFolder(const std::string& folder);
    /// Folder name that identifies a world: "<name>_seed<seed>".
    static std::string cacheFolderName(const std::string& worldName, int64_t seed);

    void setMeshReadyCallback(MeshReadyCallback cb);
    void setSectionEvictCallback(SectionEvictCallback cb);

    /// Ingests an updated LOD0 section (e.g., from Minecraft chunk capture or procedural feed).
    /// Marks the section, its 4 cardinal neighbors, and ancestor LOD 1..4 sections dirty.
    void submitSourceSection(std::shared_ptr<LodSectionData> section);
    bool hasRealSection(const SectionPos& pos) const { return mCache.contains(pos); }

    /// Updates active LOD ring set around cameraPos, schedules background builds sorted by
    /// distance priority, and adjusts qualityScale if dynamicQualityScaling is enabled.
    void update(const Vec3d& cameraPos, float vanillaRenderDistanceBlocks, float lastFrameMs);

    /// Selects the target LOD level for a given horizontal distance, applying hysteresis
    /// relative to previousLevel to eliminate visible popping/thrashing at ring borders.
    LodLevel selectLodLevel(double horizontalDist, LodLevel previousLevel, bool hasPrevious) const noexcept;

    /// Configures the real world seed used by cubiomes-backed distant Overworld generation.
    void setWorldSeed(int64_t seed, int32_t generatorType = 1);
    int64_t worldSeed() const noexcept;

    /// Clears built revision markers so distant sections regenerate cleanly with new seed/settings.
    void resetGeneratedSections();

    /// Generates procedural terrain ring around camera for opt-in smoke testing or standalone tests.
    void populateProceduralWorld(const Vec3d& center, int radiusBlocks, uint32_t seed = 1337u);

    /// Returns currently desired visible section keys for this frame.
    std::vector<SectionPos> getActiveSections() const;

    /// Drains up to `limit` completed meshes ready for GPU upload (called on render thread).
    std::vector<std::shared_ptr<LodSectionMesh>> drainCompletedMeshes(size_t limit);

    RuntimeStats snapshotStats() const;
    double qualityScale() const noexcept { return mQualityScale.load(std::memory_order_relaxed); }
    ChunkCache& cache() noexcept { return mCache; }
    const ChunkCache& cache() const noexcept { return mCache; }

private:
    std::string mCacheRoot;
    std::string mCacheFolder{"\x01"}; ///< not chosen yet
    struct BuildJob {
        SectionPos pos;
        double     priorityDist2{0.0};
        uint64_t   revision{0};
        uint64_t   epoch{0};

        bool operator<(const BuildJob& rhs) const noexcept {
            // std::priority_queue is a max-heap; reverse so closest section builds first.
            return priorityDist2 > rhs.priorityDist2;
        }
    };

    void workerLoop();
    bool isActiveLocked(const SectionPos& pos) const noexcept;
    void enqueueJobLocked(const SectionPos& pos, double dist2, uint64_t revision, uint64_t epoch);
    void propagateParentsLocked(const SectionPos& childPos, const Vec3d& cameraPos, uint64_t epoch);
    std::shared_ptr<const LodSectionData> fetchOrDownsampleSection(const SectionPos& pos);

    LodConfig mConfig;
    mutable std::mutex mConfigMutex;

    ChunkCache mCache;

    std::atomic<bool>   mRunning{false};
    std::atomic<double> mQualityScale{1.0};
    std::atomic<uint64_t> mCompletedMeshes{0};
    std::atomic<double>   mAvgBuildMs{0.0};

    std::vector<std::thread> mWorkers;
    mutable std::mutex mQueueMutex;
    std::condition_variable mQueueCv;
    std::priority_queue<BuildJob> mJobQueue;
    std::unordered_map<SectionPos, uint64_t, SectionPosHash> mQueuedRevs;

    mutable std::mutex mCompletedMutex;
    std::vector<std::shared_ptr<LodSectionMesh>> mCompletedQueue;

    mutable std::mutex mActiveMutex;
    std::vector<SectionPos> mActiveSections;
    std::unordered_set<SectionPos, SectionPosHash> mActiveSet;
    std::unordered_map<SectionPos, bool, SectionPosHash> mSplitStates;
    std::unordered_map<SectionPos, uint64_t, SectionPosHash> mBuiltRevisions;

    MeshReadyCallback mOnMeshReady;
    SectionEvictCallback mOnSectionEvict;
    Vec3d mLastCameraPos{};
    WorldGenLod mWorldGen{0, 1};
    std::atomic<uint64_t> mWorldGenEpoch{1};
};

} // namespace bedrock_lod
