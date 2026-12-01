#include "fps_unlocker.h"

#include <windows.h>

#include <atomic>

#include <MinHook.h>

#include "log.h"
#include "ue.h"

namespace fps {

namespace {

// The game simulation always advances in steps of one 60 Hz frame.
constexpr double kTickSeconds = 1.0 / 60.0;
// Longest frame time fed to the accumulator; caps how many ticks can run back to back after a hitch.
constexpr double kMaxFrameSeconds = 0.1;

using LogicTickFn = void (*)(double);

Addresses g_addr;
LogicTickFn g_originalLogicTick = nullptr;
float g_engineFpsLimit = 400.0f;

double g_accumulator = 0.0;
uint32_t g_ticksInLastSteppedFrame = 1;
bool g_engineChecked = false;
bool g_engineFailed = false;
float g_lastFixedFrameRate = 0.0f;
int g_fixedFrameRateLogs = 0;

// The hook is considered stale (simulation not being driven) after this long without a call.
constexpr ULONGLONG kStaleMilliseconds = 250;

std::atomic<bool> g_active{false};
std::atomic<ULONGLONG> g_lastCallTime{0};
std::atomic<uint32_t> g_epoch{1};
std::atomic<uint32_t> g_tickId{0};
std::atomic<float> g_alpha{1.0f};
std::atomic<bool> g_inSimulationTick{false};
std::atomic<DWORD> g_gameThreadId{0};

// Turns off UEngine::bUseFixedFrameRate and applies the frame rate cap. Runs every frame because the game
// sets the flag again whenever it changes its frame rate settings. Returns false when the engine cannot
// be patched.
//
// In the unmodified game the engine renders FixedFrameRate frames per second (normally 60) and every call
// of the simulation callback advances the simulation by one tick. `simulationSpeed` receives
// FixedFrameRate / 60 so that the caller can keep exactly that simulation speed whatever value the game
// selects. FixedFrameRate itself is left untouched, so the game keeps seeing its own value.
bool ApplyEngineSettings(double& simulationSpeed) {
    simulationSpeed = 1.0;
    __try {
        uint8_t* engine = static_cast<uint8_t*>(*g_addr.engine);
        if (!engine || g_engineFailed) return false;

        uint8_t* flags = engine + g_addr.frameRateFlagsOffset;
        const float fixedFrameRate = *reinterpret_cast<const float*>(engine + g_addr.fixedFrameRateOffset);

        if (!g_engineChecked) {
            g_engineChecked = true;
            logx::Write("Engine object found at %p (fixed frame rate flag: %s, FixedFrameRate: %g)", engine,
                        (*flags & ue::off::UEngine_UseFixedFrameRateBit) ? "on" : "off", fixedFrameRate);
            if (!(fixedFrameRate >= 1.0f && fixedFrameRate <= 100000.0f)) {
                g_engineFailed = true;
                logx::Write("ERROR: unexpected engine layout, the frame rate will not be unlocked");
                return false;
            }
        }

        if (fixedFrameRate != g_lastFixedFrameRate && g_fixedFrameRateLogs < 64) {
            ++g_fixedFrameRateLogs;
            g_lastFixedFrameRate = fixedFrameRate;
            logx::Write("Game engine frame rate setting: %g", fixedFrameRate);
        }
        if (fixedFrameRate >= 15.0f && fixedFrameRate <= 60.0f) {
            simulationSpeed = static_cast<double>(fixedFrameRate) / 60.0;
        }

        *flags &= static_cast<uint8_t>(~ue::off::UEngine_UseFixedFrameRateBit);

        if (g_addr.maxFpsData) {
            float* maxFps = *g_addr.maxFpsData;
            if (maxFps) {
                maxFps[0] = g_engineFpsLimit;  // game thread value
                maxFps[1] = g_engineFpsLimit;  // render thread value
            }
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_engineFailed = true;
        return false;
    }
}

// Replacement for the game's per-frame simulation callback.
//
// The engine now runs with a variable frame time, so the simulation is advanced with a fixed-step
// accumulator: it still receives exactly one 60 Hz step at a time, at the same average rate as in the
// unmodified game, no matter how many frames are rendered.
//
// The engine may call this more than once per frame (the game chooses how many simulation steps it wants
// per rendered frame); every call contributes the frame time scaled by the simulation speed.
void HookedLogicTick(double deltaSeconds) {
    g_gameThreadId.store(GetCurrentThreadId(), std::memory_order_relaxed);

    double simulationSpeed = 1.0;
    if (!ApplyEngineSettings(simulationSpeed)) {
        g_active.store(false, std::memory_order_relaxed);
        g_originalLogicTick(deltaSeconds);
        return;
    }

    // Start a new epoch when the simulation is driven again after a pause (or for the first time), so
    // interpolation never blends from samples taken before the gap.
    const ULONGLONG now = GetTickCount64();
    const bool wasActive = g_active.load(std::memory_order_relaxed);
    if (!wasActive || now - g_lastCallTime.load(std::memory_order_relaxed) > kStaleMilliseconds) {
        g_epoch.fetch_add(1, std::memory_order_relaxed);
    }
    g_lastCallTime.store(now, std::memory_order_relaxed);

    if (!(deltaSeconds > 0.0)) deltaSeconds = 0.0;
    if (deltaSeconds > kMaxFrameSeconds) deltaSeconds = kMaxFrameSeconds;
    g_accumulator += deltaSeconds * simulationSpeed;

    uint32_t ticks = 0;
    if (g_accumulator >= kTickSeconds) {
        g_inSimulationTick.store(true, std::memory_order_relaxed);
        do {
            g_originalLogicTick(kTickSeconds);
            g_accumulator -= kTickSeconds;
            ++ticks;
        } while (g_accumulator >= kTickSeconds);
        g_inSimulationTick.store(false, std::memory_order_relaxed);
    }

    if (ticks > 0) {
        g_tickId.fetch_add(ticks, std::memory_order_relaxed);
        g_ticksInLastSteppedFrame = ticks;
    }

    // Rendering shows the simulation one tick in the past and blends towards the latest state. When a
    // frame had to run several ticks at once (below 60 FPS) the blend covers all of them.
    double fraction = g_accumulator / kTickSeconds;
    if (fraction < 0.0) fraction = 0.0;
    if (fraction > 1.0) fraction = 1.0;
    const double span = static_cast<double>(g_ticksInLastSteppedFrame);
    const double alpha = (span - 1.0 + fraction) / span;

    g_alpha.store(static_cast<float>(alpha), std::memory_order_relaxed);
    g_active.store(true, std::memory_order_relaxed);
}

}  // namespace

bool Install(const Addresses& addresses, float fpsLimit) {
    g_addr = addresses;

    // The engine treats 0 as "no explicit cap" and may fall back to its own smoothing range, so an
    // unlimited frame rate is expressed as a cap that can never be reached.
    if (fpsLimit <= 0.0f) {
        g_engineFpsLimit = 10000.0f;
    } else {
        g_engineFpsLimit = fpsLimit < 10.0f ? 10.0f : (fpsLimit > 10000.0f ? 10000.0f : fpsLimit);
    }

    const MH_STATUS status = MH_CreateHook(g_addr.logicTick, &HookedLogicTick,
                                           reinterpret_cast<LPVOID*>(&g_originalLogicTick));
    if (status != MH_OK) {
        logx::Write("ERROR: could not hook the simulation tick (%s)", MH_StatusToString(status));
        return false;
    }
    return true;
}

bool IsActive() {
    return g_active.load(std::memory_order_relaxed) &&
           GetTickCount64() - g_lastCallTime.load(std::memory_order_relaxed) <= kStaleMilliseconds;
}

uint32_t Epoch() {
    return g_epoch.load(std::memory_order_relaxed);
}

uint32_t TickId() {
    return g_tickId.load(std::memory_order_relaxed);
}

float Alpha() {
    return g_alpha.load(std::memory_order_relaxed);
}

bool InSimulationTick() {
    return g_inSimulationTick.load(std::memory_order_relaxed);
}

bool IsGameThread() {
    return g_gameThreadId.load(std::memory_order_relaxed) == GetCurrentThreadId();
}

}  // namespace fps
