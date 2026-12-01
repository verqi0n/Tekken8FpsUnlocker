# Tekken 8 FPS Unlocker

An ASI plugin for the Steam version of TEKKEN 8 that removes the 60 FPS lock during fights.

- While a fight is on screen the game renders at whatever frame rate you configure (400 FPS by default).
- The game simulation still runs at exactly 60 ticks per second, so frame data, move timing and game
  speed are unchanged.
- The camera and the fighters are interpolated between simulation ticks, so motion is as smooth as the
  frame rate instead of stepping at 60 Hz.
- Outside fights (start-up sequence, menus, loading screens) the game is left exactly as it is.

## Installation

1. Install [Ultimate ASI Loader](https://github.com/ThirteenAG/Ultimate-ASI-Loader) (x64) as `dinput8.dll`
   in `TEKKEN 8\Polaris\Binaries\Win64`.
2. Copy `Tekken8FpsUnlocker.asi` and `Tekken8FpsUnlocker.ini` into
   `TEKKEN 8\Polaris\Binaries\Win64\plugins`.
3. Start the game.

Do not use it together with another mod that unlocks the frame rate: both would patch the same code.

## Configuration

`Tekken8FpsUnlocker.ini`, next to the `.asi` (created automatically if it is missing):

```ini
; Maximum frames per second. Use 0 for no limit.
fps_limit=400
```

The file is read when the game starts.

## Troubleshooting

The plugin writes `Tekken8FpsUnlocker.log` next to the `.asi` every time the game starts. It lists what
was found in the game executable and which parts are active, when the frame rate gets unlocked and locked
again, and a status line every few seconds (frame rate, simulation ticks per second, engine settings). If
a game update moves or changes the code the plugin relies on, the affected part is reported there and
switched off instead of being patched blindly.

## How it works

TEKKEN 8 keeps Unreal Engine 5 at 60 FPS (`bUseFixedFrameRate`, `t.MaxFPS`) and advances its simulation
once per rendered frame. While a fight is on screen the plugin:

1. **Unlocks the engine.** Every frame it clears `UEngine::bUseFixedFrameRate` and sets `t.MaxFPS` to the
   configured limit, so the engine renders with a variable frame time and uses its own frame limiter.
2. **Keeps the simulation at 60 Hz.** The callback the engine loop uses to step the game simulation is
   hooked and driven by a fixed-step accumulator: the simulation is stepped with a constant 1/60 s
   whenever enough real time has passed, never more or less often than in the unmodified game.
3. **Interpolates what is rendered.** With the simulation at 60 Hz, everything it controls would still
   move in 60 Hz steps. Three hooks blend between the previous and the latest simulation state, using
   the accumulator's remainder as the blend factor:
   - `APlayerCameraManager::DoUpdateCamera`: camera location, rotation and field of view.
   - `AActor::SetActorLocationAndRotation`: location and rotation of the character actors.
   - `USkeletalMeshComponent::PerformAnimationProcessing`: the bone transforms of the characters.

   Camera cuts and teleports (large jumps within a single tick) are shown instantly instead of being
   blended.

Because rendering blends towards the latest simulation state, what is displayed is one simulation tick
(1/60 s) behind the simulation. Inputs are still read and processed by the simulation exactly as before.

A fight is recognized by two or more character actors being updated. The frame rate is unlocked about a
second after they appear and the game's own settings are restored half a second after they are gone.
Everything else runs unmodified on purpose: with the frame rate unlocked from the first frame the game
does not get past its start-up sequence.

All game code is located by byte signature at startup; nothing on disk is modified.

## Building

Requirements: Visual Studio with the "Desktop development with C++" workload, CMake and Ninja.

```bat
build.bat
```

The plugin is written to `build\Tekken8FpsUnlocker.asi`. To copy it and the default configuration into
the game:

```bat
cmake --install build --prefix "C:\Program Files (x86)\Steam\steamapps\common\TEKKEN 8\Polaris\Binaries\Win64\plugins"
```

## Tests and tools

```bat
ctest --test-dir build
```

- `math_test` checks the rotation math used for interpolation.
- `mock_game` loads the plugin into a small fake game that has the same function entry code, engine
  fields and object layout as the real one. It verifies that nothing changes without a fight on screen
  and that, with one, the simulation keeps running at 60 ticks per second at several frame rates while
  everything interpolated moves in even steps.

`build\sigcheck.exe <path to Polaris-Win64-Shipping.exe>` checks every signature against a game
executable on disk. Run it after a game update to see whether the plugin still supports the new build.

## Layout

| Path | Contents |
| --- | --- |
| `src/main.cpp` | Plugin entry point: configuration, signature scan, hook installation |
| `src/fps_unlocker.cpp` | Engine unlock and fixed-step simulation |
| `src/interpolation.cpp` | Camera, character and animation interpolation |
| `src/signatures.h` | Byte signatures of the game code |
| `src/ue.h` | Minimal Unreal Engine types, offsets and math |
| `tests/`, `tools/` | Tests and the signature checker |
| `third_party/minhook` | [MinHook](https://github.com/TsudaKageyu/minhook) v1.3.4 (BSD 2-Clause) |

## Disclaimer

This is an unofficial modification and is not affiliated with or endorsed by Bandai Namco. Use it at
your own risk, in particular in online modes.
