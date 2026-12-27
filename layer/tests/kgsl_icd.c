// A stand-in for Turnip on KGSL, the Quest's GPU driver, as far as instance
// extensions go: a Vulkan driver with one GPU, which it won't give to an
// instance that enabled VK_KHR_display. Mesa's KGSL backend refuses those
// ("I can't KHR_display"), so vkEnumeratePhysicalDevices fails for them.
//
// Its GPU lacks some features, as Adreno lacks some the Frame's driver may
// ask for, and it refuses a device that asks for one as Mesa does
// (VK_ERROR_FEATURE_NOT_PRESENT). It makes no device: it can't run work.
//
// It writes the instance extensions it was given, whether it refused, and
// each device it was asked for, to $S2Q_TEST_ICD_LOG:
//   instance: VK_KHR_surface,VK_EXT_display_surface_counter
//   gpus: 1                       (or: gpus: refused, I can't KHR_display)
//   device 1: refused, it lacks shaderFloat64 (or: features ok)
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include <vulkan/vk_icd.h>
#include <vulkan/vulkan.h>

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EXPORT __attribute__((visibility("default")))

struct stand_in_instance {
    VK_LOADER_DATA loader;  // dispatchable: the loader's slot comes first
    int display_enabled;
};

struct stand_in_gpu {
    VK_LOADER_DATA loader;
};

static struct stand_in_gpu g_gpu;
static int g_devices;  // how many it was asked for

static const VkExtensionProperties kInstanceExtensions[] = {
    {VK_KHR_SURFACE_EXTENSION_NAME, 25},
    {VK_KHR_DISPLAY_EXTENSION_NAME, 23},
    {VK_KHR_GET_DISPLAY_PROPERTIES_2_EXTENSION_NAME, 1},
    {VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME, 2},
    {VK_EXT_DIRECT_MODE_DISPLAY_EXTENSION_NAME, 1},
    {"VK_EXT_acquire_xlib_display", 1},
    {VK_EXT_ACQUIRE_DRM_DISPLAY_EXTENSION_NAME, 1},
    {VK_EXT_DISPLAY_SURFACE_COUNTER_EXTENSION_NAME, 1},
};
#define INSTANCE_EXTENSION_COUNT (sizeof(kInstanceExtensions) / sizeof(kInstanceExtensions[0]))

static void note(const char *fmt, const char *text) {
    const char *path = getenv("S2Q_TEST_ICD_LOG");
    FILE *f = path && *path ? fopen(path, "a") : NULL;
    if (!f) return;
    fprintf(f, fmt, text);
    fclose(f);
}

