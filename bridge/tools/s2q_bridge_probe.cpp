// s2q-bridge-probe: checks, from inside the guest, that the Quest app's bridge
// is reachable and alive. Connects as a diagnostics client, maps the shared
// memory, waits for fresh tracking and prints what it sees.
//
//   s2q-bridge-probe [--socket PATH] [--timeout SECONDS]
//
// Exit status: 0 if fresh tracking arrived, 1 if not, 2 if it couldn't connect.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "s2q/bridge_client.hpp"

int main(int argc, char **argv) {
    std::string socket_path = s2q::DefaultSocketPath();
    double timeout_s = 5.0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--socket") && i + 1 < argc) {
            socket_path = argv[++i];
        } else if (!strcmp(argv[i], "--timeout") && i + 1 < argc) {
            timeout_s = atof(argv[++i]);
        } else {
            fprintf(stderr, "usage: %s [--socket PATH] [--timeout SECONDS]\n", argv[0]);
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
    const int64_t deadline = s2q::NowNs() + static_cast<int64_t>(timeout_s * 1e9);
    while (s2q::NowNs() < deadline) {
        int r = client.Wait(100);
        if (r < 0) {
            printf("probe: the app closed the bridge\n");
            return 1;
        }
        uint32_t seq = 0;
        s2q_tracking t{};
        if (client.ReadTracking(&t, &seq) && seq != start_seq && t.sample_time_ns > 0) {
            const double age_ms = (s2q::NowNs() - t.sample_time_ns) / 1e6;
            printf("probe: tracking ok (seq %u, %.1f ms old): head at %.3f %.3f %.3f, controllers %s/%s, "
                   "host state %u\n",
                   seq, age_ms, t.head.position[0], t.head.position[1], t.head.position[2],
                   t.hands[0].active ? "on" : "off", t.hands[1].active ? "on" : "off", client.HostState());
            return 0;
        }
    }
    printf("probe: connected, but no fresh tracking within %.1f s (is the immersive view open?)\n", timeout_s);
    return 1;
}
