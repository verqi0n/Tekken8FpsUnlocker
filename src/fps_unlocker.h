// Removes the game's 60 FPS limit and publishes the timing information the interpolation code needs.
//
// The game runs in one of two modes and says which one through UEngine::bUseFixedFrameRate:
//
//  - Variable step (boot sequence, menus, loading screens): the engine uses the real frame time, capped
//    by t.MaxFPS (60, or 300 while loading), and the simulation advances once per frame with that frame
//    time. Here raising the cap is all that is needed; the game is otherwise left alone.
//
//  - Fixed step (fights): the engine is locked to exactly 60 frames per second and the simulation advances
//    one 60 Hz tick per frame. Here the engine is released from the fixed frame rate and the simulation
//    is stepped by this module at exactly 60 ticks per second, independently of how many frames are
//    rendered.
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
    // The game's setter for UEngine::bUseFixedFrameRate: void(void* self, bool enable). Optional; without
    // it fights keep their original fixed 60 FPS.
    void* setUseFixedFrameRate = nullptr;
    // UEngine member offsets.
    uint32_t frameRateFlagsOffset = 0;
    uint32_t fixedFrameRateOffset = 0;
};

// Creates the hooks (they still have to be enabled through MinHook).
bool Install(const Addresses& addresses, float fpsLimit);

// --- Frame state, valid for the engine frame being processed -----------------------------------------

// True while rendering is decoupled from a fixed-step simulation, i.e. interpolation is meaningful.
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
