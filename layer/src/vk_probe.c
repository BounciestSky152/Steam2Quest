// s2q-vk-probe: what the guest's Vulkan driver can do, checked before SteamVR
// asks: the GPUs, a device, a piece of GPU work, and memory another process
// can use. Games and Steam's overlay hand their pictures to SteamVR's
// compositor through such memory.
//
// One line per check, then a summary, always the last line:
//   vulkan: Turnip Adreno (TM) 740 (turnip Mesa driver Mesa 25.2.8), Vulkan 1.4.318: device ok, GPU work ok (0.31 ms),
//           shared memory ok (dma-buf); lacks VK_EXT_physical_device_drm
//
// Exits 0 when the device and the GPU work are fine, 1 when one of them is
// not, 2 when there is no Vulkan loader. It loads the guest's own loader
// (libvulkan.so.1), so it links nothing but the C library.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define WORK_SIZE (1u << 20)
#define PATTERN 0x53325121u  // "S2Q!"
#define WAIT_NS 5000000000ull

static struct {
    PFN_vkGetInstanceProcAddr GetInstanceProcAddr;
    PFN_vkEnumerateInstanceVersion EnumerateInstanceVersion;
    PFN_vkCreateInstance CreateInstance;
    PFN_vkDestroyInstance DestroyInstance;
    PFN_vkEnumeratePhysicalDevices EnumeratePhysicalDevices;
    PFN_vkGetPhysicalDeviceProperties GetPhysicalDeviceProperties;
    PFN_vkGetPhysicalDeviceProperties2 GetPhysicalDeviceProperties2;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties GetPhysicalDeviceQueueFamilyProperties;
    PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties;
    PFN_vkGetPhysicalDeviceExternalBufferProperties GetPhysicalDeviceExternalBufferProperties;
    PFN_vkEnumerateDeviceExtensionProperties EnumerateDeviceExtensionProperties;
    PFN_vkCreateDevice CreateDevice;
    PFN_vkGetDeviceProcAddr GetDeviceProcAddr;
    PFN_vkDestroyDevice DestroyDevice;
    PFN_vkGetDeviceQueue GetDeviceQueue;
    PFN_vkCreateBuffer CreateBuffer;
    PFN_vkDestroyBuffer DestroyBuffer;
    PFN_vkGetBufferMemoryRequirements GetBufferMemoryRequirements;
    PFN_vkAllocateMemory AllocateMemory;
    PFN_vkFreeMemory FreeMemory;
    PFN_vkBindBufferMemory BindBufferMemory;
    PFN_vkMapMemory MapMemory;
    PFN_vkUnmapMemory UnmapMemory;
    PFN_vkInvalidateMappedMemoryRanges InvalidateMappedMemoryRanges;
    PFN_vkCreateCommandPool CreateCommandPool;
    PFN_vkDestroyCommandPool DestroyCommandPool;
    PFN_vkAllocateCommandBuffers AllocateCommandBuffers;
    PFN_vkBeginCommandBuffer BeginCommandBuffer;
    PFN_vkEndCommandBuffer EndCommandBuffer;
    PFN_vkCmdFillBuffer CmdFillBuffer;
    PFN_vkQueueSubmit QueueSubmit;
    PFN_vkCreateFence CreateFence;
    PFN_vkDestroyFence DestroyFence;
    PFN_vkWaitForFences WaitForFences;
    PFN_vkGetMemoryFdKHR GetMemoryFdKHR;
    PFN_vkGetMemoryFdPropertiesKHR GetMemoryFdPropertiesKHR;
    PFN_vkGetPhysicalDeviceExternalSemaphoreProperties GetPhysicalDeviceExternalSemaphoreProperties;
    PFN_vkGetPhysicalDeviceExternalFenceProperties GetPhysicalDeviceExternalFenceProperties;
    PFN_vkGetPhysicalDeviceImageFormatProperties2 GetPhysicalDeviceImageFormatProperties2;
    PFN_vkCreateSemaphore CreateSemaphore;
    PFN_vkDestroySemaphore DestroySemaphore;
    PFN_vkGetSemaphoreFdKHR GetSemaphoreFdKHR;
    PFN_vkImportSemaphoreFdKHR ImportSemaphoreFdKHR;
} vk;

static VkInstance g_instance;
static VkDevice g_device;
static VkPhysicalDeviceMemoryProperties g_memory;

