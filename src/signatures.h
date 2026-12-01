// Byte signatures used to locate game code. "??" matches any byte.
#pragma once

namespace sig {

// Static per-frame callback that forwards the frame time to the game simulation.
inline constexpr char kLogicTick[] = "48 8B 0D ?? ?? ?? ?? 48 85 C9 74 0A 48 8B 01 0F 28 C8 48 FF 60 10";

// FEngineLoop::Tick: GEngine->Tick(FApp::GetDeltaTime(), bIdleMode). The first operand is GEngine.
inline constexpr char kEngineTickCall[] =
    "48 8B 0D ?? ?? ?? ?? 45 0F B6 C4 F2 0F 10 0D ?? ?? ?? ?? 66 0F 5A C9 48 8B 01 FF 90";

// Fallback for GEngine: the assignment right after the engine object is created.
inline constexpr char kEngineAssign[] = "48 89 05 ?? ?? ?? ?? 48 85 C9 74 05 E8 ?? ?? ?? ?? 48 8D 4D F8";

// UEngine::GetMaxTickRate: read of the t.MaxFPS console variable.
inline constexpr char kMaxFps[] =
    "48 8B 3D ?? ?? ?? ?? E8 ?? ?? ?? ?? 84 C0 75 09 E8 ?? ?? ?? ?? 84 C0 74 02 33 DB F3 0F 10 04 1F";

// UEngine::UpdateTimeAndHandleMaxTickRate: if (bUseFixedFrameRate) use FixedFrameRate.
// Bytes 2..5 are the offset of the flags, bytes 16..19 the offset of FixedFrameRate.
inline constexpr char kFixedFrameRate[] = "F6 86 ?? ?? 00 00 40 0F 28 D6 74 ?? F3 0F 10 86 ?? ?? 00 00";

// The game's wrapper that switches UEngine::bUseFixedFrameRate on and off: void(void* self, bool enable).
inline constexpr char kSetUseFixedFrameRate[] =
    "4C 8B 05 ?? ?? ?? ?? 0F B6 CA C1 E1 06 41 8B 80 ?? ?? 00 00 83 E0 BF 0B C8 41 89 88 ?? ?? 00 00 C3";

// APlayerCameraManager::DoUpdateCamera(float)
inline constexpr char kDoUpdateCamera[] = "48 8B C4 48 89 58 18 55 56 57 48 81 EC 50";

// AActor::SetActorLocationAndRotation(FVector, FRotator, bool, FHitResult*, ETeleportType)
inline constexpr char kSetActorLocationAndRotation[] = "48 81 EC 68 01 00 00 48 8B 89 A0 01 00 00 48 85 C9 74 71";

// USkeletalMeshComponent::PerformAnimationProcessing(...)
inline constexpr char kPerformAnimationProcessing[] = "48 85 D2 0F 84 49 07";

// FName::ToString(FString&)
inline constexpr char kFNameToString[] = "48 89 5C 24 10 48 89 74 24 18 57 48 83 EC 20 80 3D ?? ?? ?? ?? ?? 48 8B F2";

}  // namespace sig
