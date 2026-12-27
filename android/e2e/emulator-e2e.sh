#!/usr/bin/env bash
# End-to-end test of the app on an Android emulator (x86_64), as far as an
# emulator can go without a headset or OpenXR runtime:
#
#   install the APK -> install a runtime bundle -> start the guest session
#   -> PRoot runs the session script and a self-test inside the guest
#
# It checks what only a real Android system can show: PRoot executing from
# nativeLibraryDir under SELinux, its loader, Android's seccomp filter, the
# installer on device storage, the foreground service and the session log.
#
# Usage: emulator-e2e.sh APK BUNDLE [ENV_CHECK]     (adb must see one booted device)
#   ENV_CHECK: s2q-env-check built for the emulator's CPU, which the guest
#   runs to say what works there (the APK's is for the Quest's).
#
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail

apk=${1:?usage: emulator-e2e.sh APK BUNDLE}
bundle=${2:?usage: emulator-e2e.sh APK BUNDLE}
env_check=${3:-}
pkg=io.github.bounciestsky152.steam2quest
activity=$pkg/io.github.steam2quest.MainActivity   # the code's namespace differs from the app id
exec 3>&1 4>&2   # fail() also reports from inside wait_until, whose output is discarded
fail() { { echo "E2E FAILED: $*" >&2; dump; } >&3 2>&4; exit 1; }
as_app() { adb shell run-as "$pkg" "$@"; }
dump() {
    echo "----- session.log -----"; as_app cat files/logs/session.log 2>/dev/null || true
    echo "----- app log -----"; adb logcat -d -s Steam2Quest:V AndroidRuntime:E 2>/dev/null | tail -n 150 || true
    echo "----- storage -----"; adb shell df -h /data 2>/dev/null || true
}
# Fails straight away if the app logged an install error.
install_done() {
    if adb logcat -d -s Steam2Quest:E 2>/dev/null | grep -q 'install failed'; then
        fail "the app's install failed"
    fi
    as_app test -f files/runtime/manifest.json
}
start() {  # am start ignores errors in its exit status
    local out
    out=$(adb shell am start "$@" -n "$activity" 2>&1 | tr -d '\r')
    case "$out" in *Error*) fail "am start: $out" ;; esac
}
# Copies a local file into the app's storage. ("adb exec-in" streaming can
# truncate, so the file goes through /data/local/tmp, which run-as can read.)
put() {  # local-file app-relative-path [mode]
    local tmp=/data/local/tmp/s2q-e2e-$$
    adb push "$1" "$tmp" >/dev/null
    adb shell chmod 644 "$tmp"
    # adb shell joins its arguments into one device command line: quote for it.
    adb shell "run-as $pkg sh -c 'mkdir -p $(dirname "$2") && cp $tmp $2 && chmod ${3:-600} $2'"
    adb shell rm -f "$tmp"
    local size want
    size=$(as_app stat -c %s "$2" | tr -d '\r')
    want=$(stat -c %s "$1")
    [ "$size" = "$want" ] || fail "copy of $1 is $size bytes, expected $want"
}
work=$(mktemp -d)
wait_until() {  # seconds, description, command...
    local secs=$1 what=$2; shift 2
    local end=$((SECONDS + secs))
    until "$@" >/dev/null 2>&1; do
        [ $SECONDS -lt $end ] || fail "timed out waiting for $what"
        sleep 2
    done
}

adb wait-for-device
echo "device: $(adb shell getprop ro.build.fingerprint)"
echo "abi: $(adb shell getprop ro.product.cpu.abi), SELinux: $(adb shell getenforce)"

echo "== install the APK"
adb install -r -t "$apk"
adb logcat -c || true

echo "== copy the bundle into app storage"
start -W   # creates the data directories
put "$bundle" files/test-bundle.tar.gz