static const char *result_name(VkResult r) {
    switch (r) {
#define NAME(x) \
    case x:     \
        return #x;
        NAME(VK_SUCCESS)
        NAME(VK_NOT_READY)
        NAME(VK_TIMEOUT)
        NAME(VK_INCOMPLETE)
        NAME(VK_ERROR_OUT_OF_HOST_MEMORY)
        NAME(VK_ERROR_OUT_OF_DEVICE_MEMORY)
        NAME(VK_ERROR_INITIALIZATION_FAILED)
        NAME(VK_ERROR_DEVICE_LOST)
        NAME(VK_ERROR_MEMORY_MAP_FAILED)
        NAME(VK_ERROR_LAYER_NOT_PRESENT)
        NAME(VK_ERROR_EXTENSION_NOT_PRESENT)
        NAME(VK_ERROR_FEATURE_NOT_PRESENT)
        NAME(VK_ERROR_INCOMPATIBLE_DRIVER)
        NAME(VK_ERROR_TOO_MANY_OBJECTS)
        NAME(VK_ERROR_FORMAT_NOT_SUPPORTED)
        NAME(VK_ERROR_INVALID_EXTERNAL_HANDLE)
        NAME(VK_ERROR_NOT_PERMITTED_KHR)
        NAME(VK_ERROR_UNKNOWN)
#undef NAME
    default:
        return "VK_ERROR";
    }
}

// "VK_ERROR_OUT_OF_DEVICE_MEMORY (-2)", in a buffer of its own per call site.
#define RESULT(r, buf) (snprintf(buf, sizeof(buf), "%s (%d)", result_name(r), (int)(r)), buf)

static double now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

// Device extensions SteamVR's compositor, gamescope or Steam use.
static const char *const kWanted[] = {
    VK_KHR_SWAPCHAIN_EXTENSION_NAME,
    VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
    VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
    VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
    VK_KHR_EXTERNAL_FENCE_FD_EXTENSION_NAME,
    VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
    VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME,
    VK_EXT_ROBUSTNESS_2_EXTENSION_NAME,
    VK_EXT_GLOBAL_PRIORITY_EXTENSION_NAME,
    VK_EXT_DISPLAY_CONTROL_EXTENSION_NAME,
    VK_KHR_PRESENT_ID_EXTENSION_NAME,
    VK_KHR_PRESENT_WAIT_EXTENSION_NAME,
    VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME,
    VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME,
    VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME,
};

static int has_extension(const VkExtensionProperties *exts, uint32_t n, const char *name) {
    for (uint32_t i = 0; i < n; i++)
        if (!strcmp(exts[i].extensionName, name)) return 1;
    return 0;
}

// A memory type in `bits` with all of `want`, or -1.
static int memory_type(uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < g_memory.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (g_memory.memoryTypes[i].propertyFlags & want) == want) return (int)i;
    return -1;
}

// The GPU, its driver and Vulkan version, for the summary.
static void describe(VkPhysicalDevice gpu, int props2, char *out, size_t n) {
    VkPhysicalDeviceProperties p;
    vk.GetPhysicalDeviceProperties(gpu, &p);
    VkPhysicalDeviceDriverProperties driver = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    if (props2 && p.apiVersion >= VK_API_VERSION_1_2) {
        VkPhysicalDeviceProperties2 q = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &driver};
        vk.GetPhysicalDeviceProperties2(gpu, &q);
    }
    snprintf(out, n, "%.*s%s%.*s%s%.*s%s, Vulkan %u.%u.%u", (int)sizeof(p.deviceName), p.deviceName,
             driver.driverName[0] ? " (" : "", (int)sizeof(driver.driverName), driver.driverName,
             driver.driverInfo[0] ? " " : "", (int)sizeof(driver.driverInfo), driver.driverInfo,
             driver.driverName[0] ? ")" : "", VK_API_VERSION_MAJOR(p.apiVersion), VK_API_VERSION_MINOR(p.apiVersion),
             VK_API_VERSION_PATCH(p.apiVersion));
}

