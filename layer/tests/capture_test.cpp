// Tests the capture layer on Mesa's lavapipe, against a real bridge server:
//
//   direct mode  - finds the headset's display through VK_KHR_display and the
//                  acquire extensions, presents to it, and checks that each
//                  frame reaches the bridge with the right pixels and the head
//                  pose of the moment the image was acquired; vblank events.
//   presents     - the headset's swapchain paces FIFO presents to the display
//                  and not immediate ones, signals present fences, gives
//                  back released images and keeps HDR metadata from the driver.
//   window mode  - a swapchain the size of the headset on an ordinary surface
//                  (VK_EXT_headless_surface) is captured; other sizes are not.
//   sharing      - what is asked about, created, imported and exported to
//                  share with other processes is logged, once per kind.
//   inactive     - in a process the layer isn't meant for, it stays out of
//                  the way.
//
// Run through ctest, which installs the layer as an implicit layer in a
// private XDG_DATA_HOME and selects lavapipe.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "s2q/bridge_client.hpp"
#include "s2q/bridge_server.hpp"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                 \
    do {                                                                            \
        if (!(cond)) {                                                              \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            g_failures++;                                                           \
        }                                                                           \
    } while (0)

#define VK(call)                                                                              \
    do {                                                                                      \
        VkResult r_ = (call);                                                                 \
        if (r_ != VK_SUCCESS) {                                                               \
            fprintf(stderr, "%s:%d: %s returned %d\n", __FILE__, __LINE__, #call, int(r_)); \
            exit(1);                                                                          \
        }                                                                                     \
    } while (0)

constexpr uint32_t kEyeW = 64, kEyeH = 48, kW = kEyeW * 2, kH = kEyeH;

s2q::BridgeServer g_server;
std::string g_log;  // the layer's log file

// Where S2Q_CAPTURE_DUMP writes the headset's frame: frames/ next to the log.
std::string DumpPath() { return g_log.substr(0, g_log.rfind('/')) + "/frames/headset.ppm"; }

std::string ReadFile(const std::string &path) {
    std::string out;
    if (FILE *f = fopen(path.c_str(), "r")) {
        char buf[4096];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
        fclose(f);
    }
    return out;
}

s2q_pose Pose(float angle, float y) {
    s2q_pose p{};
    p.orientation[1] = std::sin(angle / 2);
    p.orientation[3] = std::cos(angle / 2);
    p.position[1] = y;
    p.flags = S2Q_POSE_ORIENTATION_VALID | S2Q_POSE_POSITION_VALID | S2Q_POSE_ORIENTATION_TRACKED |
              S2Q_POSE_POSITION_TRACKED;
    return p;
}

void Publish(const s2q_pose &head, int64_t t) {
    s2q_tracking tr{};
    tr.sample_time_ns = s2q::NowNs();
    tr.pose_time_ns = t;
    tr.head = head;
    tr.user_present = 1;
    g_server.PublishTracking(tr);
}

// Waits for the next frame from the layer; -1 on timeout.
int NextFrame(int timeout_ms) {
    auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < end) {
        int slot = g_server.AcquireLatestFrame();
        if (slot >= 0) return slot;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return -1;
}

// The test image: R = x, G = y, B = tag.
void Pattern(uint32_t x, uint32_t y, uint8_t tag, uint8_t rgba[4]) {
    rgba[0] = static_cast<uint8_t>(x * 255 / (kW - 1));
    rgba[1] = static_cast<uint8_t>(y * 255 / (kH - 1));
    rgba[2] = tag;
    rgba[3] = 255;
}

// Checks a received frame against Pattern(tag) and the expected pose.
void CheckFrame(int slot, uint8_t tag, const s2q_pose &pose, int64_t pose_time, uint64_t index) {
    const s2q_frame_slot *meta = g_server.FrameSlot(slot);
    const uint8_t *data = g_server.FrameData(slot);
    CHECK(meta->width == kW && meta->height == kH);
    CHECK(meta->frame_index == index);
    CHECK(meta->pose_time_ns == pose_time);
    CHECK(std::memcmp(meta->head.orientation, pose.orientation, sizeof(pose.orientation)) == 0);
    CHECK(std::memcmp(meta->head.position, pose.position, sizeof(pose.position)) == 0);
    int bad = 0;
    for (uint32_t y = 0; y < kH; y++) {
        for (uint32_t x = 0; x < kW; x++) {
            uint8_t want[4];
            Pattern(x, y, tag, want);
            const uint8_t *got = data + y * meta->stride + x * 4;
            if (std::memcmp(got, want, 4) != 0) {
                if (bad++ < 3)
                    fprintf(stderr, "pixel %u,%u: got %u %u %u %u, want %u %u %u %u\n", x, y, got[0], got[1], got[2],
                            got[3], want[0], want[1], want[2], want[3]);
            }
        }
    }
    CHECK(bad == 0);
}

template <typename T>
T Proc(VkInstance instance, const char *name) {
    auto f = reinterpret_cast<T>(vkGetInstanceProcAddr(instance, name));
    if (!f) {
        fprintf(stderr, "missing %s\n", name);
        exit(1);
    }
    return f;
}

template <typename T>
T DProc(VkDevice device, const char *name) {
    auto f = reinterpret_cast<T>(vkGetDeviceProcAddr(device, name));
    if (!f) {
        fprintf(stderr, "missing %s\n", name);
        exit(1);
    }
    return f;
}

VkInstance MakeInstance(std::vector<const char *> exts) {
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "s2q-capture-test";
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ci.pApplicationInfo = &app;
    ci.enabledExtensionCount = static_cast<uint32_t>(exts.size());
    ci.ppEnabledExtensionNames = exts.data();
    VkInstance instance;
    VK(vkCreateInstance(&ci, nullptr, &instance));
    return instance;
}

VkPhysicalDevice FirstDevice(VkInstance instance) {
    uint32_t n = 1;
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    VkResult r = vkEnumeratePhysicalDevices(instance, &n, &pd);
    if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || !pd) {
        fprintf(stderr, "no Vulkan device (is lavapipe installed?)\n");
        exit(1);
    }
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(pd, &props);
    printf("device: %s\n", props.deviceName);
    return pd;
}

// A device, its queue and what's needed to draw the test pattern.
struct Gpu {
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkBuffer upload = VK_NULL_HANDLE;
    VkDeviceMemory upload_mem = VK_NULL_HANDLE;
    uint8_t *upload_ptr = nullptr;
    VkSemaphore acquired = VK_NULL_HANDLE, rendered = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;

