// Steam2Quest immersive activity: owns the OpenXR session on the Quest and
// hosts the bridge that the Steam Frame userland (under PRoot) connects to.
//
//   - publishes head/controller tracking and input to the bridge every frame
//   - plays haptics the SteamVR driver queues
//   - shows the newest frame SteamVR's compositor produced, posed with the
//     head pose it was rendered for, so the Quest compositor reprojects it
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <android/log.h>
#include <android_native_app_glue.h>
#include <jni.h>
#include <sys/stat.h>
#include <time.h>

#define XR_USE_PLATFORM_ANDROID 1
#define XR_USE_GRAPHICS_API_OPENGL_ES 1
#define XR_USE_TIMESPEC 1
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include "s2q/bridge_client.hpp"
#include "s2q/bridge_server.hpp"
#include "s2q/frame_stats.hpp"

#define LOG_TAG "Steam2Quest"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

#define XR_CHECK(call)                                              \
    do {                                                            \
        XrResult xr_check_result = (call);                          \
        if (XR_FAILED(xr_check_result)) {                           \
            LOGE("%s failed: %d", #call, (int)xr_check_result);     \
            return false;                                           \
        }                                                           \
    } while (0)

namespace {

constexpr int kLeft = 0, kRight = 1;
constexpr float kButtonThreshold = 0.7f;

// The status panel, shown until SteamVR's first frame: pixels, and its width
// and distance in front of the eyes, in metres.
constexpr int kPanelW = 1280, kPanelH = 800;
constexpr float kPanelWidthM = 1.2f, kPanelDistanceM = 1.5f;
constexpr int64_t kPanelRedrawNs = 1000000000LL;
// Holding both thumbsticks down this long shows or hides the panel.
constexpr int64_t kPanelChordNs = 1500000000LL;
// With no new frame from SteamVR for this long, the panel shows again.
constexpr int64_t kFramesStalledNs = 5000000000LL;

// ---------------------------------------------------------------------------
// Small pose helpers (OpenXR and the bridge share conventions).

XrQuaternionf Mul(const XrQuaternionf &a, const XrQuaternionf &b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
            a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
            a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

XrVector3f Rotate(const XrQuaternionf &q, const XrVector3f &v) {
    const float tx = 2 * (q.y * v.z - q.z * v.y);
    const float ty = 2 * (q.z * v.x - q.x * v.z);
    const float tz = 2 * (q.x * v.y - q.y * v.x);
    return {v.x + q.w * tx + (q.y * tz - q.z * ty), v.y + q.w * ty + (q.z * tx - q.x * tz),
            v.z + q.w * tz + (q.x * ty - q.y * tx)};
}

XrPosef Compose(const XrPosef &a, const XrPosef &b) {
    XrPosef out;
    out.orientation = Mul(a.orientation, b.orientation);
    XrVector3f p = Rotate(a.orientation, b.position);
    out.position = {a.position.x + p.x, a.position.y + p.y, a.position.z + p.z};
    return out;
}

// Poses that come back from the guest are untrusted: reject anything OpenXR
// would refuse (non-finite values, a degenerate quaternion).
bool SanePose(const s2q_pose &p) {
    float n = 0;
    for (float v : p.orientation) {
        if (!std::isfinite(v)) return false;
        n += v * v;
    }
    for (float v : p.position)
        if (!std::isfinite(v) || std::fabs(v) > 1.0e4f) return false;
    return std::fabs(n - 1.0f) < 0.01f;
}

XrPosef ToXr(const s2q_pose &p) {
    XrPosef out;
    out.orientation = {p.orientation[0], p.orientation[1], p.orientation[2], p.orientation[3]};
    out.position = {p.position[0], p.position[1], p.position[2]};
    return out;
}

void FromXr(const XrPosef &pose, XrSpaceLocationFlags loc, const XrSpaceVelocity *vel, s2q_pose *out) {
    *out = s2q_pose{};
    out->orientation[0] = pose.orientation.x;
    out->orientation[1] = pose.orientation.y;
    out->orientation[2] = pose.orientation.z;
    out->orientation[3] = pose.orientation.w;
    out->position[0] = pose.position.x;
    out->position[1] = pose.position.y;
    out->position[2] = pose.position.z;
    // The bridge's low four flags match XrSpaceLocationFlags bit for bit.
    out->flags = static_cast<uint32_t>(loc & 0xF);
    if (vel) {
        if (vel->velocityFlags & XR_SPACE_VELOCITY_LINEAR_VALID_BIT) {
            out->linear_velocity[0] = vel->linearVelocity.x;
            out->linear_velocity[1] = vel->linearVelocity.y;
            out->linear_velocity[2] = vel->linearVelocity.z;
            out->flags |= S2Q_POSE_LINEAR_VELOCITY_VALID;
        }
        if (vel->velocityFlags & XR_SPACE_VELOCITY_ANGULAR_VALID_BIT) {
            out->angular_velocity[0] = vel->angularVelocity.x;
            out->angular_velocity[1] = vel->angularVelocity.y;
            out->angular_velocity[2] = vel->angularVelocity.z;
            out->flags |= S2Q_POSE_ANGULAR_VELOCITY_VALID;
        }
    }
}

// ---------------------------------------------------------------------------

struct App {
    android_app *android = nullptr;
    bool resumed = false;

    // EGL
    EGLDisplay egl_display = EGL_NO_DISPLAY;
    EGLConfig egl_config = nullptr;
    EGLContext egl_context = EGL_NO_CONTEXT;
    EGLSurface egl_surface = EGL_NO_SURFACE;

    // OpenXR
    XrInstance instance = XR_NULL_HANDLE;
    XrSystemId system = XR_NULL_SYSTEM_ID;
    XrSession session = XR_NULL_HANDLE;
    XrSessionState state = XR_SESSION_STATE_UNKNOWN;
    bool session_running = false;
    bool exit_requested = false;
    XrSpace stage = XR_NULL_HANDLE;
    XrSpace view = XR_NULL_HANDLE;
    XrViewConfigurationView view_config[2]{};
    uint32_t eye_w = 0, eye_h = 0;

    bool has_timespec = false;
    bool has_refresh_rate = false;
    PFN_xrConvertTimeToTimespecTimeKHR convert_time = nullptr;
    PFN_xrGetDisplayRefreshRateFB get_refresh_rate = nullptr;
    PFN_xrEnumerateDisplayRefreshRatesFB enumerate_refresh_rates = nullptr;
    PFN_xrRequestDisplayRefreshRateFB request_refresh_rate = nullptr;

    // Swapchain: both eyes side by side, matching the bridge frame layout.
    XrSwapchain swapchain = XR_NULL_HANDLE;
    std::vector<XrSwapchainImageOpenGLESKHR> images;
    int64_t swapchain_format = 0;
    GLuint draw_fbo = 0, read_fbo = 0, staging_tex = 0;
    bool have_image = false;          // the swapchain holds something worth showing
    XrPosef shown_views[2]{};         // poses of what the swapchain currently holds
    XrFovf shown_fov[2]{};

    // Actions
    XrActionSet action_set = XR_NULL_HANDLE;
    XrPath hand_path[2]{};
    XrAction grip_pose = XR_NULL_HANDLE, aim_pose = XR_NULL_HANDLE;
    XrAction trigger = XR_NULL_HANDLE, squeeze = XR_NULL_HANDLE, thumbstick = XR_NULL_HANDLE;
    XrAction primary_click = XR_NULL_HANDLE, secondary_click = XR_NULL_HANDLE;
    XrAction primary_touch = XR_NULL_HANDLE, secondary_touch = XR_NULL_HANDLE;
    XrAction menu_click = XR_NULL_HANDLE, stick_click = XR_NULL_HANDLE, stick_touch = XR_NULL_HANDLE;
    XrAction trigger_touch = XR_NULL_HANDLE, thumbrest_touch = XR_NULL_HANDLE;
    XrAction haptic = XR_NULL_HANDLE;
    XrSpace grip_space[2]{}, aim_space[2]{};

    // Bridge
    s2q::BridgeServer bridge;
    s2q_display display{};
    bool display_located = false;
    uint64_t frames_shown = 0;
    // SteamVR's frames as shown, for the log and the status panel.
    s2q::FrameStats frame_stats;
    s2q::Picture picture;             // a look at a recent frame
    int64_t picture_ns = 0;           // when
    int64_t last_frame_ns = 0;        // when the newest frame arrived
    std::string frames_line;          // what the panel says about them

    // Status panel: ImmersiveActivity.drawStatus draws it, from this thread.
    JNIEnv *jni = nullptr;
    jmethodID draw_status = nullptr;
    jobject panel_buffer = nullptr;   // global ref: a direct ByteBuffer over panel_pixels
    std::vector<uint8_t> panel_pixels;
    XrSwapchain panel_swapchain = XR_NULL_HANDLE;
    std::vector<XrSwapchainImageOpenGLESKHR> panel_images;
    bool panel_ready = false;         // the panel swapchain holds a drawn image
    int64_t panel_drawn_ns = 0;
    bool panel_forced = false;        // shown over SteamVR's frames too
    int64_t chord_since_ns = 0;       // both thumbsticks held down since
    bool chord_handled = false;
};

int64_t MonotonicNs() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

// ---------------------------------------------------------------------------
// Time

int64_t XrTimeToMonotonicNs(App &app, XrTime t) {
    if (app.convert_time) {
        timespec ts{};
        if (XR_SUCCEEDED(app.convert_time(app.instance, t, &ts))) {
            return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
        }
    }
    return static_cast<int64_t>(t);  // Meta's runtime uses CLOCK_MONOTONIC ns
}

// ---------------------------------------------------------------------------
// Setup

bool InitLoader(App &app) {
    PFN_xrInitializeLoaderKHR init = nullptr;
    XR_CHECK(xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrInitializeLoaderKHR",
                                   reinterpret_cast<PFN_xrVoidFunction *>(&init)));
    XrLoaderInitInfoAndroidKHR info{XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR};
    info.applicationVM = app.android->activity->vm;
    info.applicationContext = app.android->activity->clazz;
    XR_CHECK(init(reinterpret_cast<const XrLoaderInitInfoBaseHeaderKHR *>(&info)));
    return true;
}

bool CreateInstance(App &app) {
    uint32_t count = 0;
    XR_CHECK(xrEnumerateInstanceExtensionProperties(nullptr, 0, &count, nullptr));
    std::vector<XrExtensionProperties> props(count, {XR_TYPE_EXTENSION_PROPERTIES});
    XR_CHECK(xrEnumerateInstanceExtensionProperties(nullptr, count, &count, props.data()));
    auto has = [&](const char *name) {
        return std::any_of(props.begin(), props.end(),
                           [&](const XrExtensionProperties &p) { return strcmp(p.extensionName, name) == 0; });
    };

    std::vector<const char *> exts = {XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME,
                                      XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME};
    app.has_timespec = has(XR_KHR_CONVERT_TIMESPEC_TIME_EXTENSION_NAME);
    if (app.has_timespec) exts.push_back(XR_KHR_CONVERT_TIMESPEC_TIME_EXTENSION_NAME);
    app.has_refresh_rate = has(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME);
    if (app.has_refresh_rate) exts.push_back(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME);

    XrInstanceCreateInfoAndroidKHR android_info{XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR};
    android_info.applicationVM = app.android->activity->vm;
    android_info.applicationActivity = app.android->activity->clazz;

    XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO};
    ci.next = &android_info;
    strncpy(ci.applicationInfo.applicationName, "Steam2Quest", XR_MAX_APPLICATION_NAME_SIZE - 1);
    ci.applicationInfo.applicationVersion = 1;
    strncpy(ci.applicationInfo.engineName, "Steam2Quest", XR_MAX_ENGINE_NAME_SIZE - 1);
    ci.applicationInfo.apiVersion = XR_API_VERSION_1_0;
    ci.enabledExtensionCount = static_cast<uint32_t>(exts.size());
    ci.enabledExtensionNames = exts.data();
    XR_CHECK(xrCreateInstance(&ci, &app.instance));

    if (app.has_timespec) {
        xrGetInstanceProcAddr(app.instance, "xrConvertTimeToTimespecTimeKHR",
                              reinterpret_cast<PFN_xrVoidFunction *>(&app.convert_time));
    }
    if (app.has_refresh_rate) {
        xrGetInstanceProcAddr(app.instance, "xrGetDisplayRefreshRateFB",
                              reinterpret_cast<PFN_xrVoidFunction *>(&app.get_refresh_rate));
        xrGetInstanceProcAddr(app.instance, "xrEnumerateDisplayRefreshRatesFB",
                              reinterpret_cast<PFN_xrVoidFunction *>(&app.enumerate_refresh_rates));
        xrGetInstanceProcAddr(app.instance, "xrRequestDisplayRefreshRateFB",
                              reinterpret_cast<PFN_xrVoidFunction *>(&app.request_refresh_rate));
    }

    XrSystemGetInfo si{XR_TYPE_SYSTEM_GET_INFO};
    si.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XR_CHECK(xrGetSystem(app.instance, &si, &app.system));

    uint32_t n = 0;
    XR_CHECK(xrEnumerateViewConfigurationViews(app.instance, app.system,
                                               XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &n, nullptr));
    if (n != 2) {
        LOGE("expected 2 views, got %u", n);
        return false;
    }
    app.view_config[0] = app.view_config[1] = {XR_TYPE_VIEW_CONFIGURATION_VIEW};
    XR_CHECK(xrEnumerateViewConfigurationViews(app.instance, app.system,
                                               XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &n,
                                               app.view_config));
    app.eye_w = app.view_config[0].recommendedImageRectWidth;
    app.eye_h = app.view_config[0].recommendedImageRectHeight;
    LOGI("OpenXR system ready: %ux%u per eye", app.eye_w, app.eye_h);
    return true;
}

bool InitEgl(App &app) {
    app.egl_display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (!eglInitialize(app.egl_display, nullptr, nullptr)) {
        LOGE("eglInitialize failed");
        return false;
    }
    const EGLint attribs[] = {EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                              EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT_KHR,
                              EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE};
    EGLint n = 0;
    if (!eglChooseConfig(app.egl_display, attribs, &app.egl_config, 1, &n) || n < 1) {
        LOGE("no suitable EGL config");
        return false;
    }
    const EGLint ctx_attribs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    app.egl_context = eglCreateContext(app.egl_display, app.egl_config, EGL_NO_CONTEXT, ctx_attribs);
    if (app.egl_context == EGL_NO_CONTEXT) {
        LOGE("eglCreateContext failed");
        return false;
    }
    const EGLint pb_attribs[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
    app.egl_surface = eglCreatePbufferSurface(app.egl_display, app.egl_config, pb_attribs);
    if (!eglMakeCurrent(app.egl_display, app.egl_surface, app.egl_surface, app.egl_context)) {
        LOGE("eglMakeCurrent failed");
        return false;
    }
    return true;
}

bool CreateSession(App &app) {
    PFN_xrGetOpenGLESGraphicsRequirementsKHR get_reqs = nullptr;
    XR_CHECK(xrGetInstanceProcAddr(app.instance, "xrGetOpenGLESGraphicsRequirementsKHR",
                                   reinterpret_cast<PFN_xrVoidFunction *>(&get_reqs)));
    XrGraphicsRequirementsOpenGLESKHR reqs{XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_ES_KHR};
    XR_CHECK(get_reqs(app.instance, app.system, &reqs));

    XrGraphicsBindingOpenGLESAndroidKHR binding{XR_TYPE_GRAPHICS_BINDING_OPENGL_ES_ANDROID_KHR};
    binding.display = app.egl_display;
    binding.config = app.egl_config;
    binding.context = app.egl_context;
    XrSessionCreateInfo ci{XR_TYPE_SESSION_CREATE_INFO};
    ci.next = &binding;
    ci.systemId = app.system;
    XR_CHECK(xrCreateSession(app.instance, &ci, &app.session));

    // A standing, floor-level space is what SteamVR expects.
    uint32_t n = 0;
    XR_CHECK(xrEnumerateReferenceSpaces(app.session, 0, &n, nullptr));
    std::vector<XrReferenceSpaceType> types(n);
    XR_CHECK(xrEnumerateReferenceSpaces(app.session, n, &n, types.data()));
    XrReferenceSpaceType base = XR_REFERENCE_SPACE_TYPE_LOCAL;
    if (std::find(types.begin(), types.end(), XR_REFERENCE_SPACE_TYPE_STAGE) != types.end()) {
        base = XR_REFERENCE_SPACE_TYPE_STAGE;
    }
    XrReferenceSpaceCreateInfo rs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    rs.poseInReferenceSpace.orientation.w = 1.0f;
    rs.referenceSpaceType = base;
    XR_CHECK(xrCreateReferenceSpace(app.session, &rs, &app.stage));
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    XR_CHECK(xrCreateReferenceSpace(app.session, &rs, &app.view));
    LOGI("tracking space: %s", base == XR_REFERENCE_SPACE_TYPE_STAGE ? "STAGE" : "LOCAL");
    return true;
}

bool CreateActions(App &app) {
    XrActionSetCreateInfo as{XR_TYPE_ACTION_SET_CREATE_INFO};
    strcpy(as.actionSetName, "steam2quest");
    strcpy(as.localizedActionSetName, "Steam2Quest");
    XR_CHECK(xrCreateActionSet(app.instance, &as, &app.action_set));
    XR_CHECK(xrStringToPath(app.instance, "/user/hand/left", &app.hand_path[kLeft]));
    XR_CHECK(xrStringToPath(app.instance, "/user/hand/right", &app.hand_path[kRight]));

    auto make = [&](XrAction *out, const char *name, XrActionType type) -> bool {
        XrActionCreateInfo ci{XR_TYPE_ACTION_CREATE_INFO};
        strncpy(ci.actionName, name, XR_MAX_ACTION_NAME_SIZE - 1);
        strncpy(ci.localizedActionName, name, XR_MAX_LOCALIZED_ACTION_NAME_SIZE - 1);
        ci.actionType = type;
        ci.countSubactionPaths = 2;
        ci.subactionPaths = app.hand_path;
        XR_CHECK(xrCreateAction(app.action_set, &ci, out));
        return true;
    };
    if (!make(&app.grip_pose, "grip_pose", XR_ACTION_TYPE_POSE_INPUT) ||
        !make(&app.aim_pose, "aim_pose", XR_ACTION_TYPE_POSE_INPUT) ||
        !make(&app.trigger, "trigger", XR_ACTION_TYPE_FLOAT_INPUT) ||
        !make(&app.squeeze, "squeeze", XR_ACTION_TYPE_FLOAT_INPUT) ||
        !make(&app.thumbstick, "thumbstick", XR_ACTION_TYPE_VECTOR2F_INPUT) ||
        !make(&app.primary_click, "primary_click", XR_ACTION_TYPE_BOOLEAN_INPUT) ||
        !make(&app.secondary_click, "secondary_click", XR_ACTION_TYPE_BOOLEAN_INPUT) ||
        !make(&app.primary_touch, "primary_touch", XR_ACTION_TYPE_BOOLEAN_INPUT) ||
        !make(&app.secondary_touch, "secondary_touch", XR_ACTION_TYPE_BOOLEAN_INPUT) ||
        !make(&app.menu_click, "menu_click", XR_ACTION_TYPE_BOOLEAN_INPUT) ||
        !make(&app.stick_click, "thumbstick_click", XR_ACTION_TYPE_BOOLEAN_INPUT) ||
        !make(&app.stick_touch, "thumbstick_touch", XR_ACTION_TYPE_BOOLEAN_INPUT) ||
        !make(&app.trigger_touch, "trigger_touch", XR_ACTION_TYPE_BOOLEAN_INPUT) ||
        !make(&app.thumbrest_touch, "thumbrest_touch", XR_ACTION_TYPE_BOOLEAN_INPUT) ||
        !make(&app.haptic, "haptic", XR_ACTION_TYPE_VIBRATION_OUTPUT)) {
        return false;
    }

    std::vector<XrActionSuggestedBinding> b;
    auto bind = [&](XrAction action, const char *path) -> bool {
        XrPath p;
        XR_CHECK(xrStringToPath(app.instance, path, &p));
        b.push_back({action, p});
        return true;
    };
    bool ok = true;
    for (const char *hand : {"left", "right"}) {
        const std::string h = std::string("/user/hand/") + hand;
        ok &= bind(app.grip_pose, (h + "/input/grip/pose").c_str());
        ok &= bind(app.aim_pose, (h + "/input/aim/pose").c_str());
        ok &= bind(app.trigger, (h + "/input/trigger/value").c_str());
        ok &= bind(app.squeeze, (h + "/input/squeeze/value").c_str());
        ok &= bind(app.thumbstick, (h + "/input/thumbstick").c_str());
        ok &= bind(app.stick_click, (h + "/input/thumbstick/click").c_str());
        ok &= bind(app.stick_touch, (h + "/input/thumbstick/touch").c_str());
        ok &= bind(app.trigger_touch, (h + "/input/trigger/touch").c_str());
        ok &= bind(app.thumbrest_touch, (h + "/input/thumbrest/touch").c_str());
        ok &= bind(app.haptic, (h + "/output/haptic").c_str());
    }
    ok &= bind(app.primary_click, "/user/hand/left/input/x/click");
    ok &= bind(app.primary_touch, "/user/hand/left/input/x/touch");
    ok &= bind(app.secondary_click, "/user/hand/left/input/y/click");
    ok &= bind(app.secondary_touch, "/user/hand/left/input/y/touch");
    ok &= bind(app.menu_click, "/user/hand/left/input/menu/click");
    ok &= bind(app.primary_click, "/user/hand/right/input/a/click");
    ok &= bind(app.primary_touch, "/user/hand/right/input/a/touch");
    ok &= bind(app.secondary_click, "/user/hand/right/input/b/click");
    ok &= bind(app.secondary_touch, "/user/hand/right/input/b/touch");
    if (!ok) return false;

    XrInteractionProfileSuggestedBinding sb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
    XR_CHECK(xrStringToPath(app.instance, "/interaction_profiles/oculus/touch_controller",
                            &sb.interactionProfile));
    sb.countSuggestedBindings = static_cast<uint32_t>(b.size());
    sb.suggestedBindings = b.data();
    XR_CHECK(xrSuggestInteractionProfileBindings(app.instance, &sb));

    XrSessionActionSetsAttachInfo ai{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
    ai.countActionSets = 1;
    ai.actionSets = &app.action_set;
    XR_CHECK(xrAttachSessionActionSets(app.session, &ai));

    for (int h = 0; h < 2; h++) {
        XrActionSpaceCreateInfo sc{XR_TYPE_ACTION_SPACE_CREATE_INFO};
        sc.poseInActionSpace.orientation.w = 1.0f;
        sc.subactionPath = app.hand_path[h];
        sc.action = app.grip_pose;
        XR_CHECK(xrCreateActionSpace(app.session, &sc, &app.grip_space[h]));
        sc.action = app.aim_pose;
        XR_CHECK(xrCreateActionSpace(app.session, &sc, &app.aim_space[h]));
    }
    return true;
}

bool CreateSwapchain(App &app) {
    uint32_t n = 0;
    XR_CHECK(xrEnumerateSwapchainFormats(app.session, 0, &n, nullptr));
    std::vector<int64_t> formats(n);
    XR_CHECK(xrEnumerateSwapchainFormats(app.session, n, &n, formats.data()));
    // Frames arrive as sRGB-encoded RGBA8.
    const int64_t preferred[] = {GL_SRGB8_ALPHA8, GL_RGBA8};
    for (int64_t f : preferred) {
        if (std::find(formats.begin(), formats.end(), f) != formats.end()) {
            app.swapchain_format = f;
            break;
        }
    }
    if (!app.swapchain_format) {
        LOGE("no RGBA8 swapchain format");
        return false;
    }

    XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
    ci.format = app.swapchain_format;
    ci.sampleCount = 1;
    ci.width = app.eye_w * 2;
    ci.height = app.eye_h;
    ci.faceCount = 1;
    ci.arraySize = 1;
    ci.mipCount = 1;
    XR_CHECK(xrCreateSwapchain(app.session, &ci, &app.swapchain));
    XR_CHECK(xrEnumerateSwapchainImages(app.swapchain, 0, &n, nullptr));
    app.images.assign(n, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR});
    XR_CHECK(xrEnumerateSwapchainImages(app.swapchain, n, &n,
                                        reinterpret_cast<XrSwapchainImageBaseHeader *>(app.images.data())));

    glGenFramebuffers(1, &app.draw_fbo);
    glGenFramebuffers(1, &app.read_fbo);
    glGenTextures(1, &app.staging_tex);
    glBindTexture(GL_TEXTURE_2D, app.staging_tex);
    glTexStorage2D(GL_TEXTURE_2D, 1, static_cast<GLenum>(app.swapchain_format), app.eye_w * 2, app.eye_h);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, app.read_fbo);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, app.staging_tex, 0);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    return true;
}

