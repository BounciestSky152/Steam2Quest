// fake_vrserver: loads driver_steam2quest.so the way SteamVR's vrserver does,
// with just enough of the server-side interfaces to exercise it, and checks
// that bridge data turns into the right devices, poses, input and haptics.
//
//   fake_vrserver path/to/driver_steam2quest.so
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include <dlfcn.h>
#include <unistd.h>

#include <openvr_driver.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "s2q/bridge_server.hpp"
#include "s2q/bridge_client.hpp"

static int g_failures = 0;
#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            g_failures++;                                                        \
        }                                                                        \
    } while (0)

namespace {

std::mutex g_mutex;  // guards everything the fake records

struct Device {
    std::string serial;
    vr::ETrackedDeviceClass cls;
    vr::ITrackedDeviceServerDriver *driver;
    vr::DriverPose_t pose{};
    int pose_updates = 0;
};

std::vector<Device> g_devices;
std::map<uint64_t, std::map<int, std::vector<uint8_t>>> g_props;  // container -> prop -> bytes
struct Component {
    uint64_t container;
    std::string name;
    float value = 0;
    int updates = 0;
};
std::vector<Component> g_components;  // handle = index + 1
std::deque<vr::VREvent_t> g_events;
uint32_t g_render_w = 0, g_render_h = 0;
vr::HmdRect2_t g_proj[2];
vr::HmdMatrix34_t g_eye_to_head[2];

uint64_t ContainerFor(uint32_t index) { return 1000 + index; }

class Properties : public vr::IVRProperties {
public:
    vr::ETrackedPropertyError ReadPropertyBatch(vr::PropertyContainerHandle_t c, vr::PropertyRead_t *b,
                                                uint32_t n) override {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (uint32_t i = 0; i < n; i++) {
            auto &m = g_props[c];
            auto it = m.find(b[i].prop);
            if (it == m.end()) {
                b[i].eError = vr::TrackedProp_UnknownProperty;
                continue;
            }
            b[i].unRequiredBufferSize = static_cast<uint32_t>(it->second.size());
            if (b[i].pvBuffer && b[i].unBufferSize >= it->second.size()) {
                memcpy(b[i].pvBuffer, it->second.data(), it->second.size());
                b[i].eError = vr::TrackedProp_Success;
            } else {
                b[i].eError = vr::TrackedProp_BufferTooSmall;
            }
        }
        return vr::TrackedProp_Success;
    }
    vr::ETrackedPropertyError WritePropertyBatch(vr::PropertyContainerHandle_t c, vr::PropertyWrite_t *b,
                                                 uint32_t n) override {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (uint32_t i = 0; i < n; i++) {
            if (b[i].writeType == vr::PropertyWrite_Set) {
                auto *p = static_cast<uint8_t *>(b[i].pvBuffer);
                g_props[c][b[i].prop].assign(p, p + b[i].unBufferSize);
            }
            b[i].eError = vr::TrackedProp_Success;
        }
        return vr::TrackedProp_Success;
    }
    const char *GetPropErrorNameFromEnum(vr::ETrackedPropertyError) override { return "error"; }
    vr::PropertyContainerHandle_t TrackedDeviceToPropertyContainer(vr::TrackedDeviceIndex_t d) override {
        return ContainerFor(d);
    }
};

class Settings : public vr::IVRSettings {
public:
    const char *GetSettingsErrorNameFromEnum(vr::EVRSettingsError) override { return "error"; }
    void SetBool(const char *, const char *, bool, vr::EVRSettingsError *e) override { Ok(e); }
    void SetInt32(const char *, const char *, int32_t, vr::EVRSettingsError *e) override { Ok(e); }
    void SetFloat(const char *, const char *, float, vr::EVRSettingsError *e) override { Ok(e); }
    void SetString(const char *, const char *, const char *, vr::EVRSettingsError *e) override { Ok(e); }
    bool GetBool(const char *, const char *, vr::EVRSettingsError *e) override { return Missing(e), false; }
    int32_t GetInt32(const char *, const char *, vr::EVRSettingsError *e) override { return Missing(e), 0; }
    float GetFloat(const char *, const char *key, vr::EVRSettingsError *e) override {
        if (strcmp(key, "rightOffsetPositionZ") == 0) return Ok(e), 0.02f;
        return Missing(e), 0.0f;
    }
    void GetString(const char *, const char *, char *v, uint32_t len, vr::EVRSettingsError *e) override {
        if (len) v[0] = '\0';
        Missing(e);
    }
    void RemoveSection(const char *, vr::EVRSettingsError *e) override { Ok(e); }
    void RemoveKeyInSection(const char *, const char *, vr::EVRSettingsError *e) override { Ok(e); }

private:
    static void Ok(vr::EVRSettingsError *e) {
        if (e) *e = vr::VRSettingsError_None;
    }
    static void Missing(vr::EVRSettingsError *e) {
        if (e) *e = vr::VRSettingsError_UnsetSettingHasNoDefault;
    }
};

class Host : public vr::IVRServerDriverHost {
public:
    bool TrackedDeviceAdded(const char *serial, vr::ETrackedDeviceClass cls,
                            vr::ITrackedDeviceServerDriver *driver) override {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_devices.push_back(Device{serial, cls, driver});
        return true;
    }
    void TrackedDevicePoseUpdated(uint32_t which, const vr::DriverPose_t &pose, uint32_t size) override {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (which < g_devices.size() && size == sizeof(vr::DriverPose_t)) {
            g_devices[which].pose = pose;
            g_devices[which].pose_updates++;
        }
    }
    void VsyncEvent(double) override {}
    void VendorSpecificEvent(uint32_t, vr::EVREventType, const vr::VREvent_Data_t &, double) override {}
    bool IsExiting() override { return false; }
    bool PollNextEvent(vr::VREvent_t *ev, uint32_t size) override {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_events.empty() || size != sizeof(vr::VREvent_t)) return false;
        *ev = g_events.front();
        g_events.pop_front();
        return true;
    }
    void GetRawTrackedDevicePoses(float, vr::TrackedDevicePose_t *, uint32_t) override {}
    void RequestRestart(const char *, const char *, const char *, const char *) override {}
    uint32_t GetFrameTimings(vr::Compositor_FrameTiming *, uint32_t) override { return 0; }
    void SetDisplayEyeToHead(uint32_t, const vr::HmdMatrix34_t &l, const vr::HmdMatrix34_t &r) override {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_eye_to_head[0] = l;
        g_eye_to_head[1] = r;
    }
    void SetDisplayProjectionRaw(uint32_t, const vr::HmdRect2_t &l, const vr::HmdRect2_t &r) override {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_proj[0] = l;
        g_proj[1] = r;
    }
    void SetRecommendedRenderTargetSize(uint32_t, uint32_t w, uint32_t h) override {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_render_w = w;
        g_render_h = h;
    }
};

