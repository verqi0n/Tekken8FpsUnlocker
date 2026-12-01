// End-to-end test host for the plugin.
//
// It imitates the parts of the game the plugin touches: machine code with the same entry bytes as the
// hooked game functions, an "engine" object, a fixed 60 Hz simulation and reflection data for a character
// actor. The plugin is loaded into it exactly like the ASI loader does and the test checks that:
//  - without a fight on screen nothing changes: one simulation tick per frame, engine settings untouched;
//  - with two fighters on screen the frame rate is unlocked, the simulation still runs at 60 ticks per
//    second and everything the plugin interpolates moves in perfectly even steps;
//  - the game's own settings come back when the fighters are gone.
//
//   mock_game <path to Tekken8FpsUnlocker.asi>

#include <windows.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <initializer_list>

#include "ue.h"

// Zero-initialized space the fake game functions are assembled into. The linker merges this section into
// .text (see CMakeLists.txt) because the plugin only searches the code section, like in the real game.
#pragma section(".stub", execute, read)
__declspec(allocate(".stub")) const uint8_t g_codeArea[0x4000] = {};

namespace {

int g_failures = 0;

void Check(bool condition, const char* what) {
    if (!condition) {
        ++g_failures;
        std::printf("FAILED: %s\n", what);
    }
}

template <typename T>
void Put(void* base, size_t offset, T value) {
    std::memcpy(static_cast<uint8_t*>(base) + offset, &value, sizeof(T));
}

// --- Fake simulation ---------------------------------------------------------------------------------

int g_simulationTicks = 0;
double g_lastSimulationDelta = 0.0;

struct Simulation {
    void** vtable;
};

void SimulationUnused(void*) {}

void SimulationTick(void*, double deltaSeconds) {
    ++g_simulationTicks;
    g_lastSimulationDelta = deltaSeconds;
}

void* g_simulationVtable[] = {reinterpret_cast<void*>(&SimulationUnused), reinterpret_cast<void*>(&SimulationUnused),
                              reinterpret_cast<void*>(&SimulationTick)};
Simulation g_simulation{g_simulationVtable};
Simulation* g_simulationPtr = &g_simulation;

// State produced by the simulation: everything moves a fixed amount per tick.
double CharacterX(int index) { return 100.0 * index + 10.0 * g_simulationTicks; }
double CharacterYaw() { return 1.0 * g_simulationTicks; }
double BoneX(int bone) { return 1.0 * g_simulationTicks + bone; }
double CameraX() { return 5.0 * g_simulationTicks; }

// --- Fake engine globals -----------------------------------------------------------------------------

alignas(16) uint8_t g_engineObject[0x1000] = {};
void* g_enginePtr = nullptr;  // "GEngine", set once the engine has "started"
double g_appDeltaTime = 0.0;
float g_maxFpsData[2] = {60.0f, 60.0f};
float* g_maxFpsPtr = g_maxFpsData;
uint8_t g_namePoolInitialized = 1;

// --- Fake names --------------------------------------------------------------------------------------

const wchar_t* const kNames[] = {L"None",        L"Class",           L"Function", L"Actor", L"PolarisCharacterActor",
                                 L"BP_Fighter_C", L"GetMeshComponent", L"Crate_C",  L"Fighter"};
enum NameIndex : uint32_t {
    NAME_None, NAME_Class, NAME_Function, NAME_Actor, NAME_CharacterActor,
    NAME_FighterClass, NAME_GetMeshComponent, NAME_CrateClass, NAME_Fighter
};

// FName::AppendString(FString&)
void AppendNameImpl(const uint32_t* name, ue::FString* out) {
    const wchar_t* text = kNames[name[0]];
    const int32_t length = static_cast<int32_t>(std::wcslen(text));
    const int32_t start = out->Num > 0 ? out->Num - 1 : 0;
    const int32_t needed = start + length + 1;
    if (needed > out->Max) {
        out->Data = static_cast<wchar_t*>(std::realloc(out->Data, sizeof(wchar_t) * needed));
        out->Max = needed;
    }
    std::memcpy(out->Data + start, text, sizeof(wchar_t) * (length + 1));
    out->Num = needed;
}

// --- Fake objects ------------------------------------------------------------------------------------

constexpr size_t kMeshGetterVtableOffset = 0x8D0;

struct FakeObject {
    alignas(16) uint8_t bytes[0x400] = {};
};

FakeObject g_classClass, g_functionClass, g_actorClass, g_characterClass, g_fighterClass, g_crateClass;
FakeObject g_getMeshFunction;
FakeObject g_fighters[2], g_crate;
FakeObject g_meshComponents[2];
void* g_actorVtable[kMeshGetterVtableOffset / 8 + 1] = {};

void* GetMeshComponentImpl(void* actor) {
    void* mesh;
    std::memcpy(&mesh, static_cast<uint8_t*>(actor) + 0x300, sizeof(mesh));
    return mesh;
}

void InitObject(FakeObject& object, FakeObject* cls, uint32_t nameIndex, uint32_t nameNumber = 0) {
    Put<void*>(&object, 0x00, g_actorVtable);
    Put<void*>(&object, ue::off::UObject_Class, cls);
    Put<uint32_t>(&object, ue::off::UObject_Name, nameIndex);
    Put<uint32_t>(&object, ue::off::UObject_Name + 4, nameNumber);
}

// --- Fake game functions (the bodies behind the assembled entry stubs) ---------------------------------

// What the "engine" ended up applying.
ue::FVector g_appliedLocation[3];
ue::FRotator g_appliedRotation[3];
int g_setTransformCalls = 0;

// AActor::SetActorLocationAndRotation body. `root` is what the stub loaded from actor + 0x1A0.
bool SetTransformImpl(void* root, const ue::FVector* location, const ue::FRotator* rotation) {
    const intptr_t index = reinterpret_cast<intptr_t>(root) - 1;
    g_appliedLocation[index] = *location;
    g_appliedRotation[index] = *rotation;
    ++g_setTransformCalls;
    return true;
}

constexpr int kBoneCount = 6;

// USkeletalMeshComponent::PerformAnimationProcessing body: evaluates the pose from the simulation state.
void EvaluateAnimationImpl(void*, void*, void*, bool, ue::TArray<ue::FTransform>* outSpaceBases, void*, void*, void*,
                           void*) {
    for (int i = 0; i < outSpaceBases->Num; ++i) {
        ue::FTransform& bone = outSpaceBases->Data[i];
        bone.Rotation = ue::ToQuat({0.0, CharacterYaw(), 0.0});
        bone.Translation = {BoneX(i), 2.0, 3.0};
        bone.Scale3D = {1.0, 1.0, 1.0};
    }
}

// APlayerCameraManager::DoUpdateCamera body: fills the camera cache from the simulation state.
alignas(16) uint8_t g_cameraManager[0x2400] = {};

void UpdateCameraImpl(void* manager, float) {
    uint8_t* pov = static_cast<uint8_t*>(manager) + ue::off::CameraManager_POV;
    Put<ue::FVector>(pov, ue::off::POV_Location, {CameraX(), -300.0, 120.0});
    Put<ue::FRotator>(pov, ue::off::POV_Rotation, {-5.0, 90.0, 0.0});
    Put<float>(pov, ue::off::POV_FOV, 45.0f);
}

// --- Tiny assembler ----------------------------------------------------------------------------------

struct Assembler {
    uint8_t* cursor;

