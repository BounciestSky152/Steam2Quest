# Roadmap

Each milestone ends with something that can be checked on a headset.

## M0: Foundations (done)

- [x] `s2q-image`: recovery image → runtime bundle, without root
- [x] Bridge protocol, server and client, plus a headset simulator
- [x] SteamVR driver: HMD, two Touch controllers, haptics, reconnects
- [x] Quest app: bundle installer, PRoot launcher, OpenXR host
- [x] CI: tests, sanitizer builds, aarch64 driver, debug APK

## M1: Boot the userland

- [ ] **PRoot for Android.** Build `proot` and its loader with the NDK
      (static talloc), ship them as `jniLibs/arm64-v8a/libproot.so` and
      `libproot-loader.so`, and add the build to CI.
      ([termux/proot](https://github.com/termux/proot) is the usual base.)
- [ ] Start with `S2Q_SKIP_STEAMVR=1` and `S2Q_SESSION_CMD="bash -lc 'id; uname -a; ls /opt/steamvr'"`
      and get a clean log.
- [ ] Phantom-process limits: detect them and explain the fix in the app.
- [ ] Find out which Frame binaries fail under PRoot (sandboxing in
      `steamwebhelper`, `bwrap` in the Steam Linux Runtime, `pressure-vessel`)
      and add workarounds: flags, environment, or seccomp/namespace fallbacks.

## M2: GPU

- [ ] Mesa Turnip built with `-Dfreedreno-kmds=kgsl` plus Zink, for the
      guest's glibc. Package it as an optional download or a second bundle,
      unpacked into `overlay/mesa`.
- [ ] `vulkaninfo` and `vkcube --wsi headless` work in the guest.
- [ ] Check that GPU work from the guest and the app's own GLES rendering
      don't starve each other. Use KGSL context priorities if needed.

## M3: SteamVR sees the Quest

- [ ] `vrserver` loads `driver_steam2quest` (it's in `forcedDriver`).
- [ ] `vrcmd --pollposes` shows head and controller poses from the headset.
- [ ] Controller input in SteamVR's input binding UI. Tune the grip and aim
      offsets in `default.vrsettings`.

## M4: Pixels

- [ ] `vrcompositor` Vulkan capture layer (see
      [ARCHITECTURE.md#frames](ARCHITECTURE.md#frames)): fake direct-mode
      display, layer-owned swapchain, copy to frame slots on present.
- [ ] Frame pacing to the host's `xrWaitFrame`. Report vsync timing to
      SteamVR.
- [ ] Check sRGB handling and eye order in a test scene.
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