class Input : public vr::IVRDriverInput {
public:
    vr::EVRInputError CreateBooleanComponent(vr::PropertyContainerHandle_t c, const char *name,
                                             vr::VRInputComponentHandle_t *h) override {
        return Add(c, name, h);
    }
    vr::EVRInputError UpdateBooleanComponent(vr::VRInputComponentHandle_t h, bool v, double) override {
        return Update(h, v ? 1.0f : 0.0f);
    }
    vr::EVRInputError CreateScalarComponent(vr::PropertyContainerHandle_t c, const char *name,
                                            vr::VRInputComponentHandle_t *h, vr::EVRScalarType,
                                            vr::EVRScalarUnits) override {
        return Add(c, name, h);
    }
    vr::EVRInputError UpdateScalarComponent(vr::VRInputComponentHandle_t h, float v, double) override {
        return Update(h, v);
    }
    vr::EVRInputError CreateHapticComponent(vr::PropertyContainerHandle_t c, const char *name,
                                            vr::VRInputComponentHandle_t *h) override {
        return Add(c, name, h);
    }
    vr::EVRInputError CreateSkeletonComponent(vr::PropertyContainerHandle_t, const char *, const char *,
                                              const char *, vr::EVRSkeletalTrackingLevel,
                                              const vr::VRBoneTransform_t *, uint32_t,
                                              vr::VRInputComponentHandle_t *) override {
        return vr::VRInputError_InvalidParam;
    }
    vr::EVRInputError UpdateSkeletonComponent(vr::VRInputComponentHandle_t, vr::EVRSkeletalMotionRange,
                                              const vr::VRBoneTransform_t *, uint32_t) override {
        return vr::VRInputError_InvalidParam;
    }
    vr::EVRInputError CreatePoseComponent(vr::PropertyContainerHandle_t, const char *,
                                          vr::VRInputComponentHandle_t *) override {
        return vr::VRInputError_InvalidParam;
    }
    vr::EVRInputError UpdatePoseComponent(vr::VRInputComponentHandle_t, const vr::HmdMatrix34_t *,
                                          double) override {
        return vr::VRInputError_InvalidParam;
    }
    vr::EVRInputError CreateEyeTrackingComponent(vr::PropertyContainerHandle_t, const char *,
                                                 vr::VRInputComponentHandle_t *) override {
        return vr::VRInputError_InvalidParam;
    }
    vr::EVRInputError UpdateEyeTrackingComponent(vr::VRInputComponentHandle_t,
                                                 const vr::VREyeTrackingData_t *, double) override {
        return vr::VRInputError_InvalidParam;
    }

private:
    static vr::EVRInputError Add(vr::PropertyContainerHandle_t c, const char *name,
                                 vr::VRInputComponentHandle_t *h) {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_components.push_back(Component{c, name});
        *h = g_components.size();
        return vr::VRInputError_None;
    }
    static vr::EVRInputError Update(vr::VRInputComponentHandle_t h, float v) {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (h == 0 || h > g_components.size()) return vr::VRInputError_InvalidHandle;
        g_components[h - 1].value = v;
        g_components[h - 1].updates++;
        return vr::VRInputError_None;
    }
};