    uint8_t* Here() const { return cursor; }
    void Bytes(std::initializer_list<uint8_t> bytes) {
        for (uint8_t b : bytes) *cursor++ = b;
    }
    void Rel32(const void* target) {
        const int32_t rel = static_cast<int32_t>(static_cast<const uint8_t*>(target) - (cursor + 4));
        std::memcpy(cursor, &rel, 4);
        cursor += 4;
    }
    void MovRaxImm64(const void* value) {
        Bytes({0x48, 0xB8});
        std::memcpy(cursor, &value, 8);
        cursor += 8;
    }
    void PadTo(uint8_t* address) {
        while (cursor < address) *cursor++ = 0xCC;
    }
    void Gap() { PadTo(cursor + 32); }
};

using LogicTickFn = void (*)(double);
using SetTransformFn = bool (*)(void*, ue::FVector*, ue::FRotator*, bool, void*, uint8_t);
using EvaluateAnimationFn = void (*)(void*, void*, void*, bool, ue::TArray<ue::FTransform>*, void*, void*, void*,
                                     void*);
using UpdateCameraFn = void (*)(void*, float);

LogicTickFn g_logicTick = nullptr;
SetTransformFn g_setTransform = nullptr;
EvaluateAnimationFn g_evaluateAnimation = nullptr;
UpdateCameraFn g_updateCamera = nullptr;
uint8_t* g_meshGetterThunk = nullptr;

void AssembleGameCode() {
    uint8_t* area = const_cast<uint8_t*>(g_codeArea);
    DWORD oldProtect = 0;
    VirtualProtect(area, sizeof(g_codeArea), PAGE_EXECUTE_READWRITE, &oldProtect);
    std::memset(area, 0xCC, sizeof(g_codeArea));
    Assembler a{area + 16};

    // Simulation callback: if (g_simulationPtr) g_simulationPtr->Tick(delta);
    g_logicTick = reinterpret_cast<LogicTickFn>(a.Here());
    a.Bytes({0x48, 0x8B, 0x0D});
    a.Rel32(&g_simulationPtr);
    a.Bytes({0x48, 0x85, 0xC9, 0x74, 0x0A, 0x48, 0x8B, 0x01, 0x0F, 0x28, 0xC8, 0x48, 0xFF, 0x60, 0x10, 0xC3});
    a.Gap();

    // Engine loop fragment: GEngine->Tick(FApp::DeltaTime, idle). Never executed, only located.
    a.Bytes({0x48, 0x8B, 0x0D});
    a.Rel32(&g_enginePtr);
    a.Bytes({0x45, 0x0F, 0xB6, 0xC4, 0xF2, 0x0F, 0x10, 0x0D});
    a.Rel32(&g_appDeltaTime);
    a.Bytes({0x66, 0x0F, 0x5A, 0xC9, 0x48, 0x8B, 0x01, 0xFF, 0x90, 0xF8, 0x02, 0x00, 0x00});
    a.Gap();

    // GetMaxTickRate fragment reading t.MaxFPS. Never executed, only located.
    a.Bytes({0x48, 0x8B, 0x3D});
    a.Rel32(&g_maxFpsPtr);
    a.Bytes({0xE8, 0, 0, 0, 0, 0x84, 0xC0, 0x75, 0x09, 0xE8, 0, 0, 0, 0, 0x84, 0xC0, 0x74, 0x02, 0x33, 0xDB,
             0xF3, 0x0F, 0x10, 0x04, 0x1F});
    a.Gap();

    // UpdateTimeAndHandleMaxTickRate fragment testing bUseFixedFrameRate. Never executed, only located.
    a.Bytes({0xF6, 0x86, 0xDC, 0x09, 0x00, 0x00, 0x40, 0x0F, 0x28, 0xD6, 0x74, 0x28,
             0xF3, 0x0F, 0x10, 0x86, 0xE0, 0x09, 0x00, 0x00});
    a.Gap();

    // APlayerCameraManager::DoUpdateCamera
    g_updateCamera = reinterpret_cast<UpdateCameraFn>(a.Here());
    a.Bytes({0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x18, 0x55, 0x56, 0x57, 0x48, 0x81, 0xEC, 0x50, 0x08, 0x00, 0x00});
    a.MovRaxImm64(&UpdateCameraImpl);
    a.Bytes({0xFF, 0xD0});
    a.Bytes({0x48, 0x81, 0xC4, 0x50, 0x08, 0x00, 0x00, 0x5F, 0x5E, 0x5D, 0x48, 0x8B, 0x5C, 0x24, 0x18, 0xC3});
    a.Gap();

    // AActor::SetActorLocationAndRotation
    {
        uint8_t* start = a.Here();
        g_setTransform = reinterpret_cast<SetTransformFn>(start);
        a.Bytes({0x48, 0x81, 0xEC, 0x68, 0x01, 0x00, 0x00, 0x48, 0x8B, 0x89, 0xA0, 0x01, 0x00, 0x00,
                 0x48, 0x85, 0xC9, 0x74, 0x71});
        a.MovRaxImm64(&SetTransformImpl);
        a.Bytes({0xFF, 0xD0, 0x48, 0x81, 0xC4, 0x68, 0x01, 0x00, 0x00, 0xC3});
        a.PadTo(start + 19 + 0x71);  // target of the "no root component" branch
        a.Bytes({0x32, 0xC0, 0x48, 0x81, 0xC4, 0x68, 0x01, 0x00, 0x00, 0xC3});
        a.Gap();
    }

    // USkeletalMeshComponent::PerformAnimationProcessing
    {
        uint8_t* start = a.Here();
        g_evaluateAnimation = reinterpret_cast<EvaluateAnimationFn>(start);
        a.Bytes({0x48, 0x85, 0xD2, 0x0F, 0x84, 0x49, 0x07, 0x00, 0x00});
        a.MovRaxImm64(&EvaluateAnimationImpl);
        a.Bytes({0xFF, 0xE0});
        a.PadTo(start + 9 + 0x749);  // target of the "no skeletal mesh" branch
        a.Bytes({0xC3});
        a.Gap();
    }

    // FName::AppendString
    a.Bytes({0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x80, 0x3D});
    a.Rel32(&g_namePoolInitialized - 1);  // the displacement is followed by a one-byte immediate
    a.Bytes({0x00, 0x48, 0x8B, 0xF2});
    a.MovRaxImm64(&AppendNameImpl);
    a.Bytes({0xFF, 0xD0, 0x48, 0x83, 0xC4, 0x20, 0x5F, 0x48, 0x8B, 0x5C, 0x24, 0x10, 0x48, 0x8B, 0x74, 0x24, 0x18,
             0xC3});
    a.Gap();

    // Script thunk of GetMeshComponent: forwards to a virtual getter. Never executed, only parsed.
    g_meshGetterThunk = a.Here();
    a.Bytes({0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0x42, 0x20, 0x45, 0x33, 0xC9, 0x48, 0x85, 0xC0,
             0x49, 0x8B, 0xD8, 0x41, 0x0F, 0x95, 0xC1, 0x4C, 0x03, 0xC8, 0x4C, 0x89, 0x4A, 0x20,
             0x48, 0x8B, 0x01, 0xFF, 0x90, 0xD0, 0x08, 0x00, 0x00, 0x48, 0x89, 0x03, 0x48, 0x83, 0xC4, 0x20,
             0x5B, 0xC3});
    a.PadTo(a.Here() + 0x80);

    FlushInstructionCache(GetCurrentProcess(), area, sizeof(g_codeArea));
}

void BuildObjects() {
    g_actorVtable[kMeshGetterVtableOffset / 8] = reinterpret_cast<void*>(&GetMeshComponentImpl);

    InitObject(g_classClass, &g_classClass, NAME_Class);
    InitObject(g_functionClass, &g_classClass, NAME_Function);
    Put<uint64_t>(&g_functionClass, ue::off::UClass_CastFlags, ue::off::CastClass_UFunction);
    InitObject(g_actorClass, &g_classClass, NAME_Actor);
    InitObject(g_characterClass, &g_classClass, NAME_CharacterActor);
    Put<void*>(&g_characterClass, ue::off::UStruct_Super, &g_actorClass);
    Put<void*>(&g_characterClass, ue::off::UStruct_Children, &g_getMeshFunction);
    InitObject(g_fighterClass, &g_classClass, NAME_FighterClass);
    Put<void*>(&g_fighterClass, ue::off::UStruct_Super, &g_characterClass);
    InitObject(g_crateClass, &g_classClass, NAME_CrateClass);
    Put<void*>(&g_crateClass, ue::off::UStruct_Super, &g_actorClass);

    InitObject(g_getMeshFunction, &g_functionClass, NAME_GetMeshComponent);
    Put<void*>(&g_getMeshFunction, ue::off::UFunction_Func, g_meshGetterThunk);

    for (int i = 0; i < 2; ++i) {
        InitObject(g_fighters[i], &g_fighterClass, NAME_Fighter, static_cast<uint32_t>(i + 1));
        Put<intptr_t>(&g_fighters[i], 0x1A0, i + 1);  // "root component": index + 1
        Put<void*>(&g_fighters[i], 0x300, &g_meshComponents[i]);
    }
    InitObject(g_crate, &g_crateClass, NAME_CrateClass, 7);
    Put<intptr_t>(&g_crate, 0x1A0, 3);

    g_engineObject[0x9DC] = 0x7F;  // all flags set, including bUseFixedFrameRate (0x40)
    Put<float>(g_engineObject, 0x9E0, 60.0f);
}

// --- Frame loop --------------------------------------------------------------------------------------

struct FrameResult {
    double characterX[2];
    double characterYaw[2];
    double crateX;
    double boneX[2];
    double boneYaw[2];
    double cameraX;
    float cameraFov;
};

alignas(16) ue::FTransform g_poses[2][kBoneCount];

// One engine frame: simulation callback(s), actor updates, animation evaluation, camera update.
// `fighters` is the number of fighters (0 to 2) that exist in the scene being rendered.
FrameResult RunFrame(double deltaSeconds, int simulationCallsPerFrame, int fighters = 2) {
    for (int i = 0; i < simulationCallsPerFrame; ++i) g_logicTick(deltaSeconds);

    FrameResult result{};
    for (int i = 0; i < fighters; ++i) {
        ue::FVector location{CharacterX(i), 50.0, 0.0};
        ue::FRotator rotation{0.0, CharacterYaw(), 0.0};
        g_setTransform(&g_fighters[i], &location, &rotation, false, nullptr, 0);
        result.characterX[i] = g_appliedLocation[i].X;
        result.characterYaw[i] = g_appliedRotation[i].Yaw;

        ue::TArray<ue::FTransform> pose{g_poses[i], kBoneCount, kBoneCount};
        g_evaluateAnimation(&g_meshComponents[i], &g_poses, &g_poses, true, &pose, nullptr, nullptr, nullptr,
                            nullptr);
        result.boneX[i] = g_poses[i][0].Translation.X;
        result.boneYaw[i] = ue::ToRotator(g_poses[i][kBoneCount - 1].Rotation).Yaw;
    }

    // An actor that is not a character must never be altered.
    ue::FVector crateLocation{CharacterX(0) * 3.0, 1.0, 2.0};
    ue::FRotator crateRotation{0.0, 0.0, 0.0};
    g_setTransform(&g_crate, &crateLocation, &crateRotation, false, nullptr, 0);
    result.crateX = g_appliedLocation[2].X;
    Check(g_appliedLocation[2].X == CharacterX(0) * 3.0, "non-character actor is left untouched");

    g_updateCamera(g_cameraManager, static_cast<float>(deltaSeconds));
    const uint8_t* pov = g_cameraManager + ue::off::CameraManager_POV;
    ue::FVector cameraLocation;
    std::memcpy(&cameraLocation, pov + ue::off::POV_Location, sizeof(cameraLocation));
    std::memcpy(&result.cameraFov, pov + ue::off::POV_FOV, sizeof(float));
    result.cameraX = cameraLocation.X;
    return result;
}

bool Near(double a, double b, double tolerance = 1e-6) {
    return std::fabs(a - b) <= tolerance;
}

// Renders `frames` frames at `fps` and checks simulation speed and smoothness of everything interpolated.
void RunScenario(const char* name, double fps, int frames, int simulationCallsPerFrame, float engineFrameRate) {
    std::printf("scenario: %s\n", name);
    Put<float>(g_engineObject, 0x9E0, engineFrameRate);
    const double delta = 1.0 / fps;
    // Movement per rendered frame when one simulated second takes one real second.
    const double ticksPerFrame = 60.0 / fps;

    const int warmupFrames = static_cast<int>(fps / 4);
    for (int i = 0; i < warmupFrames; ++i) RunFrame(delta, simulationCallsPerFrame);

    const int ticksBefore = g_simulationTicks;
    FrameResult previous = RunFrame(delta, simulationCallsPerFrame);
    int unevenFrames = 0;
    for (int i = 0; i < frames; ++i) {
        const FrameResult current = RunFrame(delta, simulationCallsPerFrame);
        bool even = true;
        for (int c = 0; c < 2; ++c) {
            even &= Near(current.characterX[c] - previous.characterX[c], 10.0 * ticksPerFrame);
            even &= Near(ue::NormalizeAxis(current.characterYaw[c] - previous.characterYaw[c]), 1.0 * ticksPerFrame,
                         1e-3);
            even &= Near(current.boneX[c] - previous.boneX[c], 1.0 * ticksPerFrame);
            even &= Near(ue::NormalizeAxis(current.boneYaw[c] - previous.boneYaw[c]), 1.0 * ticksPerFrame, 1e-3);
        }
        even &= Near(current.cameraX - previous.cameraX, 5.0 * ticksPerFrame);
        even &= current.cameraFov == 45.0f;
        if (!even && unevenFrames++ < 3) {
            std::printf("  uneven frame %d: character %+f (expected %+f), bone %+f, camera %+f\n", i,
                        current.characterX[0] - previous.characterX[0], 10.0 * ticksPerFrame,
                        current.boneX[0] - previous.boneX[0], current.cameraX - previous.cameraX);
        }
        previous = current;
    }
    Check(unevenFrames == 0, "all interpolated motion advances in even steps");

    const int ticks = g_simulationTicks - ticksBefore;
    const double expectedTicks = (frames + 1) * ticksPerFrame;
    std::printf("  %d frames -> %d simulation ticks (expected %.1f)\n", frames + 1, ticks, expectedTicks);
    Check(std::fabs(ticks - expectedTicks) <= 1.5, "simulation runs at 60 ticks per second");
    Check(g_lastSimulationDelta == 1.0 / 60.0, "simulation always receives a 60 Hz step");
    Check((g_engineObject[0x9DC] & 0x40) == 0, "fixed frame rate flag is cleared");
    Check(g_engineObject[0x9DC] == 0x3F, "other engine flags are preserved");
    Check(g_maxFpsData[0] == 400.0f && g_maxFpsData[1] == 400.0f, "t.MaxFPS carries the configured limit");
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) {
        std::printf("usage: mock_game <plugin.asi>\n");
        return 2;
    }

