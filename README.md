# LeviBoost

Native LeviLauncher performance mod for Minecraft Bedrock on Android: entity
distance culling plus an optional VSync unlock.

The culling idea is the same as **EntityCulling** on Java Edition: far entities
are not submitted to the renderer at all, so busy worlds (villages, farms,
servers) get more FPS and less GPU load without touching textures or shaders.
The VSync override hooks `eglSwapBuffers` and forces swap interval 0 so the
frame rate is no longer capped at the screen refresh rate.

## Features

- **Entity distance cap** — `ActorRenderDispatcher::render` is skipped for
  actors farther than the configured distance from the camera.
- **Behind-camera culling** — actors entirely behind the camera are skipped too.
- **VSync unlock** — forces EGL swap interval 0, configurable with
  `disableVsync` (enabled by default). May cause screen tearing.
- **Players are protected by default** — other players are never culled unless
  `cullPlayers` is enabled.
- **World-only culling** — only runs inside the world render pass, so inventory
  paper dolls and HUD previews are never affected.
- **Fail-safe offsets** — every pointer and coordinate is validated before use;
  if the game build does not match, culling simply stays off instead of
  crashing.
- **Deferred install** — if the mod loads before `libminecraftpe.so`, a small
  watcher thread installs the hooks as soon as the game library shows up.

## Config

`config/config.json` (also editable from the LeviLauncher mod menu):

| Key | Default | Description |
| --- | --- | --- |
| `enabled` | `true` | Master switch |
| `distance` | `64` | Entities farther than this (blocks) are not rendered. Range 16-192 |
| `cullPlayers` | `false` | Also cull other players |
| `cullBehind` | `true` | Skip entities entirely behind the camera |
| `disableVsync` | `true` | Force EGL swap interval 0 to remove the vsync frame cap. May cause tearing |
| `logStats` | `false` | Log kept/culled counts every 5 seconds |

## How it works

1. `LevelRenderer::render` is hooked and the camera position is read from
   `LevelRendererPlayer` after each world pass.
2. `ActorRenderDispatcher::render` is hooked. For each actor, the AABB
   component center is compared with the camera position; when the distance
   exceeds the cap, the original render call is skipped.
3. `Actor::isPlayer` is used to keep players visible unless explicitly allowed.
4. `eglSwapBuffers` is hooked via the system `libEGL.so`; when `disableVsync` is
   on, `eglSwapInterval(display, 0)` is applied on every swap.

Game functions are found by AArch64 signatures, so no exported C++ symbols are
needed (the Android `libminecraftpe.so` is fully stripped). If another mod has
already hooked `ActorRenderDispatcher::render`, its entry bytes change; LeviBoost
then finds the function through a signature in the body instead, and chains with
the existing hook through the preloader hook manager.

## Verify it works

The mod writes a few lines to `mods/leviboost/data/leviboost.log` (also visible
through `logcat`), for example:

```
loaded LeviBoost 0.2.1 (enabled=true distance=64 cullPlayers=false cullBehind=true disableVsync=true logStats=false)
egl swap hook installed
hooks installed (cap=64 players=protected)
world render hook running
camera active at 128.0 72.0 -54.0
vsync: swap interval 0 rc=1 display=0x1
first cull, cap=64 blocks
```

If `hooks installed` never appears, the signature scan failed on your build and
culling stays off instead of crashing the game.

## Compatibility

- Minecraft Bedrock Android **1.26.7x** (`minecraft_versions: ["1.26.*"]`).
- arm64-v8a only.
- Verified signatures against `1.26.70.3`; other 1.26.x builds may need updated
  patterns in `src/mod/Signatures.h`.

## Build

Builds run on GitHub Actions (`.github/workflows/build.yml`) and produce a
`.levipack` artifact. Locally, with the Android NDK 28.2.13676358 installed:

```powershell
./scripts/package.ps1 -Abi arm64-v8a
```

Import the generated `build-arm64-v8a/leviboost-0.2.1-arm64-v8a.levipack` into
LeviLauncher.

## Notes

This mod is client-side only and changes nothing about world data. Entities are
culled visually; gameplay logic (AI, damage, redstone) still runs normally.
Because of that, very distant entities may pop in when you approach them — the
usual trade-off of distance culling. Disabling VSync removes the refresh-rate
frame cap and may introduce screen tearing on some devices.

## License

MIT. Signature patterns and structure offsets are derived from
[BedrockTools](https://github.com/QYCottage/BedrockTools) (MIT); see
`THIRD_PARTY_NOTICES.md`.