class DriverLogImpl : public vr::IVRDriverLog {
public:
    void Log(const char *msg) override { fprintf(stderr, "driver: %s", msg); }
};

class Resources : public vr::IVRResources {
public:
    uint32_t LoadSharedResource(const char *, char *, uint32_t) override { return 0; }
    uint32_t GetResourceFullPath(const char *, const char *, char *, uint32_t) override { return 0; }
};

class DriverManager : public vr::IVRDriverManager {
public:
    uint32_t GetDriverCount() const override { return 1; }
    uint32_t GetDriverName(vr::DriverId_t, char *v, uint32_t n) override {
        return static_cast<uint32_t>(snprintf(v, n, "steam2quest")) + 1;
    }
    vr::DriverHandle_t GetDriverHandle(const char *) override { return 1; }
    bool IsEnabled(vr::DriverId_t) const override { return true; }
};

Properties g_properties;
Settings g_settings;
Host g_host;
Input g_input;
DriverLogImpl g_log;
Resources g_resources;
DriverManager g_driver_manager;

class Context : public vr::IVRDriverContext {
public:
    void *GetGenericInterface(const char *version, vr::EVRInitError *err) override {
        if (err) *err = vr::VRInitError_None;
        if (!strcmp(version, vr::IVRProperties_Version)) return &g_properties;
        if (!strcmp(version, vr::IVRSettings_Version)) return &g_settings;
        if (!strcmp(version, vr::IVRServerDriverHost_Version)) return &g_host;
        if (!strcmp(version, vr::IVRDriverInput_Version)) return &g_input;
        if (!strcmp(version, vr::IVRDriverLog_Version)) return &g_log;
        if (!strcmp(version, vr::IVRResources_Version)) return &g_resources;
        if (!strcmp(version, vr::IVRDriverManager_Version)) return &g_driver_manager;
        if (err) *err = vr::VRInitError_Init_InterfaceNotFound;
        return nullptr;
    }
    vr::DriverHandle_t GetDriverHandle() override { return 1; }
};
Context g_context;