echo "== install it through the app"
start --es s2q.install test-bundle.tar.gz
wait_until 180 "the runtime install" install_done
as_app ls files/runtime/rootfs/bin/bash >/dev/null || fail "rootfs not unpacked"
echo "installed: $(as_app cat files/runtime/manifest.json | tr -d '\r' | grep -o '"description": *"[^"]*"')"

echo "== configure and start the guest session"
printf '%s\n' "S2Q_BRIDGE_WAIT=2" "S2Q_SESSION_CMD=/home/steamos/selftest" "S2Q_PROBE_DELAY=1" > "$work/session.conf"
put "$work/session.conf" files/home/.config/steam2quest/session.conf
cat > "$work/selftest" <<'EOF'
#!/bin/sh
echo "CHECK uid=$(id -u)"
echo "CHECK user=$(id -un)"
echo "CHECK home=$HOME"
echo "CHECK nameservers=$(grep -c '^nameserver' /etc/resolv.conf)"
echo x > /tmp/a && ln /tmp/a /tmp/b && echo "CHECK hardlink=$(cat /tmp/b)"
touch /dev/shm/s2q && echo "CHECK shm=ok"
echo x > /var/log/steam2quest/e2e.txt && echo "CHECK logs=ok"
echo "CHECK proc=$(cat /proc/self/status | grep -c '^Pid:')"
echo "CHECK kernel=$(uname -m)"
echo "CHECK procstat=$(grep -c '^cpu[0-9]' /proc/stat)"
echo "CHECK btime=$(awk '$1 == "btime" { print $2 }' /proc/stat)"
echo "CHECK pidmax=$(cat /proc/sys/kernel/pid_max 2>&1)"
if [ -x /home/steamos/s2q-env-check ]; then
    /home/steamos/s2q-env-check > /tmp/env-check.txt
    echo "CHECK envexit=$?"
    sed 's/^/[env-check] /' /tmp/env-check.txt
    for c in sysv-shm posix-shm memfd /proc/stat; do
        echo "CHECK env_$(echo "$c" | tr -c 'a-z\n' _)=$(awk -v c="$c" '$1 == c { print $2 }' /tmp/env-check.txt)"
    done
    echo "CHECK sysvshared=$(grep -c '^sysv-shm  *ok (shared with another process)$' /tmp/env-check.txt)"
fi
/usr/bin/s2q-bridge-probe --timeout 1 >/dev/null 2>&1; echo "CHECK probe_without_bridge=$?"
sleep 4  # time for the session's vrcompositor probe (S2Q_PROBE_DELAY=1)
echo "CHECK done=yes"
EOF
put "$work/selftest" files/home/selftest 755
if [ -n "$env_check" ]; then put "$env_check" files/home/s2q-env-check 755; fi
start --ez s2q.start_guest true
wait_until 180 "the session to finish" sh -c "adb shell run-as $pkg cat files/logs/session.log | grep -q 'session exited with status'"

log=$(as_app cat files/logs/session.log | tr -d '\r')
echo "$log"
check() {
    local got
    got=$(printf '%s\n' "$log" | sed -n "s/^CHECK $1=//p" | head -n1)
    [ "$got" = "$2" ] || fail "CHECK $1: expected '$2', got '$got'"
    echo "ok: $1=$got"
}
check uid 1000
check user steamos
check home /home/steamos
check hardlink x
check shm ok
check logs ok
check proc 1
check kernel x86_64
check probe_without_bridge 2
check done yes
printf '%s\n' "$log" | grep -q '^CHECK nameservers=[1-9]' || fail "no nameservers in the guest's resolv.conf"
printf '%s\n' "$log" | grep -q 'SteamVR: vrserver is running' || fail "the stand-in SteamVR did not start"
printf '%s\n' "$log" | grep -q 'SteamVR: vrserver is answering' || fail "the stand-in vrcmd did not attach to vrserver"
printf '%s\n' "$log" | grep -q '^\[vrserver.txt\] stand-in vrserver' || fail "vrserver's driver lines are not in the session log"
# The session reads what SteamVR's processes loaded from /proc, which Android
# restricts more than desktop Linux does.
printf '%s\n' "$log" | grep -q 'vrserver (pid [0-9]*) loaded drivers: none' || fail "the vrserver probe did not run"
printf '%s\n' "$log" | grep -q 'vrcompositor loaded: capture layer no; Vulkan drivers: none' || fail "the vrcompositor probe did not run"
printf '%s\n' "$log" | grep -q 'vrcompositor environment: .*XDG_RUNTIME_DIR=/run/user/1000' || fail "vrcompositor's environment was not read"
printf '%s\n' "$log" | grep -q 'processes in this app: [1-9]' || fail "the processes were not counted"
echo "ok: probes ($(printf '%s\n' "$log" | sed -n 's/.*processes in this app: \([0-9]*\) (with vrcompositor).*/\1/p' | head -n1) processes with vrcompositor)"
# PRoot emulates System V IPC, and the guest gets stand-ins for the /proc
# files that Android keeps from apps (/proc/stat since Android 8): it reads
# the very file the app wrote.
prootline=$(printf '%s\n' "$log" | grep -m1 '^PRoot: ' || true)
[ -n "$prootline" ] || fail "the session log has no 'PRoot:' line"
echo "ok: $prootline"
case $prootline in *"System V IPC emulated"*) ;; *) fail "PRoot doesn't emulate System V IPC" ;; esac
case $prootline in *"/proc/stat "*) ;; *) fail "no stand-in for /proc/stat" ;; esac
procstat=$(printf '%s\n' "$log" | sed -n 's/^CHECK procstat=//p' | head -n1)
[ "${procstat:-0}" -ge 1 ] || fail "the guest's /proc/stat has no CPU lines"
check btime "$(as_app cat files/proc/stat | tr -d '\r' | awk '$1 == "btime" { print $2 }')"
case $prootline in *"/proc/sys/kernel/pid_max"*) check pidmax 4194304 ;; esac
# What works in the guest under Android's seccomp filter and SELinux.
if [ -n "$env_check" ]; then
    check envexit 0
    check env_sysv_shm ok
    check sysvshared 1
    check env_posix_shm ok
    check env_memfd ok
    check env__proc_stat ok
    echo "ok: guest environment: $(printf '%s\n' "$log" | sed -n 's/^\[env-check\] summary: //p' | head -n1)"
