// Visual interpolation between 60 Hz simulation states.
//
// In the game's fixed-step mode (fights) the simulation only produces a new state 60 times per second, so
// at higher frame rates the camera and the fighters would still move in 60 Hz steps. These hooks blend
// what is rendered between the previous and the latest simulation state, which is what makes motion look
// as smooth as the frame rate. They do nothing in variable-step mode, where the game already produces a
// new state for every frame.
#pragma once

#include "scanner.h"

namespace interp {

struct Addresses {
    scan::Range code;                               // game code section, used to validate pointers
    void* doUpdateCamera = nullptr;                 // APlayerCameraManager::DoUpdateCamera(float)
    void* setActorLocationAndRotation = nullptr;    // AActor::SetActorLocationAndRotation(...)
    void* performAnimationProcessing = nullptr;     // USkeletalMeshComponent::PerformAnimationProcessing(...)
    void* fnameToString = nullptr;                  // FName::ToString(FString&)
};

// Creates the hooks that are possible with the given addresses (they still have to be enabled through
// MinHook). Missing addresses only disable the corresponding part.
void Install(const Addresses& addresses);

}  // namespace interp
