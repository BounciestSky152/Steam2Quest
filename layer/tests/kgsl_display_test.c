// The capture layer over a driver that, like Turnip on KGSL (the Quest's GPU
// driver), gives no GPU to an instance that enabled VK_KHR_display; the
// driver is kgsl_icd.c. SteamVR's compositor enables it for direct mode.
//
//   kgsl_display_test with-layer      the layer active: the GPU is there, the
//                                     headset's display too, and the driver
//                                     was never asked for VK_KHR_display
//   kgsl_display_test elsewhere-on-kgsl  the layer loaded but not active, on a
//                                     KGSL device: the GPU, no display
//   kgsl_display_test elsewhere       the same off KGSL: the layer passes the
//                                     extensions on, and the driver refuses
//   kgsl_display_test without-layer   no layer: the driver refuses, as Turnip
//                                     does (so the first test means something)
//   kgsl_display_test device          the layer active, a device that asks for
//                                     features the driver lacks: it names them
//                                     in its log, asks again without them, and
//                                     leaves the caller's structures as they were
//
// Exits 0 when what it sees is right. $S2Q_TEST_ICD_LOG is the driver's log.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include <vulkan/vulkan.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_failed;

#define CHECK(cond, ...)                          \
    do {                                          \
        if (!(cond)) {                            \
            fprintf(stderr, "FAIL: " __VA_ARGS__); \
            fputc('\n', stderr);                  \
            g_failed = 1;                         \
        }                                         \
    } while (0)

// The value of the driver's "<key>: <value>" line, or "".
typedef struct {
    char text[4096];
} said;

static said driver_said(const char *key) {
    said out = {""};
    char line[sizeof(out.text)];
    const char *path = getenv("S2Q_TEST_ICD_LOG");
    FILE *f = path ? fopen(path, "r") : NULL;
    const size_t n = strlen(key);
    if (!f) return out;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, key, n) || line[n] != ':' || line[n + 1] != ' ') continue;
        line[strcspn(line, "\n")] = 0;
        snprintf(out.text, sizeof(out.text), "%s", line + n + 2);
        break;
    }
    fclose(f);
    return out;
}

// Whether the comma-separated `list` names `ext` exactly.
static int lists(const char *list, const char *ext) {
    const size_t n = strlen(ext);
    for (const char *p = list; *p;) {
        const char *end = strchr(p, ',');
        const size_t len = end ? (size_t)(end - p) : strlen(p);
        if (len == n && !strncmp(p, ext, n)) return 1;
        if (!end) break;
        p = end + 1;
    }
    return 0;
}

// Whether the file at $`var` has `text`.
static int file_has(const char *var, const char *text) {
    const char *path = getenv(var);
    FILE *f = path ? fopen(path, "r") : NULL;
    if (!f) return 0;
    static char buf[1 << 16];
    const size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    buf[n] = 0;
    fclose(f);
    return strstr(buf, text) != NULL;
}