// The status panel: until SteamVR's first frame, the view shows the session's
// state and log on a panel in front of the user, not an empty void. Optional:
// if any of this fails, the view goes on without it.
bool CreatePanel(App &app) {
    JavaVM *vm = app.android->activity->vm;
    if (vm->AttachCurrentThread(&app.jni, nullptr) != JNI_OK || !app.jni) {
        app.jni = nullptr;
        LOGW("status panel: could not attach to the JVM");
        return false;
    }
    JNIEnv *env = app.jni;
    jclass cls = env->GetObjectClass(app.android->activity->clazz);
    app.draw_status = env->GetMethodID(cls, "drawStatus", "(IILjava/nio/ByteBuffer;ILjava/lang/String;)V");
    env->DeleteLocalRef(cls);
    if (!app.draw_status || env->ExceptionCheck()) {
        env->ExceptionClear();
        app.draw_status = nullptr;
        LOGW("status panel: no ImmersiveActivity.drawStatus");
        return false;
    }
    app.panel_pixels.assign(static_cast<size_t>(kPanelW) * kPanelH * 4, 0);
    jobject buffer = env->NewDirectByteBuffer(app.panel_pixels.data(), static_cast<jlong>(app.panel_pixels.size()));
    if (!buffer || env->ExceptionCheck()) {
        env->ExceptionClear();
        LOGW("status panel: no direct buffer");
        return false;
    }
    app.panel_buffer = env->NewGlobalRef(buffer);
    env->DeleteLocalRef(buffer);

    XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
    ci.format = app.swapchain_format;
    ci.sampleCount = 1;
    ci.width = kPanelW;
    ci.height = kPanelH;
    ci.faceCount = 1;
    ci.arraySize = 1;
    ci.mipCount = 1;
    XrResult r = xrCreateSwapchain(app.session, &ci, &app.panel_swapchain);
    if (XR_FAILED(r)) {
        app.panel_swapchain = XR_NULL_HANDLE;
        LOGW("status panel: xrCreateSwapchain failed: %d", (int)r);
        return false;
    }
    uint32_t n = 0;
    if (XR_FAILED(xrEnumerateSwapchainImages(app.panel_swapchain, 0, &n, nullptr)) || n == 0) return false;
    app.panel_images.assign(n, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR});
    if (XR_FAILED(xrEnumerateSwapchainImages(app.panel_swapchain, n, &n,
                                             reinterpret_cast<XrSwapchainImageBaseHeader *>(app.panel_images.data())))) {
        app.panel_images.clear();
        return false;
    }
    LOGI("status panel ready");
    return true;
}

