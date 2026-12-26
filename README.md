# Steam2Quest

Run the **Steam Frame's operating system** on a **Meta Quest 3** as an
ordinary app. It works like [DroidDeck](https://github.com/Droid-Deck/DroidDeck):
the Linux userland runs inside an Android app under PRoot, with no root and
no flashing. The difference is that Steam2Quest runs Valve's own aarch64
SteamOS build for the Frame (`VARIANT_ID=vr`), with its own SteamVR, rather
than a distribution assembled from other parts.

Inside that userland, SteamVR sees the Quest as its headset. A SteamVR driver
reports the Quest's head tracking, Touch controllers and display, and the
app's OpenXR view shows what SteamVR renders.

> **Status: early.** Every piece now exists and is tested as far as it can be
> without a Quest: the image tool, bridge, SteamVR driver, PRoot for Android,
> the compositor capture layer, the stand-in display, a KGSL Turnip build and
> the app itself. On a Quest 3 so far:
> - the runtime installs and PRoot runs;
> - Turnip sees the GPU;
> - the bridge carries head and controller tracking;
> - Steam unpacks.
>
> **SteamVR has not shown a frame yet.** See [docs/ROADMAP.md](docs/ROADMAP.md).

## Bring your own image

Steam2Quest contains **no Valve software** and never will. You download the
Steam Frame recovery image from Valve yourself and convert it on your own
computer. The app only installs the bundle you give it. Steam, SteamVR,
SteamOS and Steam Frame are trademarks of Valve Corporation. This project is
not affiliated with Valve or Meta.

## How it fits together

```
 Quest 3 (Horizon OS)
 ┌────────────────────────────────────────────────────────────────────────┐
 │ Steam2Quest app                                                        │
 │  MainActivity ── installs the runtime bundle                           │
 │  SessionService ── PRoot ──► Steam Frame userland (aarch64 SteamOS)    │
 │                              ├ s2q-session (stands in for systemd)     │
 │                              ├ vrserver + driver_steam2quest ◄──┐      │
 │                              ├ vrcompositor + capture layer ◄───┤      │
 │                              └ gamescope + Steam                │      │
 │  ImmersiveActivity (OpenXR) ── bridge: socket + shared memory ──┘      │
 │     tracking, input ─► · ◄─ frames, haptics                            │
 └────────────────────────────────────────────────────────────────────────┘
```

| Directory | What it is |
|---|---|
| [`tools/s2q-image`](tools/s2q-image) | Python tool: Frame recovery image → runtime bundle (no root needed) |
| [`bridge`](bridge) | Shared-memory protocol between the app and the guest, with a headset simulator |
| [`driver`](driver) | SteamVR driver (`driver_steam2quest`) that runs inside the guest |
| [`layer`](layer) | Vulkan layer that carries `vrcompositor`'s output to the app |
| [`gpu`](gpu) | Build of Mesa's Turnip with KGSL, the Quest's GPU interface |
| [`android`](android) | The Quest app: installer, PRoot session, OpenXR host |
| [`docs`](docs) | [Architecture](docs/ARCHITECTURE.md), [building](docs/BUILDING.md), [roadmap](docs/ROADMAP.md) |

## Quick start (for testers with a Quest 3 in developer mode)

1. Download the Steam Frame USB recovery image (`steamframe-oobe-repair-*.img.bz2`) from Valve.
2. Build a bundle on a Linux machine (or WSL2):
   ```bash
   cd tools/s2q-image
   sudo python3 -m s2q_image bundle ~/Downloads/steamframe-oobe-repair-*.img.bz2 -o steamframe-runtime.tar.gz
   ```
   Use sudo: the Frame's image has compressed files that only the kernel reads
   correctly, and as root the tool loop-mounts it. Without root it falls back to
   `btrfs restore`, which fails on them. For the 0.3.0 image the bundle is about
   3.8 GB and unpacks to about 8.5 GB on the headset.
3. Install the APK (from CI artifacts, or [build it](docs/BUILDING.md)) and copy the bundle over:
   ```bash
   adb install -r app-debug.apk
   ```
   ```bash
   adb push steamframe-runtime.tar.gz /sdcard/Download/
   ```
4. Open **Steam2Quest** in the headset. Tap **Install runtime…**, pick the bundle, then tap **Start**.
   The install needs about 13 GB free. Afterwards you can delete the bundle from Download.

## Verified so far

| Piece | How it was checked |
|---|---|
| Image → bundle | Unit and end-to-end tests on synthetic Frame-layout GPT and btrfs images, with and without root |
| Bundle install on Android | The Kotlin extractor unpacks a real `s2q-image` bundle (hard links, PAX names, UTF-8, absolute symlinks) in JVM tests |
| Bridge | Handshake, tracking seqlock under load, haptics, frame slots and disconnects, also under ASan/UBSan |
| SteamVR driver | The real `.so` is loaded by a stand-in `vrserver` that checks devices, display setup, poses, input, haptics and reconnects. It cross-builds for `linuxarm64` |
| PRoot | Built with the NDK in CI. On Linux it runs the real session script in a test rootfs as `steamos` (uid 1000), reaches the bridge, and neutralizes the health check |
| Capture layer | Tested on Mesa's lavapipe against a real bridge: virtual display, frames checked pixel by pixel with their head poses, vblank timing, window capture. Also under ASan/UBSan |
| Turnip | Built for aarch64 with KGSL in CI. Never run on an Adreno GPU |
| Quest app | Builds in CI. On an Android 12 emulator (x86_64, SELinux enforcing) the app installs an `s2q-image` bundle and runs the session script under PRoot as `steamos`, and a self-test inside the guest passes. Not yet run on a headset |

## License

GPL-3.0-or-later, the same as DroidDeck. `third_party/openvr` is BSD-3-Clause (Valve).
