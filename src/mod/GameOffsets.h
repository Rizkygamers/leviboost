#pragma once

#include <cstddef>

/**
 * Game structure offsets used by LeviBoost.
 *
 * Values are for the Android arm64 build of Minecraft Bedrock 1.26.7x and were
 * taken from the MIT-licensed BedrockTools project (see THIRD_PARTY_NOTICES.md).
 * Every read is validated at runtime: if a pointer or coordinate looks wrong,
 * culling is skipped instead of touching game memory blindly.
 */
namespace leviboost::offsets {

// LevelRenderer::mLevelRendererPlayer
inline constexpr std::size_t kLevelRendererPlayer = 0x440;

// LevelRendererPlayer fog fields (SetupFogPlayer).
inline constexpr std::size_t kBaseFogStart = 0x434;
inline constexpr std::size_t kBaseFogEnd = 0x438;
inline constexpr std::size_t kFogDensityMax = 0x45C;

// LevelRendererPlayer::mCamPos
inline constexpr std::size_t kCameraPosition = 0x61C;

// Camera orientation quaternion, first argument of UpdatePlayerFromCamera.
inline constexpr std::size_t kCameraOrientation = 0x30;

// Actor::mActorRotationComponent
inline constexpr std::size_t kActorRotationComponent = 0x240;

// Actor built-in component slots, starting at Actor::mStateVectorComponent.
inline constexpr std::size_t kActorStateVectorComponent = 0x230;
inline constexpr std::size_t kActorAabbComponent = 0x238;

// AABBShapeComponent::mAABB
inline constexpr std::size_t kAabbOffset = 0x0;

} // namespace leviboost::offsets