    AssembleGameCode();
    BuildObjects();

    // The game without the plugin: one tick per frame.
    g_logicTick(1.0 / 60.0);
    Check(g_simulationTicks == 1, "assembled simulation callback works");
    g_simulationTicks = 0;

    if (!LoadLibraryW(argv[1])) {
        std::printf("could not load the plugin (error %lu)\n", GetLastError());
        return 2;
    }

    // The plugin waits for the engine object before hooking.
    Sleep(300);
    Check(*reinterpret_cast<const uint8_t*>(g_logicTick) != 0xE9, "nothing is hooked before the engine exists");
    g_enginePtr = g_engineObject;
    bool hooked = false;
    for (int i = 0; i < 1000 && !hooked; ++i) {
        Sleep(10);
        hooked = *reinterpret_cast<const uint8_t*>(g_logicTick) == 0xE9 &&
                 *reinterpret_cast<const uint8_t*>(g_evaluateAnimation) == 0xE9;
    }
    if (!hooked) {
        std::printf("the plugin did not install its hooks\n");
        return 1;
    }
    Sleep(100);

    // A scene without fighters (boot, menus): the plugin must not change anything.
    std::printf("scenario: no fighters on screen\n");
    for (int i = 0; i < 300; ++i) {
        const int ticksBefore = g_simulationTicks;
        const double delta = 1.0 / 60.0 + i * 1e-6;
        const FrameResult frame = RunFrame(delta, 1, 0);
        Check(g_simulationTicks == ticksBefore + 1, "one simulation tick per frame");
        Check(g_lastSimulationDelta == delta, "simulation receives the engine's frame time");
        Check(frame.cameraX == CameraX(), "camera is left untouched");
    }
    Check(g_engineObject[0x9DC] == 0x7F, "engine flags are left untouched");
    Check(g_maxFpsData[0] == 60.0f && g_maxFpsData[1] == 60.0f, "t.MaxFPS is left untouched");

