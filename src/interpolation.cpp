#include "interpolation.h"

#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstring>
#include <vector>

#include <MinHook.h>

#include "fps_unlocker.h"
#include "log.h"
#include "ue.h"

namespace interp {

namespace {

using ue::FQuat;
using ue::FRotator;
using ue::FTransform;
using ue::FVector;

// --- Tuning ------------------------------------------------------------------------------------------

constexpr int kMaxCharacters = 8;
constexpr int kMaxCameras = 4;
constexpr int32_t kMaxBones = 4096;
// A sample that is this many ticks old is not blended from; the object simply was not updated.
constexpr uint32_t kMaxTickGap = 8;
// Character slots that are not updated for this many ticks are released.
constexpr uint32_t kSlotExpiryTicks = 600;
// How often the skeletal mesh of a tracked character is queried again.
constexpr uint32_t kMeshRefreshTicks = 30;
// A character counts as being on screen when it was updated within this many ticks.
constexpr uint32_t kFighterActiveTicks = 30;

// Movement larger than this within a single tick is a teleport or a camera cut and is shown instantly.
constexpr double kActorSnapDistance = 150.0;
constexpr double kActorSnapQuatDot = 0.9239;   // more than ~45 degrees
constexpr double kCameraSnapDistance = 200.0;
constexpr double kCameraSnapQuatDot = 0.9659;  // more than ~30 degrees
constexpr float kCameraSnapFov = 15.0f;

const wchar_t kCharacterClassName[] = L"PolarisCharacterActor";
const wchar_t kMeshGetterName[] = L"GetMeshComponent";

// --- Game function types -----------------------------------------------------------------------------

using DoUpdateCameraFn = void (*)(void* self, float deltaTime);
using SetActorLocationAndRotationFn = bool (*)(void* self, FVector* location, FRotator* rotation, bool sweep,
                                               void* outHit, uint8_t teleport);
using PerformAnimationProcessingFn = void (*)(void* self, void* skeletalMesh, void* animInstance, bool doEvaluation,
                                              ue::TArray<FTransform>* outSpaceBases, void* outBoneSpaceTransforms,
                                              void* outRootBoneTranslation, void* outCurve, void* outAttributes);
using FNameToStringFn = void (*)(const void* name, ue::FString* out);
using MeshGetterFn = void* (*)(void* self);

Addresses g_addr;
DoUpdateCameraFn g_originalDoUpdateCamera = nullptr;
SetActorLocationAndRotationFn g_originalSetActorLocationAndRotation = nullptr;
PerformAnimationProcessingFn g_originalPerformAnimationProcessing = nullptr;
FNameToStringFn g_fnameToString = nullptr;

std::atomic<bool> g_cameraEnabled{false};
std::atomic<bool> g_actorsEnabled{false};
std::atomic<bool> g_meshesEnabled{false};

template <typename T>
inline T Read(const void* base, size_t offset) {
    return *reinterpret_cast<const T*>(static_cast<const uint8_t*>(base) + offset);
}

// --- Object names and classes (game thread only) -----------------------------------------------------

// Reused output buffer for FName::ToString. Its memory belongs to the game's allocator, so it is never
// freed here; resetting Num makes the game reuse the same allocation.
ue::FString g_nameBuffer{};

bool NameEquals(const void* object, const wchar_t* expected, size_t expectedLength) {
    g_nameBuffer.Num = 0;
    g_fnameToString(static_cast<const uint8_t*>(object) + ue::off::UObject_Name, &g_nameBuffer);
    bool equal = false;
    const size_t num = g_nameBuffer.Num > 0 ? static_cast<size_t>(g_nameBuffer.Num) : 0;
    if (g_nameBuffer.Data && num >= expectedLength) {
        equal = std::memcmp(g_nameBuffer.Data, expected, expectedLength * sizeof(wchar_t)) == 0 &&
                (num == expectedLength || g_nameBuffer.Data[expectedLength] == L'\0');
    }
    g_nameBuffer.Num = 0;
    return equal;
}

template <size_t N>
bool NameEquals(const void* object, const wchar_t (&expected)[N]) {
    return NameEquals(object, expected, N - 1);
}

// Returns the character base class when `cls` is (or derives from) it, nullptr otherwise.
void* FindCharacterClass(void* cls) {
    int depth = 0;
    for (void* c = cls; c && depth < 64; c = Read<void*>(c, ue::off::UStruct_Super), ++depth) {
        if (NameEquals(c, kCharacterClassName)) return c;
    }
    return nullptr;
}

struct ClassCacheEntry {
    void* cls = nullptr;
    uint64_t name = 0;
    void* characterClass = nullptr;
};
ClassCacheEntry g_classCache[1024];

void* ClassifyCached(void* cls) {
    if (!cls) return nullptr;
    const uint64_t name = Read<uint64_t>(cls, ue::off::UObject_Name);
    const size_t index = static_cast<size_t>((reinterpret_cast<uintptr_t>(cls) * 0x9E3779B97F4A7C15ull) >> 54);
    ClassCacheEntry& entry = g_classCache[index];
    if (entry.cls == cls && entry.name == name) return entry.characterClass;
    entry.characterClass = FindCharacterClass(cls);
    entry.cls = cls;
    entry.name = name;
    return entry.characterClass;
}

// --- Character mesh getter ---------------------------------------------------------------------------

// The character class exposes "GetMeshComponent" to scripts. Its native thunk is a tiny function that
// forwards to the real getter, so the getter is taken from the thunk's code instead of going through the
// script VM.
struct MeshGetter {
    void* characterClass = nullptr;
    int kind = 0;  // 0 = unavailable, 1 = virtual, 2 = direct call
    uint32_t vtableOffset = 0;
    MeshGetterFn direct = nullptr;
};
MeshGetter g_meshGetter;

void* FindFunction(void* cls, const wchar_t* name, size_t nameLength) {
    int depth = 0;
    for (void* c = cls; c && depth < 64; c = Read<void*>(c, ue::off::UStruct_Super), ++depth) {
        int guard = 0;
        for (void* field = Read<void*>(c, ue::off::UStruct_Children); field && guard < 8192;
             field = Read<void*>(field, ue::off::UField_Next), ++guard) {
            void* fieldClass = Read<void*>(field, ue::off::UObject_Class);
            if (!fieldClass) continue;
            if (!(Read<uint64_t>(fieldClass, ue::off::UClass_CastFlags) & ue::off::CastClass_UFunction)) continue;
            if (NameEquals(field, name, nameLength)) return field;
        }
    }
    return nullptr;
}

void ResolveMeshGetter(void* characterClass) {
    if (g_meshGetter.characterClass == characterClass) return;
    g_meshGetter = MeshGetter{};
    g_meshGetter.characterClass = characterClass;

    void* function = FindFunction(characterClass, kMeshGetterName, sizeof(kMeshGetterName) / sizeof(wchar_t) - 1);
    if (!function) {
        logx::Write("WARNING: %ls not found, character animation will not be interpolated", kMeshGetterName);
        return;
    }
    const uint8_t* thunk = Read<const uint8_t*>(function, ue::off::UFunction_Func);
    if (!g_addr.code.Contains(thunk) || !g_addr.code.Contains(thunk + 0x50)) {
        logx::Write("WARNING: unexpected native thunk %p, character animation will not be interpolated", thunk);
        return;
    }

    for (int i = 0; i < 0x30; ++i) {
        const uint8_t* p = thunk + i;
        // mov rax, [rcx] ; call qword ptr [rax + offset]
        if (p[0] == 0x48 && p[1] == 0x8B && p[2] == 0x01 && p[3] == 0xFF && p[4] == 0x90) {
            const uint32_t offset = *reinterpret_cast<const uint32_t*>(p + 5);
            if (offset < 0x4000 && (offset & 7) == 0) {
                g_meshGetter.kind = 1;
                g_meshGetter.vtableOffset = offset;
                logx::Write("Character mesh getter: virtual, vtable offset 0x%X", offset);
                return;
            }
        }
        // mov [rdx + 0x20], r9 ; call getter
        if (p[0] == 0x4C && p[1] == 0x89 && p[2] == 0x4A && p[3] == 0x20 && p[4] == 0xE8) {
            const uint8_t* target = p + 9 + *reinterpret_cast<const int32_t*>(p + 5);
            if (g_addr.code.Contains(target)) {
                g_meshGetter.kind = 2;
                g_meshGetter.direct = reinterpret_cast<MeshGetterFn>(const_cast<uint8_t*>(target));
                logx::Write("Character mesh getter: direct, %p", target);
                return;
            }
        }
    }
    logx::Write("WARNING: unrecognized native thunk at %p, character animation will not be interpolated", thunk);
}

void* QueryMesh(void* actor) {
    if (g_meshGetter.kind == 1) {
        void** vtable = Read<void**>(actor, 0);
        MeshGetterFn getter = reinterpret_cast<MeshGetterFn>(vtable[g_meshGetter.vtableOffset / 8]);
        if (!g_addr.code.Contains(getter)) return nullptr;
        return getter(actor);
    }
    if (g_meshGetter.kind == 2) return g_meshGetter.direct(actor);
    return nullptr;
}

// --- Tracked characters ------------------------------------------------------------------------------

struct MeshState {
    SRWLOCK lock = SRWLOCK_INIT;
    void* component = nullptr;
    uint32_t epoch = 0;
    uint32_t lastTick = 0;
    int32_t count = 0;
    std::vector<FTransform> previous;
    std::vector<FTransform> current;
};

struct CharacterSlot {
    // Game thread only.
    void* actor = nullptr;
    void* cls = nullptr;
    uint64_t name = 0;
    void* characterClass = nullptr;
    bool hasSample = false;
    uint32_t epoch = 0;
    uint32_t lastTick = 0;
    uint32_t lastUsedTick = 0;
    uint32_t meshCheckedTick = 0;
    FVector previousLocation{}, currentLocation{};
    FQuat previousRotation{}, currentRotation{};
    FRotator currentRotator{};

