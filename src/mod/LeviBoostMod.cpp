#include "mod/LeviBoostMod.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <dlfcn.h>
#include <filesystem>
#include <fstream>
#include <fmt/format.h>
#include <mutex>
#include <string>
#include <thread>

#include "mod/GameOffsets.h"
#include "mod/Signatures.h"

#include <pl/Mod.hpp>
#include <pl/memory/Signature.hpp>

namespace leviboost {
namespace {

using RenderLevelFn = void (*)(void *levelRenderer, void *screenContext, void *view);
using ActorRenderFn = void (*)(void *self, void *renderContext, void *actor, void *position,
                               void *rotation, void *extra, int flag);
using ActorIsPlayerFn = bool (*)(void *actor);
using UpdatePlayerFromCameraFn = void (*)(void *camera, void *component, void *player);
using SetupFogPlayerFn = void (*)(void *_this, void *screenContext, float a3);
// x1 packs the requested chunk radius in the low 32 bits and the max-radius
// byte in bits 32-39.
using RequestChunkRadiusCtorFn = void (*)(void *self, std::uint64_t radiusAndMax);
using ChunkRadiusUpdatedCtorFn = void (*)(void *self, int radius);
using ChunkRadiusUpdateFn = void (*)(void *self, int requested, int extra);
using MaxChunkRadiusFn = int (*)(void *self);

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
SetupFogPlayerFn g_origSetupFogPlayer = nullptr;
RequestChunkRadiusCtorFn g_origRequestChunkRadiusCtor = nullptr;
ChunkRadiusUpdatedCtorFn g_origChunkRadiusUpdatedCtor = nullptr;
ChunkRadiusUpdateFn g_origChunkRadiusUpdate = nullptr;
MaxChunkRadiusFn g_origMaxChunkRadius = nullptr;

std::atomic<bool> g_cullEnabled{false};
std::atomic<bool> g_cullPlayers{false};
std::atomic<bool> g_cullBehind{true};
std::atomic<bool> g_disableVsync{false};
std::atomic<bool> g_logStats{false};
std::atomic<int> g_capBlocks{64};
std::atomic<float> g_fogScale{1.0f};
std::atomic<bool> g_loggedFog{false};
std::atomic<int> g_renderDistance{0};
std::atomic<bool> g_loggedRadius{false};
std::atomic<bool> g_loggedGranted{false};
std::atomic<bool> g_loggedServerRadius{false};
std::atomic<bool> g_loggedOptionDump{false};
std::atomic<bool> g_loggedMaxRadius{false};
void logLine(const std::string &line);

using EglSwapBuffersFn = int (*)(void *, void *);
using EglSwapIntervalFn = int (*)(void *, int);

EglSwapBuffersFn g_eglSwapBuffers = nullptr;
EglSwapBuffersFn g_origEglSwapBuffers = nullptr;
EglSwapIntervalFn g_eglSwapInterval = nullptr;
std::atomic<bool> g_loggedVsync{false};

bool resolveEgl() {
    if (g_eglSwapBuffers && g_eglSwapInterval) return true;
    void *egl = dlopen("libEGL.so", RTLD_NOW | RTLD_NOLOAD);
    if (!egl) egl = dlopen("libEGL.so", RTLD_NOW);
    if (!egl) return false;
    g_eglSwapBuffers = reinterpret_cast<EglSwapBuffersFn>(dlsym(egl, "eglSwapBuffers"));
    g_eglSwapInterval = reinterpret_cast<EglSwapIntervalFn>(dlsym(egl, "eglSwapInterval"));
    return g_eglSwapBuffers && g_eglSwapInterval;
}

// Hooking eglSwapBuffers gives us the real EGLDisplay on the thread that
// actually owns the EGL context (renderLevel may run elsewhere).
int eglSwapBuffersDetour(void *display, void *surface) {
    if (g_disableVsync.load(std::memory_order_relaxed) && g_eglSwapInterval) {
        const int rc = g_eglSwapInterval(display, 0);
        if (!g_loggedVsync.exchange(true))
            logLine(fmt::format("vsync: swap interval 0 rc={} display=0x{:x}", rc,
                                reinterpret_cast<std::uintptr_t>(display)));
    }
    if (g_origEglSwapBuffers) return g_origEglSwapBuffers(display, surface);
    return 0;
}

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

void requestChunkRadiusCtorDetour(void *self, std::uint64_t radiusAndMax) {
    const int radius = g_renderDistance.load(std::memory_order_relaxed);
    if (radius > 0) {
        radiusAndMax = (radiusAndMax & 0xffffffff00000000ull) |
                       static_cast<std::uint32_t>(
                           std::clamp(radius, 2, 64));
        if (!g_loggedRadius.exchange(true)) {
            if (g_logger) g_logger->info("render distance requested: {} chunks", radius);
            logLine(fmt::format("render distance requested: {} chunks", radius));
        }
    }
    if (g_origRequestChunkRadiusCtor) g_origRequestChunkRadiusCtor(self, radiusAndMax);
}

void chunkRadiusUpdatedCtorDetour(void *self, int radius) {
    if (!g_loggedGranted.exchange(true)) {
        if (g_logger) g_logger->info("server granted chunk radius: {}", radius);
        logLine(fmt::format("server granted chunk radius: {}", radius));
    }
    if (g_origChunkRadiusUpdatedCtor) g_origChunkRadiusUpdatedCtor(self, radius);
}

int maxChunkRadiusDetour(void *self) {
    const int orig = g_origMaxChunkRadius ? g_origMaxChunkRadius(self) : 0;
    const int rd = g_renderDistance.load(std::memory_order_relaxed);
    if (!g_loggedMaxRadius.exchange(true)) {
        std::string chain = fmt::format("client max chunk radius: orig {} self 0x{:x}", orig,
                                        reinterpret_cast<std::uintptr_t>(self));
        if (self && (reinterpret_cast<std::uintptr_t>(self) & 7) == 0) {
            auto *p = reinterpret_cast<std::uintptr_t *>(self);
            void *obj = reinterpret_cast<void *>(p[0xcc0 / 8]);
            chain += fmt::format(" cc0 0x{:x}", reinterpret_cast<std::uintptr_t>(obj));
            if (obj && (reinterpret_cast<std::uintptr_t>(obj) & 7) == 0) {
                void **vt = *reinterpret_cast<void ***>(obj);
                chain += fmt::format(" vt 0x{:x}", reinterpret_cast<std::uintptr_t>(vt));
                if (vt) {
                    using GetObjFn = void *(*)(void *);
                    auto getObj = reinterpret_cast<GetObjFn>(
                        *reinterpret_cast<void **>(reinterpret_cast<std::uintptr_t>(vt) + 0x4a8));
                    if (getObj) {
                        void *obj2 = getObj(obj);
                        chain += fmt::format(" obj2 0x{:x}", reinterpret_cast<std::uintptr_t>(obj2));
                        if (obj2 && (reinterpret_cast<std::uintptr_t>(obj2) & 7) == 0) {
                            void **vt2 = *reinterpret_cast<void ***>(obj2);
                            chain += fmt::format(" vt2 0x{:x}", reinterpret_cast<std::uintptr_t>(vt2));
                            if (vt2) {
                                auto getInt = reinterpret_cast<MaxChunkRadiusFn>(
                                    *reinterpret_cast<void **>(
                                        reinterpret_cast<std::uintptr_t>(vt2) + 0x68));
                                if (getInt) chain += fmt::format(" int {}", getInt(obj2));
                            }
                            auto *data = reinterpret_cast<std::uintptr_t *>(
                                reinterpret_cast<std::uintptr_t>(obj2) + 0x1ac8);
                            chain += fmt::format(" data 0x{:x}", *data);
                            if (*data & 3) {
                                // not an int array
                            } else if (*data > 0x1000) {
                                int *field = reinterpret_cast<int *>(*data - 4);
                                chain += fmt::format(" field {}", *field);
                                if (rd > 0 && *field >= 0 && *field < 4096) {
                                    *field = std::clamp(rd, 5, 64);
                                    chain += fmt::format("->{}", *field);
                                }
                            }
                            std::string dump;
                            for (std::size_t off = 0x1a00; off < 0x1b40; off += 4) {
                                const int v = *reinterpret_cast<int *>(
                                    reinterpret_cast<std::uintptr_t>(obj2) + off);
                                if (v != 0) dump += fmt::format("{:x}={} ", off, v);
                            }
                            logLine("opt2 dump " + dump);
                        }
                    }
                }
            }
        }
        logLine(chain);
    }
    if (rd > 0 && orig >= 0 && orig < 4096) {
        const int target = std::clamp(rd, 5, 64);
        if (self && (reinterpret_cast<std::uintptr_t>(self) & 7) == 0) {
            auto *p = reinterpret_cast<std::uintptr_t *>(self);
            void *obj = reinterpret_cast<void *>(p[0xcc0 / 8]);
            if (obj && (reinterpret_cast<std::uintptr_t>(obj) & 7) == 0) {
                void **vt = *reinterpret_cast<void ***>(obj);
                if (vt) {
                    using GetObjFn = void *(*)(void *);
                    auto getObj = reinterpret_cast<GetObjFn>(
                        *reinterpret_cast<void **>(reinterpret_cast<std::uintptr_t>(vt) + 0x4a8));
                    void *obj2 = getObj ? getObj(obj) : nullptr;
                    if (obj2 && (reinterpret_cast<std::uintptr_t>(obj2) & 7) == 0) {
                        auto *data = reinterpret_cast<std::uintptr_t *>(
                            reinterpret_cast<std::uintptr_t>(obj2) + 0x1ac8);
                        if (!(*data & 3) && *data > 0x1000) {
                            int *field = reinterpret_cast<int *>(*data - 4);
                            if (*field >= 0 && *field < 4096) *field = target;
                        }
                    }
                }
            }
        }
        return target;
    }
    return orig;
}

void chunkRadiusUpdateDetour(void *self, int requested, int extra) {
    const int rd = g_renderDistance.load(std::memory_order_relaxed);
    if (rd > 0 && self && (reinterpret_cast<std::uintptr_t>(self) & 7) == 0) {
        auto *maxBase = reinterpret_cast<int *>(reinterpret_cast<std::uintptr_t>(self) + 0xd10);
        const int curMax = *maxBase;
        if (curMax >= 0 && curMax < 4096) {
            if (curMax < rd) *maxBase = rd;
            if (requested < rd) requested = rd;
            if (!g_loggedServerRadius.exchange(true)) {
                const auto line = fmt::format(
                    "server chunk radius: max {}->{} requested {} extra {}", curMax, *maxBase,
                    requested, extra);
                if (g_logger) g_logger->info("{}", line);
                logLine(line);
            }
        }
    }
    if (!g_loggedOptionDump.exchange(true) && self && (reinterpret_cast<std::uintptr_t>(self) & 7) == 0) {
        auto *p = *reinterpret_cast<void **>(reinterpret_cast<std::uintptr_t>(self) + 0x1f0);
        if (p && (reinterpret_cast<std::uintptr_t>(p) & 7) == 0) {
            auto *vt = *reinterpret_cast<void **>(p);
            if (vt) {
                using GetterFn = void *(*)(void *);
                auto getter = reinterpret_cast<GetterFn>(
                    *reinterpret_cast<void **>(reinterpret_cast<std::uintptr_t>(vt) + 0x570));
                if (getter) {
                    void *options = getter(p);
                    if (options && (reinterpret_cast<std::uintptr_t>(options) & 7) == 0) {
                        std::string dump;
                        for (std::size_t off = 0; off < 0x600; off += 4) {
                            const int v = *reinterpret_cast<int *>(
                                reinterpret_cast<std::uintptr_t>(options) + off);
                            if (v != 0) {
                                dump += fmt::format("{:x}={} ", off, v);
                                if (dump.size() > 2800) {
                                    logLine("optdump " + dump);
                                    dump.clear();
                                }
                            }
                        }
                        if (!dump.empty()) logLine("optdump " + dump);
                        logLine(fmt::format("optptr 0x{:x}", reinterpret_cast<std::uintptr_t>(options)));
                    }
                }
            }
        }
    }
    if (g_origChunkRadiusUpdate) g_origChunkRadiusUpdate(self, requested, extra);
}

void setupFogPlayerDetour(void *_this, void *screenContext, float a3) {
    if (g_origSetupFogPlayer) g_origSetupFogPlayer(_this, screenContext, a3);
    const float scale = g_fogScale.load(std::memory_order_relaxed);
    if (scale <= 1.001f || !_this || (reinterpret_cast<std::uintptr_t>(_this) & 7) != 0) return;
    const auto base = reinterpret_cast<std::uintptr_t>(_this);
    auto *start = reinterpret_cast<float *>(base + offsets::kBaseFogStart);
    auto *end = reinterpret_cast<float *>(base + offsets::kBaseFogEnd);
    auto *density = reinterpret_cast<float *>(base + offsets::kFogDensityMax);
    const float s = *start, e = *end, d = *density;
    if (!std::isfinite(s) || !std::isfinite(e) || !std::isfinite(d) || s <= 0.0f || e <= 0.0f ||
        s > 1.0e7f || e > 1.0e7f || d < 0.0f || d > 1.0f)
        return;
    *start = std::min(s * scale, 1.0e8f);
    *end = std::min(e * scale, 1.0e8f);
    *density = d / scale;
    if (!g_loggedFog.exchange(true)) {
        if (g_logger) g_logger->info("fog scaled x{:.1f} start {:.0f}->{:.0f} end {:.0f}->{:.0f}",
                                     scale, s, *start, e, *end);
        logLine(fmt::format("fog scaled x{:.1f} start={:.0f}->{:.0f} end={:.0f}->{:.0f}", scale, s,
                            *start, e, *end));
    }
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
                       void *extra, int flag) {
    g_calls.fetch_add(1, std::memory_order_relaxed);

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
    if (g_origActorRender)
        g_origActorRender(self, renderContext, actor, position, rotation, extra, flag);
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
    logLine(fmt::format(
        "loaded {} {} (enabled={} distance={} cullPlayers={} cullBehind={} disableVsync={} "
        "fogScale={} renderDistance={} logStats={})",
        self.getName(), self.getVersion(), mConfig.enabled, mConfig.distance, mConfig.cullPlayers,
        mConfig.cullBehind, mConfig.disableVsync, mConfig.fogScale, mConfig.renderDistance,
        mConfig.logStats));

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
    g_disableVsync.store(mConfig.disableVsync, std::memory_order_relaxed);
    g_logStats.store(mConfig.logStats, std::memory_order_relaxed);
    g_capBlocks.store(std::clamp(mConfig.distance, 16, 192), std::memory_order_relaxed);
    g_fogScale.store(std::clamp(mConfig.fogScale, 1.0f, 16.0f), std::memory_order_relaxed);
    g_renderDistance.store(std::clamp(mConfig.renderDistance, 0, 64), std::memory_order_relaxed);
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

    // Prefer the real entry. If another mod already patched the entry bytes, fall
    // back to untouched instructions inside the function body and walk back.
    bool actorRenderViaBody = false;
    auto actorRender =
        pl::memory::resolveSignature(sig::kActorRenderDispatcherRender, sig::kMinecraftLibrary);
    if (!actorRender) {
        actorRender =
            pl::memory::resolveSignature(sig::kActorRenderDispatcherBody, sig::kMinecraftLibrary);
        if (actorRender > sig::kActorRenderDispatcherBodyOffset) {
            actorRender -= sig::kActorRenderDispatcherBodyOffset;
            actorRenderViaBody = true;
        } else {
            actorRender = 0;
        }
    }

    const auto actorIsPlayer =
        pl::memory::resolveSignature(sig::kActorIsPlayer, sig::kMinecraftLibrary);

    const auto updatePlayerFromCamera =
        pl::memory::resolveSignature(sig::kUpdatePlayerFromCamera, sig::kMinecraftLibrary);

    const auto setupFogPlayer =
        pl::memory::resolveSignature(sig::kSetupFogPlayer, sig::kMinecraftLibrary);

    const auto requestChunkRadiusCtor =
        pl::memory::resolveSignature(sig::kRequestChunkRadiusCtor, sig::kMinecraftLibrary);

    const auto chunkRadiusUpdatedCtor = pl::memory::resolveSignature(
        sig::kChunkRadiusUpdatedCtor, sig::kMinecraftLibrary);
    const auto chunkRadiusUpdate =
        pl::memory::resolveSignature(sig::kChunkRadiusUpdate, sig::kMinecraftLibrary);
    const auto maxChunkRadius =
        pl::memory::resolveSignature(sig::kMaxChunkRadiusGetter, sig::kMinecraftLibrary);

    logger.info(
        "signatures: renderLevel={:#x} actorRender={:#x}{} isPlayer={:#x} camera={:#x} fog={:#x} "
        "chunkRadius={:#x}",
        renderLevel, actorRender, actorRenderViaBody ? " (body)" : "", actorIsPlayer,
        updatePlayerFromCamera, setupFogPlayer, requestChunkRadiusCtor);
    logLine(fmt::format(
        "signatures: renderLevel=0x{:x} actorRender=0x{:x}{} isPlayer=0x{:x} camera=0x{:x} "
        "fog=0x{:x} chunkRadius=0x{:x}",
        renderLevel, actorRender, actorRenderViaBody ? " (body)" : "", actorIsPlayer,
        updatePlayerFromCamera, setupFogPlayer, requestChunkRadiusCtor));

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

    // Optional: fog distance scaling.
    if (setupFogPlayer) {
        mFogHook.emplace(reinterpret_cast<void *>(setupFogPlayer),
                         reinterpret_cast<void *>(&setupFogPlayerDetour),
                         reinterpret_cast<void **>(&g_origSetupFogPlayer));
        if (mFogHook->installed()) {
            logger.info("fog hook installed");
            logLine("fog hook installed");
        } else {
            mFogHook.reset();
            g_origSetupFogPlayer = nullptr;
            logger.warn("Failed to hook SetupFogPlayer, fog stays vanilla");
            logLine("fog hook failed");
        }
    } else {
        logger.warn("SetupFogPlayer signature missing, fog stays vanilla");
        logLine("fog signature missing");
    }

    // Optional: override the chunk radius requested from the (local) server.
    if (requestChunkRadiusCtor) {
        mChunkRadiusHook.emplace(reinterpret_cast<void *>(requestChunkRadiusCtor),
                                 reinterpret_cast<void *>(&requestChunkRadiusCtorDetour),
                                 reinterpret_cast<void **>(&g_origRequestChunkRadiusCtor));
        if (mChunkRadiusHook->installed()) {
            logger.info("chunk radius hook installed");
            logLine("chunk radius hook installed");
        } else {
            mChunkRadiusHook.reset();
            g_origRequestChunkRadiusCtor = nullptr;
            logger.warn("Failed to hook RequestChunkRadiusPacket, distance stays vanilla");
            logLine("chunk radius hook failed");
        }
    } else {
        logger.warn("RequestChunkRadius signature missing, distance stays vanilla");
        logLine("chunk radius signature missing");
    }

    if (chunkRadiusUpdatedCtor) {
        mChunkRadiusUpdatedHook.emplace(reinterpret_cast<void *>(chunkRadiusUpdatedCtor),
                                        reinterpret_cast<void *>(&chunkRadiusUpdatedCtorDetour),
                                        reinterpret_cast<void **>(&g_origChunkRadiusUpdatedCtor));
        if (!mChunkRadiusUpdatedHook->installed()) {
            mChunkRadiusUpdatedHook.reset();
            g_origChunkRadiusUpdatedCtor = nullptr;
            logger.warn("Failed to hook ChunkRadiusUpdatedPacket");
        } else {
            logLine("chunk radius grant hook installed");
        }
    } else {
        logLine("chunk radius grant signature missing");
    }
    if (chunkRadiusUpdate) {
        mChunkRadiusUpdateHook.emplace(reinterpret_cast<void *>(chunkRadiusUpdate),
                                       reinterpret_cast<void *>(&chunkRadiusUpdateDetour),
                                       reinterpret_cast<void **>(&g_origChunkRadiusUpdate));
        if (!mChunkRadiusUpdateHook->installed()) {
            mChunkRadiusUpdateHook.reset();
            g_origChunkRadiusUpdate = nullptr;
            logger.warn("Failed to hook chunk radius server handler");
        } else {
            logLine("chunk radius server hook installed");
        }
    } else {
        logLine("chunk radius server signature missing");
    }
    if (maxChunkRadius) {
        mMaxChunkRadiusHook.emplace(reinterpret_cast<void *>(maxChunkRadius),
                                    reinterpret_cast<void *>(&maxChunkRadiusDetour),
                                    reinterpret_cast<void **>(&g_origMaxChunkRadius));
        if (mMaxChunkRadiusHook->installed()) {
            logLine(fmt::format("max chunk radius hook installed 0x{:x}", maxChunkRadius));
        } else {
            mMaxChunkRadiusHook.reset();
            g_origMaxChunkRadius = nullptr;
            logLine("max chunk radius hook failed");
        }
    } else {
        logLine("max chunk radius signature missing");
    }

    // Optional: vsync override via the system EGL library.
    if (resolveEgl()) {
        mEglSwapHook.emplace(reinterpret_cast<void *>(g_eglSwapBuffers),
                             reinterpret_cast<void *>(&eglSwapBuffersDetour),
                             reinterpret_cast<void **>(&g_origEglSwapBuffers));
        if (!mEglSwapHook->installed()) {
            mEglSwapHook.reset();
            g_origEglSwapBuffers = nullptr;
            logger.warn("Failed to hook eglSwapBuffers, vsync override unavailable");
            logLine("egl hook failed");
        } else {
            logger.info("EGL swap hook installed");
            logLine("egl swap hook installed");
        }
    } else {
        logger.warn("libEGL symbols missing, vsync override unavailable");
        logLine("libEGL symbols missing");
    }

    publishConfig();
    mInstalled.store(true, std::memory_order_release);
    const auto cap = g_capBlocks.load(std::memory_order_relaxed);
    const bool includePlayers = g_cullPlayers.load(std::memory_order_relaxed);
    logger.info("entity distance culling active (cap {} blocks, players {})", cap,
                includePlayers ? "included" : "protected");
    logLine(fmt::format("hooks installed (cap={} players={})", cap,
                        includePlayers ? "included" : "protected"));
    return true;
}

void LeviBoostMod::teardown() {
    const std::lock_guard lock(mInstallMutex);
    mEglSwapHook.reset();
    mUpdatePlayerCameraHook.reset();
    mFogHook.reset();
    mChunkRadiusHook.reset();
    mChunkRadiusUpdatedHook.reset();
    mChunkRadiusUpdateHook.reset();
    mMaxChunkRadiusHook.reset();
    mActorRenderHook.reset();
    mRenderLevelHook.reset();
    mInstalled.store(false, std::memory_order_release);
    g_origEglSwapBuffers = nullptr;
    g_origUpdatePlayerFromCamera = nullptr;
    g_origSetupFogPlayer = nullptr;
    g_origRequestChunkRadiusCtor = nullptr;
    g_origChunkRadiusUpdatedCtor = nullptr;
    g_origChunkRadiusUpdate = nullptr;
    g_origMaxChunkRadius = nullptr;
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
