// SteamVR devices backed by the Steam2Quest bridge.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <openvr_driver.h>

#include <atomic>
#include <cstdarg>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "pose_convert.h"
#include "s2q/bridge.h"
#include "s2q/bridge_client.hpp"

namespace s2q {

constexpr const char *kSettingsSection = "driver_steam2quest";

void DriverLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

// ---------------------------------------------------------------------------

class HmdDevice final : public vr::ITrackedDeviceServerDriver, public vr::IVRDisplayComponent {
public:
    explicit HmdDevice(const s2q_display &display);

    // ITrackedDeviceServerDriver
    vr::EVRInitError Activate(uint32_t object_id) override;
    void Deactivate() override;
    void EnterStandby() override {}
    void *GetComponent(const char *name_and_version) override;
    void DebugRequest(const char *request, char *response, uint32_t size) override;
    vr::DriverPose_t GetPose() override { return last_pose_; }

    // IVRDisplayComponent
    void GetWindowBounds(int32_t *x, int32_t *y, uint32_t *width, uint32_t *height) override;
    bool IsDisplayOnDesktop() override { return on_desktop_; }
    bool IsDisplayRealDisplay() override { return true; }
    void GetRecommendedRenderTargetSize(uint32_t *width, uint32_t *height) override;
    void GetEyeOutputViewport(vr::EVREye eye, uint32_t *x, uint32_t *y, uint32_t *width,
                              uint32_t *height) override;
    void GetProjectionRaw(vr::EVREye eye, float *left, float *right, float *top,
                          float *bottom) override;
    vr::DistortionCoordinates_t ComputeDistortion(vr::EVREye eye, float u, float v) override;
    bool ComputeInverseDistortion(vr::HmdVector2_t *result, vr::EVREye eye, uint32_t channel,
                                  float u, float v) override;

    void SetDisplay(const s2q_display &display);
    void Update(const s2q_tracking &tracking, bool connected, int64_t now_ns);
    void SetDisconnected();
    uint32_t object_id() const { return object_id_; }

private:
    void PushDisplayToHost();

    std::mutex mutex_;
    s2q_display display_;
    uint32_t object_id_ = vr::k_unTrackedDeviceIndexInvalid;
    vr::PropertyContainerHandle_t container_ = vr::k_ulInvalidPropertyContainer;
    vr::VRInputComponentHandle_t proximity_ = vr::k_ulInvalidInputComponentHandle;
    vr::DriverPose_t last_pose_{};
    bool last_present_ = false;
    // displayMode setting: "direct" (default; the capture layer provides the
    // headset's display) or "window" (extended mode: vrcompositor renders into
    // a desktop window the size of the headset, which the layer captures).
    bool on_desktop_ = false;
};

// ---------------------------------------------------------------------------

class ControllerDevice final : public vr::ITrackedDeviceServerDriver {
public:
    explicit ControllerDevice(uint32_t hand);

    vr::EVRInitError Activate(uint32_t object_id) override;
    void Deactivate() override;
    void EnterStandby() override {}
    void *GetComponent(const char *) override { return nullptr; }
    void DebugRequest(const char *request, char *response, uint32_t size) override;
    vr::DriverPose_t GetPose() override { return last_pose_; }

    void Update(const s2q_hand &hand, bool connected, int64_t pose_time_ns, int64_t now_ns);
    void SetDisconnected();
    uint32_t hand() const { return hand_; }
    uint32_t object_id() const { return object_id_; }
    vr::VRInputComponentHandle_t haptic_component() const { return haptic_; }
    const char *serial() const;

private:
    enum Bool {
        kSystemClick,
        kAClick, kATouch, kBClick, kBTouch,  // X/Y on the left hand
        kTriggerClick, kTriggerTouch,
        kGripClick, kGripTouch,
        kStickClick, kStickTouch,
        kThumbrestTouch,
        kBoolCount
    };
    enum Scalar { kTrigger, kGrip, kStickX, kStickY, kScalarCount };

    uint32_t hand_;
    uint32_t object_id_ = vr::k_unTrackedDeviceIndexInvalid;
    vr::PropertyContainerHandle_t container_ = vr::k_ulInvalidPropertyContainer;
    vr::VRInputComponentHandle_t bools_[kBoolCount];
    vr::VRInputComponentHandle_t scalars_[kScalarCount];
    vr::VRInputComponentHandle_t haptic_ = vr::k_ulInvalidInputComponentHandle;
    PoseOffset offset_;
    vr::DriverPose_t last_pose_{};
    float last_battery_ = -2.0f;
};

// ---------------------------------------------------------------------------

class DeviceProvider final : public vr::IServerTrackedDeviceProvider {
public:
    vr::EVRInitError Init(vr::IVRDriverContext *context) override;
    void Cleanup() override;
    const char *const *GetInterfaceVersions() override { return vr::k_InterfaceVersions; }
    void RunFrame() override;
    bool ShouldBlockStandbyMode() override { return false; }
    void EnterStandby() override {}
    void LeaveStandby() override {}

private:
    void BridgeThread();

    std::unique_ptr<HmdDevice> hmd_;
    std::unique_ptr<ControllerDevice> controllers_[2];
    std::atomic<bool> running_{false};
    std::thread bridge_thread_;
    std::string socket_path_;

    std::mutex client_mutex_;  // guards client_ against Close() vs. PushHaptic()
    BridgeClient client_;
    std::atomic<bool> connected_{false};
};

// Defaults used until the Quest app reports the real display (Quest 3-like).
s2q_display DefaultDisplay();

}  // namespace s2q