// Whether SteamVR's frames have stopped coming after the first.
bool FramesStalled(const App &app, int64_t now) {
    return app.frames_shown > 0 && now - app.last_frame_ns >= kFramesStalledNs;
}

// Redraws the panel (about once a second) and uploads it to its swapchain.
void UpdatePanel(App &app) {
    if (!app.draw_status || app.panel_images.empty()) return;
    const int64_t now = MonotonicNs();
    if (app.panel_ready && now - app.panel_drawn_ns < kPanelRedrawNs) return;
    app.panel_drawn_ns = now;
    // SteamVR: 0 before its first frame, 1 while its frames come, 2 once they stopped.
    const bool stalled = FramesStalled(app, now);
    const jint steamvr = app.frames_shown == 0 ? 0 : stalled ? 2 : 1;
    std::string line = app.frames_line;
    if (stalled) {
        char buf[96];
        snprintf(buf, sizeof buf, "No new frame from SteamVR for %lld s.",
                 static_cast<long long>((now - app.last_frame_ns) / 1000000000LL));
        line = buf;
    }
    JNIEnv *env = app.jni;
    jstring jline = env->NewStringUTF(line.c_str());
    env->CallVoidMethod(app.android->activity->clazz, app.draw_status, kPanelW, kPanelH, app.panel_buffer, steamvr,
                        jline);
    if (jline) env->DeleteLocalRef(jline);
    if (env->ExceptionCheck()) {
        env->ExceptionDescribe();
        env->ExceptionClear();
        return;
    }
    uint32_t index = 0;
    XrSwapchainImageAcquireInfo acq{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    if (XR_FAILED(xrAcquireSwapchainImage(app.panel_swapchain, &acq, &index))) return;
    XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wait.timeout = XR_INFINITE_DURATION;
    if (XR_SUCCEEDED(xrWaitSwapchainImage(app.panel_swapchain, &wait))) {
        glBindTexture(GL_TEXTURE_2D, app.panel_images[index].image);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, kPanelW, kPanelH, GL_RGBA, GL_UNSIGNED_BYTE, app.panel_pixels.data());
        glBindTexture(GL_TEXTURE_2D, 0);
        app.panel_ready = true;
    }
    XrSwapchainImageReleaseInfo rel{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    xrReleaseSwapchainImage(app.panel_swapchain, &rel);
}

void ChooseRefreshRate(App &app) {
    if (!app.enumerate_refresh_rates || !app.request_refresh_rate) return;
    uint32_t n = 0;
    if (XR_FAILED(app.enumerate_refresh_rates(app.session, 0, &n, nullptr)) || n == 0) return;
    std::vector<float> rates(n);
    if (XR_FAILED(app.enumerate_refresh_rates(app.session, n, &n, rates.data()))) return;
    // 90 Hz is what most SteamVR content is tuned for.
    float want = rates.back();
    for (float r : rates)
        if (std::fabs(r - 90.0f) < 0.5f) want = r;
    app.request_refresh_rate(app.session, want);
}

float CurrentRefreshRate(App &app) {
    float hz = 0;
    if (app.get_refresh_rate && XR_SUCCEEDED(app.get_refresh_rate(app.session, &hz)) && hz > 0) return hz;
    return 72.0f;
}

bool StartBridge(App &app) {
    std::string dir = std::string(app.android->activity->internalDataPath) + "/bridge";
    mkdir(dir.c_str(), 0700);

    s2q_display &d = app.display;
    d.eye_width = app.eye_w;
    d.eye_height = app.eye_h;
    d.refresh_hz = CurrentRefreshRate(app);
    d.ipd_m = 0.063f;
    // Placeholder FOVs until the first xrLocateViews.
    for (int e = 0; e < 2; e++) {
        const float sign = e == kLeft ? 1.0f : -1.0f;
        d.fov[e][0] = sign > 0 ? -0.94f : -0.70f;
        d.fov[e][1] = sign > 0 ? 0.70f : 0.94f;
        d.fov[e][2] = 0.77f;
        d.fov[e][3] = -0.89f;
        d.eye_pose[e].orientation[3] = 1;
        d.eye_pose[e].position[0] = (e == kLeft ? -0.5f : 0.5f) * d.ipd_m;
        d.eye_pose[e].flags = S2Q_POSE_ORIENTATION_VALID | S2Q_POSE_POSITION_VALID;
    }
    d.seconds_vsync_to_photons = 0.011f;

    s2q::ServerConfig cfg;
    cfg.socket_path = dir + "/bridge.sock";
    cfg.display = d;
    cfg.frame_slots = 3;
    cfg.frame_format = app.swapchain_format == GL_SRGB8_ALPHA8 ? S2Q_FORMAT_RGBA8_SRGB : S2Q_FORMAT_RGBA8_UNORM;
    app.bridge.on_log = [](const std::string &m) { LOGI("bridge: %s", m.c_str()); };
    app.bridge.on_client_connected = [](const s2q::ClientInfo &c) {
        LOGI("bridge: client connected (role %u, pid %lld)", c.role, static_cast<long long>(c.pid));
    };
    app.bridge.on_client_disconnected = [](const s2q::ClientInfo &c) {
        LOGI("bridge: client disconnected (role %u)", c.role);
    };
    std::string err;
    if (!app.bridge.Start(cfg, &err)) {
        LOGE("bridge failed to start: %s", err.c_str());
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Per-frame work

bool GetBool(App &app, XrAction a, int hand) {
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = a;
    gi.subactionPath = app.hand_path[hand];
    XrActionStateBoolean s{XR_TYPE_ACTION_STATE_BOOLEAN};
    return XR_SUCCEEDED(xrGetActionStateBoolean(app.session, &gi, &s)) && s.isActive && s.currentState;
}

float GetFloat(App &app, XrAction a, int hand) {
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = a;
    gi.subactionPath = app.hand_path[hand];
    XrActionStateFloat s{XR_TYPE_ACTION_STATE_FLOAT};
    return XR_SUCCEEDED(xrGetActionStateFloat(app.session, &gi, &s)) && s.isActive ? s.currentState : 0.0f;
}

XrVector2f GetVec2(App &app, XrAction a, int hand) {
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = a;
    gi.subactionPath = app.hand_path[hand];
    XrActionStateVector2f s{XR_TYPE_ACTION_STATE_VECTOR2F};
    if (XR_SUCCEEDED(xrGetActionStateVector2f(app.session, &gi, &s)) && s.isActive) return s.currentState;
    return {0, 0};
}

bool PoseActive(App &app, int hand) {
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = app.grip_pose;
    gi.subactionPath = app.hand_path[hand];
    XrActionStatePose s{XR_TYPE_ACTION_STATE_POSE};
    return XR_SUCCEEDED(xrGetActionStatePose(app.session, &gi, &s)) && s.isActive;
}

void Locate(App &app, XrSpace space, XrTime t, s2q_pose *out) {
    XrSpaceVelocity vel{XR_TYPE_SPACE_VELOCITY};
    XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
    loc.next = &vel;
    if (XR_FAILED(xrLocateSpace(space, app.stage, t, &loc))) {
        *out = s2q_pose{};
        return;
    }
    FromXr(loc.pose, loc.locationFlags, &vel, out);
}

void PublishTracking(App &app, XrTime t, bool focused) {
    s2q_tracking tr{};
    tr.sample_time_ns = s2q::NowNs();
    tr.pose_time_ns = XrTimeToMonotonicNs(app, t);
    Locate(app, app.view, t, &tr.head);
    tr.user_present = focused ? 1u : 0u;
    for (int h = 0; h < 2; h++) {
        s2q_hand &hand = tr.hands[h];
        hand.battery = -1.0f;  // not exposed by OpenXR
        if (!focused || !PoseActive(app, h)) continue;
        hand.active = 1;
        Locate(app, app.grip_space[h], t, &hand.grip);
        Locate(app, app.aim_space[h], t, &hand.aim);
        hand.trigger = GetFloat(app, app.trigger, h);
        hand.squeeze = GetFloat(app, app.squeeze, h);
        XrVector2f stick = GetVec2(app, app.thumbstick, h);
        hand.thumbstick[0] = stick.x;
        hand.thumbstick[1] = stick.y;
        uint32_t b = 0, touch = 0;
        if (GetBool(app, app.primary_click, h)) b |= S2Q_BTN_A;
        if (GetBool(app, app.secondary_click, h)) b |= S2Q_BTN_B;
        if (h == kLeft && GetBool(app, app.menu_click, h)) b |= S2Q_BTN_MENU;
        if (GetBool(app, app.stick_click, h)) b |= S2Q_BTN_THUMBSTICK;
        if (hand.trigger > kButtonThreshold) b |= S2Q_BTN_TRIGGER;
        if (hand.squeeze > kButtonThreshold) b |= S2Q_BTN_SQUEEZE;
        if (GetBool(app, app.primary_touch, h)) touch |= S2Q_TOUCH_A;
        if (GetBool(app, app.secondary_touch, h)) touch |= S2Q_TOUCH_B;
        if (GetBool(app, app.trigger_touch, h)) touch |= S2Q_TOUCH_TRIGGER;
        if (GetBool(app, app.stick_touch, h)) touch |= S2Q_TOUCH_THUMBSTICK;
        if (GetBool(app, app.thumbrest_touch, h)) touch |= S2Q_TOUCH_THUMBREST;
        hand.buttons = b;
        hand.touches = touch;
    }
    app.bridge.PublishTracking(tr);
}

void PlayHaptics(App &app) {
    s2q_haptic h;
    while (app.bridge.PopHaptic(&h)) {
        XrHapticVibration v{XR_TYPE_HAPTIC_VIBRATION};
        v.duration = h.duration_s > 0 ? static_cast<XrDuration>(h.duration_s * 1e9) : XR_MIN_HAPTIC_DURATION;
        v.frequency = h.frequency_hz > 0 ? h.frequency_hz : XR_FREQUENCY_UNSPECIFIED;
        v.amplitude = std::min(1.0f, std::max(0.0f, h.amplitude));
        XrHapticActionInfo info{XR_TYPE_HAPTIC_ACTION_INFO};
        info.action = app.haptic;
        info.subactionPath = app.hand_path[h.hand == S2Q_HAND_LEFT ? kLeft : kRight];
        xrApplyHapticFeedback(app.session, &info, reinterpret_cast<XrHapticBaseHeader *>(&v));
    }
}

// True if the display changed enough to tell SteamVR. The runtime's eye poses
// jitter by a fraction of a millimetre (the Quest 3 reports IPD 63.7, 63.8,
// 63.7 mm within seconds), and every update is pushed on to SteamVR (eye
// transforms, projection, render size): changes smaller than these are
// ignored. They add up against the last display sent, so drift still goes out.
bool DisplayChanged(const s2q_display &a, const s2q_display &b) {
    constexpr float kMetres = 0.5e-3f, kRadians = 2.0e-3f;
    auto near = [](float x, float y, float tolerance) { return std::fabs(x - y) < tolerance; };
    if (a.eye_width != b.eye_width || a.eye_height != b.eye_height) return true;
    if (std::fabs(a.refresh_hz - b.refresh_hz) > 0.5f || !near(a.ipd_m, b.ipd_m, kMetres)) return true;
    for (int e = 0; e < 2; e++) {
        for (int i = 0; i < 4; i++)
            if (!near(a.fov[e][i], b.fov[e][i], kRadians) ||
                !near(a.eye_pose[e].orientation[i], b.eye_pose[e].orientation[i], kRadians))
                return true;
        for (int i = 0; i < 3; i++)
            if (!near(a.eye_pose[e].position[i], b.eye_pose[e].position[i], kMetres)) return true;
    }
    return false;
}

// Updates the bridge's display description from what the runtime reports.
void UpdateDisplay(App &app, const XrView views_in_head[2]) {
    s2q_display d = app.display;
    for (int e = 0; e < 2; e++) {
        d.fov[e][0] = views_in_head[e].fov.angleLeft;
        d.fov[e][1] = views_in_head[e].fov.angleRight;
        d.fov[e][2] = views_in_head[e].fov.angleUp;
        d.fov[e][3] = views_in_head[e].fov.angleDown;
        FromXr(views_in_head[e].pose, XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT,
               nullptr, &d.eye_pose[e]);
    }
    const XrVector3f &l = views_in_head[0].pose.position, &r = views_in_head[1].pose.position;
    d.ipd_m = std::sqrt((r.x - l.x) * (r.x - l.x) + (r.y - l.y) * (r.y - l.y) + (r.z - l.z) * (r.z - l.z));
    d.refresh_hz = CurrentRefreshRate(app);
    if (DisplayChanged(d, app.display)) {
        app.display = d;
        app.bridge.UpdateDisplay(d);
        LOGI("display: IPD %.1f mm, %.0f Hz", d.ipd_m * 1000.0f, d.refresh_hz);
    }
    app.display_located = true;
}

// SteamVR's frames over the period that just ended, in the log, and a
// shorter line for the panel.
void LogFrameStats(App &app, int64_t now) {
    const s2q::FrameStats::Period p = app.frame_stats.End(now);
    const bool recent = app.picture_ns && now - app.picture_ns < 2000000000LL;
    const std::string picture = recent ? s2q::Describe(app.picture) : "";
    char age[64] = "";
    if (p.age_ms >= 0) snprintf(age, sizeof age, "; poses %.0f ms old when shown", p.age_ms);
    LOGI("SteamVR frames: %u shown in %.1f s (%.1f a second), %u repeats%s; upload %.1f ms, at most %.1f ms%s%s",
         p.done, p.seconds, p.Rate(), p.missed, age, p.busy_ms, p.busy_max_ms, picture.empty() ? "" : "; picture: ",
         picture.c_str());
    char line[192];
    if (!p.done) {
        snprintf(line, sizeof line, "No new frame from SteamVR in the last %.0f s.", p.seconds);
    } else {
        snprintf(line, sizeof line, "SteamVR frames: %.0f a second%s%s%s.", p.Rate(), age,
                 picture.empty() ? "" : "; picture: ", picture.c_str());
    }
    app.frames_line = line;
}

// Copies the newest guest frame (or a plain colour before the first one)
// into the swapchain. Returns false if the swapchain was left untouched.
// `display_ns` is when this frame will be on the display.
bool UpdateSwapchain(App &app, const XrView views_in_stage[2], int64_t display_ns) {
    const int slot = app.bridge.AcquireLatestFrame();
    if (slot < 0 && app.have_image) {
        if (app.frames_shown) app.frame_stats.Note(MonotonicNs(), false);  // a repeat
        return false;  // keep showing the last frame
    }

    uint32_t index = 0;
    XrSwapchainImageAcquireInfo acq{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    if (XR_FAILED(xrAcquireSwapchainImage(app.swapchain, &acq, &index))) {
        app.bridge.ReleaseFrame(slot);
        return false;
    }
    XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wait.timeout = XR_INFINITE_DURATION;
    xrWaitSwapchainImage(app.swapchain, &wait);

    const GLint w = static_cast<GLint>(app.eye_w * 2), h = static_cast<GLint>(app.eye_h);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, app.draw_fbo);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, app.images[index].image, 0);
    if (slot >= 0) {
        const int64_t upload_from = MonotonicNs();
        s2q_frame_slot meta;
        memcpy(&meta, app.bridge.FrameSlot(slot), sizeof(meta));  // guest-writable: copy once
        glBindTexture(GL_TEXTURE_2D, app.staging_tex);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, static_cast<GLint>(app.bridge.frame_stride() / 4));
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, app.bridge.FrameData(slot));
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        const int64_t uploaded = MonotonicNs();
        // Once a second, a look at what the frame holds (the slot is ours
        // until it is released).
        if (uploaded - app.picture_ns >= 1000000000LL) {
            app.picture = s2q::SamplePicture(app.bridge.FrameData(slot), static_cast<uint32_t>(w),
                                             static_cast<uint32_t>(h), app.bridge.frame_stride());
            app.picture_ns = uploaded;
        }
        // Guest rows run top to bottom; GL textures bottom to top: flip.
        glBindFramebuffer(GL_READ_FRAMEBUFFER, app.read_fbo);
        glBlitFramebuffer(0, 0, w, h, 0, h, w, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
        // Pose the frame where SteamVR rendered it; the Quest compositor
        // reprojects it to the current head pose.
        const bool sane = SanePose(meta.head);
        if (!sane) LOGW("frame %llu has an invalid head pose", static_cast<unsigned long long>(meta.frame_index));
        for (int e = 0; e < 2; e++) {
            if (sane) app.shown_views[e] = Compose(ToXr(meta.head), ToXr(app.display.eye_pose[e]));
            else if (!app.have_image) app.shown_views[e] = views_in_stage[e].pose;
            app.shown_fov[e] = {app.display.fov[e][0], app.display.fov[e][1], app.display.fov[e][2],
                                app.display.fov[e][3]};
        }
        app.bridge.ReleaseFrame(slot);
        if (++app.frames_shown == 1) LOGI("first frame from the Steam Frame userland");
        app.last_frame_ns = uploaded;
        app.frame_stats.Note(uploaded, true, uploaded - upload_from, 0,
                             meta.pose_time_ns > 0 ? display_ns - meta.pose_time_ns : s2q::FrameStats::kNoAge);
    } else {
        // Nothing from SteamVR yet: a dark backdrop placed with the current views.
        glViewport(0, 0, w, h);
        glClearColor(0.04f, 0.05f, 0.08f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        for (int e = 0; e < 2; e++) {
            app.shown_views[e] = views_in_stage[e].pose;
            app.shown_fov[e] = views_in_stage[e].fov;
        }
    }
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);

    XrSwapchainImageReleaseInfo rel{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    xrReleaseSwapchainImage(app.swapchain, &rel);
    app.have_image = true;
    return true;
}

// Holding both thumbsticks down for a moment shows or hides the status panel
// over SteamVR's frames, so the session log can still be read once they
// arrive. (Before the first frame the panel always shows.)
void TogglePanelOnChord(App &app) {
    const bool held = GetBool(app, app.stick_click, kLeft) && GetBool(app, app.stick_click, kRight);
    if (!held) {
        app.chord_since_ns = 0;
        app.chord_handled = false;
        return;
    }
    const int64_t now = MonotonicNs();
    if (!app.chord_since_ns) app.chord_since_ns = now;
    if (!app.chord_handled && now - app.chord_since_ns >= kPanelChordNs) {
        app.chord_handled = true;
        app.panel_forced = !app.panel_forced;
        app.panel_drawn_ns = 0;  // redraw it now
        LOGI("status panel %s", app.panel_forced ? "shown" : "hidden");
    }
}

void RenderFrame(App &app) {
    XrFrameWaitInfo wi{XR_TYPE_FRAME_WAIT_INFO};
    XrFrameState fs{XR_TYPE_FRAME_STATE};
    if (XR_FAILED(xrWaitFrame(app.session, &wi, &fs))) return;
    XrFrameBeginInfo bi{XR_TYPE_FRAME_BEGIN_INFO};
    if (XR_FAILED(xrBeginFrame(app.session, &bi))) return;

    const bool focused = app.state == XR_SESSION_STATE_FOCUSED;
    if (focused) {
        XrActiveActionSet active{app.action_set, XR_NULL_PATH};
        XrActionsSyncInfo sync{XR_TYPE_ACTIONS_SYNC_INFO};
        sync.countActiveActionSets = 1;
        sync.activeActionSets = &active;
        xrSyncActions(app.session, &sync);
    }
    PublishTracking(app, fs.predictedDisplayTime, focused);
    PlayHaptics(app);
    if (focused) TogglePanelOnChord(app);

    XrCompositionLayerProjection layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    XrCompositionLayerProjectionView pviews[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                                  {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
    XrCompositionLayerQuad panel{XR_TYPE_COMPOSITION_LAYER_QUAD};
    const XrCompositionLayerBaseHeader *layers[2] = {};
    uint32_t layer_count = 0;

    if (fs.shouldRender) {
        XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
        XrViewState vs{XR_TYPE_VIEW_STATE};
        XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
        li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        li.displayTime = fs.predictedDisplayTime;
        uint32_t n = 0;
        // Eye poses relative to the head: what SteamVR needs for its HMD.
        li.space = app.view;
        if (XR_SUCCEEDED(xrLocateViews(app.session, &li, &vs, 2, &n, views)) && n == 2 &&
            (vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT)) {
            UpdateDisplay(app, views);
        }
        // And in the tracking space, for the backdrop.
        li.space = app.stage;
        views[0] = views[1] = {XR_TYPE_VIEW};
        bool located = XR_SUCCEEDED(xrLocateViews(app.session, &li, &vs, 2, &n, views)) && n == 2 &&
                       (vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT);
        if (located || app.have_image) {
            UpdateSwapchain(app, views, XrTimeToMonotonicNs(app, fs.predictedDisplayTime));
        }
        const int64_t now = MonotonicNs();
        if (app.frame_stats.Due(now)) LogFrameStats(app, now);
        // Until SteamVR's first frame, the status panel in place of the
        // backdrop; after it, over SteamVR's frames when asked for, or when
        // they stopped coming.
        const bool want_panel = app.frames_shown == 0 || app.panel_forced || FramesStalled(app, now);
        if (want_panel) UpdatePanel(app);
        const bool show_panel = want_panel && app.panel_ready;
        if (app.have_image && !(show_panel && app.frames_shown == 0)) {
            for (int e = 0; e < 2; e++) {
                pviews[e].pose = app.shown_views[e];
                pviews[e].fov = app.shown_fov[e];
                pviews[e].subImage.swapchain = app.swapchain;
                pviews[e].subImage.imageRect.offset = {static_cast<int32_t>(e * app.eye_w), 0};
                pviews[e].subImage.imageRect.extent = {static_cast<int32_t>(app.eye_w),
                                                       static_cast<int32_t>(app.eye_h)};
                pviews[e].subImage.imageArrayIndex = 0;
            }
            layer.space = app.stage;
            layer.viewCount = 2;
            layer.views = pviews;
            layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader *>(&layer);
        }
        if (show_panel) {
            panel.space = app.view;  // head-locked, so it is always in view
            panel.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            panel.subImage.swapchain = app.panel_swapchain;
            panel.subImage.imageRect.offset = {0, 0};
            panel.subImage.imageRect.extent = {kPanelW, kPanelH};
            panel.subImage.imageArrayIndex = 0;
            panel.pose.orientation.w = 1.0f;
            panel.pose.position = {0.0f, 0.0f, -kPanelDistanceM};
            panel.size = {kPanelWidthM, kPanelWidthM * kPanelH / kPanelW};
            layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader *>(&panel);
        }
    }

    XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO};
    ei.displayTime = fs.predictedDisplayTime;
    ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    ei.layerCount = layer_count;
    ei.layers = layers;
    xrEndFrame(app.session, &ei);
}

// ---------------------------------------------------------------------------
// Events

void PollXrEvents(App &app) {
    XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
    while (xrPollEvent(app.instance, &ev) == XR_SUCCESS) {
        switch (ev.type) {
        case XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED: {
            const auto &e = *reinterpret_cast<XrEventDataSessionStateChanged *>(&ev);
            app.state = e.state;
            LOGI("session state %d", (int)e.state);
            if (e.state == XR_SESSION_STATE_READY) {
                XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
                bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                if (XR_SUCCEEDED(xrBeginSession(app.session, &bi))) {
                    app.session_running = true;
                    ChooseRefreshRate(app);
                }
            } else if (e.state == XR_SESSION_STATE_STOPPING) {
                xrEndSession(app.session);
                app.session_running = false;
            } else if (e.state == XR_SESSION_STATE_EXITING || e.state == XR_SESSION_STATE_LOSS_PENDING) {
                app.exit_requested = true;
            }
            uint32_t host = S2Q_HOST_IDLE;
            if (e.state == XR_SESSION_STATE_FOCUSED) host = S2Q_HOST_FOCUSED;
            else if (e.state == XR_SESSION_STATE_VISIBLE || e.state == XR_SESSION_STATE_SYNCHRONIZED) host = S2Q_HOST_RUNNING;
            else if (e.state == XR_SESSION_STATE_STOPPING || e.state == XR_SESSION_STATE_EXITING) host = S2Q_HOST_STOPPING;
            app.bridge.SetHostState(host);
            break;
        }
        case XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING:
            app.exit_requested = true;
            break;
        default:
            break;
        }
        ev = {XR_TYPE_EVENT_DATA_BUFFER};
    }
}

void HandleCmd(android_app *android, int32_t cmd) {
    auto *app = static_cast<App *>(android->userData);
    switch (cmd) {
    case APP_CMD_RESUME: app->resumed = true; break;
    case APP_CMD_PAUSE: app->resumed = false; break;
    case APP_CMD_DESTROY: app->exit_requested = true; break;
    default: break;
    }
}

void Shutdown(App &app) {
    app.bridge.SetHostState(S2Q_HOST_STOPPING);
    app.bridge.Stop();
    if (app.staging_tex) glDeleteTextures(1, &app.staging_tex);
    if (app.draw_fbo) glDeleteFramebuffers(1, &app.draw_fbo);
    if (app.read_fbo) glDeleteFramebuffers(1, &app.read_fbo);
    if (app.swapchain) xrDestroySwapchain(app.swapchain);
    if (app.panel_swapchain) xrDestroySwapchain(app.panel_swapchain);
    for (int h = 0; h < 2; h++) {
        if (app.grip_space[h]) xrDestroySpace(app.grip_space[h]);
        if (app.aim_space[h]) xrDestroySpace(app.aim_space[h]);
    }
    if (app.action_set) xrDestroyActionSet(app.action_set);
    if (app.view) xrDestroySpace(app.view);
    if (app.stage) xrDestroySpace(app.stage);
    if (app.session) xrDestroySession(app.session);
    if (app.instance) xrDestroyInstance(app.instance);
    if (app.egl_display != EGL_NO_DISPLAY) {
        eglMakeCurrent(app.egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (app.egl_surface != EGL_NO_SURFACE) eglDestroySurface(app.egl_display, app.egl_surface);
        if (app.egl_context != EGL_NO_CONTEXT) eglDestroyContext(app.egl_display, app.egl_context);
        eglTerminate(app.egl_display);
    }
    if (app.jni) {
        // A thread attached to the JVM must detach before it ends.
        if (app.panel_buffer) app.jni->DeleteGlobalRef(app.panel_buffer);
        app.android->activity->vm->DetachCurrentThread();
        app.jni = nullptr;
    }
}

}  // namespace

void android_main(android_app *android) {
    App app;
    app.android = android;
    android->userData = &app;
    android->onAppCmd = HandleCmd;

    bool ok = InitLoader(app) && CreateInstance(app) && InitEgl(app) && CreateSession(app) &&
              CreateActions(app) && CreateSwapchain(app) && StartBridge(app);
    if (!ok) {
        LOGE("startup failed; closing the immersive view");
        ANativeActivity_finish(android->activity);
    } else if (!CreatePanel(app)) {
        LOGW("status panel unavailable; showing a plain backdrop until SteamVR's first frame");
    }

    while (!android->destroyRequested) {
        // Block for Android events only while there is no session to drive.
        const int timeout = (ok && (app.session_running || app.resumed)) ? 0 : 250;
        int events = 0;
        android_poll_source *source = nullptr;
        while (ALooper_pollOnce(timeout, nullptr, &events, reinterpret_cast<void **>(&source)) >= 0) {
            if (source) source->process(android, source);
            if (android->destroyRequested || timeout != 0) break;
        }
        if (!ok) continue;
        PollXrEvents(app);
        if (app.exit_requested) {
            ANativeActivity_finish(android->activity);
            ok = false;
            continue;
        }
        if (app.session_running) RenderFrame(app);
    }
    Shutdown(app);
}
