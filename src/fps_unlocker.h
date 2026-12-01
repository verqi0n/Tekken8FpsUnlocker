// Removes the engine's fixed 60 FPS frame rate while a fight is on screen, keeping the game simulation at
// exactly 60 ticks per second, and publishes the timing information the interpolation code needs.
//
// Everywhere else (boot sequence, menus, loading screens) the game is left exactly as it is: with the
// frame rate unlocked from the first frame the game never got past its start-up sequence.
#pragma once

#include <cstdint>

namespace fps {

struct Addresses {
    // Static callback the engine loop calls once per frame to advance the game simulation: void(double dt).
    void* logicTick = nullptr;
    // Address of the global UEngine* (GEngine).
    void** engine = nullptr;
    // Address of the pointer to the t.MaxFPS console variable data (two floats). Optional.
    float** maxFpsData = nullptr;
    // UEngine member offsets.
    uint32_t frameRateFlagsOffset = 0;
    uint32_t fixedFrameRateOffset = 0;
};

// Creates the simulation tick hook (it still has to be enabled through MinHook).
bool Install(const Addresses& addresses, float fpsLimit);

// Tells the unlocker that a fight is on screen this frame. The frame rate is unlocked while this keeps
// being called and locked again shortly after it stops. Game thread only.
void NotifyFightersVisible();

// --- Frame state, valid for the engine frame being processed -----------------------------------------

// True while rendering is decoupled from the simulation, i.e. interpolation is meaningful.
bool IsActive();

// Changes every time rendering gets decoupled from the simulation (again); samples taken in an older
// epoch must be discarded.
uint32_t Epoch();

// Number of simulation ticks executed so far. Changes only when the simulation advances.
uint32_t TickId();

// How far the current frame is between the previous simulation state (0) and the latest one (1).
float Alpha();

// True while the game's own simulation tick is executing.
bool InSimulationTick();

// True when called from the thread that runs the engine loop.
bool IsGameThread();

}  // namespace fps
