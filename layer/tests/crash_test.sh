#!/usr/bin/env bash
# The crash reporter, preloaded into s2q-crash-test: what it writes for a
# SIGSEGV, an abort, a crash in a thread and one in code without unwind
# tables, that the process still ends on the same signal, and that it stays
# out of the way otherwise.
#
# Usage: crash_test.sh LIBS2Q_CRASH S2Q_CRASH_TEST
# SPDX-License-Identifier: GPL-3.0-or-later
set -u
lib=$1 prog=$2
dir=$(mktemp -d)
log=$dir/crash.log
failures=0
fail() { echo "FAIL: $*"; failures=$((failures + 1)); }
has() { grep -qE "$1" "$log" || fail "no line matching '$1' in the crash log"; }

run() {  # run MODE [ENV...]: the test's exit status in $rc, its output in $out
    local mode=$1
    shift
    out=$(env "$@" LD_PRELOAD="$lib" "$prog" "$mode" 2>&1)
    rc=$?
}

# A SIGSEGV: the report, and the process still ends on SIGSEGV.
run segv S2Q_CRASH_LOG="$log"
[ "$rc" = 139 ] || fail "segv: exit status $rc, not 139 (SIGSEGV)"
cat "$log"
has '^\[s2q-crash\] [0-9]{4}-[0-9]{2}-[0-9]{2} [0-9:]{8} UTC s2q-crash-test \(pid [0-9]+, thread [0-9]+ "s2q-crash-test"\): SIGSEGV at address 0x8 \(not mapped\)$'
has '^\[s2q-crash\]   pc 0x[0-9a-f]+ .*/s2q-crash-test\+0x[0-9a-f]+$'
has '^\[s2q-crash\]   backtrace:$'
has '^\[s2q-crash\]     #0 0x[0-9a-f]+ .*/s2q-crash-test\+0x[0-9a-f]+$'
# The crashed function, then the four calls that led to it, then main.
frames=$(grep -cE '^\[s2q-crash\]     #[0-9]+ 0x[0-9a-f]+ .*/s2q-crash-test\+0x' "$log")
[ "$frames" -ge 6 ] || fail "segv: $frames frames in the test program, not at least 6"
# Each offset is where addr2line finds the code.
if command -v addr2line >/dev/null; then
    off=$(sed -nE 's/^\[s2q-crash\]   pc 0x[0-9a-f]+ .*s2q-crash-test\+(0x[0-9a-f]+)$/\1/p' "$log" | head -n1)
    fn=$(addr2line -f -e "$prog" "$off" | head -n1)
    [ "$fn" = s2q_test_crash_here ] || fail "segv: addr2line says the pc ($off) is in '$fn', not s2q_test_crash_here"
fi
: > "$log"

# abort(): raised by the process itself, and it still ends on SIGABRT.
run abort S2Q_CRASH_LOG="$log"
[ "$rc" = 134 ] || fail "abort: exit status $rc, not 134 (SIGABRT)"
has 's2q-crash-test \(pid [0-9]+, thread [0-9]+ "s2q-crash-test"\): SIGABRT, raised by the process itself'
has '^\[s2q-crash\]     #[0-9]+ 0x[0-9a-f]+ .*/s2q-crash-test\+0x'
: > "$log"

# A crash in another thread: its name, and the frames on its stack.
run thread S2Q_CRASH_LOG="$log"
[ "$rc" = 139 ] || fail "thread: exit status $rc, not 139"
has 'thread [0-9]+ "crasher"\): SIGSEGV at address 0x8 \(not mapped\)$'
has '^\[s2q-crash\]     #0 0x[0-9a-f]+ .*/s2q-crash-test\+0x'
: > "$log"

# A crash in code without unwind tables: the unwinder stops at the crash,
# and the frame records go on, through its callers, to main.
run nounwind S2Q_CRASH_LOG="$log"
[ "$rc" = 139 ] || fail "nounwind: exit status $rc, not 139"
cat "$log"
has '^\[s2q-crash\]   frame records:$'
records=$(grep -cE '^\[s2q-crash\]     0x[0-9a-f]+ .*/s2q-crash-test\+0x' "$log")
[ "$records" -ge 4 ] || fail "nounwind: $records frame records in the test program, not at least 4"
if command -v addr2line >/dev/null; then
    off=$(sed -nE 's/^\[s2q-crash\]     0x[0-9a-f]+ .*s2q-crash-test\+(0x[0-9a-f]+)$/\1/p' "$log" | head -n1)
    fn=$(addr2line -f -e "$prog" "$off" | head -n1)
    [ "$fn" = s2q_test_nounwind_caller ] || fail "nounwind: the first frame record ($off) is in '$fn', not s2q_test_nounwind_caller"
fi
: > "$log"

# A handler of the program's own takes the signal; no report.
run own S2Q_CRASH_LOG="$log"
[ "$rc" = 3 ] || fail "own: exit status $rc, not 3 (its own handler's)"
[ "$out" = "own handler ran" ] || fail "own: output '$out'"
[ ! -s "$log" ] || fail "own: the crash reporter wrote a report"

# No crash, no report; off, no report either.
run ok S2Q_CRASH_LOG="$log"
[ "$rc" = 0 ] && [ -z "$out" ] || fail "ok: exit status $rc, output '$out'"
run segv S2Q_CRASH_LOG="$log" S2Q_CRASH=0
[ "$rc" = 139 ] || fail "off: exit status $rc, not 139"
[ ! -s "$log" ] || fail "the crash log was written with S2Q_CRASH=0"

# Without a log: the report goes to stderr.
run segv
[ "$rc" = 139 ] || fail "stderr: exit status $rc, not 139"
grep -q '^\[s2q-crash\] .*SIGSEGV at address 0x8' <<<"$out" || fail "stderr: no report in '$out'"

rm -f "$log"
rmdir "$dir"
[ "$failures" = 0 ] && echo "crash reporter: all checks passed"
exit $((failures > 0))
