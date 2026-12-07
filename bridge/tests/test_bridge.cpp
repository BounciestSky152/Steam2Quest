// Host <-> guest bridge tests: run the server and client in one process.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "s2q/bridge_client.hpp"
#include "s2q/bridge_server.hpp"

static int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            g_failures++;                                                        \
        }                                                                        \
    } while (0)

#define REQUIRE(cond)                                                            \
    do {                                                                         \
        if (!(cond)) {                                                           \
            fprintf(stderr, "%s:%d: REQUIRE failed: %s\n", __FILE__, __LINE__, #cond); \
            g_failures++;                                                        \
            return;                                                              \
        }                                                                        \
    } while (0)

using namespace s2q;

namespace {

std::string UniqueAbstractName(const char *tag) {
    return "@s2q-test-" + std::string(tag) + "-" + std::to_string(getpid());
}

s2q_display TestDisplay() {
    s2q_display d{};
    d.eye_width = 64;
    d.eye_height = 32;
    d.refresh_hz = 120.0f;
    d.ipd_m = 0.0655f;
    for (int e = 0; e < 2; e++) {
        d.fov[e][0] = -0.9f;
        d.fov[e][1] = 0.8f;
        d.fov[e][2] = 0.7f;
        d.fov[e][3] = -0.85f;
        d.eye_pose[e].orientation[3] = 1;
        d.eye_pose[e].position[0] = e ? 0.03275f : -0.03275f;
    }
    return d;
}

// Waits until pred() is true or a second passes.
template <typename F>
bool WaitFor(F pred) {
    for (int i = 0; i < 200; i++) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return pred();
}

struct Fixture {
    BridgeServer server;
    BridgeClient client;
    std::atomic<int> connected_roles{0};
    std::atomic<int> frames_ready{0};
    std::atomic<int> haptics{0};
    std::atomic<int> disconnects{0};

    bool Start(const std::string &path, uint32_t slots = 3) {
        server.on_client_connected = [this](const ClientInfo &c) { connected_roles += (int)c.role; };
        server.on_client_disconnected = [this](const ClientInfo &) { disconnects++; };
        server.on_frame_ready = [this](int, uint64_t) { frames_ready++; };
        server.on_haptic = [this]() { haptics++; };
        ServerConfig cfg;
        cfg.socket_path = path;
        cfg.display = TestDisplay();
        cfg.frame_slots = slots;
        std::string err;
        if (!server.Start(cfg, &err)) {
            fprintf(stderr, "server start failed: %s\n", err.c_str());
            return false;
        }
        if (!client.Connect(path, S2Q_ROLE_DRIVER, &err)) {
            fprintf(stderr, "client connect failed: %s\n", err.c_str());
            return false;
        }
        return WaitFor([this] { return connected_roles.load() == S2Q_ROLE_DRIVER; });
    }
};

void TestHandshakeAndDisplay() {
    Fixture f;
    REQUIRE(f.Start(UniqueAbstractName("hello")));
    CHECK(f.server.client_count() == 1);
    auto clients = f.server.clients();
    REQUIRE(clients.size() == 1);
    CHECK(clients[0].role == S2Q_ROLE_DRIVER);
    CHECK(clients[0].pid == getpid());

    s2q_display d{};
    REQUIRE(f.client.ReadDisplay(&d));
    s2q_display want = TestDisplay();
    CHECK(memcmp(&d, &want, sizeof(d)) == 0);
    CHECK(f.client.shared()->frame_slot_count == 3);
    CHECK(f.client.shared()->frames[0].width == 128);
    CHECK(f.client.shared()->frames[0].stride == 512);

    // Display updates arrive with a notification.
    want.refresh_hz = 72.0f;
    f.server.UpdateDisplay(want);
    s2q_msg msg{};
    CHECK(f.client.Wait(1000, &msg) == S2Q_MSG_DISPLAY);
    REQUIRE(f.client.ReadDisplay(&d));
    CHECK(d.refresh_hz == 72.0f);

    f.server.SetHostState(S2Q_HOST_FOCUSED);
    CHECK(f.client.Wait(1000, &msg) == S2Q_MSG_STATE);
    CHECK(msg.a == S2Q_HOST_FOCUSED);
    CHECK(f.client.HostState() == S2Q_HOST_FOCUSED);
}

void TestTracking() {
    Fixture f;
    REQUIRE(f.Start(UniqueAbstractName("track")));
    s2q_tracking t{};
    t.sample_time_ns = NowNs();
    t.pose_time_ns = t.sample_time_ns + 1000;
    t.head.orientation[3] = 1;
    t.head.position[1] = 1.7f;
    t.head.flags = S2Q_POSE_ORIENTATION_VALID | S2Q_POSE_POSITION_VALID;
    t.hands[1].active = 1;
    t.hands[1].trigger = 0.5f;
    t.hands[1].buttons = S2Q_BTN_A;
    f.server.PublishTracking(t);

    s2q_msg msg{};
    REQUIRE(f.client.Wait(1000, &msg) == S2Q_MSG_TRACKING);
    CHECK(msg.b == f.client.TrackingSeq());
    s2q_tracking got{};
    uint32_t seq = 0;
    REQUIRE(f.client.ReadTracking(&got, &seq));
    CHECK(seq == 2);
    CHECK(memcmp(&got, &t, sizeof(t)) == 0);
}

void TestHaptics() {
    Fixture f;
    REQUIRE(f.Start(UniqueAbstractName("haptic")));
    for (uint32_t i = 0; i < 3; i++) {
        CHECK(f.client.PushHaptic(s2q_haptic{i % 2, 0.1f * (float)i, 160.0f, 1.0f}));
    }
    CHECK(WaitFor([&] { return f.haptics.load() == 3; }));
    s2q_haptic h{};
    for (uint32_t i = 0; i < 3; i++) {
        REQUIRE(f.server.PopHaptic(&h));
        CHECK(h.hand == i % 2);
        CHECK(h.duration_s == 0.1f * (float)i);
    }
    CHECK(!f.server.PopHaptic(&h));

    // The ring holds S2Q_HAPTIC_RING_SIZE events; then the producer is refused.
    for (uint32_t i = 0; i < S2Q_HAPTIC_RING_SIZE; i++) CHECK(f.client.PushHaptic(s2q_haptic{0, 0, 0, 1}));
    CHECK(!f.client.PushHaptic(s2q_haptic{0, 0, 0, 1}));
    int popped = 0;
    while (f.server.PopHaptic(&h)) popped++;
    CHECK(popped == (int)S2Q_HAPTIC_RING_SIZE);

    // Events naming an invalid hand are dropped by the host.
    CHECK(f.client.PushHaptic(s2q_haptic{7, 0, 0, 1}));
    CHECK(f.client.PushHaptic(s2q_haptic{1, 0, 0, 1}));
    REQUIRE(f.server.PopHaptic(&h));
    CHECK(h.hand == 1);
}

void FillFrame(uint8_t *data, const s2q_frame_slot *slot, uint8_t value) {
    for (uint32_t y = 0; y < slot->height; y++) memset(data + (size_t)y * slot->stride, value, slot->width * 4);
}

void TestFrames() {
    Fixture f;
    REQUIRE(f.Start(UniqueAbstractName("frames")));
    s2q_pose head{};
    head.orientation[3] = 1;

    int slot = f.client.BeginFrame();
    REQUIRE(slot >= 0);
    FillFrame(f.client.FrameData(slot), f.client.FrameSlot(slot), 0xAB);
    REQUIRE(f.client.SubmitFrame(slot, 1, head, 42));
    CHECK(WaitFor([&] { return f.frames_ready.load() == 1; }));

    int got = f.server.AcquireLatestFrame();
    REQUIRE(got == slot);
    CHECK(f.server.FrameSlot(got)->frame_index == 1);
    CHECK(f.server.FrameSlot(got)->pose_time_ns == 42);
    const uint8_t *px = f.server.FrameData(got);
    CHECK(px[0] == 0xAB && px[f.server.frame_stride() * f.server.frame_height() - 1] == 0xAB);
    CHECK(f.server.AcquireLatestFrame() == -1);  // nothing newer
    f.server.ReleaseFrame(got);

    // Two frames queued: the host takes the newest and frees the older one.
    int a = f.client.BeginFrame();
    REQUIRE(a >= 0);
    REQUIRE(f.client.SubmitFrame(a, 2, head, 0));
    int b = f.client.BeginFrame();
    REQUIRE(b >= 0 && b != a);
    REQUIRE(f.client.SubmitFrame(b, 3, head, 0));
    got = f.server.AcquireLatestFrame();
    CHECK(got == b);
    CHECK(f.server.FrameSlot(a)->state == S2Q_FRAME_FREE);

    // While the host holds one frame, the producer can always find a slot,
    // overwriting the oldest unconsumed frame if it must.
    for (uint64_t i = 4; i < 20; i++) {
        int s = f.client.BeginFrame();
        REQUIRE(s >= 0);
        CHECK(s != got);
        REQUIRE(f.client.SubmitFrame(s, i, head, 0));
    }
    f.server.ReleaseFrame(got);
    got = f.server.AcquireLatestFrame();
    REQUIRE(got >= 0);
    CHECK(f.server.FrameSlot(got)->frame_index == 19);
}

void TestSeqlockUnderLoad() {
    Fixture f;
    REQUIRE(f.Start(UniqueAbstractName("seqlock"), 0));
    std::atomic<bool> stop{false};
    std::atomic<long> torn{0}, reads{0};

    std::thread writer([&] {
        s2q_tracking t{};
        for (int64_t i = 1; !stop; i++) {
            t.sample_time_ns = i;
            t.pose_time_ns = i;
            for (int k = 0; k < 4; k++) t.head.orientation[k] = (float)(i % 100000);
            t.hands[0].trigger = (float)(i % 100000);
            t.hands[1].thumbstick[1] = (float)(i % 100000);
            t.user_present = (uint32_t)i;
            f.server.PublishTracking(t);
        }
    });
    std::vector<std::thread> readers;
    BridgeClient &c = f.client;
    for (int r = 0; r < 2; r++) {
        readers.emplace_back([&] {
            s2q_tracking t{};
            auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
            while (std::chrono::steady_clock::now() < end) {
                if (!c.ReadTracking(&t)) continue;
                reads++;
                float v = (float)(t.sample_time_ns % 100000);
                if (t.pose_time_ns != t.sample_time_ns || t.head.orientation[3] != v ||
                    t.hands[0].trigger != v || t.hands[1].thumbstick[1] != v ||
                    t.user_present != (uint32_t)t.sample_time_ns) {
                    torn++;
                }
            }
        });
    }
    for (auto &t : readers) t.join();
    stop = true;
    writer.join();
    CHECK(reads.load() > 1000);
    CHECK(torn.load() == 0);
}

void TestFilesystemSocket() {
    char dir[] = "/tmp/s2q-test-XXXXXX";
    char *made = mkdtemp(dir);
    REQUIRE(made != nullptr);
    std::string path = std::string(made) + "/bridge.sock";
    {
        Fixture f;
        REQUIRE(f.Start(path));
        struct stat st;
        REQUIRE(stat(path.c_str(), &st) == 0);
        CHECK(S_ISSOCK(st.st_mode));
        CHECK((st.st_mode & 0777) == 0600);
    }
    struct stat st;
    CHECK(stat(path.c_str(), &st) != 0);  // removed on Stop
    rmdir(made);
}

void TestDisconnects() {
    Fixture f;
    REQUIRE(f.Start(UniqueAbstractName("bye")));
    f.client.Close();
    CHECK(WaitFor([&] { return f.server.client_count() == 0; }));
    CHECK(f.disconnects.load() == 1);

    std::string err;
    REQUIRE(f.client.Connect(UniqueAbstractName("bye"), S2Q_ROLE_TOOL, &err));
    f.server.Stop();
    s2q_msg msg{};
    int r = 0;
    for (int i = 0; i < 10 && r != -1; i++) r = f.client.Wait(100, &msg);
    CHECK(r == -1);
    CHECK(!f.client.connected());
    CHECK(!f.client.Connect(UniqueAbstractName("bye"), S2Q_ROLE_TOOL, &err, 100));
}

}  // namespace

int main() {
    struct {
        const char *name;
        void (*fn)();
    } tests[] = {
        {"handshake and display", TestHandshakeAndDisplay},
        {"tracking", TestTracking},
        {"haptics", TestHaptics},
        {"frames", TestFrames},
        {"seqlock under load", TestSeqlockUnderLoad},
        {"filesystem socket", TestFilesystemSocket},
        {"disconnects", TestDisconnects},
    };
    for (auto &t : tests) {
        int before = g_failures;
        t.fn();
        printf("%-24s %s\n", t.name, g_failures == before ? "ok" : "FAILED");
    }
    if (g_failures) {
        printf("%d check(s) failed\n", g_failures);
        return 1;
    }
    printf("all bridge tests passed\n");
    return 0;
}
