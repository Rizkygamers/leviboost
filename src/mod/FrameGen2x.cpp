#include "mod/FrameGen2x.h"

#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <dlfcn.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <mutex>

namespace leviboost {
namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kSceneCutRadians = 0.73f; // ~42 deg, same as LeviFrameGen
constexpr float kMaxMotionUv = 0.20f;
constexpr float kPhase = 0.5f;
constexpr float kBlendWeight = 0.65f;
constexpr float kHudProtection = 0.88f;

using SwapBuffersFn = int (*)(void *, void *);
using QuerySurfaceFn = int (*)(void *, void *, int, int *);
using BindVertexArrayFn = void (*)(GLuint);

std::atomic<bool> g_enabled{false};
std::atomic<bool> g_cameraValid{false};
std::atomic<float> g_camFx{0.0f};
std::atomic<float> g_camFy{0.0f};
std::atomic<float> g_camFz{0.0f};
std::atomic<float> g_fovDeg{70.0f};
std::atomic<bool> g_failed{false};
std::atomic<bool> g_loggedActive{false};

FrameGenLogFn g_logFn = nullptr;
std::mutex g_swapMutex;

void fgLog(const std::string &line) {
    if (g_logFn) g_logFn(line);
}

void *g_eglLib = nullptr;
QuerySurfaceFn g_querySurface = nullptr;
BindVertexArrayFn g_bindVao = nullptr;
bool g_eglResolved = false;

void resolveEglHelpers() {
    if (g_eglResolved) return;
    g_eglResolved = true;
    g_eglLib = dlopen("libEGL.so", RTLD_NOW | RTLD_NOLOAD);
    if (!g_eglLib) g_eglLib = dlopen("libEGL.so", RTLD_NOW);
    void *eglGetProc = nullptr;
    if (g_eglLib) {
        g_querySurface = reinterpret_cast<QuerySurfaceFn>(dlsym(g_eglLib, "eglQuerySurface"));
        eglGetProc = dlsym(g_eglLib, "eglGetProcAddress");
        if (!eglGetProc) eglGetProc = dlsym(RTLD_DEFAULT, "eglGetProcAddress");
    }
    if (eglGetProc) {
        using GetProcFn = void *(*)(const char *);
        auto getProc = reinterpret_cast<GetProcFn>(eglGetProc);
        g_bindVao = reinterpret_cast<BindVertexArrayFn>(getProc("glBindVertexArray"));
        if (!g_bindVao)
            g_bindVao = reinterpret_cast<BindVertexArrayFn>(getProc("glBindVertexArrayOES"));
    }
}

constexpr GLuint kNoVao = 0;
constexpr GLint kVertexArrayBinding = 0x85B5;

struct GlState {
    GLint fbo = 0;
    GLint program = 0;
    GLint viewport[4] = {0, 0, 0, 0};
    GLint activeTex = GL_TEXTURE0;
    GLint tex0 = 0;
    GLint tex1 = 0;
    GLint arrayBuf = 0;
    GLint vao = 0;
    GLint attribEnabled = 0;
    GLint attribSize = 4;
    GLint attribType = GL_FLOAT;
    GLint attribNormalized = 0;
    GLint attribStride = 0;
    GLint attribBuf = 0;
    void *attribPtr = nullptr;
    GLboolean scissor = GL_FALSE;
    GLboolean blend = GL_FALSE;
    GLboolean depth = GL_FALSE;
    GLboolean cull = GL_FALSE;
    GLint blendSrcRgb = GL_ONE;
    GLint blendDstRgb = GL_ZERO;
    GLint blendSrcAlpha = GL_ONE;
    GLint blendDstAlpha = GL_ZERO;
    GLboolean colorMask[4] = {GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE};
};

void saveAttrib(GLint &enabled, GLint &size, GLint &type, GLint &normalized, GLint &stride,
                GLint &buffer, void *&ptr) {
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &enabled);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_SIZE, &size);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_TYPE, &type);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_NORMALIZED, &normalized);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_STRIDE, &stride);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &buffer);
    glGetVertexAttribPointerv(0, GL_VERTEX_ATTRIB_ARRAY_POINTER, &ptr);
}