    // `features` and `queue_next` go into the device's and the queue's pNext.
    void Init(VkPhysicalDevice phys, std::vector<const char *> exts, const void *features = nullptr,
              const void *queue_next = nullptr) {
        pd = phys;
        float prio = 1.0f;
        VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, queue_next};
        qi.queueFamilyIndex = 0;
        qi.queueCount = 1;
        qi.pQueuePriorities = &prio;
        VkDeviceCreateInfo ci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, features};
        ci.queueCreateInfoCount = 1;
        ci.pQueueCreateInfos = &qi;
        ci.enabledExtensionCount = static_cast<uint32_t>(exts.size());
        ci.ppEnabledExtensionNames = exts.data();
        VK(vkCreateDevice(pd, &ci, nullptr, &device));
        vkGetDeviceQueue(device, 0, 0, &queue);
        VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        VK(vkCreateCommandPool(device, &pi, nullptr, &pool));
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        VK(vkAllocateCommandBuffers(device, &ai, &cmd));
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = 256 * 256 * 4;
        bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        VK(vkCreateBuffer(device, &bi, nullptr, &upload));
        VkMemoryRequirements req;
        vkGetBufferMemoryRequirements(device, upload, &req);
        VkPhysicalDeviceMemoryProperties mem;
        vkGetPhysicalDeviceMemoryProperties(pd, &mem);
        VkMemoryAllocateInfo mi{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mi.allocationSize = req.size;
        for (uint32_t i = 0; i < mem.memoryTypeCount; i++) {
            const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
            if ((req.memoryTypeBits & (1u << i)) && (mem.memoryTypes[i].propertyFlags & want) == want) {
                mi.memoryTypeIndex = i;
                break;
            }
        }
        VK(vkAllocateMemory(device, &mi, nullptr, &upload_mem));
        VK(vkBindBufferMemory(device, upload, upload_mem, 0));
        VK(vkMapMemory(device, upload_mem, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void **>(&upload_ptr)));
        VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VK(vkCreateSemaphore(device, &si, nullptr, &acquired));
        VK(vkCreateSemaphore(device, &si, nullptr, &rendered));
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VK(vkCreateFence(device, &fi, nullptr, &fence));
    }

    void Destroy() {
        vkDeviceWaitIdle(device);
        vkDestroyFence(device, fence, nullptr);
        vkDestroySemaphore(device, acquired, nullptr);
        vkDestroySemaphore(device, rendered, nullptr);
        vkDestroyBuffer(device, upload, nullptr);
        vkFreeMemory(device, upload_mem, nullptr);
        vkDestroyCommandPool(device, pool, nullptr);
        vkDestroyDevice(device, nullptr);
    }

    // Acquires an image of `swapchain`, fills it with Pattern(tag) and
    // presents it. `bgra` says how the swapchain stores its channels;
    // `present_next` goes into the present's pNext, and the time the acquire
    // took is added to `*acquiring`.
    void DrawAndPresent(VkSwapchainKHR swapchain, const std::vector<VkImage> &images, uint32_t w, uint32_t h,
                        bool bgra, uint8_t tag, const void *present_next = nullptr, int64_t *acquiring = nullptr) {
        uint32_t index = 0;
        const int64_t start = s2q::NowNs();
        VK(vkAcquireNextImageKHR(device, swapchain, UINT64_MAX, acquired, VK_NULL_HANDLE, &index));
        if (acquiring) *acquiring += s2q::NowNs() - start;
        for (uint32_t y = 0; y < h; y++) {
            for (uint32_t x = 0; x < w; x++) {
                uint8_t px[4];
                Pattern(x, y, tag, px);
                uint8_t *o = upload_ptr + (y * w + x) * 4;
                o[0] = bgra ? px[2] : px[0];
                o[1] = px[1];
                o[2] = bgra ? px[0] : px[2];
                o[3] = px[3];
            }
        }
        vkResetCommandBuffer(cmd, 0);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        VK(vkBeginCommandBuffer(cmd, &bi));
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = images[index];
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                             nullptr, 1, &b);
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {w, h, 1};
        vkCmdCopyBufferToImage(cmd, upload, images[index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = 0;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr,
                             0, nullptr, 1, &b);
        VK(vkEndCommandBuffer(cmd));
        VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &acquired;
        si.pWaitDstStageMask = &stage;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &rendered;
        VK(vkResetFences(device, 1, &fence));
        VK(vkQueueSubmit(queue, 1, &si, fence));
        VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, present_next};
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &rendered;
        pi.swapchainCount = 1;
        pi.pSwapchains = &swapchain;
        pi.pImageIndices = &index;
        VkResult result = VK_ERROR_UNKNOWN;
        pi.pResults = &result;
        VkResult r = vkQueuePresentKHR(queue, &pi);
        CHECK(r == VK_SUCCESS);
        CHECK(result == VK_SUCCESS);
        VK(vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX));
    }
};

VkSwapchainKHR MakeSwapchain(VkDevice device, VkSurfaceKHR surface, VkFormat format, uint32_t w, uint32_t h,
                             std::vector<VkImage> *images, VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR,
                             const void *next = nullptr) {
    VkSwapchainCreateInfoKHR ci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, next};
    ci.surface = surface;
    ci.minImageCount = 2;
    ci.imageFormat = format;
    ci.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    ci.imageExtent = {w, h};
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    ci.presentMode = mode;
    ci.clipped = VK_TRUE;
    VkSwapchainKHR swapchain;
    VK(vkCreateSwapchainKHR(device, &ci, nullptr, &swapchain));
    uint32_t n = 0;
    VK(vkGetSwapchainImagesKHR(device, swapchain, &n, nullptr));
    images->resize(n);
    VK(vkGetSwapchainImagesKHR(device, swapchain, &n, images->data()));
    return swapchain;
}

bool HasLayer() {
    uint32_t n = 0;
    vkEnumerateInstanceLayerProperties(&n, nullptr);
    std::vector<VkLayerProperties> layers(n);
    vkEnumerateInstanceLayerProperties(&n, layers.data());
    for (auto &l : layers)
        if (!strcmp(l.layerName, "VK_LAYER_S2Q_capture")) return true;
    return false;
}

// ------------------------------------------------------------- direct mode

