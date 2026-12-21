#pragma once

#include <atomic>
#include <mutex>
#include <optional>
#include <thread>

#include "mod/Config.h"

#include <pl/Mod.hpp>
#include <pl/memory/Hook.hpp>

namespace leviboost {

class LeviBoostMod {
  public:
    static LeviBoostMod &instance();

    LeviBoostMod();

    [[nodiscard]] ll::mod::NativeMod &getSelf() const { return mSelf; }

    bool load();
    bool enable();
    bool disable();
    bool unload();

  private:
    // Resolves signatures and installs the render hooks. Returns true when the
    // hooks are installed (or when installing is no longer possible).
    bool tryInstall();
    bool installHooks();
    void teardown();
    void publishConfig();
    void startWatcher();
    void stopWatcher();

    ll::mod::NativeMod &mSelf;
    ModConfig mConfig;
    std::optional<pl::config::ConfigFile<ModConfig>> mConfigFile;

    std::mutex mInstallMutex;
    std::optional<pl::memory::HookHandle> mRenderLevelHook;
    std::optional<pl::memory::HookHandle> mActorRenderHook;
    std::optional<pl::memory::HookHandle> mUpdatePlayerCameraHook;
    std::optional<pl::memory::HookHandle> mFogHook;
    std::optional<pl::memory::HookHandle> mChunkRadiusHook;
    std::optional<pl::memory::HookHandle> mChunkRadiusUpdatedHook;
    std::optional<pl::memory::HookHandle> mChunkRadiusUpdateHook;
    std::optional<pl::memory::HookHandle> mRenderDistanceGetterHook;
    std::optional<pl::memory::HookHandle> mEglSwapHook;

    std::thread mWatcher;
    std::atomic<bool> mStopWatcher{false};
    std::atomic<bool> mInstalled{false};
    std::atomic<bool> mGiveUp{false};
};

} // namespace leviboost
