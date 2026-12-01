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
// The hook is considered stale (simulation not being driven) after this long without a call.
constexpr ULONGLONG kStaleMilliseconds = 250;
// A fight has to be on screen for this long before the frame rate is unlocked...
constexpr ULONGLONG kUnlockDelayMilliseconds = 1000;
// ...and the frame rate is locked again this long after the last update of its fighters.
constexpr ULONGLONG kFightersHoldMilliseconds = 500;

using LogicTickFn = void (*)(double);

Addresses g_addr;
LogicTickFn g_originalLogicTick = nullptr;
float g_engineFpsLimit = 400.0f;

// --- Game thread state -------------------------------------------------------------------------------

bool g_unlocked = false;
bool g_engineChecked = false;
bool g_engineFailed = false;

// What the game had configured when the frame rate was unlocked; put back when it is locked again.
bool g_savedFixedFrameRateFlag = false;
bool g_haveSavedMaxFps = false;
float g_savedMaxFps[2] = {0.0f, 0.0f};

double g_accumulator = 0.0;
uint32_t g_ticksInLastSteppedFrame = 1;
ULONGLONG g_fightersVisibleSince = 0;
int g_transitionLogs = 0;

// Periodic status line for troubleshooting.
ULONGLONG g_statusTime = 0;
uint32_t g_statusCalls = 0;
uint32_t g_statusTicks = 0;
int g_statusLines = 0;

// --- State shared with the hooks on other threads ----------------------------------------------------

std::atomic<bool> g_active{false};
std::atomic<ULONGLONG> g_lastCallTime{0};
std::atomic<ULONGLONG> g_lastFightersTime{0};
std::atomic<uint32_t> g_fighterUpdates{0};
std::atomic<uint32_t> g_epoch{1};
std::atomic<uint32_t> g_tickId{0};
std::atomic<float> g_alpha{1.0f};
std::atomic<bool> g_inSimulationTick{false};
std::atomic<DWORD> g_gameThreadId{0};

struct EngineView {
    uint8_t* flags = nullptr;        // bit field containing bUseFixedFrameRate
    float* fixedFrameRate = nullptr;
    float* maxFps = nullptr;         // t.MaxFPS: [0] game thread value, [1] render thread value; may be null
};

// Resolves the engine fields. Must be called inside a __try block.
bool GetEngine(EngineView& view) {
    uint8_t* engine = static_cast<uint8_t*>(*g_addr.engine);
    if (!engine || g_engineFailed) return false;
    view.flags = engine + g_addr.frameRateFlagsOffset;
    view.fixedFrameRate = reinterpret_cast<float*>(engine + g_addr.fixedFrameRateOffset);
    view.maxFps = g_addr.maxFpsData ? *g_addr.maxFpsData : nullptr;

    if (!g_engineChecked) {
        g_engineChecked = true;
        const float fixedFrameRate = *view.fixedFrameRate;
        logx::Write("Engine object found at %p (fixed frame rate flag: %s, FixedFrameRate: %g, t.MaxFPS: %g)", engine,
                    (*view.flags & ue::off::UEngine_UseFixedFrameRateBit) ? "on" : "off", fixedFrameRate,
                    view.maxFps ? view.maxFps[0] : -1.0f);
        if (!(fixedFrameRate >= 1.0f && fixedFrameRate <= 100000.0f)) {
            g_engineFailed = true;
            logx::Write("ERROR: unexpected engine layout, the frame rate will not be unlocked");
            return false;
        }
    }
    return true;
}

