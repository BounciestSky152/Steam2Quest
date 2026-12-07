// Conversions from bridge (OpenXR-style) poses to OpenVR driver types.
// Header-only and free of SteamVR calls so it can be unit tested.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <openvr_driver.h>

#include <cmath>
#include <cstdint>
#include <cstring>

#include "s2q/bridge.h"

namespace s2q {

struct Quat {
    double x, y, z, w;
};

inline Quat QuatFrom(const float q[4]) { return {q[0], q[1], q[2], q[3]}; }

inline Quat Normalize(Quat q) {
    double n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (n < 1e-9) return {0, 0, 0, 1};
    return {q.x / n, q.y / n, q.z / n, q.w / n};
}

inline Quat Conjugate(Quat q) { return {-q.x, -q.y, -q.z, q.w}; }

inline Quat Multiply(Quat a, Quat b) {
    return {
        a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
        a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
        a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
        a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z,
    };
}

// Rotates v by q.
inline void Rotate(Quat q, const double v[3], double out[3]) {
    // t = 2 * cross(q.xyz, v); out = v + w * t + cross(q.xyz, t)
    double tx = 2 * (q.y * v[2] - q.z * v[1]);
    double ty = 2 * (q.z * v[0] - q.x * v[2]);
    double tz = 2 * (q.x * v[1] - q.y * v[0]);
    out[0] = v[0] + q.w * tx + (q.y * tz - q.z * ty);
    out[1] = v[1] + q.w * ty + (q.z * tx - q.x * tz);
    out[2] = v[2] + q.w * tz + (q.x * ty - q.y * tx);
}

inline vr::HmdQuaternion_t ToVr(Quat q) { return {q.w, q.x, q.y, q.z}; }

inline vr::HmdQuaternion_t IdentityVrQuat() { return {1, 0, 0, 0}; }

// A fixed offset applied in the device's local frame (e.g. grip -> model origin).
struct PoseOffset {
    Quat rotation{0, 0, 0, 1};
    double position[3] = {0, 0, 0};
};

inline Quat QuatFromEulerDegrees(double pitch_x, double yaw_y, double roll_z) {
    const double d = M_PI / 180.0;
    double cx = std::cos(pitch_x * d / 2), sx = std::sin(pitch_x * d / 2);
    double cy = std::cos(yaw_y * d / 2), sy = std::sin(yaw_y * d / 2);
    double cz = std::cos(roll_z * d / 2), sz = std::sin(roll_z * d / 2);
    // Applied as yaw, then pitch, then roll (Y * X * Z).
    Quat qx{sx, 0, 0, cx}, qy{0, sy, 0, cy}, qz{0, 0, sz, cz};
    return Normalize(Multiply(Multiply(qy, qx), qz));
}

// Builds a DriverPose_t from a bridge pose.
//   connected     - the bridge is up and the device is reported by the runtime
//   pose_time_ns  - the time the pose describes (CLOCK_MONOTONIC)
//   now_ns        - the current time (CLOCK_MONOTONIC)
inline vr::DriverPose_t MakeDriverPose(const s2q_pose &p, bool connected, int64_t pose_time_ns,
                                       int64_t now_ns, const PoseOffset *offset = nullptr) {
    vr::DriverPose_t out;
    std::memset(&out, 0, sizeof(out));
    out.qWorldFromDriverRotation = IdentityVrQuat();
    out.qDriverFromHeadRotation = IdentityVrQuat();
    out.deviceIsConnected = connected;

    const bool orientation_valid = (p.flags & S2Q_POSE_ORIENTATION_VALID) != 0;
    const bool position_valid = (p.flags & S2Q_POSE_POSITION_VALID) != 0;
    const bool orientation_tracked = (p.flags & S2Q_POSE_ORIENTATION_TRACKED) != 0;
    const bool position_tracked = (p.flags & S2Q_POSE_POSITION_TRACKED) != 0;

    out.poseIsValid = connected && orientation_valid;
    if (!out.poseIsValid) {
        out.qRotation = IdentityVrQuat();
        out.result = connected ? vr::TrackingResult_Running_OutOfRange
                               : vr::TrackingResult_Uninitialized;
        return out;
    }
    if (orientation_tracked && position_tracked) {
        out.result = vr::TrackingResult_Running_OK;
    } else if (orientation_tracked) {
        out.result = vr::TrackingResult_Fallback_RotationOnly;
    } else {
        out.result = vr::TrackingResult_Running_OutOfRange;
    }

    Quat q = Normalize(QuatFrom(p.orientation));
    out.qRotation = ToVr(q);
    if (position_valid) {
        for (int i = 0; i < 3; i++) out.vecPosition[i] = p.position[i];
    }
    if (p.flags & S2Q_POSE_LINEAR_VELOCITY_VALID) {
        for (int i = 0; i < 3; i++) out.vecVelocity[i] = p.linear_velocity[i];
    }
    if (p.flags & S2Q_POSE_ANGULAR_VELOCITY_VALID) {
        // OpenXR reports angular velocity in the base (world) space; OpenVR
        // expects it in the device's own frame.
        double w[3] = {p.angular_velocity[0], p.angular_velocity[1], p.angular_velocity[2]};
        Rotate(Conjugate(q), w, out.vecAngularVelocity);
    }
    if (offset) {
        // DriverFromHead transforms from the reported frame to the device's
        // "head"/model frame, applied in local space.
        out.qDriverFromHeadRotation = ToVr(offset->rotation);
        for (int i = 0; i < 3; i++) out.vecDriverFromHeadTranslation[i] = offset->position[i];
    }
    out.poseTimeOffset = static_cast<double>(pose_time_ns - now_ns) / 1e9;
    out.willDriftInYaw = false;
    out.shouldApplyHeadModel = false;
    return out;
}

inline vr::HmdMatrix34_t PoseToMatrix(const s2q_pose &p) {
    Quat q = Normalize(QuatFrom(p.orientation));
    vr::HmdMatrix34_t m;
    const double xx = q.x * q.x, yy = q.y * q.y, zz = q.z * q.z;
    const double xy = q.x * q.y, xz = q.x * q.z, yz = q.y * q.z;
    const double wx = q.w * q.x, wy = q.w * q.y, wz = q.w * q.z;
    m.m[0][0] = static_cast<float>(1 - 2 * (yy + zz));
    m.m[0][1] = static_cast<float>(2 * (xy - wz));
    m.m[0][2] = static_cast<float>(2 * (xz + wy));
    m.m[1][0] = static_cast<float>(2 * (xy + wz));
    m.m[1][1] = static_cast<float>(1 - 2 * (xx + zz));
    m.m[1][2] = static_cast<float>(2 * (yz - wx));
    m.m[2][0] = static_cast<float>(2 * (xz - wy));
    m.m[2][1] = static_cast<float>(2 * (yz + wx));
    m.m[2][2] = static_cast<float>(1 - 2 * (xx + yy));
    m.m[0][3] = p.position[0];
    m.m[1][3] = p.position[1];
    m.m[2][3] = p.position[2];
    return m;
}

// OpenXR field of view (angles in radians, up positive) to OpenVR raw
// projection tangents. OpenVR's top is negative for "up".
struct ProjectionRaw {
    float left, right, top, bottom;
};

inline ProjectionRaw FovToProjectionRaw(const float fov[4]) {
    return {std::tan(fov[0]), std::tan(fov[1]), -std::tan(fov[2]), -std::tan(fov[3])};
}

inline vr::HmdRect2_t ToRect(const ProjectionRaw &p) {
    vr::HmdRect2_t r;
    r.vTopLeft.v[0] = p.left;
    r.vTopLeft.v[1] = p.top;
    r.vBottomRight.v[0] = p.right;
    r.vBottomRight.v[1] = p.bottom;
    return r;
}

}  // namespace s2q