void TestDirectMode() {
    printf("== direct mode\n");
    VkInstance instance = MakeInstance({VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_DISPLAY_EXTENSION_NAME,
                                        VK_KHR_GET_DISPLAY_PROPERTIES_2_EXTENSION_NAME,
                                        VK_EXT_DIRECT_MODE_DISPLAY_EXTENSION_NAME,
                                        VK_EXT_ACQUIRE_DRM_DISPLAY_EXTENSION_NAME,
                                        VK_EXT_DISPLAY_SURFACE_COUNTER_EXTENSION_NAME});
    VkPhysicalDevice pd = FirstDevice(instance);

    // Finding the headset.
    auto getDisplays = Proc<PFN_vkGetPhysicalDeviceDisplayPropertiesKHR>(instance, "vkGetPhysicalDeviceDisplayPropertiesKHR");
    uint32_t n = 0;
    VK(getDisplays(pd, &n, nullptr));
    CHECK(n == 1);
    VkDisplayPropertiesKHR dp{};
    n = 1;
    VK(getDisplays(pd, &n, &dp));
    printf("display: %s %ux%u\n", dp.displayName, dp.physicalResolution.width, dp.physicalResolution.height);
    CHECK(dp.displayName && strstr(dp.displayName, "Steam2Quest"));
    CHECK(dp.physicalResolution.width == kW && dp.physicalResolution.height == kH);
    const VkDisplayKHR display = dp.display;

    auto getDisplays2 = Proc<PFN_vkGetPhysicalDeviceDisplayProperties2KHR>(instance, "vkGetPhysicalDeviceDisplayProperties2KHR");
    VkDisplayProperties2KHR dp2{VK_STRUCTURE_TYPE_DISPLAY_PROPERTIES_2_KHR};
    n = 1;
    VK(getDisplays2(pd, &n, &dp2));
    CHECK(n == 1 && dp2.displayProperties.display == display);

    auto getDrmDisplay = Proc<PFN_vkGetDrmDisplayEXT>(instance, "vkGetDrmDisplayEXT");
    auto acquireDrm = Proc<PFN_vkAcquireDrmDisplayEXT>(instance, "vkAcquireDrmDisplayEXT");
    VkDisplayKHR drm = VK_NULL_HANDLE;
    VK(getDrmDisplay(pd, -1, 42, &drm));
    CHECK(drm == display);
    VK(acquireDrm(pd, -1, display));

    auto getModes = Proc<PFN_vkGetDisplayModePropertiesKHR>(instance, "vkGetDisplayModePropertiesKHR");
    VkDisplayModePropertiesKHR mode{};
    n = 1;
    VK(getModes(pd, display, &n, &mode));
    CHECK(n == 1);
    CHECK(mode.parameters.refreshRate == 90000);
    CHECK(mode.parameters.visibleRegion.width == kW && mode.parameters.visibleRegion.height == kH);

    auto getPlanes = Proc<PFN_vkGetPhysicalDeviceDisplayPlanePropertiesKHR>(instance, "vkGetPhysicalDeviceDisplayPlanePropertiesKHR");
    VkDisplayPlanePropertiesKHR plane{};
    n = 1;
    VK(getPlanes(pd, &n, &plane));
    CHECK(n == 1 && plane.currentDisplay == display);
    auto planeDisplays = Proc<PFN_vkGetDisplayPlaneSupportedDisplaysKHR>(instance, "vkGetDisplayPlaneSupportedDisplaysKHR");
    VkDisplayKHR supported = VK_NULL_HANDLE;
    n = 1;
    VK(planeDisplays(pd, 0, &n, &supported));
    CHECK(n == 1 && supported == display);
    auto planeCaps = Proc<PFN_vkGetDisplayPlaneCapabilitiesKHR>(instance, "vkGetDisplayPlaneCapabilitiesKHR");
    VkDisplayPlaneCapabilitiesKHR caps{};
    VK(planeCaps(pd, mode.displayMode, 0, &caps));
    CHECK(caps.maxDstExtent.width == kW && caps.maxDstExtent.height == kH);

    auto createSurface = Proc<PFN_vkCreateDisplayPlaneSurfaceKHR>(instance, "vkCreateDisplayPlaneSurfaceKHR");
    VkDisplaySurfaceCreateInfoKHR si{VK_STRUCTURE_TYPE_DISPLAY_SURFACE_CREATE_INFO_KHR};
    si.displayMode = mode.displayMode;
    si.planeIndex = 0;
    si.transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    si.alphaMode = VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR;
    si.imageExtent = {kW, kH};
    VkSurfaceKHR surface;
    VK(createSurface(instance, &si, nullptr, &surface));

    VkBool32 ok = VK_FALSE;
    VK(vkGetPhysicalDeviceSurfaceSupportKHR(pd, 0, surface, &ok));
    CHECK(ok);
    VkSurfaceCapabilitiesKHR sc{};
    VK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd, surface, &sc));
    CHECK(sc.currentExtent.width == kW && sc.currentExtent.height == kH);
    auto caps2 = Proc<PFN_vkGetPhysicalDeviceSurfaceCapabilities2EXT>(instance, "vkGetPhysicalDeviceSurfaceCapabilities2EXT");
    VkSurfaceCapabilities2EXT sc2{VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_EXT};
    VK(caps2(pd, surface, &sc2));
    CHECK(sc2.supportedSurfaceCounters & VK_SURFACE_COUNTER_VBLANK_BIT_EXT);
    uint32_t nf = 0;
    VK(vkGetPhysicalDeviceSurfaceFormatsKHR(pd, surface, &nf, nullptr));
    std::vector<VkSurfaceFormatKHR> formats(nf);
    VK(vkGetPhysicalDeviceSurfaceFormatsKHR(pd, surface, &nf, formats.data()));
    bool has_bgra = false;
    for (auto &f : formats) has_bgra |= f.format == VK_FORMAT_B8G8R8A8_UNORM;
    CHECK(has_bgra);

    // The layer offers VK_EXT_display_control even though lavapipe doesn't.
    uint32_t ne = 0;
    VK(vkEnumerateDeviceExtensionProperties(pd, nullptr, &ne, nullptr));
    std::vector<VkExtensionProperties> dev_exts(ne);
    VK(vkEnumerateDeviceExtensionProperties(pd, nullptr, &ne, dev_exts.data()));
    bool has_control = false;
    for (auto &e : dev_exts) has_control |= !strcmp(e.extensionName, VK_EXT_DISPLAY_CONTROL_EXTENSION_NAME);
    CHECK(has_control);

    Gpu gpu;
    gpu.Init(pd, {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_EXT_DISPLAY_CONTROL_EXTENSION_NAME});
    // A core 1.1 query that takes the surface: answered by the layer, never
    // passed to the driver with a handle it doesn't know.
    VkDeviceGroupPresentModeFlagsKHR group_modes = 0;
    VK(vkGetDeviceGroupSurfacePresentModesKHR(gpu.device, surface, &group_modes));
    CHECK(group_modes & VK_DEVICE_GROUP_PRESENT_MODE_LOCAL_BIT_KHR);
    std::vector<VkImage> images;
    VkSwapchainKHR swapchain = MakeSwapchain(gpu.device, surface, VK_FORMAT_B8G8R8A8_UNORM, kW, kH, &images);
    CHECK(images.size() >= 2);

    // Frames: each carries the pose published before its image was acquired.
    for (uint8_t k = 1; k <= 3; k++) {
        const s2q_pose pose = Pose(0.3f * k, 1.5f + 0.01f * k);
        const int64_t t = s2q::NowNs() + 11000000;
        Publish(pose, t);
        gpu.DrawAndPresent(swapchain, images, kW, kH, true, static_cast<uint8_t>(40 * k));
        Publish(Pose(-1.0f, 0.0f), t + 5000000);  // later poses must not leak into the frame
        int slot = NextFrame(3000);
        CHECK(slot >= 0);
        if (slot < 0) break;
        CheckFrame(slot, static_cast<uint8_t>(40 * k), pose, t, k);
        g_server.ReleaseFrame(slot);
    }

    // vblank events.
    auto registerDisplayEvent = DProc<PFN_vkRegisterDisplayEventEXT>(gpu.device, "vkRegisterDisplayEventEXT");
    auto counter = DProc<PFN_vkGetSwapchainCounterEXT>(gpu.device, "vkGetSwapchainCounterEXT");
    auto power = DProc<PFN_vkDisplayPowerControlEXT>(gpu.device, "vkDisplayPowerControlEXT");
    VkDisplayPowerInfoEXT pw{VK_STRUCTURE_TYPE_DISPLAY_POWER_INFO_EXT};
    pw.powerState = VK_DISPLAY_POWER_STATE_ON_EXT;
    VK(power(gpu.device, display, &pw));
    uint64_t c0 = 0, c1 = 0;
    VK(counter(gpu.device, swapchain, VK_SURFACE_COUNTER_VBLANK_BIT_EXT, &c0));
    for (int i = 0; i < 5; i++) {
        VkDisplayEventInfoEXT ei{VK_STRUCTURE_TYPE_DISPLAY_EVENT_INFO_EXT};
        ei.displayEvent = VK_DISPLAY_EVENT_TYPE_FIRST_PIXEL_OUT_EXT;
        VkFence vblank;
        VK(registerDisplayEvent(gpu.device, display, &ei, nullptr, &vblank));
        const int64_t start = s2q::NowNs();
        VK(vkWaitForFences(gpu.device, 1, &vblank, VK_TRUE, 1000000000ull));
        const int64_t waited = s2q::NowNs() - start;
        CHECK(vkGetFenceStatus(gpu.device, vblank) == VK_SUCCESS);
        CHECK(waited <= 13000000);  // at most one 90 Hz period, plus slack
        vkDestroyFence(gpu.device, vblank, nullptr);
    }
    VK(counter(gpu.device, swapchain, VK_SURFACE_COUNTER_VBLANK_BIT_EXT, &c1));
    printf("vblank counter: %llu -> %llu\n", static_cast<unsigned long long>(c0), static_cast<unsigned long long>(c1));
    CHECK(c1 >= c0 + 3);
    // A real fence still works alongside.
    VK(vkResetFences(gpu.device, 1, &gpu.fence));
    VK(vkQueueSubmit(gpu.queue, 0, nullptr, gpu.fence));
    VK(vkWaitForFences(gpu.device, 1, &gpu.fence, VK_TRUE, 1000000000ull));

    vkDestroySwapchainKHR(gpu.device, swapchain, nullptr);
    gpu.Destroy();
    vkDestroySurfaceKHR(instance, surface, nullptr);
    vkDestroyInstance(instance, nullptr);
}

