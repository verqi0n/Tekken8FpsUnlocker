// Tekken 8 FPS Unlocker - ASI plugin entry point.
//
// Loaded into the game by an ASI loader. Locates the required game code by byte signature, removes the
// 60 FPS limit, keeps the fixed-step simulation of fights at 60 ticks per second and interpolates what is
// rendered in between.

#include <windows.h>

#include <string>

#include <MinHook.h>

#include "config.h"
#include "fps_unlocker.h"
#include "interpolation.h"
#include "log.h"
#include "scanner.h"
#include "signatures.h"
#include "ue.h"

namespace {

HMODULE g_module = nullptr;

uint8_t* Find(const scan::Range& code, const char* signature, const char* what) {
    int matches = 0;
    uint8_t* address = scan::FindUnique(code, signature, &matches);
    if (address) {
        logx::Write("Found %s at %p", what, address);
    } else {
        logx::Write("WARNING: %s not found (%d matches)", what, matches);
    }
    return address;
}

std::wstring ModulePath() {
    wchar_t buffer[MAX_PATH * 4];
    const DWORD length = GetModuleFileNameW(g_module, buffer, static_cast<DWORD>(sizeof(buffer) / sizeof(buffer[0])));
    return std::wstring(buffer, length);
}

std::wstring ReplaceExtension(const std::wstring& path, const wchar_t* extension) {
    const size_t slash = path.find_last_of(L"\\/");
    const size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash)) return path + extension;
    return path.substr(0, dot) + extension;
}

void Initialize() {
    const std::wstring modulePath = ModulePath();
    logx::Open(ReplaceExtension(modulePath, L".log").c_str());
    logx::Write("Tekken 8 FPS Unlocker loaded");

    const Config config = LoadConfig(ReplaceExtension(modulePath, L".ini").c_str());
    if (config.fpsLimit > 0.0f) {
        logx::Write("FPS limit: %g", config.fpsLimit);
    } else {
        logx::Write("FPS limit: unlimited");
    }

    scan::Range code;
    if (!scan::GetMainCodeSection(code)) {
        logx::Write("ERROR: could not locate the game's code section, nothing was changed");
        return;
    }

    // The simulation tick is the one piece everything else depends on. Retry for a while in case the
    // executable is still being unpacked when the plugin is loaded.
    uint8_t* logicTick = nullptr;
    for (int attempt = 0; attempt < 120 && !logicTick; ++attempt) {
        if (attempt > 0) Sleep(250);
        logicTick = scan::FindUnique(code, sig::kLogicTick);
    }
    if (!logicTick) {
        logx::Write("ERROR: simulation tick not found (unsupported game version?), nothing was changed");
        return;
    }
    logx::Write("Found simulation tick at %p", logicTick);

    fps::Addresses fpsAddresses;
    fpsAddresses.logicTick = logicTick;

    if (uint8_t* p = Find(code, sig::kEngineTickCall, "engine tick call")) {
        fpsAddresses.engine = reinterpret_cast<void**>(scan::RipRelative(p + 3));
    } else if (uint8_t* q = Find(code, sig::kEngineAssign, "engine assignment")) {
        fpsAddresses.engine = reinterpret_cast<void**>(scan::RipRelative(q + 3));
    }
    if (!fpsAddresses.engine) {
        logx::Write("ERROR: engine object not found (unsupported game version?), nothing was changed");
        return;
    }

    if (uint8_t* p = Find(code, sig::kMaxFps, "t.MaxFPS")) {
        fpsAddresses.maxFpsData = reinterpret_cast<float**>(scan::RipRelative(p + 3));
    } else {
        logx::Write("WARNING: without t.MaxFPS the configured FPS limit cannot be applied");
    }

    fpsAddresses.frameRateFlagsOffset = ue::off::UEngine_FrameRateFlags;
    fpsAddresses.fixedFrameRateOffset = ue::off::UEngine_FixedFrameRate;
    if (uint8_t* p = Find(code, sig::kFixedFrameRate, "fixed frame rate check")) {
        fpsAddresses.frameRateFlagsOffset = *reinterpret_cast<uint32_t*>(p + 2);
        fpsAddresses.fixedFrameRateOffset = *reinterpret_cast<uint32_t*>(p + 16);
    }
    logx::Write("Engine offsets: frame rate flags 0x%X, FixedFrameRate 0x%X", fpsAddresses.frameRateFlagsOffset,
                fpsAddresses.fixedFrameRateOffset);
    fpsAddresses.setUseFixedFrameRate = Find(code, sig::kSetUseFixedFrameRate, "fixed frame rate setter");

    interp::Addresses interpAddresses;
    interpAddresses.code = code;
    interpAddresses.doUpdateCamera = Find(code, sig::kDoUpdateCamera, "camera update");
    interpAddresses.setActorLocationAndRotation =
        Find(code, sig::kSetActorLocationAndRotation, "SetActorLocationAndRotation");
    interpAddresses.performAnimationProcessing =
        Find(code, sig::kPerformAnimationProcessing, "PerformAnimationProcessing");
    interpAddresses.fnameToString = Find(code, sig::kFNameToString, "FName::ToString");

    // Hook only once the engine object exists: by then the executable is fully initialized and none of
    // the hooked functions are running yet.
    logx::Write("Waiting for the engine to start...");
    for (int waited = 0; !*fpsAddresses.engine; waited += 10) {
        if (waited >= 10 * 60 * 1000) {
            logx::Write("ERROR: the engine never started, nothing was changed");
            return;
        }
        Sleep(10);
    }

    MH_STATUS status = MH_Initialize();
    if (status != MH_OK) {
        logx::Write("ERROR: MinHook initialization failed (%s), nothing was changed", MH_StatusToString(status));
        return;
    }
    if (!fps::Install(fpsAddresses, config.fpsLimit)) {
        MH_Uninitialize();
        return;
    }
    interp::Install(interpAddresses);

    status = MH_EnableHook(MH_ALL_HOOKS);
    if (status != MH_OK) {
        logx::Write("ERROR: could not enable the hooks (%s)", MH_StatusToString(status));
        MH_DisableHook(MH_ALL_HOOKS);
        return;
    }
    logx::Write("Hooks installed, frame rate unlocked");
}

DWORD WINAPI InitializeThread(LPVOID) {
    Initialize();
    return 0;
}

}  // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = module;
        DisableThreadLibraryCalls(module);
        HANDLE thread = CreateThread(nullptr, 0, InitializeThread, nullptr, 0, nullptr);
        if (thread) CloseHandle(thread);
    }
    return TRUE;
}
