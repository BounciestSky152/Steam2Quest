# Building

CI (`.github/workflows/build.yml`) builds and tests everything on every push,
including PRoot inside a test rootfs on Linux and the whole app on an Android
emulator. It uploads the debug APK (`steam2quest-debug-apk`) and the aarch64
guest pieces (`driver-steam2quest-linuxarm64`, `capture-layer-linuxarm64`,
`guest-bin-linuxarm64`, `turnip-linuxarm64`) as artifacts. To build locally:

## Image tool

Needs Python 3.9 or newer. The tests also want `btrfs-progs` and `zstd`.

```bash
cd tools/s2q-image && python3 -m unittest discover -s tests -v
```

## Bridge and driver (Linux)

On Debian or Ubuntu, this installs the compilers for this section and the
next (the aarch64 cross compiler is for the headset builds):

```bash
sudo apt install cmake ninja-build g++ g++-aarch64-linux-gnu libvulkan-dev mesa-vulkan-drivers libdrm-dev pkg-config
```

```bash
cmake -S driver -B build/x86 -G Ninja && cmake --build build/x86 && ctest --test-dir build/x86 --output-on-failure
```

For the headset (the Steam Frame userland is aarch64):

```bash
cmake -S driver -B build/arm64 -G Ninja -DCMAKE_BUILD_TYPE=Release -DS2Q_STATIC_TOOLS=ON -DCMAKE_TOOLCHAIN_FILE="$PWD/cmake/aarch64-linux-gnu.cmake" && cmake --build build/arm64
```

The driver folder ends up in `build/arm64/steam2quest/`. To try the driver
with SteamVR on a Linux PC, without a headset, run the simulator and register
the x86-64 build:

```bash
./build/x86/bridge/s2q-bridge-sim --socket /tmp/s2q.sock
```

```bash
~/.steam/steam/steamapps/common/SteamVR/bin/vrpathreg.sh adddriver "$PWD/build/x86/steam2quest"
```

Then point the driver at the simulator's socket. Either start SteamVR with
`S2Q_BRIDGE_SOCKET=/tmp/s2q.sock` in its environment, or set
`"driver_steam2quest": { "socketPath": "/tmp/s2q.sock" }` in
`steamvr.vrsettings`.

## Compositor capture layer (Linux)

