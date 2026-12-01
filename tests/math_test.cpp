// Sanity tests for the rotation math used by the interpolation code.

#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "ue.h"

namespace {

int g_failures = 0;

void Check(bool condition, const char* what) {
    if (!condition) {
        ++g_failures;
        std::printf("FAILED: %s\n", what);
    }
}

double AngleDiff(double a, double b) {
    return std::fabs(ue::NormalizeAxis(a - b));
}

// Angle in degrees between the rotations two quaternions represent.
double QuatAngle(const ue::FQuat& a, const ue::FQuat& b) {
    double d = std::fabs(ue::Dot(a, b));
    if (d > 1.0) d = 1.0;
    return 2.0 * std::acos(d) * 180.0 / ue::kPi;
}

double Random(double lo, double hi) {
    return lo + (hi - lo) * (static_cast<double>(std::rand()) / RAND_MAX);
}

}  // namespace

int main() {
    std::srand(12345);

    // Rotator -> quaternion -> rotator must describe the same rotation.
    for (int i = 0; i < 100000; ++i) {
        const ue::FRotator r{Random(-89.0, 89.0), Random(-180.0, 180.0), Random(-180.0, 180.0)};
        const ue::FQuat q = ue::ToQuat(r);
        Check(std::fabs(ue::Dot(q, q) - 1.0) < 1e-9, "quaternion is unit length");
        const ue::FRotator back = ue::ToRotator(q);
        if (AngleDiff(r.Pitch, back.Pitch) > 1e-6 || AngleDiff(r.Yaw, back.Yaw) > 1e-6 ||
            AngleDiff(r.Roll, back.Roll) > 1e-6) {
            Check(false, "rotator round trip");
            std::printf("  in  (%f, %f, %f)\n  out (%f, %f, %f)\n", r.Pitch, r.Yaw, r.Roll, back.Pitch, back.Yaw,
                        back.Roll);
            break;
        }
    }

    // Winding and gimbal poles must still describe the same rotation after a round trip.
    for (int i = 0; i < 20000; ++i) {
        const double pitch = (i % 3 == 0) ? 90.0 : (i % 3 == 1) ? -90.0 : Random(-720.0, 720.0);
        const ue::FRotator r{pitch, Random(-720.0, 720.0), Random(-720.0, 720.0)};
        const ue::FQuat q = ue::ToQuat(r);
        const ue::FQuat q2 = ue::ToQuat(ue::ToRotator(q));
        if (QuatAngle(q, q2) > 0.2) {
            Check(false, "rotation preserved for wound / pole rotators");
            std::printf("  in (%f, %f, %f) angle error %f\n", r.Pitch, r.Yaw, r.Roll, QuatAngle(q, q2));
            break;
        }
    }

    // Single-axis interpolation behaves like a plain angle interpolation along the shortest arc.
    {
        const ue::FQuat a = ue::ToQuat({0.0, 10.0, 0.0});
        const ue::FQuat b = ue::ToQuat({0.0, 30.0, 0.0});
        const ue::FRotator mid = ue::ToRotator(ue::NLerp(a, b, 0.5));
        Check(AngleDiff(mid.Yaw, 20.0) < 1e-6 && std::fabs(mid.Pitch) < 1e-6 && std::fabs(mid.Roll) < 1e-6,
              "yaw midpoint");

        const ue::FQuat c = ue::ToQuat({0.0, 170.0, 0.0});
        const ue::FQuat d = ue::ToQuat({0.0, -170.0, 0.0});
        const ue::FRotator wrap = ue::ToRotator(ue::NLerp(c, d, 0.5));
        Check(AngleDiff(wrap.Yaw, 180.0) < 1e-6, "yaw interpolation crosses +-180 the short way");

        const ue::FQuat e = ue::ToQuat({-20.0, 0.0, 0.0});
        const ue::FQuat f = ue::ToQuat({10.0, 0.0, 0.0});
        const ue::FRotator pitch = ue::ToRotator(ue::NLerp(e, f, 0.5));
        Check(AngleDiff(pitch.Pitch, -5.0) < 1e-6, "pitch midpoint");
    }

    // Interpolation endpoints are exact and intermediate steps are evenly spaced for small rotations.
    for (int i = 0; i < 2000; ++i) {
        const ue::FRotator ra{Random(-80.0, 80.0), Random(-180.0, 180.0), Random(-180.0, 180.0)};
        const ue::FRotator rb{ra.Pitch + Random(-5.0, 5.0), ra.Yaw + Random(-10.0, 10.0), ra.Roll + Random(-5.0, 5.0)};
        const ue::FQuat a = ue::ToQuat(ra);
        const ue::FQuat b = ue::ToQuat(rb);
        const double total = QuatAngle(a, b);
        Check(QuatAngle(ue::NLerp(a, b, 0.0), a) < 1e-4, "alpha 0 returns the first rotation");
        Check(QuatAngle(ue::NLerp(a, b, 1.0), b) < 1e-4, "alpha 1 returns the second rotation");
        const double quarter = QuatAngle(a, ue::NLerp(a, b, 0.25));
        if (std::fabs(quarter - total * 0.25) > 0.01 + total * 0.01) {
            Check(false, "evenly spaced interpolation");
            break;
        }
    }

    // Transform blending.
    {
        ue::FTransform a{}, b{}, out{};
        a.Rotation = ue::ToQuat({0.0, 0.0, 0.0});
        b.Rotation = ue::ToQuat({0.0, 90.0, 0.0});
        a.Translation = {0.0, 0.0, 0.0};
        b.Translation = {10.0, -20.0, 30.0};
        a.Scale3D = {1.0, 1.0, 1.0};
        b.Scale3D = {2.0, 2.0, 2.0};
        ue::Blend(out, a, b, 0.5);
        Check(std::fabs(out.Translation.X - 5.0) < 1e-9 && std::fabs(out.Translation.Y + 10.0) < 1e-9 &&
                  std::fabs(out.Translation.Z - 15.0) < 1e-9,
              "translation blend");
        Check(std::fabs(out.Scale3D.X - 1.5) < 1e-9, "scale blend");
        Check(AngleDiff(ue::ToRotator(out.Rotation).Yaw, 45.0) < 1e-6, "rotation blend");
    }

    if (g_failures == 0) {
        std::printf("All math tests passed\n");
        return 0;
    }
    std::printf("%d check(s) failed\n", g_failures);
    return 1;
}
