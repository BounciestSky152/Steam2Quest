// SPDX-License-Identifier: GPL-3.0-or-later
#include <poll.h>

#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>

#include "devices.h"

namespace s2q {

namespace {
// Without a tracking update for this long, poses are reported as invalid
// (the headset is asleep, or the app is in the background).
constexpr int64_t kStaleTrackingNs = 500 * 1000 * 1000;
}  // namespace

void DriverLog(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 2, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    size_t len = strnlen(buf, sizeof(buf) - 2);
    buf[len] = '\n';
    buf[len + 1] = '\0';
    if (vr::VRDriverLog()) {
        vr::VRDriverLog()->Log(buf);
    } else {
        fputs(buf, stderr);
    }
}

vr::EVRInitError DeviceProvider::Init(vr::IVRDriverContext *context) {
    VR_INIT_SERVER_DRIVER_CONTEXT(context);

    char path[256] = {};
    vr::EVRSettingsError err = vr::VRSettingsError_None;
    vr::VRSettings()->GetString(kSettingsSection, "socketPath", path, sizeof(path), &err);
    socket_path_ = (err == vr::VRSettingsError_None && path[0]) ? path : DefaultSocketPath();
    DriverLog("Steam2Quest driver starting; bridge socket %s", socket_path_.c_str());

    // The app starts SteamVR only after its bridge is up, so the real display
    // description is normally available right away.
    s2q_display display = DefaultDisplay();
    std::string error;
    if (client_.Connect(socket_path_, S2Q_ROLE_DRIVER, &error, 2000)) {
        connected_ = true;
        s2q_display d;
        if (client_.ReadDisplay(&d) && d.eye_width && d.eye_height && d.refresh_hz > 0) display = d;
        DriverLog("connected to the Steam2Quest app");
    } else {
        DriverLog("Steam2Quest app not reachable yet (%s); using default display settings",
                  error.c_str());
    }

    hmd_ = std::make_unique<HmdDevice>(display);
    if (!vr::VRServerDriverHost()->TrackedDeviceAdded("S2Q-HMD", vr::TrackedDeviceClass_HMD,
                                                      hmd_.get())) {
        DriverLog("SteamVR refused the HMD device");
        return vr::VRInitError_Driver_Failed;
    }
    for (uint32_t hand = 0; hand < 2; hand++) {
        controllers_[hand] = std::make_unique<ControllerDevice>(hand);
        vr::VRServerDriverHost()->TrackedDeviceAdded(controllers_[hand]->serial(),
                                                     vr::TrackedDeviceClass_Controller,
                                                     controllers_[hand].get());
    }

    running_ = true;
    bridge_thread_ = std::thread(&DeviceProvider::BridgeThread, this);
    return vr::VRInitError_None;
}

void DeviceProvider::Cleanup() {
    running_ = false;
    if (bridge_thread_.joinable()) bridge_thread_.join();
    {
        std::lock_guard<std::mutex> lock(client_mutex_);
        client_.Close();
        connected_ = false;
    }
    hmd_.reset();
    controllers_[0].reset();
    controllers_[1].reset();
    VR_CLEANUP_SERVER_DRIVER_CONTEXT();
}

void DeviceProvider::BridgeThread() {
    bool logged_waiting = false;
    bool stale_reported = false;
    int64_t last_tracking_ns = NowNs();

    auto report_lost = [this]() {
        if (hmd_) hmd_->SetDisconnected();
        for (auto &c : controllers_)
            if (c) c->SetDisconnected();
    };

    while (running_) {
        if (!connected_) {
            std::string error;
            bool ok;
            {
                std::lock_guard<std::mutex> lock(client_mutex_);
                ok = client_.Connect(socket_path_, S2Q_ROLE_DRIVER, &error, 1000);
                connected_ = ok;
            }
            if (!ok) {
                if (!logged_waiting) {
                    DriverLog("waiting for the Steam2Quest app (%s)", error.c_str());
                    logged_waiting = true;
                }
                for (int i = 0; i < 10 && running_; i++)
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                continue;
            }
            logged_waiting = false;
            DriverLog("connected to the Steam2Quest app");
            s2q_display d;
            if (client_.ReadDisplay(&d)) hmd_->SetDisplay(d);
            last_tracking_ns = NowNs();
        }

        // Only this thread connects or closes client_, so its fd and mapping
        // stay valid here without the lock; the lock only keeps RunFrame's
        // PushHaptic() away while messages are read (Wait may close).
        pollfd pfd{client_.fd(), POLLIN, 0};
        int pr = poll(&pfd, 1, 100);
        if (!running_) break;

        bool tracking = false, display = false;
        if (pr > 0) {
            std::lock_guard<std::mutex> lock(client_mutex_);
            s2q_msg msg;
            int r;
            while ((r = client_.Wait(0, &msg)) > 0) {
                if (r == S2Q_MSG_TRACKING) tracking = true;
                if (r == S2Q_MSG_DISPLAY) display = true;
            }
            if (r < 0) connected_ = false;
        }
        if (!connected_) {
            DriverLog("lost the Steam2Quest app");
            report_lost();
            continue;
        }
        if (display) {
            s2q_display d;
            if (client_.ReadDisplay(&d)) hmd_->SetDisplay(d);
        }
        const int64_t now = NowNs();
        if (tracking) {
            s2q_tracking t;
            if (client_.ReadTracking(&t)) {
                last_tracking_ns = now;
                stale_reported = false;
                hmd_->Update(t, true, now);
                for (uint32_t hand = 0; hand < 2; hand++)
                    controllers_[hand]->Update(t.hands[hand], true, t.pose_time_ns, now);
            }
        } else if (!stale_reported && now - last_tracking_ns > kStaleTrackingNs) {
            stale_reported = true;
            report_lost();
        }
    }
}

void DeviceProvider::RunFrame() {
    vr::VREvent_t ev;
    while (vr::VRServerDriverHost()->PollNextEvent(&ev, sizeof(ev))) {
        if (ev.eventType != vr::VREvent_Input_HapticVibration) continue;
        // VREvent_t is packed to 4 bytes on Linux, so the 8-byte-aligned
        // payload must be copied out rather than referenced in place.
        vr::VREvent_HapticVibration_t h;
        memcpy(&h, reinterpret_cast<const unsigned char *>(&ev) + offsetof(vr::VREvent_t, data),
               sizeof(h));
        for (auto &c : controllers_) {
            if (!c || c->haptic_component() != h.componentHandle) continue;
            s2q_haptic hap{c->hand(), h.fDurationSeconds, h.fFrequency, h.fAmplitude};
            std::lock_guard<std::mutex> lock(client_mutex_);
            if (connected_) client_.PushHaptic(hap);
        }
    }
}

}  // namespace s2q