// A device that asks for features the driver lacks, through a features
// chain (features2) or pEnabledFeatures.
static int device_test(VkPhysicalDevice gpu, int features2) {
    VkPhysicalDeviceRobustness2FeaturesEXT rob = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT,
        .robustBufferAccess2 = VK_TRUE,
        .robustImageAccess2 = VK_TRUE,
    };
    VkPhysicalDeviceVulkan12Features v12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .pNext = &rob,
        .timelineSemaphore = VK_TRUE,
        .bufferDeviceAddress = VK_TRUE,
        .bufferDeviceAddressCaptureReplay = VK_TRUE,
    };
    VkPhysicalDeviceFeatures2 f2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
        .pNext = &v12,
        .features = {.samplerAnisotropy = VK_TRUE, .shaderFloat64 = VK_TRUE},
    };
    // Read-only: the layer must not write to the caller's pEnabledFeatures.
    static const VkPhysicalDeviceFeatures kAsked = {.samplerAnisotropy = VK_TRUE, .shaderFloat64 = VK_TRUE};
    const float priority = 1.0f;
    const VkDeviceQueueCreateInfo queue = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueCount = 1,
        .pQueuePriorities = &priority,
    };
    const char *exts[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_EXT_ROBUSTNESS_2_EXTENSION_NAME};
    const VkDeviceCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = features2 ? &f2 : NULL,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queue,
        .enabledExtensionCount = features2 ? 2 : 1,
        .ppEnabledExtensionNames = exts,
        .pEnabledFeatures = features2 ? NULL : &kAsked,
    };
    const char *how = features2 ? "through a features chain" : "through pEnabledFeatures";
    VkDevice device;
    const VkResult r = vkCreateDevice(gpu, &info, NULL, &device);
    // The driver makes no device even without them.
    CHECK(r == VK_ERROR_INITIALIZATION_FAILED, "%s: vkCreateDevice: %d (expected the driver's -3)", how, r);
    const said first = driver_said(features2 ? "device 1" : "device 3");
    const said second = driver_said(features2 ? "device 2" : "device 4");
    printf("%s, the driver said: %s; then: %s\n", how, first.text, second.text);
    CHECK(!strncmp(first.text, "refused", 7), "%s: the driver didn't refuse the first time", how);
    CHECK(!strcmp(second.text, "features ok"), "%s: the layer didn't ask again without the features", how);
    if (features2) {
        CHECK(f2.features.shaderFloat64 && f2.features.samplerAnisotropy && v12.bufferDeviceAddressCaptureReplay &&
                  v12.timelineSemaphore && rob.robustImageAccess2 && rob.robustBufferAccess2,
              "the layer didn't put back the features it cleared");
        CHECK(file_has("S2Q_CAPTURE_LOG",
                       "the driver lacks features kgsl_display_test asked for: shaderFloat64, "
                       "Vulkan12Features.bufferDeviceAddressCaptureReplay, Robustness2FeaturesEXT.robustImageAccess2; "
                       "asked again without them: failed too (-3)"),
              "the capture log doesn't name the features the driver lacks");
        CHECK(file_has("S2Q_CAPTURE_LOG",
                       "vkCreateDevice failed (-3) in kgsl_display_test on Stand-in for Turnip on KGSL, Vulkan 1.3.0: "
                       "features it lacks: shaderFloat64, Vulkan12Features.bufferDeviceAddressCaptureReplay, "
                       "Robustness2FeaturesEXT.robustImageAccess2"),
              "the capture log doesn't say why the device failed");
    } else {
        CHECK(kAsked.shaderFloat64, "pEnabledFeatures changed");
        CHECK(file_has("S2Q_CAPTURE_LOG", "the driver lacks features kgsl_display_test asked for: shaderFloat64; asked again"),
              "the capture log doesn't name shaderFloat64");
    }
    return g_failed;
}

