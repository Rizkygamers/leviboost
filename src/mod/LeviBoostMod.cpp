#include "mod/LeviBoostMod.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <fmt/format.h>
#include <mutex>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include "mod/GameOffsets.h"
#include "mod/Signatures.h"

#include <pl/Mod.hpp>
#include <pl/memory/Signature.hpp>

namespace leviboost {
namespace {

using RenderLevelFn = void (*)(void *levelRenderer, void *screenContext, void *view);
using ActorRenderFn = void (*)(void *self, void *renderContext, void *actor, void *position,
                               void *rotation, int ignoreLighting);
using ActorIsPlayerFn = bool (*)(void *actor);
using UpdatePlayerFromCameraFn = void (*)(void *camera, void *component, void *player);

struct Vec3f {
    float x;
    float y;
    float z;
};

struct Aabb {
    Vec3f min;
    Vec3f max;
};

RenderLevelFn g_origRenderLevel = nullptr;
ActorRenderFn g_origActorRender = nullptr;
ActorIsPlayerFn g_actorIsPlayer = nullptr;
UpdatePlayerFromCameraFn g_origUpdatePlayerFromCamera = nullptr;

std::atomic<bool> g_cullEnabled{false};
std::atomic<bool> g_cullPlayers{false};
std::atomic<bool> g_cullBehind{true};
std::atomic<bool> g_logStats{false};
std::atomic<int> g_capBlocks{64};

std::atomic<bool> g_cameraValid{false};
std::atomic<float> g_camX{0.0f};
std::atomic<float> g_camY{0.0f};
std::atomic<float> g_camZ{0.0f};

std::atomic<bool> g_forwardValid{false};
std::atomic<float> g_forwardX{0.0f};
std::atomic<float> g_forwardY{0.0f};
std::atomic<float> g_forwardZ{0.0f};

// Set by the UpdatePlayerFromCamera hook; tells us who the local player is and
// which way the camera looks.
std::atomic<bool> g_playerValid{false};

// > 0 while LevelRenderer::render is running, so we only cull world actors and
// never UI previews (inventory paper doll, HUD icons, ...).
std::atomic<int> g_worldRenderDepth{0};

std::atomic<std::uint64_t> g_rendered{0};
std::atomic<std::uint64_t> g_culled{0};
std::atomic<std::uint64_t> g_culledBehind{0};
std::atomic<bool> g_loggedFirstCull{false};
std::atomic<bool> g_loggedWorldRender{false};
std::atomic<bool> g_loggedForwardState{false};
std::atomic<bool> g_loggedForwardOff{false};
std::atomic<std::uint64_t> g_calls{0};

pl::log::Logger *g_logger = nullptr;

// Tiny append-only log so the mod can be verified from the device without
// pulling logcat. Only a handful of lines per session are written.
std::mutex g_logMutex;
std::string g_logPath;

void logLine(const std::string &line) {
    if (g_logPath.empty()) return;
    const std::lock_guard lock(g_logMutex);
    std::ofstream out(g_logPath, std::ios::app);
    if (out) out << line << '\n';
}

std::uint64_t nowMs() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

bool plausiblePointer(std::uintptr_t value) {
    return value > 0x1000 && (value & 0x7) == 0 && value < (1ull << 48);
}

bool finitePosition(const Vec3f &value) {
    return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z) &&
           std::fabs(value.x) <= 3.2e7f && std::fabs(value.z) <= 3.2e7f &&
           std::fabs(value.y) <= 1.0e6f;
}

bool readCamera(void *levelRenderer, Vec3f &out) {
    if (!levelRenderer) return false;
    const auto base = reinterpret_cast<std::uintptr_t>(levelRenderer);
    const auto player = *reinterpret_cast<const std::uintptr_t *>(base + offsets::kLevelRendererPlayer);
    if (!plausiblePointer(player)) return false;
    const auto camera = *reinterpret_cast<const Vec3f *>(player + offsets::kCameraPosition);
    if (!finitePosition(camera)) return false;
    out = camera;
    return true;
}

bool readActorBox(void *actor, Aabb &out) {
    if (!actor) return false;
    const auto base = reinterpret_cast<std::uintptr_t>(actor);
    const auto component = *reinterpret_cast<const std::uintptr_t *>(base + offsets::kActorAabbComponent);
    if (!plausiblePointer(component)) return false;
    const auto box = *reinterpret_cast<const Aabb *>(component + offsets::kAabbOffset);
    if (!finitePosition(box.min) || !finitePosition(box.max)) return false;
    if (box.max.x <= box.min.x || box.max.y <= box.min.y || box.max.z <= box.min.z) return false;
    out = box;
    return true;
}

bool readActorPosition(void *actor, Vec3f &out) {
    if (!actor) return false;
    const auto base = reinterpret_cast<std::uintptr_t>(actor);
    const auto component = *reinterpret_cast<const std::uintptr_t *>(base + offsets::kActorStateVectorComponent);
    if (!plausiblePointer(component)) return false;
    const auto position = *reinterpret_cast<const Vec3f *>(component);
    if (!finitePosition(position)) return false;
    out = position;
    return true;
}

bool actorBounds(void *actor, Vec3f &center, float &radius) {
    Aabb box{};
    if (readActorBox(actor, box)) {
        center.x = (box.min.x + box.max.x) * 0.5f;
        center.y = (box.min.y + box.max.y) * 0.5f;
        center.z = (box.min.z + box.max.z) * 0.5f;
        const float hx = (box.max.x - box.min.x) * 0.5f;
        const float hy = (box.max.y - box.min.y) * 0.5f;
        const float hz = (box.max.z - box.min.z) * 0.5f;
        radius = std::sqrt(hx * hx + hy * hy + hz * hz);
        return std::isfinite(radius) && radius < 64.0f;
    }

    Vec3f position{};
    if (!readActorPosition(actor, position)) return false;
    center = position;
    radius = 1.0f;
    return true;
}

// Quaternion helpers. The field order inside the camera quaternion is not
// documented, so both common layouts are tried and validated before use.
struct Quat {
    float x;
    float y;
    float z;
    float w;
};

Vec3f rotateVector(const Quat &q, const Vec3f &v) {
    const Vec3f u{q.x, q.y, q.z};
    const Vec3f t{2.0f * (u.y * v.z - u.z * v.y), 2.0f * (u.z * v.x - u.x * v.z),
                  2.0f * (u.x * v.y - u.y * v.x)};
    return {v.x + q.w * t.x + (u.y * t.z - u.z * t.y),
            v.y + q.w * t.y + (u.z * t.x - u.x * t.z),
            v.z + q.w * t.z + (u.x * t.y - u.y * t.x)};
}

float dotProduct(const Vec3f &a, const Vec3f &b) {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

Vec3f normalized(const Vec3f &v) {
    const float length = std::sqrt(dotProduct(v, v));
    if (!std::isfinite(length) || length < 1.0e-4f) return {0.0f, 0.0f, 0.0f};
    return {v.x / length, v.y / length, v.z / length};
}

// Minecraft yaw: 0 degrees faces +Z, 90 degrees faces -X.
Vec3f horizontalForward(float yawDegrees) {
    constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;
    const float yaw = yawDegrees * kDegToRad;
    return {-std::sin(yaw), 0.0f, std::cos(yaw)};
}

// Reads the local player body yaw from its rotation component. Body yaw follows
// the camera in both first and third person, so it is a safe fallback.
bool readPlayerYaw(void *player, float &yaw) {
    if (!plausiblePointer(reinterpret_cast<std::uintptr_t>(player))) return false;
    const auto base = reinterpret_cast<std::uintptr_t>(player);
    const auto rotation = *reinterpret_cast<const std::uintptr_t *>(base + offsets::kActorRotationComponent);
    if (!plausiblePointer(rotation)) return false;
    const auto values = reinterpret_cast<const float *>(rotation);
    const float pitch = values[0];
    const float yawDegrees = values[1];
    if (!std::isfinite(pitch) || !std::isfinite(yawDegrees)) return false;
    if (std::fabs(pitch) > 100.0f || std::fabs(yawDegrees) > 1.0e6f) return false;
    yaw = yawDegrees;
    return true;
}

// Best effort camera direction. Prefers the exact camera quaternion; the sign
// and field order are pinned down against the player yaw, and anything doubtful
// falls back to the horizontal yaw direction.
bool computeForward(void *camera, void *player, Vec3f &forward, const char *&source) {
    float yaw = 0.0f;
    if (!readPlayerYaw(player, yaw)) return false;
    const Vec3f horizontal = horizontalForward(yaw);

    if (camera) {
        const auto raw = reinterpret_cast<const float *>(
            reinterpret_cast<std::uintptr_t>(camera) + offsets::kCameraOrientation);
        const float values[4] = {raw[0], raw[1], raw[2], raw[3]};
        const Quat layouts[2] = {
            {.x = values[0], .y = values[1], .z = values[2], .w = values[3]},
            {.x = values[1], .y = values[2], .z = values[3], .w = values[0]},
        };
        float bestScore = -2.0f;
        Vec3f best{};
        for (const auto &q : layouts) {
            const float norm = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
            if (!std::isfinite(norm) || norm < 0.8f || norm > 1.2f) continue;
            const Vec3f up = rotateVector(q, {0.0f, 1.0f, 0.0f});
            const Vec3f axis = rotateVector(q, {0.0f, 0.0f, 1.0f});
            if (!finitePosition(up) || !finitePosition(axis)) continue;
            if (normalized(up).y < 0.3f) continue;
            for (const float sign : {1.0f, -1.0f}) {
                const Vec3f candidate = normalized(Vec3f{axis.x * sign, axis.y * sign, axis.z * sign});
                const float score = dotProduct(candidate, horizontal);
                if (score > bestScore) {
                    bestScore = score;
                    best = candidate;
                }
            }
        }
        if (bestScore > 0.6f) {
            forward = best;
            source = "quaternion";
            return true;
        }
    }

    forward = horizontal;
    source = "yaw";
    return true;
}

bool shouldCull(void *actor, bool &behind) {
    behind = false;
    if (!actor) return false;

    if (!g_cullPlayers.load(std::memory_order_relaxed)) {
        // Without a working isPlayer() we cannot protect players, so stay safe.
        if (!g_actorIsPlayer) return false;
        if (g_actorIsPlayer(actor)) return false;
    }

    Vec3f center{};
    float radius = 0.0f;
    if (!actorBounds(actor, center, radius)) return false;

    const float dx = center.x - g_camX.load(std::memory_order_relaxed);
    const float dy = center.y - g_camY.load(std::memory_order_relaxed);
    const float dz = center.z - g_camZ.load(std::memory_order_relaxed);
    const float distanceSquared = dx * dx + dy * dy + dz * dz;
    if (!std::isfinite(distanceSquared)) return false;

    const float cap = static_cast<float>(g_capBlocks.load(std::memory_order_relaxed));
    if (distanceSquared > cap * cap) return true;

    // Conservative frustum test: only drop actors whose whole bounding sphere is
    // behind the camera plane. Nothing visible on screen is ever removed.
    if (g_cullBehind.load(std::memory_order_relaxed) &&
        g_forwardValid.load(std::memory_order_relaxed)) {
        const float dot = dx * g_forwardX.load(std::memory_order_relaxed) +
                          dy * g_forwardY.load(std::memory_order_relaxed) +
                          dz * g_forwardZ.load(std::memory_order_relaxed);
        if (std::isfinite(dot) && dot < -radius) {
            behind = true;
            return true;
        }
    }

    return false;
}

std::atomic<std::uint64_t> g_lastStatsMs{0};

// Temporary: copy the mapped libminecraftpe.so image into the mod data folder
// so the real entity render path can be analysed offline.
void dumpMinecraftLibrary(const std::string &outPath) {
    struct Map {
        std::uintptr_t start;
        std::uintptr_t end;
        std::uint64_t offset;
        bool readable;
    };
    std::vector<Map> maps;
    std::uintptr_t base = ~std::uintptr_t{0};
    if (FILE *f = std::fopen("/proc/self/maps", "r")) {
        char line[1024];
        while (std::fgets(line, sizeof line, f)) {
            unsigned long long start = 0, end = 0, offset = 0;
            char perms[8] = {};
            char path[512] = {};
            const int n = std::sscanf(line, "%llx-%llx %7s %llx %*s %*s %511[^\n]", &start, &end,
                                      perms, &offset, path);
            if (n < 4 || !std::strstr(path, "libminecraftpe.so")) continue;
            if (start >= offset) base = std::min(base, std::uintptr_t(start - offset));
            maps.push_back({start, end, offset, perms[0] == 'r'});
        }
        std::fclose(f);
    }
    if (maps.empty() || base == ~std::uintptr_t{0}) {
        logLine("dump: libminecraftpe.so not found in maps");
        return;
    }
    const int fd = ::open(outPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        logLine(fmt::format("dump: cannot open {}", outPath));
        return;
    }
    std::vector<char> buf(1 << 20);
    std::uint64_t total = 0;
    bool failed = false;
    for (const auto &m : maps) {
        if (!m.readable) continue;
        const std::uint64_t pos = m.start - base;
        for (std::uintptr_t cur = m.start; cur < m.end;) {
            const std::size_t len = std::min<std::size_t>(buf.size(), m.end - cur);
            std::memcpy(buf.data(), reinterpret_cast<const void *>(cur), len);
            if (::pwrite(fd, buf.data(), len, static_cast<off_t>(pos + (cur - m.start))) !=
                static_cast<ssize_t>(len)) {
                failed = true;
                break;
            }
            total += len;
            cur += len;
        }
        if (failed) break;
    }
    ::close(fd);
    logLine(fmt::format("dump: {} bytes base=0x{:x} failed={} -> {}", total, base, failed,
                        outPath));
}

void maybeLogStats() {
    if (!g_logStats.load(std::memory_order_relaxed)) return;

    const auto now = nowMs();
    auto last = g_lastStatsMs.load(std::memory_order_relaxed);
    if (now - last < 5000) return;
    if (!g_lastStatsMs.compare_exchange_strong(last, now, std::memory_order_relaxed)) return;

    const auto rendered = g_rendered.load(std::memory_order_relaxed);
    const auto culled = g_culled.load(std::memory_order_relaxed);
    const auto behind = g_culledBehind.load(std::memory_order_relaxed);
    const auto cap = g_capBlocks.load(std::memory_order_relaxed);
    const auto calls = g_calls.load(std::memory_order_relaxed);
    if (g_logger)
        g_logger->info("actor render: calls {}, kept {}, culled {} ({} behind) cap {}", calls,
                       rendered, culled, behind, cap);
    logLine(fmt::format("stats: calls={} kept={} culled={} behind={} cap={}", calls, rendered,
                        culled, behind, cap));
}

void renderLevelDetour(void *levelRenderer, void *screenContext, void *view) {
    g_worldRenderDepth.fetch_add(1, std::memory_order_relaxed);
    if (g_origRenderLevel) g_origRenderLevel(levelRenderer, screenContext, view);
    g_worldRenderDepth.fetch_sub(1, std::memory_order_relaxed);

    if (!g_loggedWorldRender.exchange(true)) {
        if (g_logger) g_logger->info("world render hook is running");
        logLine("world render hook running");
    }

    // Read the camera after the world pass: the game has definitely filled it by
    // then, so the next frame starts with a trustworthy position.
    Vec3f camera{};
    if (!readCamera(levelRenderer, camera)) {
        if (g_cameraValid.exchange(false)) {
            if (g_logger) g_logger->warn("lost camera position, entity culling paused");
            logLine("camera lost, culling paused");
        }
        return;
    }

    g_camX.store(camera.x, std::memory_order_relaxed);
    g_camY.store(camera.y, std::memory_order_relaxed);
    g_camZ.store(camera.z, std::memory_order_relaxed);
    const bool cameraWasValid = g_cameraValid.exchange(true);
    if (!cameraWasValid) {
        if (g_logger)
            g_logger->info("camera tracking active at {:.1f} {:.1f} {:.1f}", camera.x, camera.y,
                           camera.z);
        logLine(fmt::format("camera active at {:.1f} {:.1f} {:.1f}", camera.x, camera.y, camera.z));
    }

}

void updatePlayerFromCameraDetour(void *camera, void *component, void *player) {
    if (g_origUpdatePlayerFromCamera)
        g_origUpdatePlayerFromCamera(camera, component, player);

    if (!g_cullEnabled.load(std::memory_order_relaxed)) return;

    if (!g_playerValid.exchange(true)) {
        if (g_logger)
            g_logger->info("local player found at 0x{:x}", reinterpret_cast<std::uintptr_t>(player));
        logLine(fmt::format("player found at 0x{:x}", reinterpret_cast<std::uintptr_t>(player)));
    }

    Vec3f forward{};
    const char *source = nullptr;
    if (!computeForward(camera, player, forward, source)) {
        g_forwardValid.store(false, std::memory_order_relaxed);
        if (!g_loggedForwardOff.exchange(true)) {
            if (g_logger) g_logger->warn("camera direction unavailable, backface culling stays off");
            logLine("backface off (no camera direction)");
        }
        return;
    }

    g_forwardX.store(forward.x, std::memory_order_relaxed);
    g_forwardY.store(forward.y, std::memory_order_relaxed);
    g_forwardZ.store(forward.z, std::memory_order_relaxed);
    g_forwardValid.store(true, std::memory_order_relaxed);
    if (!g_loggedForwardState.exchange(true)) {
        if (g_logger)
            g_logger->info("backface culling active via {} (forward {:.2f} {:.2f} {:.2f})", source,
                           forward.x, forward.y, forward.z);
        logLine(fmt::format("backface active via {} forward={:.2f},{:.2f},{:.2f}", source,
                            forward.x, forward.y, forward.z));
    }
}

void actorRenderDetour(void *self, void *renderContext, void *actor, void *position, void *rotation,
                       int ignoreLighting) {
    const auto callIndex = g_calls.fetch_add(1, std::memory_order_relaxed) + 1;
    if (callIndex <= 6) {
        // Temporary tracing: confirm the hook really receives actors.
        Vec3f center{};
        float radius = 0.0f;
        const bool plausible = plausiblePointer(reinterpret_cast<std::uintptr_t>(actor));
        const bool hasBounds = plausible && actorBounds(actor, center, radius);
        const bool isPlayer = (plausible && g_actorIsPlayer) ? g_actorIsPlayer(actor) : false;
        const float dx = center.x - g_camX.load(std::memory_order_relaxed);
        const float dy = center.y - g_camY.load(std::memory_order_relaxed);
        const float dz = center.z - g_camZ.load(std::memory_order_relaxed);
        const float distance = hasBounds ? std::sqrt(dx * dx + dy * dy + dz * dz) : -1.0f;
        logLine(fmt::format(
            "call#{} self=0x{:x} actor=0x{:x} plausible={} isPlayer={} bounds={} dist={:.1f} "
            "center=({:.1f},{:.1f},{:.1f}) pos=0x{:x} rot=0x{:x}",
            callIndex, reinterpret_cast<std::uintptr_t>(self),
            reinterpret_cast<std::uintptr_t>(actor), plausible, isPlayer, hasBounds, distance,
            center.x, center.y, center.z, reinterpret_cast<std::uintptr_t>(position),
            reinterpret_cast<std::uintptr_t>(rotation)));
    }

    bool behind = false;
    const bool cull = g_cullEnabled.load(std::memory_order_relaxed) &&
                      g_cameraValid.load(std::memory_order_relaxed) &&
                      g_worldRenderDepth.load(std::memory_order_relaxed) > 0 &&
                      shouldCull(actor, behind);

    if (cull) {
        g_culled.fetch_add(1, std::memory_order_relaxed);
        if (behind) g_culledBehind.fetch_add(1, std::memory_order_relaxed);
        if (!g_loggedFirstCull.exchange(true)) {
            const auto cap = g_capBlocks.load(std::memory_order_relaxed);
            if (g_logger) g_logger->info("first entity culled (cap {} blocks)", cap);
            logLine(fmt::format("first cull, cap={} blocks", cap));
        }
        maybeLogStats();
        return;
    }

    g_rendered.fetch_add(1, std::memory_order_relaxed);
    maybeLogStats();
    if (g_origActorRender) g_origActorRender(self, renderContext, actor, position, rotation, ignoreLighting);
}

} // namespace

LeviBoostMod &LeviBoostMod::instance() {
    static LeviBoostMod instance;
    return instance;
}

LeviBoostMod::LeviBoostMod() : mSelf(*ll::mod::NativeMod::current()) {}

bool LeviBoostMod::load() {
    auto &self = getSelf();
    self.getLogger().debug("Loading...");

    std::error_code ec;
    std::filesystem::create_directories(self.getDataDir(), ec);
    if (ec) {
        self.getLogger().error("Failed to create data directory {}: {}", self.getDataDir().string(),
                               ec.message());
        return false;
    }

    std::filesystem::create_directories(self.getConfigDir(), ec);
    if (ec) {
        self.getLogger().error("Failed to create config directory {}: {}",
                               self.getConfigDir().string(), ec.message());
        return false;
    }

    mConfigFile.emplace();
    if (!mConfigFile->load()) {
        self.getLogger().warn("Failed to load typed config");
        return false;
    }
    mConfig = mConfigFile->value();

    g_logPath = (self.getDataDir() / "leviboost.log").string();
    logLine(fmt::format("loaded {} {} (enabled={} distance={} cullPlayers={} cullBehind={} logStats={})",
                        self.getName(), self.getVersion(), mConfig.enabled, mConfig.distance,
                        mConfig.cullPlayers, mConfig.cullBehind, mConfig.logStats));

    self.getLogger().info("Loaded {} from {}", self.getName(), self.getModDir().string());
    return true;
}

bool LeviBoostMod::enable() {
    auto &self = getSelf();
    g_logger = &self.getLogger();

    if (!mConfig.enabled) {
        self.getLogger().info("leviboost is disabled by config");
        return true;
    }

    publishConfig();

    if (tryInstall()) return true;

    self.getLogger().info("libminecraftpe.so is not loaded yet, waiting for it");
    startWatcher();
    return true;
}

bool LeviBoostMod::disable() {
    getSelf().getLogger().debug("Disabling...");
    g_cullEnabled.store(false, std::memory_order_relaxed);
    stopWatcher();
    teardown();
    return true;
}

bool LeviBoostMod::unload() {
    getSelf().getLogger().debug("Unloading...");
    g_cullEnabled.store(false, std::memory_order_relaxed);
    stopWatcher();
    teardown();
    logLine("unloaded");
    {
        const std::lock_guard lock(g_logMutex);
        g_logPath.clear();
    }
    g_logger = nullptr;
    mConfigFile.reset();
    return true;
}

void LeviBoostMod::publishConfig() {
    g_cullEnabled.store(mConfig.enabled, std::memory_order_relaxed);
    g_cullPlayers.store(mConfig.cullPlayers, std::memory_order_relaxed);
    g_cullBehind.store(mConfig.cullBehind, std::memory_order_relaxed);
    g_logStats.store(mConfig.logStats, std::memory_order_relaxed);
    g_capBlocks.store(std::clamp(mConfig.distance, 16, 192), std::memory_order_relaxed);
}

bool LeviBoostMod::tryInstall() {
    const std::lock_guard lock(mInstallMutex);
    if (mInstalled.load(std::memory_order_acquire)) return true;
    if (mGiveUp.load(std::memory_order_acquire)) return true;

    void *minecraft = dlopen(sig::kMinecraftLibrary.data(), RTLD_NOW | RTLD_NOLOAD);
    if (!minecraft) return false;
    dlclose(minecraft);

    if (!installHooks()) {
        mGiveUp.store(true, std::memory_order_release);
        return true;
    }

    return true;
}

bool LeviBoostMod::installHooks() {
    auto &logger = getSelf().getLogger();

    const auto renderLevel =
        pl::memory::resolveSignature(sig::kRenderLevel, sig::kMinecraftLibrary);

    // Another mod (Arke) hooks this function first and overwrites its entry, so
    // the entry signature no longer matches at runtime. Prefer bytes inside the
    // function body (untouched by entry patches) and walk back to the entry.
    bool actorRenderViaBody = false;
    auto actorRender =
        pl::memory::resolveSignature(sig::kActorRenderDispatcherBody, sig::kMinecraftLibrary);
    if (actorRender > sig::kActorRenderDispatcherBodyOffset) {
        actorRender -= sig::kActorRenderDispatcherBodyOffset;
        actorRenderViaBody = true;
    } else {
        actorRender =
            pl::memory::resolveSignature(sig::kActorRenderDispatcherRender, sig::kMinecraftLibrary);
    }

    const auto actorIsPlayer =
        pl::memory::resolveSignature(sig::kActorIsPlayer, sig::kMinecraftLibrary);

    const auto updatePlayerFromCamera =
        pl::memory::resolveSignature(sig::kUpdatePlayerFromCamera, sig::kMinecraftLibrary);

    logger.info("signatures: renderLevel={:#x} actorRender={:#x}{} isPlayer={:#x} camera={:#x}",
                renderLevel, actorRender, actorRenderViaBody ? " (body)" : "", actorIsPlayer,
                updatePlayerFromCamera);
    logLine(fmt::format(
        "signatures: renderLevel=0x{:x} actorRender=0x{:x}{} isPlayer=0x{:x} camera=0x{:x}",
        renderLevel, actorRender, actorRenderViaBody ? " (body)" : "", actorIsPlayer,
        updatePlayerFromCamera));

    if (!renderLevel || !actorRender) {
        logger.error("Signature scan failed (renderLevel={:#x}, actorRender={:#x})", renderLevel,
                     actorRender);
        logLine(fmt::format("signature scan failed renderLevel=0x{:x} actorRender=0x{:x}",
                            renderLevel, actorRender));
        return false;
    }

    if (!actorIsPlayer)
        logger.warn("isPlayer signature missing, other players will not be protected");

    g_actorIsPlayer = reinterpret_cast<ActorIsPlayerFn>(actorIsPlayer);

    mRenderLevelHook.emplace(reinterpret_cast<void *>(renderLevel),
                             reinterpret_cast<void *>(&renderLevelDetour),
                             reinterpret_cast<void **>(&g_origRenderLevel));
    if (!mRenderLevelHook->installed()) {
        logger.error("Failed to hook LevelRenderer::render");
        mRenderLevelHook.reset();
        return false;
    }

    mActorRenderHook.emplace(reinterpret_cast<void *>(actorRender),
                             reinterpret_cast<void *>(&actorRenderDetour),
                             reinterpret_cast<void **>(&g_origActorRender));
    if (!mActorRenderHook->installed()) {
        logger.error("Failed to hook ActorRenderDispatcher::render");
        mActorRenderHook.reset();
        mRenderLevelHook.reset();
        return false;
    }

    // Optional: camera look direction for backface culling. Without it the mod
    // still culls by distance, only the behind-camera pass stays off.
    if (updatePlayerFromCamera) {
        mUpdatePlayerCameraHook.emplace(reinterpret_cast<void *>(updatePlayerFromCamera),
                                        reinterpret_cast<void *>(&updatePlayerFromCameraDetour),
                                        reinterpret_cast<void **>(&g_origUpdatePlayerFromCamera));
        if (mUpdatePlayerCameraHook->installed()) {
            logger.info("camera direction hook installed");
        } else {
            mUpdatePlayerCameraHook.reset();
            logger.warn("Failed to hook UpdatePlayerFromCamera, backface culling stays off");
        }
    } else {
        logger.warn("UpdatePlayerFromCamera signature missing, backface culling stays off");
    }

    publishConfig();
    mInstalled.store(true, std::memory_order_release);
    const auto cap = g_capBlocks.load(std::memory_order_relaxed);
    const bool includePlayers = g_cullPlayers.load(std::memory_order_relaxed);
    logger.info("entity distance culling active (cap {} blocks, players {})", cap,
                includePlayers ? "included" : "protected");
    logLine(fmt::format("hooks installed (cap={} players={})", cap,
                        includePlayers ? "included" : "protected"));

    // Temporary debug dump, run once in the background.
    const auto dumpPath = (getSelf().getDataDir() / "mcpe_dump.bin").string();
    if (!std::filesystem::exists(dumpPath)) {
        std::thread([dumpPath] { dumpMinecraftLibrary(dumpPath); }).detach();
    }
    return true;
}

void LeviBoostMod::teardown() {
    const std::lock_guard lock(mInstallMutex);
    mUpdatePlayerCameraHook.reset();
    mActorRenderHook.reset();
    mRenderLevelHook.reset();
    mInstalled.store(false, std::memory_order_release);
    g_origUpdatePlayerFromCamera = nullptr;
    g_origActorRender = nullptr;
    g_origRenderLevel = nullptr;
    g_cameraValid.store(false, std::memory_order_relaxed);
    g_playerValid.store(false, std::memory_order_relaxed);
    g_forwardValid.store(false, std::memory_order_relaxed);
}

void LeviBoostMod::startWatcher() {
    if (mWatcher.joinable()) return;
    mStopWatcher.store(false, std::memory_order_release);
    mWatcher = std::thread([this] {
        while (!mStopWatcher.load(std::memory_order_acquire)) {
            if (tryInstall() || mGiveUp.load(std::memory_order_acquire)) return;
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
        }
    });
}

void LeviBoostMod::stopWatcher() {
    mStopWatcher.store(true, std::memory_order_release);
    if (mWatcher.joinable()) mWatcher.join();
}

} // namespace leviboost