// ---------------------------------------------------------------- presents

// A surface on the headset's display, found the short way.
VkSurfaceKHR HeadsetSurface(VkInstance instance, VkPhysicalDevice pd) {
    auto getDisplays = Proc<PFN_vkGetPhysicalDeviceDisplayPropertiesKHR>(instance, "vkGetPhysicalDeviceDisplayPropertiesKHR");
    VkDisplayPropertiesKHR dp{};
    uint32_t n = 1;
    VK(getDisplays(pd, &n, &dp));
    auto getModes = Proc<PFN_vkGetDisplayModePropertiesKHR>(instance, "vkGetDisplayModePropertiesKHR");
    VkDisplayModePropertiesKHR mode{};
    n = 1;
    VK(getModes(pd, dp.display, &n, &mode));
    auto createSurface = Proc<PFN_vkCreateDisplayPlaneSurfaceKHR>(instance, "vkCreateDisplayPlaneSurfaceKHR");
    VkDisplaySurfaceCreateInfoKHR si{VK_STRUCTURE_TYPE_DISPLAY_SURFACE_CREATE_INFO_KHR};
    si.displayMode = mode.displayMode;
    si.transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    si.alphaMode = VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR;
    si.imageExtent = {kW, kH};
    VkSurfaceKHR surface;
    VK(createSurface(instance, &si, nullptr, &surface));
    return surface;
}

