// Unit tests for bridge -> OpenVR pose conversion.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include <cmath>
#include <cstdio>

#include "pose_convert.h"

static int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            g_failures++;                                                        \
        }                                                                        \
    } while (0)

static bool Near(double a, double b, double eps = 1e-5) { return std::fabs(a - b) < eps; }

using namespace s2q;

static s2q_pose YawPose(float angle) {
    s2q_pose p{};
    p.orientation[1] = std::sin(angle / 2);
    p.orientation[3] = std::cos(angle / 2);
    p.position[0] = 1;
    p.position[1] = 2;
    p.position[2] = 3;
    p.flags = S2Q_POSE_ORIENTATION_VALID | S2Q_POSE_POSITION_VALID | S2Q_POSE_ORIENTATION_TRACKED |
              S2Q_POSE_POSITION_TRACKED;
    return p;
}

static void TestQuaternionOrder() {
    s2q_pose p = YawPose(static_cast<float>(M_PI / 2));
    vr::DriverPose_t d = MakeDriverPose(p, true, 1000, 1000);
    CHECK(d.poseIsValid);
    CHECK(d.deviceIsConnected);
    CHECK(d.result == vr::TrackingResult_Running_OK);
    // OpenVR stores w first.
    CHECK(Near(d.qRotation.w, std::cos(M_PI / 4)));
    CHECK(Near(d.qRotation.y, std::sin(M_PI / 4)));
    CHECK(Near(d.qRotation.x, 0) && Near(d.qRotation.z, 0));
    CHECK(Near(d.vecPosition[0], 1) && Near(d.vecPosition[1], 2) && Near(d.vecPosition[2], 3));
    CHECK(Near(d.qWorldFromDriverRotation.w, 1));
    CHECK(Near(d.poseTimeOffset, 0));
}

static void TestTimeOffset() {
    s2q_pose p = YawPose(0);
    vr::DriverPose_t d = MakeDriverPose(p, true, 5000000, 25000000);
    CHECK(Near(d.poseTimeOffset, -0.020));
}

static void TestAngularVelocityToLocal() {
    // Device yawed 90 degrees left; spinning about world +X.
    s2q_pose p = YawPose(static_cast<float>(M_PI / 2));
    p.angular_velocity[0] = 1.0f;
    p.flags |= S2Q_POSE_ANGULAR_VELOCITY_VALID;
    vr::DriverPose_t d = MakeDriverPose(p, true, 0, 0);
    // World +X seen from a frame yawed +90 deg about Y is local +Z.
    CHECK(Near(d.vecAngularVelocity[0], 0));
    CHECK(Near(d.vecAngularVelocity[1], 0));
    CHECK(Near(d.vecAngularVelocity[2], 1));
}

static void TestInvalidAndRotationOnly() {
    s2q_pose p = YawPose(0);
    vr::DriverPose_t d = MakeDriverPose(p, false, 0, 0);
    CHECK(!d.poseIsValid);
    CHECK(!d.deviceIsConnected);
    CHECK(d.result == vr::TrackingResult_Uninitialized);

    p.flags = S2Q_POSE_ORIENTATION_VALID | S2Q_POSE_ORIENTATION_TRACKED;
    d = MakeDriverPose(p, true, 0, 0);
    CHECK(d.poseIsValid);
    CHECK(d.result == vr::TrackingResult_Fallback_RotationOnly);
    CHECK(Near(d.vecPosition[0], 0));  // position not valid -> not used

    p.flags = 0;
    d = MakeDriverPose(p, true, 0, 0);
    CHECK(!d.poseIsValid);
    CHECK(d.result == vr::TrackingResult_Running_OutOfRange);
}

static void TestUnnormalizedQuaternion() {
    s2q_pose p = YawPose(0);
    p.orientation[3] = 2.0f;
    vr::DriverPose_t d = MakeDriverPose(p, true, 0, 0);
    CHECK(Near(d.qRotation.w, 1));
    p.orientation[3] = 0.0f;  // degenerate -> identity, not NaN
    d = MakeDriverPose(p, true, 0, 0);
    CHECK(Near(d.qRotation.w, 1));
}

static void TestOffset() {
    PoseOffset off;
    off.rotation = QuatFromEulerDegrees(-30, 0, 0);
    off.position[2] = 0.05;
    vr::DriverPose_t d = MakeDriverPose(YawPose(0), true, 0, 0, &off);
    CHECK(Near(d.vecDriverFromHeadTranslation[2], 0.05));
    CHECK(Near(d.qDriverFromHeadRotation.x, std::sin(-M_PI / 12)));
    CHECK(Near(d.qDriverFromHeadRotation.w, std::cos(-M_PI / 12)));
}

static void TestMatrix() {
    vr::HmdMatrix34_t m = PoseToMatrix(YawPose(static_cast<float>(M_PI / 2)));
    // Rotating +X by +90 deg about Y gives -Z.
    CHECK(Near(m.m[0][0], 0) && Near(m.m[1][0], 0) && Near(m.m[2][0], -1));
    CHECK(Near(m.m[0][3], 1) && Near(m.m[1][3], 2) && Near(m.m[2][3], 3));
}

static void TestProjection() {
    const float fov[4] = {-0.9f, 0.7f, 0.8f, -0.6f};
    ProjectionRaw p = FovToProjectionRaw(fov);
    CHECK(Near(p.left, std::tan(-0.9)));
    CHECK(Near(p.right, std::tan(0.7)));
    CHECK(p.top < 0 && Near(p.top, -std::tan(0.8)));
    CHECK(p.bottom > 0 && Near(p.bottom, std::tan(0.6)));
    vr::HmdRect2_t r = ToRect(p);
    CHECK(Near(r.vTopLeft.v[0], p.left) && Near(r.vTopLeft.v[1], p.top));
    CHECK(Near(r.vBottomRight.v[0], p.right) && Near(r.vBottomRight.v[1], p.bottom));
}

int main() {
    TestQuaternionOrder();
    TestTimeOffset();
    TestAngularVelocityToLocal();
    TestInvalidAndRotationOnly();
    TestUnnormalizedQuaternion();
    TestOffset();
    TestMatrix();
    TestProjection();
    if (g_failures) {
        printf("%d check(s) failed\n", g_failures);
        return 1;
    }
    printf("all pose tests passed\n");
    return 0;
}