    // Shared with the animation worker threads.
    std::atomic<void*> mesh{nullptr};
    MeshState meshState;
};

CharacterSlot g_characters[kMaxCharacters];
std::atomic<int> g_trackedMeshes{0};
int g_loggedCharacters = 0;

void SetSlotMesh(CharacterSlot& slot, void* mesh) {
    if (slot.mesh.load(std::memory_order_relaxed) == mesh) return;
    slot.mesh.store(mesh, std::memory_order_release);
    int count = 0;
    for (const CharacterSlot& s : g_characters) {
        if (s.mesh.load(std::memory_order_relaxed)) ++count;
    }
    g_trackedMeshes.store(count, std::memory_order_release);
}

void ReleaseSlot(CharacterSlot& slot) {
    slot.actor = nullptr;
    slot.hasSample = false;
    SetSlotMesh(slot, nullptr);
}

// Returns the slot tracking `actor`, creating one when the actor is a character. nullptr for anything else.
CharacterSlot* FindCharacterSlot(void* actor, uint32_t tick) {
    void* cls = Read<void*>(actor, ue::off::UObject_Class);
    const uint64_t name = Read<uint64_t>(actor, ue::off::UObject_Name);

    CharacterSlot* freeSlot = nullptr;
    CharacterSlot* oldest = nullptr;
    for (CharacterSlot& slot : g_characters) {
        if (slot.actor == actor) {
            if (slot.cls == cls && slot.name == name) return &slot;
            ReleaseSlot(slot);  // the address now belongs to a different object
        } else if (slot.actor && tick - slot.lastUsedTick > kSlotExpiryTicks) {
            ReleaseSlot(slot);
        }
        if (!slot.actor) {
            if (!freeSlot) freeSlot = &slot;
        } else if (!oldest || tick - slot.lastUsedTick > tick - oldest->lastUsedTick) {
            oldest = &slot;
        }
    }

    void* characterClass = ClassifyCached(cls);
    if (!characterClass) return nullptr;

    CharacterSlot* slot = freeSlot ? freeSlot : oldest;
    ReleaseSlot(*slot);
    slot->actor = actor;
    slot->cls = cls;
    slot->name = name;
    slot->characterClass = characterClass;
    slot->lastUsedTick = tick;
    slot->meshCheckedTick = tick - kMeshRefreshTicks;
    if (g_loggedCharacters < 16) {
        ++g_loggedCharacters;
        logx::Write("Tracking character actor %p (class %p)", actor, cls);
    }
    return slot;
}

std::atomic<bool> g_loggedSimulationTickCalls{false};

// Recognizes fighters and, while the frame rate is unlocked, computes the transform to apply instead of the
// requested one. Returns false to leave the call untouched.
bool PrepareActorTransform(void* actor, const FVector* location, const FRotator* rotation, FVector& outLocation,
                           FRotator& outRotation) {
    const uint32_t tick = fps::TickId();
    CharacterSlot* slot = FindCharacterSlot(actor, tick);
    if (!slot) return false;
    slot->lastUsedTick = tick;

    // Two or more fighters being updated is what tells the unlocker that a fight is on screen. Nothing
    // else is done until it has actually unlocked the frame rate.
    int fighters = 0;
    for (const CharacterSlot& other : g_characters) {
        if (other.actor && tick - other.lastUsedTick <= kFighterActiveTicks) ++fighters;
    }
    if (fighters >= 2) fps::NotifyFightersVisible();
    if (!fps::IsActive()) return false;

    if (fps::InSimulationTick()) {
        // The update comes straight from the simulation step; there is no per-frame update to blend.
        if (!g_loggedSimulationTickCalls.exchange(true)) {
            logx::Write("Note: character transforms are also set from inside the simulation tick");
        }
        return false;
    }

    if (tick - slot->meshCheckedTick >= kMeshRefreshTicks) {
        slot->meshCheckedTick = tick;
        ResolveMeshGetter(slot->characterClass);
        void* mesh = QueryMesh(actor);
        if (mesh != slot->mesh.load(std::memory_order_relaxed)) {
            if (g_loggedCharacters < 32) {
                ++g_loggedCharacters;
                logx::Write("Character %p uses skeletal mesh component %p", actor, mesh);
            }
            SetSlotMesh(*slot, mesh);
        }
    }

    const FVector inLocation = *location;
    const FRotator inRotator = *rotation;
    if (!ue::IsFinite(inLocation) || !ue::IsFinite(inRotator)) return false;
    const FQuat inRotation = ue::ToQuat(inRotator);

    const uint32_t epoch = fps::Epoch();
    if (!slot->hasSample || slot->epoch != epoch) {
        slot->hasSample = true;
        slot->epoch = epoch;
        slot->lastTick = tick;
        slot->previousLocation = slot->currentLocation = inLocation;
        slot->previousRotation = slot->currentRotation = inRotation;
        slot->currentRotator = inRotator;
        return false;
    }

    if (tick != slot->lastTick) {
        const uint32_t gap = tick - slot->lastTick;
        slot->lastTick = tick;
        slot->previousLocation = slot->currentLocation;
        slot->previousRotation = slot->currentRotation;
        slot->currentLocation = inLocation;
        slot->currentRotation = inRotation;
        slot->currentRotator = inRotator;
        if (gap > kMaxTickGap ||
            ue::DistSquared(slot->previousLocation, slot->currentLocation) > kActorSnapDistance * kActorSnapDistance ||
            std::fabs(ue::Dot(slot->previousRotation, slot->currentRotation)) < kActorSnapQuatDot) {
            slot->previousLocation = slot->currentLocation;
            slot->previousRotation = slot->currentRotation;
        }
    }

    const double alpha = fps::Alpha();
    if (alpha >= 1.0) {
        outLocation = slot->currentLocation;
        outRotation = slot->currentRotator;
        return true;
    }
    outLocation = ue::Lerp(slot->previousLocation, slot->currentLocation, alpha);
    outRotation = ue::Equals(slot->previousRotation, slot->currentRotation)
                      ? slot->currentRotator
                      : ue::ToRotator(ue::NLerp(slot->previousRotation, slot->currentRotation, alpha));
    return true;
}

bool PrepareActorTransformGuarded(void* actor, const FVector* location, const FRotator* rotation,
                                  FVector& outLocation, FRotator& outRotation) {
    __try {
        return PrepareActorTransform(actor, location, rotation, outLocation, outRotation);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_actorsEnabled.store(false);
        g_meshesEnabled.store(false);
        logx::Write("ERROR: fault while processing an actor transform, character interpolation disabled");
        return false;
    }
}

bool HookedSetActorLocationAndRotation(void* self, FVector* location, FRotator* rotation, bool sweep, void* outHit,
                                       uint8_t teleport) {
    if (self && location && rotation && g_actorsEnabled.load(std::memory_order_relaxed) && fps::IsGameThread()) {
        FVector newLocation;
        FRotator newRotation;
        if (PrepareActorTransformGuarded(self, location, rotation, newLocation, newRotation)) {
            return g_originalSetActorLocationAndRotation(self, &newLocation, &newRotation, sweep, outHit, teleport);
        }
    }
    return g_originalSetActorLocationAndRotation(self, location, rotation, sweep, outHit, teleport);
}

// --- Skeletal meshes (runs on animation worker threads) ----------------------------------------------

void InterpolatePose(MeshState& state, void* component, ue::TArray<FTransform>& pose) {
    const int32_t count = pose.Num;
    FTransform* bones = pose.Data;
    if (!bones || count <= 0 || count > kMaxBones) return;

    const uint32_t tick = fps::TickId();
    const uint32_t epoch = fps::Epoch();
    const double alpha = fps::Alpha();
    const size_t bytes = static_cast<size_t>(count) * sizeof(FTransform);

    if (state.component != component || state.count != count || state.epoch != epoch) {
        state.previous.assign(bones, bones + count);
        state.current = state.previous;
        state.component = component;
        state.count = count;
        state.epoch = epoch;
        state.lastTick = tick;
        return;
    }

    if (tick != state.lastTick) {
        const uint32_t gap = tick - state.lastTick;
        state.lastTick = tick;
        state.previous.swap(state.current);
        std::memcpy(state.current.data(), bones, bytes);
        if (gap > kMaxTickGap) std::memcpy(state.previous.data(), state.current.data(), bytes);
    }

    if (alpha >= 1.0) {
        std::memcpy(bones, state.current.data(), bytes);
        return;
    }
    const FTransform* previous = state.previous.data();
    const FTransform* current = state.current.data();
    for (int32_t i = 0; i < count; ++i) {
        ue::Blend(bones[i], previous[i], current[i], alpha);
    }
}

void InterpolateTrackedMesh(void* component, ue::TArray<FTransform>* pose) {
    for (CharacterSlot& slot : g_characters) {
        if (slot.mesh.load(std::memory_order_acquire) != component) continue;
        if (!TryAcquireSRWLockExclusive(&slot.meshState.lock)) return;
        InterpolatePose(slot.meshState, component, *pose);
        ReleaseSRWLockExclusive(&slot.meshState.lock);
        return;
    }
}

void InterpolateTrackedMeshGuarded(void* component, ue::TArray<FTransform>* pose) {
    __try {
        InterpolateTrackedMesh(component, pose);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_meshesEnabled.store(false);
        logx::Write("ERROR: fault while processing a character pose, animation interpolation disabled");
    }
}

void HookedPerformAnimationProcessing(void* self, void* skeletalMesh, void* animInstance, bool doEvaluation,
                                      ue::TArray<FTransform>* outSpaceBases, void* outBoneSpaceTransforms,
                                      void* outRootBoneTranslation, void* outCurve, void* outAttributes) {
    g_originalPerformAnimationProcessing(self, skeletalMesh, animInstance, doEvaluation, outSpaceBases,
                                         outBoneSpaceTransforms, outRootBoneTranslation, outCurve, outAttributes);

    if (!doEvaluation || !skeletalMesh || !outSpaceBases) return;
    if (g_trackedMeshes.load(std::memory_order_acquire) == 0) return;
    if (!g_meshesEnabled.load(std::memory_order_relaxed) || !fps::IsActive()) return;
    InterpolateTrackedMeshGuarded(self, outSpaceBases);
}

// --- Camera (game thread only) -----------------------------------------------------------------------

struct CameraState {
    void* manager = nullptr;
    bool hasSample = false;
    uint32_t epoch = 0;
    uint32_t lastTick = 0;
    uint32_t lastUsedTick = 0;
    FVector previousLocation{}, currentLocation{};
    FQuat previousRotation{}, currentRotation{};
    FRotator currentRotator{};
    float previousFov = 0.0f, currentFov = 0.0f;
};

CameraState g_cameras[kMaxCameras];
bool g_loggedCamera = false;

CameraState& FindCameraState(void* manager, uint32_t tick) {
    CameraState* oldest = &g_cameras[0];
    for (CameraState& state : g_cameras) {
        if (state.manager == manager) return state;
        if (tick - state.lastUsedTick > tick - oldest->lastUsedTick) oldest = &state;
    }
    *oldest = CameraState{};
    oldest->manager = manager;
    return *oldest;
}

void InterpolateCamera(void* manager) {
    uint8_t* pov = static_cast<uint8_t*>(manager) + ue::off::CameraManager_POV;
    FVector* location = reinterpret_cast<FVector*>(pov + ue::off::POV_Location);
    FRotator* rotation = reinterpret_cast<FRotator*>(pov + ue::off::POV_Rotation);
    float* fov = reinterpret_cast<float*>(pov + ue::off::POV_FOV);

    const FVector inLocation = *location;
    const FRotator inRotator = *rotation;
    const float inFov = *fov;

    // Layout sanity check: anything that does not look like a camera view is left alone.
    if (!ue::IsFinite(inLocation) || !ue::IsFinite(inRotator)) return;
    if (std::fabs(inLocation.X) > 1e9 || std::fabs(inLocation.Y) > 1e9 || std::fabs(inLocation.Z) > 1e9) return;
    if (std::fabs(inRotator.Pitch) > 1e5 || std::fabs(inRotator.Yaw) > 1e5 || std::fabs(inRotator.Roll) > 1e5) return;
    if (!(inFov > 1.0f && inFov < 179.0f)) return;

    const uint32_t tick = fps::TickId();
    const uint32_t epoch = fps::Epoch();
    CameraState& state = FindCameraState(manager, tick);
    state.lastUsedTick = tick;
    const FQuat inRotation = ue::ToQuat(inRotator);

    if (!state.hasSample || state.epoch != epoch) {
        state.hasSample = true;
        state.epoch = epoch;
        state.lastTick = tick;
        state.previousLocation = state.currentLocation = inLocation;
        state.previousRotation = state.currentRotation = inRotation;
        state.currentRotator = inRotator;
        state.previousFov = state.currentFov = inFov;
        if (!g_loggedCamera) {
            g_loggedCamera = true;
            logx::Write("Camera manager %p: location (%.1f, %.1f, %.1f), FOV %.1f", manager, inLocation.X,
                        inLocation.Y, inLocation.Z, inFov);
        }
        return;
    }

    if (tick != state.lastTick) {
        const uint32_t gap = tick - state.lastTick;
        state.lastTick = tick;
        state.previousLocation = state.currentLocation;
        state.previousRotation = state.currentRotation;
        state.previousFov = state.currentFov;
        state.currentLocation = inLocation;
        state.currentRotation = inRotation;
        state.currentRotator = inRotator;
        state.currentFov = inFov;
        if (gap > kMaxTickGap ||
            ue::DistSquared(state.previousLocation, state.currentLocation) >
                kCameraSnapDistance * kCameraSnapDistance ||
            std::fabs(ue::Dot(state.previousRotation, state.currentRotation)) < kCameraSnapQuatDot ||
            std::fabs(state.previousFov - state.currentFov) > kCameraSnapFov) {
            state.previousLocation = state.currentLocation;
            state.previousRotation = state.currentRotation;
            state.previousFov = state.currentFov;
        }
    }

    const double alpha = fps::Alpha();
    if (alpha >= 1.0) {
        *location = state.currentLocation;
        *rotation = state.currentRotator;
        *fov = state.currentFov;
        return;
    }
    *location = ue::Lerp(state.previousLocation, state.currentLocation, alpha);
    *rotation = ue::Equals(state.previousRotation, state.currentRotation)
                    ? state.currentRotator
                    : ue::ToRotator(ue::NLerp(state.previousRotation, state.currentRotation, alpha));
    *fov = state.previousFov + (state.currentFov - state.previousFov) * static_cast<float>(alpha);
}

void InterpolateCameraGuarded(void* manager) {
    __try {
        InterpolateCamera(manager);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_cameraEnabled.store(false);
        logx::Write("ERROR: fault while processing the camera, camera interpolation disabled");
    }
}

void HookedDoUpdateCamera(void* self, float deltaTime) {
    g_originalDoUpdateCamera(self, deltaTime);
    if (!self || !g_cameraEnabled.load(std::memory_order_relaxed) || !fps::IsGameThread() || !fps::IsActive()) return;
    InterpolateCameraGuarded(self);
}

bool CreateHook(void* target, void* detour, void* original, const char* what) {
    const MH_STATUS status = MH_CreateHook(target, detour, static_cast<LPVOID*>(original));
    if (status != MH_OK) {
        logx::Write("WARNING: could not hook %s (%s)", what, MH_StatusToString(status));
        return false;
    }
    return true;
}

}  // namespace

void Install(const Addresses& addresses) {
    g_addr = addresses;
    g_fnameToString = reinterpret_cast<FNameToStringFn>(addresses.fnameToString);

    if (addresses.doUpdateCamera &&
        CreateHook(addresses.doUpdateCamera, &HookedDoUpdateCamera, &g_originalDoUpdateCamera, "the camera update")) {
        g_cameraEnabled.store(true);
    }

    // Characters are recognized by class name, so without FName::ToString neither their transform nor
    // their pose can be interpolated.
    if (addresses.setActorLocationAndRotation && addresses.fnameToString &&
        CreateHook(addresses.setActorLocationAndRotation, &HookedSetActorLocationAndRotation,
                   &g_originalSetActorLocationAndRotation, "actor transforms")) {
        g_actorsEnabled.store(true);

        if (addresses.performAnimationProcessing &&
            CreateHook(addresses.performAnimationProcessing, &HookedPerformAnimationProcessing,
                       &g_originalPerformAnimationProcessing, "animation evaluation")) {
            g_meshesEnabled.store(true);
        }
    }

    logx::Write("Interpolation: camera %s, character movement %s, character animation %s",
                g_cameraEnabled.load() ? "on" : "off", g_actorsEnabled.load() ? "on" : "off",
                g_meshesEnabled.load() ? "on" : "off");
}

}  // namespace interp