GlState saveState() {
    GlState s;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &s.fbo);
    glGetIntegerv(GL_CURRENT_PROGRAM, &s.program);
    glGetIntegerv(GL_VIEWPORT, s.viewport);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &s.activeTex);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &s.tex0);
    glActiveTexture(GL_TEXTURE1);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &s.tex1);
    glActiveTexture(static_cast<GLenum>(s.activeTex));
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &s.arrayBuf);
    glGetIntegerv(GL_BLEND_SRC_RGB, &s.blendSrcRgb);
    glGetIntegerv(GL_BLEND_DST_RGB, &s.blendDstRgb);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &s.blendSrcAlpha);
    glGetIntegerv(GL_BLEND_DST_ALPHA, &s.blendDstAlpha);
    glGetBooleanv(GL_COLOR_WRITEMASK, s.colorMask);
    s.scissor = glIsEnabled(GL_SCISSOR_TEST);
    s.blend = glIsEnabled(GL_BLEND);
    s.depth = glIsEnabled(GL_DEPTH_TEST);
    s.cull = glIsEnabled(GL_CULL_FACE);
    if (g_bindVao) {
        glGetIntegerv(kVertexArrayBinding, &s.vao);
        g_bindVao(kNoVao);
    }
    saveAttrib(s.attribEnabled, s.attribSize, s.attribType, s.attribNormalized, s.attribStride,
               s.attribBuf, s.attribPtr);
    return s;
}

void restoreState(const GlState &s) {
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(s.fbo));
    glViewport(s.viewport[0], s.viewport[1], s.viewport[2], s.viewport[3]);
    glUseProgram(static_cast<GLuint>(s.program));
    if (s.scissor)
        glEnable(GL_SCISSOR_TEST);
    else
        glDisable(GL_SCISSOR_TEST);
    if (s.blend)
        glEnable(GL_BLEND);
    else
        glDisable(GL_BLEND);
    if (s.depth)
        glEnable(GL_DEPTH_TEST);
    else
        glDisable(GL_DEPTH_TEST);
    if (s.cull)
        glEnable(GL_CULL_FACE);
    else
        glDisable(GL_CULL_FACE);
    glBlendFuncSeparate(static_cast<GLenum>(s.blendSrcRgb), static_cast<GLenum>(s.blendDstRgb),
                        static_cast<GLenum>(s.blendSrcAlpha),
                        static_cast<GLenum>(s.blendDstAlpha));
    glColorMask(s.colorMask[0], s.colorMask[1], s.colorMask[2], s.colorMask[3]);
    glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(s.arrayBuf));
    if (s.attribEnabled) {
        glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(s.attribBuf));
        glVertexAttribPointer(0, s.attribSize, static_cast<GLenum>(s.attribType),
                              static_cast<GLboolean>(s.attribNormalized), s.attribStride,
                              s.attribPtr);
        glEnableVertexAttribArray(0);
    } else {
        glDisableVertexAttribArray(0);
    }
    glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(s.arrayBuf));
    if (g_bindVao) g_bindVao(static_cast<GLuint>(s.vao));
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(s.tex0));
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(s.tex1));
    glActiveTexture(static_cast<GLenum>(s.activeTex));
}