template <typename F>
bool WaitFor(F pred) {
    for (int i = 0; i < 400; i++) {
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (pred()) return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    return pred();
}

std::string StringProp(uint32_t device, vr::ETrackedDeviceProperty p) {
    auto &m = g_props[ContainerFor(device)];
    auto it = m.find(p);
    if (it == m.end()) return "";
    return std::string(reinterpret_cast<const char *>(it->second.data()));
}

template <typename T>
T ValueProp(uint32_t device, vr::ETrackedDeviceProperty p) {
    T v{};
    auto &m = g_props[ContainerFor(device)];
    auto it = m.find(p);
    if (it != m.end() && it->second.size() == sizeof(T)) memcpy(&v, it->second.data(), sizeof(T));
    return v;
}

const Component *FindComponent(uint32_t device, const char *name) {
    for (auto &c : g_components)
        if (c.container == ContainerFor(device) && c.name == name) return &c;
    return nullptr;
}

bool Near(double a, double b, double eps = 1e-4) { return std::fabs(a - b) < eps; }

}  // namespace

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: fake_vrserver path/to/driver_steam2quest.so\n");
        return 2;
    }
    // The bridge the Quest app would provide.
    const std::string socket = "@s2q-fake-vrserver-" + std::to_string(getpid());
    setenv(S2Q_BRIDGE_SOCKET_ENV, socket.c_str(), 1);
    s2q::BridgeServer bridge;
    s2q::ServerConfig cfg;
    cfg.socket_path = socket;
    cfg.frame_slots = 0;
    cfg.display.eye_width = 2064;
    cfg.display.eye_height = 2208;
    cfg.display.refresh_hz = 120.0f;
    cfg.display.ipd_m = 0.064f;
    for (int e = 0; e < 2; e++) {
        cfg.display.fov[e][0] = -0.9f;
        cfg.display.fov[e][1] = 0.8f;
        cfg.display.fov[e][2] = 0.75f;
        cfg.display.fov[e][3] = -0.85f;
        cfg.display.eye_pose[e].orientation[3] = 1;
        cfg.display.eye_pose[e].position[0] = e ? 0.032f : -0.032f;
    }
    std::string err;
    if (!bridge.Start(cfg, &err)) {
        fprintf(stderr, "bridge: %s\n", err.c_str());
        return 1;
    }

    void *lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        fprintf(stderr, "dlopen: %s\n", dlerror());
        return 1;
    }
    using Factory = void *(*)(const char *, int *);
    auto factory = reinterpret_cast<Factory>(dlsym(lib, "HmdDriverFactory"));
    CHECK(factory != nullptr);
    if (!factory) return 1;
    int rc = 0;
    CHECK(factory("IServerTrackedDeviceProvider_999", &rc) == nullptr);
    CHECK(rc == vr::VRInitError_Init_InterfaceNotFound);
    auto *provider = static_cast<vr::IServerTrackedDeviceProvider *>(
        factory(vr::IServerTrackedDeviceProvider_Version, &rc));
    CHECK(provider != nullptr);
    if (!provider) return 1;

    CHECK(provider->Init(&g_context) == vr::VRInitError_None);
    size_t n_devices;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        n_devices = g_devices.size();
    }
    CHECK(n_devices == 3);
    if (n_devices != 3) return 1;
    CHECK(g_devices[0].cls == vr::TrackedDeviceClass_HMD);
    CHECK(g_devices[1].cls == vr::TrackedDeviceClass_Controller);
    CHECK(g_devices[2].cls == vr::TrackedDeviceClass_Controller);
    CHECK(g_devices[1].serial == "S2Q-TOUCH-LEFT");

    // vrserver activates devices after adding them.
    for (uint32_t i = 0; i < 3; i++) CHECK(g_devices[i].driver->Activate(i) == vr::VRInitError_None);

    {
        std::lock_guard<std::mutex> lock(g_mutex);
        // Display description from the bridge, not the defaults.
        CHECK(g_render_w == 2064 && g_render_h == 2208);
        CHECK(Near(ValueProp<float>(0, vr::Prop_DisplayFrequency_Float), 120.0f));
        CHECK(Near(ValueProp<float>(0, vr::Prop_UserIpdMeters_Float), 0.064f));
        CHECK(Near(g_proj[0].vTopLeft.v[0], std::tan(-0.9)));
        CHECK(Near(g_proj[0].vTopLeft.v[1], -std::tan(0.75)));
        CHECK(Near(g_eye_to_head[1].m[0][3], 0.032));
        CHECK(ValueProp<int32_t>(0, vr::Prop_EdidVendorID_Int32) == S2Q_EDID_VENDOR_ID);
        CHECK(StringProp(1, vr::Prop_ControllerType_String) == "oculus_touch");
        CHECK(StringProp(2, vr::Prop_InputProfilePath_String) == "{steam2quest}/input/touch_profile.json");
        CHECK(ValueProp<int32_t>(1, vr::Prop_ControllerRoleHint_Int32) == vr::TrackedControllerRole_LeftHand);
        CHECK(FindComponent(1, "/input/x/click") != nullptr);
        CHECK(FindComponent(2, "/input/a/click") != nullptr);
        CHECK(FindComponent(2, "/input/x/click") == nullptr);
        CHECK(FindComponent(0, "/proximity") != nullptr);
    }
    auto *display = static_cast<vr::IVRDisplayComponent *>(
        g_devices[0].driver->GetComponent(vr::IVRDisplayComponent_Version));
    CHECK(display != nullptr);
    if (display) {
        uint32_t x, y, w, h;
        display->GetEyeOutputViewport(vr::Eye_Right, &x, &y, &w, &h);
        CHECK(x == 2064 && w == 2064 && h == 2208);
        vr::DistortionCoordinates_t d = display->ComputeDistortion(vr::Eye_Left, 0.25f, 0.75f);
        CHECK(d.rfGreen[0] == 0.25f && d.rfGreen[1] == 0.75f);
    }

    // Tracking flows from the bridge to SteamVR.
    s2q_tracking t{};
    t.sample_time_ns = s2q::NowNs();
    t.pose_time_ns = t.sample_time_ns;
    t.head.orientation[3] = 1;
    t.head.position[1] = 1.65f;
    t.head.flags = S2Q_POSE_ORIENTATION_VALID | S2Q_POSE_POSITION_VALID | S2Q_POSE_ORIENTATION_TRACKED |
                   S2Q_POSE_POSITION_TRACKED;
    t.user_present = 1;
    t.hands[1].active = 1;
    t.hands[1].grip = t.head;
    t.hands[1].grip.position[1] = 1.1f;
    t.hands[1].trigger = 0.75f;
    t.hands[1].buttons = S2Q_BTN_A;
    t.hands[1].battery = 0.5f;
    t.hands[0].active = 1;
    t.hands[0].grip = t.head;
    t.hands[0].buttons = S2Q_BTN_MENU;
    bridge.PublishTracking(t);

    // Until this sample has reached SteamVR: the driver may have sent poses
    // before it (not tracking yet), so a pose update alone is not enough.
    CHECK(WaitFor([] {
        const Component *trigger = FindComponent(2, "/input/trigger/value");
        const Component *a = FindComponent(2, "/input/a/click");
        const Component *menu = FindComponent(1, "/input/system/click");
        const Component *proximity = FindComponent(0, "/proximity");
        const auto &hp = g_devices[0].pose;
        const auto &rp = g_devices[2].pose;
        return hp.poseIsValid && Near(hp.vecPosition[1], 1.65) && rp.poseIsValid && Near(rp.vecPosition[1], 1.1) &&
               trigger && Near(trigger->value, 0.75) && a && a->value == 1.0f && menu && menu->value == 1.0f &&
               proximity && proximity->value == 1.0f &&
               Near(ValueProp<float>(2, vr::Prop_DeviceBatteryPercentage_Float), 0.5f);
    }));
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const auto &hp = g_devices[0].pose;
        CHECK(hp.poseIsValid && hp.deviceIsConnected && hp.result == vr::TrackingResult_Running_OK);
        CHECK(Near(hp.vecPosition[1], 1.65));
        const auto &rp = g_devices[2].pose;
        CHECK(rp.poseIsValid && Near(rp.vecPosition[1], 1.1));
        CHECK(Near(rp.vecDriverFromHeadTranslation[2], 0.02));  // from settings
        CHECK(Near(FindComponent(2, "/input/trigger/value")->value, 0.75));
        CHECK(FindComponent(2, "/input/a/click")->value == 1.0f);
        CHECK(FindComponent(2, "/input/system/click")->value == 0.0f);
        CHECK(FindComponent(1, "/input/system/click")->value == 1.0f);  // left menu -> system
        CHECK(FindComponent(0, "/proximity")->value == 1.0f);
        CHECK(Near(ValueProp<float>(2, vr::Prop_DeviceBatteryPercentage_Float), 0.5f));
    }

    // Haptics flow back from SteamVR to the bridge.
    const Component *haptic = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        haptic = FindComponent(1, "/output/haptic");
        CHECK(haptic != nullptr);
        vr::VREvent_t ev{};
        ev.eventType = vr::VREvent_Input_HapticVibration;
        ev.data.hapticVibration.containerHandle = ContainerFor(1);
        ev.data.hapticVibration.componentHandle =
            static_cast<uint64_t>(haptic - g_components.data()) + 1;
        ev.data.hapticVibration.fDurationSeconds = 0.05f;
        ev.data.hapticVibration.fFrequency = 160.0f;
        ev.data.hapticVibration.fAmplitude = 0.8f;
        g_events.push_back(ev);
    }
    provider->RunFrame();
    s2q_haptic h{};
    bool got = false;
    for (int i = 0; i < 100 && !(got = bridge.PopHaptic(&h)); i++)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK(got);
    CHECK(h.hand == S2Q_HAND_LEFT && Near(h.amplitude, 0.8f) && Near(h.duration_s, 0.05f));

    // Display changes at runtime reach SteamVR.
    s2q_display d2 = cfg.display;
    d2.refresh_hz = 90.0f;
    bridge.UpdateDisplay(d2);
    CHECK(WaitFor([] { return Near(ValueProp<float>(0, vr::Prop_DisplayFrequency_Float), 90.0f); }));

    // Losing the app invalidates every pose.
    bridge.Stop();
    CHECK(WaitFor([] {
        return !g_devices[0].pose.poseIsValid && !g_devices[1].pose.poseIsValid &&
               !g_devices[2].pose.poseIsValid;
    }));

    // And the driver reconnects when the app comes back.
    int before;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        before = g_devices[0].pose_updates;
    }
    CHECK(bridge.Start(cfg, &err));
    for (int i = 0; i < 100; i++) {
        t.sample_time_ns = t.pose_time_ns = s2q::NowNs();
        bridge.PublishTracking(t);
        bool valid;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            valid = g_devices[0].pose_updates > before && g_devices[0].pose.poseIsValid;
        }
        if (valid) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        CHECK(g_devices[0].pose.poseIsValid);
    }

    for (uint32_t i = 0; i < 3; i++) g_devices[i].driver->Deactivate();
    provider->Cleanup();
    bridge.Stop();
    dlclose(lib);

    if (g_failures) {
        printf("%d check(s) failed\n", g_failures);
        return 1;
    }
    printf("fake vrserver: all driver checks passed\n");
    return 0;
}
