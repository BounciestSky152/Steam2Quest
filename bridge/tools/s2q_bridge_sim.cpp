// s2q-bridge-sim: stands in for the Quest app on a Linux desktop.
//
// It serves the bridge socket and publishes synthetic head and controller
// motion, so the SteamVR driver (or a compositor capture layer) can be
// developed without a headset:
//
//   s2q-bridge-sim --socket /tmp/s2q.sock &
//   S2Q_BRIDGE_SOCKET=/tmp/s2q.sock ~/.steam/steam/steamapps/common/SteamVR/bin/vrstartup.sh
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include <signal.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include "s2q/bridge_client.hpp"
#include "s2q/bridge_server.hpp"

namespace {

std::atomic<bool> g_stop{false};

void OnSignal(int) { g_stop = true; }

void Usage() {
    fprintf(stderr,
            "usage: s2q-bridge-sim [--socket PATH|@NAME] [--rate HZ] [--eye WxH] [--still]\n"
            "                      [--dump-frames DIR] [--seconds N]\n"
            "  --socket       where to listen (default: $S2Q_BRIDGE_SOCKET or %s)\n"
            "  --rate         tracking rate in Hz (default 90)\n"
            "  --eye          per-eye render size (default 1680x1760)\n"
            "  --still        keep the head and hands still\n"
            "  --dump-frames  write received frames to DIR as PPM files\n"
            "  --seconds      exit after N seconds\n",
            S2Q_BRIDGE_DEFAULT_SOCKET);
}

void SetAxisAngle(float q[4], float ax, float ay, float az, float angle) {
    float s = std::sin(angle / 2);
    q[0] = ax * s;
    q[1] = ay * s;
    q[2] = az * s;
    q[3] = std::cos(angle / 2);
}

constexpr uint32_t kTracked = S2Q_POSE_ORIENTATION_VALID | S2Q_POSE_POSITION_VALID |
                              S2Q_POSE_ORIENTATION_TRACKED | S2Q_POSE_POSITION_TRACKED |
                              S2Q_POSE_LINEAR_VELOCITY_VALID | S2Q_POSE_ANGULAR_VELOCITY_VALID;

void Synthesize(s2q_tracking *t, double sec, bool still) {
    const double k = still ? 0.0 : 1.0;
    // Head: standing at 1.7 m, looking left and right.
    float yaw = static_cast<float>(k * 0.5 * std::sin(sec * 0.8));
    SetAxisAngle(t->head.orientation, 0, 1, 0, yaw);
    t->head.position[0] = 0;
    t->head.position[1] = 1.7f;
    t->head.position[2] = 0;
    t->head.angular_velocity[1] = static_cast<float>(k * 0.5 * 0.8 * std::cos(sec * 0.8));
    t->head.flags = kTracked;
    t->user_present = 1;

    for (int h = 0; h < 2; h++) {
        s2q_hand &hand = t->hands[h];
        const float side = h == S2Q_HAND_LEFT ? -1.0f : 1.0f;
        const double phase = sec * 1.5 + h * M_PI;
        hand.active = 1;
        SetAxisAngle(hand.grip.orientation, 1, 0, 0, -0.6f);
        hand.grip.position[0] = side * 0.2f + static_cast<float>(k * 0.05 * std::cos(phase));
        hand.grip.position[1] = 1.2f + static_cast<float>(k * 0.05 * std::sin(phase));
        hand.grip.position[2] = -0.35f;
        hand.grip.linear_velocity[0] = static_cast<float>(-k * 0.075 * std::sin(phase));
        hand.grip.linear_velocity[1] = static_cast<float>(k * 0.075 * std::cos(phase));
        hand.grip.flags = kTracked;
        hand.aim = hand.grip;
        // Squeeze the trigger slowly; tap A/X every two seconds.
        hand.trigger = static_cast<float>(k * 0.5 * (1 + std::sin(sec * 2 + h)));
        hand.squeeze = 0;
        hand.buttons = (hand.trigger > 0.8f ? S2Q_BTN_TRIGGER : 0) |
                       ((static_cast<int>(sec) % 2 == 0 && !still) ? S2Q_BTN_A : 0);
        hand.touches = S2Q_TOUCH_THUMBREST | (hand.trigger > 0.05f ? S2Q_TOUCH_TRIGGER : 0);
        hand.battery = 0.8f;
    }
}

bool WritePpm(const std::string &path, const uint8_t *data, uint32_t w, uint32_t h,
              uint32_t stride) {
    FILE *f = fopen(path.c_str(), "wb");
    if (!f) return false;
    fprintf(f, "P6\n%u %u\n255\n", w, h);
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *row = data + static_cast<size_t>(y) * stride;
        for (uint32_t x = 0; x < w; x++) fwrite(row + x * 4, 1, 3, f);
    }
    return fclose(f) == 0;
}

}  // namespace