    // A single character (menus, customization) is not a fight: still nothing changes.
    std::printf("scenario: a single character on screen\n");
    ULONGLONG start = GetTickCount64();
    while (GetTickCount64() - start < 1500) {
        const int ticksBefore = g_simulationTicks;
        RunFrame(1.0 / 60.0, 1, 1);
        Check(g_simulationTicks == ticksBefore + 1, "one simulation tick per frame with a single character");
        Sleep(2);
    }
    Check(g_engineObject[0x9DC] == 0x7F, "engine flags are left untouched with a single character");

    // Two fighters appear: after a short while the frame rate gets unlocked.
    std::printf("scenario: fighters appear\n");
    start = GetTickCount64();
    while ((g_engineObject[0x9DC] & 0x40) != 0 && GetTickCount64() - start < 5000) {
        const int ticksBefore = g_simulationTicks;
        RunFrame(1.0 / 60.0, 1);
        if ((g_engineObject[0x9DC] & 0x40) != 0) {
            Check(g_simulationTicks == ticksBefore + 1, "still one simulation tick per frame before unlocking");
        }
        Sleep(2);
    }
    const ULONGLONG unlockDelay = GetTickCount64() - start;
    std::printf("  unlocked after %llu ms\n", unlockDelay);
    Check((g_engineObject[0x9DC] & 0x40) == 0, "frame rate gets unlocked with fighters on screen");
    Check(unlockDelay >= 900 && unlockDelay <= 2500, "unlocking waits about a second");

