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
    float fogScale = 4.0f;
    int renderDistance = 0;
    bool logStats = false;
};

nlohmann::json makeDefaultConfigJson();
nlohmann::json makeConfigSchemaJson();

} // namespace leviboost

template <> struct pl::config::Schema<leviboost::ModConfig> {
    static constexpr std::string_view title = "LeviBoost Config";
    static constexpr std::string_view description =
        "Skips rendering entities that are far away from the camera, extends fog, and raises render distance.";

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
        if (name == "fogScale")
            return {.title = "Fog Distance Scale",
                    .description = "Multiplies fog start and end distance and thins density. "
                                   "1 = vanilla, higher = less fog.",
                    .minimum = 1.0,
                    .maximum = 16.0};
        if (name == "renderDistance")
            return {.title = "Render Distance",
                    .description = "Requested chunk radius (2-64), sent to the local server. "
                                   "0 = vanilla option value. Applies on next world load.",
                    .minimum = 0,
                    .maximum = 64};
        if (name == "logStats")
            return {.title = "Log Stats",
                    .description = "Log how many entities are culled every few seconds."};
        return {};
    }
};
