# Building

CI (`.github/workflows/build.yml`) builds and tests everything on every push.
It uploads the debug APK (`steam2quest-debug-apk`) and the aarch64 driver
(`driver-steam2quest-linuxarm64`) as artifacts. To build locally:

## Image tool

Needs Python 3.9 or newer. The tests also want `btrfs-progs` and `zstd`.

```bash
cd tools/s2q-image && python3 -m unittest discover -s tests -v
```

## Bridge and driver (Linux)

```bash
cmake -S driver -B build/x86 -G Ninja && cmake --build build/x86 && ctest --test-dir build/x86 --output-on-failure
```

For the headset (the Steam Frame userland is aarch64):

```bash
cmake -S driver -B build/arm64 -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_TOOLCHAIN_FILE="$PWD/cmake/aarch64-linux-gnu.cmake" && cmake --build build/arm64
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

## Quest app

Needs JDK 17 and the Android SDK, with NDK and CMake 3.22.1 (Android Studio
installs them on first sync). The Gradle wrapper is in `android/`.

```bash
mkdir -p android/app/src/main/assets/guest/driver && cp -r build/arm64/steam2quest android/app/src/main/assets/guest/driver/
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

The APK needs two files that aren't built here yet (see the
[roadmap](ROADMAP.md#m1-boot-the-userland)):

```
android/app/src/main/jniLibs/arm64-v8a/libproot.so          # the proot executable
android/app/src/main/jniLibs/arm64-v8a/libproot-loader.so   # its loader
```

They must be **position-independent executables built for Android**
(bionic, arm64-v8a), with no shared-library dependencies outside the system.
In practice that means linking talloc statically. They're named `lib*.so`
only so the package manager extracts them to `nativeLibraryDir`, the one
place Android lets an app exec from. Without them, the app says so and
won't start a session.

## Headset setup

1. Turn on developer mode for the headset in the Meta Horizon phone app.
2. Install the APK:
   ```bash
   adb install -r app-debug.apk
   ```
3. Android 12 and newer can kill an app's child processes beyond a small
   limit. A Steam session needs many. These settings lift the limit on stock
   Android 12L–14. Horizon OS has not been checked yet:
   ```bash
   adb shell settings put global settings_enable_monitor_phantom_procs false
   ```
   ```bash
   adb shell device_config set_sync_disabled_for_tests persistent
   ```
   ```bash
   adb shell device_config put activity_manager max_phantom_processes 2147483647
   ```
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

## Session overrides

`s2q-session` reads `~/.config/steam2quest/session.conf` inside the guest,
which is `files/home/.config/steam2quest/session.conf` in app storage:

```bash
S2Q_SKIP_STEAMVR=1               # don't start SteamVR
S2Q_SESSION_CMD="steam -gamepadui"   # replace the gamescope + Steam command
S2Q_STEAMVR=/opt/steamvr         # where SteamVR is
S2Q_MESA=/home/steamos/mesa      # a Turnip/Zink build to use
```
