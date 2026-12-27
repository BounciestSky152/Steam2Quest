# Architecture

Steam2Quest runs the Steam Frame's userland on a Quest 3 without root. The
Frame and the Quest 3 share a lot: both are Snapdragon XR headsets with
Adreno GPUs and aarch64 CPUs, both have inside-out tracking and two tracked
controllers. What differs is everything below the userland. This document
covers how each part of the Frame's stack is mapped onto what Horizon OS lets
an app do.

Facts about the Frame image here come from the image itself, through the
tests in `tools/s2q-image`, and from the unofficial
[frame-control](https://github.com/saphid/frame-control) notes
([recovery and images](https://github.com/saphid/frame-control/blob/main/docs/recovery-and-images.md),
[how the Frame works](https://github.com/saphid/frame-control/blob/main/docs/how-the-frame-works.md)).
Those notes describe a 0.3.0 image: kernel 6.18, glibc 2.39, Python 3.12,
SteamVR in `/opt/steamvr`, and gamescope running as an OpenVR backend.

## The mapping

| On the Steam Frame | On the Quest with Steam2Quest |
|---|---|
| Frame kernel (6.18) with msm DRM, systemd, cgroups, namespaces | The Quest's Android kernel. An app gets none of those. The guest runs under **PRoot**, which uses ptrace to translate paths and fake uid 1000 |
| Read-only btrfs `rootfs-A`, A/B slots | The tree is extracted once into app storage, writable (`runtime/rootfs`). `/home/steamos` and `/tmp` are separate bind-mounted directories |
| systemd user session | `s2q-session`, a bash script in the overlay (`/opt/steam2quest/session`). It sets up XDG dirs and a D-Bus session bus, registers the driver, then starts SteamVR and Steam the way the image's `steamvr.service`, `steam.service` and `gamescope-session` do. It runs their setup steps (`steamvr_first_init.sh`, the launch wrapper's `gfx.txt`, `RUNSTEAM.sh`) and applies their environment (`mesavars.sh`, `steam.service`'s `Environment=` lines). It leaves out what only fits the Frame: its own GPU driver choice, CPU masks, systemd scopes and health checks. It logs the units' lines so differences show up |
| Adreno 750 through **msm DRM**; Mesa Turnip + Zink | The Quest's Adreno 740 is reached through **KGSL** (`/dev/kgsl-3d0`), the interface Qualcomm's Android driver uses. The Frame's Mesa can't use KGSL, so a Turnip build with the KGSL backend is dropped in at `/opt/steam2quest/mesa` (see [GPU](#gpu)) |
| Frame panels driven by `vrcompositor` in direct mode | No display for the guest. `vrcompositor`'s output is captured by a Vulkan layer and shown in the app's OpenXR projection layer (see [Frames](#frames)) |
| Frame tracking driver | `driver_steam2quest`: head pose from OpenXR's `VIEW` space in `STAGE` space, forwarded over the [bridge](#the-bridge) |
| Frame controllers | Touch controllers, reported as `controller_type` `oculus_touch` so the Touch bindings games already ship apply |
| `steamvr-health-check`, `steam-health-check --repair-now` (in `/usr/share/deckard` on the 0.3.0 image) | **Disabled.** After three failed SteamVR starts these delete `~/.local/share/Steam`. They are bind-mounted over with a no-op (`ProotCommand.NEUTRALIZED`). `steam-health-check` is also what unpacks the OS's Steam client (`/usr/lib/steam/steam.tar.zst`) into `~/.local/share/Steam`; `s2q-session` does that part itself, once, when there is no Steam yet |
| Lepton (Android 11 in a podman container) | Not needed: the Quest already runs Android apps |
| NetworkManager, systemd-resolved | Android owns the network. The app writes `/etc/resolv.conf` from Android's DNS servers before each start |
| PipeWire to the Frame's speakers | Not done yet ([roadmap](ROADMAP.md)) |
| Frame kernel modules, firmware, `/boot` | Left out of the bundle by default |

## Processes

```
app process (uid u0_aXX)
├─ MainActivity               2D panel: install, start/stop, session log
├─ ImmersiveActivity          NativeActivity → libs2q_xr.so
│   ├─ OpenXR session         GLES, STAGE space, 90 Hz when offered
│   ├─ status panel           session state and log, until SteamVR's first frame
│   └─ BridgeServer           files/bridge/bridge.sock + memfd region
└─ SessionService             foreground service, wake lock
    └─ libproot.so            (from nativeLibraryDir)
        └─ /usr/bin/env -i … /bin/bash /opt/steam2quest/session/s2q-session
            ├─ dbus-daemon --session
            ├─ select_steamvr.sh bin/linuxarm64/vrstartup → vrserver (loads driver_steam2quest)
            │                                               vrcompositor (loads capture layer)
            ├─ select_steamvr.sh bin/linuxarm64/vrcmd --background --waitforquit
            └─ gamescope --allow-deferred-backend --backend openvr -- select_steam.sh RUNSTEAM.sh
```

SteamVR starts as the Frame's `steamvr.service` starts it. `vrstartup` starts
vrserver. Then `vrcmd --background --waitforquit` attaches to it and stays
until SteamVR quits. A background client such as `vrcmd` or gamescope never
starts vrserver itself; it fails with error 121 instead. So the session
counts SteamVR as up only once `vrcmd` stays attached. If the Frame's
`select_steamvr.sh` fails, the session runs the tools directly from
`/opt/steamvr`.

Android 10 and newer won't `exec()` files in app storage for apps targeting
API 29+. So PRoot ships as `lib/arm64-v8a/libproot.so` and
`libproot-loader.so`, which Android extracts to `nativeLibraryDir`
(`useLegacyPackaging = true`). That is the only place an app may exec from.
Guest programs are never exec'd directly: PRoot's loader maps them.

The rest of what desktop programs expect and an Android app doesn't have:
- **System V IPC.** Android's kernel is built without it. PRoot emulates
  shared memory, semaphores and message queues (`--sysvipc`), with one
  namespace for the whole session, so an X server attaches its clients'
  MIT-SHM segments.
- **Some of `/proc`.** SELinux keeps `/proc/stat` and a few others from
  apps. Before each start, `ProcStandIns` writes a stand-in for each one the
  app can't read: CPU lines, boot time and kernel release for this device.
  PRoot binds them over the real ones; the ones it can read stay real.
- **What else works** is for `s2q-env-check` to say: at each start it tries
  the system calls, devices and files SteamVR and Steam use, and writes
  `env-check.txt`.

Termux's distribution launcher does the first two the same way.

Android 12 and newer can kill an app's child processes (the "phantom process"
limit). A full Steam session runs dozens of them. See
[BUILDING.md](BUILDING.md#headset-setup) for the `adb` settings that lift
the limit. DroidDeck documents the same requirement.

### Storage layout

`RuntimeLayout` (in `android/core`) defines it:

| App storage (`filesDir/…`) | Guest path |
|---|---|
| `runtime/rootfs` | `/` |
| `home` | `/home/steamos` |
| `tmp` | `/tmp` |
| `shm` | `/dev/shm` |
| `run-user` | `/run/user/1000` (mode 0700) |
| `bridge` | `/run/steam2quest` |
| `overlay` | `/opt/steam2quest` (session script, no-op, driver, optional Mesa/layer) |
| `etc/resolv.conf` | `/etc/resolv.conf` |
| `logs` | `/var/log/steam2quest` (capture, stand-in display, crash and environment logs) |
| `logs/session.log` | the same; PRoot's stdout and stderr |
| `proc/stat`, … | `/proc/stat`, … (stand-ins for the files Android hides) |

Installing unpacks into `runtime/rootfs.partial`, then swaps it in with a
rename, so an interrupted install never leaves a half-written runtime. Hard
links fall back to copies, because Android app storage refuses them. Paths
that would escape the tree are refused.

## The bridge

`bridge/include/s2q/bridge.h` is the whole protocol. Both ends are aarch64
LP64: bionic on the host, glibc in the guest.

- The app listens on a `SOCK_SEQPACKET` Unix socket in its own storage. PRoot
  makes it visible in the guest at `/run/steam2quest/bridge.sock`. The server
  accepts only peers with its own uid (`SO_PEERCRED`). The guest runs as the
  app's uid, and only pretends to be 1000.
- On connect the server sends `HELLO` with a **memfd** attached (`SCM_RIGHTS`).
  Both sides map it. It holds:
  - host state, display description and tracking, each under a seqlock
    (written by the host);
  - a single-producer single-consumer haptics ring (written by the driver);
  - up to four frame slots for pixels, with a FREE → WRITING → READY →
    READING state machine, written by the capture layer.
- Messages after that are only wake-ups (`TRACKING`, `DISPLAY`, `HAPTIC`,
  `FRAME_READY`, `STATE`). The data is always in shared memory.
- All times are `CLOCK_MONOTONIC` nanoseconds. That clock is shared because
  PRoot guests use the host kernel. The app converts `XrTime` with
  `XR_KHR_convert_timespec_time`.
- Everything the guest writes is untrusted. The host uses its own frame
  offsets, copies slot metadata once, and rejects non-finite or
  non-normalized poses.

`s2q-bridge-sim` plays the host side on a Linux PC with synthetic motion, so
the driver can be developed without a headset.

## Tracking and input

The app locates `VIEW`, both grip spaces and both aim spaces in `STAGE` (or
`LOCAL` when there's no boundary) at the frame's predicted display time. It
publishes them with velocities, sync'd action states and the time they
describe. The driver turns each into a `DriverPose_t`:

- OpenXR and OpenVR use the same axes (right-handed, +Y up, −Z forward), so
  positions pass straight through. Quaternions are reordered from x,y,z,w.
- OpenXR angular velocity is in the base space. OpenVR wants it in the
  device frame, so it is rotated by the inverse orientation.
- `poseTimeOffset` comes from the difference between the pose time and now,
  so SteamVR's own prediction lines up.
- Poses go invalid when the app stops sending (500 ms) or disconnects.

Touch controls map to the `oculus_touch` input profile: A/B/X/Y click and
touch, trigger value/touch/click, grip value/click, thumbstick
x/y/click/touch, thumbrest touch, and haptics. The left menu button is
SteamVR's system button. Horizon OS keeps the right Meta button.

## GPU

The Frame's Mesa talks to the Adreno through the upstream msm DRM driver. The
Quest kernel exposes Qualcomm's KGSL instead, which an app can open for GPU
work. Turnip, Mesa's Vulkan driver for Adreno, supports KGSL as a build-time
backend (`-Dfreedreno-kmds=kgsl`). Projects that run desktop Linux on Android
phones use the same approach.

How it's done:

- `gpu/build-turnip.sh` builds Turnip from a pinned Mesa release with both
  backends (`-Dfreedreno-kmds=msm,kgsl`) and the X11 and Wayland WSI. CI
  builds it natively on an aarch64 runner with glibc 2.39, the same as the
  Frame's, and the APK carries it in `overlay/mesa`. It hasn't run on an
  Adreno GPU yet.
- When `/dev/kgsl-3d0` exists, `s2q-session` points `VK_ICD_FILENAMES` at it
  and sets `MESA_LOADER_DRIVER_OVERRIDE=zink`. The Frame's own Mesa then runs
  OpenGL through Zink on top of this Turnip, so no OpenGL driver is shipped.
- KGSL has no DRM render node. gamescope's Xwayland therefore runs without
  glamor or DRI3, and its Wayland server offers no dma-buf protocol. Turnip's
  normal window path needs one of the two, so the session sets
  `MESA_VK_WSI_DEBUG=sw`. Windows then get each frame through the CPU: shared
  memory for Wayland, PutImage for X11. That covers Vulkan and Zink windows,
  for example Steam's own. SteamVR's compositor draws to the stand-in display
  and gamescope to SteamVR's overlays, so neither goes through a window.
- Before SteamVR starts, `s2q-vk-probe` checks the driver: a device, a fill
  of a buffer on the GPU read back by the CPU, and memory exported as a
  dma-buf (or an opaque fd) and imported again, the way textures go from one
  process to another. It loads the guest's own `libvulkan.so.1`, with the
  capture layer as every program but vrcompositor sees it, and the crash
  reporter, so a crash in the driver says where. Its summary goes to the
  session log, and the panel's GPU step shows whether the work ran.
- Turnip on KGSL passes semaphores and fences to other processes only as
  sync files: it has no DRM sync objects behind them, so no opaque fds, and
  its timeline semaphores are emulated in the process and can't be passed at
  all. Memory is passed as dma-bufs from the dma-buf heap. `s2q-vk-probe`
  checks each way and passes a semaphore as a sync file. The capture layer
  logs each way vrcompositor asks about, creates, imports and exports
  (`sharing:` lines in `capture.log`), so a failed import of a client's
  semaphore or picture has a name.
- `s2q-image` reports whether the image's own Turnip was built with KGSL and
  whether its Mesa has Zink (`gpu` in the bundle manifest).
- Adreno 740 (Quest 3) vs 750 (Frame): Turnip supports both. Pipeline caches
  from the Frame won't be reused, which is expected.

The app's own OpenXR rendering uses Qualcomm's GLES driver as normal. The two
drivers share the GPU through the kernel the same way two Android apps do.

## Frames

The capture layer (`layer/`, `VK_LAYER_S2Q_capture`) carries frames from
`vrcompositor` to the bridge. It is tested on lavapipe but has not met the
real `vrcompositor` yet.

On Linux, `vrcompositor` drives the headset in **direct mode**. It finds the
HMD's display (`VK_KHR_display`, and `VK_EXT_acquire_xlib_display` or
`VK_EXT_acquire_drm_display` to take it from the desktop) and presents its
final eye images there. The guest has no such display, so the layer stands in
for one, the way ALVR's Linux layer does:

1. **A virtual display.** It answers every way of finding a display
   (`vkGetPhysicalDeviceDisplay[Plane]Properties[2]KHR`, mode and plane
   queries, `vkGetRandROutputDisplayEXT`, `vkGetDrmDisplayEXT`) with one
   display sized like the Quest's (both eyes side by side) at its refresh
   rate. Acquiring that display succeeds, and so does creating a display-plane
   surface on it. The instance extensions involved are provided by the layer,
   so this works on a driver that has none of them. The driver isn't even
   asked for them (`VK_KHR_display`, `VK_KHR_get_display_properties2`,
   `VK_EXT_direct_mode_display` and both acquire extensions). This matters
   on the Quest: Turnip on KGSL gives no GPU to an instance that enabled
   `VK_KHR_display`. The loader still offers their functions, because it goes
   by what the application asked for. The session loads the layer into every
   Vulkan program, and it acts only in `vrcompositor`. Elsewhere on KGSL, it
   leaves the same extensions out, so a program that asks for them gets the
   GPU and no display, and `capture.log` names it. `layer/tests/kgsl_icd.c`
   stands in for that driver in the tests.
2. **Owned swapchains.** Swapchains on that surface are made of ordinary
   images the layer creates. Acquire hands them out in turn and signals the
   app's semaphore or fence on a queue. Presents are paced the way the
   display's own swapchain would pace them (`present_timeline.h`), on the
   Quest's vblank clock. In FIFO mode a presented image is shown at its
   vblank, after the ones queued before it. The image it replaces is free
   again at that vblank, and acquire waits for it. So a compositor that
   renders as fast as its swapchain allows runs at the display's rate, as
   it would on the Frame, instead of competing for the GPU with the Quest's
   own compositor. Mailbox and immediate presents don't wait. The layer
   handles the present features Mesa's drivers offer, so none of them
   reaches the driver with a swapchain it doesn't know:
   - present IDs and `vkWaitForPresentKHR`, which returns at the vblank
     that shows the present;
   - present fences, image release and per-present mode switches from
     `VK_EXT_swapchain_maintenance1`;
   - HDR metadata, which the virtual display ignores.
3. **Capture on present.** When an image is acquired, the layer records the
   Quest's head pose from the bridge. On present it waits for the app's
   rendering, blits the image into an RGBA8 staging image (this also swaps
   BGRA, and scales if sizes differ), and copies it to a host-visible buffer.
   Then it writes it into a free bridge frame slot with that pose and sends
   `FRAME_READY`. The bytes are kept as presented: sRGB-encoded either way.
4. **vblank.** `VK_EXT_display_control` is emulated: display events are
   fences that signal at the Quest's next vsync, derived from the host's
   predicted display times. The vblank counter follows the same clock.

If `vrcompositor` uses **extended mode** instead, rendering into a desktop
window (driver setting `displayMode: "window"`), the layer captures any window
swapchain the size of the headset. It adds `TRANSFER_SRC` to the images, then
lets the real present go ahead after its copy.

The layer is an implicit layer. The session script installs its manifest in
`~/.local/share/vulkan/implicit_layer.d` and enables it with `S2Q_CAPTURE=1`.
It only acts in the process named by `S2Q_CAPTURE_PROCESS` (`vrcompositor`)
and passes everything through elsewhere. It serializes queue submissions on
the queues it uses and logs every display path it is asked for to
`capture.log`. Which path the Frame's `vrcompositor` takes is the first thing
to read there on a headset. Once frames flow, both the layer and the app log
how many pass every 10 s, how long each took and what a sample of the
picture holds (`s2q/frame_stats.hpp`), so a black headset shows on which
side of the bridge the picture is lost.

The driver reports identity distortion, so `vrcompositor` output is the
undistorted eye images. The Quest compositor then does the lens correction.

**On the host**, already written (`xr_main.cpp`): each frame the app takes the
newest READY slot, uploads it to a staging texture, and blits it into a
double-wide OpenXR swapchain with Y flipped. It submits a projection layer
whose views are posed at the **frame's** head pose composed with the eye
offsets, not the current one. The Quest compositor's timewarp then corrects
for head motion since SteamVR rendered. When no new frame has arrived it
resubmits the last one. Before the first frame it shows a status panel
instead: the session's state, a line of steps from the bridge to SteamVR's
frames (each done, failed or not reached yet, from the session's
`progress.txt`), and the newest lines of its log. `ImmersiveActivity.drawStatus`
draws it about once a second, on a head-locked quad layer 1.5 m ahead.

**Cost.** At the Quest 3's recommended size, about 2 × 1680 × 1760 RGBA, a
frame is about 23 MB. 90 Hz through a CPU copy and a texture upload is about
2 GB/s each way. That is fine for bring-up but not for play. The
[roadmap](ROADMAP.md) replaces it with shared GPU buffers: an
`AHardwareBuffer` allocated by the app, passed to the guest as a dma-buf, and
imported by Turnip-KGSL, with GPU fences instead of slot states.

## The stand-in display

The Frame's `vrcompositor` most likely owns its panels through DRM/KMS. It
would open the display device, find the headset's connector, and take the
display through `VK_EXT_acquire_drm_display`. That is inferred, not yet seen:
`drm.log` and `frame-facts.txt` from a headset run will show it. Horizon OS
gives apps no DRM device, and the guest shares the host's `/dev`.
`libs2q_drm.so` (`layer/src/drm_*`) stands in for one. It does not touch the
kernel or the host.

- **Loading.** The session preloads it (`LD_PRELOAD`) into SteamVR's
  processes. It is inert except in those named by `S2Q_DRM_PROCESS`
  (`vrcompositor` and `vrserver`). A preloaded library that does not load
  stops every process it is in, so the session first starts a program with
  it. If that fails, the session logs why and leaves it out. Then
  `s2q-drm-probe` looks at the device through the kernel interface alone, in
  a process the stand-in is active in. Its one line goes into the session
  log: the node, the driver, the connector and its mode, and the vblank
  interval.
- **Files.** In an active process it writes a small tree under `/tmp`:
  - `/dev/dri/card0` and `renderD128`;
  - `/dev/char/226:*`;
  - a platform device in `/sys/devices/platform/s2q-display`, with its
    `drm/` directory, connector files and `uevent`;
  - `/sys/class/drm` and `/sys/dev/char/226:*`.

  The library hooks libc's file calls: `open`, `stat` and `statx`, `access`,
  `readlink`, `realpath`, `opendir`, `scandir`, `glob`, `fopen` and `inotify`.
  Those paths go to the tree, so libdrm's device discovery finds a platform
  device with a primary and a render node. `stat` reports the nodes as
  character devices 226:0 and 226:128.
- **The device.** Opening a node gives a descriptor of an emulated `msm`
  device. The library answers its DRM ioctls the way the kernel does,
  including the error codes and copy-out rules:
  - one DSI connector, encoder, CRTC and primary plane;
  - the immersive view's mode (both eyes side by side, at its refresh rate)
    and an EDID with the driver's vendor and product IDs;
  - legacy and atomic modesetting, with `IN_FORMATS` and out-fences;
  - dumb buffers, PRIME import and export, and framebuffers;
  - vblank waits and events, CRTC sequences and page flips, on the host's
    display clock;
  - master, leases and the render node.

  Driver-specific ioctls fail, and the first few are logged.
- **Vulkan.** In the same process, the capture layer reports the nodes'
  numbers through `VK_EXT_physical_device_drm`. A compositor that matches its
  GPU to the DRM device finds the Turnip device. `vkGetDrmDisplayEXT` on the
  device's descriptor gives the layer's virtual display.

What `vrcompositor` does with the device goes to `drm.log`:
- every ioctl it uses, once;
- each capability it asks about;
- its modesets, its first framebuffers and atomic commits;
- leases;
- DRM calls on descriptors that are not the stand-in's.

If it presents through `VK_KHR_display`, the capture layer has its frames. If
it flips framebuffers itself, the log shows which, and the next step is to
capture them there.

The session preloads a second library with it, the crash reporter
(`libs2q_crash.so`). If a SteamVR process crashes or aborts, it writes to
`crash.log` where: the signal and its cause, the registers that point into
code, and a backtrace, each address as a file and an offset. Then the signal
goes on as it would have without it, to a handler the program installed
before or to the default action. It takes no signal that the program
handles itself.

## Legal and safety notes

- No Valve files are in this repository, the APK, or CI artifacts. The SteamVR
  driver and protocol are original. `openvr_driver.h` is Valve's
  BSD-licensed header.
- The bundle stays in the app's private storage. The bridge accepts only the
  app's own uid.
- Steam's install is protected from the Frame's "repair" tools, as described
  above.
