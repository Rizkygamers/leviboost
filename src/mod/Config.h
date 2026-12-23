#pragma once

#include <string_view>

#include <pl/Config.hpp>

namespace leviboost {

struct ModConfig {
    int version = 1;
    bool enabled = true;
    int distance = 64;
    bool cullPlayers = false;
    bool cullBehind = true;
    bool disableVsync = true;
    bool logStats = false;
    bool frameGen = true;
    bool cameraSmooth = true;
};

nlohmann::json makeDefaultConfigJson();
nlohmann::json makeConfigSchemaJson();

} // namespace leviboost

template <> struct pl::config::Schema<leviboost::ModConfig> {
    static constexpr std::string_view title = "LeviBoost Config";
    static constexpr std::string_view description =
        "Skips rendering entities that are far away from the camera.";

    static constexpr FieldSchema field(std::string_view name) {
        if (name == "version")
            return {.title = "Version", .readOnly = true};
        if (name == "enabled")
            return {.title = "Enabled", .description = "Turn entity distance culling on or off."};
        if (name == "distance")
            return {.title = "Entity Distance",
                    .description = "Entities farther than this many blocks are not rendered.",
                    .minimum = 16,
                    .maximum = 192};
        if (name == "cullPlayers")
            return {.title = "Cull Players",
                    .description = "Also hide other players beyond the distance. Off by default."};
        if (name == "cullBehind")
            return {.title = "Cull Behind Camera",
                    .description =
                        "Skip entities entirely behind the camera. Nothing visible is removed."};
        if (name == "disableVsync")
            return {.title = "Disable VSync",
                    .description = "Force EGL swap interval to 0 to remove the vsync frame cap. "
                                   "May cause screen tearing."};
        if (name == "logStats")
            return {.title = "Log Stats",
                    .description = "Log how many entities are culled every few seconds."};
        if (name == "frameGen")
            return {.title = "Frame Gen (Single-Swap)",
                    .description = "Smooth motion by presenting a synthesized in-between frame "
                                   "inside the normal swap. Real render FPS is unchanged. May "
                                   "add slight ghosting."};
        if (name == "cameraSmooth")
            return {.title = "Camera Smoothing",
                    .description = "Spreads slow camera turns over a couple of frames while "
                                   "keeping fast flicks instant. May add a tiny input delay."};
        return {};
    }
};