// A fill of a host-visible buffer on the GPU, checked from the CPU. Returns
// 1 when it worked; `detail` says how it went.
static int gpu_work(uint32_t family, char *detail, size_t n, double *ms) {
    char rb[64];
    VkResult r;
    int ok = 0;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    const VkBufferCreateInfo bi = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = WORK_SIZE,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
    };
    if ((r = vk.CreateBuffer(g_device, &bi, NULL, &buffer)) != VK_SUCCESS) {
        snprintf(detail, n, "vkCreateBuffer: %s", RESULT(r, rb));
        goto out;
    }
    VkMemoryRequirements req;
    vk.GetBufferMemoryRequirements(g_device, buffer, &req);
    int type = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    const int coherent = type >= 0;
    if (type < 0) type = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    if (type < 0) {
        snprintf(detail, n, "no memory the CPU can read for a buffer");
        goto out;
    }
    const VkMemoryAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req.size,
        .memoryTypeIndex = (uint32_t)type,
    };
    if ((r = vk.AllocateMemory(g_device, &ai, NULL, &memory)) != VK_SUCCESS) {
        snprintf(detail, n, "vkAllocateMemory of %u KiB: %s", (unsigned)(req.size >> 10), RESULT(r, rb));
        goto out;
    }
    if ((r = vk.BindBufferMemory(g_device, buffer, memory, 0)) != VK_SUCCESS) {
        snprintf(detail, n, "vkBindBufferMemory: %s", RESULT(r, rb));
        goto out;
    }
    uint32_t *words;
    if ((r = vk.MapMemory(g_device, memory, 0, WORK_SIZE, 0, (void **)&words)) != VK_SUCCESS) {
        snprintf(detail, n, "vkMapMemory: %s", RESULT(r, rb));
        goto out;
    }
    memset(words, 0, WORK_SIZE);
    const VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = family};
    if ((r = vk.CreateCommandPool(g_device, &pi, NULL, &pool)) != VK_SUCCESS) {
        snprintf(detail, n, "vkCreateCommandPool: %s", RESULT(r, rb));
        goto out;
    }
    VkCommandBuffer cmd;
    const VkCommandBufferAllocateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    const VkCommandBufferBeginInfo begin = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    const VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if ((r = vk.AllocateCommandBuffers(g_device, &ci, &cmd)) != VK_SUCCESS ||
        (r = vk.BeginCommandBuffer(cmd, &begin)) != VK_SUCCESS) {
        snprintf(detail, n, "a command buffer: %s", RESULT(r, rb));
        goto out;
    }
    vk.CmdFillBuffer(cmd, buffer, 0, VK_WHOLE_SIZE, PATTERN);
    if ((r = vk.EndCommandBuffer(cmd)) != VK_SUCCESS || (r = vk.CreateFence(g_device, &fi, NULL, &fence)) != VK_SUCCESS) {
        snprintf(detail, n, "recording the work: %s", RESULT(r, rb));
        goto out;
    }
    VkQueue queue;
    vk.GetDeviceQueue(g_device, family, 0, &queue);
    const VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd};
    const double start = now_ms();
    if ((r = vk.QueueSubmit(queue, 1, &si, fence)) != VK_SUCCESS) {
        snprintf(detail, n, "vkQueueSubmit: %s", RESULT(r, rb));
        goto out;
    }
    r = vk.WaitForFences(g_device, 1, &fence, VK_TRUE, WAIT_NS);
    *ms = now_ms() - start;
    if (r == VK_TIMEOUT) {
        // The device can't be destroyed with work on it; the process ends.
        snprintf(detail, n, "the GPU didn't finish a 1 MiB fill in %llu s", WAIT_NS / 1000000000ull);
        return 0;
    }
    if (r != VK_SUCCESS) {
        snprintf(detail, n, "vkWaitForFences: %s", RESULT(r, rb));
        goto out;
    }
    if (!coherent) {
        const VkMappedMemoryRange range = {
            .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = memory, .size = VK_WHOLE_SIZE};
        vk.InvalidateMappedMemoryRanges(g_device, 1, &range);
    }
    size_t wrong = 0, first = 0;
    for (size_t i = 0; i < WORK_SIZE / 4; i++)
        if (words[i] != PATTERN && !wrong++) first = i;
    if (wrong) {
        snprintf(detail, n, "the GPU ran it, but %zu of %u words are wrong (the first at %zu: 0x%08x)", wrong,
                 WORK_SIZE / 4, first, words[first]);
        goto out;
    }
    snprintf(detail, n, "filled 1 MiB in %.2f ms, read back right", *ms);
    ok = 1;
out:
    if (fence) vk.DestroyFence(g_device, fence, NULL);
    if (pool) vk.DestroyCommandPool(g_device, pool, NULL);
    if (buffer) vk.DestroyBuffer(g_device, buffer, NULL);
    if (memory) vk.FreeMemory(g_device, memory, NULL);
    return ok;
}