// Remembers the game's frame rate settings before they are overridden.
bool BeginUnlock() {
    __try {
        EngineView engine;
        if (!GetEngine(engine)) return false;
        g_savedFixedFrameRateFlag = (*engine.flags & ue::off::UEngine_UseFixedFrameRateBit) != 0;
        g_haveSavedMaxFps = engine.maxFps != nullptr;
        if (engine.maxFps) {
            g_savedMaxFps[0] = engine.maxFps[0];
            g_savedMaxFps[1] = engine.maxFps[1];
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_engineFailed = true;
        return false;
    }
}

// Turns off UEngine::bUseFixedFrameRate and applies the frame rate cap. Runs every unlocked frame because
// the game sets its own values again when it changes its settings; those are remembered so that they can
// be put back later.
//
// In the unmodified game the engine renders FixedFrameRate frames per second (normally 60) and every call
// of the simulation callback advances the simulation by one tick. `simulationSpeed` receives
// FixedFrameRate / 60 so that the caller can keep exactly that simulation speed whatever value the game
// selects. FixedFrameRate itself is left untouched.
bool ApplyUnlock(double& simulationSpeed) {
    simulationSpeed = 1.0;
    __try {
        EngineView engine;
        if (!GetEngine(engine)) return false;

        if (*engine.flags & ue::off::UEngine_UseFixedFrameRateBit) {
            g_savedFixedFrameRateFlag = true;
            *engine.flags &= static_cast<uint8_t>(~ue::off::UEngine_UseFixedFrameRateBit);
        }

        const float fixedFrameRate = *engine.fixedFrameRate;
        if (fixedFrameRate >= 15.0f && fixedFrameRate <= 60.0f) {
            simulationSpeed = static_cast<double>(fixedFrameRate) / 60.0;
        }

        if (engine.maxFps) {
            if (g_haveSavedMaxFps && engine.maxFps[0] != g_engineFpsLimit) {
                g_savedMaxFps[0] = engine.maxFps[0];  // changed by the game since the last frame
                g_savedMaxFps[1] = engine.maxFps[1];
            }
            engine.maxFps[0] = g_engineFpsLimit;
            engine.maxFps[1] = g_engineFpsLimit;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_engineFailed = true;
        return false;
    }
}

// Puts the game's own frame rate settings back.
void EndUnlock() {
    __try {
        EngineView engine;
        if (!GetEngine(engine)) return;
        if (g_savedFixedFrameRateFlag) *engine.flags |= ue::off::UEngine_UseFixedFrameRateBit;
        if (engine.maxFps && g_haveSavedMaxFps) {
            engine.maxFps[0] = g_savedMaxFps[0];
            engine.maxFps[1] = g_savedMaxFps[1];
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_engineFailed = true;
    }
}

void WriteStatus(ULONGLONG now) {
    __try {
        const double seconds = static_cast<double>(now - g_statusTime) / 1000.0;
        EngineView engine;
        const bool haveEngine = GetEngine(engine);
        logx::Write("Status: %s, %.0f FPS, %.1f simulation ticks/s, %u fighter updates, fixed frame rate flag %s, "
                    "FixedFrameRate %g, t.MaxFPS %g",
                    g_unlocked ? "unlocked" : "game default", g_statusCalls / seconds, g_statusTicks / seconds,
                    g_fighterUpdates.exchange(0, std::memory_order_relaxed),
                    !haveEngine ? "?" : (*engine.flags & ue::off::UEngine_UseFixedFrameRateBit) ? "on" : "off",
                    haveEngine ? *engine.fixedFrameRate : -1.0f,
                    (haveEngine && engine.maxFps) ? engine.maxFps[0] : -1.0f);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// Writes a status line every few seconds at first and less often later, to keep the log small.
void UpdateStatus(ULONGLONG now, uint32_t ticks) {
    ++g_statusCalls;
    g_statusTicks += ticks;
    if (g_statusTime == 0) {
        g_statusTime = now;
        return;
    }
    const ULONGLONG interval = g_statusLines < 36 ? 5000 : 60000;
    if (now - g_statusTime < interval || g_statusLines >= 500) return;
    WriteStatus(now);
    ++g_statusLines;
    g_statusTime = now;
    g_statusCalls = 0;
    g_statusTicks = 0;
}

// Decides whether the frame rate should be unlocked for the coming frame and switches mode if needed.
void UpdateMode(ULONGLONG now) {
    const ULONGLONG lastFighters = g_lastFightersTime.load(std::memory_order_relaxed);
    const bool fightersVisible = lastFighters != 0 && now - lastFighters <= kFightersHoldMilliseconds;
    if (!fightersVisible) {
        g_fightersVisibleSince = 0;
    } else if (g_fightersVisibleSince == 0) {
        g_fightersVisibleSince = now;
    }

    if (!g_unlocked) {
        if (fightersVisible && now - g_fightersVisibleSince >= kUnlockDelayMilliseconds && !g_engineFailed &&
            BeginUnlock()) {
            g_unlocked = true;
            g_accumulator = 0.0;
            g_ticksInLastSteppedFrame = 1;
            g_epoch.fetch_add(1, std::memory_order_relaxed);
            if (g_transitionLogs < 200) {
                ++g_transitionLogs;
                logx::Write("Fight on screen: frame rate unlocked");
            }
        }
    } else if (!fightersVisible) {
        g_unlocked = false;
        g_active.store(false, std::memory_order_relaxed);
        EndUnlock();
        if (g_transitionLogs < 200) {
            ++g_transitionLogs;
            logx::Write("No fight on screen: back to the game's own frame rate");
        }
    }
}

// Replacement for the game's per-frame simulation callback.
//
// While the frame rate is locked the call is passed straight through, exactly as in the unmodified game.
//
// While it is unlocked the engine runs with a variable frame time, so the simulation is advanced with a
// fixed-step accumulator: it still receives exactly one 60 Hz step at a time, at the same average rate as
// in the unmodified game, no matter how many frames are rendered. The engine may call this more than once
// per frame (the game chooses how many simulation steps it wants per rendered frame); every call
// contributes the frame time scaled by the simulation speed.
void HookedLogicTick(double deltaSeconds) {
    g_gameThreadId.store(GetCurrentThreadId(), std::memory_order_relaxed);
    const ULONGLONG now = GetTickCount64();
    UpdateMode(now);

    double simulationSpeed = 1.0;
    if (g_unlocked && !ApplyUnlock(simulationSpeed)) {
        g_unlocked = false;
        logx::Write("ERROR: lost access to the engine object, frame rate unlocking disabled");
    }

    if (!g_unlocked) {
        g_active.store(false, std::memory_order_relaxed);
        g_lastCallTime.store(now, std::memory_order_relaxed);
        g_inSimulationTick.store(true, std::memory_order_relaxed);
        g_originalLogicTick(deltaSeconds);
        g_inSimulationTick.store(false, std::memory_order_relaxed);
        g_tickId.fetch_add(1, std::memory_order_relaxed);
        UpdateStatus(now, 1);
        return;
    }

    // Never blend from samples taken before a gap in which the simulation was not being driven.
    if (now - g_lastCallTime.load(std::memory_order_relaxed) > kStaleMilliseconds) {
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
    UpdateStatus(now, ticks);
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

void NotifyFightersVisible() {
    g_lastFightersTime.store(GetTickCount64(), std::memory_order_relaxed);
    g_fighterUpdates.fetch_add(1, std::memory_order_relaxed);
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
