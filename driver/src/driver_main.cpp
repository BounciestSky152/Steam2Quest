// Entry point SteamVR's vrserver looks up in driver_steam2quest.so.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include <openvr_driver.h>

#include <cstring>

#include "devices.h"

namespace {
s2q::DeviceProvider g_provider;
}

extern "C" __attribute__((visibility("default"))) void *HmdDriverFactory(const char *interface_name,
                                                                          int *return_code) {
    if (strcmp(interface_name, vr::IServerTrackedDeviceProvider_Version) == 0) {
        return &g_provider;
    }
    if (return_code) *return_code = vr::VRInitError_Init_InterfaceNotFound;
    return nullptr;
}