GLuint compileShader(GLenum type, const char *source) {
    const GLuint shader = glCreateShader(type);
    if (!shader) return 0;
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

constexpr const char *kVertexSource =
    "attribute vec2 aPos; varying vec2 vUV;"
    "void main(){ vUV = aPos * 0.5 + 0.5; gl_Position = vec4(aPos, 0.0, 1.0); }";

// Port of the motion synthesis idea from LeviFrameGen: warp both frames by the
// camera motion, skip screen-fixed UI (crosshair/hotbar) with a luma mask and
// fade the blend on high-contrast edges so ghosting stays subtle.
constexpr const char *kFragmentSource =
    "#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
    "precision highp float;\n"
    "#else\n"
    "precision mediump float;\n"
    "#endif\n"
    "varying vec2 vUV;"
    "uniform sampler2D uPrev; uniform sampler2D uCurr;"
    "uniform vec2 uMotion; uniform float uPhase;"
    "uniform float uBlend; uniform float uHudProtect;"
    "float luma(vec3 c){ return dot(c, vec3(0.299, 0.587, 0.114)); }"
    "void main(){"
    "  vec4 curU = texture2D(uCurr, vUV);"
    "  vec4 prevU = texture2D(uPrev, vUV);"
    "  float phase = clamp(uPhase, 0.0, 1.0);"
    "  vec2 uvPrev = clamp(vUV - phase * uMotion, 0.0, 1.0);"
    "  vec2 uvCur = clamp(vUV + (1.0 - phase) * uMotion, 0.0, 1.0);"
    "  vec4 prevS = texture2D(uPrev, uvPrev);"
    "  vec4 curS = texture2D(uCurr, uvCur);"
    "  float staticDiff = abs(luma(curU.rgb) - luma(prevU.rgb));"
    "  float motionDiff = abs(luma(curS.rgb) - luma(prevS.rgb));"
    "  float hudConf = clamp((motionDiff - staticDiff * 2.4) * 5.5, 0.0, 1.0);"
    "  float hudMask = hudConf * clamp(uHudProtect, 0.0, 1.0);"
    "  float edgeGuard = 1.0 - smoothstep(0.20, 0.58, motionDiff);"
    "  float w = clamp(uBlend * edgeGuard * (1.0 - hudMask), 0.0, 1.0);"
    "  vec4 synth = mix(prevS, curS, phase);"
    "  gl_FragColor = mix(curU, synth, w);"
    "}";

constexpr float kQuad[] = {-1.0f, -1.0f, 1.0f, -1.0f, -1.0f, 1.0f, 1.0f, 1.0f};

// GL objects belonging to the render thread / current EGL context.
GLuint g_program = 0;
GLint g_uPrev = -1;
GLint g_uCurr = -1;
GLint g_uMotion = -1;
GLint g_uPhase = -1;
GLint g_uBlend = -1;
GLint g_uHudProtect = -1;
GLuint g_prevTex = 0;
GLuint g_currTex = 0;
int g_width = 0;
int g_height = 0;
void *g_surface = nullptr;
bool g_havePrev = false;

bool g_havePrevForward = false;
float g_prevYaw = 0.0f;
float g_prevPitch = 0.0f;

void destroyResources() {
    if (g_prevTex) glDeleteTextures(1, &g_prevTex);
    if (g_currTex) glDeleteTextures(1, &g_currTex);
    if (g_program) glDeleteProgram(g_program);
    g_prevTex = 0;
    g_currTex = 0;
    g_program = 0;
}

bool createTexture(int w, int h, GLuint &tex) {
    glGenTextures(1, &tex);
    if (!tex) return false;
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glBindTexture(GL_TEXTURE_2D, 0);
    return glGetError() == GL_NO_ERROR;
}

bool ensureResources(void *surface, int w, int h) {
    if (g_program && g_prevTex && g_currTex && g_surface == surface && g_width == w &&
        g_height == h)
        return true;
    if (g_surface != surface) {
        // Context may have been recreated; forget old handles without deleting.
        g_program = 0;
        g_prevTex = 0;
        g_currTex = 0;
    } else {
        destroyResources();
    }
    g_havePrev = false;
    g_havePrevForward = false;
    const GlState state = saveState();
    while (glGetError() != GL_NO_ERROR) {}

    const GLuint vs = compileShader(GL_VERTEX_SHADER, kVertexSource);
    const GLuint fs = compileShader(GL_FRAGMENT_SHADER, kFragmentSource);
    GLuint prog = 0;
    bool ok = vs && fs;
    if (ok) {
        prog = glCreateProgram();
        if (prog) {
            glAttachShader(prog, vs);
            glAttachShader(prog, fs);
            glBindAttribLocation(prog, 0, "aPos");
            glLinkProgram(prog);
            GLint linked = 0;
            glGetProgramiv(prog, GL_LINK_STATUS, &linked);
            ok = linked != 0;
        } else {
            ok = false;
        }
    }
    if (vs) glDeleteShader(vs);
    if (fs) glDeleteShader(fs);
    if (!ok || !prog) {
        if (prog) glDeleteProgram(prog);
        restoreState(state);
        return false;
    }
    g_program = prog;
    g_uPrev = glGetUniformLocation(prog, "uPrev");
    g_uCurr = glGetUniformLocation(prog, "uCurr");
    g_uMotion = glGetUniformLocation(prog, "uMotion");
    g_uPhase = glGetUniformLocation(prog, "uPhase");
    g_uBlend = glGetUniformLocation(prog, "uBlend");
    g_uHudProtect = glGetUniformLocation(prog, "uHudProtect");
    if (!createTexture(w, h, g_prevTex) || !createTexture(w, h, g_currTex)) {
        destroyResources();
        restoreState(state);
        return false;
    }
    restoreState(state);
    g_width = w;
    g_height = h;
    g_surface = surface;
    return true;
}

void resetTemporalState() {
    g_havePrev = false;
    g_havePrevForward = false;
}

void drawMotionFrame(GLuint prevTex, GLuint currTex, float motionX, float motionY) {
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glViewport(0, 0, g_width, g_height);
    glUseProgram(g_program);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, prevTex);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, currTex);
    glUniform1i(g_uPrev, 0);
    glUniform1i(g_uCurr, 1);
    glUniform2f(g_uMotion, motionX, motionY);
    glUniform1f(g_uPhase, kPhase);
    glUniform1f(g_uBlend, kBlendWeight);
    glUniform1f(g_uHudProtect, kHudProtection);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, kQuad);
    glEnableVertexAttribArray(0);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