// Memory exported as a file descriptor and imported again, as SteamVR's
// processes pass textures. Returns 1 when it worked.
static int shared_memory(VkPhysicalDevice gpu, int dma_buf, char *detail, size_t n) {
    char rb[64];
    VkResult r;
    int ok = 0, fd = -1;
    const VkExternalMemoryHandleTypeFlagBits type =
        dma_buf ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT : VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    detail[0] = 0;
    const char *kind = dma_buf ? "a dma-buf" : "an opaque fd";
    VkBuffer buffer = VK_NULL_HANDLE, imported_buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE, imported = VK_NULL_HANDLE;
    const VkBufferUsageFlags usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;

    VkExternalBufferProperties props = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
    const VkPhysicalDeviceExternalBufferInfo query = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO, .usage = usage, .handleType = type};
    vk.GetPhysicalDeviceExternalBufferProperties(gpu, &query, &props);
    const VkExternalMemoryFeatureFlags features = props.externalMemoryProperties.externalMemoryFeatures;
    if (!(features & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT)) {
        snprintf(detail, n, "the driver can't export a buffer as %s", kind);
        return 0;
    }
    const int dedicated = (features & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT) != 0;
    const VkExternalMemoryBufferCreateInfo external = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, .handleTypes = type};
    const VkBufferCreateInfo bi = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &external, .size = WORK_SIZE, .usage = usage};
    if ((r = vk.CreateBuffer(g_device, &bi, NULL, &buffer)) != VK_SUCCESS ||
        (r = vk.CreateBuffer(g_device, &bi, NULL, &imported_buffer)) != VK_SUCCESS) {
        snprintf(detail, n, "vkCreateBuffer: %s", RESULT(r, rb));
        goto out;
    }
    VkMemoryRequirements req;
    vk.GetBufferMemoryRequirements(g_device, buffer, &req);
    int index = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (index < 0) index = memory_type(req.memoryTypeBits, 0);
    VkMemoryDedicatedAllocateInfo ded = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .buffer = buffer};
    const VkExportMemoryAllocateInfo export_info = {
        .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, .pNext = dedicated ? &ded : NULL, .handleTypes = type};
    const VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                     .pNext = &export_info,
                                     .allocationSize = req.size,
                                     .memoryTypeIndex = (uint32_t)(index < 0 ? 0 : index)};
    if ((r = vk.AllocateMemory(g_device, &ai, NULL, &memory)) != VK_SUCCESS) {
        snprintf(detail, n, "vkAllocateMemory of 1 MiB to export as %s: %s", kind, RESULT(r, rb));
        goto out;
    }
    if ((r = vk.BindBufferMemory(g_device, buffer, memory, 0)) != VK_SUCCESS) {
        snprintf(detail, n, "vkBindBufferMemory: %s", RESULT(r, rb));
        goto out;
    }
    const VkMemoryGetFdInfoKHR get = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, .memory = memory, .handleType = type};
    if ((r = vk.GetMemoryFdKHR(g_device, &get, &fd)) != VK_SUCCESS) {
        fd = -1;
        snprintf(detail, n, "vkGetMemoryFdKHR as %s: %s", kind, RESULT(r, rb));
        goto out;
    }
    const off_t size = lseek(fd, 0, SEEK_END);
    // The import takes the descriptor it is given.
    const int theirs = dup(fd);
    if (theirs < 0) {
        snprintf(detail, n, "exported %s, but dup failed", kind);
        goto out;
    }
    uint32_t import_bits = req.memoryTypeBits;
    if (dma_buf && vk.GetMemoryFdPropertiesKHR) {
        VkMemoryFdPropertiesKHR fp = {.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
        if ((r = vk.GetMemoryFdPropertiesKHR(g_device, type, theirs, &fp)) != VK_SUCCESS) {
            close(theirs);
            snprintf(detail, n, "exported %s, but vkGetMemoryFdPropertiesKHR: %s", kind, RESULT(r, rb));
            goto out;
        }
        import_bits &= fp.memoryTypeBits;
    }
    int import_index = (import_bits & (1u << ai.memoryTypeIndex)) ? (int)ai.memoryTypeIndex : memory_type(import_bits, 0);
    VkMemoryDedicatedAllocateInfo ded2 = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .buffer = imported_buffer};
    const VkImportMemoryFdInfoKHR import_info = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
                                                 .pNext = dedicated ? &ded2 : NULL,
                                                 .handleType = type,
                                                 .fd = theirs};
    const VkMemoryAllocateInfo ii = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                     .pNext = &import_info,
                                     .allocationSize = req.size,
                                     .memoryTypeIndex = (uint32_t)(import_index < 0 ? 0 : import_index)};
    if ((r = vk.AllocateMemory(g_device, &ii, NULL, &imported)) != VK_SUCCESS) {
        close(theirs);
        snprintf(detail, n, "exported %s, but importing it again: %s", kind, RESULT(r, rb));
        goto out;
    }
    if ((r = vk.BindBufferMemory(g_device, imported_buffer, imported, 0)) != VK_SUCCESS) {
        snprintf(detail, n, "imported %s, but vkBindBufferMemory: %s", kind, RESULT(r, rb));
        goto out;
    }
    snprintf(detail, n, "1 MiB exported as %s%s and imported again", kind,
             size > 0 ? (size >= (off_t)WORK_SIZE ? "" : " (smaller than asked)") : "");
    ok = 1;
out:
    if (fd >= 0) close(fd);
    if (imported_buffer) vk.DestroyBuffer(g_device, imported_buffer, NULL);
    if (buffer) vk.DestroyBuffer(g_device, buffer, NULL);
    if (imported) vk.FreeMemory(g_device, imported, NULL);
    if (memory) vk.FreeMemory(g_device, memory, NULL);
    return ok;
}

// "yes" or "no" for a feature query's export and import bits.
static const char *can(uint32_t features, uint32_t exportable, uint32_t importable) {
    return (features & exportable) && (features & importable) ? "yes"
           : (features & exportable)                          ? "export only"
           : (features & importable)                          ? "import only"
                                                              : "no";
}