static VKAPI_ATTR VkResult VKAPI_CALL EnumerateInstanceExtensionProperties(const char *layer, uint32_t *count,
                                                                         VkExtensionProperties *props) {
    if (layer) return VK_ERROR_LAYER_NOT_PRESENT;
    if (!props) {
        *count = INSTANCE_EXTENSION_COUNT;
        return VK_SUCCESS;
    }
    uint32_t n = *count < INSTANCE_EXTENSION_COUNT ? *count : (uint32_t)INSTANCE_EXTENSION_COUNT;
    memcpy(props, kInstanceExtensions, n * sizeof(*props));
    *count = n;
    return n < INSTANCE_EXTENSION_COUNT ? VK_INCOMPLETE : VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL EnumerateInstanceVersion(uint32_t *version) {
    *version = VK_API_VERSION_1_3;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL CreateInstance(const VkInstanceCreateInfo *info,
                                                     const VkAllocationCallbacks *alloc, VkInstance *instance) {
    (void)alloc;
    char names[2048] = "";
    int display = 0;
    for (uint32_t i = 0; i < info->enabledExtensionCount; i++) {
        const char *e = info->ppEnabledExtensionNames[i];
        int known = 0;
        for (size_t k = 0; k < INSTANCE_EXTENSION_COUNT; k++) known |= !strcmp(e, kInstanceExtensions[k].extensionName);
        if (!known) return VK_ERROR_EXTENSION_NOT_PRESENT;  // as Mesa's vk_instance_init
        display |= !strcmp(e, VK_KHR_DISPLAY_EXTENSION_NAME);
        if (i) strncat(names, ",", sizeof(names) - strlen(names) - 1);
        strncat(names, e, sizeof(names) - strlen(names) - 1);
    }
    struct stand_in_instance *inst = calloc(1, sizeof(*inst));
    if (!inst) return VK_ERROR_OUT_OF_HOST_MEMORY;
    set_loader_magic_value(inst);
    inst->display_enabled = display;
    note("instance: %s\n", names);
    *instance = (VkInstance)inst;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL DestroyInstance(VkInstance instance, const VkAllocationCallbacks *alloc) {
    (void)alloc;
    free(instance);
}

static VKAPI_ATTR VkResult VKAPI_CALL EnumeratePhysicalDevices(VkInstance instance, uint32_t *count,
                                                               VkPhysicalDevice *gpus) {
    if (((struct stand_in_instance *)instance)->display_enabled) {
        note("gpus: %s\n", "refused, I can't KHR_display");
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (!gpus) {
        *count = 1;
        return VK_SUCCESS;
    }
    if (*count < 1) return VK_INCOMPLETE;
    set_loader_magic_value(&g_gpu);
    gpus[0] = (VkPhysicalDevice)&g_gpu;
    *count = 1;
    note("gpus: %s\n", "1");
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL GetPhysicalDeviceProperties(VkPhysicalDevice gpu, VkPhysicalDeviceProperties *p) {
    (void)gpu;
    memset(p, 0, sizeof(*p));
    p->apiVersion = VK_API_VERSION_1_3;
    p->driverVersion = 1;
    p->vendorID = 0x5143;  // Qualcomm
    p->deviceID = 0x43050a01;
    p->deviceType = VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
    snprintf(p->deviceName, sizeof(p->deviceName), "Stand-in for Turnip on KGSL");
}

static VKAPI_ATTR void VKAPI_CALL GetPhysicalDeviceProperties2(VkPhysicalDevice gpu, VkPhysicalDeviceProperties2 *p) {
    GetPhysicalDeviceProperties(gpu, &p->properties);
}

static const VkExtensionProperties kDeviceExtensions[] = {
    {VK_KHR_SWAPCHAIN_EXTENSION_NAME, 70},
    {VK_EXT_ROBUSTNESS_2_EXTENSION_NAME, 1},
};
#define DEVICE_EXTENSION_COUNT (sizeof(kDeviceExtensions) / sizeof(kDeviceExtensions[0]))

static VKAPI_ATTR VkResult VKAPI_CALL EnumerateDeviceExtensionProperties(VkPhysicalDevice gpu, const char *layer,
                                                                       uint32_t *count, VkExtensionProperties *props) {
    (void)gpu;
    if (layer) return VK_ERROR_LAYER_NOT_PRESENT;
    if (!props) {
        *count = DEVICE_EXTENSION_COUNT;
        return VK_SUCCESS;
    }
    uint32_t n = *count < DEVICE_EXTENSION_COUNT ? *count : (uint32_t)DEVICE_EXTENSION_COUNT;
    memcpy(props, kDeviceExtensions, n * sizeof(*props));
    *count = n;
    return n < DEVICE_EXTENSION_COUNT ? VK_INCOMPLETE : VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL GetPhysicalDeviceQueueFamilyProperties(VkPhysicalDevice gpu, uint32_t *count,
                                                                        VkQueueFamilyProperties *props) {
    (void)gpu;
    if (!props) {
        *count = 1;
        return;
    }
    if (*count < 1) return;
    memset(props, 0, sizeof(*props));
    props->queueFlags = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT;
    props->queueCount = 1;
    *count = 1;
}

static VKAPI_ATTR void VKAPI_CALL GetPhysicalDeviceMemoryProperties(VkPhysicalDevice gpu,
                                                                   VkPhysicalDeviceMemoryProperties *p) {
    (void)gpu;
    memset(p, 0, sizeof(*p));
}

static VKAPI_ATTR void VKAPI_CALL GetPhysicalDeviceFeatures(VkPhysicalDevice gpu, VkPhysicalDeviceFeatures *f) {
    (void)gpu;
    memset(f, 0, sizeof(*f));
    f->samplerAnisotropy = VK_TRUE;
    f->shaderInt16 = VK_TRUE;
}

// The features of the structures it knows; it leaves others as they are.
static void fill_features(void *chain) {
    for (VkBaseOutStructure *p = chain; p; p = p->pNext) {
        if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) {
            VkPhysicalDeviceVulkan12Features *v = (VkPhysicalDeviceVulkan12Features *)p;
            void *next = v->pNext;
            memset(v, 0, sizeof(*v));
            v->sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
            v->pNext = next;
            v->timelineSemaphore = VK_TRUE;
            v->bufferDeviceAddress = VK_TRUE;
        } else if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT) {
            VkPhysicalDeviceRobustness2FeaturesEXT *r = (VkPhysicalDeviceRobustness2FeaturesEXT *)p;
            r->robustBufferAccess2 = VK_TRUE;
            r->robustImageAccess2 = VK_FALSE;
            r->nullDescriptor = VK_TRUE;
        }
    }
}

static VKAPI_ATTR void VKAPI_CALL GetPhysicalDeviceFeatures2(VkPhysicalDevice gpu, VkPhysicalDeviceFeatures2 *f) {
    GetPhysicalDeviceFeatures(gpu, &f->features);
    fill_features(f->pNext);
}

// The first of the n features asked for in `asked` that `has` lacks, or
// NULL. `names` has their names, or is NULL.
static const char *lacked(const VkBool32 *asked, const VkBool32 *has, size_t n, const char *const *names) {
    for (size_t i = 0; i < n; i++)
        if (asked[i] && !has[i]) return names ? names[i] : "a feature";
    return NULL;
}

// The rest of what the loader requires of a driver. The test needs no
// formats and creates no device.
static VKAPI_ATTR void VKAPI_CALL GetPhysicalDeviceFormatProperties(VkPhysicalDevice gpu, VkFormat format,
                                                                   VkFormatProperties *p) {
    (void)gpu;
    (void)format;
    memset(p, 0, sizeof(*p));
}

static VKAPI_ATTR VkResult VKAPI_CALL GetPhysicalDeviceImageFormatProperties(VkPhysicalDevice gpu, VkFormat format,
                                                                            VkImageType type, VkImageTiling tiling,
                                                                            VkImageUsageFlags usage,
                                                                            VkImageCreateFlags flags,
                                                                            VkImageFormatProperties *p) {
    (void)gpu, (void)format, (void)type, (void)tiling, (void)usage, (void)flags;
    memset(p, 0, sizeof(*p));
    return VK_ERROR_FORMAT_NOT_SUPPORTED;
}

static VKAPI_ATTR void VKAPI_CALL GetPhysicalDeviceSparseImageFormatProperties(
    VkPhysicalDevice gpu, VkFormat format, VkImageType type, VkSampleCountFlagBits samples, VkImageUsageFlags usage,
    VkImageTiling tiling, uint32_t *count, VkSparseImageFormatProperties *props) {
    (void)gpu, (void)format, (void)type, (void)samples, (void)usage, (void)tiling, (void)props;
    *count = 0;
}

static VKAPI_ATTR VkResult VKAPI_CALL CreateDevice(VkPhysicalDevice gpu, const VkDeviceCreateInfo *info,
                                                   const VkAllocationCallbacks *alloc, VkDevice *device) {
    (void)alloc, (void)device;
    char key[32];
    snprintf(key, sizeof(key), "device %d: %%s\n", ++g_devices);
    // What it has, and what was asked for, as Mesa checks them.
    VkPhysicalDeviceFeatures core;
    GetPhysicalDeviceFeatures(gpu, &core);
    VkPhysicalDeviceVulkan12Features v12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceRobustness2FeaturesEXT rob = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT};
    v12.pNext = &rob;
    fill_features(&v12);
    static const char *const kCoreNames[sizeof(VkPhysicalDeviceFeatures) / sizeof(VkBool32)] = {
        [offsetof(VkPhysicalDeviceFeatures, shaderFloat64) / sizeof(VkBool32)] = "shaderFloat64",
    };
    const char *missing = NULL;
    if (info->pEnabledFeatures)
        missing = lacked((const VkBool32 *)info->pEnabledFeatures, (const VkBool32 *)&core,
                         sizeof(core) / sizeof(VkBool32), kCoreNames);
    for (const VkBaseInStructure *p = info->pNext; p && !missing; p = p->pNext) {
        if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2) {
            missing = lacked((const VkBool32 *)&((const VkPhysicalDeviceFeatures2 *)p)->features,
                             (const VkBool32 *)&core, sizeof(core) / sizeof(VkBool32), kCoreNames);
        } else if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) {
            const VkPhysicalDeviceVulkan12Features *a = (const void *)p;
            const size_t n = offsetof(VkPhysicalDeviceVulkan12Features, subgroupBroadcastDynamicId) + sizeof(VkBool32) -
                             offsetof(VkPhysicalDeviceVulkan12Features, samplerMirrorClampToEdge);
            missing = lacked(&a->samplerMirrorClampToEdge, &v12.samplerMirrorClampToEdge, n / sizeof(VkBool32), NULL);
        } else if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT) {
            const VkPhysicalDeviceRobustness2FeaturesEXT *a = (const void *)p;
            missing = lacked(&a->robustBufferAccess2, &rob.robustBufferAccess2, 3, NULL);
        }
    }
    if (missing) {
        char text[128];
        snprintf(text, sizeof(text), "refused, it lacks %s", missing);
        note(key, text);
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    note(key, "features ok");
    return VK_ERROR_INITIALIZATION_FAILED;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice device, const char *name) {
    (void)device, (void)name;
    return NULL;
}

EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char *name) {
    (void)instance;
#define FN(n)                                                \
    if (!strcmp(name, "vk" #n) || !strcmp(name, "vk" #n "KHR")) \
        return (PFN_vkVoidFunction)n
    FN(EnumerateInstanceExtensionProperties);
    FN(EnumerateInstanceVersion);
    FN(CreateInstance);
    FN(DestroyInstance);
    FN(EnumeratePhysicalDevices);
    FN(GetPhysicalDeviceProperties);
    FN(GetPhysicalDeviceProperties2);
    FN(EnumerateDeviceExtensionProperties);
    FN(GetPhysicalDeviceQueueFamilyProperties);
    FN(GetPhysicalDeviceMemoryProperties);
    FN(GetPhysicalDeviceFeatures);
    FN(GetPhysicalDeviceFeatures2);
    FN(GetPhysicalDeviceFormatProperties);
    FN(GetPhysicalDeviceImageFormatProperties);
    FN(GetPhysicalDeviceSparseImageFormatProperties);
    FN(CreateDevice);
    FN(GetDeviceProcAddr);
#undef FN
    return NULL;
}

EXPORT VKAPI_ATTR VkResult VKAPI_CALL vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *version) {
    if (*version > 5) *version = 5;
    return VK_SUCCESS;
}
