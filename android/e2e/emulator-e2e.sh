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
# Usage: emulator-e2e.sh APK BUNDLE     (adb must see one booted device)
#
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail

apk=${1:?usage: emulator-e2e.sh APK BUNDLE}
bundle=${2:?usage: emulator-e2e.sh APK BUNDLE}
pkg=io.github.bounciestsky152.steam2quest
activity=$pkg/io.github.steam2quest.MainActivity   # the code's namespace differs from the app id
fail() { echo "E2E FAILED: $*" >&2; dump; exit 1; }
as_app() { adb shell run-as "$pkg" "$@"; }
dump() {
    echo "----- session.log -----"; as_app cat files/logs/session.log 2>/dev/null || true
    echo "----- logcat -----"; adb logcat -d -s Steam2Quest:V AndroidRuntime:E ActivityManager:W 2>/dev/null | tail -n 80 || true
}
start() {  # am start ignores errors in its exit status
    local out
    out=$(adb shell am start "$@" -n "$activity" 2>&1 | tr -d '\r')
    case "$out" in *Error*) fail "am start: $out" ;; esac
}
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
adb exec-in run-as "$pkg" sh -c 'mkdir -p files && cat > files/test-bundle.tar.gz' < "$bundle"
size=$(as_app stat -c %s files/test-bundle.tar.gz | tr -d '\r')
[ "$size" = "$(stat -c %s "$bundle")" ] || fail "bundle copy is $size bytes"

echo "== install it through the app"
start --es s2q.install test-bundle.tar.gz
wait_until 180 "the runtime install" as_app test -f files/runtime/manifest.json
as_app ls files/runtime/rootfs/bin/bash >/dev/null || fail "rootfs not unpacked"
echo "installed: $(as_app cat files/runtime/manifest.json | tr -d '\r' | grep -o '"description": *"[^"]*"')"

echo "== configure and start the guest session"
printf '%s\n' "S2Q_BRIDGE_WAIT=2" "S2Q_SESSION_CMD=/home/steamos/selftest" \
    | adb exec-in run-as "$pkg" sh -c 'mkdir -p files/home/.config/steam2quest && cat > files/home/.config/steam2quest/session.conf'
cat <<'EOF' | adb exec-in run-as "$pkg" sh -c 'cat > files/home/selftest && chmod 755 files/home/selftest'
#!/bin/sh
echo "CHECK uid=$(id -u)"
echo "CHECK user=$(id -un)"
echo "CHECK home=$HOME"
echo "CHECK nameservers=$(grep -c '^nameserver' /etc/resolv.conf)"
echo x > /tmp/a && ln /tmp/a /tmp/b && echo "CHECK hardlink=$(cat /tmp/b)"
touch /dev/shm/s2q && echo "CHECK shm=ok"
echo "CHECK proc=$(cat /proc/self/status | grep -c '^Pid:')"
echo "CHECK kernel=$(uname -m)"
/usr/bin/s2q-bridge-probe --timeout 1 >/dev/null 2>&1; echo "CHECK probe_without_bridge=$?"
echo "CHECK done=yes"
EOF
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
check proc 1
check kernel x86_64
check probe_without_bridge 2
check done yes
printf '%s\n' "$log" | grep -q '^CHECK nameservers=[1-9]' || fail "no nameservers in the guest's resolv.conf"
printf '%s\n' "$log" | grep -q 'session exited with status 0' || fail "session did not exit cleanly"
if adb logcat -d -s AndroidRuntime:E | grep -q "FATAL EXCEPTION"; then fail "the app crashed"; fi
echo "E2E PASSED"
