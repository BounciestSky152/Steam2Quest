#!/usr/bin/env bash
# The guest environment check on this machine: its output's form, the checks
# that work on any Linux, and nothing left behind.
#
# Usage: env_check_test.sh S2Q_ENV_CHECK
# SPDX-License-Identifier: GPL-3.0-or-later
set -u
prog=$1
failures=0
fail() { echo "FAIL: $*"; failures=$((failures + 1)); }

out=$("$prog")
rc=$?
echo "$out"
[ "$rc" = 0 ] || fail "exit status $rc"

# Facts first, then checks, then the summary.
[ "$(sed -n 1p <<<"$out" | awk '{print $1}')" = kernel ] || fail "the first line isn't the kernel's"
[ "$(sed -n 2p <<<"$out" | awk '{print $1}')" = limits ] || fail "the second line isn't the limits"
checks=$(sed '1,2d;$d' <<<"$out")
summary=$(tail -n1 <<<"$out")
while read -r name status rest; do
    case $status in
        ok|fails|E[A-Z0-9]*) ;;
        *) fail "'$name': status '$status'" ;;
    esac
    case $rest in ''|'('*')') ;; *) fail "'$name': detail '$rest'" ;; esac
done <<<"$checks"
total=$(wc -l <<<"$checks")
ok=$(awk '$2 == "ok"' <<<"$checks" | wc -l)
grep -qE "^summary: $ok of $total work(; not: .+)?$" <<<"$summary" || fail "summary '$summary', not $ok of $total"
# Each check that doesn't work is in the summary.
while read -r name status _; do
    [ "$status" = ok ] && continue
    grep -qF "$name ($status)" <<<"$summary" || fail "'$name' ($status) isn't in the summary"
done <<<"$checks"

# What any Linux has.
for name in sysv-shm sysv-sem sysv-msg posix-shm memfd eventfd timerfd signalfd epoll inotify getrandom \
    jit-memory unix-socket unix-abstract /proc/self/maps; do
    grep -qE "^$name +ok( |$)" <<<"$checks" || fail "$name doesn't work here"
done
grep -qE '^sysv-shm +ok \(shared with another process\)$' <<<"$checks" || fail "sysv-shm isn't shared"

# Nothing left behind.
if ls /dev/shm/s2q-env-check-* /tmp/s2q-env-check-* >/dev/null 2>&1; then fail "files left behind"; fi

[ "$failures" = 0 ] && echo "environment check: all checks passed"
exit $((failures > 0))
