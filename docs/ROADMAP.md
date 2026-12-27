# Roadmap

Each milestone ends with something that can be checked on a headset.

## M0: Foundations (done)

- [x] `s2q-image`: recovery image → runtime bundle, without root
- [x] Bridge protocol, server and client, plus a headset simulator
- [x] SteamVR driver: HMD, two Touch controllers, haptics, reconnects
- [x] Quest app: bundle installer, PRoot launcher, OpenXR host
- [x] CI: tests, sanitizer builds, aarch64 driver, debug APK

## M1: Boot the userland

- [x] **PRoot for Android.** `android/proot/build-proot.sh` builds
      [termux/proot](https://github.com/termux/proot) and its loader with the
      NDK (static talloc) into `jniLibs/<abi>/libproot.so` and
      `libproot-loader.so`. CI checks the launch path in a test rootfs on
      Linux and runs the whole app on an x86-64 Android emulator.
- [ ] Start with `S2Q_SKIP_STEAMVR=1` and `S2Q_SESSION_CMD="bash -lc 'id; uname -a; ls /opt/steamvr'"`
      and get a clean log.
- [x] Phantom-process limits: detect them and explain the fix in the app.
      (A SIGKILL of PRoot or of the session's processes is explained in the
      session log, the app's window and the headset panel; the session log
      counts the app's processes.)
- [ ] Find out which Frame binaries fail under PRoot (sandboxing in
      `steamwebhelper`, `bwrap` in the Steam Linux Runtime, `pressure-vessel`)
      and add workarounds: flags, environment, or seccomp/namespace fallbacks.

## M2: GPU

- [x] Mesa Turnip built with `-Dfreedreno-kmds=msm,kgsl` for the guest's
      glibc (`gpu/build-turnip.sh`, CI on an aarch64 runner), shipped in the
      APK as `overlay/mesa`. OpenGL uses the Frame's own Zink on top.
- [ ] `vulkaninfo` and `vkcube --wsi headless` work in the guest.
- [ ] Check that GPU work from the guest and the app's own GLES rendering
      don't starve each other. Use KGSL context priorities if needed.

## M3: SteamVR sees the Quest

- [ ] `vrserver` loads `driver_steam2quest` (it's in `forcedDriver`).
- [ ] `vrcmd --pollposes` shows head and controller poses from the headset.
- [ ] Controller input in SteamVR's input binding UI. Tune the grip and aim
      offsets in `default.vrsettings`.

## M4: Pixels

- [x] `vrcompositor` Vulkan capture layer (see
      [ARCHITECTURE.md#frames](ARCHITECTURE.md#frames)): virtual direct-mode
      display, layer-owned swapchains, copy to frame slots on present,
      window capture for extended mode, emulated vblank. Tested on lavapipe.
- [x] Presents on the virtual display paced like a display's swapchain (FIFO
      one image per vblank), with present IDs and waits, present fences,
      image release and HDR metadata handled by the layer. A refused
      high-priority queue is retried at normal priority.
- [x] Stand-in DRM/KMS device for `vrcompositor` and `vrserver`
      (`libs2q_drm.so`, see
      [ARCHITECTURE.md#the-stand-in-display](ARCHITECTURE.md#the-stand-in-display)):
      `/dev/dri/card0` with the headset on a DSI connector, tested with the
      real libdrm.
- [ ] Find out from `capture.log`, `drm.log` and `frame-facts.txt` which
      display path the Frame's `vrcompositor` takes (`VK_KHR_display`, its own
      KMS page flips, a Wayland DRM lease, X11 RandR), and fill any gaps. If it
      flips framebuffers itself, capture them from the stand-in's CRTC.
- [ ] Frame pacing to the host's `xrWaitFrame` (vblank already follows the
      host's display clock). Report vsync timing to SteamVR.
- [ ] Copy frames off the compositor's thread: a present waits for the GPU
      and copies the frame before it returns, which a real display's present
      doesn't.
- [ ] Check sRGB handling and eye order in a test scene. The test picture
      (`S2Q_TEST_PICTURE=1`, see BUILDING.md) shows eye order, orientation,
      colour order, aspect and a grey ramp through the bridge without
      SteamVR; SteamVR's own scene still needs a look.
- [ ] The SteamVR dashboard and Steam library are visible and usable.

## M5: Performance

- [ ] Zero-copy frames: the app allocates `AHardwareBuffer`s and passes them
      to the guest as dma-bufs. Turnip-KGSL imports them, and GPU fences
      replace slot states.
- [ ] Pass the frame's render pose and timing back so the Quest compositor
      can reproject accurately. Consider `XR_FB_space_warp` with motion
      vectors from SteamVR.
- [ ] Measure PRoot syscall overhead on Steam's hot paths. Consider
      seccomp-assisted PRoot where Horizon OS allows it.

## M6: Audio

- [ ] A PulseAudio/PipeWire sink in the guest that writes to an SPSC ring in
      the bridge region. The app plays it with AAudio.
- [ ] Microphone in the other direction.

## M7: Input and comfort

- [ ] Skeletal input (`/input/skeleton/left|right`) from Touch capsense and
      from `XR_EXT_hand_tracking` when hands are used without controllers.
- [ ] Proximity sensor, recentering, boundary/chaperone from Horizon's
      boundary (`XR_FB_` or `STAGE` bounds).
- [ ] Controller battery level, if a Horizon extension exposes it.

## M8: Session parity with the Frame

- [ ] Mirror the Frame's systemd user units (logged by `s2q-session`):
      gamescope `--backend openvr --virtual-connector-strategy PerAppId`, the
      Steam command line, and the nested Plasma desktop.
- [ ] Steam's first-run bootstrap and updates work behind Android's network.
- [ ] Proton ARM64 + FEX for Windows games, as on the Frame.

## Not planned

- Shipping Valve binaries or a pre-made bundle.
- Booting the Frame kernel or replacing Horizon OS.
