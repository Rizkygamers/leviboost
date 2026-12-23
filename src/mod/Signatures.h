#pragma once

#include <cstdint>
#include <string_view>

/**
 * AArch64 signature patterns for Minecraft Bedrock 1.26.7x.
 *
 * Patterns are copied from the MIT-licensed BedrockTools project and were
 * verified to resolve uniquely inside the arm64 libminecraftpe.so of
 * Minecraft Bedrock 1.26.70.3 (230/232 patterns of that set resolved).
 * "?" bytes are wildcards.
 */
namespace leviboost::sig {

// LevelRenderer::render(LevelRenderer*, ScreenContext*, View*)
inline constexpr std::string_view kRenderLevel =
    "? ? ? D1 ? ? ? FD ? ? ? 6D ? ? ? 6D ? ? ? 6D ? ? ? A9 ? ? ? F9 ? ? ? A9 "
    "? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? 91 57 D0 3B D5 F3 03 00 AA";

// ActorRenderDispatcher::render(ActorRenderDispatcher*, BaseActorRenderContext*,
//                               Actor*, Vec3 const*, Vec3 const*, Vec2 const*, bool)
// Entry of the function itself (world actor rendering calls this directly,
// bypassing the 6-arg thunk at -0x18 that UI/paper-doll paths use).
inline constexpr std::string_view kActorRenderDispatcherRender =
    "FF 43 03 D1 E8 33 00 FD FD 7B 07 A9 FC 6F 08 A9 FA 67 09 A9 "
    "F8 5F 0A A9 F6 57 0B A9 F4 4F 0C A9 FD C3 01 91 5B D0 3B D5";

// Fallback for ActorRenderDispatcher::render when another mod has already
// hooked the function and overwritten its entry instructions. These bytes sit
// 0x4c into the function and are unique in libminecraftpe.so 1.26.70.3.
inline constexpr std::string_view kActorRenderDispatcherBody =
    "A8 83 1E F8 E1 2F 52 95 02 3C 00 13 E0 03 00 91 C1 01 80 52 33 94 E4 94";
inline constexpr std::uintptr_t kActorRenderDispatcherBodyOffset = 0x4c;

// Actor::isPlayer() const
inline constexpr std::string_view kActorIsPlayer =
    "? ? ? F9 ? ? ? 52 ? ? ? 72 ? ? ? A9 08 01 0B CB ? ? ? D3 ? ? ? 51 0C 01 0A 8A "
    "? ? ? B9 6B 0D 0C 8B ? ? ? F9 ? ? ? F9 ? ? ? B1 ? ? ? 54 8B 15 0B 8B ? ? ? B9 "
    "BF 01 0A 6B ? ? ? 54 ? ? ? F9 7F 01 09 EB ? ? ? 54 ? ? ? F9 ? ? ? B4 ? ? ? A9 "
    "? ? ? D3 6B 01 09 CB 5F 0D 8B EB ? ? ? 54 ? ? ? F8 ? ? ? B4 ? ? ? 92 ? ? ? 12 "
    "? ? ? 92 ? ? ? B8 28 01 08 4A ? ? ? 12 1F 01 09 6B E0 27 9F 1A C0 03 5F D6 "
    "E0 03 1F 2A C0 03 5F D6 ? ? ? D1 ? ? ? FD ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? 91 "
    "56 D0 3B D5";

// Player::updatePlayerFromCamera(CameraComponent*, void*, Player*)
inline constexpr std::string_view kUpdatePlayerFromCamera =
    "? ? ? D1 ? ? ? FD ? ? ? A9 ? ? ? F9 ? ? ? A9 ? ? ? A9 ? ? ? 91 54 D0 3B D5 "
    "? ? ? 52 F3 03 02 AA";

// Camera turn delta application (camera, Vec2* delta). Same three fallback
// candidates as LeviFrameGen 2.0.0; on 1.26.70.3 the shorter alt resolves.
inline constexpr std::string_view kApplyTurnDelta =
    "? ? ? D1 ? ? ? FD ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? 91 ? ? ? D5 F3 03 00 AA "
    "F4 03 01 AA ? ? ? F9 ? ? ? F8 ? ? ? F9 ? ? ? F9 ? ? ? F9";
inline constexpr std::string_view kApplyTurnDeltaAlt1 =
    "? ? ? D1 ? ? ? FD ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? 91 ? ? ? D5 F3 03 00 AA "
    "F4 03 01 AA";
inline constexpr std::string_view kApplyTurnDeltaAlt2 =
    "? ? ? D1 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? 91 56 D0 3B D5 F3 03 00 AA F4 03 02 AA "
    "? ? ? F9 F5 03 01 AA ? ? ? F8 ? ? ? 90";

inline constexpr std::string_view kMinecraftLibrary = "libminecraftpe.so";

} // namespace leviboost::sig