// Restores the untransformed current frame if synthesis failed mid-quad.
GLenum blitCurrent() {
    const GlState state = saveState();
    drawMotionFrame(g_currTex, g_currTex, 0.0f, 0.0f);
    const GLenum err = glGetError();
    restoreState(state);
    return err;
}

} // namespace

void frameGenSetLog(FrameGenLogFn fn) {
    g_logFn = fn;
}

void frameGenSetEnabled(bool enabled) {
    g_enabled.store(enabled, std::memory_order_relaxed);
}

void frameGenUpdateCamera(bool valid, float x, float y, float z) {
    if (!valid) {
        g_cameraValid.store(false, std::memory_order_relaxed);
        return;
    }
    g_camFx.store(x, std::memory_order_relaxed);
    g_camFy.store(y, std::memory_order_relaxed);
    g_camFz.store(z, std::memory_order_relaxed);
    g_cameraValid.store(true, std::memory_order_relaxed);
}

void frameGenSetFov(float degrees) {
    if (std::isfinite(degrees) && degrees >= 5.0f && degrees <= 175.0f)
        g_fovDeg.store(degrees, std::memory_order_relaxed);
}

int frameGenSwap(void *display, void *surface, SwapBuffersFn swapBuffers) {
    if (!swapBuffers) return 0;
    const std::lock_guard lock(g_swapMutex);
    const bool enabled = g_enabled.load(std::memory_order_relaxed);
    if (!enabled || g_failed.load(std::memory_order_relaxed)) {
        if (!enabled) resetTemporalState();
        return swapBuffers(display, surface);
    }
    resolveEglHelpers();
    int w = 0;
    int h = 0;
    if (!g_querySurface || !g_querySurface(display, surface, EGL_WIDTH, &w) ||
        !g_querySurface(display, surface, EGL_HEIGHT, &h) || w <= 0 || h <= 0 || w > 4096 ||
        h > 4096) {
        resetTemporalState();
        return swapBuffers(display, surface);
    }

    if (!ensureResources(surface, w, h)) {
        g_failed.store(true, std::memory_order_relaxed);
        fgLog("frameGen: GL resource setup failed, synthesis disabled");
        return swapBuffers(display, surface);
    }

    const bool camValid = g_cameraValid.load(std::memory_order_relaxed);
    if (!camValid) {
        resetTemporalState();
        return swapBuffers(display, surface);
    }
    const float fx = g_camFx.load(std::memory_order_relaxed);
    const float fy = g_camFy.load(std::memory_order_relaxed);
    const float fz = g_camFz.load(std::memory_order_relaxed);
    const float len = std::sqrt(fx * fx + fy * fy + fz * fz);
    if (!std::isfinite(len) || len < 0.1f) {
        resetTemporalState();
        return swapBuffers(display, surface);
    }
    const float yaw = std::atan2(fx / len, fz / len);
    const float pitch = std::asin(std::clamp(fy / len, -1.0f, 1.0f));

    bool sceneCut = !g_havePrev;
    float motionX = 0.0f;
    float motionY = 0.0f;
    if (g_havePrevForward) {
        float dyaw = yaw - g_prevYaw;
        while (dyaw > kPi) dyaw -= 2.0f * kPi;
        while (dyaw < -kPi) dyaw += 2.0f * kPi;
        const float dpitch = pitch - g_prevPitch;
        if (std::fabs(dyaw) > kSceneCutRadians || std::fabs(dpitch) > kSceneCutRadians) {
            sceneCut = true;
        } else {
            // Content displacement in UV space for the full frame interval.
            const float tanY =
                std::tan(g_fovDeg.load(std::memory_order_relaxed) * 0.5f * kPi / 180.0f);
            const float tanX = tanY * (static_cast<float>(w) / static_cast<float>(h));
            motionX = -dyaw / (2.0f * tanX);
            motionY = -dpitch / (2.0f * tanY);
            const float mag = std::sqrt(motionX * motionX + motionY * motionY);
            if (mag > kMaxMotionUv) {
                motionX *= kMaxMotionUv / mag;
                motionY *= kMaxMotionUv / mag;
            }
        }
    }

    // Capture the freshly rendered frame, then replace the backbuffer with the
    // synthesized one and let the game's own swap present it. One swap only:
    // extra swaps on Android are what caused the visible judder.
    {
        const GlState state = saveState();
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_BLEND);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_CULL_FACE);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glViewport(0, 0, w, h);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, g_currTex);
        glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, w, h);
        const GLenum err = glGetError();
        restoreState(state);
        if (err != GL_NO_ERROR) {
            g_failed.store(true, std::memory_order_relaxed);
            fgLog("frameGen: backbuffer capture failed (0x" +
                  std::to_string(static_cast<unsigned>(err)) + "), synthesis disabled");
            return swapBuffers(display, surface);
        }
    }

    if (!sceneCut) {
        const GlState state = saveState();
        drawMotionFrame(g_prevTex, g_currTex, motionX, motionY);
        const GLenum err = glGetError();
        restoreState(state);
        if (err != GL_NO_ERROR) {
            fgLog("frameGen: synthesis draw failed (0x" +
                  std::to_string(static_cast<unsigned>(err)) + "), presenting plain frame");
            blitCurrent();
        }
    }

    const int rc = swapBuffers(display, surface);

    if (!g_loggedActive.exchange(true)) {
        fgLog("frameGen: single-swap synthesis active " + std::to_string(w) + "x" +
              std::to_string(h));
    }

    std::swap(g_prevTex, g_currTex);
    g_havePrev = true;
    g_havePrevForward = true;
    g_prevYaw = yaw;
    g_prevPitch = pitch;
    return rc;
}

} // namespace leviboost