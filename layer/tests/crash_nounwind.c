// Code without unwind tables, as some libraries are built, for the crash
// reporter's test (crash_test.sh, nounwind): the unwinder stops at it, and
// the reporter's walk of the frame records has to go on past it. Built with
// -fno-asynchronous-unwind-tables -fno-unwind-tables and frame pointers.
//
// SPDX-License-Identifier: GPL-3.0-or-later

void s2q_test_nounwind_caller(int depth, volatile int *p);

__attribute__((noinline)) void s2q_test_nounwind_crash(volatile int *p) {
    *p = 42;
    __asm__ volatile("" ::: "memory");
}

__attribute__((noinline)) void s2q_test_nounwind_caller(int depth, volatile int *p) {
    if (depth) s2q_test_nounwind_caller(depth - 1, p);
    else s2q_test_nounwind_crash(p);
    __asm__ volatile("" ::: "memory");  // no tail call: keep the frames
}