// The headset swapchain's presentation engine, through the swapchain
// extensions lavapipe has (VK_EXT_swapchain_maintenance1, VK_EXT_hdr_metadata).
void TestPresents() {
    printf("== headset presents\n");
    VkInstance instance = MakeInstance({VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_DISPLAY_EXTENSION_NAME,
                                        VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME,
                                        VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME});
    VkPhysicalDevice pd = FirstDevice(instance);
    VkSurfaceKHR surface = HeadsetSurface(instance, pd);

    // FIFO can be switched to any of the surface's modes at a present.
    auto caps2 = Proc<PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR>(instance, "vkGetPhysicalDeviceSurfaceCapabilities2KHR");
    VkSurfacePresentModeEXT asked{VK_STRUCTURE_TYPE_SURFACE_PRESENT_MODE_EXT};
    asked.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    VkPhysicalDeviceSurfaceInfo2KHR si{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR, &asked};
    si.surface = surface;
    VkSurfacePresentModeCompatibilityEXT compat{VK_STRUCTURE_TYPE_SURFACE_PRESENT_MODE_COMPATIBILITY_EXT};
    VkSurfaceCapabilities2KHR caps{VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR, &compat};
    VK(caps2(pd, &si, &caps));
    CHECK(caps.surfaceCapabilities.currentExtent.width == kW && caps.surfaceCapabilities.currentExtent.height == kH);
    CHECK(compat.presentModeCount == 3);
    VkPresentModeKHR compatible[3]{};
    compat.presentModeCount = 3;
    compat.pPresentModes = compatible;
    VK(caps2(pd, &si, &caps));
    bool immediate_ok = false;
    for (VkPresentModeKHR m : compatible) immediate_ok |= m == VK_PRESENT_MODE_IMMEDIATE_KHR;
    CHECK(immediate_ok);

    // A realtime queue, which lavapipe grants.
    VkDeviceQueueGlobalPriorityCreateInfoKHR priority{VK_STRUCTURE_TYPE_DEVICE_QUEUE_GLOBAL_PRIORITY_CREATE_INFO_KHR};
    priority.globalPriority = VK_QUEUE_GLOBAL_PRIORITY_REALTIME_KHR;
    VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT m1{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT};
    m1.swapchainMaintenance1 = VK_TRUE;
    Gpu gpu;
    gpu.Init(pd,
             {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME,
              VK_EXT_HDR_METADATA_EXTENSION_NAME, VK_KHR_GLOBAL_PRIORITY_EXTENSION_NAME},
             &m1, &priority);

    const VkPresentModeKHR modes[] = {VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR};
    VkSwapchainPresentModesCreateInfoEXT allowed{VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODES_CREATE_INFO_EXT};
    allowed.presentModeCount = 2;
    allowed.pPresentModes = modes;
    std::vector<VkImage> images;
    VkSwapchainKHR swapchain = MakeSwapchain(gpu.device, surface, VK_FORMAT_B8G8R8A8_UNORM, kW, kH, &images,
                                             VK_PRESENT_MODE_FIFO_KHR, &allowed);
    CHECK(images.size() == 3);

    // FIFO at 90 Hz: once the images are queued, each acquire waits for the
    // vblank that frees one, so 12 frames take at least 9 periods.
    constexpr int kFrames = 12;
    constexpr int64_t kPeriod = 11111111;
    int64_t acquiring = 0;
    int64_t start = s2q::NowNs();
    for (int k = 0; k < kFrames; k++) gpu.DrawAndPresent(swapchain, images, kW, kH, true, 1, nullptr, &acquiring);
    const int64_t fifo = s2q::NowNs() - start;
    printf("FIFO: %d frames in %.1f ms, %.1f ms of it in acquires\n", kFrames, fifo / 1e6, acquiring / 1e6);
    CHECK(fifo >= 8 * kPeriod);
    CHECK(acquiring >= 6 * kPeriod);

    // Immediate, switched to at each present: nothing waits (after the first
    // acquire, which may still wait for a FIFO image).
    VkPresentModeKHR now_mode = VK_PRESENT_MODE_IMMEDIATE_KHR;
    VkSwapchainPresentModeInfoEXT switch_mode{VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODE_INFO_EXT};
    switch_mode.swapchainCount = 1;
    switch_mode.pPresentModes = &now_mode;
    gpu.DrawAndPresent(swapchain, images, kW, kH, true, 2, &switch_mode);
    acquiring = 0;
    start = s2q::NowNs();
    for (int k = 0; k < kFrames; k++) gpu.DrawAndPresent(swapchain, images, kW, kH, true, 2, &switch_mode, &acquiring);
    printf("immediate: %d frames in %.1f ms, %.1f ms of it in acquires\n", kFrames, (s2q::NowNs() - start) / 1e6,
           acquiring / 1e6);
    CHECK(acquiring < 3 * kPeriod);

    // A present fence signals once the present's work is done.
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence present_fence;
    VK(vkCreateFence(gpu.device, &fi, nullptr, &present_fence));
    VkSwapchainPresentFenceInfoEXT pf{VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_EXT, &switch_mode};
    pf.swapchainCount = 1;
    pf.pFences = &present_fence;
    gpu.DrawAndPresent(swapchain, images, kW, kH, true, 3, &pf);
    CHECK(vkWaitForFences(gpu.device, 1, &present_fence, VK_TRUE, 1000000000ull) == VK_SUCCESS);

    // Acquired images given back unpresented can be acquired again. (The one
    // on the screen can't, until another present replaces it.)
    auto release = DProc<PFN_vkReleaseSwapchainImagesEXT>(gpu.device, "vkReleaseSwapchainImagesEXT");
    VkFence acquire_fence;
    VK(vkCreateFence(gpu.device, &fi, nullptr, &acquire_fence));
    std::vector<uint32_t> held;
    for (size_t k = 0; k <= images.size(); k++) {
        uint32_t index = 0;
        VK(vkResetFences(gpu.device, 1, &acquire_fence));
        const VkResult r = vkAcquireNextImageKHR(gpu.device, swapchain, 0, VK_NULL_HANDLE, acquire_fence, &index);
        if (r != VK_SUCCESS) {
            CHECK(r == VK_NOT_READY);
            break;
        }
        VK(vkWaitForFences(gpu.device, 1, &acquire_fence, VK_TRUE, 1000000000ull));
        held.push_back(index);
    }
    CHECK(held.size() == images.size() - 1);
    VkReleaseSwapchainImagesInfoEXT ri{VK_STRUCTURE_TYPE_RELEASE_SWAPCHAIN_IMAGES_INFO_EXT};
    ri.swapchain = swapchain;
    ri.imageIndexCount = static_cast<uint32_t>(held.size());
    ri.pImageIndices = held.data();
    VK(release(gpu.device, &ri));
    uint32_t again = 0;
    VK(vkResetFences(gpu.device, 1, &acquire_fence));
    CHECK(vkAcquireNextImageKHR(gpu.device, swapchain, 0, VK_NULL_HANDLE, acquire_fence, &again) == VK_SUCCESS);
    VK(vkWaitForFences(gpu.device, 1, &acquire_fence, VK_TRUE, 1000000000ull));
    ri.imageIndexCount = 1;
    ri.pImageIndices = &again;
    VK(release(gpu.device, &ri));

    // HDR metadata for the headset never reaches the driver, which doesn't
    // know its swapchain.
    auto hdr = DProc<PFN_vkSetHdrMetadataEXT>(gpu.device, "vkSetHdrMetadataEXT");
    VkHdrMetadataEXT md{VK_STRUCTURE_TYPE_HDR_METADATA_EXT};
    md.maxLuminance = 200.0f;
    hdr(gpu.device, 1, &swapchain, &md);

    // Two seconds after its first present, the swapchain's statistics are in
    // the log: frames sent, and a look at the picture (every pixel of
    // Pattern(200) has blue 200).
    now_mode = VK_PRESENT_MODE_FIFO_KHR;
    const int64_t stats_from = s2q::NowNs();
    while (s2q::NowNs() - stats_from < 2200000000LL &&
           ReadFile(g_log).find("headset frames: ") == std::string::npos) {
        gpu.DrawAndPresent(swapchain, images, kW, kH, true, 200, &switch_mode);
        for (int s; (s = g_server.AcquireLatestFrame()) >= 0;) g_server.ReleaseFrame(s);
    }
    const std::string log = ReadFile(g_log);
    const size_t at = log.find("headset frames: ");
    CHECK(at != std::string::npos);
    if (at != std::string::npos) {
        const std::string line = log.substr(at, log.find('\n', at) - at);
        printf("stats: %s\n", line.c_str());
        unsigned sent = 0, r = 0, g = 0, b = 0;
        CHECK(sscanf(line.c_str(), "headset frames: %u sent", &sent) == 1 && sent > 0);
        CHECK(line.find("a present took ") != std::string::npos);
        const size_t pic = line.find("picture: 100% not black, mean RGB ");
        CHECK(pic != std::string::npos);
        if (pic != std::string::npos)
            CHECK(sscanf(line.c_str() + pic, "picture: 100%% not black, mean RGB %u %u %u", &r, &g, &b) == 3 &&
                  b == 200);
    }
    // With it, S2Q_CAPTURE_DUMP wrote the frame next to the log: Pattern(200),
    // without alpha.
    CHECK(log.find("capture: frame written to " + DumpPath() + " (128x48, from a UNORM swapchain, in ") !=
          std::string::npos);
    const std::string ppm = ReadFile(DumpPath());
    const std::string header = "P6\n" + std::to_string(kW) + " " + std::to_string(kH) + "\n255\n";
    CHECK(ppm.size() == header.size() + kW * kH * 3 && ppm.compare(0, header.size(), header) == 0);
    if (ppm.size() == header.size() + kW * kH * 3) {
        int bad = 0;
        for (uint32_t y = 0; y < kH; y++)
            for (uint32_t x = 0; x < kW; x++) {
                uint8_t want[4];
                Pattern(x, y, 200, want);
                if (std::memcmp(ppm.data() + header.size() + (y * kW + x) * 3, want, 3) != 0) bad++;
            }
        CHECK(bad == 0);
    }

    vkDestroyFence(gpu.device, acquire_fence, nullptr);
    vkDestroyFence(gpu.device, present_fence, nullptr);
    vkDestroySwapchainKHR(gpu.device, swapchain, nullptr);
    gpu.Destroy();
    vkDestroySurfaceKHR(instance, surface, nullptr);
    vkDestroyInstance(instance, nullptr);
}

