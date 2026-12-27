// Tests the headset swapchain's presentation engine (present_timeline.h):
// when presented images are shown in each present mode, when images are free
// again, and waiting for present IDs.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include "present_timeline.h"

#include <time.h>

#include <atomic>
#include <cstdio>
#include <thread>

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                 \
    do {                                                                            \
        if (!(cond)) {                                                              \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            g_failures++;                                                           \
        }                                                                           \
    } while (0)

using s2q::Pacing;
using s2q::PresentTimeline;
constexpr int64_t kNever = PresentTimeline::kNever;

int64_t Now() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

// Vblanks at 10, 20, 30, ...
int64_t Vblank(int64_t now) { return (now / 10 + 1) * 10; }

void TestFifo() {
    PresentTimeline t(3);
    for (uint32_t i = 0; i < 3; i++) CHECK(t.FreeAt(i) == 0);
    // Queued one per vblank, each image free once the next replaces it.
    CHECK(t.Present(0, Pacing::kFifo, 1, Vblank(1), 10) == 10);
    CHECK(t.FreeAt(0) == kNever);
    CHECK(t.Present(1, Pacing::kFifo, 2, Vblank(2), 10) == 20);
    CHECK(t.FreeAt(0) == 20);
    CHECK(t.Present(2, Pacing::kFifo, 3, Vblank(3), 10) == 30);
    CHECK(t.FreeAt(1) == 30);
    CHECK(t.FreeAt(2) == kNever);
    // A late present goes to the next vblank, not behind the old queue.
    CHECK(t.Present(0, Pacing::kFifo, 47, Vblank(47), 10) == 50);
    CHECK(t.FreeAt(2) == 50);
    CHECK(t.FreeAt(0) == kNever);
    // Presenting the image on the screen again keeps it there.
    CHECK(t.Present(0, Pacing::kFifo, 52, Vblank(52), 10) == 60);
    CHECK(t.FreeAt(0) == kNever);
    // An index out of range changes nothing.
    CHECK(t.Present(7, Pacing::kFifo, 53, Vblank(53), 10) == 53);
    CHECK(t.FreeAt(7) == kNever);
    CHECK(t.FreeAt(0) == kNever);
}

void TestMailbox() {
    PresentTimeline t(3);
    CHECK(t.Present(0, Pacing::kMailbox, 1, Vblank(1), 10) == 10);
    // Replaces image 0 before its vblank: image 0 never reached the screen.
    CHECK(t.Present(1, Pacing::kMailbox, 5, Vblank(5), 10) == 10);
    CHECK(t.FreeAt(0) == 5);
    // Image 1 is on the screen; it is replaced at the next vblank.
    CHECK(t.Present(2, Pacing::kMailbox, 15, Vblank(15), 10) == 20);
    CHECK(t.FreeAt(1) == 20);
    CHECK(t.FreeAt(2) == kNever);
}

void TestImmediate() {
    PresentTimeline t(2);
    CHECK(t.Present(0, Pacing::kImmediate, 3, Vblank(3), 10) == 3);
    CHECK(t.Present(1, Pacing::kImmediate, 4, Vblank(4), 10) == 4);
    CHECK(t.FreeAt(0) == 4);
    CHECK(t.FreeAt(1) == kNever);
    // A new swapchain of the same object starts with every image free.
    t.Reset(4);
    for (uint32_t i = 0; i < 4; i++) CHECK(t.FreeAt(i) == 0);
}

// A switch from FIFO to immediate: the images FIFO queued for later vblanks
// are off the screen at once, rather than at those vblanks.
void TestSwitch() {
    PresentTimeline t(3);
    CHECK(t.Present(0, Pacing::kFifo, 1, Vblank(1), 10) == 10);
    CHECK(t.Present(1, Pacing::kFifo, 2, Vblank(2), 10) == 20);
    CHECK(t.Present(2, Pacing::kFifo, 3, Vblank(3), 10) == 30);
    CHECK(t.FreeAt(0) == 20 && t.FreeAt(1) == 30);
    CHECK(t.Present(0, Pacing::kImmediate, 4, Vblank(4), 10) == 4);
    CHECK(t.FreeAt(1) == 4);
    CHECK(t.FreeAt(2) == 4);
    CHECK(t.FreeAt(0) == kNever);
    // And to mailbox: off the screen by the next vblank.
    PresentTimeline u(3);
    u.Present(0, Pacing::kFifo, 1, Vblank(1), 10);
    u.Present(1, Pacing::kFifo, 2, Vblank(2), 10);
    u.Present(2, Pacing::kFifo, 3, Vblank(3), 10);
    CHECK(u.Present(0, Pacing::kMailbox, 4, Vblank(4), 10) == 10);
    CHECK(u.FreeAt(1) == 10);
    CHECK(u.FreeAt(2) == 4);  // never reached the screen: replaced now
}

void TestIds() {
    PresentTimeline t(3);
    const int64_t now = Now();
    // Nothing presented: not shown by the deadline.
    CHECK(t.ShownAt(1, now, Now) == kNever);
    t.NoteShown(0, now);  // no ID
    CHECK(t.ShownAt(1, now, Now) == kNever);
    t.NoteShown(1, now + 10);
    t.NoteShown(2, now + 20);
    t.NoteShown(5, now + 50);
    CHECK(t.ShownAt(1, now, Now) == now + 10);
    CHECK(t.ShownAt(2, now, Now) == now + 20);
    // An ID never used is reached by a later one.
    CHECK(t.ShownAt(3, now, Now) == now + 50);
    CHECK(t.ShownAt(6, Now(), Now) == kNever);

    // A wait ends when the present is made on another thread.
    std::atomic<int64_t> got{0};
    std::thread waiter([&] { got = t.ShownAt(9, Now() + 2000000000LL, Now); });
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    CHECK(got == 0);
    const int64_t made = Now();
    t.NoteShown(9, made + 5);
    waiter.join();
    CHECK(got == made + 5);
    CHECK(Now() - made < 1000000000LL);  // woken, not timed out

    // A wait with a deadline ends at it.
    const int64_t start = Now();
    CHECK(t.ShownAt(10, start + 30000000, Now) == kNever);
    CHECK(Now() - start >= 30000000);

    // Old IDs are dropped, but a wait for one still returns at once.
    PresentTimeline u(2);
    const int64_t base = Now() - 1000000000LL;
    for (uint64_t id = 1; id <= 100; id++) u.NoteShown(id, base + static_cast<int64_t>(id));
    const int64_t old = u.ShownAt(3, Now(), Now);
    CHECK(old != kNever && old <= base + 100);
    CHECK(u.ShownAt(100, Now(), Now) == base + 100);
}

}  // namespace

int main() {
    TestFifo();
    TestMailbox();
    TestImmediate();
    TestSwitch();
    TestIds();
    if (g_failures) {
        fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    printf("present timeline: ok\n");
    return 0;
}
