#!/bin/bash
# The test picture end to end: `s2q-bridge-probe --picture` sends it to the
# headset simulator, which counts and saves the frames it receives.
#
#   picture_test.sh SIM PROBE
#
# SPDX-License-Identifier: GPL-3.0-or-later
set -eu
sim=$1 probe=$2
dir=$(mktemp -d)
simpid=
cleanup() {
    [ -z "$simpid" ] || kill "$simpid" 2>/dev/null || true
    rm -f "$dir"/frame-*.ppm "$dir/sim.log" "$dir/bridge.sock"
    rmdir "$dir" 2>/dev/null || true
}
trap cleanup EXIT

"$sim" --socket "$dir/bridge.sock" --eye 160x120 --still --dump-frames "$dir" --seconds 4 >"$dir/sim.log" 2>&1 &
simpid=$!
for _ in $(seq 50); do
    [ -S "$dir/bridge.sock" ] && break
    sleep 0.1
done
"$probe" --socket "$dir/bridge.sock" --picture 1.5
wait "$simpid"
simpid=
cat "$dir/sim.log"

n=$(sed -n 's/^sim: stopping after \([0-9]*\) frames received$/\1/p' "$dir/sim.log")
if [ "${n:-0}" -lt 20 ]; then
    echo "FAILED: the simulator received ${n:-no} frames"
    exit 1
fi
frame=$(ls "$dir"/frame-*.ppm 2>/dev/null | head -n 1)
if [ -z "$frame" ]; then
    echo "FAILED: the simulator saved no frame"
    exit 1
fi
header=$(head -c 15 "$frame" | tr '\n' ' ')
if [ "$header" != "P6 320 120 255 " ]; then
    echo "FAILED: the saved frame starts with '$header', not a 320x120 picture"
    exit 1
fi
echo "test picture: $n frames received"
