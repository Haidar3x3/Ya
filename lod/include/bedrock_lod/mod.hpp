#pragma once

#include "bedrock_lod/seed_probe.hpp"
#include <optional>
#include <future>
#include <future>
#include <atomic>
#include <memory>
#include <mutex>
#include <thread>
#include "bedrock_lod/config.hpp"
#include "bedrock_lod/lod_manager.hpp"
#include "bedrock_lod/lod_renderer.hpp"
#include "bedrock_lod/seed_scanner.hpp"

#if defined(__ANDROID__) && defined(BEDROCK_LOD_USE_PRELOADER)
#include <pl/Mod.hpp>
#endif

namespace bedrock_lod {

struct SeedLearning {
    std::vector<seedprobe::Path> seed, name;
};

class BedrockLodMod {
public:
    static BedrockLodMod& instance();

    BedrockLodMod();
    ~BedrockLodMod();

    bool load();
    bool enable();
    bool disable();
    bool unload();

    LodManager* manager() noexcept { return mManager.get(); }
    LodRenderer* renderer() noexcept { return mRenderer.get(); }
    const LodConfig& config() const noexcept { return mConfig; }

private:
    void onRenderFrame(int width, int height);
    void onWorldRender(const struct WorldRenderContext& ctx);
    void onPlayerPosUpdate(const Vec3d& pos);
    void onCapturedSection(std::shared_ptr<LodSectionData> section);
    void updateSaveScan(const Vec3d& cameraPos, double nowMs);
    void stopSaveScan();
    std::thread mSaveThread;
    std::atomic<bool> mSaveRunning{false};
    std::atomic<bool> mSaveCancel{false};
    double mLastSaveScanMs{-1.0e12};
    Vec3d mLastSaveScanPos{};
    void onStructureFound(const StructureObservation& obs);
    void onDungeonFound(const DungeonObservation& obs);
    void onDimensionChanged(int dimId);
    void startSeedCrackAsync(bool forceRun);
    void stopSeedCrackAsync();
    void setRemoteWorld(bool remote);
    void updateSeedProbe(const std::string& worldDir);
    void updateCacheFolder(const std::string& worldDir);
    LodConfig effectiveConfig() const;
    void registerModMenu();
    void unregisterModMenu();
    void applyConfigChange(bool rescaleRings = false);
    void refreshWorldSeed(bool forceLog);

    LodConfig                     mConfig{};
    LoadedChunkGrid               mLoadedGrid{};
    std::unique_ptr<LodManager>   mManager;
    std::unique_ptr<LodRenderer>  mRenderer;
    SeedScanner                   mSeedScanner;
    std::mutex                    mSeedScanMutex;
    std::atomic<bool>             mSeedCrackCancel{false};
    std::atomic<bool>             mSeedCrackRunning{false};
    std::thread                   mSeedCrackThread;
    std::string                   mConfigDir;
    std::string                   mDataDir;
    double                        mLastFrameTimestampMs{0.0};
    double                        mLastWorldUpdateMs{0.0};
    double                        mLastDiagDumpMs{0.0};
    double                        mLastSeedCheckMs{0.0};
    double                        mLastPackCheckMs{0.0};
    std::string                   mPackSignature;
    std::string                   mPackWorldDir;
    std::future<int>              mPackLoad;
    uint64_t                      mTextureFrames{0};
    bool                          mTexturesDisabledByGuard{false};
    Vec3d                         mLastPlayerPos{};
    int                           mCurrentDimensionId{0};
    bool                          mHasPlayerPos{false};
    bool                          mDemoSeeded{false};
    bool                          mModMenuRegistered{false};
    bool                          mRemoteWorld{false};  // Realm or server: no local world files
    int                           mNoLocalWorldChecks{0};
    std::optional<int64_t>        mServerSeed;            // read from memory on a Realm
    std::string                   mProbedWorld;           // local world the seed path was learnt from
    std::future<SeedLearning>     mSeedProbe;
    int                           mProbeTries{0};
    std::optional<std::string>    mServerName;            // read from memory on a Realm
    uintptr_t                     mGuessedLevel{0};
    std::string                   mCacheFolder{"\x01"};  // chosen once the world is known
    std::string                   mSeedReport;            // last line written about the Realm seed
    bool                          mEnabled{false};
};

} // namespace bedrock_lod
