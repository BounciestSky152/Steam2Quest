// s2q-bridge-probe: checks, from inside the guest, that the Quest app's bridge
// is reachable and alive. Connects as a diagnostics client, maps the shared
// memory, waits for fresh tracking and prints what it sees.
//
// With --picture it then shows the test picture (test_picture.hpp) on the
// headset in place of SteamVR's frames, for SECONDS (0: until stopped). It
// waits for tracking as long as it takes, since the picture is posed where
// the head is when it starts.
//
//   s2q-bridge-probe [--socket PATH] [--timeout SECONDS] [--picture SECONDS]
//
// Exit status: 0 if fresh tracking arrived (with --picture: and the picture
// was sent to the end), 1 if not, 2 if it couldn't connect.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include <time.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "s2q/bridge_client.hpp"
#include "test_picture.hpp"

namespace {

constexpr int64_t kSecond = 1000000000LL;

// Fresh tracking, or false if none came by `deadline` or the app went away
// (`*closed` then says which).
bool WaitForTracking(s2q::BridgeClient &client, uint32_t start_seq, int64_t deadline, s2q_tracking *out,
                     bool *closed) {
    *closed = false;
    while (s2q::NowNs() < deadline) {
        if (client.Wait(100) < 0) {
            *closed = true;
            return false;
        }
        uint32_t seq = 0;
        if (client.ReadTracking(out, &seq) && seq != start_seq && out->sample_time_ns > 0) return true;
    }
    return false;
}

void SleepUntil(int64_t t) {
    timespec ts{static_cast<time_t>(t / kSecond), static_cast<long>(t % kSecond)};
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) != 0) {
    }
}

// Sends the test picture about 30 times a second for `seconds` (0: until
// stopped). It is posed where the head was at `start`, so it stays put in the
// room. Its pose times are the newest tracking's, so the app's "poses ... old"
// is the latency of the way from the guest to the display.
int SendPicture(s2q::BridgeClient &client, double seconds, const s2q_tracking &start) {
    constexpr int64_t kPeriod = kSecond / 30;
    const int64_t begin = s2q::NowNs();
    const int64_t end = seconds > 0 ? begin + static_cast<int64_t>(seconds * 1e9) : INT64_MAX;
    std::vector<uint8_t> picture;
    uint32_t w = 0, h = 0, stride = 0;
    uint64_t n = 0;
    int64_t next = begin, report = begin + 10 * kSecond;
    printf("probe: showing the test picture%s\n", seconds > 0 ? "" : " until stopped");
    fflush(stdout);
    while (s2q::NowNs() < end) {
        // Messages from the app (haptics and such) are not for this tool.
        for (int r; (r = client.Wait(0)) != 0;) {
            if (r < 0) {
                printf("probe: the app closed the bridge after %llu frames\n", static_cast<unsigned long long>(n));
                return 1;
            }
        }
        const int slot = client.BeginFrame();
        if (slot >= 0) {
            const s2q_frame_slot *meta = client.FrameSlot(slot);
            if (meta->width != w || meta->height != h || meta->stride != stride) {
                w = meta->width;
                h = meta->height;
                stride = meta->stride;
                if (!w || !h || stride < w * 4 || meta->data_size < static_cast<uint64_t>(stride) * h) {
                    printf("probe: the app's frames are %ux%u, %u bytes a row: can't draw on them\n", w, h, stride);
                    return 1;
                }
                picture.assign(static_cast<size_t>(stride) * h, 0);
                s2q::test_picture::Draw(picture.data(), w, h, stride);
                printf("probe: test picture %ux%u\n", w, h);
            }
            uint8_t *data = client.FrameData(slot);
            memcpy(data, picture.data(), picture.size());
            s2q::test_picture::DrawCounter(data, w, h, stride, n + 1);
            s2q_tracking t{};
            const int64_t pose_time = client.ReadTracking(&t) && t.pose_time_ns > 0 ? t.pose_time_ns : s2q::NowNs();
            if (!client.SubmitFrame(slot, n + 1, start.head, pose_time)) {
                printf("probe: the app closed the bridge after %llu frames\n", static_cast<unsigned long long>(n));
                return 1;
            }
            if (++n == 1) printf("probe: test picture: first frame sent\n");
        }
        const int64_t now = s2q::NowNs();
        if (now >= report) {
            printf("probe: test picture: %llu frames sent\n", static_cast<unsigned long long>(n));
            report += 10 * kSecond;
        }
        fflush(stdout);
        next += kPeriod;
        if (next < now) next = now;  // fell behind: don't catch up in a burst
        SleepUntil(std::min(next, end));
    }
    printf("probe: test picture: %llu frames sent in all\n", static_cast<unsigned long long>(n));
    return 0;
}

}  // namespace

int main(int argc, char **argv) {
    std::string socket_path = s2q::DefaultSocketPath();
    double timeout_s = 5.0;
    double picture_s = -1;  // no picture
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--socket") && i + 1 < argc) {
            socket_path = argv[++i];
        } else if (!strcmp(argv[i], "--timeout") && i + 1 < argc) {
            timeout_s = atof(argv[++i]);
        } else if (!strcmp(argv[i], "--picture") && i + 1 < argc) {
            picture_s = atof(argv[++i]);
            if (picture_s < 0) picture_s = 0;
        } else {
            fprintf(stderr, "usage: %s [--socket PATH] [--timeout SECONDS] [--picture SECONDS]\n", argv[0]);
            return 2;
        }
    }

    s2q::BridgeClient client;
    std::string err;
    if (!client.Connect(socket_path, S2Q_ROLE_TOOL, &err, static_cast<int>(timeout_s * 1000))) {
        printf("probe: cannot connect to %s: %s\n", socket_path.c_str(), err.c_str());
        return 2;
    }
    const s2q_shared *sh = client.shared();
    printf("probe: connected to %s (protocol %u, %llu bytes shared, %u frame slots)\n", socket_path.c_str(),
           sh->version, static_cast<unsigned long long>(sh->total_size), sh->frame_slot_count);

    s2q_display d{};
    if (client.ReadDisplay(&d)) {
        printf("probe: display %ux%u per eye, %.1f Hz, IPD %.1f mm\n", d.eye_width, d.eye_height, d.refresh_hz,
               d.ipd_m * 1000.0f);
    }

    const uint32_t start_seq = client.TrackingSeq();
    s2q_tracking t{};
    bool closed = false;
    bool fresh = WaitForTracking(client, start_seq, s2q::NowNs() + static_cast<int64_t>(timeout_s * 1e9), &t, &closed);
    if (!fresh && !closed) {
        printf("probe: connected, but no fresh tracking within %.1f s (is the immersive view open?)\n", timeout_s);
        if (picture_s >= 0) {
            // The picture needs a head pose to stand in front of.
            printf("probe: waiting for tracking to show the test picture\n");
            fflush(stdout);
            fresh = WaitForTracking(client, start_seq, INT64_MAX, &t, &closed);
        }
    }
    if (closed) {
        printf("probe: the app closed the bridge\n");
        return 1;
    }
    if (!fresh) return 1;
    const double age_ms = (s2q::NowNs() - t.sample_time_ns) / 1e6;
    printf("probe: tracking ok (%.1f ms old): head at %.3f %.3f %.3f, controllers %s/%s, host state %u\n", age_ms,
           t.head.position[0], t.head.position[1], t.head.position[2], t.hands[0].active ? "on" : "off",
           t.hands[1].active ? "on" : "off", client.HostState());
    if (picture_s < 0) return 0;
    return SendPicture(client, picture_s, t);
}
