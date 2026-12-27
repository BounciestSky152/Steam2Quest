// VK_LAYER_S2Q_capture: a Vulkan layer for SteamVR's vrcompositor that turns
// its output into frames for the Quest app.
//
// On Linux, vrcompositor drives the headset in direct mode: it finds the
// HMD's display through VK_KHR_display (or the xlib/DRM acquire extensions)
// and presents its final eye images there. Inside the Steam Frame userland on
// a Quest there is no such display, so this layer provides one:
//
//   - a fake display, plane and mode sized like the headset (both eyes side by
//     side), answering every way of finding and acquiring a display;
//   - display-plane surfaces and swapchains on it, whose images the layer owns;
//   - on present, a GPU copy of the image into a bridge frame slot, tagged with
//     the head pose that was current when the image was acquired;
//   - vblank events (VK_EXT_display_control) timed from the Quest's display,
//     and presents paced to it the way the display's swapchain would pace
//     them, with present IDs, present waits and present fences.
//
// If vrcompositor instead renders into an ordinary window the size of the
// headset (extended mode), that swapchain is passed through and copied too.
//
// The layer only does anything in the process named by S2Q_CAPTURE_PROCESS
// (default "vrcompositor"; "*" for any); elsewhere it passes everything on.
// It logs to $S2Q_CAPTURE_LOG, or stderr.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include <vulkan/vk_layer.h>
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <errno.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "device_features.h"
#include "present_timeline.h"
#include "s2q/frame_stats.hpp"
#include "s2q/bridge_client.hpp"

#define S2Q_EXPORT extern "C" __attribute__((visibility("default")))

namespace {

constexpr const char *kLayerName = "VK_LAYER_S2Q_capture";

// ---------------------------------------------------------------- logging

std::mutex g_log_lock;
FILE *g_log = nullptr;

void Log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void Log(const char *fmt, ...) {
    std::lock_guard<std::mutex> lock(g_log_lock);
    if (!g_log) {
        const char *path = getenv("S2Q_CAPTURE_LOG");
        if (path && *path) g_log = fopen(path, "a");
        if (!g_log) g_log = stderr;
    }
    fprintf(g_log, "[s2q-capture %d] ", static_cast<int>(getpid()));
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
}

int64_t Now() { return s2q::NowNs(); }

bool ProcessWanted() {
    const char *want = getenv("S2Q_CAPTURE_PROCESS");
    std::string w = want && *want ? want : "vrcompositor";
    if (w == "*") return true;
    return w == program_invocation_short_name;
}

// ------------------------------------------------------------ the bridge

struct Bridge {
    std::mutex lock;
    s2q::BridgeClient client;
    int64_t last_attempt = 0;

    // Connects lazily, at most once a second. Call with lock held.
    bool Ensure() {
        if (client.connected()) return true;
        const int64_t now = Now();
        if (now - last_attempt < 1000000000LL) return false;
        last_attempt = now;
        std::string err;
        if (client.Connect(s2q::DefaultSocketPath(), S2Q_ROLE_COMPOSITOR, &err, 250)) {
            Log("connected to the bridge at %s", s2q::DefaultSocketPath().c_str());
            return true;
        }
        static bool logged = false;
        if (!logged) Log("bridge not available yet (%s); will keep trying", err.c_str());
        logged = true;
        return false;
    }
};
Bridge g_bridge;

struct DisplayInfo {
    uint32_t width = 3360, height = 1760;  // both eyes side by side
    float refresh_hz = 90.0f;
};

DisplayInfo CurrentDisplay() {
    DisplayInfo d;
    std::lock_guard<std::mutex> lock(g_bridge.lock);
    if (g_bridge.Ensure()) {
        s2q_display disp{};
        if (g_bridge.client.ReadDisplay(&disp) && disp.eye_width && disp.eye_height) {
            d.width = disp.eye_width * 2;
            d.height = disp.eye_height;
            if (disp.refresh_hz > 1.0f) d.refresh_hz = disp.refresh_hz;
        }
    }
    return d;
}

// The next vblank of the Quest's display after `now`. The host publishes
// tracking for each frame's predicted display time, which is vsync-aligned.
int64_t NextVblank(int64_t now, int64_t *period_out = nullptr) {
    int64_t base = 0;
    float hz = 90.0f;
    {
        std::lock_guard<std::mutex> lock(g_bridge.lock);
        if (g_bridge.client.connected()) {
            s2q_tracking t{};
            s2q_display d{};
            if (g_bridge.client.ReadTracking(&t)) base = t.pose_time_ns;
            if (g_bridge.client.ReadDisplay(&d) && d.refresh_hz > 1.0f) hz = d.refresh_hz;
        }
    }
    const int64_t period = static_cast<int64_t>(1e9 / hz);
    if (period_out) *period_out = period;
    if (base <= 0) base = 0;
    // The first vblank strictly after `now` (base may lie in the future:
    // tracking is published for the predicted display time).
    int64_t d = now - base;
    int64_t k = d >= 0 ? d / period + 1 : -((-d) / period);
    if (base + k * period <= now) k++;
    return base + k * period;
}

void SleepUntil(int64_t t) {
    timespec ts{static_cast<time_t>(t / 1000000000LL), static_cast<long>(t % 1000000000LL)};
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {
    }
}

// --------------------------------------------------- dispatch bookkeeping

template <typename T>
void *Key(T handle) {
    return *reinterpret_cast<void **>(handle);
}

#define DECL(name) PFN_vk##name name = nullptr

struct InstanceData {
    VkInstance instance = VK_NULL_HANDLE;
    bool active = false;
    PFN_vkGetInstanceProcAddr next_gipa = nullptr;
    PFN_GetPhysicalDeviceProcAddr next_gpdpa = nullptr;
    DECL(DestroyInstance);
    DECL(GetPhysicalDeviceMemoryProperties);
    DECL(GetPhysicalDeviceFormatProperties);
    DECL(EnumerateDeviceExtensionProperties);
    DECL(GetPhysicalDeviceProperties);
    DECL(GetPhysicalDeviceProperties2);
    DECL(GetPhysicalDeviceProperties2KHR);
    DECL(GetPhysicalDeviceFeatures);
    DECL(GetPhysicalDeviceFeatures2);
    DECL(GetPhysicalDeviceFeatures2KHR);
    DECL(DestroySurfaceKHR);
    DECL(GetPhysicalDeviceSurfaceSupportKHR);
    DECL(GetPhysicalDeviceSurfaceCapabilitiesKHR);
    DECL(GetPhysicalDeviceSurfaceFormatsKHR);
    DECL(GetPhysicalDeviceSurfacePresentModesKHR);
    DECL(GetPhysicalDeviceSurfaceCapabilities2KHR);
    DECL(GetPhysicalDeviceSurfaceFormats2KHR);
    DECL(GetPhysicalDeviceSurfaceCapabilities2EXT);
    DECL(GetPhysicalDevicePresentRectanglesKHR);
    // What can be shared with other processes, as asked when active.
    DECL(GetPhysicalDeviceExternalSemaphoreProperties);
    DECL(GetPhysicalDeviceExternalSemaphorePropertiesKHR);
    DECL(GetPhysicalDeviceExternalFenceProperties);
    DECL(GetPhysicalDeviceExternalFencePropertiesKHR);
    DECL(GetPhysicalDeviceExternalBufferProperties);
    DECL(GetPhysicalDeviceExternalBufferPropertiesKHR);
    DECL(GetPhysicalDeviceImageFormatProperties2);
    DECL(GetPhysicalDeviceImageFormatProperties2KHR);
};

struct QueueInfo {
    uint32_t family = 0;
    std::shared_ptr<std::mutex> lock = std::make_shared<std::mutex>();
};

struct Swapchain;

struct DeviceData {
    VkDevice device = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    InstanceData *inst = nullptr;
    PFN_vkGetDeviceProcAddr next_gdpa = nullptr;
    PFN_vkSetDeviceLoaderData set_loader_data = nullptr;
    VkPhysicalDeviceMemoryProperties mem{};
    VkQueue internal_queue = VK_NULL_HANDLE;  // for signalling acquires on fake swapchains
    std::mutex queues_lock;
    std::unordered_map<VkQueue, QueueInfo> queues;

    DECL(DestroyDevice);
    DECL(GetDeviceQueue);
    DECL(GetDeviceQueue2);
    DECL(QueueSubmit);
    DECL(QueueSubmit2);
    DECL(QueueSubmit2KHR);
    DECL(QueueWaitIdle);
    DECL(QueueBindSparse);
    DECL(DeviceWaitIdle);
    DECL(CreateImage);
    DECL(DestroyImage);
    DECL(GetImageMemoryRequirements);
    DECL(BindImageMemory);
    DECL(CreateBuffer);
    DECL(DestroyBuffer);
    DECL(GetBufferMemoryRequirements);
    DECL(BindBufferMemory);
    DECL(AllocateMemory);
    DECL(FreeMemory);
    DECL(MapMemory);
    DECL(UnmapMemory);
    DECL(InvalidateMappedMemoryRanges);
    DECL(CreateCommandPool);
    DECL(DestroyCommandPool);
    DECL(AllocateCommandBuffers);
    DECL(ResetCommandBuffer);
    DECL(BeginCommandBuffer);
    DECL(EndCommandBuffer);
    DECL(CmdPipelineBarrier);
    DECL(CmdBlitImage);
    DECL(CmdCopyImageToBuffer);
    DECL(CreateFence);
    DECL(DestroyFence);
    DECL(ResetFences);
    DECL(WaitForFences);
    DECL(GetFenceStatus);
    DECL(CreateSemaphore);
    DECL(DestroySemaphore);
    DECL(CreateSwapchainKHR);
    DECL(DestroySwapchainKHR);
    DECL(GetSwapchainImagesKHR);
    DECL(AcquireNextImageKHR);
    DECL(AcquireNextImage2KHR);
    DECL(QueuePresentKHR);
    DECL(GetSwapchainStatusKHR);
    DECL(GetDeviceGroupSurfacePresentModesKHR);
    DECL(WaitForPresentKHR);
    DECL(ReleaseSwapchainImagesEXT);
    PFN_vkReleaseSwapchainImagesEXT ReleaseSwapchainImagesKHR = nullptr;  // the same call, promoted
    DECL(SetHdrMetadataEXT);
    // Memory, semaphores and fences shared with other processes.
    DECL(GetMemoryFdKHR);
    DECL(GetMemoryFdPropertiesKHR);
    DECL(ImportSemaphoreFdKHR);
    DECL(GetSemaphoreFdKHR);
    DECL(ImportFenceFdKHR);
    DECL(GetFenceFdKHR);

