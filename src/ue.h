// Minimal Unreal Engine 5 (large world coordinates) types, layout offsets and math used by the mod.
#pragma once

#include <cmath>
#include <cstdint>

namespace ue {

struct FVector {
    double X, Y, Z;
};

struct FRotator {
    double Pitch, Yaw, Roll;
};

struct FQuat {
    double X, Y, Z, W;
};

struct alignas(16) FTransform {
    FQuat Rotation;
    FVector Translation;
    double Pad0;
    FVector Scale3D;
    double Pad1;
};
static_assert(sizeof(FTransform) == 0x60, "FTransform layout mismatch");

template <typename T>
struct TArray {
    T* Data;
    int32_t Num;
    int32_t Max;
};

struct FString {
    wchar_t* Data;
    int32_t Num;
    int32_t Max;
};

// Object layout offsets (UE 5.2, shipping).
namespace off {
constexpr uint32_t UObject_Class = 0x10;
constexpr uint32_t UObject_Name = 0x18;
constexpr uint32_t UField_Next = 0x28;
constexpr uint32_t UStruct_Super = 0x40;
constexpr uint32_t UStruct_Children = 0x48;
constexpr uint32_t UClass_CastFlags = 0xD8;
constexpr uint32_t UFunction_Func = 0xD8;
constexpr uint64_t CastClass_UFunction = 0x80000;

// UEngine: bit field holding bUseFixedFrameRate and the FixedFrameRate float that follows it.
// These are the fallback values; the real ones are read from the game's code when possible.
constexpr uint32_t UEngine_FrameRateFlags = 0x9DC;
constexpr uint32_t UEngine_FixedFrameRate = 0x9E0;
constexpr uint8_t UEngine_UseFixedFrameRateBit = 0x40;

// APlayerCameraManager::CameraCachePrivate.POV (FMinimalViewInfo: Location, Rotation, FOV).
constexpr uint32_t CameraManager_POV = 0x22D0;
constexpr uint32_t POV_Location = 0x00;
constexpr uint32_t POV_Rotation = 0x18;
constexpr uint32_t POV_FOV = 0x30;
}  // namespace off

// ---------------------------------------------------------------------------------------------
// Math
// ---------------------------------------------------------------------------------------------

constexpr double kPi = 3.14159265358979323846;

inline bool IsFinite(const FVector& v) {
    return std::isfinite(v.X) && std::isfinite(v.Y) && std::isfinite(v.Z);
}

inline bool IsFinite(const FRotator& r) {
    return std::isfinite(r.Pitch) && std::isfinite(r.Yaw) && std::isfinite(r.Roll);
}

inline bool Equals(const FVector& a, const FVector& b) {
    return a.X == b.X && a.Y == b.Y && a.Z == b.Z;
}

inline bool Equals(const FQuat& a, const FQuat& b) {
    return a.X == b.X && a.Y == b.Y && a.Z == b.Z && a.W == b.W;
}

inline FVector Lerp(const FVector& a, const FVector& b, double t) {
    return {a.X + (b.X - a.X) * t, a.Y + (b.Y - a.Y) * t, a.Z + (b.Z - a.Z) * t};
}

inline double DistSquared(const FVector& a, const FVector& b) {
    const double dx = a.X - b.X, dy = a.Y - b.Y, dz = a.Z - b.Z;
    return dx * dx + dy * dy + dz * dz;
}

inline double Dot(const FQuat& a, const FQuat& b) {
    return a.X * b.X + a.Y * b.Y + a.Z * b.Z + a.W * b.W;
}

// Maps an angle in degrees to (-180, 180].
inline double NormalizeAxis(double angle) {
    angle = std::fmod(angle, 360.0);
    if (angle < 0.0) angle += 360.0;
    if (angle > 180.0) angle -= 360.0;
    return angle;
}

// Same conventions as FRotator::Quaternion().
inline FQuat ToQuat(const FRotator& r) {
    const double halfRad = kPi / 360.0;
    const double p = std::fmod(r.Pitch, 360.0) * halfRad;
    const double y = std::fmod(r.Yaw, 360.0) * halfRad;
    const double o = std::fmod(r.Roll, 360.0) * halfRad;
    const double sp = std::sin(p), cp = std::cos(p);
    const double sy = std::sin(y), cy = std::cos(y);
    const double sr = std::sin(o), cr = std::cos(o);
    FQuat q;
    q.X = cr * sp * sy - sr * cp * cy;
    q.Y = -cr * sp * cy - sr * cp * sy;
    q.Z = cr * cp * sy - sr * sp * cy;
    q.W = cr * cp * cy + sr * sp * sy;
    return q;
}

// Same conventions as FQuat::Rotator().
inline FRotator ToRotator(const FQuat& q) {
    const double singularityTest = q.Z * q.X - q.W * q.Y;
    const double yawY = 2.0 * (q.W * q.Z + q.X * q.Y);
    const double yawX = 1.0 - 2.0 * (q.Y * q.Y + q.Z * q.Z);
    const double threshold = 0.4999995;
    const double radToDeg = 180.0 / kPi;
    FRotator r;
    if (singularityTest < -threshold) {
        r.Pitch = -90.0;
        r.Yaw = std::atan2(yawY, yawX) * radToDeg;
        r.Roll = NormalizeAxis(-r.Yaw - (2.0 * std::atan2(q.X, q.W) * radToDeg));
    } else if (singularityTest > threshold) {
        r.Pitch = 90.0;
        r.Yaw = std::atan2(yawY, yawX) * radToDeg;
        r.Roll = NormalizeAxis(r.Yaw - (2.0 * std::atan2(q.X, q.W) * radToDeg));
    } else {
        double s = 2.0 * singularityTest;
        if (s > 1.0) s = 1.0;
        if (s < -1.0) s = -1.0;
        r.Pitch = std::asin(s) * radToDeg;
        r.Yaw = std::atan2(yawY, yawX) * radToDeg;
        r.Roll = std::atan2(-2.0 * (q.W * q.X + q.Y * q.Z), 1.0 - 2.0 * (q.X * q.X + q.Y * q.Y)) * radToDeg;
    }
    return r;
}

// Normalized linear interpolation along the shortest arc (FQuat::FastLerp + Normalize).
inline FQuat NLerp(const FQuat& a, const FQuat& b, double t) {
    const double bias = Dot(a, b) >= 0.0 ? 1.0 : -1.0;
    const double ka = bias * (1.0 - t);
    FQuat q{b.X * t + a.X * ka, b.Y * t + a.Y * ka, b.Z * t + a.Z * ka, b.W * t + a.W * ka};
    const double lenSq = Dot(q, q);
    if (lenSq > 1e-16) {
        const double inv = 1.0 / std::sqrt(lenSq);
        q.X *= inv;
        q.Y *= inv;
        q.Z *= inv;
        q.W *= inv;
    } else {
        q = b;
    }
    return q;
}

// FTransform::Blend.
inline void Blend(FTransform& out, const FTransform& a, const FTransform& b, double t) {
    out.Rotation = NLerp(a.Rotation, b.Rotation, t);
    out.Translation = Lerp(a.Translation, b.Translation, t);
    out.Pad0 = b.Pad0;
    out.Scale3D = Lerp(a.Scale3D, b.Scale3D, t);
    out.Pad1 = b.Pad1;
}

}  // namespace ue