The layer (`layer/`) is a Vulkan layer for SteamVR's `vrcompositor`. Its test
runs on Mesa's software Vulkan driver (lavapipe, from `mesa-vulkan-drivers`),
so it needs no GPU. The same directory builds the stand-in display
(`libs2q_drm.so`, see
[ARCHITECTURE.md](ARCHITECTURE.md#the-stand-in-display)). Its tests drive it
through the real libdrm (`libdrm-dev`):

```bash
cmake -S layer -B build/layer -G Ninja && cmake --build build/layer && ctest --test-dir build/layer --output-on-failure
```

For the headset:

```bash
cmake -S layer -B build/layer-arm64 -G Ninja -DCMAKE_BUILD_TYPE=Release -DS2Q_LAYER_TESTS=OFF -DCMAKE_TOOLCHAIN_FILE="$PWD/cmake/aarch64-linux-gnu.cmake" && cmake --build build/layer-arm64
```

The layer, its manifest and `libs2q_drm.so` end up in
`build/layer-arm64/layer/`.

## Turnip (GPU driver for the guest)

`gpu/build-turnip.sh` builds Mesa's Vulkan driver for Adreno with KGSL
support. It has to run on aarch64 Linux whose glibc is no newer than the
Frame's (2.39), for example Ubuntu 24.04 on an arm64 machine; CI uses GitHub's
`ubuntu-24.04-arm` runner. The CI job lists the packages it needs.

```bash
gpu/build-turnip.sh build/turnip
```

## Quest app

Needs JDK 17 and the Android SDK, with NDK and CMake 3.22.1 (Android Studio
installs them on first sync). The Gradle wrapper is in `android/`.

The APK carries the aarch64 guest pieces built above, and PRoot (below):

```bash
mkdir -p android/app/src/main/assets/guest/driver && cp -r build/arm64/steam2quest android/app/src/main/assets/guest/driver/
```

```bash
mkdir -p android/app/src/main/assets/guest/layer && cp -r build/layer-arm64/layer/. android/app/src/main/assets/guest/layer/
```

```bash
mkdir -p android/app/src/main/assets/guest/mesa && cp -r build/turnip/. android/app/src/main/assets/guest/mesa/
```

The guest tools come from the same arm64 build (`-DS2Q_STATIC_TOOLS=ON` makes
them static, so they run in any guest):

```bash
mkdir -p android/app/src/main/assets/guest/bin && cp build/arm64/bridge/s2q-bridge-probe android/app/src/main/assets/guest/bin/
```

```bash
cd android && ./gradlew :core:test :app:assembleDebug
```

`android/core` is plain JVM code with no Android dependency. Its tests run
without the SDK:

```bash
cd android && ./gradlew -Ps2q.coreOnly :core:test
```

### PRoot

`android/proot/build-proot.sh` builds Termux's PRoot (pinned to a release)
with the NDK, against a static talloc, and installs it into the app:

```
android/app/src/main/jniLibs/arm64-v8a/libproot.so          # the proot executable
android/app/src/main/jniLibs/arm64-v8a/libproot-loader.so   # its loader
```

They're named `lib*.so` only so the package manager extracts them to
`nativeLibraryDir`, the one place Android lets an app exec from. The build
needs the NDK (`ANDROID_NDK_HOME`) and GNU awk:

```bash
android/proot/build-proot.sh arm64-v8a
```

Add `x86_64` to also build for the emulator (then build the APK with
`-Ps2q.abis=arm64-v8a,x86_64`). Without PRoot, the app says so and won't start
a session.

## Headset setup

1. Turn on developer mode for the headset in the Meta Horizon phone app.
2. Install the APK:
   ```bash
   adb install -r app-debug.apk
   ```
3. Android 12 and newer can kill an app's child processes beyond a small
   limit (32, across all apps). A Steam session needs many. These settings
   lift the limit on stock Android 12L–14. Horizon OS has not been checked yet:
   ```bash
   adb shell settings put global settings_enable_monitor_phantom_procs false
   ```
   ```bash
   adb shell device_config set_sync_disabled_for_tests persistent
   ```
   ```bash
   adb shell device_config put activity_manager max_phantom_processes 2147483647
   ```
   To check them, the first should print `false` and the second
   `2147483647`:
   ```bash
   adb shell settings get global settings_enable_monitor_phantom_procs
   ```
   ```bash
   adb shell device_config get activity_manager max_phantom_processes
   ```
   When the limit kills something, the system log says so:
   ```bash
   adb logcat -d | grep -i phantom
   ```
   The session log counts the app's processes (`processes in this app: N`),
   and the app's window and the headset panel say when Android killed the
   session.
4. Copy your bundle over and install it from the app:
   ```bash
   adb push steamframe-runtime.tar.gz /sdcard/Download/
   ```
5. To read the session log while it runs:
   ```bash
   adb shell run-as io.github.bounciestsky152.steam2quest tail -f files/logs/session.log
   ```
   For the app's own log (OpenXR, bridge):
   ```bash
   adb logcat -s Steam2Quest
   ```
6. To send someone everything at once, tap **Save report** in the app's
   window. It writes `Download/steam2quest-report.txt`. The file holds:
   - the build and the device;
   - the session log, SteamVR's logs, the capture log and the stand-in
     display's log;
   - the frame facts (see below);
   - the names of the frame pictures, if there are any (see Frame pictures);
   - the app's processes when you saved it: whether vrserver and
     vrcompositor were still running, and which started which;
   - the app's own log.

   Get it with:
   ```bash
   adb pull /sdcard/Download/steam2quest-report.txt
   ```
   The app's window and the headset panel both show which build is
   installed (`Build abc1234`). The session log names it at each start.

## What SteamVR needs (frame facts)

`s2q-frame-facts` reads the Frame's SteamVR binaries and lists what they
expect from their surroundings. It runs nothing, and it prints only names and
short messages:
- the libraries and functions they use;
- the Vulkan extensions and OpenVR interfaces they name;
- the devices and system files they mention;
- the environment variables, Wayland interfaces and D-Bus names in them;
- their messages about displays and about what they require.

That shows how `vrcompositor` reaches the headset's display: a Vulkan display
(`VK_KHR_display`), a DRM device, a Wayland DRM lease or X11 RandR.

The session runs it in the background once per SteamVR build, into
`files/logs/frame-facts.txt`. On a computer, it reads a runtime bundle
without unpacking it (Python 3 only, nothing to install):

```bash
python3 android/app/src/main/assets/guest/session/s2q-frame-facts steamframe-runtime.tar.gz -o frame-facts.txt
```

It also reads a root filesystem, such as a mounted image (`--steamvr` if
SteamVR is not in `/opt/steamvr`):

```bash
python3 android/app/src/main/assets/guest/session/s2q-frame-facts /mnt/frame-root -o frame-facts.txt
```

## The test picture

The test picture checks the way from the guest to the headset's display on
its own, without SteamVR: the bridge, the frame copy, and how the immersive
view places the picture. Turn it on, then stop and start the session:

```bash
adb shell "run-as io.github.bounciestsky152.steam2quest sh -c 'mkdir -p files/home/.config/steam2quest && echo S2Q_TEST_PICTURE=1 >> files/home/.config/steam2quest/session.conf'"
```

It stands in the room where your head pointed when it started. What to check,
one eye closed at a time:
- The left eye sees `LEFT` and the right eye `RIGHT`, the right way up and not
  mirrored.
- The ring around the cross looks round, not oval.
- The squares under `R`, `G` and `B` are red, green and blue, in that order.
- The grey ramp below them runs evenly from black to white, without bands
  or a long black stretch.
- `FRAME` keeps counting up, about 30 a second.

The session log has `showing the test picture`, and the probe's lines:
`test picture WxH` (the immersive view's frame size), `first frame sent`,
then a count every 10 s. The
app's frame line (`SteamVR frames: … poses … old when shown`) measures the
way's latency here too. To go back to SteamVR, remove the line from
`session.conf` (see Session overrides).

## Reading the session log

The headset panel's top line shows how far the session got, one step at a
time. A green dot is done, a red one failed, an open one not reached yet:

| Step | Done when |
|---|---|
| Bridge | The guest reached the immersive view and read live tracking from it (`probe: tracking ok`). |
| GPU | The GPU driver made a device and ran a piece of work on the GPU (`s2q-vk-probe`). |
| SteamVR | `vrcmd` attached to a running `vrserver`. |
| Our driver | `vrserver` loaded `driver_steam2quest.so`. |
| Compositor | `vrserver` started `vrcompositor`. It turns red if it stops. |
| Capture layer | `vrcompositor` loaded our layer. |
| Frames | The headset shows SteamVR's frames. It turns red if they stop. |

With the test picture, the steps are Bridge, Test picture and Frames. The
first red step is where to look in the log. The session also writes them to
`logs/progress.txt`, and the report includes it.

Each session starts with lines about the guest's surroundings and its GPU:

| Line | What it means |
|---|---|
| `PRoot: System V IPC emulated; /proc stand-ins: /proc/stat /proc/vmstat … (Android keeps them from apps)` | Android's kernel has no System V IPC, which X servers and their clients use for shared memory (MIT-SHM), so PRoot emulates it. Desktop programs read `/proc/stat` and a few other files that Android keeps from apps, so the app writes stand-ins for the ones it can't read (CPU count, boot time, kernel version) and PRoot shows them in their place. |
| `guest environment: N of M work; not: io_uring (ENOSYS), sched-fifo (EPERM), … (env-check.txt has each)` | `s2q-env-check` tried the system calls, devices and files that SteamVR, Steam and its browser use. The ones listed don't work in the guest: Android's seccomp filter refuses some (`ENOSYS`), SELinux others (`EACCES`), and an app may not take realtime priority (`EPERM`). Programs get by without most of them; one in a crash's or an error's neighbourhood is a lead. `logs/env-check.txt`, in the report too, has one line per check. |
| `GPU: windows get their frames through Mesa's software path (MESA_VK_WSI_DEBUG=sw)` | Turnip draws windows as usual, then copies each frame to the window server (Xwayland or gamescope) through the CPU. The normal path hands it the GPU's buffer through DRI3 or a dma-buf protocol, which need a DRM render node. Horizon OS has none: the GPU is reached through KGSL. So the software path is the only one here, and costs a copy per frame. SteamVR's compositor doesn't draw to a window, so it isn't affected. |
| `GPU: Turnip Adreno (TM) 740 (turnip Mesa driver Mesa 25.2.8), Vulkan 1.4.318: device ok, GPU work ok (0.31 ms), shared memory ok (dma-buf), shared semaphores: sync fd only (passing one works); lacks VK_EXT_physical_device_drm (vk-probe.txt has each)` | Before SteamVR starts, `s2q-vk-probe` asks the GPU driver for what SteamVR will: a device, a piece of GPU work (it fills a buffer and reads it back), and memory exported as a file descriptor and imported again, the way another process's textures reach the compositor. Then a semaphore, which says when a picture is done: signalled by one submit, passed on as a sync file and waited on by another. Turnip on KGSL can pass semaphores and fences only as sync files, not as opaque fds, and timeline semaphores not at all. If SteamVR passes them in one of those ways, capture.log's `sharing:` lines show it failing. The extensions it lacks are of those SteamVR, gamescope and Steam use. `VK_EXT_physical_device_drm` is always among them on KGSL: there is no DRM device to name. `logs/vk-probe.txt`, in the report too, has each step, with what can be shared in which way. |
| `GPU: … device ok, GPU work failed: the GPU didn't finish a 1 MiB fill in 5 s` | The GPU took the work and never finished it. SteamVR's compositor would hang the same way. |
| `GPU: …: no device (VK_ERROR_INITIALIZATION_FAILED (-3))` or `GPU: no GPU (…)` | The driver found the GPU but couldn't open it, or found none. `vk-probe.txt` has the rest; `TU_DEBUG=startup,noconform` in `session.conf` makes Turnip say why in it. |
| `GPU: the check didn't finish in 30 s; the last it said: …` | The driver hung before or during the work. The last line says how far it got. |
| `GPU: no Vulkan loader (libvulkan.so.1) in the guest` | The image has no Vulkan loader, so SteamVR has no GPU either. |
| `the GPU driver can't share memory between processes here (dma-heap: EACCES): …` | Turnip on KGSL takes every texture that another process may use from `/dev/dma_heap/system` (or `/dev/ion`), and the app may not use either. SteamVR's compositor draws its own picture without them, but games and gamescope's overlay hand it their textures that way. |

After SteamVR starts, the session reads `/proc` to say what SteamVR's
processes actually loaded:

| Line | What it means |
|---|---|
| `vrserver (pid N) loaded drivers: …` | `driver_steam2quest.so` must be in the list. If it is missing, SteamVR has no headset, and `vrserver.txt` says why. |
| `vrcompositor started (pid N): …` | vrserver started the compositor, which it does once a headset is active. |
| `vrcompositor (pid N) has sent no frame in 60 s; where its 23 threads wait: vrcompositor: in ioctl on /dev/kgsl-3d0; VKQueue: in futex ×4; …` | vrcompositor runs, but no frame came through the capture layer. Each of its threads, by name, with the system call it waits in, and the file for a call on one. A wait in an `ioctl on /dev/kgsl-3d0` is for the GPU; in `read`, `recvmsg` or `ppoll` on a socket, for another process (vrserver's threads follow); in `futex`, for another thread. Where the kernel doesn't let the session read the system call, `in kernel …` names the kernel function it sleeps in. `capture.log`'s last lines follow too. |
| `vrserver (pid N) does not answer; …`, `vrserver (pid N) has not started vrcompositor; …`, `vrstartup (pid N) still runs; …` | The same for a SteamVR process the session gave up waiting for. |
| `stand-in display: on for vrcompositor,vrserver …; its test: /dev/dri/card0: 226:0, msm 1.12.0; DSI-1 connected, 3360x1760 at 90.00 Hz; vblank every 11.1 ms` | The session preloads the stand-in display into SteamVR. Its test program (`s2q-drm-probe`) found the headset's connector there, with the immersive view's size and refresh rate. 3360x1760 at 90 Hz are the defaults it uses until it reaches the immersive view. |
| `stand-in display: its test failed (status N)` | The test program did not find a connected connector with a mode, so vrcompositor will likely not find one either. The line before it says what it saw. |
| `stand-in display: not used, it does not load in this guest (…)` | The library needs a newer glibc than the guest has, or is damaged. SteamVR starts without it. |
| `vrcompositor loaded: capture layer yes; Vulkan drivers: libvulkan_freedreno.so; also: … libs2q_drm.so libs2q_crash.so` | Our capture layer, our Turnip, the stand-in display and the crash reporter are in the compositor. `no` or `none` means the Vulkan loader did not find them. |
| `vrcompositor environment: …` | The variables that choose its display, GPU driver and layers. |
| `vrcompositor (pid N) ended after about N s` | It stopped. The lines after it are its log's last words, the capture log and `drm.log`. |
| `[drm.log] … stand-in display active in vrcompositor` | The compositor found the stand-in. Its next lines say what it opened and asked the device for. |
| `processes in this app: N` | Past 32 with Android's limit in place (Headset setup, step 3), processes get killed. |
| `… was killed (SIGKILL)` | Most likely Android's limit on child processes. |
| `… crashed (SIGSEGV)`, `… aborted (SIGABRT)`, `… crashed on an instruction this CPU doesn't have (SIGILL)` | A program the session started ended on that signal. For SteamVR's processes, the crash reporter's lines follow. |
| `crash reporter: on in SteamVR's processes (log: …/crash.log)` | The session preloads `libs2q_crash.so` into SteamVR with the stand-in display. It changes nothing until a process crashes or aborts. |
| `[crash.log] … vrserver (pid N, thread N "…"): SIGSEGV at address 0x8 (not mapped)` | Where a SteamVR process crashed: the signal and its cause, then `pc` (the instruction), `lr` (where it was called from) and a backtrace. Each address is a file and an offset into it, so it shows whether the crash is in our driver, our layer, Turnip or SteamVR itself. For our own files, `addr2line -f -e FILE OFFSET` names the function. |

Once frames flow, both ends of the bridge count them, 2 s after the first
and then every 10 s:

| Line | What it means |
|---|---|
| `headset frames: N sent in 10.0 s (90.0 a second); a present took 4.1 ms (3.0 of it waiting for the GPU), at most 9.2 ms; picture: 64% not black, mean RGB 41 38 35` | In `capture.log`: what vrcompositor presented to the headset and the layer sent across the bridge. `picture` is a look at a recent frame. `all black` here means vrcompositor itself drew black. Most of a present spent waiting for the GPU means the GPU is the limit. |
| `headset frames: 0 sent …, N not sent` | vrcompositor presents, but the frames don't reach the bridge: the immersive view isn't connected, or its frame size changed. |
| `SteamVR frames: N shown in 10.0 s (45.0 a second), N repeats; poses 34 ms old when shown; upload 3.2 ms …; picture: …` | In the app's log (`adb logcat -s Steam2Quest`), and shorter on the headset panel: the frames the headset showed. Repeats are the display's frames that had no new one. `poses … old` is how far behind its head pose a frame is when shown, which the Quest's reprojection makes up. |

If SteamVR stops sending frames for 5 s, the panel comes back by itself with
`No new frame from SteamVR for N s.`, over the last frame. It closes again
when frames come. Hold both thumbsticks down to show or hide it at any time.

### Frame pictures

If the headset shows a picture, but a wrong one (garbled, flipped, too dark,
wrong colours), check whether it was already wrong in vrcompositor. With
`S2Q_CAPTURE_DUMP=1` in `session.conf`, the capture layer writes the frame it
sends as a picture with each stats line (2 s after the first frame, then
every 10 s), replacing the one before. Writing one delays a frame by some
milliseconds.

```bash
adb shell "run-as io.github.bounciestsky152.steam2quest sh -c 'mkdir -p files/home/.config/steam2quest && echo S2Q_CAPTURE_DUMP=1 >> files/home/.config/steam2quest/session.conf'"
```

Fetch it after the session has shown a few frames:

```bash
adb exec-out run-as io.github.bounciestsky152.steam2quest cat files/logs/frames/headset.ppm > headset.ppm
```

`headset.ppm` holds both eyes side by side, left eye first, as the bytes
vrcompositor wrote. `capture.log` says whether they came from an sRGB or a
UNORM swapchain. If the picture looks right here but wrong on the headset,
it went wrong on the way (the test picture checks that way on its own). The
session deletes the last session's pictures when it starts.

## Session overrides

`s2q-session` reads `~/.config/steam2quest/session.conf` inside the guest,
which is `files/home/.config/steam2quest/session.conf` in app storage:

```bash
S2Q_SKIP_STEAMVR=1               # don't start SteamVR
S2Q_SESSION_CMD="steam -gamepadui"   # replace the gamescope + Steam command
S2Q_STEAMVR=/opt/steamvr         # where SteamVR is
S2Q_MESA=/home/steamos/mesa      # a Turnip/Zink build to use
S2Q_BRIDGE_WAIT=300              # seconds to wait for the headset view
S2Q_CAPTURE=0                    # don't install the compositor capture layer
S2Q_CAPTURE_PROCESS=vrcompositor # the process the layer acts in ("*": any)
S2Q_CAPTURE_WINDOWS=1            # capture window swapchains of any size (0: none)
S2Q_CAPTURE_PACING=0             # don't hold the headset's FIFO presents to its refresh rate
S2Q_CAPTURE_DUMP=1               # write vrcompositor's frame to logs/frames every 10 s (see Frame pictures)
S2Q_CRASH=0                      # don't preload the crash reporter into SteamVR
S2Q_DRM=0                        # don't preload the stand-in display into SteamVR
S2Q_DRM_PRELOAD=global           # also preload it through the guest's /etc/ld.so.preload (see below)
S2Q_DRM_PROCESS=vrcompositor     # the processes it acts in (default vrcompositor,vrserver; "*": any)
S2Q_DRM_CONNECTOR=DP             # its connector type: DSI (default), DP, HDMI-A, eDP or Virtual
S2Q_DRM_DRIVER=msm               # the driver name it reports
S2Q_VRSERVER_DIRECT=1            # start vrserver --keepalive itself, not through vrstartup
S2Q_DISPLAY_MODE=window          # SteamVR extended mode (default: direct, see below)
S2Q_COMPOSITOR_WAIT=90           # seconds to wait for vrcompositor before saying it did not start
S2Q_FRAME_WAIT=60                # seconds for vrcompositor's first frame before saying where it waits
S2Q_PROBE_DELAY=20               # at most this many seconds before reading what vrcompositor loaded
S2Q_TEST_PICTURE=1               # a test picture on the headset in place of SteamVR and Steam (see below)
S2Q_TEST_PICTURE_SECONDS=60      # show it this long (default: until the session stops)
S2Q_ENV_CHECK=0                  # don't check what works in the guest at the start
S2Q_VK_PROBE=0                   # don't check the GPU driver before SteamVR starts
S2Q_VK_PROBE_SECONDS=30          # how long the GPU check may take
S2Q_PROOT_SYSVIPC=0              # PRoot doesn't emulate System V IPC (see Reading the session log)
S2Q_PROOT_PROC=0                 # no stand-ins for the /proc files Android hides
MESA_VK_WSI_DEBUG=               # present windows through DRI3 and dma-bufs (default on KGSL: sw, see below)
VK_LOADER_DEBUG=                 # no Vulkan loader errors from SteamVR in the session log (default: error)
```

The app reads the two `S2Q_PROOT_` lines itself before it starts PRoot, so
they take plain values only (`NAME=value`).

To add an override from your computer (this one starts vrserver directly):

```bash
adb shell "run-as io.github.bounciestsky152.steam2quest sh -c 'mkdir -p files/home/.config/steam2quest && echo S2Q_VRSERVER_DIRECT=1 >> files/home/.config/steam2quest/session.conf'"
```

To see the overrides that are set:

```bash
adb shell run-as io.github.bounciestsky152.steam2quest cat files/home/.config/steam2quest/session.conf
```

To remove them all:

```bash
adb shell run-as io.github.bounciestsky152.steam2quest rm -f files/home/.config/steam2quest/session.conf
```

Stop and start the session for a change to apply.

The session puts every `S2Q_` setting into the environment of what it
starts, so the capture layer and the stand-in display see theirs. Up to build
bc2dd67 it did not, and settings those two read (`S2Q_CAPTURE_PROCESS`,
`S2Q_CAPTURE_WINDOWS`, `S2Q_DRM_PROCESS`, `S2Q_DRM_CONNECTOR`,
`S2Q_DRM_DRIVER`) had no effect from `session.conf`. The
`vrcompositor environment:` line shows the ones vrcompositor got.

The capture layer logs to `files/logs/capture.log` (`/var/log/steam2quest`
in the guest), next to `session.log`. Its `headset swapchain:` line gives the
present mode vrcompositor chose and how the layer paces it: `one image per
vblank` (FIFO, as the Frame's panels would), `the newest image at each vblank`
(mailbox) or `not paced`. Its first lines name the instance extensions
vrcompositor asked for and, for direct mode, `the headset's display stands
in for VK_KHR_display, …: the driver isn't asked for them`. Turnip on KGSL
gives no GPU to an instance with `VK_KHR_display`, so up to this build
vrcompositor found no GPU in direct mode. The stand-in display logs to
`files/logs/drm.log`. That file starts empty at each session.

Then comes vrcompositor's GPU device:

| Line | What it means |
|---|---|
| `device created on Turnip Adreno (TM) 740, Vulkan 1.4.…, turnip Mesa driver Mesa 25.2.8; extensions: …` | vrcompositor has the GPU. The list is what it enabled. |
| `vkCreateDevice failed (-8): the driver lacks features vrcompositor asked for: shaderFloat64, …; asked again without them: created` | The Frame's GPU or driver has features that Turnip on the Quest's GPU lacks. The layer asked for the device again without them, and the compositor runs if it doesn't use them. If it then fails or crashes, one of these features is a lead. |
| `vkCreateDevice failed (N) in vrcompositor on …: extensions it lacks: …; features it lacks: …; structures the layer doesn't check: sType …` | No device. The line names what Turnip lacks of what vrcompositor asked for, as far as the layer can tell. The `sType` numbers are structures in the request that the layer doesn't know. |

Games, gamescope and SteamVR's dashboard hand their pictures to the
compositor as memory shared between processes, with semaphores or fences
that say when each is done. What vrcompositor asks about, creates, imports
and exports for that goes to `capture.log` too, once for each kind:

| Line | What it means |
|---|---|
| `sharing: vrcompositor asks whether timeline semaphores can be shared as opaque fd: no; Turnip on KGSL shares …` | What vrcompositor checks before it picks a way. A `no` is only a problem if it then uses that way anyway. |
| `sharing: vrcompositor imports memory as dma-buf (8.3 MiB, for an image): ok` | A client's picture reached the compositor. |
| `sharing: vrcompositor imports a semaphore as opaque fd (temporarily): failed: VK_ERROR_INVALID_EXTERNAL_HANDLE (-1000072003) (3 times)` | The way SteamVR passes something doesn't work with this driver. Failures are logged the first three times, then at each power of two, with the count. |

The Vulkan loader checks the device's extensions before the layer sees the
request. For a missing one, it writes `[Vulkan Loader] ERROR: … Device
extension VK_… not supported by selected physical device or enabled layers`
to SteamVR's output, which the session log shows. The session turns these
messages on for SteamVR with `VK_LOADER_DEBUG=error`.

The session preloads the stand-in display through the environment
(`LD_PRELOAD`) of the SteamVR tools it starts. If `vrcompositor environment:`
lacks `LD_PRELOAD`, SteamVR started vrcompositor with an environment of its
own. Then set `S2Q_DRM_PRELOAD=global`: the session also lists the library in
the guest's `/etc/ld.so.preload`, for every process, and removes it when the
session ends.

The SteamVR driver's `displayMode` setting chooses how `vrcompositor` reaches
the headset:
- `"direct"` (the default) has it drive the layer's virtual display, as the
  Frame's compositor drives its own panels.
- `"window"` has it render into a desktop window the size of the headset,
  which the layer captures instead. To open that window, `vrcompositor`
  needs a display server (`DISPLAY` or `WAYLAND_DISPLAY`), and the session
  does not start one yet.

The session writes the setting into `driver_steam2quest` in
`~/.config/openvr/config/steamvr.vrsettings` at every start, from
`S2Q_DISPLAY_MODE`. Set it there, not in the settings file.