// ------------------------------------------------------------- window mode

void TestWindowMode() {
    printf("== window mode\n");
    VkInstance instance = MakeInstance({VK_KHR_SURFACE_EXTENSION_NAME, VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME});
    VkPhysicalDevice pd = FirstDevice(instance);
    auto createHeadless = Proc<PFN_vkCreateHeadlessSurfaceEXT>(instance, "vkCreateHeadlessSurfaceEXT");
    VkHeadlessSurfaceCreateInfoEXT hi{VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT};
    VkSurfaceKHR surface;
    VK(createHeadless(instance, &hi, nullptr, &surface));
    Gpu gpu;
    gpu.Init(pd, {VK_KHR_SWAPCHAIN_EXTENSION_NAME});

    // Drain anything left over.
    for (int s; (s = g_server.AcquireLatestFrame()) >= 0;) g_server.ReleaseFrame(s);

    // A window the size of the headset: captured.
    std::vector<VkImage> images;
    VkSwapchainKHR swapchain = MakeSwapchain(gpu.device, surface, VK_FORMAT_R8G8B8A8_UNORM, kW, kH, &images);
    const s2q_pose pose = Pose(0.7f, 1.6f);
    const int64_t t = s2q::NowNs() + 7000000;
    Publish(pose, t);
    gpu.DrawAndPresent(swapchain, images, kW, kH, false, 99);
    int slot = NextFrame(3000);
    CHECK(slot >= 0);
    if (slot >= 0) {
        const uint64_t index = g_server.FrameSlot(slot)->frame_index;
        CheckFrame(slot, 99, pose, t, index);
        g_server.ReleaseFrame(slot);
    }
    vkDestroySwapchainKHR(gpu.device, swapchain, nullptr);

    // Any other size (a desktop mirror window): left alone.
    swapchain = MakeSwapchain(gpu.device, surface, VK_FORMAT_R8G8B8A8_UNORM, 96, 96, &images);
    gpu.DrawAndPresent(swapchain, images, 96, 96, false, 7);
    CHECK(NextFrame(300) < 0);
    vkDestroySwapchainKHR(gpu.device, swapchain, nullptr);

    gpu.Destroy();
    vkDestroySurfaceKHR(instance, surface, nullptr);
    vkDestroyInstance(instance, nullptr);
}

// -------------------------------------------------- the stand-in display

// With libs2q_drm.so preloaded (the capture_layer_stand_in test): the layer
// reports the stand-in's DRM nodes, which match /dev/dri/card0's.
void TestStandIn() {
    using Fn = int (*)(unsigned *, unsigned *, unsigned *);
    auto stand_in = reinterpret_cast<Fn>(dlsym(RTLD_DEFAULT, "s2q_drm_stand_in"));
    if (!stand_in || stand_in(nullptr, nullptr, nullptr) != 1) {
        printf("== stand-in display: not loaded here (capture_layer_stand_in tests it)\n");
        return;
    }
    printf("== stand-in display\n");
    VkInstance instance = MakeInstance({VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_DISPLAY_EXTENSION_NAME,
                                        VK_EXT_ACQUIRE_DRM_DISPLAY_EXTENSION_NAME,
                                        VK_EXT_DIRECT_MODE_DISPLAY_EXTENSION_NAME});
    VkPhysicalDevice pd = FirstDevice(instance);
    uint32_t n = 0;
    VK(vkEnumerateDeviceExtensionProperties(pd, nullptr, &n, nullptr));
    std::vector<VkExtensionProperties> exts(n);
    VK(vkEnumerateDeviceExtensionProperties(pd, nullptr, &n, exts.data()));
    bool offered = false;
    for (auto &e : exts) offered |= !strcmp(e.extensionName, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME);
    CHECK(offered);

    VkPhysicalDeviceDrmPropertiesEXT drm{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT};
    VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &drm};
    vkGetPhysicalDeviceProperties2(pd, &props);
    printf("DRM nodes: primary %lld:%lld, render %lld:%lld\n", (long long)drm.primaryMajor,
           (long long)drm.primaryMinor, (long long)drm.renderMajor, (long long)drm.renderMinor);
    CHECK(drm.hasPrimary && drm.hasRender);
    const int fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    CHECK(fd >= 0);
    struct stat st {};
    CHECK(fd >= 0 && fstat(fd, &st) == 0 && S_ISCHR(st.st_mode));
    CHECK(st.st_rdev == makedev(drm.primaryMajor, drm.primaryMinor));
    CHECK(stat("/dev/dri/renderD128", &st) == 0 && st.st_rdev == makedev(drm.renderMajor, drm.renderMinor));

    // The compositor's path: its DRM descriptor and connector to a display.
    auto getDrmDisplay = Proc<PFN_vkGetDrmDisplayEXT>(instance, "vkGetDrmDisplayEXT");
    VkDisplayKHR display = VK_NULL_HANDLE;
    VK(getDrmDisplay(pd, fd, 31, &display));
    CHECK(display != VK_NULL_HANDLE);

    // Enabling the extension works whether or not the driver has it.
    Gpu gpu;
    gpu.Init(pd, {VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME});
    CHECK(gpu.device != VK_NULL_HANDLE);
    gpu.Destroy();
    if (fd >= 0) close(fd);
    vkDestroyInstance(instance, nullptr);
}

