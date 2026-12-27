// Crashes the way it is told to, for the crash reporter's test
// (crash_test.sh): segv, abort, thread (a SIGSEGV in a named thread),
// nounwind (a SIGSEGV in code without unwind tables, crash_nounwind.c), own
// (a SIGSEGV that its own handler takes), ok (no crash).
//
// SPDX-License-Identifier: GPL-3.0-or-later
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void s2q_test_nounwind_caller(int depth, volatile int *p);  // crash_nounwind.c

__attribute__((noinline)) void s2q_test_crash_here(volatile int *p) { *p = 42; }

__attribute__((noinline)) void s2q_test_deeper(int depth, volatile int *p) {
    if (depth) s2q_test_deeper(depth - 1, p);
    else s2q_test_crash_here(p);
    __asm__ volatile("" ::: "memory");  // no tail call: keep the frames
}

static void *crasher(void *arg) {
    (void)arg;
    pthread_setname_np(pthread_self(), "crasher");
    s2q_test_deeper(2, (volatile int *)8);
    return NULL;
}

static void own_handler(int sig) {
    (void)sig;
    static const char msg[] = "own handler ran\n";
    if (write(1, msg, sizeof msg - 1) < 0) _exit(4);
    _exit(3);
}

int main(int argc, char **argv) {
    const char *what = argc > 1 ? argv[1] : "segv";
    if (!strcmp(what, "segv")) s2q_test_deeper(3, (volatile int *)8);
    if (!strcmp(what, "abort")) abort();
    if (!strcmp(what, "nounwind")) s2q_test_nounwind_caller(3, (volatile int *)8);
    if (!strcmp(what, "thread")) {
        pthread_t t;
        pthread_create(&t, NULL, crasher, NULL);
        pthread_join(t, NULL);
    }
    if (!strcmp(what, "own")) {
        signal(SIGSEGV, own_handler);
        s2q_test_deeper(1, (volatile int *)8);
    }
    if (!strcmp(what, "ok")) return 0;
    return 1;
}
