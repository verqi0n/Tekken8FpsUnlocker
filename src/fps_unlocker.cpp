#include "fps_unlocker.h"

#include <windows.h>

#include <atomic>

#include <MinHook.h>

#include "log.h"
#include "ue.h"

namespace fps {

namespace {

// In fixed-step mode the game simulation advances in steps of one 60 Hz frame.
constexpr double kTickSeconds = 1.0 / 60.0;
// Longest frame time fed to the accumulator; caps how many ticks can run back to back after a hitch.
constexpr double kMaxFrameSeconds = 0.1;
// The hook is considered stale (simulation not being driven) after this long without a call.
constexpr ULONGLONG kStaleMilliseconds = 250;

using LogicTickFn = void (*)(double);
using SetUseFixedFrameRateFn = void (*)(void* self, bool enable);

Addresses g_addr;
LogicTickFn g_originalLogicTick = nullptr;
SetUseFixedFrameRateFn g_originalSetUseFixedFrameRate = nullptr;
float g_fpsLimit = 400.0f;

// True when the game's fixed frame rate requests can be observed, which is what makes it possible to
// take over the fixed-step mode.
bool g_canDecouple = false;

// --- Game thread state -------------------------------------------------------------------------------

bool g_engineChecked = false;
bool g_engineFailed = false;
bool g_decoupled = false;
double g_accumulator = 0.0;
uint32_t g_ticksInLastSteppedFrame = 1;
int g_transitionLogs = 0;

// Periodic status line for troubleshooting.
ULONGLONG g_statusTime = 0;
uint32_t g_statusCalls = 0;
uint32_t g_statusTicks = 0;
int g_statusLines = 0;

// --- State shared with other threads -----------------------------------------------------------------

// What the game last asked for through its fixed frame rate setter.
std::atomic<bool> g_gameWantsFixedStep{false};

std::atomic<bool> g_active{false};
std::atomic<ULONGLONG> g_lastCallTime{0};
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

// The game calls this when it switches between its variable-step and fixed-step modes.
void HookedSetUseFixedFrameRate(void* self, bool enable) {
    g_gameWantsFixedStep.store(enable, std::memory_order_relaxed);
    g_originalSetUseFixedFrameRate(self, enable);
}

// Applies the frame rate cap and finds out which mode the game is in. Runs every frame because the game
// writes its own values whenever it changes mode.
//
// `fixedStep` receives whether the game wants its fixed-step mode; in that case the engine's fixed frame
// rate is switched off so that it renders freely, and `simulationSpeed` receives how fast the simulation
// has to advance: in the unmodified game the engine then renders FixedFrameRate frames per second
// (normally 60) with one simulation tick per call, so the speed is FixedFrameRate / 60.
//
// Returns false when the engine cannot be accessed.
bool ApplyEngineSettings(bool& fixedStep, double& simulationSpeed) {
    fixedStep = false;
    simulationSpeed = 1.0;
    __try {
        EngineView engine;
        if (!GetEngine(engine)) return false;

        const bool flagOn = (*engine.flags & ue::off::UEngine_UseFixedFrameRateBit) != 0;
        const float fixedFrameRate = *engine.fixedFrameRate;

        if (g_canDecouple) {
            // The flag being set means the game asked for it, even if the request was not observed.
            if (flagOn) g_gameWantsFixedStep.store(true, std::memory_order_relaxed);
            // The game only ever uses its fixed-step mode at 60 FPS or less; a higher value is the frame
            // rate boost of its loading screens, which run in variable-step mode.
            fixedStep = g_gameWantsFixedStep.load(std::memory_order_relaxed) && fixedFrameRate <= 60.5f;
            if (fixedStep && flagOn) {
                *engine.flags &= static_cast<uint8_t>(~ue::off::UEngine_UseFixedFrameRateBit);
            }
            if (fixedStep && fixedFrameRate >= 15.0f && fixedFrameRate <= 60.0f) {
                simulationSpeed = static_cast<double>(fixedFrameRate) / 60.0;
            }
        }

        if (engine.maxFps) {
            // The game stores the frame rate it wants in FixedFrameRate as well. It raises it above 60
            // to get through loading screens faster; never make those slower than the game intends.
            float cap = g_fpsLimit;
            if (!fixedStep && fixedFrameRate > 60.0f && fixedFrameRate <= 1000.0f && fixedFrameRate > cap) {
                cap = fixedFrameRate;
            }
            engine.maxFps[0] = cap;
            engine.maxFps[1] = cap;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_engineFailed = true;
        return false;
    }
}

void WriteStatus(ULONGLONG now) {
    __try {
        const double seconds = static_cast<double>(now - g_statusTime) / 1000.0;
        EngineView engine;
        const bool haveEngine = GetEngine(engine);
        logx::Write("Status: %s, %.0f FPS, %.1f simulation ticks/s, fixed frame rate flag %s, FixedFrameRate %g, "
                    "t.MaxFPS %g",
                    g_decoupled ? "fixed step" : "variable step", g_statusCalls / seconds, g_statusTicks / seconds,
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

void LogTransition(const char* message) {
    if (g_transitionLogs >= 200) return;
    ++g_transitionLogs;
    logx::Write("%s", message);
}

// Replacement for the game's per-frame simulation callback.
//
// In variable-step mode the call is passed straight through: one simulation step per rendered frame with
// the real frame time, exactly as the game does it, only at a higher frame rate.
//
// In fixed-step mode the engine now runs with a variable frame time, so the simulation is advanced with
// a fixed-step accumulator: it still receives exactly one 60 Hz step at a time, at the same average rate
// as in the unmodified game, no matter how many frames are rendered. The engine may call this more than
// once per frame (the game chooses how many simulation steps it wants per rendered frame); every call
// contributes the frame time scaled by the simulation speed.
void HookedLogicTick(double deltaSeconds) {
    g_gameThreadId.store(GetCurrentThreadId(), std::memory_order_relaxed);
    const ULONGLONG now = GetTickCount64();

    bool fixedStep = false;
    double simulationSpeed = 1.0;
    if (!ApplyEngineSettings(fixedStep, simulationSpeed)) fixedStep = false;

    if (!fixedStep) {
        if (g_decoupled) {
            g_decoupled = false;
            LogTransition("Variable step mode: simulation follows the frame rate");
        }
        g_active.store(false, std::memory_order_relaxed);
        g_lastCallTime.store(now, std::memory_order_relaxed);
        g_inSimulationTick.store(true, std::memory_order_relaxed);
        g_originalLogicTick(deltaSeconds);
        g_inSimulationTick.store(false, std::memory_order_relaxed);
        g_tickId.fetch_add(1, std::memory_order_relaxed);
        UpdateStatus(now, 1);
        return;
    }

    // Never blend from samples taken before fixed-step mode started or before a gap in which the
    // simulation was not being driven.
    if (!g_decoupled) {
        g_decoupled = true;
        g_accumulator = 0.0;
        g_ticksInLastSteppedFrame = 1;
        g_epoch.fetch_add(1, std::memory_order_relaxed);
        LogTransition("Fixed step mode: simulation at 60 ticks per second, rendering unlocked");
    } else if (now - g_lastCallTime.load(std::memory_order_relaxed) > kStaleMilliseconds) {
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
        g_fpsLimit = 10000.0f;
    } else {
        g_fpsLimit = fpsLimit < 10.0f ? 10.0f : (fpsLimit > 10000.0f ? 10000.0f : fpsLimit);
    }

    MH_STATUS status = MH_CreateHook(g_addr.logicTick, &HookedLogicTick,
                                     reinterpret_cast<LPVOID*>(&g_originalLogicTick));
    if (status != MH_OK) {
        logx::Write("ERROR: could not hook the simulation tick (%s)", MH_StatusToString(status));
        return false;
    }

    if (g_addr.setUseFixedFrameRate) {
        status = MH_CreateHook(g_addr.setUseFixedFrameRate, &HookedSetUseFixedFrameRate,
                               reinterpret_cast<LPVOID*>(&g_originalSetUseFixedFrameRate));
        if (status == MH_OK) {
            g_canDecouple = true;
        } else {
            logx::Write("WARNING: could not hook the fixed frame rate setter (%s)", MH_StatusToString(status));
        }
    }
    if (!g_canDecouple) {
        logx::Write("WARNING: fights will keep their original 60 FPS; menus and loading screens are unlocked");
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