fi
# The session's own check is the Quest's build, so here it may not run; the
# session goes on either way.
printf '%s\n' "$log" | grep -q 'guest environment: ' || fail "the session didn't check the guest's environment"
printf '%s\n' "$log" | grep -q 'session exited with status 0' || fail "session did not exit cleanly"
build=$(printf '%s\n' "$log" | sed -n 's/.*starting session (build \([^)]*\)).*/\1/p' | tail -n1)
[ -n "$build" ] || fail "the session log does not say which build ran"
if [ -n "${GITHUB_SHA:-}" ] && [ "$build" != "${GITHUB_SHA:0:7}" ]; then
    fail "the session log says build $build, expected ${GITHUB_SHA:0:7}"
fi
echo "ok: build=$build"

echo "== save a report"
report_file=/sdcard/Download/steam2quest-report.txt
adb shell rm -f "$report_file" 2>/dev/null || true
start --ez s2q.save_report true
wait_until 60 "the report" sh -c "adb shell cat $report_file | grep -q '^===== app log'"
report=$(adb shell cat "$report_file" | tr -d '\r')
for want in "^build: $build" '^===== session.log' 'CHECK done=yes' '^===== drm.log' '^===== steamvr/vrserver.txt' '^===== app log'; do
    printf '%s\n' "$report" | grep -q "$want" || fail "the report lacks '$want'"
done
echo "ok: report ($(printf '%s\n' "$report" | wc -l) lines)"

if adb logcat -d -s AndroidRuntime:E | grep -q "FATAL EXCEPTION"; then fail "the app crashed"; fi
echo "E2E PASSED"