    RunScenario("240 FPS", 240.0, 2400, 1, 60.0f);
    RunScenario("144 FPS", 144.0, 1440, 1, 60.0f);
    RunScenario("400 FPS", 400.0, 4000, 1, 60.0f);
    RunScenario("60 FPS", 60.0, 600, 1, 60.0f);
    RunScenario("240 FPS, game in 30 FPS mode with two simulation steps per frame", 240.0, 2400, 2, 30.0f);
    Put<float>(g_engineObject, 0x9E0, 60.0f);

    // Fighters disappear: the game's own settings come back and nothing is altered anymore.
    std::printf("scenario: fighters disappear\n");
    start = GetTickCount64();
    while ((g_engineObject[0x9DC] & 0x40) == 0 && GetTickCount64() - start < 5000) {
        RunFrame(1.0 / 240.0, 1, 0);
        Sleep(2);
    }
    const ULONGLONG lockDelay = GetTickCount64() - start;
    std::printf("  locked again after %llu ms\n", lockDelay);
    Check(g_engineObject[0x9DC] == 0x7F, "fixed frame rate flag is restored");
    Check(g_maxFpsData[0] == 60.0f && g_maxFpsData[1] == 60.0f, "t.MaxFPS is restored");
    Check(lockDelay >= 300 && lockDelay <= 2000, "locking happens shortly after the fighters are gone");
    for (int i = 0; i < 300; ++i) {
        const int ticksBefore = g_simulationTicks;
        const FrameResult frame = RunFrame(1.0 / 60.0, 1, 0);
        Check(g_simulationTicks == ticksBefore + 1, "one simulation tick per frame again");
        Check(frame.cameraX == CameraX(), "camera is left untouched again");
    }

    if (g_failures == 0) {
        std::printf("All mock game checks passed\n");
        return 0;
    }
    std::printf("%d check(s) failed\n", g_failures);
    return 1;
}
