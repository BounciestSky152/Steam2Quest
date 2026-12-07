// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdio>
#include <cstring>

#include "devices.h"

namespace s2q {

namespace {

float GetSettingFloat(const char *key, float fallback) {
    vr::EVRSettingsError err = vr::VRSettingsError_None;
    float v = vr::VRSettings()->GetFloat(kSettingsSection, key, &err);
    return err == vr::VRSettingsError_None ? v : fallback;
}

std::string GetSettingString(const char *key, const char *fallback) {
    char buf[256] = {};
    vr::EVRSettingsError err = vr::VRSettingsError_None;
    vr::VRSettings()->GetString(kSettingsSection, key, buf, sizeof(buf), &err);
    return err == vr::VRSettingsError_None && buf[0] ? std::string(buf) : std::string(fallback);
}

}  // namespace

ControllerDevice::ControllerDevice(uint32_t hand) : hand_(hand) {
    for (auto &h : bools_) h = vr::k_ulInvalidInputComponentHandle;
    for (auto &h : scalars_) h = vr::k_ulInvalidInputComponentHandle;
    last_pose_ = MakeDriverPose(s2q_pose{}, false, 0, 0);
}

const char *ControllerDevice::serial() const {
    return hand_ == S2Q_HAND_LEFT ? "S2Q-TOUCH-LEFT" : "S2Q-TOUCH-RIGHT";
}

vr::EVRInitError ControllerDevice::Activate(uint32_t object_id) {
    object_id_ = object_id;
    auto *props = vr::VRProperties();
    container_ = props->TrackedDeviceToPropertyContainer(object_id);
    const bool left = hand_ == S2Q_HAND_LEFT;

    props->SetInt32Property(container_, vr::Prop_ControllerRoleHint_Int32,
                            left ? vr::TrackedControllerRole_LeftHand
                                 : vr::TrackedControllerRole_RightHand);
    // Report the controller type SteamVR games already ship Touch bindings for.
    props->SetStringProperty(container_, vr::Prop_ControllerType_String,
                             GetSettingString("controllerType", "oculus_touch").c_str());
    props->SetStringProperty(container_, vr::Prop_InputProfilePath_String,
                             "{steam2quest}/input/touch_profile.json");
    props->SetStringProperty(container_, vr::Prop_ModelNumber_String,
                             left ? "Touch Plus Left (Steam2Quest)" : "Touch Plus Right (Steam2Quest)");
    props->SetStringProperty(container_, vr::Prop_ManufacturerName_String, "Steam2Quest");
    props->SetStringProperty(container_, vr::Prop_TrackingSystemName_String, "steam2quest");
    props->SetStringProperty(container_, vr::Prop_SerialNumber_String, serial());
    props->SetStringProperty(
        container_, vr::Prop_RenderModelName_String,
        GetSettingString(left ? "renderModelLeft" : "renderModelRight",
                         left ? "oculus_quest2_controller_left" : "oculus_quest2_controller_right")
            .c_str());
    props->SetBoolProperty(container_, vr::Prop_DeviceProvidesBatteryStatus_Bool, true);
    props->SetBoolProperty(container_, vr::Prop_DeviceCanPowerOff_Bool, false);

    auto *in = vr::VRDriverInput();
    in->CreateBooleanComponent(container_, "/input/system/click", &bools_[kSystemClick]);
    in->CreateBooleanComponent(container_, left ? "/input/x/click" : "/input/a/click", &bools_[kAClick]);
    in->CreateBooleanComponent(container_, left ? "/input/x/touch" : "/input/a/touch", &bools_[kATouch]);
    in->CreateBooleanComponent(container_, left ? "/input/y/click" : "/input/b/click", &bools_[kBClick]);
    in->CreateBooleanComponent(container_, left ? "/input/y/touch" : "/input/b/touch", &bools_[kBTouch]);
    in->CreateBooleanComponent(container_, "/input/trigger/click", &bools_[kTriggerClick]);
    in->CreateBooleanComponent(container_, "/input/trigger/touch", &bools_[kTriggerTouch]);
    in->CreateBooleanComponent(container_, "/input/grip/click", &bools_[kGripClick]);
    in->CreateBooleanComponent(container_, "/input/grip/touch", &bools_[kGripTouch]);
    in->CreateBooleanComponent(container_, "/input/joystick/click", &bools_[kStickClick]);
    in->CreateBooleanComponent(container_, "/input/joystick/touch", &bools_[kStickTouch]);
    in->CreateBooleanComponent(container_, "/input/thumbrest/touch", &bools_[kThumbrestTouch]);
    in->CreateScalarComponent(container_, "/input/trigger/value", &scalars_[kTrigger],
                              vr::VRScalarType_Absolute, vr::VRScalarUnits_NormalizedOneSided);
    in->CreateScalarComponent(container_, "/input/grip/value", &scalars_[kGrip],
                              vr::VRScalarType_Absolute, vr::VRScalarUnits_NormalizedOneSided);
    in->CreateScalarComponent(container_, "/input/joystick/x", &scalars_[kStickX],
                              vr::VRScalarType_Absolute, vr::VRScalarUnits_NormalizedTwoSided);
    in->CreateScalarComponent(container_, "/input/joystick/y", &scalars_[kStickY],
                              vr::VRScalarType_Absolute, vr::VRScalarUnits_NormalizedTwoSided);
    in->CreateHapticComponent(container_, "/output/haptic", &haptic_);

    // The bridge reports the OpenXR grip pose. These settings move it to the
    // render model's origin; tune them per controller model.
    const char *p = left ? "left" : "right";
    char key[64];
    double pos[3], rot[3];
    const char *axes[3] = {"X", "Y", "Z"};
    for (int i = 0; i < 3; i++) {
        snprintf(key, sizeof(key), "%sOffsetPosition%s", p, axes[i]);
        pos[i] = GetSettingFloat(key, 0.0f);
        snprintf(key, sizeof(key), "%sOffsetRotation%s", p, axes[i]);
        rot[i] = GetSettingFloat(key, 0.0f);
    }
    offset_.rotation = QuatFromEulerDegrees(rot[0], rot[1], rot[2]);
    for (int i = 0; i < 3; i++) offset_.position[i] = pos[i];

    DriverLog("%s controller activated as device %u", p, object_id);
    return vr::VRInitError_None;
}

void ControllerDevice::Deactivate() { object_id_ = vr::k_unTrackedDeviceIndexInvalid; }

void ControllerDevice::DebugRequest(const char *, char *response, uint32_t size) {
    if (size) response[0] = '\0';
}

void ControllerDevice::Update(const s2q_hand &hand, bool connected, int64_t pose_time_ns,
                              int64_t now_ns) {
    if (object_id_ == vr::k_unTrackedDeviceIndexInvalid) return;
    const bool active = connected && hand.active;
    last_pose_ = MakeDriverPose(hand.grip, active, pose_time_ns, now_ns, &offset_);
    vr::VRServerDriverHost()->TrackedDevicePoseUpdated(object_id_, last_pose_,
                                                       sizeof(vr::DriverPose_t));
    if (!active) return;

    auto *in = vr::VRDriverInput();
    const uint32_t b = hand.buttons, t = hand.touches;
    const bool left = hand_ == S2Q_HAND_LEFT;
    // Horizon OS reserves the right controller's Meta button, so the left
    // menu button acts as SteamVR's system button (opens the dashboard), as
    // it does with Touch controllers on a PC.
    in->UpdateBooleanComponent(bools_[kSystemClick],
                               (left && (b & S2Q_BTN_MENU)) || (b & S2Q_BTN_SYSTEM), 0.0);
    in->UpdateBooleanComponent(bools_[kAClick], b & S2Q_BTN_A, 0.0);
    in->UpdateBooleanComponent(bools_[kATouch], t & S2Q_TOUCH_A, 0.0);
    in->UpdateBooleanComponent(bools_[kBClick], b & S2Q_BTN_B, 0.0);
    in->UpdateBooleanComponent(bools_[kBTouch], t & S2Q_TOUCH_B, 0.0);
    in->UpdateBooleanComponent(bools_[kTriggerClick], b & S2Q_BTN_TRIGGER, 0.0);
    in->UpdateBooleanComponent(bools_[kTriggerTouch], t & S2Q_TOUCH_TRIGGER, 0.0);
    in->UpdateBooleanComponent(bools_[kGripClick], b & S2Q_BTN_SQUEEZE, 0.0);
    // Touch grips have no touch sensor; treat a light squeeze as touch.
    in->UpdateBooleanComponent(bools_[kGripTouch], hand.squeeze > 0.1f, 0.0);
    in->UpdateBooleanComponent(bools_[kStickClick], b & S2Q_BTN_THUMBSTICK, 0.0);
    in->UpdateBooleanComponent(bools_[kStickTouch], t & S2Q_TOUCH_THUMBSTICK, 0.0);
    in->UpdateBooleanComponent(bools_[kThumbrestTouch], t & S2Q_TOUCH_THUMBREST, 0.0);
    in->UpdateScalarComponent(scalars_[kTrigger], hand.trigger, 0.0);
    in->UpdateScalarComponent(scalars_[kGrip], hand.squeeze, 0.0);
    in->UpdateScalarComponent(scalars_[kStickX], hand.thumbstick[0], 0.0);
    in->UpdateScalarComponent(scalars_[kStickY], hand.thumbstick[1], 0.0);

    if (hand.battery >= 0.0f && std::fabs(hand.battery - last_battery_) >= 0.01f) {
        last_battery_ = hand.battery;
        vr::VRProperties()->SetFloatProperty(container_, vr::Prop_DeviceBatteryPercentage_Float,
                                             hand.battery);
    }
}

void ControllerDevice::SetDisconnected() {
    if (object_id_ == vr::k_unTrackedDeviceIndexInvalid) return;
    last_pose_ = MakeDriverPose(s2q_pose{}, false, 0, 0);
    vr::VRServerDriverHost()->TrackedDevicePoseUpdated(object_id_, last_pose_,
                                                       sizeof(vr::DriverPose_t));
}

}  // namespace s2q
