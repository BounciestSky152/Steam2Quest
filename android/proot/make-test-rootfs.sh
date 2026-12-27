#!/usr/bin/env bash
# Makes a tiny Linux rootfs for testing the PRoot launch path without a Steam
# Frame image: static busybox and bash, plus the static s2q-bridge-probe, laid
# out the way the session script expects (/usr/bin/env, /etc/os-release, the
# steamos user).
#
# Usage: make-test-rootfs.sh [--compositor PROGRAM] OUTDIR PROBE [BUSYBOX] [BASH]
#   PROBE    a statically linked s2q-bridge-probe (cmake -DS2Q_STATIC_TOOLS=ON)
#   BUSYBOX  a static busybox   (default /bin/busybox from Debian/Ubuntu busybox-static)
#   BASH     a static bash      (default /bin/bash-static from bash-static)
#   --compositor PROGRAM
#            a dynamically linked program to be SteamVR's vrcompositor, run
#            with --hold (s2q-drm-probe), with the host's C library: what the
#            session preloads into SteamVR then loads in it
#
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail

compositor=""
if [ "${1:-}" = --compositor ]; then
    compositor=${2:?--compositor needs a program}
    shift 2
fi
out=${1:?usage: make-test-rootfs.sh [--compositor PROGRAM] OUTDIR PROBE [BUSYBOX] [BASH]}
probe=${2:?need a static s2q-bridge-probe}
busybox=${3:-/bin/busybox}
bash_bin=${4:-/bin/bash-static}

for f in "$probe" "$busybox" "$bash_bin"; do
    file -L "$f" | grep -q 'statically linked' || { echo "$f is not a static executable" >&2; exit 1; }
done

rm -rf "$out"
mkdir -p "$out"/{bin,sbin,usr/bin,usr/sbin,etc,home/steamos,root,tmp,dev,proc,sys,run,var/tmp,opt}
chmod 1777 "$out/tmp" "$out/var/tmp"

install -m755 "$busybox" "$out/bin/busybox"
install -m755 "$bash_bin" "$out/bin/bash"
install -m755 "$probe" "$out/usr/bin/s2q-bridge-probe"
for applet in $("$busybox" --list); do
    [ "$applet" = busybox ] || [ "$applet" = bash ] || [ -e "$out/bin/$applet" ] || ln -s busybox "$out/bin/$applet"
done
ln -s ../../bin/env "$out/usr/bin/env"

cat > "$out/etc/passwd" <<'EOF'
root:x:0:0:root:/root:/bin/sh
steamos:x:1000:1000:Steam OS user:/home/steamos:/bin/bash
EOF
cat > "$out/etc/group" <<'EOF'
root:x:0:
wheel:x:998:steamos
steamos:x:1000:
EOF
# ID=steamos so the app's installer accepts it (it refuses other systems);
# VARIANT_ID=test marks it as not a real Frame image.
cat > "$out/usr/lib-os-release" <<'EOF'
NAME="Steam2Quest test rootfs"
PRETTY_NAME="Steam2Quest test rootfs"
ID=steamos
ID_LIKE=arch
VARIANT_ID=test
VERSION_ID=0
BUILD_ID=test
EOF
mkdir -p "$out/usr/lib"
mv "$out/usr/lib-os-release" "$out/usr/lib/os-release"
ln -s ../usr/lib/os-release "$out/etc/os-release"

# A stand-in SteamVR, laid out like the Frame's. The session runs
# bin/linuxarm64/vrstartup, which starts vrserver in the background and exits,
# then bin/linuxarm64/vrcmd --background --waitforquit, which, as the real one
# does, fails unless a vrserver runs, and otherwise stays until SteamVR quits.
vr="$out/opt/steamvr/bin/linuxarm64"
mkdir -p "$vr"
cat > "$vr/vrstartup" <<'EOF'
#!/bin/sh
echo "stand-in vrstartup"
cd "$(dirname "$0")" && ./vrserver </dev/null >/dev/null 2>&1 &
EOF
cat > "$vr/vrserver" <<'EOF'
#!/bin/sh
mkdir -p /var/log/steam2quest/steamvr
echo "stand-in vrserver: driver steam2quest loaded, HMD activated (args: $*)" >> /var/log/steam2quest/steamvr/vrserver.txt
# As the real one does once a headset is active.
cd "$(dirname "$0")" && ./vrcompositor --hold </dev/null >/dev/null 2>&1 &
while :; do sleep 1; done
EOF
cat > "$vr/vrcompositor" <<'EOF'
#!/bin/sh
echo "stand-in vrcompositor: started" >> /var/log/steam2quest/steamvr/vrcompositor.txt
while :; do sleep 1; done
EOF
cat > "$vr/vrcmd" <<'EOF'
#!/bin/sh
for d in /proc/[0-9]*; do
    [ "$(cat "$d/comm" 2>/dev/null)" = vrserver ] || continue
    s=$(cat "$d/stat" 2>/dev/null)
    s=${s##*) }
    [ "${s%% *}" = Z ] && continue
    echo "stand-in vrcmd $*: attached"
    while :; do sleep 1; done
done
echo "stand-in vrcmd: no vrserver, and a background app does not start one"
exit 255
EOF
chmod 755 "$vr/vrstartup" "$vr/vrserver" "$vr/vrcompositor" "$vr/vrcmd"

if [ -n "$compositor" ]; then
    file -L "$compositor" | grep -q 'dynamically linked' || { echo "$compositor is not dynamically linked" >&2; exit 1; }
    install -m755 "$compositor" "$vr/vrcompositor"
    # The host's C library at the host's paths: its dynamic loader, libc and
    # libm, for the compositor and for libraries preloaded into it.
    interp=$(readelf -l "$compositor" | sed -n 's/.*program interpreter: \(.*\)\]$/\1/p')
    libc=$(ldd "$compositor" | awk '$1 == "libc.so.6" { print $3 }')
    [ -n "$interp" ] && [ -n "$libc" ] || { echo "no C library found for $compositor" >&2; exit 1; }
    for f in "$interp" "$libc" "${libc%/*}/libm.so.6"; do
        mkdir -p "$out${f%/*}"
        cp -L "$f" "$out$f"
    done
    # The unwinder that glibc's backtrace() loads, which the crash reporter
    # uses, as the Frame's image has it.
    gcc_s=$(gcc -print-file-name=libgcc_s.so.1 2>/dev/null || true)
    if [ -f "$gcc_s" ]; then
        cp -L "$gcc_s" "$out${libc%/*}/libgcc_s.so.1"
    else
        echo "no libgcc_s.so.1 found: the crash reporter will have no unwinder in the test rootfs" >&2
    fi
    echo "vrcompositor: $compositor, with $interp, $libc, libm.so.6 and libgcc_s.so.1"
fi

echo "test rootfs in $out ($(du -sh "$out" | cut -f1))"