int main(int argc, char **argv) {
    const char *how = argc > 1 ? argv[1] : "";
    if (!strcmp(how, "device")) {
        const char *log = getenv("S2Q_TEST_ICD_LOG"), *capture = getenv("S2Q_CAPTURE_LOG");
        if (!log || !capture) {
            fprintf(stderr, "S2Q_TEST_ICD_LOG or S2Q_CAPTURE_LOG is not set (run this test through ctest)\n");
            return 2;
        }
        unlink(log);
        unlink(capture);
        const VkApplicationInfo app = {
            .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
            .pApplicationName = "kgsl_display_test",
            .apiVersion = VK_API_VERSION_1_2,
        };
        const VkInstanceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
        VkInstance instance;
        VkResult r = vkCreateInstance(&ci, NULL, &instance);
        if (r != VK_SUCCESS) {
            fprintf(stderr, "FAIL: vkCreateInstance: %d\n", r);
            return 1;
        }
        uint32_t count = 1;
        VkPhysicalDevice gpu = VK_NULL_HANDLE;
        r = vkEnumeratePhysicalDevices(instance, &count, &gpu);
        CHECK(r == VK_SUCCESS && count == 1, "no GPU (%d, %u)", r, count);
        if (!g_failed) {
            device_test(gpu, 1);
            device_test(gpu, 0);
        }
        vkDestroyInstance(instance, NULL);
        if (!g_failed) printf("ok: the layer named what the driver lacks, asked again without it, and put it back\n");
        return g_failed;
    }
    const int with_layer = !strcmp(how, "with-layer");
    const int on_kgsl = !strcmp(how, "elsewhere-on-kgsl");
    if (!with_layer && !on_kgsl && strcmp(how, "elsewhere") && strcmp(how, "without-layer")) {
        fprintf(stderr, "usage: kgsl_display_test with-layer|elsewhere-on-kgsl|elsewhere|without-layer|device\n");
        return 2;
    }
    const char *log = getenv("S2Q_TEST_ICD_LOG");
    if (!log) {
        fprintf(stderr, "S2Q_TEST_ICD_LOG is not set (run this test through ctest)\n");
        return 2;
    }
    unlink(log);

    // As SteamVR's compositor asks on a Linux headset with direct mode.
    const char *exts[] = {
        VK_KHR_SURFACE_EXTENSION_NAME,
        VK_KHR_DISPLAY_EXTENSION_NAME,
        VK_KHR_GET_DISPLAY_PROPERTIES_2_EXTENSION_NAME,
        VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME,
        VK_EXT_DIRECT_MODE_DISPLAY_EXTENSION_NAME,
        "VK_EXT_acquire_xlib_display",
        VK_EXT_ACQUIRE_DRM_DISPLAY_EXTENSION_NAME,
        VK_EXT_DISPLAY_SURFACE_COUNTER_EXTENSION_NAME,
    };
    const VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "kgsl_display_test",
        .apiVersion = VK_API_VERSION_1_1,
    };
    const VkInstanceCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app,
        .enabledExtensionCount = sizeof(exts) / sizeof(exts[0]),
        .ppEnabledExtensionNames = exts,
    };
    VkInstance instance;
    VkResult r = vkCreateInstance(&ci, NULL, &instance);
    if (r != VK_SUCCESS) {
        fprintf(stderr, "FAIL: vkCreateInstance: %d\n", r);
        return 1;
    }
    const said instance_line = driver_said("instance");
    const char *given = instance_line.text;
    printf("the driver was asked for: %s\n", given);

    uint32_t count = 0;
    r = vkEnumeratePhysicalDevices(instance, &count, NULL);
    const said gpus = driver_said("gpus");
    printf("vkEnumeratePhysicalDevices: %d, %u GPU(s); the driver: %s\n", r, count, gpus.text);

    if (!with_layer && !on_kgsl) {
        // The driver stands in for Turnip on KGSL only if it refuses here.
        CHECK(r != VK_SUCCESS || count == 0, "%s, the driver gave the GPU to an instance with VK_KHR_display", how);
        CHECK(lists(given, VK_KHR_DISPLAY_EXTENSION_NAME), "%s, the driver wasn't asked for VK_KHR_display", how);
        CHECK(!strncmp(gpus.text, "refused", 7), "the driver didn't refuse");
        vkDestroyInstance(instance, NULL);
        if (!g_failed) printf("ok: %s, the driver was asked for VK_KHR_display and gave no GPU, as Turnip on KGSL\n", how);
        return g_failed;
    }

    CHECK(r == VK_SUCCESS && count == 1, "no GPU (vkEnumeratePhysicalDevices: %d, %u)", r, count);
    // What the driver got: the rest of the application's extensions.
    static const char *withheld[] = {
        VK_KHR_DISPLAY_EXTENSION_NAME,
        VK_KHR_GET_DISPLAY_PROPERTIES_2_EXTENSION_NAME,
        VK_EXT_DIRECT_MODE_DISPLAY_EXTENSION_NAME,
        "VK_EXT_acquire_xlib_display",
        VK_EXT_ACQUIRE_DRM_DISPLAY_EXTENSION_NAME,
    };
    for (size_t i = 0; i < sizeof(withheld) / sizeof(withheld[0]); i++)
        CHECK(!lists(given, withheld[i]), "the driver was asked for %s", withheld[i]);
    CHECK(lists(given, VK_KHR_SURFACE_EXTENSION_NAME), "the driver wasn't asked for VK_KHR_surface");
    CHECK(lists(given, VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME),
          "the driver wasn't asked for VK_KHR_get_physical_device_properties2");
    CHECK(lists(given, VK_EXT_DISPLAY_SURFACE_COUNTER_EXTENSION_NAME),
          "the driver wasn't asked for VK_EXT_display_surface_counter");
    if (g_failed || count != 1) {
        vkDestroyInstance(instance, NULL);
        return 1;
    }

    VkPhysicalDevice gpu;
    count = 1;
    vkEnumeratePhysicalDevices(instance, &count, &gpu);
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(gpu, &props);
    printf("GPU: %s\n", props.deviceName);

    if (on_kgsl) {
        // No one stands in for a display here: the loader says there is none.
        PFN_vkGetPhysicalDeviceDisplayPropertiesKHR get_displays = (PFN_vkGetPhysicalDeviceDisplayPropertiesKHR)
            vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceDisplayPropertiesKHR");
        CHECK(get_displays != NULL, "the loader doesn't offer vkGetPhysicalDeviceDisplayPropertiesKHR");
        if (get_displays) {
            count = 1;
            r = get_displays(gpu, &count, NULL);
            CHECK(r == VK_SUCCESS && count == 0, "displays: %d, %u (expected none)", r, count);
        }
        vkDestroyInstance(instance, NULL);
        if (!g_failed) printf("ok: elsewhere on KGSL, the GPU and no display\n");
        return g_failed;
    }

    // The headset's display, as the compositor finds it: through the
    // functions the loader still offers for the extensions it was asked for.