int main(int argc, char **argv) {
    s2q::ServerConfig cfg;
    cfg.socket_path = s2q::DefaultSocketPath();
    double rate = 90.0;
    double seconds = 0;
    bool still = false;
    std::string dump_dir;
    unsigned eye_w = 1680, eye_h = 1760;

    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto next = [&]() -> const char * {
            if (i + 1 >= argc) {
                Usage();
                exit(2);
            }
            return argv[++i];
        };
        if (a == "--socket") cfg.socket_path = next();
        else if (a == "--rate") rate = atof(next());
        else if (a == "--seconds") seconds = atof(next());
        else if (a == "--still") still = true;
        else if (a == "--dump-frames") dump_dir = next();
        else if (a == "--eye") {
            if (sscanf(next(), "%ux%u", &eye_w, &eye_h) != 2) {
                Usage();
                return 2;
            }
        } else {
            Usage();
            return a == "-h" || a == "--help" ? 0 : 2;
        }
    }
    if (rate <= 0 || rate > 2000 || eye_w == 0 || eye_h == 0 || eye_w > 8192 || eye_h > 8192) {
        fprintf(stderr, "s2q-bridge-sim: bad --rate or --eye\n");
        return 2;
    }

    // A Quest 3-like display.
    s2q_display &d = cfg.display;
    d.eye_width = eye_w;
    d.eye_height = eye_h;
    d.refresh_hz = static_cast<float>(rate);
    d.ipd_m = 0.063f;
    const float fl[4] = {-0.942f, 0.698f, 0.768f, -0.890f};
    const float fr[4] = {-0.698f, 0.942f, 0.768f, -0.890f};
    memcpy(d.fov[0], fl, sizeof(fl));
    memcpy(d.fov[1], fr, sizeof(fr));
    for (int e = 0; e < 2; e++) {
        d.eye_pose[e].orientation[3] = 1;
        d.eye_pose[e].position[0] = (e ? 0.5f : -0.5f) * d.ipd_m;
        d.eye_pose[e].flags = S2Q_POSE_ORIENTATION_VALID | S2Q_POSE_POSITION_VALID;
    }
    d.seconds_vsync_to_photons = 0.011f;

    s2q::BridgeServer server;
    server.on_log = [](const std::string &m) { fprintf(stderr, "sim: %s\n", m.c_str()); };
    server.on_client_connected = [](const s2q::ClientInfo &c) {
        const char *role = c.role == S2Q_ROLE_DRIVER       ? "driver"
                           : c.role == S2Q_ROLE_COMPOSITOR ? "compositor"
                                                           : "tool";
        fprintf(stderr, "sim: %s connected (pid %lld)\n", role, static_cast<long long>(c.pid));
    };
    server.on_client_disconnected = [](const s2q::ClientInfo &c) {
        fprintf(stderr, "sim: client pid %lld disconnected\n", static_cast<long long>(c.pid));
    };

    std::string err;
    if (!server.Start(cfg, &err)) {
        fprintf(stderr, "s2q-bridge-sim: %s\n", err.c_str());
        return 1;
    }
    signal(SIGINT, OnSignal);
    signal(SIGTERM, OnSignal);
    server.SetHostState(S2Q_HOST_FOCUSED);

    const auto period = std::chrono::nanoseconds(static_cast<int64_t>(1e9 / rate));
    const int64_t start = s2q::NowNs();
    auto next_tick = std::chrono::steady_clock::now();
    uint64_t frames = 0;
    while (!g_stop) {
        const int64_t now = s2q::NowNs();
        const double sec = static_cast<double>(now - start) / 1e9;
        if (seconds > 0 && sec >= seconds) break;

        s2q_tracking t{};
        t.sample_time_ns = now;
        t.pose_time_ns = now;
        Synthesize(&t, sec, still);
        server.PublishTracking(t);

        s2q_haptic h;
        while (server.PopHaptic(&h)) {
            printf("haptic: %s hand, %.3f s, %.0f Hz, amplitude %.2f\n",
                   h.hand == S2Q_HAND_LEFT ? "left" : "right", h.duration_s, h.frequency_hz,
                   h.amplitude);
            fflush(stdout);
        }
        int slot = server.AcquireLatestFrame();
        if (slot >= 0) {
            frames++;
            const s2q_frame_slot *s = server.FrameSlot(slot);
            if (!dump_dir.empty() && frames % static_cast<uint64_t>(rate) == 1) {
                std::string path = dump_dir + "/frame-" + std::to_string(s->frame_index) + ".ppm";
                if (!WritePpm(path, server.FrameData(slot), server.frame_width(),
                              server.frame_height(), server.frame_stride())) {
                    fprintf(stderr, "sim: could not write %s\n", path.c_str());
                }
            }
            server.ReleaseFrame(slot);
        }

        next_tick += period;
        std::this_thread::sleep_until(next_tick);
    }
    fprintf(stderr, "sim: stopping after %llu frames received\n",
            static_cast<unsigned long long>(frames));
    server.SetHostState(S2Q_HOST_STOPPING);
    server.Stop();
    return 0;
}
