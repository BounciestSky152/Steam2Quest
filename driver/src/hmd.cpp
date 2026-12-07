// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdio>
#include <cstring>

#include "devices.h"

namespace s2q {

namespace {
// Arbitrary but stable: SteamVR keys chaperone/room setup by universe id.
constexpr uint64_t kUniverseId = 0x5332510000000001ull;
}  // namespace

s2q_display DefaultDisplay() {
    s2q_display d{};
    d.eye_width = 1680;
    d.eye_height = 1760;
    d.refresh_hz = 90.0f;
    d.ipd_m = 0.063f;
    // Roughly Quest 3: ~110 deg horizontal, ~96 deg vertical, outer-wide.
    const float l[4] = {-0.942f, 0.698f, 0.768f, -0.890f};
    const float r[4] = {-0.698f, 0.942f, 0.768f, -0.890f};
    memcpy(d.fov[0], l, sizeof(l));
    memcpy(d.fov[1], r, sizeof(r));
    for (int eye = 0; eye < 2; eye++) {
        s2q_pose &p = d.eye_pose[eye];
        p.orientation[3] = 1.0f;
        p.position[0] = (eye == 0 ? -0.5f : 0.5f) * d.ipd_m;
        p.flags = S2Q_POSE_ORIENTATION_VALID | S2Q_POSE_POSITION_VALID;
    }
    d.seconds_vsync_to_photons = 0.011f;
    return d;
}

HmdDevice::HmdDevice(const s2q_display &display) : display_(display) {
    last_pose_ = MakeDriverPose(s2q_pose{}, false, 0, 0);
}

vr::EVRInitError HmdDevice::Activate(uint32_t object_id) {
    object_id_ = object_id;
    auto *props = vr::VRProperties();
    container_ = props->TrackedDeviceToPropertyContainer(object_id);

    s2q_display d;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        d = display_;
    }
    props->SetStringProperty(container_, vr::Prop_ModelNumber_String, "Meta Quest (Steam2Quest)");
    props->SetStringProperty(container_, vr::Prop_ManufacturerName_String, "Steam2Quest");
    props->SetStringProperty(container_, vr::Prop_TrackingSystemName_String, "steam2quest");
    props->SetStringProperty(container_, vr::Prop_RenderModelName_String, "generic_hmd");
    props->SetStringProperty(container_, vr::Prop_SerialNumber_String, "S2Q-HMD");
    props->SetUint64Property(container_, vr::Prop_CurrentUniverseId_Uint64, kUniverseId);
    props->SetFloatProperty(container_, vr::Prop_UserIpdMeters_Float, d.ipd_m);
    props->SetFloatProperty(container_, vr::Prop_UserHeadToEyeDepthMeters_Float, 0.0f);
    props->SetFloatProperty(container_, vr::Prop_DisplayFrequency_Float, d.refresh_hz);
    props->SetFloatProperty(container_, vr::Prop_SecondsFromVsyncToPhotons_Float,
                            d.seconds_vsync_to_photons);
    {
        char mode[32] = "";
        vr::EVRSettingsError err = vr::VRSettingsError_None;
        vr::VRSettings()->GetString(kSettingsSection, "displayMode", mode, sizeof(mode), &err);
        on_desktop_ = err == vr::VRSettingsError_None && !strcmp(mode, "window");
        DriverLog("display mode: %s", on_desktop_ ? "window (extended)" : "direct");
    }
    props->SetBoolProperty(container_, vr::Prop_IsOnDesktop_Bool, on_desktop_);
    props->SetBoolProperty(container_, vr::Prop_DisplayDebugMode_Bool, false);
    props->SetBoolProperty(container_, vr::Prop_HasDriverDirectModeComponent_Bool, false);
    // The compositor capture layer recognises the virtual display by EDID.
    props->SetInt32Property(container_, vr::Prop_EdidVendorID_Int32, S2Q_EDID_VENDOR_ID);
    props->SetInt32Property(container_, vr::Prop_EdidProductID_Int32, S2Q_EDID_PRODUCT_ID);
    props->SetBoolProperty(container_, vr::Prop_DeviceProvidesBatteryStatus_Bool, false);
    props->SetBoolProperty(container_, vr::Prop_ContainsProximitySensor_Bool, true);

    vr::VRDriverInput()->CreateBooleanComponent(container_, "/proximity", &proximity_);
    PushDisplayToHost();
    DriverLog("HMD activated as device %u (%ux%u per eye, %.0f Hz)", object_id, d.eye_width,
              d.eye_height, d.refresh_hz);
    return vr::VRInitError_None;
}

void HmdDevice::Deactivate() { object_id_ = vr::k_unTrackedDeviceIndexInvalid; }

void *HmdDevice::GetComponent(const char *name_and_version) {
    if (strcmp(name_and_version, vr::IVRDisplayComponent_Version) == 0) {
        return static_cast<vr::IVRDisplayComponent *>(this);
    }
    return nullptr;
}