    // The queue's family and lock, for queues we've seen.
    QueueInfo *Queue(VkQueue q) {
        std::lock_guard<std::mutex> lock(queues_lock);
        auto it = queues.find(q);
        return it == queues.end() ? nullptr : &it->second;
    }
};

std::mutex g_lock;
std::unordered_map<void *, InstanceData *> g_instances;
std::unordered_map<void *, DeviceData *> g_devices;

InstanceData *Inst(void *key) {
    std::lock_guard<std::mutex> lock(g_lock);
    auto it = g_instances.find(key);
    return it == g_instances.end() ? nullptr : it->second;
}
DeviceData *Dev(void *key) {
    std::lock_guard<std::mutex> lock(g_lock);
    auto it = g_devices.find(key);
    return it == g_devices.end() ? nullptr : it->second;
}

template <typename T, typename S>
VkResult FillArray(uint32_t *count, T *out, const std::vector<S> &src, void (*fill)(T *, const S &)) {
    if (!out) {
        *count = static_cast<uint32_t>(src.size());
        return VK_SUCCESS;
    }
    const uint32_t n = std::min<uint32_t>(*count, static_cast<uint32_t>(src.size()));
    for (uint32_t i = 0; i < n; i++) fill(&out[i], src[i]);
    *count = n;
    return n < src.size() ? VK_INCOMPLETE : VK_SUCCESS;
}

// ------------------------------------------------------- the fake display

struct FakeObject {
    uint64_t tag;
};
FakeObject g_display_obj{0x5332514450ull}, g_mode_obj{0x533251444dull};
const VkDisplayKHR kDisplay = reinterpret_cast<VkDisplayKHR>(&g_display_obj);
const VkDisplayModeKHR kMode = reinterpret_cast<VkDisplayModeKHR>(&g_mode_obj);
constexpr const char *kDisplayName = "Steam2Quest S2Q-HMD";

struct FakeSurface {
    VkInstance instance;
};
std::mutex g_surfaces_lock;
std::unordered_set<VkSurfaceKHR> g_surfaces;

bool IsFake(VkSurfaceKHR s) {
    std::lock_guard<std::mutex> lock(g_surfaces_lock);
    return g_surfaces.count(s) != 0;
}

VkDisplayPropertiesKHR DisplayProps() {
    const DisplayInfo d = CurrentDisplay();
    VkDisplayPropertiesKHR p{};
    p.display = kDisplay;
    p.displayName = kDisplayName;
    p.physicalDimensions = {130, 70};
    p.physicalResolution = {d.width, d.height};
    p.supportedTransforms = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    p.planeReorderPossible = VK_FALSE;
    p.persistentContent = VK_FALSE;
    return p;
}

VkDisplayModePropertiesKHR ModeProps() {
    const DisplayInfo d = CurrentDisplay();
    VkDisplayModePropertiesKHR m{};
    m.displayMode = kMode;
    m.parameters.visibleRegion = {d.width, d.height};
    m.parameters.refreshRate = static_cast<uint32_t>(std::lround(d.refresh_hz * 1000.0f));
    return m;
}

VkDisplayPlaneCapabilitiesKHR PlaneCaps() {
    const DisplayInfo d = CurrentDisplay();
    VkDisplayPlaneCapabilitiesKHR c{};
    c.supportedAlpha = VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR;
    c.minSrcPosition = c.maxSrcPosition = c.minDstPosition = c.maxDstPosition = {0, 0};
    c.minSrcExtent = c.maxSrcExtent = c.minDstExtent = c.maxDstExtent = {d.width, d.height};
    return c;
}

VkSurfaceCapabilitiesKHR FakeSurfaceCaps() {
    const DisplayInfo d = CurrentDisplay();
    VkSurfaceCapabilitiesKHR c{};
    c.minImageCount = 2;
    c.maxImageCount = 4;
    c.currentExtent = c.minImageExtent = c.maxImageExtent = {d.width, d.height};
    c.maxImageArrayLayers = 1;
    c.supportedTransforms = c.currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    c.supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    c.supportedUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                            VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                            VK_IMAGE_USAGE_STORAGE_BIT;
    return c;
}

// Any of them, and a switch between them at any present: the layer's
// swapchain paces each one itself.
const std::vector<VkPresentModeKHR> &FakePresentModes() {
    static const std::vector<VkPresentModeKHR> m = {VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR,
                                                    VK_PRESENT_MODE_MAILBOX_KHR};
    return m;
}

// The fake surface's capabilities, with the structures chained to the query
// filled in (the ones it doesn't know keep what the caller put there).
void FillFakeSurfaceCaps2(VkSurfaceCapabilities2KHR *caps) {
    caps->surfaceCapabilities = FakeSurfaceCaps();
    for (auto *p = static_cast<VkBaseOutStructure *>(caps->pNext); p; p = p->pNext) {
        switch (p->sType) {
        case VK_STRUCTURE_TYPE_SURFACE_PROTECTED_CAPABILITIES_KHR:
            reinterpret_cast<VkSurfaceProtectedCapabilitiesKHR *>(p)->supportsProtected = VK_FALSE;
            break;
        case VK_STRUCTURE_TYPE_SHARED_PRESENT_SURFACE_CAPABILITIES_KHR:
            reinterpret_cast<VkSharedPresentSurfaceCapabilitiesKHR *>(p)->sharedPresentSupportedUsageFlags = 0;
            break;
        case VK_STRUCTURE_TYPE_SURFACE_PRESENT_SCALING_CAPABILITIES_EXT: {
            auto *c = reinterpret_cast<VkSurfacePresentScalingCapabilitiesEXT *>(p);
            c->supportedPresentScaling = 0;
            c->supportedPresentGravityX = c->supportedPresentGravityY = 0;
            c->minScaledImageExtent = c->maxScaledImageExtent = caps->surfaceCapabilities.currentExtent;
            break;
        }
        case VK_STRUCTURE_TYPE_SURFACE_PRESENT_MODE_COMPATIBILITY_EXT: {
            auto *c = reinterpret_cast<VkSurfacePresentModeCompatibilityEXT *>(p);
            const std::vector<VkPresentModeKHR> &m = FakePresentModes();
            if (!c->pPresentModes) {
                c->presentModeCount = static_cast<uint32_t>(m.size());
            } else {
                c->presentModeCount = std::min(c->presentModeCount, static_cast<uint32_t>(m.size()));
                std::copy(m.begin(), m.begin() + c->presentModeCount, c->pPresentModes);
            }
            break;
        }
        default:
            break;
        }
    }
}

const std::vector<VkSurfaceFormatKHR> &FakeFormats() {
    static const std::vector<VkSurfaceFormatKHR> f = {
        {VK_FORMAT_R8G8B8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
        {VK_FORMAT_B8G8R8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
        {VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
        {VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
    };
    return f;
}

// --------------------------------------------------------------- swapchains

bool IsSrgb(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8G8B8A8_SRGB:
    case VK_FORMAT_B8G8R8A8_SRGB:
    case VK_FORMAT_A8B8G8R8_SRGB_PACK32:
        return true;
    default:
        return false;
    }
}

int32_t FindMemoryType(const VkPhysicalDeviceMemoryProperties &mem, uint32_t bits, VkMemoryPropertyFlags want,
                       VkMemoryPropertyFlags fallback = 0) {
    for (VkMemoryPropertyFlags flags : {want, fallback}) {
        if (!flags) continue;
        for (uint32_t i = 0; i < mem.memoryTypeCount; i++) {
            if ((bits & (1u << i)) && (mem.memoryTypes[i].propertyFlags & flags) == flags) return static_cast<int32_t>(i);
        }
    }
    return -1;
}

struct Swapchain {
    DeviceData *dev = nullptr;
    bool fake = false;
    bool capture = false;  // copy presented images to the bridge
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkExtent2D extent{};
    std::vector<VkImage> images;
    std::vector<VkDeviceMemory> memory;  // fake swapchains own their images
    std::vector<bool> acquired;
    uint32_t next = 0;
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;  // fake: how its presents are paced
    s2q::PresentTimeline timeline;                      // fake: when its images are shown and free
    std::vector<s2q_pose> pose;
    std::vector<int64_t> pose_time;
    int64_t created_ns = 0;
    uint64_t frame_index = 0;
    s2q::FrameStats stats;     // captured presents, for capture.log
    s2q::Picture picture;      // a look at a recent frame
    int64_t picture_ns = 0;    // when
    bool have_frame = false;   // the readback buffer holds a captured frame
    bool dumped = false;       // S2Q_CAPTURE_DUMP: a frame was written
    bool dump_failed = false;  // or could not be

    // Capture resources, made on first use.
    uint32_t cap_w = 0, cap_h = 0, cap_stride = 0;
    VkFormat staging_format = VK_FORMAT_UNDEFINED;
    VkImage staging = VK_NULL_HANDLE;
    VkDeviceMemory staging_mem = VK_NULL_HANDLE;
    VkBuffer readback = VK_NULL_HANDLE;
    VkDeviceMemory readback_mem = VK_NULL_HANDLE;
    void *mapped = nullptr;
    bool coherent = true;
    VkCommandPool pool = VK_NULL_HANDLE;
    uint32_t pool_family = UINT32_MAX;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkSemaphore done = VK_NULL_HANDLE;  // signalled for passed-through presents
    bool warned_blit = false;

    void FreeCapture() {
        DeviceData *d = dev;
        if (mapped) d->UnmapMemory(d->device, readback_mem);
        if (readback) d->DestroyBuffer(d->device, readback, nullptr);
        if (readback_mem) d->FreeMemory(d->device, readback_mem, nullptr);
        if (staging) d->DestroyImage(d->device, staging, nullptr);
        if (staging_mem) d->FreeMemory(d->device, staging_mem, nullptr);
        mapped = nullptr;
        have_frame = false;
        readback = VK_NULL_HANDLE;
        readback_mem = staging_mem = VK_NULL_HANDLE;
        staging = VK_NULL_HANDLE;
        cap_w = cap_h = cap_stride = 0;
    }

    void FreeAll() {
        DeviceData *d = dev;
        FreeCapture();
        if (fence) d->DestroyFence(d->device, fence, nullptr);
        if (done) d->DestroySemaphore(d->device, done, nullptr);
        if (pool) d->DestroyCommandPool(d->device, pool, nullptr);
        if (fake) {
            for (VkImage i : images) d->DestroyImage(d->device, i, nullptr);
            for (VkDeviceMemory m : memory) d->FreeMemory(d->device, m, nullptr);
        }
        fence = VK_NULL_HANDLE;
        done = VK_NULL_HANDLE;
        pool = VK_NULL_HANDLE;
        images.clear();
        memory.clear();
    }
};

std::mutex g_swapchains_lock;
std::unordered_map<VkSwapchainKHR, Swapchain *> g_swapchains;

Swapchain *FindSwapchain(VkSwapchainKHR s) {
    std::lock_guard<std::mutex> lock(g_swapchains_lock);
    auto it = g_swapchains.find(s);
    return it == g_swapchains.end() ? nullptr : it->second;
}

// The fence the layer's present submission signals, and the semaphore that
// passed-through presents wait on.
bool EnsureSync(Swapchain *sc) {
    DeviceData *d = sc->dev;
    if (!sc->fence) {
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (d->CreateFence(d->device, &fi, nullptr, &sc->fence) != VK_SUCCESS) return false;
    }
    if (!sc->done) {
        VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        if (d->CreateSemaphore(d->device, &si, nullptr, &sc->done) != VK_SUCCESS) return false;
    }
    return true;
}

// Makes the staging image, readback buffer and command buffer for copying
// `sc`'s images into a frame of w x h.
bool PrepareCapture(Swapchain *sc, uint32_t family, uint32_t w, uint32_t h, uint32_t stride) {
    DeviceData *d = sc->dev;
    if (!EnsureSync(sc)) return false;
    if (sc->pool_family != family) {
        if (sc->pool) d->DestroyCommandPool(d->device, sc->pool, nullptr);
        sc->pool = VK_NULL_HANDLE;
        VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pi.queueFamilyIndex = family;
        if (d->CreateCommandPool(d->device, &pi, nullptr, &sc->pool) != VK_SUCCESS) return false;
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = sc->pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        if (d->AllocateCommandBuffers(d->device, &ai, &sc->cmd) != VK_SUCCESS) return false;
        if (d->set_loader_data) d->set_loader_data(d->device, sc->cmd);
        sc->pool_family = family;
    }
    if (sc->cap_w == w && sc->cap_h == h && sc->cap_stride == stride && sc->readback) return true;

    // The copy is a blit, so the swapchain's format has to allow one.
    VkFormatProperties fp{};
    d->inst->GetPhysicalDeviceFormatProperties(d->phys, sc->format, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT)) {
        if (!sc->warned_blit) Log("capture: format %d can't be blitted; frames are not sent", sc->format);
        sc->warned_blit = true;
        return false;
    }

    sc->FreeCapture();
    sc->staging_format = IsSrgb(sc->format) ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = sc->staging_format;
    ii.extent = {w, h, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (d->CreateImage(d->device, &ii, nullptr, &sc->staging) != VK_SUCCESS) return false;
    VkMemoryRequirements req;
    d->GetImageMemoryRequirements(d->device, sc->staging, &req);
    VkMemoryAllocateInfo mi{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mi.allocationSize = req.size;
    int32_t type = FindMemoryType(d->mem, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    if (type < 0) type = FindMemoryType(d->mem, req.memoryTypeBits, 0, 0);
    mi.memoryTypeIndex = static_cast<uint32_t>(std::max(type, 0));
    if (d->AllocateMemory(d->device, &mi, nullptr, &sc->staging_mem) != VK_SUCCESS) return false;
    d->BindImageMemory(d->device, sc->staging, sc->staging_mem, 0);

    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = static_cast<VkDeviceSize>(stride) * h;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (d->CreateBuffer(d->device, &bi, nullptr, &sc->readback) != VK_SUCCESS) return false;
    d->GetBufferMemoryRequirements(d->device, sc->readback, &req);
    mi.allocationSize = req.size;
    type = FindMemoryType(d->mem, req.memoryTypeBits,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (type < 0) return false;
    sc->coherent = d->mem.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    mi.memoryTypeIndex = static_cast<uint32_t>(type);
    if (d->AllocateMemory(d->device, &mi, nullptr, &sc->readback_mem) != VK_SUCCESS) return false;
    d->BindBufferMemory(d->device, sc->readback, sc->readback_mem, 0);
    if (d->MapMemory(d->device, sc->readback_mem, 0, VK_WHOLE_SIZE, 0, &sc->mapped) != VK_SUCCESS) return false;
    sc->cap_w = w;
    sc->cap_h = h;
    sc->cap_stride = stride;
    Log("capture: %ux%u %s swapchain -> %ux%u frames", sc->extent.width, sc->extent.height,
        IsSrgb(sc->format) ? "sRGB" : "UNORM", w, h);
    return true;
}

void ImageBarrier(DeviceData *d, VkCommandBuffer cb, VkImage image, VkImageLayout from, VkImageLayout to,
                  VkAccessFlags src_access, VkAccessFlags dst_access) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = src_access;
    b.dstAccessMask = dst_access;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    d->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
                          0, nullptr, 1, &b);
}

// Records the copy of image `index` into the readback buffer.
bool RecordCapture(Swapchain *sc, uint32_t index) {
    DeviceData *d = sc->dev;
    VkCommandBuffer cb = sc->cmd;
    d->ResetCommandBuffer(cb, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (d->BeginCommandBuffer(cb, &bi) != VK_SUCCESS) return false;
    VkImage src = sc->images[index];
    ImageBarrier(d, cb, src, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                 VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    ImageBarrier(d, cb, sc->staging, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                 VK_ACCESS_TRANSFER_WRITE_BIT);
    // A blit converts BGRA to RGBA and scales if the sizes differ.
    VkImageBlit blit{};
    blit.srcSubresource = blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[1] = {static_cast<int32_t>(sc->extent.width), static_cast<int32_t>(sc->extent.height), 1};
    blit.dstOffsets[1] = {static_cast<int32_t>(sc->cap_w), static_cast<int32_t>(sc->cap_h), 1};
    const bool same = sc->extent.width == sc->cap_w && sc->extent.height == sc->cap_h;
    d->CmdBlitImage(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sc->staging, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    1, &blit, same ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
    ImageBarrier(d, cb, sc->staging, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                 VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    VkBufferImageCopy copy{};
    copy.bufferRowLength = sc->cap_stride / 4;
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {sc->cap_w, sc->cap_h, 1};
    d->CmdCopyImageToBuffer(cb, sc->staging, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sc->readback, 1, &copy);
    ImageBarrier(d, cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                 VK_ACCESS_TRANSFER_READ_BIT, 0);
    VkBufferMemoryBarrier bb{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    bb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    bb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    bb.srcQueueFamilyIndex = bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bb.buffer = sc->readback;
    bb.size = VK_WHOLE_SIZE;
    d->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &bb, 0,
                          nullptr);
    return d->EndCommandBuffer(cb) == VK_SUCCESS;
}

// Writes the readback buffer to a bridge frame slot; false if the frame was
// not sent.
bool Publish(Swapchain *sc, uint32_t index) {
    DeviceData *d = sc->dev;
    if (!sc->coherent) {
        VkMappedMemoryRange r{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
        r.memory = sc->readback_mem;
        r.size = VK_WHOLE_SIZE;
        d->InvalidateMappedMemoryRanges(d->device, 1, &r);
    }
    // Once a second, a look at what the frame holds: a black headset is then
    // either black here (vrcompositor drew it) or lost on the way.
    const int64_t now = Now();
    if (now - sc->picture_ns >= 1000000000LL) {
        sc->picture = s2q::SamplePicture(sc->mapped, sc->cap_w, sc->cap_h, sc->cap_stride);
        sc->picture_ns = now;
    }
    std::lock_guard<std::mutex> lock(g_bridge.lock);
    if (!g_bridge.client.connected()) return false;
    const int slot = g_bridge.client.BeginFrame();
    if (slot < 0) return false;
    const s2q_frame_slot *meta = g_bridge.client.FrameSlot(slot);
    if (meta->width != sc->cap_w || meta->height != sc->cap_h || meta->stride != sc->cap_stride) {
        // The host changed size; give the slot back as an empty frame.
        g_bridge.client.SubmitFrame(slot, 0, s2q_pose{}, 0);
        return false;
    }
    memcpy(g_bridge.client.FrameData(slot), sc->mapped, static_cast<size_t>(sc->cap_stride) * sc->cap_h);
    const uint64_t n = ++sc->frame_index;
    if (!g_bridge.client.SubmitFrame(slot, n, sc->pose[index], sc->pose_time[index])) {
        Log("bridge closed while sending a frame");
        g_bridge.client.Close();
        return false;
    }
    if (n == 1) Log("first frame sent to the headset");
    return true;
}

// The capture's statistics for the period that just ended, in capture.log:
// how many presents reached the headset, how long vrcompositor waited in
// them, and what a recent frame held.
void LogStats(Swapchain *sc, int64_t now) {
    const s2q::FrameStats::Period p = sc->stats.End(now);
    std::string what = sc->fake ? "headset" : "window";
    char missed[48] = "";
    if (p.missed) snprintf(missed, sizeof missed, ", %u not sent", p.missed);
    char timing[128] = "";
    if (p.done)
        snprintf(timing, sizeof timing, "; a present took %.1f ms (%.1f of it waiting for the GPU), at most %.1f ms",
                 p.busy_ms, p.part_ms, p.busy_max_ms);
    const bool recent = sc->picture_ns && now - sc->picture_ns < 2000000000LL;
    const std::string picture = recent ? s2q::Describe(sc->picture) : "";
    Log("%s frames: %u sent in %.1f s (%.1f a second)%s%s%s%s", what.c_str(), p.done, p.seconds, p.Rate(), missed,
        timing, picture.empty() ? "" : "; picture: ", picture.c_str());
}

// S2Q_CAPTURE_DUMP=1: with each stats line (2 s after the first frame, then
// every 10 s), the frame captured last is written as a PPM, in place of the
// one before: frames/headset.ppm (frames/window.ppm for a window) next to
// the capture log, or in S2Q_CAPTURE_DUMP_DIR. It is the frame as it was
// sent, so a wrong picture on the headset shows whether it was already
// wrong in vrcompositor. Writing it holds up that present for some
// milliseconds.
bool DumpsWanted() {
    const char *v = getenv("S2Q_CAPTURE_DUMP");
    return v && *v && strcmp(v, "0") != 0;
}

std::string DumpDir() {
    const char *dir = getenv("S2Q_CAPTURE_DUMP_DIR");
    if (dir && *dir) return dir;
    const char *log = getenv("S2Q_CAPTURE_LOG");
    const char *slash = log ? strrchr(log, '/') : nullptr;
    if (slash) return std::string(log, static_cast<size_t>(slash - log)) + "/frames";
    return "/tmp/s2q-frames";
}

void DumpFrame(Swapchain *sc) {
    if (!sc->have_frame || !sc->mapped || !DumpsWanted()) return;
    const std::string dir = DumpDir();
    mkdir(dir.c_str(), 0755);  // or it is there already
    const std::string path = dir + (sc->fake ? "/headset.ppm" : "/window.ppm");
    const int64_t from = Now();
    if (!s2q::WritePpm(path, sc->mapped, sc->cap_w, sc->cap_h, sc->cap_stride)) {
        if (!sc->dump_failed) Log("capture: could not write the frame to %s: %s", path.c_str(), strerror(errno));
        sc->dump_failed = true;
        return;
    }
    if (!sc->dumped)
        Log("capture: frame written to %s (%ux%u, %s, in %.0f ms); again with each stats line while "
            "S2Q_CAPTURE_DUMP is set",
            path.c_str(), sc->cap_w, sc->cap_h, IsSrgb(sc->format) ? "from an sRGB swapchain" : "from a UNORM swapchain",
            (Now() - from) / 1e6);
    sc->dumped = true;
}

// Records the head pose for a frame vrcompositor is about to render.
void NoteAcquire(Swapchain *sc, uint32_t index) {
    if (index >= sc->pose.size()) return;
    s2q_pose head{};
    int64_t t = 0;
    {
        std::lock_guard<std::mutex> lock(g_bridge.lock);
        s2q_tracking tr{};
        if (g_bridge.client.connected() && g_bridge.client.ReadTracking(&tr)) {
            head = tr.head;
            t = tr.pose_time_ns;
        }
    }
    sc->pose[index] = head;
    sc->pose_time[index] = t;
}

// Frame size the bridge wants, or false if it isn't connected.
bool BridgeFrameSize(uint32_t *w, uint32_t *h, uint32_t *stride) {
    std::lock_guard<std::mutex> lock(g_bridge.lock);
    if (!g_bridge.Ensure()) return false;
    const s2q_shared *sh = g_bridge.client.shared();
    if (!sh || sh->frame_slot_count == 0) return false;
    *w = sh->frames[0].width;
    *h = sh->frames[0].height;
    *stride = sh->frames[0].stride;
    return *w && *h && *stride >= *w * 4;
}

// ------------------------------------------------- instance-level calls

VKAPI_ATTR VkResult VKAPI_CALL GetPhysicalDeviceDisplayPropertiesKHR(VkPhysicalDevice, uint32_t *count,
                                                                     VkDisplayPropertiesKHR *props) {
    static bool logged = false;
    if (!logged) Log("vkGetPhysicalDeviceDisplayPropertiesKHR: offering %s", kDisplayName);
    logged = true;
    std::vector<VkDisplayPropertiesKHR> v{DisplayProps()};
    return FillArray<VkDisplayPropertiesKHR, VkDisplayPropertiesKHR>(
        count, props, v, [](VkDisplayPropertiesKHR *o, const VkDisplayPropertiesKHR &s) { *o = s; });
}

VKAPI_ATTR VkResult VKAPI_CALL GetPhysicalDeviceDisplayProperties2KHR(VkPhysicalDevice, uint32_t *count,
                                                                      VkDisplayProperties2KHR *props) {
    std::vector<VkDisplayPropertiesKHR> v{DisplayProps()};
    return FillArray<VkDisplayProperties2KHR, VkDisplayPropertiesKHR>(
        count, props, v, [](VkDisplayProperties2KHR *o, const VkDisplayPropertiesKHR &s) { o->displayProperties = s; });
}

VKAPI_ATTR VkResult VKAPI_CALL GetPhysicalDeviceDisplayPlanePropertiesKHR(VkPhysicalDevice, uint32_t *count,
                                                                          VkDisplayPlanePropertiesKHR *props) {
    std::vector<VkDisplayPlanePropertiesKHR> v{{kDisplay, 0}};
    return FillArray<VkDisplayPlanePropertiesKHR, VkDisplayPlanePropertiesKHR>(
        count, props, v, [](VkDisplayPlanePropertiesKHR *o, const VkDisplayPlanePropertiesKHR &s) { *o = s; });
}

VKAPI_ATTR VkResult VKAPI_CALL GetPhysicalDeviceDisplayPlaneProperties2KHR(VkPhysicalDevice, uint32_t *count,
                                                                           VkDisplayPlaneProperties2KHR *props) {
    std::vector<VkDisplayPlanePropertiesKHR> v{{kDisplay, 0}};
    return FillArray<VkDisplayPlaneProperties2KHR, VkDisplayPlanePropertiesKHR>(
        count, props, v,
        [](VkDisplayPlaneProperties2KHR *o, const VkDisplayPlanePropertiesKHR &s) { o->displayPlaneProperties = s; });
}

VKAPI_ATTR VkResult VKAPI_CALL GetDisplayPlaneSupportedDisplaysKHR(VkPhysicalDevice, uint32_t plane, uint32_t *count,
                                                                   VkDisplayKHR *displays) {
    std::vector<VkDisplayKHR> v;
    if (plane == 0) v.push_back(kDisplay);
    return FillArray<VkDisplayKHR, VkDisplayKHR>(count, displays, v,
                                                 [](VkDisplayKHR *o, const VkDisplayKHR &s) { *o = s; });
}

VKAPI_ATTR VkResult VKAPI_CALL GetDisplayModePropertiesKHR(VkPhysicalDevice, VkDisplayKHR display, uint32_t *count,
                                                           VkDisplayModePropertiesKHR *props) {
    std::vector<VkDisplayModePropertiesKHR> v;
    if (display == kDisplay) v.push_back(ModeProps());
    return FillArray<VkDisplayModePropertiesKHR, VkDisplayModePropertiesKHR>(
        count, props, v, [](VkDisplayModePropertiesKHR *o, const VkDisplayModePropertiesKHR &s) { *o = s; });
}

VKAPI_ATTR VkResult VKAPI_CALL GetDisplayModeProperties2KHR(VkPhysicalDevice, VkDisplayKHR display, uint32_t *count,
                                                            VkDisplayModeProperties2KHR *props) {
    std::vector<VkDisplayModePropertiesKHR> v;
    if (display == kDisplay) v.push_back(ModeProps());
    return FillArray<VkDisplayModeProperties2KHR, VkDisplayModePropertiesKHR>(
        count, props, v,
        [](VkDisplayModeProperties2KHR *o, const VkDisplayModePropertiesKHR &s) { o->displayModeProperties = s; });
}

VKAPI_ATTR VkResult VKAPI_CALL CreateDisplayModeKHR(VkPhysicalDevice, VkDisplayKHR display,
                                                    const VkDisplayModeCreateInfoKHR *info,
                                                    const VkAllocationCallbacks *, VkDisplayModeKHR *mode) {
    if (display != kDisplay) return VK_ERROR_INITIALIZATION_FAILED;
    Log("vkCreateDisplayModeKHR %ux%u @ %u mHz: using the headset's mode", info->parameters.visibleRegion.width,
        info->parameters.visibleRegion.height, info->parameters.refreshRate);
    *mode = kMode;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL GetDisplayPlaneCapabilitiesKHR(VkPhysicalDevice, VkDisplayModeKHR, uint32_t,
                                                              VkDisplayPlaneCapabilitiesKHR *caps) {
    *caps = PlaneCaps();
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL GetDisplayPlaneCapabilities2KHR(VkPhysicalDevice, const VkDisplayPlaneInfo2KHR *,
                                                               VkDisplayPlaneCapabilities2KHR *caps) {
    caps->capabilities = PlaneCaps();
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL ReleaseDisplayEXT(VkPhysicalDevice, VkDisplayKHR) { return VK_SUCCESS; }

// Display* and RROutput are spelled as void* and unsigned long to avoid Xlib.
VKAPI_ATTR VkResult VKAPI_CALL AcquireXlibDisplayEXT(VkPhysicalDevice, void *, VkDisplayKHR display) {
    Log("vkAcquireXlibDisplayEXT");
    return display == kDisplay ? VK_SUCCESS : VK_ERROR_INITIALIZATION_FAILED;
}

VKAPI_ATTR VkResult VKAPI_CALL GetRandROutputDisplayEXT(VkPhysicalDevice, void *, unsigned long output,
                                                        VkDisplayKHR *display) {
    Log("vkGetRandROutputDisplayEXT(output %lu): the headset", output);
    *display = kDisplay;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL AcquireDrmDisplayEXT(VkPhysicalDevice, int32_t fd, VkDisplayKHR display) {
    Log("vkAcquireDrmDisplayEXT(fd %d)", fd);
    return display == kDisplay ? VK_SUCCESS : VK_ERROR_INITIALIZATION_FAILED;
}

VKAPI_ATTR VkResult VKAPI_CALL GetDrmDisplayEXT(VkPhysicalDevice, int32_t fd, uint32_t connector,
                                                VkDisplayKHR *display) {
    Log("vkGetDrmDisplayEXT(fd %d, connector %u): the headset", fd, connector);
    *display = kDisplay;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL CreateDisplayPlaneSurfaceKHR(VkInstance instance,
                                                            const VkDisplaySurfaceCreateInfoKHR *info,
                                                            const VkAllocationCallbacks *, VkSurfaceKHR *surface) {
    if (info->displayMode != kMode) {
        Log("vkCreateDisplayPlaneSurfaceKHR on an unknown mode");
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    auto *s = new FakeSurface{instance};
    *surface = reinterpret_cast<VkSurfaceKHR>(s);
    std::lock_guard<std::mutex> lock(g_surfaces_lock);
    g_surfaces.insert(*surface);
    Log("display surface created (%ux%u)", info->imageExtent.width, info->imageExtent.height);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL DestroySurfaceKHR(VkInstance instance, VkSurfaceKHR surface,
                                             const VkAllocationCallbacks *alloc) {
    {
        std::lock_guard<std::mutex> lock(g_surfaces_lock);
        if (g_surfaces.erase(surface)) {
            delete reinterpret_cast<FakeSurface *>(surface);
            return;
        }
    }
    InstanceData *id = Inst(Key(instance));
    if (id && id->DestroySurfaceKHR) id->DestroySurfaceKHR(instance, surface, alloc);
}

VKAPI_ATTR VkResult VKAPI_CALL GetPhysicalDeviceSurfaceSupportKHR(VkPhysicalDevice pd, uint32_t family,
                                                                  VkSurfaceKHR surface, VkBool32 *supported) {
    if (IsFake(surface)) {
        *supported = VK_TRUE;
        return VK_SUCCESS;
    }
    return Inst(Key(pd))->GetPhysicalDeviceSurfaceSupportKHR(pd, family, surface, supported);
}

VKAPI_ATTR VkResult VKAPI_CALL GetPhysicalDeviceSurfaceCapabilitiesKHR(VkPhysicalDevice pd, VkSurfaceKHR surface,
                                                                       VkSurfaceCapabilitiesKHR *caps) {
    if (IsFake(surface)) {
        *caps = FakeSurfaceCaps();
        return VK_SUCCESS;
    }
    return Inst(Key(pd))->GetPhysicalDeviceSurfaceCapabilitiesKHR(pd, surface, caps);
}

VKAPI_ATTR VkResult VKAPI_CALL GetPhysicalDeviceSurfaceCapabilities2KHR(VkPhysicalDevice pd,
                                                                        const VkPhysicalDeviceSurfaceInfo2KHR *info,
                                                                        VkSurfaceCapabilities2KHR *caps) {
    if (IsFake(info->surface)) {
        FillFakeSurfaceCaps2(caps);
        return VK_SUCCESS;
    }
    return Inst(Key(pd))->GetPhysicalDeviceSurfaceCapabilities2KHR(pd, info, caps);
}

VKAPI_ATTR VkResult VKAPI_CALL GetPhysicalDeviceSurfaceCapabilities2EXT(VkPhysicalDevice pd, VkSurfaceKHR surface,
                                                                        VkSurfaceCapabilities2EXT *caps) {
    if (IsFake(surface)) {
        const VkSurfaceCapabilitiesKHR c = FakeSurfaceCaps();
        caps->minImageCount = c.minImageCount;
        caps->maxImageCount = c.maxImageCount;
        caps->currentExtent = c.currentExtent;
        caps->minImageExtent = c.minImageExtent;
        caps->maxImageExtent = c.maxImageExtent;
        caps->maxImageArrayLayers = c.maxImageArrayLayers;
        caps->supportedTransforms = c.supportedTransforms;
        caps->currentTransform = c.currentTransform;
        caps->supportedCompositeAlpha = c.supportedCompositeAlpha;
        caps->supportedUsageFlags = c.supportedUsageFlags;
        caps->supportedSurfaceCounters = VK_SURFACE_COUNTER_VBLANK_BIT_EXT;
        return VK_SUCCESS;
    }
    InstanceData *id = Inst(Key(pd));
    return id->GetPhysicalDeviceSurfaceCapabilities2EXT
               ? id->GetPhysicalDeviceSurfaceCapabilities2EXT(pd, surface, caps)
               : VK_ERROR_EXTENSION_NOT_PRESENT;
}

VKAPI_ATTR VkResult VKAPI_CALL GetPhysicalDeviceSurfaceFormatsKHR(VkPhysicalDevice pd, VkSurfaceKHR surface,
                                                                  uint32_t *count, VkSurfaceFormatKHR *formats) {
    if (IsFake(surface)) {
        return FillArray<VkSurfaceFormatKHR, VkSurfaceFormatKHR>(
            count, formats, FakeFormats(), [](VkSurfaceFormatKHR *o, const VkSurfaceFormatKHR &s) { *o = s; });
    }
    return Inst(Key(pd))->GetPhysicalDeviceSurfaceFormatsKHR(pd, surface, count, formats);
}

VKAPI_ATTR VkResult VKAPI_CALL GetPhysicalDeviceSurfaceFormats2KHR(VkPhysicalDevice pd,
                                                                   const VkPhysicalDeviceSurfaceInfo2KHR *info,
                                                                   uint32_t *count, VkSurfaceFormat2KHR *formats) {
    if (IsFake(info->surface)) {
        return FillArray<VkSurfaceFormat2KHR, VkSurfaceFormatKHR>(
            count, formats, FakeFormats(),
            [](VkSurfaceFormat2KHR *o, const VkSurfaceFormatKHR &s) { o->surfaceFormat = s; });
    }
    return Inst(Key(pd))->GetPhysicalDeviceSurfaceFormats2KHR(pd, info, count, formats);
}

VKAPI_ATTR VkResult VKAPI_CALL GetPhysicalDeviceSurfacePresentModesKHR(VkPhysicalDevice pd, VkSurfaceKHR surface,
                                                                       uint32_t *count, VkPresentModeKHR *modes) {
    if (IsFake(surface)) {
        return FillArray<VkPresentModeKHR, VkPresentModeKHR>(count, modes, FakePresentModes(),
                                                             [](VkPresentModeKHR *o, const VkPresentModeKHR &s) { *o = s; });
    }
    return Inst(Key(pd))->GetPhysicalDeviceSurfacePresentModesKHR(pd, surface, count, modes);
}

VKAPI_ATTR VkResult VKAPI_CALL GetPhysicalDevicePresentRectanglesKHR(VkPhysicalDevice pd, VkSurfaceKHR surface,
                                                                     uint32_t *count, VkRect2D *rects) {
    if (IsFake(surface)) {
        const DisplayInfo d = CurrentDisplay();
        std::vector<VkRect2D> r{{{0, 0}, {d.width, d.height}}};
        return FillArray<VkRect2D, VkRect2D>(count, rects, r, [](VkRect2D *o, const VkRect2D &s) { *o = s; });
    }
    InstanceData *id = Inst(Key(pd));
    return id->GetPhysicalDevicePresentRectanglesKHR ? id->GetPhysicalDevicePresentRectanglesKHR(pd, surface, count, rects)
                                                     : VK_ERROR_EXTENSION_NOT_PRESENT;
}

// ------------------------------------------------- the stand-in display

// libs2q_drm.so, when the guest preloads it into this process, emulates the
// headset's DRM device (/dev/dri/card0, see drm_device.cpp). The Vulkan side
// of it is here: the device numbers VK_EXT_physical_device_drm reports, so a
// compositor that matches its GPU to that device finds this one.
struct StandIn {
    bool active = false;
    unsigned major = 0, primary = 0, render = 0;
};

const StandIn &StandInDisplay() {
    static const StandIn s = [] {
        StandIn r;
        using Fn = int (*)(unsigned *, unsigned *, unsigned *);
        if (auto fn = reinterpret_cast<Fn>(dlsym(RTLD_DEFAULT, "s2q_drm_stand_in")))
            r.active = fn(&r.major, &r.primary, &r.render) == 1;
        if (r.active) Log("the stand-in display is active: DRM nodes %u:%u and %u:%u", r.major, r.primary, r.major, r.render);
        return r;
    }();
    return s;
}

void FillDrmProperties(VkPhysicalDeviceProperties2 *props) {
    const StandIn &s = StandInDisplay();
    if (!s.active || !props) return;
    for (auto *p = static_cast<VkBaseOutStructure *>(props->pNext); p; p = p->pNext) {
        if (p->sType != VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT) continue;
        auto *drm = reinterpret_cast<VkPhysicalDeviceDrmPropertiesEXT *>(p);
        drm->hasPrimary = VK_TRUE;
        drm->hasRender = VK_TRUE;
        drm->primaryMajor = s.major;
        drm->primaryMinor = s.primary;
        drm->renderMajor = s.major;
        drm->renderMinor = s.render;
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true)) Log("VK_EXT_physical_device_drm: reporting the stand-in display's nodes");
    }
}

VKAPI_ATTR void VKAPI_CALL GetPhysicalDeviceProperties2(VkPhysicalDevice pd, VkPhysicalDeviceProperties2 *props) {
    InstanceData *id = Inst(Key(pd));
    auto fn = id->GetPhysicalDeviceProperties2 ? id->GetPhysicalDeviceProperties2 : id->GetPhysicalDeviceProperties2KHR;
    if (fn) fn(pd, props);
    FillDrmProperties(props);
}

VKAPI_ATTR void VKAPI_CALL GetPhysicalDeviceProperties2KHR(VkPhysicalDevice pd, VkPhysicalDeviceProperties2 *props) {
    InstanceData *id = Inst(Key(pd));
    auto fn = id->GetPhysicalDeviceProperties2KHR ? id->GetPhysicalDeviceProperties2KHR : id->GetPhysicalDeviceProperties2;
    if (fn) fn(pd, props);
    FillDrmProperties(props);
}

// Device extensions the layer implements, removed before the driver sees them
// if the driver lacks them.
const VkExtensionProperties kLayerDeviceExtensions[] = {
    {VK_EXT_DISPLAY_CONTROL_EXTENSION_NAME, VK_EXT_DISPLAY_CONTROL_SPEC_VERSION},
};

std::vector<VkExtensionProperties> LayerDeviceExtensions() {
    std::vector<VkExtensionProperties> ours(std::begin(kLayerDeviceExtensions), std::end(kLayerDeviceExtensions));
    if (StandInDisplay().active)
        ours.push_back({VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME, VK_EXT_PHYSICAL_DEVICE_DRM_SPEC_VERSION});
    return ours;
}

VKAPI_ATTR VkResult VKAPI_CALL EnumerateDeviceExtensionProperties(VkPhysicalDevice pd, const char *layer,
                                                                  uint32_t *count, VkExtensionProperties *props) {
    std::vector<VkExtensionProperties> ours = LayerDeviceExtensions();
    auto copy = [](VkExtensionProperties *o, const VkExtensionProperties &s) { *o = s; };
    if (layer && !strcmp(layer, kLayerName)) return FillArray<VkExtensionProperties, VkExtensionProperties>(count, props, ours, copy);
    InstanceData *id = Inst(Key(pd));
    if (layer) return id->EnumerateDeviceExtensionProperties(pd, layer, count, props);
    // The driver's extensions plus ours.
    uint32_t n = 0;
    VkResult r = id->EnumerateDeviceExtensionProperties(pd, nullptr, &n, nullptr);
    if (r != VK_SUCCESS) return r;
    std::vector<VkExtensionProperties> all(n);
    r = id->EnumerateDeviceExtensionProperties(pd, nullptr, &n, all.data());
    if (r != VK_SUCCESS && r != VK_INCOMPLETE) return r;
    all.resize(n);
    for (const VkExtensionProperties &e : ours) {
        bool have = false;
        for (const VkExtensionProperties &a : all) have |= !strcmp(a.extensionName, e.extensionName);
        if (!have) all.push_back(e);
    }
    return FillArray<VkExtensionProperties, VkExtensionProperties>(count, props, all, copy);
}

// ------------------------------------------------------ device-level calls

// Queue submissions are serialized so the layer can submit on the app's queues.
VKAPI_ATTR VkResult VKAPI_CALL QueueSubmit(VkQueue queue, uint32_t n, const VkSubmitInfo *s, VkFence fence) {
    DeviceData *d = Dev(Key(queue));
    QueueInfo *q = d->Queue(queue);
    if (!q) return d->QueueSubmit(queue, n, s, fence);
    std::lock_guard<std::mutex> lock(*q->lock);
    return d->QueueSubmit(queue, n, s, fence);
}

VKAPI_ATTR VkResult VKAPI_CALL QueueSubmit2(VkQueue queue, uint32_t n, const VkSubmitInfo2 *s, VkFence fence) {
    DeviceData *d = Dev(Key(queue));
    auto fn = d->QueueSubmit2 ? d->QueueSubmit2 : d->QueueSubmit2KHR;
    QueueInfo *q = d->Queue(queue);
    if (!q) return fn(queue, n, s, fence);
    std::lock_guard<std::mutex> lock(*q->lock);
    return fn(queue, n, s, fence);
}

VKAPI_ATTR VkResult VKAPI_CALL QueueWaitIdle(VkQueue queue) {
    DeviceData *d = Dev(Key(queue));
    QueueInfo *q = d->Queue(queue);
    if (!q) return d->QueueWaitIdle(queue);
    std::lock_guard<std::mutex> lock(*q->lock);
    return d->QueueWaitIdle(queue);
}

VKAPI_ATTR VkResult VKAPI_CALL QueueBindSparse(VkQueue queue, uint32_t n, const VkBindSparseInfo *b, VkFence fence) {
    DeviceData *d = Dev(Key(queue));
    QueueInfo *q = d->Queue(queue);
    if (!q) return d->QueueBindSparse(queue, n, b, fence);
    std::lock_guard<std::mutex> lock(*q->lock);
    return d->QueueBindSparse(queue, n, b, fence);
}

void NoteQueue(DeviceData *d, VkQueue queue, uint32_t family) {
    if (!queue) return;
    std::lock_guard<std::mutex> lock(d->queues_lock);
    auto it = d->queues.find(queue);
    if (it == d->queues.end()) d->queues[queue].family = family;
}

VKAPI_ATTR void VKAPI_CALL GetDeviceQueue(VkDevice device, uint32_t family, uint32_t index, VkQueue *queue) {
    DeviceData *d = Dev(Key(device));
    d->GetDeviceQueue(device, family, index, queue);
    NoteQueue(d, *queue, family);
}

VKAPI_ATTR void VKAPI_CALL GetDeviceQueue2(VkDevice device, const VkDeviceQueueInfo2 *info, VkQueue *queue) {
    DeviceData *d = Dev(Key(device));
    d->GetDeviceQueue2(device, info, queue);
    NoteQueue(d, *queue, info->queueFamilyIndex);
}

// vblank events (VK_EXT_display_control): real fences whose status the layer
// answers from the Quest's display timing.
std::mutex g_vblank_lock;
std::unordered_map<VkFence, int64_t> g_vblank;  // fence -> when it signals

VKAPI_ATTR VkResult VKAPI_CALL RegisterDisplayEventEXT(VkDevice device, VkDisplayKHR, const VkDisplayEventInfoEXT *,
                                                       const VkAllocationCallbacks *alloc, VkFence *fence) {
    DeviceData *d = Dev(Key(device));
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkResult r = d->CreateFence(device, &fi, alloc, fence);
    if (r != VK_SUCCESS) return r;
    std::lock_guard<std::mutex> lock(g_vblank_lock);
    g_vblank[*fence] = NextVblank(Now());
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL RegisterDeviceEventEXT(VkDevice device, const VkDeviceEventInfoEXT *,
                                                      const VkAllocationCallbacks *alloc, VkFence *fence) {
    DeviceData *d = Dev(Key(device));
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkResult r = d->CreateFence(device, &fi, alloc, fence);
    if (r != VK_SUCCESS) return r;
    std::lock_guard<std::mutex> lock(g_vblank_lock);
    g_vblank[*fence] = INT64_MAX;  // the headset is never hot-plugged
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL DisplayPowerControlEXT(VkDevice, VkDisplayKHR, const VkDisplayPowerInfoEXT *) {
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL GetSwapchainCounterEXT(VkDevice, VkSwapchainKHR swapchain, VkSurfaceCounterFlagBitsEXT,
                                                      uint64_t *value) {
    Swapchain *sc = FindSwapchain(swapchain);
    int64_t period = 0;
    NextVblank(Now(), &period);
    const int64_t since = sc ? Now() - sc->created_ns : 0;
    *value = since > 0 ? static_cast<uint64_t>(since / period) : 0;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL WaitForFences(VkDevice device, uint32_t count, const VkFence *fences, VkBool32 all,
                                             uint64_t timeout) {
    DeviceData *d = Dev(Key(device));
    std::vector<VkFence> real;
    std::vector<int64_t> targets;
    {
        std::lock_guard<std::mutex> lock(g_vblank_lock);
        for (uint32_t i = 0; i < count; i++) {
            auto it = g_vblank.find(fences[i]);
            if (it == g_vblank.end()) real.push_back(fences[i]);
            else targets.push_back(it->second);
        }
    }
    if (targets.empty()) return d->WaitForFences(device, count, fences, all, timeout);
    const int64_t start = Now();
    const int64_t deadline = timeout >= static_cast<uint64_t>(INT64_MAX - start) ? INT64_MAX
                                                                                : start + static_cast<int64_t>(timeout);
    const int64_t vblank = all ? *std::max_element(targets.begin(), targets.end())
                               : *std::min_element(targets.begin(), targets.end());
    if (!all && !real.empty()) {
        // Whichever comes first: a real fence or the vblank.
        const int64_t until = std::min(vblank, deadline);
        const uint64_t wait = until > Now() ? static_cast<uint64_t>(until - Now()) : 0;
        if (d->WaitForFences(device, static_cast<uint32_t>(real.size()), real.data(), VK_FALSE, wait) == VK_SUCCESS)
            return VK_SUCCESS;
    }
    if (vblank > deadline) {
        if (deadline != INT64_MAX) SleepUntil(deadline);
        return VK_TIMEOUT;
    }
    SleepUntil(vblank);
    if (all && !real.empty()) {
        const int64_t now = Now();
        const uint64_t rest = deadline == INT64_MAX ? UINT64_MAX : (deadline > now ? deadline - now : 0);
        return d->WaitForFences(device, static_cast<uint32_t>(real.size()), real.data(), VK_TRUE, rest);
    }
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL GetFenceStatus(VkDevice device, VkFence fence) {
    {
        std::lock_guard<std::mutex> lock(g_vblank_lock);
        auto it = g_vblank.find(fence);
        if (it != g_vblank.end()) return Now() >= it->second ? VK_SUCCESS : VK_NOT_READY;
    }
    return Dev(Key(device))->GetFenceStatus(device, fence);
}

VKAPI_ATTR VkResult VKAPI_CALL ResetFences(VkDevice device, uint32_t count, const VkFence *fences) {
    {
        std::lock_guard<std::mutex> lock(g_vblank_lock);
        for (uint32_t i = 0; i < count; i++) {
            auto it = g_vblank.find(fences[i]);
            if (it != g_vblank.end()) it->second = INT64_MAX;  // display events fire once
        }
    }
    return Dev(Key(device))->ResetFences(device, count, fences);
}

VKAPI_ATTR void VKAPI_CALL DestroyFence(VkDevice device, VkFence fence, const VkAllocationCallbacks *alloc) {
    {
        std::lock_guard<std::mutex> lock(g_vblank_lock);
        g_vblank.erase(fence);
    }
    Dev(Key(device))->DestroyFence(device, fence, alloc);
}

// --- swapchains

// How the headset swapchain paces a present mode on the Quest's vblank
// clock: like a display's swapchain, or not at all with S2Q_CAPTURE_PACING=0.
s2q::Pacing PacingFor(VkPresentModeKHR mode) {
    static const bool off = [] {
        const char *v = getenv("S2Q_CAPTURE_PACING");
        return v && (!strcmp(v, "0") || !strcmp(v, "off"));
    }();
    if (off) return s2q::Pacing::kImmediate;
    switch (mode) {
    case VK_PRESENT_MODE_FIFO_KHR:
    case VK_PRESENT_MODE_FIFO_RELAXED_KHR:
        return s2q::Pacing::kFifo;
    case VK_PRESENT_MODE_MAILBOX_KHR:
        return s2q::Pacing::kMailbox;
    default:
        return s2q::Pacing::kImmediate;
    }
}

const char *PacingName(s2q::Pacing p) {
    switch (p) {
    case s2q::Pacing::kFifo:
        return "one image per vblank";
    case s2q::Pacing::kMailbox:
        return "the newest image at each vblank";
    default:
        return "not paced";
    }
}

// vrcompositor in extended mode renders into a window the size of the
// headset; anything else (a mirror window) is left alone.
bool WantWindowCapture(const VkSwapchainCreateInfoKHR *info) {
    const char *mode = getenv("S2Q_CAPTURE_WINDOWS");
    if (mode && !strcmp(mode, "0")) return false;
    if (mode && !strcmp(mode, "1")) return true;
    {
        std::lock_guard<std::mutex> lock(g_swapchains_lock);
        for (auto &kv : g_swapchains)
            if (kv.second->fake) return false;  // direct mode is in use
    }
    const DisplayInfo d = CurrentDisplay();
    return info->imageExtent.width == d.width && info->imageExtent.height == d.height;
}

VKAPI_ATTR VkResult VKAPI_CALL CreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR *info,
                                                  const VkAllocationCallbacks *alloc, VkSwapchainKHR *out) {
    DeviceData *d = Dev(Key(device));
    if (info->oldSwapchain) {
        if (Swapchain *old = FindSwapchain(info->oldSwapchain)) {
            std::fill(old->acquired.begin(), old->acquired.end(), false);
        }
    }
    if (!IsFake(info->surface)) {
        const bool capture = WantWindowCapture(info);
        VkSwapchainCreateInfoKHR ci = *info;
        if (capture) ci.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        VkResult r = d->CreateSwapchainKHR(device, &ci, alloc, out);
        if (r != VK_SUCCESS && capture) {
            ci.imageUsage = info->imageUsage;  // the surface may not allow transfers
            r = d->CreateSwapchainKHR(device, &ci, alloc, out);
            if (r == VK_SUCCESS) Log("window swapchain without TRANSFER_SRC: not captured");
            if (r == VK_SUCCESS) return r;
        }
        if (r != VK_SUCCESS) return r;
        auto *sc = new Swapchain;
        sc->dev = d;
        sc->capture = capture && (ci.imageUsage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        sc->format = info->imageFormat;
        sc->extent = info->imageExtent;
        sc->created_ns = Now();
        if (sc->capture) Log("window swapchain %ux%u: capturing it", sc->extent.width, sc->extent.height);
        std::lock_guard<std::mutex> lock(g_swapchains_lock);
        g_swapchains[*out] = sc;
        return VK_SUCCESS;
    }

    // A swapchain on the headset's display: the layer owns the images.
    auto *sc = new Swapchain;
    sc->dev = d;
    sc->fake = true;
    sc->capture = true;
    sc->format = info->imageFormat;
    sc->extent = info->imageExtent;
    sc->mode = info->presentMode;
    sc->created_ns = Now();
    const uint32_t n = std::max(2u, std::min(4u, info->minImageCount + 1));
    const VkImageFormatListCreateInfo *formats = nullptr;
    for (auto *p = static_cast<const VkBaseInStructure *>(info->pNext); p; p = p->pNext) {
        if (p->sType == VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO)
            formats = reinterpret_cast<const VkImageFormatListCreateInfo *>(p);
    }
    for (uint32_t i = 0; i < n; i++) {
        VkImageFormatListCreateInfo fl{};
        VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        if (formats) {
            fl = *formats;
            fl.pNext = nullptr;
            ii.pNext = &fl;
        }
        if (info->flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR)
            ii.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = info->imageFormat;
        ii.extent = {info->imageExtent.width, info->imageExtent.height, 1};
        ii.mipLevels = 1;
        ii.arrayLayers = std::max(1u, info->imageArrayLayers);
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = info->imageUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        ii.sharingMode = info->imageSharingMode;
        ii.queueFamilyIndexCount = info->queueFamilyIndexCount;
        ii.pQueueFamilyIndices = info->pQueueFamilyIndices;
        ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImage image = VK_NULL_HANDLE;
        VkResult r = d->CreateImage(device, &ii, nullptr, &image);
        if (r != VK_SUCCESS) {
            sc->FreeAll();
            delete sc;
            return r;
        }
        VkMemoryRequirements req;
        d->GetImageMemoryRequirements(device, image, &req);
        VkMemoryAllocateInfo mi{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mi.allocationSize = req.size;
        int32_t type = FindMemoryType(d->mem, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
        if (type < 0) type = FindMemoryType(d->mem, req.memoryTypeBits, 0, 0);
        mi.memoryTypeIndex = static_cast<uint32_t>(std::max(type, 0));
        VkDeviceMemory mem = VK_NULL_HANDLE;
        r = d->AllocateMemory(device, &mi, nullptr, &mem);
        if (r != VK_SUCCESS) {
            d->DestroyImage(device, image, nullptr);
            sc->FreeAll();
            delete sc;
            return r;
        }
        d->BindImageMemory(device, image, mem, 0);
        sc->images.push_back(image);
        sc->memory.push_back(mem);
    }
    sc->acquired.assign(n, false);
    sc->timeline.Reset(n);
    sc->pose.assign(n, s2q_pose{});
    sc->pose_time.assign(n, 0);
    *out = reinterpret_cast<VkSwapchainKHR>(sc);
    {
        std::lock_guard<std::mutex> lock(g_swapchains_lock);
        g_swapchains[*out] = sc;
    }
    Log("headset swapchain: %u images, %ux%u, format %d, present mode %d (%s)", n, sc->extent.width,
        sc->extent.height, sc->format, sc->mode, PacingName(PacingFor(sc->mode)));
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL DestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain,
                                               const VkAllocationCallbacks *alloc) {
    if (!swapchain) return;
    DeviceData *d = Dev(Key(device));
    Swapchain *sc = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_swapchains_lock);
        auto it = g_swapchains.find(swapchain);
        if (it != g_swapchains.end()) {
            sc = it->second;
            g_swapchains.erase(it);
        }
    }
    if (sc) {
        if (sc->fence) d->WaitForFences(device, 1, &sc->fence, VK_TRUE, UINT64_MAX);
        const bool fake = sc->fake;
        sc->FreeAll();
        delete sc;
        if (fake) return;
    }
    d->DestroySwapchainKHR(device, swapchain, alloc);
}

VKAPI_ATTR VkResult VKAPI_CALL GetSwapchainImagesKHR(VkDevice device, VkSwapchainKHR swapchain, uint32_t *count,
                                                     VkImage *images) {
    Swapchain *sc = FindSwapchain(swapchain);
    if (sc && sc->fake) {
        return FillArray<VkImage, VkImage>(count, images, sc->images, [](VkImage *o, const VkImage &s) { *o = s; });
    }
    DeviceData *d = Dev(Key(device));
    VkResult r = d->GetSwapchainImagesKHR(device, swapchain, count, images);
    if (sc && images && (r == VK_SUCCESS || r == VK_INCOMPLETE)) {
        sc->images.assign(images, images + *count);
        sc->pose.assign(*count, s2q_pose{});
        sc->pose_time.assign(*count, 0);
    }
    return r;
}

// Signals an acquire's semaphore and fence on the layer's queue.
VkResult SignalAcquire(DeviceData *d, VkSemaphore semaphore, VkFence fence) {
    if (!semaphore && !fence) return VK_SUCCESS;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    if (semaphore) {
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &semaphore;
    }
    QueueInfo *q = d->Queue(d->internal_queue);
    if (!q) return VK_ERROR_INITIALIZATION_FAILED;
    std::lock_guard<std::mutex> lock(*q->lock);
    return d->QueueSubmit(d->internal_queue, semaphore ? 1 : 0, semaphore ? &si : nullptr, fence);
}

// An image of the headset swapchain: the first one in turn that is free, or
// else the one that is free soonest (off the screen at its vblank), waiting
// for it up to `timeout`.
VkResult AcquireFake(Swapchain *sc, uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t *index) {
    const uint32_t n = static_cast<uint32_t>(sc->images.size());
    const int64_t start = Now();
    int64_t soonest = s2q::PresentTimeline::kNever;
    uint32_t pick = 0;
    for (uint32_t k = 0; k < n; k++) {
        const uint32_t i = (sc->next + k) % n;
        if (sc->acquired[i]) continue;
        const int64_t at = sc->timeline.FreeAt(i);
        if (at < soonest) {
            soonest = at;
            pick = i;
        }
        if (at <= start) break;
    }
    // Every image is acquired, or one is on the screen until the next present:
    // waiting would never end.
    if (soonest == s2q::PresentTimeline::kNever) return timeout ? VK_TIMEOUT : VK_NOT_READY;
    if (soonest > start) {
        if (!timeout) return VK_NOT_READY;
        if (static_cast<uint64_t>(soonest - start) > timeout) {
            SleepUntil(start + static_cast<int64_t>(timeout));
            return VK_TIMEOUT;
        }
        SleepUntil(soonest);
    }
    sc->acquired[pick] = true;
    sc->next = (pick + 1) % n;
    *index = pick;
    NoteAcquire(sc, pick);
    return SignalAcquire(sc->dev, semaphore, fence);
}

VKAPI_ATTR VkResult VKAPI_CALL AcquireNextImageKHR(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout,
                                                   VkSemaphore semaphore, VkFence fence, uint32_t *index) {
    Swapchain *sc = FindSwapchain(swapchain);
    if (sc && sc->fake) return AcquireFake(sc, timeout, semaphore, fence, index);
    VkResult r = Dev(Key(device))->AcquireNextImageKHR(device, swapchain, timeout, semaphore, fence, index);
    if (sc && (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR)) NoteAcquire(sc, *index);
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL AcquireNextImage2KHR(VkDevice device, const VkAcquireNextImageInfoKHR *info,
                                                    uint32_t *index) {
    Swapchain *sc = FindSwapchain(info->swapchain);
    if (sc && sc->fake) return AcquireFake(sc, info->timeout, info->semaphore, info->fence, index);
    VkResult r = Dev(Key(device))->AcquireNextImage2KHR(device, info, index);
    if (sc && (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR)) NoteAcquire(sc, *index);
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL GetSwapchainStatusKHR(VkDevice device, VkSwapchainKHR swapchain) {
    Swapchain *sc = FindSwapchain(swapchain);
    if (sc && sc->fake) return VK_SUCCESS;
    return Dev(Key(device))->GetSwapchainStatusKHR(device, swapchain);
}

VKAPI_ATTR VkResult VKAPI_CALL GetDeviceGroupSurfacePresentModesKHR(VkDevice device, VkSurfaceKHR surface,
                                                                   VkDeviceGroupPresentModeFlagsKHR *modes) {
    if (IsFake(surface)) {
        *modes = VK_DEVICE_GROUP_PRESENT_MODE_LOCAL_BIT_KHR;
        return VK_SUCCESS;
    }
    return Dev(Key(device))->GetDeviceGroupSurfacePresentModesKHR(device, surface, modes);
}

// What a present's pNext chain says for each of its swapchains: present IDs
// (VK_KHR_present_id), present fences and present modes
// (VK_EXT_swapchain_maintenance1).
struct PresentExtras {
    const VkPresentIdKHR *ids = nullptr;
    const VkSwapchainPresentFenceInfoEXT *fences = nullptr;
    const VkSwapchainPresentModeInfoEXT *modes = nullptr;

    explicit PresentExtras(const VkPresentInfoKHR *info) {
        for (auto *p = static_cast<const VkBaseInStructure *>(info->pNext); p; p = p->pNext) {
            if (p->sType == VK_STRUCTURE_TYPE_PRESENT_ID_KHR)
                ids = reinterpret_cast<const VkPresentIdKHR *>(p);
            else if (p->sType == VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_EXT)
                fences = reinterpret_cast<const VkSwapchainPresentFenceInfoEXT *>(p);
            else if (p->sType == VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODE_INFO_EXT)
                modes = reinterpret_cast<const VkSwapchainPresentModeInfoEXT *>(p);
        }
    }
    uint64_t Id(uint32_t i) const {
        return ids && ids->pPresentIds && i < ids->swapchainCount ? ids->pPresentIds[i] : 0;
    }
    VkFence Fence(uint32_t i) const {
        return fences && fences->pFences && i < fences->swapchainCount ? fences->pFences[i] : VK_NULL_HANDLE;
    }
    bool Mode(uint32_t i, VkPresentModeKHR *mode) const {
        if (!modes || !modes->pPresentModes || i >= modes->swapchainCount) return false;
        *mode = modes->pPresentModes[i];
        return true;
    }
};

// A present's pNext chain for some of its swapchains (the positions in
// `keep`): the per-swapchain arrays cut down to those. Structures the layer
// doesn't know are left out, since their arrays would no longer line up.
class SubsetPresentChain {
public:
    SubsetPresentChain(const VkPresentInfoKHR *info, const std::vector<uint32_t> &keep) {
        const uint32_t n = static_cast<uint32_t>(keep.size());
        for (auto *p = static_cast<const VkBaseInStructure *>(info->pNext); p; p = p->pNext) {
            switch (p->sType) {
            case VK_STRUCTURE_TYPE_PRESENT_REGIONS_KHR:
                Cut(reinterpret_cast<const VkPresentRegionsKHR *>(p), &regions_, &region_list_, keep, n,
                    &VkPresentRegionsKHR::pRegions);
                break;
            case VK_STRUCTURE_TYPE_PRESENT_ID_KHR:
                Cut(reinterpret_cast<const VkPresentIdKHR *>(p), &ids_, &id_list_, keep, n, &VkPresentIdKHR::pPresentIds);
                break;
            case VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE:
                Cut(reinterpret_cast<const VkPresentTimesInfoGOOGLE *>(p), &times_, &time_list_, keep, n,
                    &VkPresentTimesInfoGOOGLE::pTimes);
                break;
            case VK_STRUCTURE_TYPE_DEVICE_GROUP_PRESENT_INFO_KHR:
                Cut(reinterpret_cast<const VkDeviceGroupPresentInfoKHR *>(p), &group_, &mask_list_, keep, n,
                    &VkDeviceGroupPresentInfoKHR::pDeviceMasks);
                break;
            case VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_EXT:
                Cut(reinterpret_cast<const VkSwapchainPresentFenceInfoEXT *>(p), &fences_, &fence_list_, keep, n,
                    &VkSwapchainPresentFenceInfoEXT::pFences);
                break;
            case VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODE_INFO_EXT:
                Cut(reinterpret_cast<const VkSwapchainPresentModeInfoEXT *>(p), &modes_, &mode_list_, keep, n,
                    &VkSwapchainPresentModeInfoEXT::pPresentModes);
                break;
            default:
                if (!logged_.exchange(true))
                    Log("present: structure type %d is not passed on with the window swapchains of a present that "
                        "also shows the headset",
                        static_cast<int>(p->sType));
                break;
            }
        }
    }
    SubsetPresentChain(const SubsetPresentChain &) = delete;
    SubsetPresentChain &operator=(const SubsetPresentChain &) = delete;

    const void *head() const { return head_; }

private:
    // Copies `src` into `dst` (once per type), with its array of one entry per
    // swapchain (`array`; a count of 0 means none) cut down to `keep`.
    template <typename S, typename E>
    void Cut(const S *src, S *dst, std::vector<E> *store, const std::vector<uint32_t> &keep, uint32_t n,
             const E *S::*array) {
        if (dst->sType) return;
        *dst = *src;
        store->clear();
        if (src->swapchainCount && src->*array) {
            for (uint32_t i : keep)
                if (i < src->swapchainCount) store->push_back((src->*array)[i]);
            dst->swapchainCount = static_cast<uint32_t>(store->size());  // n, unless the caller's array is short
            dst->*array = store->data();
        } else {
            dst->swapchainCount = src->swapchainCount ? n : 0;
            dst->*array = nullptr;
        }
        auto *b = reinterpret_cast<VkBaseOutStructure *>(dst);
        b->pNext = nullptr;
        if (tail_) tail_->pNext = b;
        else head_ = b;
        tail_ = b;
    }

    VkPresentRegionsKHR regions_{};
    std::vector<VkPresentRegionKHR> region_list_;
    VkPresentIdKHR ids_{};
    std::vector<uint64_t> id_list_;
    VkPresentTimesInfoGOOGLE times_{};
    std::vector<VkPresentTimeGOOGLE> time_list_;
    VkDeviceGroupPresentInfoKHR group_{};
    std::vector<uint32_t> mask_list_;
    VkSwapchainPresentFenceInfoEXT fences_{};
    std::vector<VkFence> fence_list_;
    VkSwapchainPresentModeInfoEXT modes_{};
    std::vector<VkPresentModeKHR> mode_list_;
    const void *head_ = nullptr;
    VkBaseOutStructure *tail_ = nullptr;
    static std::atomic<bool> logged_;
};
std::atomic<bool> SubsetPresentChain::logged_{false};

// Signals `fence` once the work submitted to `queue` so far is done.
void SignalAfterQueue(DeviceData *d, VkQueue queue, QueueInfo *q, VkFence fence) {
    std::unique_lock<std::mutex> lock;
    if (q) lock = std::unique_lock<std::mutex>(*q->lock);
    d->QueueSubmit(queue, 0, nullptr, fence);
}

VKAPI_ATTR VkResult VKAPI_CALL QueuePresentKHR(VkQueue queue, const VkPresentInfoKHR *info) {
    const int64_t entered = Now();
    DeviceData *d = Dev(Key(queue));
    QueueInfo *q = d->Queue(queue);

    struct Item {
        uint32_t i;
        Swapchain *sc;
    };
    std::vector<Item> captured;
    bool any_fake = false, any_real = false;
    for (uint32_t i = 0; i < info->swapchainCount; i++) {
        Swapchain *sc = FindSwapchain(info->pSwapchains[i]);
        if (sc && sc->fake) any_fake = true;
        else any_real = true;
        if (sc && sc->capture) captured.push_back({i, sc});
    }

    uint32_t w = 0, h = 0, stride = 0;
    const bool bridge = !captured.empty() && BridgeFrameSize(&w, &h, &stride);
    if (!bridge && !any_fake) {
        // Nothing to do: pass the present on.
        if (!q) return d->QueuePresentKHR(queue, info);
        std::lock_guard<std::mutex> lock(*q->lock);
        return d->QueuePresentKHR(queue, info);
    }

    // One submission waits for the app's rendering and copies every captured
    // image; real presents then wait on our semaphore instead.
    std::vector<VkCommandBuffer> cmds;
    Swapchain *owner = nullptr;  // provides the fence and semaphore
    for (const Item &it : captured) {
        if (!bridge) break;
        uint32_t index = info->pImageIndices[it.i];
        if (index >= it.sc->images.size()) continue;
        if (!PrepareCapture(it.sc, q ? q->family : 0, w, h, stride) || !RecordCapture(it.sc, index)) {
            if (!it.sc->warned_blit) Log("capture: could not prepare the copy; frames are not sent");
            it.sc->warned_blit = true;
            continue;
        }
        cmds.push_back(it.sc->cmd);
        if (!owner) owner = it.sc;
    }
    if (!owner) {
        // Nothing to copy, but a headset present still has to wait for the
        // app's rendering before its images are reused.
        for (const Item &it : captured)
            if (it.sc->fake && EnsureSync(it.sc)) {
                owner = it.sc;
                break;
            }
    }

    VkResult result = VK_SUCCESS;
    std::vector<bool> sent(captured.size(), false);
    int64_t waited = 0;
    if (owner) {
        std::vector<VkPipelineStageFlags> stages(info->waitSemaphoreCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.waitSemaphoreCount = info->waitSemaphoreCount;
        si.pWaitSemaphores = info->pWaitSemaphores;
        si.pWaitDstStageMask = stages.data();
        si.commandBufferCount = static_cast<uint32_t>(cmds.size());
        si.pCommandBuffers = cmds.data();
        if (any_real) {
            si.signalSemaphoreCount = 1;
            si.pSignalSemaphores = &owner->done;
        }
        d->ResetFences(d->device, 1, &owner->fence);
        {
            std::unique_lock<std::mutex> lock;
            if (q) lock = std::unique_lock<std::mutex>(*q->lock);
            result = d->QueueSubmit(queue, 1, &si, owner->fence);
        }
        if (result == VK_SUCCESS) {
            const int64_t wait_from = Now();
            d->WaitForFences(d->device, 1, &owner->fence, VK_TRUE, UINT64_MAX);
            waited = Now() - wait_from;
            if (!cmds.empty()) {
                for (size_t k = 0; k < captured.size(); k++) {
                    const Item &it = captured[k];
                    uint32_t index = info->pImageIndices[it.i];
                    if (it.sc->cap_w == w && index < it.sc->images.size() && it.sc->readback) {
                        it.sc->have_frame = true;
                        sent[k] = Publish(it.sc, index);
                    }
                }
            }
        }
    }
    {
        const int64_t now = Now();
        for (size_t k = 0; k < captured.size(); k++) {
            Swapchain *sc = captured[k].sc;
            sc->stats.Note(now, sent[k], now - entered, waited);
            if (sc->stats.Due(now)) {
                LogStats(sc, now);
                DumpFrame(sc);
            }
        }
    }

    // The headset's images go to its (virtual) screen at their vblank; their
    // present IDs are shown then, and their present fences signal now that
    // the queue has done the present's work (the layer waited for it above).
    // Real images are passed on.
    const PresentExtras extras(info);
    std::vector<VkSwapchainKHR> real_sc;
    std::vector<uint32_t> real_idx, real_pos;
    const int64_t now = Now();
    int64_t period = 0;
    const int64_t vblank = any_fake ? NextVblank(now, &period) : 0;
    for (uint32_t i = 0; i < info->swapchainCount; i++) {
        Swapchain *sc = FindSwapchain(info->pSwapchains[i]);
        if (sc && sc->fake) {
            const uint32_t index = info->pImageIndices[i];
            VkPresentModeKHR mode;
            if (extras.Mode(i, &mode)) sc->mode = mode;
            if (index < sc->acquired.size()) {
                sc->acquired[index] = false;
                const int64_t at = sc->timeline.Present(index, PacingFor(sc->mode), now, vblank, period);
                sc->timeline.NoteShown(extras.Id(i), at);
            }
            if (VkFence f = extras.Fence(i)) SignalAfterQueue(d, queue, q, f);
            if (info->pResults) info->pResults[i] = result;
        } else {
            real_sc.push_back(info->pSwapchains[i]);
            real_idx.push_back(info->pImageIndices[i]);
            real_pos.push_back(i);
        }
    }
    if (real_sc.empty()) return result;

    VkPresentInfoKHR pi = *info;
    pi.swapchainCount = static_cast<uint32_t>(real_sc.size());
    pi.pSwapchains = real_sc.data();
    pi.pImageIndices = real_idx.data();
    std::vector<VkResult> results(real_sc.size(), VK_SUCCESS);
    pi.pResults = results.data();
    if (owner && result == VK_SUCCESS) {
        // Our submission waited on the app's semaphores and signals this one.
        // (If it failed, it consumed nothing: the original waits still stand.)
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &owner->done;
    }
    // Structures with an entry per swapchain, cut down to the real ones.
    std::unique_ptr<SubsetPresentChain> chain;
    if (any_fake) {
        chain.reset(new SubsetPresentChain(info, real_pos));
        pi.pNext = chain->head();
    }
    VkResult r;
    {
        std::unique_lock<std::mutex> lock;
        if (q) lock = std::unique_lock<std::mutex>(*q->lock);
        r = d->QueuePresentKHR(queue, &pi);
    }
    if (info->pResults)
        for (size_t k = 0; k < real_pos.size(); k++) info->pResults[real_pos[k]] = results[k];
    return result != VK_SUCCESS ? result : r;
}

// VK_KHR_present_wait: until the present with this ID (or a later one) is on
// the headset's screen.
VKAPI_ATTR VkResult VKAPI_CALL WaitForPresentKHR(VkDevice device, VkSwapchainKHR swapchain, uint64_t id,
                                                 uint64_t timeout) {
    Swapchain *sc = FindSwapchain(swapchain);
    if (!sc || !sc->fake) return Dev(Key(device))->WaitForPresentKHR(device, swapchain, id, timeout);
    const int64_t start = Now();
    const int64_t deadline =
        timeout >= static_cast<uint64_t>(INT64_MAX - start) ? INT64_MAX : start + static_cast<int64_t>(timeout);
    const int64_t at = id ? sc->timeline.ShownAt(id, deadline, Now) : start;
    if (at == s2q::PresentTimeline::kNever) return VK_TIMEOUT;
    if (at > deadline) {
        SleepUntil(deadline);
        return VK_TIMEOUT;
    }
    SleepUntil(at);
    return VK_SUCCESS;
}

// VK_EXT_swapchain_maintenance1: acquired images given back unpresented.
VkResult ReleaseImages(PFN_vkReleaseSwapchainImagesEXT next, VkDevice device,
                       const VkReleaseSwapchainImagesInfoEXT *info) {
    Swapchain *sc = FindSwapchain(info->swapchain);
    if (!sc || !sc->fake) return next(device, info);
    for (uint32_t k = 0; k < info->imageIndexCount; k++) {
        const uint32_t i = info->pImageIndices[k];
        if (i < sc->acquired.size()) sc->acquired[i] = false;
    }
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL ReleaseSwapchainImagesEXT(VkDevice device, const VkReleaseSwapchainImagesInfoEXT *info) {
    return ReleaseImages(Dev(Key(device))->ReleaseSwapchainImagesEXT, device, info);
}

VKAPI_ATTR VkResult VKAPI_CALL ReleaseSwapchainImagesKHR(VkDevice device, const VkReleaseSwapchainImagesInfoEXT *info) {
    return ReleaseImages(Dev(Key(device))->ReleaseSwapchainImagesKHR, device, info);
}

// VK_EXT_hdr_metadata: the headset's panel has no use for it; window
// swapchains get theirs.
VKAPI_ATTR void VKAPI_CALL SetHdrMetadataEXT(VkDevice device, uint32_t count, const VkSwapchainKHR *swapchains,
                                             const VkHdrMetadataEXT *metadata) {
    std::vector<VkSwapchainKHR> real;
    std::vector<VkHdrMetadataEXT> meta;
    for (uint32_t i = 0; i < count; i++) {
        Swapchain *sc = FindSwapchain(swapchains[i]);
        if (sc && sc->fake) continue;
        real.push_back(swapchains[i]);
        meta.push_back(metadata[i]);
    }
    if (!real.empty()) Dev(Key(device))->SetHdrMetadataEXT(device, static_cast<uint32_t>(real.size()), real.data(), meta.data());
}

// ------------------------------------------------- creation and lookup

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetInstanceProcAddr(VkInstance instance, const char *name);
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice device, const char *name);
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetPhysicalDeviceProcAddr(VkInstance instance, const char *name);

// The display extensions the layer answers in full when active (InstanceHook):
// the driver never sees their calls, so it isn't asked for them. That matters
// on the Quest: Turnip on KGSL gives an instance that enabled VK_KHR_display
// no GPU at all ("I can't KHR_display", in Mesa's tu_knl_kgsl.cc), and the
// others build on it. The loader keeps offering their functions, because it
// goes by what the application enabled. VK_EXT_display_surface_counter still
// goes down: the layer passes its query on for other surfaces.
constexpr const char *kDisplayExtensions[] = {
    VK_KHR_DISPLAY_EXTENSION_NAME,
    VK_KHR_GET_DISPLAY_PROPERTIES_2_EXTENSION_NAME,
    VK_EXT_DIRECT_MODE_DISPLAY_EXTENSION_NAME,
    "VK_EXT_acquire_xlib_display",  // its header needs Xlib
    VK_EXT_ACQUIRE_DRM_DISPLAY_EXTENSION_NAME,
};

bool IsDisplayExtension(const char *name) {
    for (const char *e : kDisplayExtensions)
        if (!strcmp(name, e)) return true;
    return false;
}

// Whether the GPU is reached through KGSL here (S2Q_KGSL_DEVICE: another path
// to look for, for tests).
bool OnKgsl() {
    const char *path = getenv("S2Q_KGSL_DEVICE");
    return access(path && *path ? path : "/dev/kgsl-3d0", F_OK) == 0;
}

VKAPI_ATTR VkResult VKAPI_CALL CreateInstance(const VkInstanceCreateInfo *info, const VkAllocationCallbacks *alloc,
                                              VkInstance *instance) {
    auto *link = static_cast<VkLayerInstanceCreateInfo *>(const_cast<void *>(info->pNext));
    while (link && !(link->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && link->function == VK_LAYER_LINK_INFO))
        link = static_cast<VkLayerInstanceCreateInfo *>(const_cast<void *>(link->pNext));
    if (!link) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_GetPhysicalDeviceProcAddr gpdpa = link->u.pLayerInfo->pfnNextGetPhysicalDeviceProcAddr;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;

    const bool active = ProcessWanted();
    VkInstanceCreateInfo ci = *info;
    std::vector<const char *> down;
    std::string withheld;
    // Where the layer isn't active, it doesn't answer for a display, but on
    // KGSL a program is better off with the GPU and no display than with
    // neither: the loader then reports no displays.
    if (active || OnKgsl()) {
        for (uint32_t i = 0; i < info->enabledExtensionCount; i++) {
            const char *e = info->ppEnabledExtensionNames[i];
            if (!IsDisplayExtension(e)) {
                down.push_back(e);
                continue;
            }
            withheld += withheld.empty() ? "" : ", ";
            withheld += e;
        }
        ci.enabledExtensionCount = static_cast<uint32_t>(down.size());
        ci.ppEnabledExtensionNames = down.data();
    }

    auto create = reinterpret_cast<PFN_vkCreateInstance>(gipa(VK_NULL_HANDLE, "vkCreateInstance"));
    VkResult r = create(&ci, alloc, instance);
    if (r != VK_SUCCESS) return r;

    auto *id = new InstanceData;
    id->instance = *instance;
    id->active = active;
    id->next_gipa = gipa;
    id->next_gpdpa = gpdpa;
#define LOAD_I(name) id->name = reinterpret_cast<PFN_vk##name>(gipa(*instance, "vk" #name))
    LOAD_I(DestroyInstance);
    LOAD_I(GetPhysicalDeviceMemoryProperties);
    LOAD_I(GetPhysicalDeviceFormatProperties);
    LOAD_I(EnumerateDeviceExtensionProperties);
    LOAD_I(GetPhysicalDeviceProperties);
    LOAD_I(GetPhysicalDeviceProperties2);
    LOAD_I(GetPhysicalDeviceProperties2KHR);
    LOAD_I(GetPhysicalDeviceFeatures);
    LOAD_I(GetPhysicalDeviceFeatures2);
    LOAD_I(GetPhysicalDeviceFeatures2KHR);
    LOAD_I(DestroySurfaceKHR);
    LOAD_I(GetPhysicalDeviceSurfaceSupportKHR);
    LOAD_I(GetPhysicalDeviceSurfaceCapabilitiesKHR);
    LOAD_I(GetPhysicalDeviceSurfaceFormatsKHR);
    LOAD_I(GetPhysicalDeviceSurfacePresentModesKHR);
    LOAD_I(GetPhysicalDeviceSurfaceCapabilities2KHR);
    LOAD_I(GetPhysicalDeviceSurfaceFormats2KHR);
    LOAD_I(GetPhysicalDeviceSurfaceCapabilities2EXT);
    LOAD_I(GetPhysicalDevicePresentRectanglesKHR);
    LOAD_I(GetPhysicalDeviceExternalSemaphoreProperties);
    LOAD_I(GetPhysicalDeviceExternalSemaphorePropertiesKHR);
    LOAD_I(GetPhysicalDeviceExternalFenceProperties);
    LOAD_I(GetPhysicalDeviceExternalFencePropertiesKHR);
    LOAD_I(GetPhysicalDeviceExternalBufferProperties);
    LOAD_I(GetPhysicalDeviceExternalBufferPropertiesKHR);
    LOAD_I(GetPhysicalDeviceImageFormatProperties2);
    LOAD_I(GetPhysicalDeviceImageFormatProperties2KHR);
#undef LOAD_I
    {
        std::lock_guard<std::mutex> lock(g_lock);
        g_instances[Key(*instance)] = id;
    }
    if (id->active) {
        std::string exts;
        for (uint32_t i = 0; i < info->enabledExtensionCount; i++) {
            exts += i ? ", " : "";
            exts += info->ppEnabledExtensionNames[i];
        }
        Log("active in %s; instance extensions: %s", program_invocation_short_name, exts.c_str());
        if (!withheld.empty())
            Log("the headset's display stands in for %s: the driver isn't asked for them", withheld.c_str());
    } else if (!withheld.empty()) {
        Log("%s asked for %s, which Turnip on KGSL refuses with its GPU: left out, so it has the GPU and no display",
            program_invocation_short_name, withheld.c_str());
    }
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL DestroyInstance(VkInstance instance, const VkAllocationCallbacks *alloc) {
    InstanceData *id = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        auto it = g_instances.find(Key(instance));
        if (it == g_instances.end()) return;
        id = it->second;
        g_instances.erase(it);
    }
    id->DestroyInstance(instance, alloc);
    delete id;
}

// A feature a vkCreateDevice asked for that the driver doesn't have: the
// structure it is in, where in it, and its name.
struct LackedFeature {
    const void *in;
    size_t offset;
    std::string name;
};

// What the driver lacks of what a vkCreateDevice asked for.
struct Shortfall {
    std::vector<std::string> extensions;
    std::vector<LackedFeature> features;
    std::vector<std::string> unchecked;  // structures in the chain the layer doesn't know, by sType

    std::string FeatureNames() const {
        std::string out;
        for (const LackedFeature &f : features) out += (out.empty() ? "" : ", ") + f.name;
        return out;
    }
    std::string Describe() const {
        std::string out;
        auto add = [&out](const char *what, const std::vector<std::string> &names) {
            if (names.empty()) return;
            out += out.empty() ? "" : "; ";
            out += what;
            for (size_t i = 0; i < names.size(); i++) out += (i ? ", " : "") + names[i];
        };
        add("extensions it lacks: ", extensions);
        if (!features.empty()) out += (out.empty() ? "features it lacks: " : "; features it lacks: ") + FeatureNames();
        add("structures the layer doesn't check: sType ", unchecked);
        return out.empty() ? "the driver has every extension and feature it asked for" : out;
    }
};

void CompareFeatures(const void *asked, const void *has, const s2q_features::Field *fields, size_t n,
                     const std::string &prefix, std::vector<LackedFeature> &out) {
    for (size_t i = 0; i < n; i++) {
        VkBool32 a, h;
        memcpy(&a, static_cast<const char *>(asked) + fields[i].offset, sizeof a);
        memcpy(&h, static_cast<const char *>(has) + fields[i].offset, sizeof h);
        if (a && !h) out.push_back({asked, fields[i].offset, prefix + fields[i].name});
    }
}

Shortfall FindShortfall(const InstanceData *id, VkPhysicalDevice phys, const VkDeviceCreateInfo &info,
                        const std::vector<VkExtensionProperties> &driver_exts) {
    Shortfall s;
    for (uint32_t i = 0; i < info.enabledExtensionCount; i++) {
        bool has = false;
        for (const VkExtensionProperties &p : driver_exts) has |= !strcmp(info.ppEnabledExtensionNames[i], p.extensionName);
        if (!has) s.extensions.push_back(info.ppEnabledExtensionNames[i]);
    }
    VkPhysicalDeviceFeatures core{};
    if (id->GetPhysicalDeviceFeatures) id->GetPhysicalDeviceFeatures(phys, &core);
    constexpr size_t kCoreCount = sizeof(s2q_features::kCore) / sizeof(s2q_features::kCore[0]);
    if (info.pEnabledFeatures) CompareFeatures(info.pEnabledFeatures, &core, s2q_features::kCore, kCoreCount, "", s.features);
    auto features2 = id->GetPhysicalDeviceFeatures2 ? id->GetPhysicalDeviceFeatures2 : id->GetPhysicalDeviceFeatures2KHR;
    for (auto *p = static_cast<const VkBaseInStructure *>(info.pNext); p; p = p->pNext) {
        if (p->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO) continue;
        if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2) {
            const auto *asked = &reinterpret_cast<const VkPhysicalDeviceFeatures2 *>(p)->features;
            CompareFeatures(asked, &core, s2q_features::kCore, kCoreCount, "", s.features);
            continue;
        }
        const s2q_features::Struct *known = nullptr;
        for (const s2q_features::Struct &k : s2q_features::kStructs)
            if (k.type == p->sType) known = &k;
        if (!known || !features2) {
            s.unchecked.push_back(std::to_string(p->sType));
            continue;
        }
        // What the driver has of this structure's features. A driver leaves
        // a structure it doesn't know as it is: none of them.
        std::vector<unsigned char> has(known->size);
        auto *out = reinterpret_cast<VkBaseOutStructure *>(has.data());
        out->sType = p->sType;
        VkPhysicalDeviceFeatures2 query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, out, {}};
        features2(phys, &query);
        CompareFeatures(p, has.data(), known->fields, known->count, std::string(known->name) + ".", s.features);
    }
    return s;
}

// The device a vkCreateDevice made: the GPU, its driver and Vulkan version.
std::string DeviceDescription(const InstanceData *id, VkPhysicalDevice phys) {
    if (!id->GetPhysicalDeviceProperties) return "?";
    VkPhysicalDeviceProperties p{};
    id->GetPhysicalDeviceProperties(phys, &p);
    char version[48];
    snprintf(version, sizeof version, ", Vulkan %u.%u.%u", VK_API_VERSION_MAJOR(p.apiVersion),
             VK_API_VERSION_MINOR(p.apiVersion), VK_API_VERSION_PATCH(p.apiVersion));
    std::string out = std::string(p.deviceName, strnlen(p.deviceName, sizeof p.deviceName)) + version;
    auto props2 = id->GetPhysicalDeviceProperties2 ? id->GetPhysicalDeviceProperties2 : id->GetPhysicalDeviceProperties2KHR;
    if (props2 && p.apiVersion >= VK_API_VERSION_1_2) {
        VkPhysicalDeviceDriverProperties driver{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceProperties2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &driver, {}};
        props2(phys, &q);
        if (driver.driverName[0]) out += ", " + std::string(driver.driverName, strnlen(driver.driverName, sizeof driver.driverName));
        if (driver.driverInfo[0]) out += " " + std::string(driver.driverInfo, strnlen(driver.driverInfo, sizeof driver.driverInfo));
    }
    return out;
}

// The global priorities (VK_KHR_global_priority) above normal that the
// device's queues ask for.
std::vector<VkDeviceQueueGlobalPriorityCreateInfoKHR *> HighPriorityQueues(const VkDeviceCreateInfo *info) {
    std::vector<VkDeviceQueueGlobalPriorityCreateInfoKHR *> out;
    for (uint32_t i = 0; i < info->queueCreateInfoCount; i++) {
        for (auto *p = static_cast<const VkBaseInStructure *>(info->pQueueCreateInfos[i].pNext); p; p = p->pNext) {
            if (p->sType != VK_STRUCTURE_TYPE_DEVICE_QUEUE_GLOBAL_PRIORITY_CREATE_INFO_KHR) continue;
            auto *g = reinterpret_cast<VkDeviceQueueGlobalPriorityCreateInfoKHR *>(const_cast<VkBaseInStructure *>(p));
            if (g->globalPriority > VK_QUEUE_GLOBAL_PRIORITY_MEDIUM_KHR) out.push_back(g);
        }
    }
    return out;
}

VKAPI_ATTR VkResult VKAPI_CALL CreateDevice(VkPhysicalDevice phys, const VkDeviceCreateInfo *info,
                                            const VkAllocationCallbacks *alloc, VkDevice *device) {
    InstanceData *id = Inst(Key(phys));
    auto *link = static_cast<VkLayerDeviceCreateInfo *>(const_cast<void *>(info->pNext));
    while (link && !(link->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && link->function == VK_LAYER_LINK_INFO))
        link = static_cast<VkLayerDeviceCreateInfo *>(const_cast<void *>(link->pNext));
    if (!link || !id) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr gdpa = link->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;
    PFN_vkSetDeviceLoaderData set_loader_data = nullptr;
    for (auto *p = static_cast<const VkLayerDeviceCreateInfo *>(info->pNext); p;
         p = static_cast<const VkLayerDeviceCreateInfo *>(p->pNext)) {
        if (p->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && p->function == VK_LOADER_DATA_CALLBACK)
            set_loader_data = p->u.pfnSetDeviceLoaderData;
    }

    // Drop the layer's own extensions if the driver doesn't have them.
    std::vector<const char *> exts;
    std::vector<VkExtensionProperties> driver_exts;
    uint32_t n = 0;
    if (id->EnumerateDeviceExtensionProperties && id->EnumerateDeviceExtensionProperties(phys, nullptr, &n, nullptr) == VK_SUCCESS) {
        driver_exts.resize(n);
        id->EnumerateDeviceExtensionProperties(phys, nullptr, &n, driver_exts.data());
    }
    const std::vector<VkExtensionProperties> layer_exts = LayerDeviceExtensions();
    for (uint32_t i = 0; i < info->enabledExtensionCount; i++) {
        const char *e = info->ppEnabledExtensionNames[i];
        bool ours = false, driver_has = false;
        for (const VkExtensionProperties &l : layer_exts) ours |= !strcmp(e, l.extensionName);
        for (auto &p : driver_exts) driver_has |= !strcmp(e, p.extensionName);
        if (!ours || driver_has) exts.push_back(e);
    }
    VkDeviceCreateInfo ci = *info;
    ci.enabledExtensionCount = static_cast<uint32_t>(exts.size());
    ci.ppEnabledExtensionNames = exts.data();
    // A copy: the layer may clear features in it (see below).
    VkPhysicalDeviceFeatures core_features{};
    if (info->pEnabledFeatures) {
        core_features = *info->pEnabledFeatures;
        ci.pEnabledFeatures = &core_features;
    }

    auto create = reinterpret_cast<PFN_vkCreateDevice>(gipa(id->instance, "vkCreateDevice"));
    VkLayerDeviceLink *const below = link->u.pLayerInfo;
    VkResult r = create(phys, &ci, alloc, device);
    // The features the layer cleared in the caller's structures, and their
    // values before, put back before it returns.
    std::vector<std::pair<VkBool32 *, VkBool32>> cleared;
    if (id->active && r == VK_ERROR_FEATURE_NOT_PRESENT) {
        // The Frame's GPU and driver have features this one may not. Ask
        // again without the ones it lacks: the compositor may not use them.
        const Shortfall lacks = FindShortfall(id, phys, ci, driver_exts);
        if (!lacks.features.empty()) {
            for (const LackedFeature &f : lacks.features) {
                auto *field = reinterpret_cast<VkBool32 *>(const_cast<char *>(static_cast<const char *>(f.in)) + f.offset);
                cleared.emplace_back(field, *field);
                *field = VK_FALSE;
            }
            link->u.pLayerInfo = below;  // the layers below moved it along
            const VkResult first = r;
            r = create(phys, &ci, alloc, device);
            char again[64];
            if (r == VK_SUCCESS) snprintf(again, sizeof again, "created");
            else snprintf(again, sizeof again, "failed too (%d)", r);
            Log("vkCreateDevice failed (%d): the driver lacks features %s asked for: %s; asked again without them: %s",
                first, program_invocation_short_name, lacks.FeatureNames().c_str(), again);
        }
    }
    if (id->active && (r == VK_ERROR_NOT_PERMITTED_KHR || r == VK_ERROR_INITIALIZATION_FAILED)) {
        // On the Frame the compositor may have the privilege a high-priority
        // GPU queue needs; here it has not. Ask for a normal one instead (the
        // caller's structures are restored afterwards).
        std::vector<VkDeviceQueueGlobalPriorityCreateInfoKHR *> high = HighPriorityQueues(info);
        if (!high.empty()) {
            std::vector<VkQueueGlobalPriorityKHR> asked;
            for (auto *g : high) {
                asked.push_back(g->globalPriority);
                g->globalPriority = VK_QUEUE_GLOBAL_PRIORITY_MEDIUM_KHR;
            }
            link->u.pLayerInfo = below;  // the layers below moved it along
            const VkResult first = r;
            r = create(phys, &ci, alloc, device);
            for (size_t k = 0; k < high.size(); k++) high[k]->globalPriority = asked[k];
            Log("vkCreateDevice failed (%d) with a queue of priority %d; at normal priority: %s", first, asked[0],
                r == VK_SUCCESS ? "created" : "failed too");
        }
    }
    for (auto c = cleared.rbegin(); c != cleared.rend(); ++c) *c->first = c->second;
    if (r != VK_SUCCESS) {
        if (id->active)
            Log("vkCreateDevice failed (%d) in %s on %s: %s", r, program_invocation_short_name,
                DeviceDescription(id, phys).c_str(), FindShortfall(id, phys, ci, driver_exts).Describe().c_str());
        return r;
    }
    if (id->active) {
        std::string names;
        for (const char *e : exts) names += (names.empty() ? "" : ", ") + std::string(e);
        Log("device created on %s; extensions: %s", DeviceDescription(id, phys).c_str(), names.empty() ? "none" : names.c_str());
    }

    auto *d = new DeviceData;
    d->device = *device;
    d->phys = phys;
    d->inst = id;
    d->next_gdpa = gdpa;
    d->set_loader_data = set_loader_data;
    id->GetPhysicalDeviceMemoryProperties(phys, &d->mem);
#define LOAD_D(name) d->name = reinterpret_cast<PFN_vk##name>(gdpa(*device, "vk" #name))
    LOAD_D(DestroyDevice);
    LOAD_D(GetDeviceQueue);
    LOAD_D(GetDeviceQueue2);
    LOAD_D(QueueSubmit);
    LOAD_D(QueueSubmit2);
    LOAD_D(QueueSubmit2KHR);
    LOAD_D(QueueWaitIdle);
    LOAD_D(QueueBindSparse);
    LOAD_D(DeviceWaitIdle);
    LOAD_D(CreateImage);
    LOAD_D(DestroyImage);
    LOAD_D(GetImageMemoryRequirements);
    LOAD_D(BindImageMemory);
    LOAD_D(CreateBuffer);
    LOAD_D(DestroyBuffer);
    LOAD_D(GetBufferMemoryRequirements);
    LOAD_D(BindBufferMemory);
    LOAD_D(AllocateMemory);
    LOAD_D(FreeMemory);
    LOAD_D(MapMemory);
    LOAD_D(UnmapMemory);
    LOAD_D(InvalidateMappedMemoryRanges);
    LOAD_D(CreateCommandPool);
    LOAD_D(DestroyCommandPool);
    LOAD_D(AllocateCommandBuffers);
    LOAD_D(ResetCommandBuffer);
    LOAD_D(BeginCommandBuffer);
    LOAD_D(EndCommandBuffer);
    LOAD_D(CmdPipelineBarrier);
    LOAD_D(CmdBlitImage);
    LOAD_D(CmdCopyImageToBuffer);
    LOAD_D(CreateFence);
    LOAD_D(DestroyFence);
    LOAD_D(ResetFences);
    LOAD_D(WaitForFences);
    LOAD_D(GetFenceStatus);
    LOAD_D(CreateSemaphore);
    LOAD_D(DestroySemaphore);
    LOAD_D(CreateSwapchainKHR);
    LOAD_D(DestroySwapchainKHR);
    LOAD_D(GetSwapchainImagesKHR);
    LOAD_D(AcquireNextImageKHR);
    LOAD_D(AcquireNextImage2KHR);
    LOAD_D(QueuePresentKHR);
    LOAD_D(GetSwapchainStatusKHR);
    LOAD_D(GetDeviceGroupSurfacePresentModesKHR);
    LOAD_D(WaitForPresentKHR);
    LOAD_D(ReleaseSwapchainImagesEXT);
    LOAD_D(SetHdrMetadataEXT);
    LOAD_D(GetMemoryFdKHR);
    LOAD_D(GetMemoryFdPropertiesKHR);
    LOAD_D(ImportSemaphoreFdKHR);
    LOAD_D(GetSemaphoreFdKHR);
    LOAD_D(ImportFenceFdKHR);
    LOAD_D(GetFenceFdKHR);
    d->ReleaseSwapchainImagesKHR =
        reinterpret_cast<PFN_vkReleaseSwapchainImagesEXT>(gdpa(*device, "vkReleaseSwapchainImagesKHR"));
#undef LOAD_D

    // The queue the layer uses to signal acquires on the headset swapchain.
    if (info->queueCreateInfoCount > 0) {
        const uint32_t family = info->pQueueCreateInfos[0].queueFamilyIndex;
        d->GetDeviceQueue(*device, family, 0, &d->internal_queue);
        if (d->internal_queue && set_loader_data) set_loader_data(*device, d->internal_queue);
        NoteQueue(d, d->internal_queue, family);
    }
    {
        std::lock_guard<std::mutex> lock(g_lock);
        g_devices[Key(*device)] = d;
    }
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL DestroyDevice(VkDevice device, const VkAllocationCallbacks *alloc) {
    DeviceData *d = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        auto it = g_devices.find(Key(device));
        if (it == g_devices.end()) return;
        d = it->second;
        g_devices.erase(it);
    }
    {
        std::lock_guard<std::mutex> lock(g_swapchains_lock);
        for (auto it = g_swapchains.begin(); it != g_swapchains.end();) {
            if (it->second->dev == d) {
                it->second->FreeAll();
                delete it->second;
                it = g_swapchains.erase(it);
            } else {
                ++it;
            }
        }
    }
    d->DestroyDevice(device, alloc);
    delete d;
}

// ---------------------------------------- sharing with other processes
//
// Games, gamescope and SteamVR's dashboard hand their pictures to the
// compositor as memory shared between processes, with semaphores or fences
// to say when they are done drawing. Turnip on KGSL shares memory as
// dma-bufs, but semaphores and fences only as sync files, and timeline
// semaphores not at all. What the process the layer is active in asks about,
// creates, imports and exports goes to the log: each kind once, and failures
// the first three times and then at each power of two.

std::mutex g_sharing_lock;
std::unordered_map<std::string, uint32_t> g_sharing_seen;

void Sharing(const std::string &key, bool failed, const std::string &what) {
    uint32_t n;
    {
        std::lock_guard<std::mutex> lock(g_sharing_lock);
        n = ++g_sharing_seen[key];
    }
    if (n != 1 && !(failed && (n <= 3 || (n & (n - 1)) == 0))) return;
    std::string times = n > 1 ? " (" + std::to_string(n) + " times)" : "";
    Log("sharing: %s %s%s", program_invocation_short_name, what.c_str(), times.c_str());
}

const char *ResultName(VkResult r) {
    switch (r) {
        case VK_SUCCESS: return "VK_SUCCESS";
        case VK_ERROR_OUT_OF_HOST_MEMORY: return "VK_ERROR_OUT_OF_HOST_MEMORY";
        case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
        case VK_ERROR_INITIALIZATION_FAILED: return "VK_ERROR_INITIALIZATION_FAILED";
        case VK_ERROR_DEVICE_LOST: return "VK_ERROR_DEVICE_LOST";
        case VK_ERROR_EXTENSION_NOT_PRESENT: return "VK_ERROR_EXTENSION_NOT_PRESENT";
        case VK_ERROR_FEATURE_NOT_PRESENT: return "VK_ERROR_FEATURE_NOT_PRESENT";
        case VK_ERROR_TOO_MANY_OBJECTS: return "VK_ERROR_TOO_MANY_OBJECTS";
        case VK_ERROR_FORMAT_NOT_SUPPORTED: return "VK_ERROR_FORMAT_NOT_SUPPORTED";
        case VK_ERROR_INVALID_EXTERNAL_HANDLE: return "VK_ERROR_INVALID_EXTERNAL_HANDLE";
        case VK_ERROR_UNKNOWN: return "VK_ERROR_UNKNOWN";
        default: return "VK_ERROR";
    }
}

std::string Outcome(VkResult r) {
    if (r == VK_SUCCESS) return "ok";
    return std::string("failed: ") + ResultName(r) + " (" + std::to_string(static_cast<int>(r)) + ")";
}

// Handle types, as "opaque fd", "dma-buf", "sync fd" or "opaque fd+dma-buf".
std::string HandleTypes(uint32_t types, const std::vector<std::pair<uint32_t, const char *>> &names) {
    std::string out;
    for (auto &n : names) {
        if (!(types & n.first)) continue;
        if (!out.empty()) out += "+";
        out += n.second;
        types &= ~n.first;
    }
    if (types) {
        char hex[32];
        snprintf(hex, sizeof hex, "%stype 0x%x", out.empty() ? "" : "+", types);
        out += hex;
    }
    return out.empty() ? "nothing" : out;
}

std::string MemoryTypes(VkExternalMemoryHandleTypeFlags t) {
    return HandleTypes(t, {{VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT, "opaque fd"},
                           {VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, "dma-buf"},
                           {VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, "host allocation"},
                           {VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_MAPPED_FOREIGN_MEMORY_BIT_EXT, "host mapping"},
                           {VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID, "AHardwareBuffer"}});
}

std::string SemaphoreTypes(VkExternalSemaphoreHandleTypeFlags t) {
    return HandleTypes(t, {{VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT, "opaque fd"},
                           {VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT, "sync fd"}});
}

std::string FenceTypes(VkExternalFenceHandleTypeFlags t) {
    return HandleTypes(t, {{VK_EXTERNAL_FENCE_HANDLE_TYPE_OPAQUE_FD_BIT, "opaque fd"},
                           {VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT, "sync fd"}});
}

std::string FormatName(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R8G8B8A8_UNORM: return "R8G8B8A8_UNORM";
        case VK_FORMAT_R8G8B8A8_SRGB: return "R8G8B8A8_SRGB";
        case VK_FORMAT_B8G8R8A8_UNORM: return "B8G8R8A8_UNORM";
        case VK_FORMAT_B8G8R8A8_SRGB: return "B8G8R8A8_SRGB";
        case VK_FORMAT_A8B8G8R8_UNORM_PACK32: return "A8B8G8R8_UNORM_PACK32";
        case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return "A8B8G8R8_SRGB_PACK32";
        case VK_FORMAT_A2R10G10B10_UNORM_PACK32: return "A2R10G10B10_UNORM_PACK32";
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return "A2B10G10R10_UNORM_PACK32";
        case VK_FORMAT_R16G16B16A16_SFLOAT: return "R16G16B16A16_SFLOAT";
        case VK_FORMAT_R16G16B16A16_UNORM: return "R16G16B16A16_UNORM";
        case VK_FORMAT_B10G11R11_UFLOAT_PACK32: return "B10G11R11_UFLOAT_PACK32";
        case VK_FORMAT_R8_UNORM: return "R8_UNORM";
        case VK_FORMAT_R8G8_UNORM: return "R8G8_UNORM";
        case VK_FORMAT_D24_UNORM_S8_UINT: return "D24_UNORM_S8_UINT";
        case VK_FORMAT_D32_SFLOAT: return "D32_SFLOAT";
        case VK_FORMAT_G8_B8R8_2PLANE_420_UNORM: return "G8_B8R8_2PLANE_420_UNORM";
        default: return "format " + std::to_string(static_cast<int>(f));
    }
}

std::string Size(VkDeviceSize n) {
    char out[32];
    if (n >= (1u << 20)) snprintf(out, sizeof out, "%.1f MiB", n / 1048576.0);
    else snprintf(out, sizeof out, "%llu KiB", static_cast<unsigned long long>((n + 1023) >> 10));
    return out;
}

// What a capabilities query answered.
std::string Answer(bool exportable, bool importable, bool dedicated_only = false) {
    std::string out = exportable && importable ? "yes, exportable and importable"
                      : exportable             ? "exportable only"
                      : importable             ? "importable only"
                                               : "no";
    if ((exportable || importable) && dedicated_only) out += " (dedicated allocations only)";
    return out;
}

// For a semaphore or fence that can't be shared on KGSL.
std::string KgslSyncNote(bool opaque_or_timeline) {
    if (!opaque_or_timeline || !OnKgsl()) return "";
    return "; Turnip on KGSL shares semaphores and fences only as sync fds, and timeline semaphores not at all";
}

bool IsTimeline(const void *next) {
    for (auto *p = static_cast<const VkBaseInStructure *>(next); p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO)
            return reinterpret_cast<const VkSemaphoreTypeCreateInfo *>(p)->semaphoreType == VK_SEMAPHORE_TYPE_TIMELINE;
    return false;
}

template <typename T>
const T *Find(const void *next, VkStructureType type) {
    for (auto *p = static_cast<const VkBaseInStructure *>(next); p; p = p->pNext)
        if (p->sType == type) return reinterpret_cast<const T *>(p);
    return nullptr;
}

// The capabilities queries: physical-device functions, under both names.
template <typename F>
F Either(F first, F second) {
    return first ? first : second;
}

void SemaphoreQuery(PFN_vkGetPhysicalDeviceExternalSemaphoreProperties next, VkPhysicalDevice phys,
                    const VkPhysicalDeviceExternalSemaphoreInfo *info, VkExternalSemaphoreProperties *props) {
    if (!next) {
        props->exportFromImportedHandleTypes = props->compatibleHandleTypes = 0;
        props->externalSemaphoreFeatures = 0;
        return;
    }
    next(phys, info, props);
    const bool timeline = IsTimeline(info->pNext);
    const VkExternalSemaphoreFeatureFlags f = props->externalSemaphoreFeatures;
    const std::string answer = Answer(f & VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT,
                                      f & VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT);
    const std::string what = std::string("asks whether ") + (timeline ? "timeline" : "binary") +
                             " semaphores can be shared as " + SemaphoreTypes(info->handleType) + ": " + answer +
                             (f ? "" : KgslSyncNote(true));
    Sharing(what, false, what);
}

VKAPI_ATTR void VKAPI_CALL GetPhysicalDeviceExternalSemaphoreProperties(VkPhysicalDevice phys,
                                                                        const VkPhysicalDeviceExternalSemaphoreInfo *info,
                                                                        VkExternalSemaphoreProperties *props) {
    InstanceData *id = Inst(Key(phys));
    SemaphoreQuery(id ? Either(id->GetPhysicalDeviceExternalSemaphoreProperties,
                               id->GetPhysicalDeviceExternalSemaphorePropertiesKHR)
                      : nullptr,
                   phys, info, props);
}

VKAPI_ATTR void VKAPI_CALL GetPhysicalDeviceExternalSemaphorePropertiesKHR(
    VkPhysicalDevice phys, const VkPhysicalDeviceExternalSemaphoreInfo *info, VkExternalSemaphoreProperties *props) {
    InstanceData *id = Inst(Key(phys));
    SemaphoreQuery(id ? Either(id->GetPhysicalDeviceExternalSemaphorePropertiesKHR,
                               id->GetPhysicalDeviceExternalSemaphoreProperties)
                      : nullptr,
                   phys, info, props);
}

void FenceQuery(PFN_vkGetPhysicalDeviceExternalFenceProperties next, VkPhysicalDevice phys,
                const VkPhysicalDeviceExternalFenceInfo *info, VkExternalFenceProperties *props) {
    if (!next) {
        props->exportFromImportedHandleTypes = props->compatibleHandleTypes = 0;
        props->externalFenceFeatures = 0;
        return;
    }
    next(phys, info, props);
    const VkExternalFenceFeatureFlags f = props->externalFenceFeatures;
    const std::string what = "asks whether fences can be shared as " + FenceTypes(info->handleType) + ": " +
                             Answer(f & VK_EXTERNAL_FENCE_FEATURE_EXPORTABLE_BIT,
                                    f & VK_EXTERNAL_FENCE_FEATURE_IMPORTABLE_BIT) +
                             (f ? "" : KgslSyncNote(true));
    Sharing(what, false, what);
}

VKAPI_ATTR void VKAPI_CALL GetPhysicalDeviceExternalFenceProperties(VkPhysicalDevice phys,
                                                                    const VkPhysicalDeviceExternalFenceInfo *info,
                                                                    VkExternalFenceProperties *props) {
    InstanceData *id = Inst(Key(phys));
    FenceQuery(id ? Either(id->GetPhysicalDeviceExternalFenceProperties, id->GetPhysicalDeviceExternalFencePropertiesKHR)
                  : nullptr,
               phys, info, props);
}

VKAPI_ATTR void VKAPI_CALL GetPhysicalDeviceExternalFencePropertiesKHR(VkPhysicalDevice phys,
                                                                       const VkPhysicalDeviceExternalFenceInfo *info,
                                                                       VkExternalFenceProperties *props) {
    InstanceData *id = Inst(Key(phys));
    FenceQuery(id ? Either(id->GetPhysicalDeviceExternalFencePropertiesKHR, id->GetPhysicalDeviceExternalFenceProperties)
                  : nullptr,
               phys, info, props);
}

void BufferQuery(PFN_vkGetPhysicalDeviceExternalBufferProperties next, VkPhysicalDevice phys,
                 const VkPhysicalDeviceExternalBufferInfo *info, VkExternalBufferProperties *props) {
    if (!next) {
        props->externalMemoryProperties = {};
        return;
    }
    next(phys, info, props);
    const VkExternalMemoryFeatureFlags f = props->externalMemoryProperties.externalMemoryFeatures;
    const std::string what = "asks whether buffers can be shared as " + MemoryTypes(info->handleType) + ": " +
                             Answer(f & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT,
                                    f & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT,
                                    f & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT);
    Sharing(what, false, what);
}

VKAPI_ATTR void VKAPI_CALL GetPhysicalDeviceExternalBufferProperties(VkPhysicalDevice phys,
                                                                     const VkPhysicalDeviceExternalBufferInfo *info,
                                                                     VkExternalBufferProperties *props) {
    InstanceData *id = Inst(Key(phys));
    BufferQuery(id ? Either(id->GetPhysicalDeviceExternalBufferProperties, id->GetPhysicalDeviceExternalBufferPropertiesKHR)
                   : nullptr,
                phys, info, props);
}

VKAPI_ATTR void VKAPI_CALL GetPhysicalDeviceExternalBufferPropertiesKHR(VkPhysicalDevice phys,
                                                                        const VkPhysicalDeviceExternalBufferInfo *info,
                                                                        VkExternalBufferProperties *props) {
    InstanceData *id = Inst(Key(phys));
    BufferQuery(id ? Either(id->GetPhysicalDeviceExternalBufferPropertiesKHR, id->GetPhysicalDeviceExternalBufferProperties)
                   : nullptr,
                phys, info, props);
}

// Only queries for images to share are logged: the others are many.
VkResult ImageQuery(PFN_vkGetPhysicalDeviceImageFormatProperties2 next, VkPhysicalDevice phys,
                    const VkPhysicalDeviceImageFormatInfo2 *info, VkImageFormatProperties2 *props) {
    if (!next) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    const VkResult r = next(phys, info, props);
    auto *external = Find<VkPhysicalDeviceExternalImageFormatInfo>(
        info->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO);
    if (!external || !external->handleType) return r;
    const char *tiling = info->tiling == VK_IMAGE_TILING_OPTIMAL                   ? "optimal-tiling"
                         : info->tiling == VK_IMAGE_TILING_LINEAR                  ? "linear"
                         : info->tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT ? "DRM-modifier"
                                                                                   : "other-tiling";
    std::string answer;
    if (r != VK_SUCCESS) {
        answer = std::string("no (") + ResultName(r) + ")";
    } else if (auto *ep = Find<VkExternalImageFormatProperties>(props->pNext,
                                                                VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES)) {
        const VkExternalMemoryFeatureFlags f = ep->externalMemoryProperties.externalMemoryFeatures;
        answer = Answer(f & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT, f & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT,
                        f & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT);
    } else {
        answer = "supported";
    }
    const std::string what = "asks whether " + FormatName(info->format) + " " + tiling + " images can be shared as " +
                             MemoryTypes(external->handleType) + ": " + answer;
    Sharing(what, false, what);
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL GetPhysicalDeviceImageFormatProperties2(VkPhysicalDevice phys,
                                                                       const VkPhysicalDeviceImageFormatInfo2 *info,
                                                                       VkImageFormatProperties2 *props) {
    InstanceData *id = Inst(Key(phys));
    return ImageQuery(id ? Either(id->GetPhysicalDeviceImageFormatProperties2, id->GetPhysicalDeviceImageFormatProperties2KHR)
                         : nullptr,
                      phys, info, props);
}

VKAPI_ATTR VkResult VKAPI_CALL GetPhysicalDeviceImageFormatProperties2KHR(VkPhysicalDevice phys,
                                                                          const VkPhysicalDeviceImageFormatInfo2 *info,
                                                                          VkImageFormatProperties2 *props) {
    InstanceData *id = Inst(Key(phys));
    return ImageQuery(id ? Either(id->GetPhysicalDeviceImageFormatProperties2KHR, id->GetPhysicalDeviceImageFormatProperties2)
                         : nullptr,
                      phys, info, props);
}

// What a dedicated allocation is for.
std::string For(const void *next) {
    auto *ded = Find<VkMemoryDedicatedAllocateInfo>(next, VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO);
    if (!ded) return "";
    return ded->image ? ", for an image" : ded->buffer ? ", for a buffer" : "";
}

VKAPI_ATTR VkResult VKAPI_CALL AllocateMemory(VkDevice device, const VkMemoryAllocateInfo *info,
                                              const VkAllocationCallbacks *alloc, VkDeviceMemory *memory) {
    DeviceData *d = Dev(Key(device));
    const VkResult r = d->AllocateMemory(device, info, alloc, memory);
    auto *import_fd = Find<VkImportMemoryFdInfoKHR>(info->pNext, VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR);
    auto *import_host =
        Find<VkImportMemoryHostPointerInfoEXT>(info->pNext, VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT);
    auto *exported = Find<VkExportMemoryAllocateInfo>(info->pNext, VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO);
    const bool shared = (import_fd && import_fd->handleType) || (import_host && import_host->handleType) ||
                        (exported && exported->handleTypes);
    if (!shared) return r;
    const std::string size = Size(info->allocationSize) + For(info->pNext);
    if (import_fd && import_fd->handleType) {
        const std::string types = MemoryTypes(import_fd->handleType);
        Sharing("import memory " + types + " " + std::to_string(r), r != VK_SUCCESS,
                "imports memory as " + types + " (" + size + "): " + Outcome(r));
    }
    if (import_host && import_host->handleType) {
        Sharing("import host memory " + std::to_string(r), r != VK_SUCCESS,
                "imports host memory as " + MemoryTypes(import_host->handleType) + " (" + size + "): " + Outcome(r));
    }
    if (exported && exported->handleTypes) {
        const std::string types = MemoryTypes(exported->handleTypes);
        Sharing("export memory " + types + " " + std::to_string(r), r != VK_SUCCESS,
                "allocates memory to share as " + types + " (" + size + "): " + Outcome(r));
    }
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL GetMemoryFdKHR(VkDevice device, const VkMemoryGetFdInfoKHR *info, int *fd) {
    DeviceData *d = Dev(Key(device));
    const VkResult r = d->GetMemoryFdKHR(device, info, fd);
    const std::string types = MemoryTypes(info->handleType);
    Sharing("get memory fd " + types + " " + std::to_string(r), r != VK_SUCCESS,
            "exports memory as " + types + ": " + Outcome(r));
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL GetMemoryFdPropertiesKHR(VkDevice device, VkExternalMemoryHandleTypeFlagBits type,
                                                        int fd, VkMemoryFdPropertiesKHR *props) {
    DeviceData *d = Dev(Key(device));
    const VkResult r = d->GetMemoryFdPropertiesKHR(device, type, fd, props);
    const std::string types = MemoryTypes(type);
    std::string outcome = Outcome(r);
    if (r == VK_SUCCESS) {
        char bits[48];
        snprintf(bits, sizeof bits, " (memory types 0x%x)", props->memoryTypeBits);
        outcome += bits;
    }
    Sharing("fd properties " + types + " " + std::to_string(r), r != VK_SUCCESS,
            "checks " + types + " memory to import: " + outcome);
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL CreateSemaphore(VkDevice device, const VkSemaphoreCreateInfo *info,
                                               const VkAllocationCallbacks *alloc, VkSemaphore *semaphore) {
    DeviceData *d = Dev(Key(device));
    const VkResult r = d->CreateSemaphore(device, info, alloc, semaphore);
    auto *exported = Find<VkExportSemaphoreCreateInfo>(info->pNext, VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO);
    if (exported && exported->handleTypes) {
        const bool timeline = IsTimeline(info->pNext);
        const std::string types = SemaphoreTypes(exported->handleTypes);
        const bool hard = timeline || (exported->handleTypes & VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT);
        Sharing(std::string("create semaphore ") + (timeline ? "timeline " : "binary ") + types + " " +
                    std::to_string(r),
                r != VK_SUCCESS,
                std::string("creates a ") + (timeline ? "timeline" : "binary") + " semaphore to share as " + types +
                    ": " + Outcome(r) + (r == VK_SUCCESS ? "" : KgslSyncNote(hard)));
    }
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL ImportSemaphoreFdKHR(VkDevice device, const VkImportSemaphoreFdInfoKHR *info) {
    DeviceData *d = Dev(Key(device));
    const VkResult r = d->ImportSemaphoreFdKHR(device, info);
    const std::string types = SemaphoreTypes(info->handleType);
    const bool temporary = info->flags & VK_SEMAPHORE_IMPORT_TEMPORARY_BIT;
    Sharing("import semaphore " + types + (temporary ? " temporary " : " ") + std::to_string(r), r != VK_SUCCESS,
            "imports a semaphore as " + types + (temporary ? " (temporarily)" : "") + ": " + Outcome(r) +
                (r == VK_SUCCESS ? ""
                                 : KgslSyncNote(info->handleType & VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT)));
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL GetSemaphoreFdKHR(VkDevice device, const VkSemaphoreGetFdInfoKHR *info, int *fd) {
    DeviceData *d = Dev(Key(device));
    const VkResult r = d->GetSemaphoreFdKHR(device, info, fd);
    const std::string types = SemaphoreTypes(info->handleType);
    Sharing("get semaphore fd " + types + " " + std::to_string(r), r != VK_SUCCESS,
            "exports a semaphore as " + types + ": " + Outcome(r) +
                (r == VK_SUCCESS ? ""
                                 : KgslSyncNote(info->handleType & VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT)));
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL CreateFence(VkDevice device, const VkFenceCreateInfo *info,
                                           const VkAllocationCallbacks *alloc, VkFence *fence) {
    DeviceData *d = Dev(Key(device));
    const VkResult r = d->CreateFence(device, info, alloc, fence);
    auto *exported = Find<VkExportFenceCreateInfo>(info->pNext, VK_STRUCTURE_TYPE_EXPORT_FENCE_CREATE_INFO);
    if (exported && exported->handleTypes) {
        const std::string types = FenceTypes(exported->handleTypes);
        Sharing("create fence " + types + " " + std::to_string(r), r != VK_SUCCESS,
                "creates a fence to share as " + types + ": " + Outcome(r) +
                    (r == VK_SUCCESS ? ""
                                     : KgslSyncNote(exported->handleTypes & VK_EXTERNAL_FENCE_HANDLE_TYPE_OPAQUE_FD_BIT)));
    }
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL ImportFenceFdKHR(VkDevice device, const VkImportFenceFdInfoKHR *info) {
    DeviceData *d = Dev(Key(device));
    const VkResult r = d->ImportFenceFdKHR(device, info);
    const std::string types = FenceTypes(info->handleType);
    const bool temporary = info->flags & VK_FENCE_IMPORT_TEMPORARY_BIT;
    Sharing("import fence " + types + (temporary ? " temporary " : " ") + std::to_string(r), r != VK_SUCCESS,
            "imports a fence as " + types + (temporary ? " (temporarily)" : "") + ": " + Outcome(r) +
                (r == VK_SUCCESS ? "" : KgslSyncNote(info->handleType & VK_EXTERNAL_FENCE_HANDLE_TYPE_OPAQUE_FD_BIT)));
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL GetFenceFdKHR(VkDevice device, const VkFenceGetFdInfoKHR *info, int *fd) {
    DeviceData *d = Dev(Key(device));
    const VkResult r = d->GetFenceFdKHR(device, info, fd);
    const std::string types = FenceTypes(info->handleType);
    Sharing("get fence fd " + types + " " + std::to_string(r), r != VK_SUCCESS,
            "exports a fence as " + types + ": " + Outcome(r) +
                (r == VK_SUCCESS ? "" : KgslSyncNote(info->handleType & VK_EXTERNAL_FENCE_HANDLE_TYPE_OPAQUE_FD_BIT)));
    return r;
}

#define HOOK(name)                                                     \
    if (!strcmp(name_, "vk" #name)) return reinterpret_cast<PFN_vkVoidFunction>(&name)

// Physical-device and instance functions the layer answers when active.
PFN_vkVoidFunction InstanceHook(const char *name_) {
    HOOK(GetPhysicalDeviceDisplayPropertiesKHR);
    HOOK(GetPhysicalDeviceDisplayProperties2KHR);
    HOOK(GetPhysicalDeviceDisplayPlanePropertiesKHR);
    HOOK(GetPhysicalDeviceDisplayPlaneProperties2KHR);
    HOOK(GetDisplayPlaneSupportedDisplaysKHR);
    HOOK(GetDisplayModePropertiesKHR);
    HOOK(GetDisplayModeProperties2KHR);
    HOOK(CreateDisplayModeKHR);
    HOOK(GetDisplayPlaneCapabilitiesKHR);
    HOOK(GetDisplayPlaneCapabilities2KHR);
    HOOK(CreateDisplayPlaneSurfaceKHR);
    HOOK(ReleaseDisplayEXT);
    HOOK(AcquireXlibDisplayEXT);
    HOOK(GetRandROutputDisplayEXT);
    HOOK(AcquireDrmDisplayEXT);
    HOOK(GetDrmDisplayEXT);
    HOOK(DestroySurfaceKHR);
    HOOK(GetPhysicalDeviceSurfaceSupportKHR);
    HOOK(GetPhysicalDeviceSurfaceCapabilitiesKHR);
    HOOK(GetPhysicalDeviceSurfaceCapabilities2KHR);
    HOOK(GetPhysicalDeviceSurfaceCapabilities2EXT);
    HOOK(GetPhysicalDeviceSurfaceFormatsKHR);
    HOOK(GetPhysicalDeviceSurfaceFormats2KHR);
    HOOK(GetPhysicalDeviceSurfacePresentModesKHR);
    HOOK(GetPhysicalDevicePresentRectanglesKHR);
    HOOK(EnumerateDeviceExtensionProperties);
    HOOK(GetPhysicalDeviceExternalSemaphoreProperties);
    HOOK(GetPhysicalDeviceExternalSemaphorePropertiesKHR);
    HOOK(GetPhysicalDeviceExternalFenceProperties);
    HOOK(GetPhysicalDeviceExternalFencePropertiesKHR);
    HOOK(GetPhysicalDeviceExternalBufferProperties);
    HOOK(GetPhysicalDeviceExternalBufferPropertiesKHR);
    HOOK(GetPhysicalDeviceImageFormatProperties2);
    HOOK(GetPhysicalDeviceImageFormatProperties2KHR);
    return nullptr;
}

PFN_vkVoidFunction DeviceHook(const char *name_) {
    HOOK(GetDeviceQueue);
    HOOK(GetDeviceQueue2);
    HOOK(QueueSubmit);
    HOOK(QueueWaitIdle);
    HOOK(QueueBindSparse);
    if (!strcmp(name_, "vkQueueSubmit2") || !strcmp(name_, "vkQueueSubmit2KHR"))
        return reinterpret_cast<PFN_vkVoidFunction>(&QueueSubmit2);
    HOOK(CreateSwapchainKHR);
    HOOK(DestroySwapchainKHR);
    HOOK(GetSwapchainImagesKHR);
    HOOK(AcquireNextImageKHR);
    HOOK(AcquireNextImage2KHR);
    HOOK(QueuePresentKHR);
    HOOK(GetSwapchainStatusKHR);
    HOOK(GetDeviceGroupSurfacePresentModesKHR);
    HOOK(RegisterDisplayEventEXT);
    HOOK(RegisterDeviceEventEXT);
    HOOK(DisplayPowerControlEXT);
    HOOK(GetSwapchainCounterEXT);
    HOOK(WaitForFences);
    HOOK(GetFenceStatus);
    HOOK(ResetFences);
    HOOK(DestroyFence);
    HOOK(WaitForPresentKHR);
    HOOK(ReleaseSwapchainImagesEXT);
    HOOK(ReleaseSwapchainImagesKHR);
    HOOK(SetHdrMetadataEXT);
    HOOK(AllocateMemory);
    HOOK(GetMemoryFdKHR);
    HOOK(GetMemoryFdPropertiesKHR);
    HOOK(CreateSemaphore);
    HOOK(ImportSemaphoreFdKHR);
    HOOK(GetSemaphoreFdKHR);
    HOOK(CreateFence);
    HOOK(ImportFenceFdKHR);
    HOOK(GetFenceFdKHR);
    return nullptr;
}

// Whether `n` is a device function the next layer or the driver may not have:
// those are hooked only through vkGetDeviceProcAddr, and only where it has
// them. If so, and `d` is given, `*has` says whether it does.
bool Optional(const char *n, const DeviceData *d = nullptr, bool *has = nullptr) {
#define S2Q_OPTIONAL(name)                      \
    if (!strcmp(n, "vk" #name)) {               \
        if (d && has) *has = d->name != nullptr; \
        return true;                            \
    }
    S2Q_OPTIONAL(QueueSubmit2)
    S2Q_OPTIONAL(QueueSubmit2KHR)
    S2Q_OPTIONAL(AcquireNextImage2KHR)
    S2Q_OPTIONAL(GetSwapchainStatusKHR)
    S2Q_OPTIONAL(GetDeviceQueue2)
    S2Q_OPTIONAL(GetDeviceGroupSurfacePresentModesKHR)
    S2Q_OPTIONAL(WaitForPresentKHR)
    S2Q_OPTIONAL(ReleaseSwapchainImagesEXT)
    S2Q_OPTIONAL(ReleaseSwapchainImagesKHR)
    S2Q_OPTIONAL(SetHdrMetadataEXT)
    S2Q_OPTIONAL(GetMemoryFdKHR)
    S2Q_OPTIONAL(GetMemoryFdPropertiesKHR)
    S2Q_OPTIONAL(ImportSemaphoreFdKHR)
    S2Q_OPTIONAL(GetSemaphoreFdKHR)
    S2Q_OPTIONAL(ImportFenceFdKHR)
    S2Q_OPTIONAL(GetFenceFdKHR)
#undef S2Q_OPTIONAL
    return false;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice device, const char *name_) {
    HOOK(GetDeviceProcAddr);
    HOOK(DestroyDevice);
    DeviceData *d = Dev(Key(device));
    if (!d) return nullptr;
    if (d->inst->active) {
        if (PFN_vkVoidFunction f = DeviceHook(name_)) {
            // Only hook what the next layer or driver has (or what we provide).
            bool has = true;
            if (Optional(name_, d, &has) && !has) return d->next_gdpa(device, name_);
            return f;
        }
    }
    return d->next_gdpa(device, name_);
}

// vkGetPhysicalDeviceProperties2(KHR), wrapped for the stand-in display when
// the next layer or the driver has it (next).
PFN_vkVoidFunction PropertiesHook(InstanceData *id, const char *name_, PFN_vkVoidFunction next) {
    if (!id->active || !next || !StandInDisplay().active) return next;
    HOOK(GetPhysicalDeviceProperties2);
    HOOK(GetPhysicalDeviceProperties2KHR);
    return next;
}

bool IsPropertiesCall(const char *name) {
    return !strcmp(name, "vkGetPhysicalDeviceProperties2") || !strcmp(name, "vkGetPhysicalDeviceProperties2KHR");
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetPhysicalDeviceProcAddr(VkInstance instance, const char *name_) {
    InstanceData *id = Inst(Key(instance));
    if (!id) return nullptr;
    if (IsPropertiesCall(name_))
        return PropertiesHook(id, name_, id->next_gpdpa ? id->next_gpdpa(instance, name_) : nullptr);
    if (id->active)
        if (PFN_vkVoidFunction f = InstanceHook(name_)) return f;
    return id->next_gpdpa ? id->next_gpdpa(instance, name_) : nullptr;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetInstanceProcAddr(VkInstance instance, const char *name_) {
    HOOK(GetInstanceProcAddr);
    HOOK(CreateInstance);
    HOOK(DestroyInstance);
    HOOK(CreateDevice);
    HOOK(GetDeviceProcAddr);
    if (!instance) return nullptr;
    InstanceData *id = Inst(Key(instance));
    if (!id) return nullptr;
    if (!strcmp(name_, "vkDestroyDevice")) return reinterpret_cast<PFN_vkVoidFunction>(&DestroyDevice);
    if (IsPropertiesCall(name_)) return PropertiesHook(id, name_, id->next_gipa(instance, name_));
    if (id->active) {
        if (PFN_vkVoidFunction f = InstanceHook(name_)) return f;
        // Device functions whose driver entry point may be missing are only
        // hooked through vkGetDeviceProcAddr, which checks.
        if (!Optional(name_))
            if (PFN_vkVoidFunction f = DeviceHook(name_)) return f;
    }
    return id->next_gipa(instance, name_);
}

#undef HOOK

}  // namespace

S2Q_EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface *v) {
    if (!v || v->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT) return VK_ERROR_INITIALIZATION_FAILED;
    if (v->loaderLayerInterfaceVersion > 2) v->loaderLayerInterfaceVersion = 2;
    v->pfnGetInstanceProcAddr = GetInstanceProcAddr;
    v->pfnGetDeviceProcAddr = GetDeviceProcAddr;
    v->pfnGetPhysicalDeviceProcAddr = GetPhysicalDeviceProcAddr;
    return VK_SUCCESS;
}

S2Q_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char *name) {
    return GetInstanceProcAddr(instance, name);
}

S2Q_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char *name) {
    return GetDeviceProcAddr(device, name);
}