// What else can go to another process: semaphores and fences, which say when
// a picture is done, and images. Then a semaphore signalled by one submit,
// exported as a sync fd, imported into another semaphore and waited on by a
// second submit, which is how a sync fd goes from a client to the
// compositor. `sync` gets the short answer for the summary ("sync fd
// only"), `detail` how the round trip went. Returns 1 when it worked.
static int sync_sharing(VkPhysicalDevice gpu, uint32_t family, int fd_semaphores, char *sync, size_t sync_n,
                        char *detail, size_t n) {
    char rb[64];
    VkResult r;
    VkExternalSemaphoreProperties sp = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES};
    VkPhysicalDeviceExternalSemaphoreInfo si = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO};
    const uint32_t se = VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT, sim = VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT;
    si.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
    vk.GetPhysicalDeviceExternalSemaphoreProperties(gpu, &si, &sp);
    const uint32_t binary_opaque = sp.externalSemaphoreFeatures;
    si.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
    vk.GetPhysicalDeviceExternalSemaphoreProperties(gpu, &si, &sp);
    const uint32_t binary_sync = sp.externalSemaphoreFeatures;
    VkPhysicalDeviceProperties p;
    vk.GetPhysicalDeviceProperties(gpu, &p);
    uint32_t timeline_opaque = 0;
    if (p.apiVersion >= VK_API_VERSION_1_2) {
        const VkSemaphoreTypeCreateInfo timeline = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                                                    .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE};
        si.pNext = &timeline;
        si.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
        vk.GetPhysicalDeviceExternalSemaphoreProperties(gpu, &si, &sp);
        timeline_opaque = sp.externalSemaphoreFeatures;
        si.pNext = NULL;
    }
    printf("semaphores to share: binary as opaque fd: %s; binary as sync fd: %s; timeline as opaque fd: %s\n",
           can(binary_opaque, se, sim), can(binary_sync, se, sim),
           p.apiVersion >= VK_API_VERSION_1_2 ? can(timeline_opaque, se, sim) : "not asked (Vulkan 1.1)");
    VkExternalFenceProperties fp = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_FENCE_PROPERTIES};
    VkPhysicalDeviceExternalFenceInfo fi = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_FENCE_INFO,
                                            .handleType = VK_EXTERNAL_FENCE_HANDLE_TYPE_OPAQUE_FD_BIT};
    vk.GetPhysicalDeviceExternalFenceProperties(gpu, &fi, &fp);
    const uint32_t fence_opaque = fp.externalFenceFeatures;
    fi.handleType = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT;
    vk.GetPhysicalDeviceExternalFenceProperties(gpu, &fi, &fp);
    const uint32_t fe = VK_EXTERNAL_FENCE_FEATURE_EXPORTABLE_BIT, fim = VK_EXTERNAL_FENCE_FEATURE_IMPORTABLE_BIT;
    printf("fences to share: as opaque fd: %s; as sync fd: %s\n", can(fence_opaque, fe, fim),
           can(fp.externalFenceFeatures, fe, fim));
    // An eye texture, as a client hands it over.
    static const VkExternalMemoryHandleTypeFlagBits image_types[] = {VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,
                                                                      VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    char images[2][32];
    for (int i = 0; i < 2; i++) {
        const VkPhysicalDeviceExternalImageFormatInfo ext = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO, .handleType = image_types[i]};
        const VkPhysicalDeviceImageFormatInfo2 info = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
            .pNext = &ext,
            .format = VK_FORMAT_R8G8B8A8_SRGB,
            .type = VK_IMAGE_TYPE_2D,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT};
        VkExternalImageFormatProperties ep = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
        VkImageFormatProperties2 props = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, .pNext = &ep};
        r = vk.GetPhysicalDeviceImageFormatProperties2(gpu, &info, &props);
        const uint32_t f = ep.externalMemoryProperties.externalMemoryFeatures;
        snprintf(images[i], sizeof(images[i]), "%s%s",
                 r == VK_SUCCESS ? can(f, VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT, VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT)
                                 : "no",
                 r == VK_SUCCESS && (f & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT) ? " (dedicated only)" : "");
    }
    printf("eye textures to share (R8G8B8A8_SRGB, optimal tiling): as opaque fd: %s; as dma-buf: %s\n", images[0],
           images[1]);

    const int opaque = (binary_opaque & se) && (binary_opaque & sim);
    const int sync_fd = (binary_sync & se) && (binary_sync & sim);
    snprintf(sync, sync_n, "%s", opaque && sync_fd ? "opaque fd and sync fd"
                                 : sync_fd         ? "sync fd only"
                                 : opaque          ? "opaque fd only"
                                                   : "none");
    if (!sync_fd || !fd_semaphores || !vk.GetSemaphoreFdKHR || !vk.ImportSemaphoreFdKHR) {
        snprintf(detail, n, "not tried: the driver can't share semaphores as sync fds");
        return 0;
    }
    int ok = 0, fd = -1;
    VkSemaphore signalled = VK_NULL_HANDLE, imported = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    const VkExportSemaphoreCreateInfo export_info = {.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
                                                     .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
    const VkSemaphoreCreateInfo exportable = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &export_info};
    const VkSemaphoreCreateInfo plain = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    const VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if ((r = vk.CreateSemaphore(g_device, &exportable, NULL, &signalled)) != VK_SUCCESS ||
        (r = vk.CreateSemaphore(g_device, &plain, NULL, &imported)) != VK_SUCCESS ||
        (r = vk.CreateFence(g_device, &fci, NULL, &fence)) != VK_SUCCESS) {
        snprintf(detail, n, "creating the semaphores: %s", RESULT(r, rb));
        goto out;
    }
    VkQueue queue;
    vk.GetDeviceQueue(g_device, family, 0, &queue);
    const VkSubmitInfo signal = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .signalSemaphoreCount = 1, .pSignalSemaphores = &signalled};
    if ((r = vk.QueueSubmit(queue, 1, &signal, VK_NULL_HANDLE)) != VK_SUCCESS) {
        snprintf(detail, n, "the submit that signals it: %s", RESULT(r, rb));
        goto out;
    }
    const VkSemaphoreGetFdInfoKHR get = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
                                         .semaphore = signalled,
                                         .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
    if ((r = vk.GetSemaphoreFdKHR(g_device, &get, &fd)) != VK_SUCCESS) {
        fd = -1;
        snprintf(detail, n, "vkGetSemaphoreFdKHR: %s", RESULT(r, rb));
        goto out;
    }
    // -1 is a sync fd that has signalled already; the import takes the fd.
    const int was_signalled = fd < 0;
    const VkImportSemaphoreFdInfoKHR import_info = {.sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,
                                                    .semaphore = imported,
                                                    .flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
                                                    .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
                                                    .fd = fd};
    if ((r = vk.ImportSemaphoreFdKHR(g_device, &import_info)) != VK_SUCCESS) {
        snprintf(detail, n, "exported a sync fd, but vkImportSemaphoreFdKHR: %s", RESULT(r, rb));
        goto out;
    }
    fd = -1;
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    const VkSubmitInfo wait = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                               .waitSemaphoreCount = 1,
                               .pWaitSemaphores = &imported,
                               .pWaitDstStageMask = &stage};
    if ((r = vk.QueueSubmit(queue, 1, &wait, fence)) != VK_SUCCESS) {
        snprintf(detail, n, "the submit that waits on it: %s", RESULT(r, rb));
        goto out;
    }
    r = vk.WaitForFences(g_device, 1, &fence, VK_TRUE, WAIT_NS);
    if (r == VK_TIMEOUT) {
        snprintf(detail, n, "the submit waiting on the imported sync fd didn't finish in %llu s", WAIT_NS / 1000000000ull);
        return 0;  // the device can't be destroyed with work on it
    }
    if (r != VK_SUCCESS) {
        snprintf(detail, n, "vkWaitForFences: %s", RESULT(r, rb));
        goto out;
    }
    snprintf(detail, n, "signalled by one submit, exported%s, imported and waited on by another",
             was_signalled ? " (already signalled)" : "");
    ok = 1;
