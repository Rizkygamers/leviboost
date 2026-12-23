#pragma once

#include <string>

namespace leviboost {

using FrameGenLogFn = void (*)(const std::string &);

// Registers a logger used for one-off status/error lines.
void frameGenSetLog(FrameGenLogFn fn);

// Enables/disables single-swap motion synthesis. Safe to call from any thread.
void frameGenSetEnabled(bool enabled);

// Called from the camera hook with the current look direction.
void frameGenUpdateCamera(bool valid, float x, float y, float z);

// Updates the vertical FOV (degrees) used to scale camera motion.
void frameGenSetFov(float degrees);

// Called instead of eglSwapBuffers. When enabled, rewrites the backbuffer with
// a synthesized in-between frame and presents it once (no extra swap, so no
// SurfaceFlinger judder). Returns the swap result.
int frameGenSwap(void *display, void *surface, int (*swapBuffers)(void *, void *));

} // namespace leviboost