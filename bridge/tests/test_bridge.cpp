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
#include "s2q/frame_stats.hpp"
#include "../tools/test_picture.hpp"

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

void TestFrameStats() {
    // A 100 x 10 picture, black but for its left quarter, which is (200, 100, 50).
    const uint32_t w = 100, h = 10, stride = w * 4 + 16;
    std::vector<uint8_t> px(static_cast<size_t>(stride) * h, 0);
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w / 4; x++) {
            uint8_t *p = &px[y * stride + x * 4];
            p[0] = 200, p[1] = 100, p[2] = 50, p[3] = 255;
        }
    Picture pic = SamplePicture(px.data(), w, h, stride, 20, 5);
    CHECK(pic.samples == 100);
    CHECK(pic.lit == 25);
    CHECK(pic.mean[0] == 50 && pic.mean[1] == 25 && pic.mean[2] == 12);
    CHECK(Describe(pic) == "25% not black, mean RGB 50 25 12");
    // More samples asked for than pixels: each pixel once.
    CHECK(SamplePicture(px.data(), w, h, stride, 1000, 1000).samples == w * h);
    CHECK(Describe(SamplePicture(px.data(), w, h, stride - 20)) == "");  // rows too short
    CHECK(Describe(Picture{}) == "");

    std::vector<uint8_t> dark(static_cast<size_t>(stride) * h, Picture::kBlack);
    CHECK(Describe(SamplePicture(dark.data(), w, h, stride)) == "all black");
    dark[(h / 2) * stride + 4 * (w / 2)] = 9;  // one pixel in a thousand, not black
    Picture faint = SamplePicture(dark.data(), w, h, stride, 1000, 1000);
    CHECK(faint.lit == 1);
    CHECK(LitShare(faint) == "under 1%");

    const int64_t ms = 1000000;
    FrameStats st(2000 * ms, 10000 * ms);
    CHECK(!st.Started() && !st.Due(5000 * ms));
    st.Note(1000 * ms, true, 4 * ms, 1 * ms, 30 * ms);
    st.Note(1011 * ms, true, 6 * ms, 3 * ms, 10 * ms);
    st.Note(1022 * ms, false, 99 * ms);  // not passed on: no time counted
    st.Note(1033 * ms, true, 2 * ms, 2 * ms);  // no pose age
    CHECK(st.Started() && st.start() == 1000 * ms);
    CHECK(!st.Due(2999 * ms) && st.Due(3000 * ms));
    FrameStats::Period p = st.End(3000 * ms);
    CHECK(p.seconds == 2.0);
    CHECK(p.done == 3 && p.missed == 1);
    CHECK(p.Rate() == 1.5);
    CHECK(p.busy_ms == 4.0 && p.busy_max_ms == 6.0 && p.part_ms == 2.0);
    CHECK(p.age_ms == 20.0);
    // Later periods are the long ones, and start empty.
    CHECK(!st.Due(12999 * ms) && st.Due(13000 * ms));
    p = st.End(13000 * ms);
    CHECK(p.done == 0 && p.missed == 0 && p.age_ms == -1 && p.busy_max_ms == 0 && p.Rate() == 0);
}

void TestWritePpm() {
    // 3 x 2 pixels, with 8 bytes of padding after each row.
    const uint32_t w = 3, h = 2, stride = w * 4 + 8;
    std::vector<uint8_t> px(static_cast<size_t>(stride) * h, 0xEE);
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            uint8_t *p = &px[y * stride + x * 4];
            p[0] = static_cast<uint8_t>(10 * x), p[1] = static_cast<uint8_t>(100 + y), p[2] = 7, p[3] = 0;
        }
    char dir[] = "/tmp/s2q-ppm-XXXXXX";
    REQUIRE(mkdtemp(dir) != nullptr);
    const std::string path = std::string(dir) + "/frame.ppm";
    CHECK(WritePpm(path, px.data(), w, h, stride));
    FILE *f = fopen(path.c_str(), "rb");
    REQUIRE(f != nullptr);
    std::string data(64, '\0');
    data.resize(fread(&data[0], 1, data.size(), f));
    fclose(f);
    const std::string header = "P6\n3 2\n255\n";
    CHECK(data.size() == header.size() + w * h * 3);
    CHECK(data.compare(0, header.size(), header) == 0);
    const std::string rgb = data.substr(header.size());
    const uint8_t want[] = {0, 100, 7, 10, 100, 7, 20, 100, 7, 0, 101, 7, 10, 101, 7, 20, 101, 7};
    CHECK(rgb.size() == sizeof want && memcmp(rgb.data(), want, sizeof want) == 0);
    // No .part left behind; a picture that can't be written leaves nothing.
    struct stat st;
    CHECK(stat((path + ".part").c_str(), &st) != 0);
    CHECK(!WritePpm(path, px.data(), w, h, w * 4 - 1));
    CHECK(!WritePpm(std::string(dir) + "/missing/frame.ppm", px.data(), w, h, stride));
    CHECK(stat((std::string(dir) + "/missing/frame.ppm.part").c_str(), &st) != 0);
    remove(path.c_str());
    rmdir(dir);
}

