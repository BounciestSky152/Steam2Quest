# driver_steam2quest: the SteamVR driver

SteamVR's `vrserver` loads this driver inside the Steam Frame userland that
runs on the Quest. It stands in for the Frame's own headset driver. Its
devices are backed by the Quest's OpenXR runtime, by way of the
[bridge](../bridge):

| SteamVR device | Comes from |
|---|---|
| HMD `S2Q-HMD` | OpenXR `VIEW` space pose, view FOVs, eye poses, refresh rate, recommended size, proximity |
| Controller `S2Q-TOUCH-LEFT`/`RIGHT` | OpenXR grip pose, Touch buttons, trigger, grip, thumbstick, thumbrest, battery |
| `/output/haptic` | Sent back over the bridge, played with `xrApplyHapticFeedback` |

The controllers report `controller_type` `oculus_touch`, so the Touch bindings
that SteamVR games already ship apply. The left **menu** button acts as
SteamVR's system button and opens the dashboard, as on a PC. Horizon OS keeps
the right Meta button for itself.

What the driver does **not** do: get pixels to the headset. SteamVR's
compositor on Linux expects a direct-mode display. A Vulkan layer loaded into
`vrcompositor` will capture its output and write it to the bridge's frame
slots (see [ARCHITECTURE.md](../docs/ARCHITECTURE.md#frames)). The HMD already
reports itself as a real, non-desktop display with EDID vendor `S2Q` /
product `0x5133` (`S2Q_EDID_*` in `bridge.h`), so the layer can recognise it.

## Build

```bash
# On an aarch64 Linux machine (or the Frame userland itself)
cmake -S driver -B build/driver -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/driver

# Cross-compiling from x86-64 (Debian/Ubuntu: g++-aarch64-linux-gnu)
cmake -S driver -B build/driver-arm64 -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$PWD/cmake/aarch64-linux-gnu.cmake"
cmake --build build/driver-arm64
```

The result is a SteamVR driver folder at `build/.../steam2quest/`:

```
steam2quest/
  driver.vrdrivermanifest
  bin/linuxarm64/driver_steam2quest.so   (bin/linux64 on x86-64)
  resources/settings/default.vrsettings
  resources/input/touch_profile.json
  resources/input/legacy_bindings_touch.json
```

The `.so` exports only `HmdDriverFactory`. It links libstdc++ statically and
needs glibc 2.38 or newer. Check the guest with `ldd --version` if SteamVR
logs that it failed to load the driver.

## Tests

```bash
cd build/driver && ctest --output-on-failure
```

- `pose`: the OpenXR → OpenVR conversions. Quaternion order, angular velocity
  into the device frame, FOV angles into raw projection tangents, and
  tracking-state mapping.
- `bridge`: host/guest handshake, seqlock under load, haptic ring, frame slots.
- `driver_in_fake_vrserver`: loads the built `.so` through a stand-in for
  `vrserver` (`tests/fake_vrserver.cpp`) and checks devices, properties, display
  setup, poses, input, haptics, display changes, disconnects and reconnects.

## Try it with SteamVR on a Linux desktop

```bash
build/driver/bridge/s2q-bridge-sim --socket /tmp/s2q.sock &   # fake headset
~/.steam/steam/steamapps/common/SteamVR/bin/vrpathreg.sh adddriver "$PWD/build/driver/steam2quest"
S2Q_BRIDGE_SOCKET=/tmp/s2q.sock ~/.steam/steam/steamapps/common/SteamVR/bin/vrstartup.sh
```

SteamVR should list an HMD and two Touch controllers moving on their own. It
will not show an image until the compositor capture layer exists. To remove
the driver afterwards, run `vrpathreg.sh removedriver <path>`.

## Settings

The `driver_steam2quest` section of `steamvr.vrsettings`. Defaults are in
`resources/settings/default.vrsettings`.

| Key | Default | Meaning |
|---|---|---|
| `socketPath` | `""` | Bridge socket. Empty means `$S2Q_BRIDGE_SOCKET`, else `/run/steam2quest/bridge.sock` |
| `controllerType` | `oculus_touch` | Controller type reported to SteamVR (selects bindings) |
| `renderModelLeft`/`Right` | `oculus_quest2_controller_*` | Render model names |
| `left`/`rightOffsetPosition{X,Y,Z}` | 0 | Metres, grip frame → model origin |
| `left`/`rightOffsetRotation{X,Y,Z}` | 0 | Degrees, grip frame → model origin |

The pose offsets still need tuning against Touch Plus on a real headset.
