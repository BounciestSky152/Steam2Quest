#!/usr/bin/env bash
# Builds Mesa's Turnip Vulkan driver for the guest, with KGSL support.
#
# Horizon OS gives apps the Adreno GPU only through KGSL (/dev/kgsl-3d0), not
# the msm DRM driver the Steam Frame's own Mesa is built for. This Turnip
# speaks both, and is installed into the app's overlay (/opt/steam2quest/mesa
# in the guest). OpenGL then runs on it through the Frame's own Zink.
#
# Run it on aarch64 Linux with the same glibc as the guest or older (CI uses
# ubuntu-24.04-arm: glibc 2.39, like the Frame). Usage:
#
#   gpu/build-turnip.sh OUTDIR     # OUTDIR gets lib/ and share/ for the overlay
#
# Needs: meson >= 1.4, ninja, a C/C++ compiler, glslangValidator, python3 with mako and yaml,
# bison, flex, pkg-config, and the X11/Wayland/libdrm development packages.
#
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail

MESA_VERSION=25.2.8
MESA_SHA256=097842f3e49d996868b38688db87b006f7d4541e93ce86d2f341d8b3e7be7c93
MESA_URL="https://archive.mesa3d.org/mesa-$MESA_VERSION.tar.xz"
PREFIX=/opt/steam2quest/mesa   # where the overlay puts it in the guest

out=${1:?usage: build-turnip.sh OUTDIR}
mkdir -p "$out"
out=$(cd "$out" && pwd)
[ "$(uname -m)" = aarch64 ] || { echo "build-turnip.sh: run this on aarch64 Linux" >&2; exit 1; }

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

echo "== Mesa $MESA_VERSION"
curl -fsSL --retry 4 -o "$work/mesa.tar.xz" "$MESA_URL"
sum=$(sha256sum "$work/mesa.tar.xz" | cut -d' ' -f1)
echo "sha256 $sum"
if [ -n "$MESA_SHA256" ]; then
    [ "$sum" = "$MESA_SHA256" ] || { echo "checksum mismatch (expected $MESA_SHA256)" >&2; exit 1; }
else
    echo "warning: MESA_SHA256 is not set; not verifying the download" >&2
fi
tar -xJf "$work/mesa.tar.xz" -C "$work"
src="$work/mesa-$MESA_VERSION"

echo "== configure"
meson setup "$work/build" "$src" \
    --prefix="$PREFIX" --libdir=lib --wrap-mode=nodownload \
    -Dbuildtype=release -Db_ndebug=true -Dstrip=true \
    -Dplatforms=x11,wayland \
    -Dvulkan-drivers=freedreno -Dfreedreno-kmds=msm,kgsl \
    -Dgallium-drivers= -Dopengl=false \
    -Dgles1=disabled -Dgles2=disabled -Degl=disabled -Dglx=disabled -Dgbm=disabled \
    -Dllvm=disabled -Dvalgrind=disabled -Dlibunwind=disabled \
    -Dvideo-codecs= -Dbuild-tests=false

echo "== build"
ninja -C "$work/build"
DESTDIR="$work/root" meson install -C "$work/build" --no-rebuild
rm -rf "${out:?}"/*
cp -a "$work/root$PREFIX"/. "$out"/

lib="$out/lib/libvulkan_freedreno.so"
icd=$(ls "$out"/share/vulkan/icd.d/freedreno_icd*.json)
echo "== result"
ls -l "$lib" "$icd"
grep -q /dev/kgsl-3d0 "$lib" || { echo "the driver has no KGSL support" >&2; exit 1; }
echo "needs:"; readelf -d "$lib" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/  \1/p'
echo "highest glibc symbol version: $(objdump -T "$lib" | grep -o 'GLIBC_[0-9.]*' | sort -uV | tail -n1)"
echo "Mesa $MESA_VERSION ($sum)" > "$out/VERSION"