void TestTestPicture() {
    namespace tp = s2q::test_picture;
    const uint32_t w = 400, h = 200, stride = w * 4 + 12;  // with padding after each row
    std::vector<uint8_t> px(static_cast<size_t>(stride) * h, 0xAB);
    tp::Draw(px.data(), w, h, stride);
    auto at = [&](int64_t x, int64_t y) { return &px[static_cast<size_t>(y) * stride + 4 * static_cast<size_t>(x)]; };
    auto is = [&](int64_t x, int64_t y, tp::Rgb c) {
        const uint8_t *p = at(x, y);
        return p[0] == c.r && p[1] == c.g && p[2] == c.b && p[3] == 255;
    };
    // Every pixel is drawn, opaque; the padding is left alone.
    bool opaque = true, padding = true;
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) opaque &= at(x, y)[3] == 255;
        for (uint32_t b = w * 4; b < stride; b++) padding &= px[y * stride + b] == 0xAB;
    }
    CHECK(opaque);
    CHECK(padding);
    for (int e = 0; e < 2; e++) {
        const tp::EyeLayout l = tp::Eye(e, w, h);
        CHECK(l.x0 == e * 200 && l.ew == 200 && l.eh == 200);
        CHECK(is(l.x0 + 3, 3, tp::kBackground));
        CHECK(is(l.cx(), l.cy(), tp::kWhite));  // the cross
        const int64_t q = l.square(), sy = l.squares_y() + q / 2;
        CHECK(is(l.square_x(0) + q / 2, sy, tp::kRed));
        CHECK(is(l.square_x(1) + q / 2, sy, tp::kGreen));
        CHECK(is(l.square_x(2) + q / 2, sy, tp::kBlue));
        // The ramp runs from black to white.
        const int64_t ry = l.ramp_y() + 1;
        CHECK(is(l.ramp_x0(), ry, (tp::Rgb{0, 0, 0})));
        CHECK(is(l.ramp_x1() - 1, ry, (tp::Rgb{255, 255, 255})));
        const uint8_t mid = at((l.ramp_x0() + l.ramp_x1()) / 2, ry)[0];
        CHECK(mid > 110 && mid < 145);
    }
    // The eyes' names differ: LEFT and RIGHT.
    const tp::EyeLayout left = tp::Eye(0, w, h);
    int lit[2] = {}, differ = 0;
    for (int64_t y = left.name_y(); y < left.name_y() + 7 * left.big(); y++)
        for (int64_t x = 0; x < 200; x++) {
            const bool a = is(x, y, tp::kWhite), b = is(x + 200, y, tp::kWhite);
            lit[0] += a, lit[1] += b, differ += a != b;
        }
    CHECK(lit[0] > 0 && lit[1] > 0 && differ > 0);
    // The counter changes only its own box.
    std::vector<uint8_t> one = px, two = px;
    tp::DrawCounter(one.data(), w, h, stride, 1);
    tp::DrawCounter(two.data(), w, h, stride, 2);
    int changed = 0, outside = 0;
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w * 4; x++) {
            if (one[y * stride + x] == two[y * stride + x]) continue;
            changed++;
            if (static_cast<int64_t>(y) < left.counter_y() - left.small() ||
                static_cast<int64_t>(y) >= left.counter_y() + 8 * left.small())
                outside++;
        }
    CHECK(changed > 0);
    CHECK(outside == 0);
    // Glyphs: digits and capitals drawn, anything else blank.
    CHECK(tp::Glyph('A')[0] == 0x0E && tp::Glyph('9')[3] == 0x0F);
    bool blank = true;
    for (int r = 0; r < 7; r++) blank &= tp::Glyph('a')[r] == 0 && tp::Glyph(' ')[r] == 0;
    CHECK(blank);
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
        {"frame stats", TestFrameStats},
        {"PPM pictures", TestWritePpm},
        {"test picture", TestTestPicture},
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