void HmdDevice::DebugRequest(const char *, char *response, uint32_t size) {
    if (size) response[0] = '\0';
}

void HmdDevice::PushDisplayToHost() {
    if (object_id_ == vr::k_unTrackedDeviceIndexInvalid) return;
    s2q_display d;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        d = display_;
    }
    auto *host = vr::VRServerDriverHost();
    host->SetDisplayEyeToHead(object_id_, PoseToMatrix(d.eye_pose[0]),
                              PoseToMatrix(d.eye_pose[1]));
    host->SetDisplayProjectionRaw(object_id_, ToRect(FovToProjectionRaw(d.fov[0])),
                                  ToRect(FovToProjectionRaw(d.fov[1])));
    host->SetRecommendedRenderTargetSize(object_id_, d.eye_width, d.eye_height);
    auto *props = vr::VRProperties();
    props->SetFloatProperty(container_, vr::Prop_UserIpdMeters_Float, d.ipd_m);
    props->SetFloatProperty(container_, vr::Prop_DisplayFrequency_Float, d.refresh_hz);
}

void HmdDevice::SetDisplay(const s2q_display &display) {
    if (display.eye_width == 0 || display.eye_height == 0 || display.refresh_hz <= 0) return;
    bool changed;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        changed = memcmp(&display_, &display, sizeof(display)) != 0;
        display_ = display;
    }
    if (changed) {
        DriverLog("display: %ux%u per eye, %.1f Hz, IPD %.1f mm", display.eye_width,
                  display.eye_height, display.refresh_hz, display.ipd_m * 1000.0f);
        PushDisplayToHost();
    }
}

void HmdDevice::GetWindowBounds(int32_t *x, int32_t *y, uint32_t *width, uint32_t *height) {
    std::lock_guard<std::mutex> lock(mutex_);
    *x = 0;
    *y = 0;
    *width = display_.eye_width * 2;
    *height = display_.eye_height;
}

void HmdDevice::GetRecommendedRenderTargetSize(uint32_t *width, uint32_t *height) {
    std::lock_guard<std::mutex> lock(mutex_);
    *width = display_.eye_width;
    *height = display_.eye_height;
}

void HmdDevice::GetEyeOutputViewport(vr::EVREye eye, uint32_t *x, uint32_t *y, uint32_t *width,
                                     uint32_t *height) {
    std::lock_guard<std::mutex> lock(mutex_);
    *x = eye == vr::Eye_Left ? 0 : display_.eye_width;
    *y = 0;
    *width = display_.eye_width;
    *height = display_.eye_height;
}

void HmdDevice::GetProjectionRaw(vr::EVREye eye, float *left, float *right, float *top,
                                 float *bottom) {
    std::lock_guard<std::mutex> lock(mutex_);
    ProjectionRaw p = FovToProjectionRaw(display_.fov[eye == vr::Eye_Left ? 0 : 1]);
    *left = p.left;
    *right = p.right;
    *top = p.top;
    *bottom = p.bottom;
}

// The Quest's own compositor corrects lens distortion, so SteamVR must not.
vr::DistortionCoordinates_t HmdDevice::ComputeDistortion(vr::EVREye, float u, float v) {
    vr::DistortionCoordinates_t c;
    c.rfRed[0] = c.rfGreen[0] = c.rfBlue[0] = u;
    c.rfRed[1] = c.rfGreen[1] = c.rfBlue[1] = v;
    return c;
}

bool HmdDevice::ComputeInverseDistortion(vr::HmdVector2_t *result, vr::EVREye, uint32_t,
                                         float u, float v) {
    result->v[0] = u;
    result->v[1] = v;
    return true;
}

void HmdDevice::Update(const s2q_tracking &tracking, bool connected, int64_t now_ns) {
    if (object_id_ == vr::k_unTrackedDeviceIndexInvalid) return;
    last_pose_ = MakeDriverPose(tracking.head, connected, tracking.pose_time_ns, now_ns);
    vr::VRServerDriverHost()->TrackedDevicePoseUpdated(object_id_, last_pose_,
                                                       sizeof(vr::DriverPose_t));
    bool present = connected && tracking.user_present;
    if (present != last_present_ && proximity_ != vr::k_ulInvalidInputComponentHandle) {
        vr::VRDriverInput()->UpdateBooleanComponent(proximity_, present, 0.0);
        last_present_ = present;
    }
}

void HmdDevice::SetDisconnected() {
    if (object_id_ == vr::k_unTrackedDeviceIndexInvalid) return;
    last_pose_ = MakeDriverPose(s2q_pose{}, false, 0, 0);
    vr::VRServerDriverHost()->TrackedDevicePoseUpdated(object_id_, last_pose_,
                                                       sizeof(vr::DriverPose_t));
}

}  // namespace s2q