// ------------------------------------------------ sharing between processes

// What the driver answered, as the layer words it.
std::string Answer(bool exportable, bool importable, bool dedicated_only = false) {
    std::string out = exportable && importable ? "yes, exportable and importable"
                      : exportable             ? "exportable only"
                      : importable             ? "importable only"
                                               : "no";
    if ((exportable || importable) && dedicated_only) out += " (dedicated allocations only)";
    return out;
}

size_t Count(const std::string &text, const std::string &line) {
    size_t n = 0;
    for (size_t at = text.find(line); at != std::string::npos; at = text.find(line, at + 1)) n++;
    return n;
}

// The layer logs what is asked about, created, imported and exported to share
// with other processes, once per kind: here the driver's answers through it.
void TestSharing() {
    printf("== sharing between processes\n");
    VkInstance instance = MakeInstance({});
    VkPhysicalDevice pd = FirstDevice(instance);
    std::vector<std::string> want;
    const std::string me = "sharing: capture_test ";

    auto semaphores = Proc<PFN_vkGetPhysicalDeviceExternalSemaphoreProperties>(
        instance, "vkGetPhysicalDeviceExternalSemaphoreProperties");
    VkSemaphoreTypeCreateInfo timeline{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    timeline.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    struct {
        const char *kind;
        VkExternalSemaphoreHandleTypeFlagBits type;
        const char *type_name;
        const void *next;
    } sems[] = {{"binary", VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT, "opaque fd", nullptr},
                {"binary", VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT, "sync fd", nullptr},
                {"timeline", VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT, "opaque fd", &timeline}};
    for (auto &s : sems) {
        VkPhysicalDeviceExternalSemaphoreInfo info{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO, s.next};
        info.handleType = s.type;
        VkExternalSemaphoreProperties props{VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES};
        semaphores(pd, &info, &props);
        semaphores(pd, &info, &props);  // logged once
        const auto f = props.externalSemaphoreFeatures;
        want.push_back(me + "asks whether " + s.kind + " semaphores can be shared as " + s.type_name + ": " +
                       Answer(f & VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT,
                              f & VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT) +
                       "\n");
    }
    auto fences = Proc<PFN_vkGetPhysicalDeviceExternalFenceProperties>(instance, "vkGetPhysicalDeviceExternalFenceProperties");
    VkPhysicalDeviceExternalFenceInfo fi{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_FENCE_INFO};
    fi.handleType = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT;
    VkExternalFenceProperties fp{VK_STRUCTURE_TYPE_EXTERNAL_FENCE_PROPERTIES};
    fences(pd, &fi, &fp);
    want.push_back(me + "asks whether fences can be shared as sync fd: " +
                   Answer(fp.externalFenceFeatures & VK_EXTERNAL_FENCE_FEATURE_EXPORTABLE_BIT,
                          fp.externalFenceFeatures & VK_EXTERNAL_FENCE_FEATURE_IMPORTABLE_BIT) +
                   "\n");
    auto buffers = Proc<PFN_vkGetPhysicalDeviceExternalBufferProperties>(instance, "vkGetPhysicalDeviceExternalBufferProperties");
    VkPhysicalDeviceExternalBufferInfo bi{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO};
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkExternalBufferProperties bp{VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
    buffers(pd, &bi, &bp);
    const auto bf = bp.externalMemoryProperties.externalMemoryFeatures;
    want.push_back(me + "asks whether buffers can be shared as dma-buf: " +
                   Answer(bf & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT, bf & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT,
                          bf & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT) +
                   "\n");
    // An image to share, as a client's eye texture; and one not to share,
    // which isn't logged.
    VkPhysicalDeviceExternalImageFormatInfo ext_info{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO};
    ext_info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    VkPhysicalDeviceImageFormatInfo2 ii{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, &ext_info};
    ii.format = VK_FORMAT_R8G8B8A8_SRGB;
    ii.type = VK_IMAGE_TYPE_2D;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    VkExternalImageFormatProperties ep{VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
    VkImageFormatProperties2 ip{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, &ep};
    auto images = Proc<PFN_vkGetPhysicalDeviceImageFormatProperties2>(instance, "vkGetPhysicalDeviceImageFormatProperties2");
    VkResult ir = images(pd, &ii, &ip);
    const auto imf = ep.externalMemoryProperties.externalMemoryFeatures;
    want.push_back(me + "asks whether R8G8B8A8_SRGB optimal-tiling images can be shared as opaque fd: " +
                   (ir != VK_SUCCESS ? std::string("no (") + (ir == VK_ERROR_FORMAT_NOT_SUPPORTED ? "VK_ERROR_FORMAT_NOT_SUPPORTED" : "VK_ERROR") + ")"
                                     : Answer(imf & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT,
                                              imf & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT,
                                              imf & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT)) +
                   "\n");
    ii.pNext = nullptr;
    ii.format = VK_FORMAT_B8G8R8A8_UNORM;
    ip.pNext = nullptr;
    images(pd, &ii, &ip);

    // Memory exported as an opaque fd and imported again; a semaphore and a
    // fence to share, which a driver may refuse.
    uint32_t n = 0;
    VK(vkEnumerateDeviceExtensionProperties(pd, nullptr, &n, nullptr));
    std::vector<VkExtensionProperties> exts(n);
    VK(vkEnumerateDeviceExtensionProperties(pd, nullptr, &n, exts.data()));
    bool fd_memory = false;
    for (auto &e : exts) fd_memory |= !strcmp(e.extensionName, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
    Gpu gpu;
    gpu.Init(pd, fd_memory ? std::vector<const char *>{VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME}
                           : std::vector<const char *>{});
    if (fd_memory) {
        auto getFd = DProc<PFN_vkGetMemoryFdKHR>(gpu.device, "vkGetMemoryFdKHR");
        VkPhysicalDeviceMemoryProperties mem;
        vkGetPhysicalDeviceMemoryProperties(pd, &mem);
        VkExportMemoryAllocateInfo export_info{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
        export_info.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &export_info};
        ai.allocationSize = 2 << 20;
        ai.memoryTypeIndex = 0;
        VkDeviceMemory exported = VK_NULL_HANDLE, imported = VK_NULL_HANDLE;
        VK(vkAllocateMemory(gpu.device, &ai, nullptr, &exported));
        VK(vkAllocateMemory(gpu.device, &ai, nullptr, &imported));  // logged once
        vkFreeMemory(gpu.device, imported, nullptr);
        imported = VK_NULL_HANDLE;
        want.push_back(me + "allocates memory to share as opaque fd (2.0 MiB): ok\n");
        VkMemoryGetFdInfoKHR get{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
        get.memory = exported;
        get.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
        int fd = -1;
        VK(getFd(gpu.device, &get, &fd));
        want.push_back(me + "exports memory as opaque fd: ok\n");
        VkImportMemoryFdInfoKHR import_info{VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR};
        import_info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
        import_info.fd = fd;
        ai.pNext = &import_info;
        VK(vkAllocateMemory(gpu.device, &ai, nullptr, &imported));
        want.push_back(me + "imports memory as opaque fd (2.0 MiB): ok\n");
        vkFreeMemory(gpu.device, imported, nullptr);
        vkFreeMemory(gpu.device, exported, nullptr);
    } else {
        printf("the driver has no %s: memory isn't exported\n", VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
    }
    VkExportSemaphoreCreateInfo es{VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO, &timeline};
    es.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
    VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &es};
    VkSemaphore sem = VK_NULL_HANDLE;
    VkResult sr = vkCreateSemaphore(gpu.device, &sci, nullptr, &sem);
    printf("a timeline semaphore to share as an opaque fd: %d\n", int(sr));
    want.push_back(me + "creates a timeline semaphore to share as opaque fd: " +
                   (sr == VK_SUCCESS ? std::string("ok") : "failed: ") +
                   (sr == VK_SUCCESS                         ? ""
                    : sr == VK_ERROR_INVALID_EXTERNAL_HANDLE ? "VK_ERROR_INVALID_EXTERNAL_HANDLE (-1000072003)"
                                                             : "") +
                   (sr == VK_SUCCESS || sr == VK_ERROR_INVALID_EXTERNAL_HANDLE ? "\n" : ""));
    if (sr == VK_SUCCESS) vkDestroySemaphore(gpu.device, sem, nullptr);
    // A semaphore and fence not to share aren't logged.
    VkSemaphoreCreateInfo plain{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VK(vkCreateSemaphore(gpu.device, &plain, nullptr, &sem));
    vkDestroySemaphore(gpu.device, sem, nullptr);
    gpu.Destroy();
    vkDestroyInstance(instance, nullptr);

    const std::string log = ReadFile(g_log);
    for (auto &line : want) {
        const size_t times = Count(log, line);
        if (times != 1) fprintf(stderr, "logged %zu times, not once: %s", times, line.c_str());
        CHECK(times == 1);
    }
    CHECK(log.find("B8G8R8A8_UNORM optimal-tiling images") == std::string::npos);
}

// ---------------------------------------------------------------- inactive

void TestInactive() {
    printf("== inactive in other processes\n");
    setenv("S2Q_CAPTURE_PROCESS", "vrcompositor", 1);
    VkInstance instance = MakeInstance({VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_DISPLAY_EXTENSION_NAME});
    VkPhysicalDevice pd = FirstDevice(instance);
    auto getDisplays = Proc<PFN_vkGetPhysicalDeviceDisplayPropertiesKHR>(instance, "vkGetPhysicalDeviceDisplayPropertiesKHR");
    uint32_t n = 0;
    VkResult r = getDisplays(pd, &n, nullptr);
    std::vector<VkDisplayPropertiesKHR> props(n);
    if (n) r = getDisplays(pd, &n, props.data());
    bool ours = false;
    for (auto &p : props) ours |= p.displayName && strstr(p.displayName, "Steam2Quest");
    printf("displays without the layer: %u (result %d)\n", n, int(r));
    CHECK(!ours);
    vkDestroyInstance(instance, nullptr);
}

}  // namespace

int main() {
    char dir[] = "/tmp/s2q-capture-XXXXXX";
    if (!mkdtemp(dir)) return 1;
    const std::string sock = std::string(dir) + "/bridge.sock";
    std::string log = std::string(dir) + "/capture.log";
    g_log = log;

    s2q::ServerConfig cfg;
    cfg.socket_path = sock;
    cfg.display.eye_width = kEyeW;
    cfg.display.eye_height = kEyeH;
    cfg.display.refresh_hz = 90.0f;
    cfg.display.ipd_m = 0.063f;
    cfg.frame_slots = 3;
    std::string err;
    if (!g_server.Start(cfg, &err)) {
        fprintf(stderr, "bridge server: %s\n", err.c_str());
        return 1;
    }
    Publish(Pose(0, 1.6f), s2q::NowNs());

    setenv("S2Q_BRIDGE_SOCKET", sock.c_str(), 1);
    setenv("S2Q_CAPTURE_PROCESS", "*", 1);
    setenv("S2Q_CAPTURE_LOG", log.c_str(), 1);
    setenv("S2Q_CAPTURE_DUMP", "1", 1);
    if (!HasLayer()) {
        fprintf(stderr, "VK_LAYER_S2Q_capture is not installed (run this test through ctest)\n");
        return 1;
    }

    TestDirectMode();
    TestPresents();
    TestWindowMode();
    TestStandIn();
    TestSharing();
    TestInactive();

    g_server.Stop();
    printf("----- layer log -----\n");
    if (FILE *f = fopen(log.c_str(), "r")) {
        char line[512];
        while (fgets(line, sizeof line, f)) fputs(line, stdout);
        fclose(f);
    }
    unlink(log.c_str());
    unlink(DumpPath().c_str());
    unlink((std::string(dir) + "/frames/window.ppm").c_str());
    rmdir((std::string(dir) + "/frames").c_str());
    rmdir(dir);
    if (g_failures) {
        fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    printf("all capture layer checks passed\n");
    return 0;
}