out:
    if (fd >= 0) close(fd);
    if (fence) vk.DestroyFence(g_device, fence, NULL);
    if (imported) vk.DestroySemaphore(g_device, imported, NULL);
    if (signalled) vk.DestroySemaphore(g_device, signalled, NULL);
    return ok;
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    char rb[64];
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        printf("loader: %s\n", dlerror());
        printf("vulkan: no Vulkan loader (libvulkan.so.1) in the guest\n");
        return 2;
    }
    vk.GetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    if (!vk.GetInstanceProcAddr) {
        printf("vulkan: libvulkan.so.1 has no vkGetInstanceProcAddr\n");
        return 2;
    }
#define LOAD_G(n) vk.n = (PFN_vk##n)vk.GetInstanceProcAddr(NULL, "vk" #n)
#define LOAD_I(n) vk.n = (PFN_vk##n)vk.GetInstanceProcAddr(g_instance, "vk" #n)
#define LOAD_D(n) vk.n = (PFN_vk##n)vk.GetDeviceProcAddr(g_device, "vk" #n)
    LOAD_G(EnumerateInstanceVersion);
    LOAD_G(CreateInstance);
    uint32_t loader = VK_API_VERSION_1_0;
    if (vk.EnumerateInstanceVersion) vk.EnumerateInstanceVersion(&loader);
    printf("loader: libvulkan.so.1, Vulkan %u.%u.%u\n", VK_API_VERSION_MAJOR(loader), VK_API_VERSION_MINOR(loader),
           VK_API_VERSION_PATCH(loader));
    if (loader < VK_API_VERSION_1_1) {
        printf("vulkan: the loader has only Vulkan 1.0\n");
        return 1;
    }
    const VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "s2q-vk-probe",
        .apiVersion = loader >= VK_API_VERSION_1_3 ? VK_API_VERSION_1_3 : VK_API_VERSION_1_1,
    };
    const VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VkResult r = vk.CreateInstance(&ici, NULL, &g_instance);
    if (r != VK_SUCCESS) {
        printf("instance: %s\n", RESULT(r, rb));
        printf("vulkan: no instance (%s)\n", RESULT(r, rb));
        return 1;
    }
    LOAD_I(DestroyInstance);
    LOAD_I(EnumeratePhysicalDevices);
    LOAD_I(GetPhysicalDeviceProperties);
    LOAD_I(GetPhysicalDeviceProperties2);
    LOAD_I(GetPhysicalDeviceQueueFamilyProperties);
    LOAD_I(GetPhysicalDeviceMemoryProperties);
    LOAD_I(GetPhysicalDeviceExternalBufferProperties);
    LOAD_I(GetPhysicalDeviceExternalSemaphoreProperties);
    LOAD_I(GetPhysicalDeviceExternalFenceProperties);
    LOAD_I(GetPhysicalDeviceImageFormatProperties2);
    LOAD_I(EnumerateDeviceExtensionProperties);
    LOAD_I(CreateDevice);
    LOAD_I(GetDeviceProcAddr);

    uint32_t count = 0;
    r = vk.EnumeratePhysicalDevices(g_instance, &count, NULL);
    VkPhysicalDevice gpus[8];
    if (count > 8) count = 8;
    if (r == VK_SUCCESS && count) r = vk.EnumeratePhysicalDevices(g_instance, &count, gpus);
    if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || !count) {
        printf("gpus: %s, %u\n", RESULT(r, rb), count);
        printf("vulkan: no GPU (vkEnumeratePhysicalDevices: %s, %u)\n", RESULT(r, rb), count);
        return 1;
    }
    // The first real GPU, or a software renderer if that is all there is.
    VkPhysicalDevice gpu = VK_NULL_HANDLE;
    for (uint32_t i = 0; i < count; i++) {
        VkPhysicalDeviceProperties p;
        vk.GetPhysicalDeviceProperties(gpus[i], &p);
        char what[1024];
        describe(gpus[i], 1, what, sizeof(what));
        printf("gpu %u: %s, type %d\n", i, what, (int)p.deviceType);
        if (p.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU && gpu == VK_NULL_HANDLE) gpu = gpus[i];
    }
    if (gpu == VK_NULL_HANDLE) gpu = gpus[0];
    char what[1024];
    describe(gpu, 1, what, sizeof(what));

    vk.GetPhysicalDeviceMemoryProperties(gpu, &g_memory);
    for (uint32_t i = 0; i < g_memory.memoryHeapCount; i++)
        printf("memory heap %u: %.1f GiB%s\n", i, g_memory.memoryHeaps[i].size / (1024.0 * 1024 * 1024),
               (g_memory.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) ? ", device-local" : "");

    uint32_t next = 0;
    vk.EnumerateDeviceExtensionProperties(gpu, NULL, &next, NULL);
    VkExtensionProperties *exts = calloc(next ? next : 1, sizeof(*exts));
    if (exts) vk.EnumerateDeviceExtensionProperties(gpu, NULL, &next, exts);
    else next = 0;
    char lacks[1024] = "";
    for (size_t i = 0; i < sizeof(kWanted) / sizeof(kWanted[0]); i++) {
        if (has_extension(exts, next, kWanted[i])) continue;
        if (lacks[0]) strncat(lacks, ", ", sizeof(lacks) - strlen(lacks) - 1);
        strncat(lacks, kWanted[i], sizeof(lacks) - strlen(lacks) - 1);
    }
    printf("extensions: %u; of those SteamVR and gamescope use, it lacks %s\n", next, lacks[0] ? lacks : "none");

    // One queue that can do the work: graphics if there is one.
    uint32_t families = 0, family = 0;
    vk.GetPhysicalDeviceQueueFamilyProperties(gpu, &families, NULL);
    VkQueueFamilyProperties fam[16];
    if (families > 16) families = 16;
    vk.GetPhysicalDeviceQueueFamilyProperties(gpu, &families, fam);
    for (uint32_t i = families; i-- > 0;)
        if (fam[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT)) family = i;
    for (uint32_t i = 0; i < families; i++)
        if (fam[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            family = i;
            break;
        }
    const int fd_memory = has_extension(exts, next, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
    const int dma_buf = fd_memory && has_extension(exts, next, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
    const int fd_semaphores = has_extension(exts, next, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME);
    const char *enable[3];
    uint32_t enabled = 0;
    if (fd_memory) enable[enabled++] = VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME;
    if (dma_buf) enable[enabled++] = VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME;
    if (fd_semaphores) enable[enabled++] = VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME;
    const float priority = 1.0f;
    const VkDeviceQueueCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                        .queueFamilyIndex = family,
                                        .queueCount = 1,
                                        .pQueuePriorities = &priority};
    const VkDeviceCreateInfo di = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                                   .queueCreateInfoCount = 1,
                                   .pQueueCreateInfos = &qi,
                                   .enabledExtensionCount = enabled,
                                   .ppEnabledExtensionNames = enable};
    r = vk.CreateDevice(gpu, &di, NULL, &g_device);
    if (r != VK_SUCCESS) {
        printf("device: %s\n", RESULT(r, rb));
        printf("vulkan: %s: no device (%s)%s%s\n", what, RESULT(r, rb), lacks[0] ? "; lacks " : "", lacks);
        return 1;
    }
    printf("device: ok, queue family %u\n", family);
    LOAD_D(DestroyDevice);
    LOAD_D(GetDeviceQueue);
    LOAD_D(CreateBuffer);
    LOAD_D(DestroyBuffer);
    LOAD_D(GetBufferMemoryRequirements);
    LOAD_D(AllocateMemory);
    LOAD_D(FreeMemory);
    LOAD_D(BindBufferMemory);
    LOAD_D(MapMemory);
    LOAD_D(UnmapMemory);
    LOAD_D(InvalidateMappedMemoryRanges);
    LOAD_D(CreateCommandPool);
    LOAD_D(DestroyCommandPool);
    LOAD_D(AllocateCommandBuffers);
    LOAD_D(BeginCommandBuffer);
    LOAD_D(EndCommandBuffer);
    LOAD_D(CmdFillBuffer);
    LOAD_D(QueueSubmit);
    LOAD_D(CreateFence);
    LOAD_D(DestroyFence);
    LOAD_D(WaitForFences);
    if (fd_memory) LOAD_D(GetMemoryFdKHR);
    if (dma_buf) LOAD_D(GetMemoryFdPropertiesKHR);
    LOAD_D(CreateSemaphore);
    LOAD_D(DestroySemaphore);
    if (fd_semaphores) {
        LOAD_D(GetSemaphoreFdKHR);
        LOAD_D(ImportSemaphoreFdKHR);
    }

    char work[256], shared[256];
    double ms = 0;
    const int worked = gpu_work(family, work, sizeof(work), &ms);
    printf("gpu work: %s%s\n", worked ? "ok, " : "", work);
    if (!worked && strstr(work, "didn't finish")) {
        printf("vulkan: %s: device ok, GPU work failed: %s\n", what, work);
        return 1;
    }
    // As a dma-buf, which gamescope and Xwayland pass; else as an opaque fd,
    // which only Vulkan can read but SteamVR's processes may use.
    int shares = 0;
    const char *how = "";
    char as_dma_buf[256] = "";
    if (!fd_memory || !vk.GetMemoryFdKHR) {
        snprintf(shared, sizeof(shared), "the driver has no %s", VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
    } else {
        if (dma_buf) {
            shares = shared_memory(gpu, 1, as_dma_buf, sizeof(as_dma_buf));
            printf("shared memory as a dma-buf: %s%s\n", shares ? "ok, " : "", as_dma_buf);
            how = "dma-buf";
        }
        if (!shares) {
            shares = shared_memory(gpu, 0, shared, sizeof(shared));
            printf("shared memory as an opaque fd: %s%s\n", shares ? "ok, " : "", shared);
            how = "opaque fd";
        }
    }

    char summary_work[300];
    if (worked) snprintf(summary_work, sizeof(summary_work), "GPU work ok (%.2f ms)", ms);
    else snprintf(summary_work, sizeof(summary_work), "GPU work failed: %s", work);
    char sync[160], sync_detail[256];
    const int sync_ok = sync_sharing(gpu, family, fd_semaphores, sync, sizeof(sync), sync_detail, sizeof(sync_detail));
    printf("semaphore through a sync fd: %s%s\n", sync_ok ? "ok, " : "", sync_detail);

    char summary_shared[600];
    if (shares && as_dma_buf[0] && strcmp(how, "dma-buf"))
        snprintf(summary_shared, sizeof(summary_shared), "ok (opaque fd; not as a dma-buf: %s)", as_dma_buf);
    else if (shares)
        snprintf(summary_shared, sizeof(summary_shared), "ok (%s)", how);
    else if (as_dma_buf[0])
        snprintf(summary_shared, sizeof(summary_shared), "failed: %s; as an opaque fd: %s", as_dma_buf, shared);
    else
        snprintf(summary_shared, sizeof(summary_shared), "failed: %s", shared);
    char summary_sync[700];
    if (sync_ok)
        snprintf(summary_sync, sizeof(summary_sync), "%s (passing one works)", sync);
    else if (strncmp(sync_detail, "not tried", 9))
        snprintf(summary_sync, sizeof(summary_sync), "%s (passing one failed: %s)", sync, sync_detail);
    else
        snprintf(summary_sync, sizeof(summary_sync), "%s", sync);
    printf("vulkan: %s: device ok, %s, shared memory %s, shared semaphores: %s%s%s\n", what, summary_work,
           summary_shared, summary_sync, lacks[0] ? "; lacks " : "", lacks);
    vk.DestroyDevice(g_device, NULL);
    vk.DestroyInstance(g_instance, NULL);
    free(exts);
    return worked ? 0 : 1;
}