#define GET(name) PFN_##name name = (PFN_##name)vkGetInstanceProcAddr(instance, #name)
    GET(vkGetPhysicalDeviceDisplayPropertiesKHR);
    GET(vkGetPhysicalDeviceDisplayProperties2KHR);
    GET(vkGetDisplayModePropertiesKHR);
    GET(vkGetDrmDisplayEXT);
    GET(vkAcquireDrmDisplayEXT);
    GET(vkReleaseDisplayEXT);
#undef GET
    CHECK(vkGetPhysicalDeviceDisplayPropertiesKHR && vkGetPhysicalDeviceDisplayProperties2KHR &&
              vkGetDisplayModePropertiesKHR && vkGetDrmDisplayEXT && vkAcquireDrmDisplayEXT && vkReleaseDisplayEXT,
          "the loader doesn't offer the display functions");
    if (g_failed) {
        vkDestroyInstance(instance, NULL);
        return 1;
    }

    VkDisplayPropertiesKHR display = {0};
    count = 1;
    r = vkGetPhysicalDeviceDisplayPropertiesKHR(gpu, &count, &display);
    CHECK(r == VK_SUCCESS && count == 1 && display.display != VK_NULL_HANDLE, "no headset display (%d, %u)", r, count);
    VkDisplayProperties2KHR display2 = {.sType = VK_STRUCTURE_TYPE_DISPLAY_PROPERTIES_2_KHR};
    count = 1;
    r = vkGetPhysicalDeviceDisplayProperties2KHR(gpu, &count, &display2);
    CHECK(r == VK_SUCCESS && count == 1 && display2.displayProperties.display == display.display,
          "VK_KHR_get_display_properties2 doesn't offer the same display");

    VkDisplayKHR drm_display = VK_NULL_HANDLE;
    r = vkGetDrmDisplayEXT(gpu, -1, 1, &drm_display);
    CHECK(r == VK_SUCCESS && drm_display == display.display, "vkGetDrmDisplayEXT: %d", r);
    CHECK(vkAcquireDrmDisplayEXT(gpu, -1, display.display) == VK_SUCCESS, "vkAcquireDrmDisplayEXT failed");

    VkDisplayModePropertiesKHR mode = {0};
    count = 1;
    r = vkGetDisplayModePropertiesKHR(gpu, display.display, &count, &mode);
    CHECK(r == VK_SUCCESS && count == 1 && mode.parameters.refreshRate > 0, "no display mode (%d, %u)", r, count);
    if (!g_failed)
        printf("display: %s, %ux%u at %.2f Hz\n", display.displayName ? display.displayName : "(unnamed)",
               mode.parameters.visibleRegion.width, mode.parameters.visibleRegion.height,
               mode.parameters.refreshRate / 1000.0);
    CHECK(vkReleaseDisplayEXT(gpu, display.display) == VK_SUCCESS, "vkReleaseDisplayEXT failed");

    vkDestroyInstance(instance, NULL);
    if (!g_failed) printf("ok: with the layer, the GPU and the headset's display\n");
    return g_failed;
}
