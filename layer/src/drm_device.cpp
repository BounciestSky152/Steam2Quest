// The stand-in display: a DRM/KMS device with one connected headset, emulated
// inside vrcompositor behind the /dev/dri/card0 that drm_hooks.c makes up.
//
// SteamVR's compositor drives a headset's display directly: it opens the DRM
// device (on the Frame, the SoC's display controller), finds the headset's
// connector and hands the device to Vulkan (VK_EXT_acquire_drm_display). The
// guest on a Quest has no DRM device it may use, so this one answers the
// mode-setting ioctls the way the kernel does, for one connected connector
// (EDID with the headset's identity, "non-desktop"), one encoder, one CRTC and
// one primary plane, sized like the capture layer's display. Vulkan's half is
// the capture layer's: vkGetDrmDisplayEXT accepts these descriptors.
//
// Each descriptor is one end of a socket pair; the device writes vblank and
// page-flip events into the other end, so poll() and read() on it behave as
// on a real DRM device. Vblanks follow the Quest's display (the bridge's
// refresh rate and its vsync phase).
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "drm_internal.h"

#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_mode.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "s2q/bridge.h"
#include "s2q/bridge_client.hpp"

namespace {

constexpr int64_t kSecond = 1000000000LL;

int64_t Now() { return s2q::NowNs(); }

void SleepUntil(int64_t t) {
    timespec ts{static_cast<time_t>(t / kSecond), static_cast<long>(t % kSecond)};
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {
    }
}

int64_t FloorDiv(int64_t a, int64_t b) {
    int64_t q = a / b;
    if ((a % b) != 0 && ((a < 0) != (b < 0))) q--;
    return q;
}

template <typename T>
T *Ptr(uint64_t p) {
    return reinterpret_cast<T *>(static_cast<uintptr_t>(p));
}

const char *Env(const char *name, const char *fallback) {
    const char *v = getenv(name);
    return v && *v ? v : fallback;
}

// ----------------------------------------------------------- the display

// What the Quest shows, as the capture layer reports it to SteamVR: both eyes
// side by side.
struct Display {
    uint32_t width = 3360, height = 1760;
    float refresh_hz = 90.0f;
};
constexpr uint32_t kWidthMm = 130, kHeightMm = 70;  // the layer's physicalDimensions

// Everything here may be used from drm_hooks.c's constructor, which runs
// before this file's dynamic initializers: globals are constant-initialized or
// made on first use (and never destroyed: threads may outlive exit()).
std::mutex g_bridge_lock;
s2q::BridgeClient &Bridge() {
    static s2q::BridgeClient *b = new s2q::BridgeClient;
    return *b;
}
bool g_bridge_tried = false;
int64_t g_bridge_attempt = 0;

// The display, and the Quest's latest vsync-aligned display time (0 if not
// known). Connects to the bridge at most once a second.
Display CurrentDisplay(int64_t *vsync = nullptr) {
    Display d;
    std::lock_guard<std::mutex> lock(g_bridge_lock);
    if (!Bridge().connected()) {
        const int64_t now = Now();
        if (!g_bridge_tried || now - g_bridge_attempt >= kSecond) {
            g_bridge_tried = true;
            g_bridge_attempt = now;
            std::string err;
            if (Bridge().Connect(s2q::DefaultSocketPath(), S2Q_ROLE_TOOL, &err, 250)) {
                s2q_drm_log("connected to the bridge at %s", s2q::DefaultSocketPath().c_str());
            } else {
                static bool logged = false;
                if (!logged)
                    s2q_drm_log("bridge not available (%s); the display is %ux%u at %.0f Hz until it is", err.c_str(),
                                d.width, d.height, d.refresh_hz);
                logged = true;
            }
        }
    }
    if (Bridge().connected()) {
        s2q_display disp{};
        if (Bridge().ReadDisplay(&disp) && disp.eye_width && disp.eye_height) {
            d.width = disp.eye_width * 2;
            d.height = disp.eye_height;
            if (disp.refresh_hz > 1.0f) d.refresh_hz = disp.refresh_hz;
        }
        s2q_tracking t{};
        if (vsync && Bridge().ReadTracking(&t)) *vsync = t.pose_time_ns;
    }
    return d;
}

// A mode for the display, with reduced blanking.
drm_mode_modeinfo MakeMode(const Display &d) {
    drm_mode_modeinfo m{};
    m.hdisplay = static_cast<uint16_t>(d.width);
    m.hsync_start = static_cast<uint16_t>(d.width + 48);
    m.hsync_end = static_cast<uint16_t>(m.hsync_start + 32);
    m.htotal = static_cast<uint16_t>(m.hsync_end + 80);
    m.vdisplay = static_cast<uint16_t>(d.height);
    m.vsync_start = static_cast<uint16_t>(d.height + 3);
    m.vsync_end = static_cast<uint16_t>(m.vsync_start + 5);
    m.vtotal = static_cast<uint16_t>(m.vsync_end + std::max<uint32_t>(20, d.height / 40));
    m.clock = static_cast<uint32_t>(std::llround(double(m.htotal) * m.vtotal * d.refresh_hz / 1000.0));
    m.vrefresh = static_cast<uint32_t>(std::lround(d.refresh_hz));
    m.flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_NVSYNC;
    m.type = DRM_MODE_TYPE_PREFERRED | DRM_MODE_TYPE_DRIVER;
    snprintf(m.name, sizeof m.name, "%ux%u", d.width, d.height);
    return m;
}

bool SameTiming(const drm_mode_modeinfo &a, const drm_mode_modeinfo &b) {
    return a.clock == b.clock && a.hdisplay == b.hdisplay && a.hsync_start == b.hsync_start &&
           a.hsync_end == b.hsync_end && a.htotal == b.htotal && a.hskew == b.hskew && a.vdisplay == b.vdisplay &&
           a.vsync_start == b.vsync_start && a.vsync_end == b.vsync_end && a.vtotal == b.vtotal && a.vscan == b.vscan &&
           a.flags == b.flags;
}

void Descriptor(uint8_t *d, uint8_t tag, const char *text) {
    memset(d, 0, 18);
    d[3] = tag;
    if (!text) return;
    size_t n = std::min<size_t>(strlen(text), 13);
    memcpy(d + 5, text, n);
    if (n < 13) {
        d[5 + n] = '\n';
        for (size_t i = n + 1; i < 13; i++) d[5 + i] = ' ';
    }
}

// EDID 1.4 for the headset: the identity the SteamVR driver reports
// (Prop_EdidVendorID/ProductID), its size and, if it fits, its timing.
std::vector<uint8_t> MakeEdid(const drm_mode_modeinfo &m) {
    std::vector<uint8_t> e(128, 0);
    static const uint8_t header[8] = {0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00};
    memcpy(e.data(), header, sizeof header);
    e[8] = S2Q_EDID_VENDOR_ID >> 8;  // manufacturer, big-endian
    e[9] = S2Q_EDID_VENDOR_ID & 0xff;
    e[10] = S2Q_EDID_PRODUCT_ID & 0xff;  // product, little-endian
    e[11] = S2Q_EDID_PRODUCT_ID >> 8;
    e[12] = 1;  // serial number
    e[16] = 1;  // week and year of manufacture
    e[17] = 2026 - 1990;
    e[18] = 1;  // EDID 1.4
    e[19] = 4;
    e[20] = 0xA5;  // digital, 8 bits per colour, DisplayPort
    e[21] = (kWidthMm + 5) / 10;
    e[22] = (kHeightMm + 5) / 10;
    e[23] = 120;   // gamma 2.2
    e[24] = 0x06;  // RGB 4:4:4; sRGB; the preferred timing is the native one
    static const uint8_t chroma[10] = {0xEE, 0x91, 0xA3, 0x54, 0x4C, 0x99, 0x26, 0x0F, 0x50, 0x54};
    memcpy(e.data() + 25, chroma, sizeof chroma);
    for (int i = 38; i < 54; i++) e[i] = 0x01;  // no standard timings

    uint8_t *d = e.data() + 54;
    const uint32_t clock10k = m.clock / 10;
    const uint32_t hblank = m.htotal - m.hdisplay, vblank = m.vtotal - m.vdisplay;
    const uint32_t hfp = m.hsync_start - m.hdisplay, hsw = m.hsync_end - m.hsync_start;
    const uint32_t vfp = m.vsync_start - m.vdisplay, vsw = m.vsync_end - m.vsync_start;
    if (clock10k <= 0xffff && m.hdisplay <= 0xfff && hblank <= 0xfff && m.vdisplay <= 0xfff && vblank <= 0xfff &&
        hfp <= 0x3ff && hsw <= 0x3ff && vfp <= 0x3f && vsw <= 0x3f) {
        d[0] = clock10k & 0xff;
        d[1] = clock10k >> 8;
        d[2] = m.hdisplay & 0xff;
        d[3] = hblank & 0xff;
        d[4] = static_cast<uint8_t>(((m.hdisplay >> 8) << 4) | (hblank >> 8));
        d[5] = m.vdisplay & 0xff;
        d[6] = vblank & 0xff;
        d[7] = static_cast<uint8_t>(((m.vdisplay >> 8) << 4) | (vblank >> 8));
        d[8] = hfp & 0xff;
        d[9] = hsw & 0xff;
        d[10] = static_cast<uint8_t>(((vfp & 0xf) << 4) | (vsw & 0xf));
        d[11] = static_cast<uint8_t>(((hfp >> 8) << 6) | ((hsw >> 8) << 4) | ((vfp >> 4) << 2) | (vsw >> 4));
        d[12] = kWidthMm & 0xff;
        d[13] = kHeightMm & 0xff;
        d[14] = static_cast<uint8_t>(((kWidthMm >> 8) << 4) | (kHeightMm >> 8));
        d[17] = 0x18 | 0x02;  // digital separate sync, +hsync, -vsync
    } else {
        Descriptor(d, 0x10, nullptr);  // too big for a detailed timing: the mode list has it
    }
    Descriptor(d + 18, 0xFC, "Steam2Quest");
    Descriptor(d + 36, 0xFF, "S2Q-HMD");
    Descriptor(d + 54, 0x10, nullptr);
    e[126] = 0;  // no extensions
    unsigned sum = 0;
    for (int i = 0; i < 127; i++) sum += e[i];
    e[127] = static_cast<uint8_t>((256 - sum % 256) % 256);
    return e;
}

const uint32_t kFormats[] = {DRM_FORMAT_XRGB8888,    DRM_FORMAT_ARGB8888,    DRM_FORMAT_XBGR8888,
                             DRM_FORMAT_ABGR8888,    DRM_FORMAT_RGB565,      DRM_FORMAT_XRGB2101010,
                             DRM_FORMAT_ARGB2101010, DRM_FORMAT_XBGR2101010, DRM_FORMAT_ABGR2101010};
constexpr uint32_t kFormatCount = sizeof kFormats / sizeof kFormats[0];

uint32_t BytesPerPixel(uint32_t format) {
    switch (format) {
    case DRM_FORMAT_RGB565:
    case DRM_FORMAT_XRGB1555:
        return 2;
    case DRM_FORMAT_RGB888:
        return 3;
    default:
        return 4;
    }
}

bool FormatSupported(uint32_t format) {
    return std::find(kFormats, kFormats + kFormatCount, format) != kFormats + kFormatCount;
}

// The primary plane's IN_FORMATS blob: every format, linear.
std::vector<uint8_t> MakeInFormats() {
    drm_format_modifier_blob h{};
    h.version = FORMAT_BLOB_CURRENT;
    h.count_formats = kFormatCount;
    h.formats_offset = sizeof h;
    h.count_modifiers = 1;
    h.modifiers_offset = (sizeof h + kFormatCount * 4 + 7) & ~7u;
    std::vector<uint8_t> b(h.modifiers_offset + sizeof(drm_format_modifier), 0);
    memcpy(b.data(), &h, sizeof h);
    memcpy(b.data() + h.formats_offset, kFormats, sizeof kFormats);
    drm_format_modifier mod{};
    mod.formats = (1ull << kFormatCount) - 1;
    mod.modifier = DRM_FORMAT_MOD_LINEAR;
    memcpy(b.data() + h.modifiers_offset, &mod, sizeof mod);
    return b;
}

struct ConnectorKind {
    const char *name;
    uint32_t connector, encoder;
};

// S2Q_DRM_CONNECTOR picks the connector type; the Frame's panels are DSI.
ConnectorKind Connector() {
    static const ConnectorKind kinds[] = {
        {"DSI", DRM_MODE_CONNECTOR_DSI, DRM_MODE_ENCODER_DSI},
        {"DP", DRM_MODE_CONNECTOR_DisplayPort, DRM_MODE_ENCODER_TMDS},
        {"HDMI-A", DRM_MODE_CONNECTOR_HDMIA, DRM_MODE_ENCODER_TMDS},
        {"eDP", DRM_MODE_CONNECTOR_eDP, DRM_MODE_ENCODER_TMDS},
        {"Virtual", DRM_MODE_CONNECTOR_VIRTUAL, DRM_MODE_ENCODER_VIRTUAL},
    };
    const char *want = Env("S2Q_DRM_CONNECTOR", "DSI");
    for (const ConnectorKind &k : kinds)
        if (!strcasecmp(want, k.name)) return k;
    return kinds[0];
}

const char *DriverName() { return Env("S2Q_DRM_DRIVER", "msm"); }

// ------------------------------------------------------------ properties

constexpr uint32_t kConnector = 31, kEncoder = 32, kCrtc = 33, kPlane = 34;
constexpr uint32_t kFirstDynamicId = 100;
constexpr uint32_t kGammaSize = 1024;
constexpr uint64_t kPlaneTypePrimary = 1;  // the "type" enum: Overlay, Primary, Cursor

enum : uint32_t {
    kPropEdid = 1,
    kPropDpms,
    kPropLinkStatus,
    kPropNonDesktop,
    kPropTile,
    kPropCrtcId,  // connectors and planes share it, as in the kernel
    kPropActive,
    kPropModeId,
    kPropOutFencePtr,
    kPropVrrEnabled,
    kPropGammaLut,
    kPropGammaLutSize,
    kPropDegammaLut,
    kPropDegammaLutSize,
    kPropCtm,
    kPropType,
    kPropFbId,
    kPropInFenceFd,
    kPropCrtcX,
    kPropCrtcY,
    kPropCrtcW,
    kPropCrtcH,
    kPropSrcX,
    kPropSrcY,
    kPropSrcW,
    kPropSrcH,
    kPropInFormats,
    kPropRotation,
    kPropEnd
};

struct EnumValue {
    uint64_t value;
    const char *name;
};

struct PropDef {
    const char *name = nullptr;
    uint32_t flags = 0;
    std::vector<uint64_t> values;
    std::vector<EnumValue> enums;
};

uint64_t I64(int64_t v) { return static_cast<uint64_t>(v); }

const PropDef *Def(uint32_t id) {
    static const std::vector<PropDef> defs = [] {
        std::vector<PropDef> d(kPropEnd);
        auto range = [](const char *n, uint32_t extra, uint64_t lo, uint64_t hi) {
            return PropDef{n, DRM_MODE_PROP_RANGE | extra, {lo, hi}, {}};
        };
        auto srange = [](const char *n, int64_t lo, int64_t hi) {
            return PropDef{n, DRM_MODE_PROP_SIGNED_RANGE | DRM_MODE_PROP_ATOMIC, {I64(lo), I64(hi)}, {}};
        };
        auto blob = [](const char *n, uint32_t extra) { return PropDef{n, DRM_MODE_PROP_BLOB | extra, {}, {}}; };
        auto object = [](const char *n, uint32_t type) {
            return PropDef{n, DRM_MODE_PROP_OBJECT | DRM_MODE_PROP_ATOMIC, {type}, {}};
        };
        auto enumeration = [](const char *n, uint32_t extra, std::vector<EnumValue> e) {
            PropDef p{n, DRM_MODE_PROP_ENUM | extra, {}, e};
            for (const EnumValue &v : e) p.values.push_back(v.value);
            return p;
        };
        d[kPropEdid] = blob("EDID", DRM_MODE_PROP_IMMUTABLE);
        d[kPropDpms] = enumeration("DPMS", 0, {{0, "On"}, {1, "Standby"}, {2, "Suspend"}, {3, "Off"}});
        d[kPropLinkStatus] = enumeration("link-status", 0, {{0, "Good"}, {1, "Bad"}});
        d[kPropNonDesktop] = range("non-desktop", DRM_MODE_PROP_IMMUTABLE, 0, 1);
        d[kPropTile] = blob("TILE", DRM_MODE_PROP_IMMUTABLE);
        d[kPropCrtcId] = object("CRTC_ID", DRM_MODE_OBJECT_CRTC);
        d[kPropActive] = range("ACTIVE", DRM_MODE_PROP_ATOMIC, 0, 1);
        d[kPropModeId] = blob("MODE_ID", DRM_MODE_PROP_ATOMIC);
        d[kPropOutFencePtr] = range("OUT_FENCE_PTR", DRM_MODE_PROP_ATOMIC, 0, UINT64_MAX);
        d[kPropVrrEnabled] = range("VRR_ENABLED", 0, 0, 1);
        d[kPropGammaLut] = blob("GAMMA_LUT", 0);
        d[kPropGammaLutSize] = range("GAMMA_LUT_SIZE", DRM_MODE_PROP_IMMUTABLE, 0, UINT_MAX);
        d[kPropDegammaLut] = blob("DEGAMMA_LUT", 0);
        d[kPropDegammaLutSize] = range("DEGAMMA_LUT_SIZE", DRM_MODE_PROP_IMMUTABLE, 0, UINT_MAX);
        d[kPropCtm] = blob("CTM", 0);
        d[kPropType] = enumeration("type", DRM_MODE_PROP_IMMUTABLE, {{0, "Overlay"}, {1, "Primary"}, {2, "Cursor"}});
        d[kPropFbId] = object("FB_ID", DRM_MODE_OBJECT_FB);
        d[kPropInFenceFd] = srange("IN_FENCE_FD", -1, INT_MAX);
        d[kPropCrtcX] = srange("CRTC_X", INT_MIN, INT_MAX);
        d[kPropCrtcY] = srange("CRTC_Y", INT_MIN, INT_MAX);
        d[kPropCrtcW] = range("CRTC_W", DRM_MODE_PROP_ATOMIC, 0, INT_MAX);
        d[kPropCrtcH] = range("CRTC_H", DRM_MODE_PROP_ATOMIC, 0, INT_MAX);
        d[kPropSrcX] = range("SRC_X", DRM_MODE_PROP_ATOMIC, 0, UINT_MAX);
        d[kPropSrcY] = range("SRC_Y", DRM_MODE_PROP_ATOMIC, 0, UINT_MAX);
        d[kPropSrcW] = range("SRC_W", DRM_MODE_PROP_ATOMIC, 0, UINT_MAX);
        d[kPropSrcH] = range("SRC_H", DRM_MODE_PROP_ATOMIC, 0, UINT_MAX);
        d[kPropInFormats] = blob("IN_FORMATS", DRM_MODE_PROP_IMMUTABLE);
        d[kPropRotation] = PropDef{"rotation", DRM_MODE_PROP_BITMASK, {0}, {{0, "rotate-0"}}};
        return d;
    }();
    return id > 0 && id < kPropEnd ? &defs[id] : nullptr;
}

const std::vector<uint32_t> &PropsOf(uint32_t obj) {
    static const std::vector<uint32_t> none;
    static const std::vector<uint32_t> connector = {kPropEdid, kPropDpms, kPropLinkStatus,
                                                    kPropNonDesktop, kPropTile, kPropCrtcId};
    static const std::vector<uint32_t> crtc = {kPropActive,       kPropModeId,   kPropOutFencePtr,
                                               kPropVrrEnabled,   kPropGammaLut, kPropGammaLutSize,
                                               kPropDegammaLut,   kPropDegammaLutSize, kPropCtm};
    static const std::vector<uint32_t> plane = {kPropType,  kPropFbId,  kPropInFenceFd, kPropCrtcId, kPropCrtcX,
                                                kPropCrtcY, kPropCrtcW, kPropCrtcH,     kPropSrcX,   kPropSrcY,
                                                kPropSrcW,  kPropSrcH,  kPropInFormats, kPropRotation};
    switch (obj) {
    case kConnector:
        return connector;
    case kCrtc:
        return crtc;
    case kPlane:
        return plane;
    default:
        return none;
    }
}

bool HasProp(uint32_t obj, uint32_t prop) {
    const std::vector<uint32_t> &p = PropsOf(obj);
    return std::find(p.begin(), p.end(), prop) != p.end();
}

// ------------------------------------------------------------------ state

// The mode-setting state of the one connector, CRTC and plane.
struct Kms {
    uint32_t conn_crtc = 0;
    uint64_t dpms = DRM_MODE_DPMS_ON;
    uint64_t link_status = DRM_MODE_LINK_STATUS_GOOD;
    bool active = false;
    uint32_t mode_blob = 0;  // 0: no mode, the CRTC is disabled
    drm_mode_modeinfo mode{};
    bool vrr = false;
    uint32_t gamma_lut = 0, degamma_lut = 0, ctm = 0;
    uint32_t fb = 0, plane_crtc = 0;
    int64_t crtc_x = 0, crtc_y = 0;
    uint64_t crtc_w = 0, crtc_h = 0, src_x = 0, src_y = 0, src_w = 0, src_h = 0;
    uint64_t rotation = DRM_MODE_ROTATE_0;
};

// A GEM object: a dumb buffer (memfd) or an imported dma-buf.
struct Buffer {
    int fd = -1;
    uint64_t size = 0;
    bool dumb = false;
    uint32_t width = 0, height = 0, bpp = 0, pitch = 0;
    dev_t dev = 0;
    ino_t ino = 0;
    uint64_t map_offset = 0;
    ~Buffer() {
        if (fd >= 0) s2q_real_close(fd);
    }
};
using BufferRef = std::shared_ptr<Buffer>;

struct File;

struct Fb {
    uint32_t width = 0, height = 0, format = 0, flags = 0;
    uint32_t pitches[4] = {}, offsets[4] = {};
    uint64_t modifier[4] = {};
    BufferRef bufs[4];
    File *owner = nullptr;
};

struct Blob {
    std::vector<uint8_t> data;
    File *owner = nullptr;   // nullptr: the device's own
    bool released = false;   // destroyed by its owner, kept while the state uses it
};

// One open of the device (shared by the descriptors dup()ed from it).
struct File {
    int peer = -1;  // our end of the socket pair; events are written here
    dev_t dev = 0;
    ino_t ino = 0;   // the application's end
    int first_fd = -1;
    int minor = 0;
    bool master = false;
    bool universal_planes = false, atomic = false, aspect_ratio = false, stereo = false, writeback = false;
    File *lessor = nullptr;  // for a lease: whom it came from
    uint32_t lessee_id = 0;
    bool revoked = false;
    std::vector<uint32_t> leased;
    std::map<uint32_t, BufferRef> handles;
    uint32_t next_handle = 1;
    bool render() const { return minor >= S2Q_DRM_RENDER_MINOR; }
    std::string Name() const {
        std::string n = render() ? "renderD128" : "card0";
        if (lessee_id) n += " lease " + std::to_string(lessee_id);
        return n + " (fd " + std::to_string(first_fd) + ")";
    }
};

struct Event {
    int64_t when = 0;
    File *file = nullptr;
    uint32_t type = 0;  // DRM_EVENT_*; 0: only signals the fence
    uint64_t user_data = 0;
    uint64_t sequence = 0;
    int fence = -1;  // eventfd to signal (OUT_FENCE_PTR)
};

// The vblank clock: vblank `base` was at `epoch`, one every `period`.
struct Timing {
    int64_t epoch = 0;
    uint64_t base = 0;
    int64_t period = kSecond / 90;
    uint64_t SeqAt(int64_t t) const { return t <= epoch ? base : base + uint64_t((t - epoch) / period); }
    int64_t TimeOf(uint64_t s) const { return s <= base ? epoch : epoch + int64_t(s - base) * period; }
    int64_t NextAfter(int64_t t) const { return TimeOf(SeqAt(t) + 1); }
};

struct Commit {
    int32_t *out_fence = nullptr;  // the kernel writes an s32 there
};

// ----------------------------------------------------------- descriptors

// Which descriptors are the device's: the socket inode each was made with,
// so a reused number is told apart. Lock-free; the rest of the device is
// behind Device::mu.
constexpr int kMaxFd = 1 << 16;
struct FdSlot {
    std::atomic<uint32_t> tag{0};  // minor + 1, or 0
    std::atomic<uint64_t> dev{0}, ino{0};
};
FdSlot g_fds[kMaxFd];

void MarkFd(int fd, int minor, const struct stat &st) {
    if (fd < 0 || fd >= kMaxFd) return;
    g_fds[fd].dev.store(st.st_dev, std::memory_order_relaxed);
    g_fds[fd].ino.store(st.st_ino, std::memory_order_relaxed);
    g_fds[fd].tag.store(static_cast<uint32_t>(minor + 1), std::memory_order_release);
}

int MinorOf(int fd) {
    if (fd < 0 || fd >= kMaxFd) return -1;
    const uint32_t tag = g_fds[fd].tag.load(std::memory_order_acquire);
    if (!tag) return -1;
    struct stat st;
    if (s2q_real_fstat(fd, &st) != 0 || st.st_dev != g_fds[fd].dev.load(std::memory_order_relaxed) ||
        st.st_ino != g_fds[fd].ino.load(std::memory_order_relaxed)) {
        g_fds[fd].tag.store(0, std::memory_order_relaxed);  // closed behind our back and reused
        return -1;
    }
    return static_cast<int>(tag) - 1;
}

// ----------------------------------------------------------------- ioctls

struct IoctlInfo {
    const char *name = nullptr;
    uint32_t size = 0;
    bool render_ok = false;
};

IoctlInfo Info(unsigned nr) {
#define I(name, render)          \
    case _IOC_NR(DRM_IOCTL_##name): \
        return IoctlInfo{#name, _IOC_SIZE(DRM_IOCTL_##name), render}
    switch (nr) {
        I(VERSION, true);
        I(GET_UNIQUE, false);
        I(GET_MAGIC, false);
        I(IRQ_BUSID, false);
        I(GET_MAP, false);
        I(GET_CLIENT, false);
        I(GET_STATS, false);
        I(SET_VERSION, false);
        I(MODESET_CTL, false);
        I(GEM_CLOSE, true);
        I(GEM_FLINK, false);
        I(GEM_OPEN, false);
        I(GET_CAP, true);
        I(SET_CLIENT_CAP, false);
        I(SET_UNIQUE, false);
        I(AUTH_MAGIC, false);
        I(SET_MASTER, false);
        I(DROP_MASTER, false);
        I(PRIME_HANDLE_TO_FD, true);
        I(PRIME_FD_TO_HANDLE, true);
        I(WAIT_VBLANK, false);
        I(CRTC_GET_SEQUENCE, false);
        I(CRTC_QUEUE_SEQUENCE, false);
        I(MODE_GETRESOURCES, false);
        I(MODE_GETCRTC, false);
        I(MODE_SETCRTC, false);
        I(MODE_CURSOR, false);
        I(MODE_GETGAMMA, false);
        I(MODE_SETGAMMA, false);
        I(MODE_GETENCODER, false);
        I(MODE_GETCONNECTOR, false);
        I(MODE_ATTACHMODE, false);
        I(MODE_DETACHMODE, false);
        I(MODE_GETPROPERTY, false);
        I(MODE_SETPROPERTY, false);
        I(MODE_GETPROPBLOB, false);
        I(MODE_GETFB, false);
        I(MODE_ADDFB, false);
        I(MODE_RMFB, false);
        I(MODE_PAGE_FLIP, false);
        I(MODE_DIRTYFB, false);
        I(MODE_CREATE_DUMB, false);
        I(MODE_MAP_DUMB, false);
        I(MODE_DESTROY_DUMB, false);
        I(MODE_GETPLANERESOURCES, false);
        I(MODE_GETPLANE, false);
        I(MODE_SETPLANE, false);
        I(MODE_ADDFB2, false);
        I(MODE_OBJ_GETPROPERTIES, false);
        I(MODE_OBJ_SETPROPERTY, false);
        I(MODE_CURSOR2, false);
        I(MODE_ATOMIC, false);
        I(MODE_CREATEPROPBLOB, false);
        I(MODE_DESTROYPROPBLOB, false);
        I(SYNCOBJ_CREATE, true);
        I(SYNCOBJ_DESTROY, true);
        I(SYNCOBJ_HANDLE_TO_FD, true);
        I(SYNCOBJ_FD_TO_HANDLE, true);
        I(SYNCOBJ_WAIT, true);
        I(SYNCOBJ_RESET, true);
        I(SYNCOBJ_SIGNAL, true);
        I(MODE_CREATE_LEASE, false);
        I(MODE_LIST_LESSEES, false);
        I(MODE_GET_LEASE, false);
        I(MODE_REVOKE_LEASE, false);
        I(SYNCOBJ_TIMELINE_WAIT, true);
        I(SYNCOBJ_QUERY, true);
        I(SYNCOBJ_TRANSFER, true);
        I(SYNCOBJ_TIMELINE_SIGNAL, true);
        I(MODE_GETFB2, false);
#ifdef DRM_IOCTL_SYNCOBJ_EVENTFD
        I(SYNCOBJ_EVENTFD, true);
#endif
#ifdef DRM_IOCTL_MODE_CLOSEFB
        I(MODE_CLOSEFB, false);
#endif
    default:
        return IoctlInfo{};
    }
#undef I
}

std::string CapName(bool client, uint64_t cap) {
    static const char *const caps[] = {nullptr,
                                       "DUMB_BUFFER",
                                       "VBLANK_HIGH_CRTC",
                                       "DUMB_PREFERRED_DEPTH",
                                       "DUMB_PREFER_SHADOW",
                                       "PRIME",
                                       "TIMESTAMP_MONOTONIC",
                                       "ASYNC_PAGE_FLIP",
                                       "CURSOR_WIDTH",
                                       "CURSOR_HEIGHT",
                                       nullptr,
                                       nullptr,
                                       nullptr,
                                       nullptr,
                                       nullptr,
                                       nullptr,
                                       "ADDFB2_MODIFIERS",
                                       "PAGE_FLIP_TARGET",
                                       "CRTC_IN_VBLANK_EVENT",
                                       "SYNCOBJ",
                                       "SYNCOBJ_TIMELINE",
                                       "ATOMIC_ASYNC_PAGE_FLIP"};
    static const char *const client_caps[] = {nullptr,  "STEREO_3D",           "UNIVERSAL_PLANES",    "ATOMIC",
                                              "ASPECT_RATIO", "WRITEBACK_CONNECTORS", "CURSOR_PLANE_HOTSPOT"};
    const char *name = nullptr;
    if (client && cap < sizeof client_caps / sizeof *client_caps) name = client_caps[cap];
    if (!client && cap < sizeof caps / sizeof *caps) name = caps[cap];
    char buf[32];
    snprintf(buf, sizeof buf, "0x%llx", static_cast<unsigned long long>(cap));
    return name ? name : buf;
}

int CopyField(char *buf, __kernel_size_t *len, const char *value) {
    const size_t n = strlen(value);
    const size_t c = std::min<size_t>(n, *len);
    *len = n;
    if (c && buf) memcpy(buf, value, c);
    return 0;
}

template <typename T>
void CopyUpTo(uint64_t dst, uint32_t room, const std::vector<T> &src) {
    T *out = Ptr<T>(dst);
    if (!out) return;
    for (size_t i = 0; i < src.size() && i < room; i++) out[i] = src[i];
}

// ------------------------------------------------------------------ device

class Device {
public:
    std::mutex mu;

    int Open(int minor, int flags);
    int Ioctl(int fd, unsigned long request, void *arg);
    void *Mmap(void *addr, size_t len, int prot, int flags, off_t off);

private:
    std::vector<std::unique_ptr<File>> files_;
    Kms kms_;
    std::map<uint32_t, Blob> blobs_;
    std::map<uint32_t, Fb> fbs_;
    std::map<uint64_t, std::weak_ptr<Buffer>> maps_;
    std::vector<uint16_t> gamma_ = std::vector<uint16_t>(3 * kGammaSize);
    uint32_t next_id_ = kFirstDynamicId;
    uint32_t next_lessee_ = 1;
    uint64_t next_map_ = 1ull << 32;
    uint32_t edid_blob_ = 0, formats_blob_ = 0;
    Display display_;
    bool display_known_ = false;
    int64_t display_checked_ = 0;
    Timing timing_;
    int64_t flip_done_ = 0;  // when the last commit takes effect
    std::vector<Event> events_;
    int wake_ = -1;
    bool thread_running_ = false;
    std::map<unsigned, unsigned> calls_;
    std::set<uint64_t> caps_logged_;
    unsigned errors_logged_ = 0;
    unsigned commits_logged_ = 0;
    uint64_t n_commits_ = 0, n_flips_ = 0, n_vblanks_ = 0, n_events_ = 0;
    int64_t stats_since_ = 0;

    File *Find(int fd);
    void Refresh();
    uint32_t NewBlob(std::vector<uint8_t> data, File *owner, bool released = false);
    void CollectBlobs();
    bool Holds(const File &f, uint32_t id) const;
    uint64_t Value(uint32_t obj, uint32_t prop) const;
    bool ModeOk(const drm_mode_modeinfo &m) const {
        return m.hdisplay == display_.width && m.vdisplay == display_.height;
    }
    int SetProp(File &f, Kms &k, uint32_t obj, uint32_t prop, uint64_t v, Commit *c);
    int Check(const Kms &k) const;
    bool NeedsModeset(const Kms &k) const;
    void Apply(const Kms &k, const char *how);
    void Queue(File *f, uint32_t type, int64_t when, uint64_t user_data, uint64_t seq, int fence = -1);
    int NewFence(int64_t when);
    void Start();
    void Wake();
    void Loop();
    void Deliver(const Event &e);
    void Release(File *f);
    void Stats(int64_t now);
    int Handle(File &f, unsigned nr, void *data, std::unique_lock<std::mutex> &lock);

    int Version(drm_version &v);
    int GetCap(drm_get_cap &c);
    int SetClientCap(File &f, drm_set_client_cap &c);
    int GetResources(File &f, drm_mode_card_res &r);
    int GetConnector(File &f, drm_mode_get_connector &c);
    int GetEncoder(File &f, drm_mode_get_encoder &e);
    int GetCrtc(File &f, drm_mode_crtc &c);
    int SetCrtc(File &f, drm_mode_crtc &c, std::unique_lock<std::mutex> &lock);
    int GetPlaneResources(File &f, drm_mode_get_plane_res &r);
    int GetPlane(File &f, drm_mode_get_plane &p);
    int SetPlane(File &f, drm_mode_set_plane &p);
    int ObjGetProperties(File &f, drm_mode_obj_get_properties &p);
    int ObjSetProperty(File &f, uint32_t obj, uint32_t type, uint32_t prop, uint64_t value);
    int GetProperty(drm_mode_get_property &p);
    int GetPropBlob(drm_mode_get_blob &b);
    int CreatePropBlob(File &f, drm_mode_create_blob &b);
    int DestroyPropBlob(File &f, drm_mode_destroy_blob &b);
    int Atomic(File &f, drm_mode_atomic &a, std::unique_lock<std::mutex> &lock);
    int PageFlip(File &f, drm_mode_crtc_page_flip &p);
    int WaitVblank(File &f, drm_wait_vblank &v, std::unique_lock<std::mutex> &lock);
    int GetSequence(File &f, drm_crtc_get_sequence &s);
    int QueueSequence(File &f, drm_crtc_queue_sequence &s);
    int CreateDumb(File &f, drm_mode_create_dumb &c);
    int MapDumb(File &f, drm_mode_map_dumb &m);
    int HandleToFd(File &f, drm_prime_handle &p);
    int FdToHandle(File &f, drm_prime_handle &p);
    int AddFb(File &f, drm_mode_fb_cmd &c);
    int AddFb2(File &f, drm_mode_fb_cmd2 &c);
    int RmFb(File &f, uint32_t id, bool close_only);
    int GetFb(File &f, drm_mode_fb_cmd &c);
    int GetFb2(File &f, drm_mode_fb_cmd2 &c);
    int CreateLease(File &f, drm_mode_create_lease &l);
    int ListLessees(File &f, drm_mode_list_lessees &l);
    int GetLease(File &f, drm_mode_get_lease &l);
    int RevokeLease(File &f, drm_mode_revoke_lease &l);
};

Device &Dev() {
    static Device *d = new Device;  // never destroyed: the event thread may outlive static destructors
    return *d;
}

File *Device::Find(int fd) {
    struct stat st;
    if (s2q_real_fstat(fd, &st) != 0) return nullptr;
    for (auto &f : files_)
        if (f->dev == st.st_dev && f->ino == st.st_ino) return f.get();
    return nullptr;
}

// Follows the bridge's display: its size, refresh rate and vsync phase.
void Device::Refresh() {
    const int64_t now = Now();
    if (display_known_ && now - display_checked_ < kSecond) return;
    display_checked_ = now;
    int64_t vsync = 0;
    const Display d = CurrentDisplay(&vsync);
    const int64_t period = static_cast<int64_t>(1e9 / d.refresh_hz);
    if (!display_known_) {
        timing_.period = period;
        timing_.base = 0;
        timing_.epoch = vsync > 0 ? vsync + FloorDiv(now - vsync, period) * period : now;
        formats_blob_ = NewBlob(MakeInFormats(), nullptr);
    } else if (period != timing_.period) {
        const uint64_t s = timing_.SeqAt(now);
        timing_.epoch = timing_.TimeOf(s);
        timing_.base = s;
        timing_.period = period;
    } else if (vsync > 0) {
        // Stay in step with the Quest's vsync.
        const uint64_t s = timing_.SeqAt(now);
        const int64_t t = timing_.TimeOf(s);
        int64_t off = (t - vsync) - FloorDiv(t - vsync, period) * period;
        if (off > period / 2) off -= period;
        if (off > 500000 || off < -500000) {
            timing_.epoch = t - off;
            timing_.base = s;
            if (timing_.epoch > now && timing_.base > 0) {
                timing_.epoch -= period;
                timing_.base--;
            }
        }
    }
    if (!display_known_ || d.width != display_.width || d.height != display_.height ||
        d.refresh_hz != display_.refresh_hz) {
        if (display_known_)
            s2q_drm_log("the headset's display is now %ux%u at %.2f Hz", d.width, d.height, d.refresh_hz);
        display_ = d;
        display_known_ = true;
        if (edid_blob_) {
            blobs_[edid_blob_].released = true;
            CollectBlobs();
        }
        edid_blob_ = NewBlob(MakeEdid(MakeMode(d)), nullptr);
    }
}

uint32_t Device::NewBlob(std::vector<uint8_t> data, File *owner, bool released) {
    const uint32_t id = next_id_++;
    Blob &b = blobs_[id];
    b.data = std::move(data);
    b.owner = owner;
    b.released = released;
    return id;
}

void Device::CollectBlobs() {
    for (auto it = blobs_.begin(); it != blobs_.end();) {
        const uint32_t id = it->first;
        const bool used = id == kms_.mode_blob || id == kms_.gamma_lut || id == kms_.degamma_lut || id == kms_.ctm;
        if (it->second.released && !used)
            it = blobs_.erase(it);
        else
            ++it;
    }
}

bool Device::Holds(const File &f, uint32_t id) const {
    if (f.render()) return false;
    if (!f.lessee_id) return true;
    if (f.revoked) return false;
    if (id == kEncoder) id = kConnector;  // an encoder comes with its connector
    return std::find(f.leased.begin(), f.leased.end(), id) != f.leased.end();
}

uint64_t Device::Value(uint32_t obj, uint32_t prop) const {
    switch (prop) {
    case kPropEdid:
        return edid_blob_;
    case kPropDpms:
        return kms_.dpms;
    case kPropLinkStatus:
        return kms_.link_status;
    case kPropNonDesktop:
        return 1;
    case kPropTile:
        return 0;
    case kPropCrtcId:
        return obj == kConnector ? kms_.conn_crtc : kms_.plane_crtc;
    case kPropActive:
        return kms_.active;
    case kPropModeId:
        return kms_.mode_blob;
    case kPropOutFencePtr:
        return 0;
    case kPropVrrEnabled:
        return kms_.vrr;
    case kPropGammaLut:
        return kms_.gamma_lut;
    case kPropGammaLutSize:
    case kPropDegammaLutSize:
        return kGammaSize;
    case kPropDegammaLut:
        return kms_.degamma_lut;
    case kPropCtm:
        return kms_.ctm;
    case kPropType:
        return kPlaneTypePrimary;
    case kPropFbId:
        return kms_.fb;
    case kPropInFenceFd:
        return I64(-1);
    case kPropCrtcX:
        return I64(kms_.crtc_x);
    case kPropCrtcY:
        return I64(kms_.crtc_y);
    case kPropCrtcW:
        return kms_.crtc_w;
    case kPropCrtcH:
        return kms_.crtc_h;
    case kPropSrcX:
        return kms_.src_x;
    case kPropSrcY:
        return kms_.src_y;
    case kPropSrcW:
        return kms_.src_w;
    case kPropSrcH:
        return kms_.src_h;
    case kPropInFormats:
        return formats_blob_;
    case kPropRotation:
        return kms_.rotation;
    default:
        return 0;
    }
}

// --------------------------------------------------------------- opening

int Device::Open(int minor, int flags) {
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) return -1;
    if (!(flags & O_CLOEXEC)) fcntl(sv[0], F_SETFD, 0);
    if (flags & O_NONBLOCK) fcntl(sv[0], F_SETFL, fcntl(sv[0], F_GETFL) | O_NONBLOCK);
    struct stat st;
    if (s2q_real_fstat(sv[0], &st) != 0) {
        const int e = errno;
        s2q_real_close(sv[0]);
        s2q_real_close(sv[1]);
        errno = e;
        return -1;
    }
    auto f = std::make_unique<File>();
    f->peer = sv[1];
    f->dev = st.st_dev;
    f->ino = st.st_ino;
    f->first_fd = sv[0];
    f->minor = minor;
    {
        std::lock_guard<std::mutex> lock(mu);
        Refresh();
        if (!f->render()) {
            bool have_master = false;
            for (auto &o : files_) have_master |= o->master && !o->lessee_id;
            f->master = !have_master;  // the first open becomes master, as in the kernel
        }
        s2q_drm_log("opened /dev/dri/%s as fd %d%s: %s connector %s-1, %ux%u at %.2f Hz",
                    f->render() ? "renderD128" : "card0", sv[0], f->master ? " (master)" : "",
                    f->render() ? "render node," : "headset on", Connector().name, display_.width, display_.height,
                    display_.refresh_hz);
        files_.push_back(std::move(f));
        Start();
    }
    MarkFd(sv[0], minor, st);
    Wake();
    return sv[0];
}

// ---------------------------------------------------------------- events

void Device::Start() {
    if (thread_running_) return;
    if (wake_ < 0) wake_ = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    thread_running_ = true;
    std::thread([this] { Loop(); }).detach();
}

void Device::Wake() {
    if (wake_ < 0) return;
    uint64_t one = 1;
    ssize_t r = write(wake_, &one, sizeof one);
    (void)r;
}

void Device::Queue(File *f, uint32_t type, int64_t when, uint64_t user_data, uint64_t seq, int fence) {
    Event e;
    e.when = when;
    e.file = f;
    e.type = type;
    e.user_data = user_data;
    e.sequence = seq;
    e.fence = fence;
    events_.push_back(e);
    Start();
    Wake();
}

// A sync_file stand-in for OUT_FENCE_PTR: an eventfd that becomes readable
// when the commit takes effect. Returns the application's descriptor.
int Device::NewFence(int64_t when) {
    const int ours = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (ours < 0) return -1;
    const int theirs = s2q_real_dupfd(ours, 1);
    if (theirs < 0) {
        s2q_real_close(ours);
        return -1;
    }
    Queue(nullptr, 0, when, 0, 0, ours);
    return theirs;
}

void Device::Deliver(const Event &e) {
    if (e.fence >= 0) {
        uint64_t one = 1;
        ssize_t r = write(e.fence, &one, sizeof one);
        (void)r;
        s2q_real_close(e.fence);
    }
    if (!e.file || !e.type) return;
    n_events_++;
    const int64_t t = timing_.TimeOf(e.sequence);
    if (e.type == DRM_EVENT_CRTC_SEQUENCE) {
        drm_event_crtc_sequence ev{};
        ev.base.type = DRM_EVENT_CRTC_SEQUENCE;
        ev.base.length = sizeof ev;
        ev.user_data = e.user_data;
        ev.time_ns = t;
        ev.sequence = e.sequence;
        send(e.file->peer, &ev, sizeof ev, MSG_DONTWAIT | MSG_NOSIGNAL);
    } else {
        drm_event_vblank ev{};
        ev.base.type = e.type;
        ev.base.length = sizeof ev;
        ev.user_data = e.user_data;
        ev.tv_sec = static_cast<uint32_t>(t / kSecond);
        ev.tv_usec = static_cast<uint32_t>((t % kSecond) / 1000);
        ev.sequence = static_cast<uint32_t>(e.sequence);
        ev.crtc_id = kCrtc;
        send(e.file->peer, &ev, sizeof ev, MSG_DONTWAIT | MSG_NOSIGNAL);
    }
}

// Delivers events on time and notices when the application has closed every
// descriptor of a file (our end of its socket pair then hangs up).
void Device::Loop() {
    std::vector<pollfd> fds;
    std::vector<File *> polled;
    std::unique_lock<std::mutex> lock(mu);
    for (;;) {
        const int64_t now = Now();
        std::stable_sort(events_.begin(), events_.end(),
                         [](const Event &a, const Event &b) { return a.when < b.when; });
        size_t due = 0;
        while (due < events_.size() && events_[due].when <= now) Deliver(events_[due++]);
        events_.erase(events_.begin(), events_.begin() + static_cast<long>(due));
        Stats(now);
        if (files_.empty() && events_.empty()) {
            thread_running_ = false;
            return;
        }
        int64_t next = now + kSecond;
        for (const Event &e : events_) next = std::min(next, e.when);
        fds.clear();
        polled.clear();
        fds.push_back(pollfd{wake_, POLLIN, 0});
        for (auto &f : files_) {
            fds.push_back(pollfd{f->peer, POLLRDHUP, 0});
            polled.push_back(f.get());
        }
        lock.unlock();
        const int64_t wait = std::max<int64_t>(0, next - now);
        timespec ts{static_cast<time_t>(wait / kSecond), static_cast<long>(wait % kSecond)};
        const int n = ppoll(fds.data(), fds.size(), &ts, nullptr);
        lock.lock();
        if (n <= 0) continue;
        if (fds[0].revents) {
            uint64_t v;
            while (read(wake_, &v, sizeof v) == static_cast<ssize_t>(sizeof v)) {
            }
        }
        for (size_t i = 1; i < fds.size(); i++)
            if (fds[i].revents & (POLLHUP | POLLRDHUP | POLLERR | POLLNVAL)) Release(polled[i - 1]);
    }
}

// The application closed the file: its framebuffers, blobs, handles, leases
// and events go with it, as in the kernel.
void Device::Release(File *f) {
    auto it = std::find_if(files_.begin(), files_.end(), [f](const std::unique_ptr<File> &p) { return p.get() == f; });
    if (it == files_.end()) return;
    for (auto fb = fbs_.begin(); fb != fbs_.end();) {
        if (fb->second.owner == f) {
            if (kms_.fb == fb->first) {
                kms_.fb = 0;
                kms_.plane_crtc = 0;
            }
            fb = fbs_.erase(fb);
        } else {
            ++fb;
        }
    }
    for (auto &b : blobs_)
        if (b.second.owner == f) {
            b.second.owner = nullptr;
            b.second.released = true;
        }
    CollectBlobs();
    for (Event &e : events_)
        if (e.file == f) e.file = nullptr;
    for (auto &o : files_)
        if (o->lessor == f) {
            o->lessor = nullptr;
            o->revoked = true;
        }
    s2q_drm_log("closed /dev/dri/%s", f->Name().c_str());
    s2q_real_close(f->peer);
    files_.erase(it);
}

void Device::Stats(int64_t now) {
    if (!stats_since_) stats_since_ = now;
    if (now - stats_since_ < 10 * kSecond) return;
    if (n_commits_ || n_flips_ || n_vblanks_ || n_events_) {
        s2q_drm_log("last %llds: %llu commits, %llu page flips, %llu vblank waits, %llu events; "
                    "CRTC %s, plane showing fb %u",
                    static_cast<long long>((now - stats_since_) / kSecond), static_cast<unsigned long long>(n_commits_),
                    static_cast<unsigned long long>(n_flips_), static_cast<unsigned long long>(n_vblanks_),
                    static_cast<unsigned long long>(n_events_), kms_.active ? "on" : "off", kms_.fb);
    }
    n_commits_ = n_flips_ = n_vblanks_ = n_events_ = 0;
    stats_since_ = now;
}

// --------------------------------------------------------------- dispatch

int Device::Ioctl(int fd, unsigned long request, void *arg) {
    const unsigned nr = _IOC_NR(request), dir = _IOC_DIR(request);
    const size_t usize = _IOC_SIZE(request);
    const IoctlInfo info = Info(nr);
    if (!info.name) {
        std::lock_guard<std::mutex> lock(mu);
        if (calls_[nr]++ < 3) {
            const bool driver = nr >= DRM_COMMAND_BASE && nr < DRM_COMMAND_END;
            s2q_drm_log("unsupported %s ioctl 0x%lx (number 0x%02x, %zu bytes) -> EINVAL",
                        driver ? "driver-specific" : "DRM", request, nr, usize);
        }
        errno = EINVAL;
        return -1;
    }
    alignas(8) unsigned char k[256];
    memset(k, 0, sizeof k);
    const size_t n = std::min<size_t>(usize, std::min<size_t>(info.size, sizeof k));
    if ((dir & _IOC_WRITE) && arg && n) memcpy(k, arg, n);
    int r;
    {
        std::unique_lock<std::mutex> lock(mu);
        File *f = Find(fd);
        if (!f)
            r = -EBADF;
        else if (f->render() && !info.render_ok)
            r = -EACCES;
        else
            r = Handle(*f, nr, k, lock);
        const bool first = calls_[nr]++ == 0;
        std::string detail;
        bool log = first;
        if (nr == _IOC_NR(DRM_IOCTL_GET_CAP) || nr == _IOC_NR(DRM_IOCTL_SET_CLIENT_CAP)) {
            // Each capability once: what the client asks about says what it is after.
            const drm_get_cap *cap = reinterpret_cast<const drm_get_cap *>(k);  // drm_set_client_cap alike
            if (caps_logged_.insert((uint64_t(nr) << 32) | (cap->capability & 0xffffffffu)).second) {
                log = true;
                detail = " " + CapName(nr == _IOC_NR(DRM_IOCTL_SET_CLIENT_CAP), cap->capability);
                if (r == 0) detail += " = " + std::to_string(cap->value);
            }
        } else if (r < 0 && !(nr == _IOC_NR(DRM_IOCTL_AUTH_MAGIC) && r == -EINVAL) && errors_logged_ < 100) {
            log = true;  // (AUTH_MAGIC's EINVAL is how drmIsMaster learns it is master)
            errors_logged_++;
        }
        if (log)
            s2q_drm_log("%s%s%s -> %s", first ? "first " : "", info.name, detail.c_str(), r < 0 ? strerror(-r) : "ok");
    }
    if ((dir & _IOC_READ) && arg && n) memcpy(arg, k, n);
    if (r < 0) {
        errno = -r;
        return -1;
    }
    return r;
}

int Device::Handle(File &f, unsigned nr, void *data, std::unique_lock<std::mutex> &lock) {
    switch (nr) {
    case _IOC_NR(DRM_IOCTL_VERSION):
        return Version(*static_cast<drm_version *>(data));
    case _IOC_NR(DRM_IOCTL_GET_UNIQUE): {
        auto *u = static_cast<drm_unique *>(data);
        return CopyField(u->unique, &u->unique_len, "s2q-display");
    }
    case _IOC_NR(DRM_IOCTL_GET_MAGIC):
        static_cast<drm_auth *>(data)->magic = 0x5332;
        return 0;
    case _IOC_NR(DRM_IOCTL_AUTH_MAGIC):
        // libdrm's drmIsMaster: EINVAL for magic 0 means master.
        if (!f.master) return -EACCES;
        return static_cast<drm_auth *>(data)->magic ? 0 : -EINVAL;
    case _IOC_NR(DRM_IOCTL_SET_VERSION): {
        auto *v = static_cast<drm_set_version *>(data);
        if (v->drm_di_major != -1 && (v->drm_di_major != 1 || v->drm_di_minor < 0 || v->drm_di_minor > 4))
            return -EINVAL;
        if (v->drm_dd_major != -1 && v->drm_dd_major != 1) return -EINVAL;
        v->drm_di_major = 1;
        v->drm_di_minor = 4;
        v->drm_dd_major = 1;
        v->drm_dd_minor = 12;
        return 0;
    }
    case _IOC_NR(DRM_IOCTL_MODESET_CTL):
        return 0;
    case _IOC_NR(DRM_IOCTL_GET_CAP):
        return GetCap(*static_cast<drm_get_cap *>(data));
    case _IOC_NR(DRM_IOCTL_SET_CLIENT_CAP):
        return SetClientCap(f, *static_cast<drm_set_client_cap *>(data));
    case _IOC_NR(DRM_IOCTL_SET_MASTER):
        // Lenient: whoever asks becomes master (there is no other process to
        // share the device with).
        if (f.render()) return -EACCES;
        for (auto &o : files_)
            if (o.get() != &f && !o->lessee_id) o->master = false;
        if (!f.master) s2q_drm_log("%s is now master", f.Name().c_str());
        f.master = true;
        return 0;
    case _IOC_NR(DRM_IOCTL_DROP_MASTER):
        f.master = false;
        return 0;
    case _IOC_NR(DRM_IOCTL_GEM_CLOSE): {
        auto *g = static_cast<drm_gem_close *>(data);
        return f.handles.erase(g->handle) ? 0 : -EINVAL;
    }
    case _IOC_NR(DRM_IOCTL_GEM_FLINK):
    case _IOC_NR(DRM_IOCTL_GEM_OPEN):
        return -ENODEV;
    case _IOC_NR(DRM_IOCTL_PRIME_HANDLE_TO_FD):
        return HandleToFd(f, *static_cast<drm_prime_handle *>(data));
    case _IOC_NR(DRM_IOCTL_PRIME_FD_TO_HANDLE):
        return FdToHandle(f, *static_cast<drm_prime_handle *>(data));
    case _IOC_NR(DRM_IOCTL_WAIT_VBLANK):
        return WaitVblank(f, *static_cast<drm_wait_vblank *>(data), lock);
    case _IOC_NR(DRM_IOCTL_CRTC_GET_SEQUENCE):
        return GetSequence(f, *static_cast<drm_crtc_get_sequence *>(data));
    case _IOC_NR(DRM_IOCTL_CRTC_QUEUE_SEQUENCE):
        return QueueSequence(f, *static_cast<drm_crtc_queue_sequence *>(data));
    case _IOC_NR(DRM_IOCTL_MODE_GETRESOURCES):
        return GetResources(f, *static_cast<drm_mode_card_res *>(data));
    case _IOC_NR(DRM_IOCTL_MODE_GETCRTC):
        return GetCrtc(f, *static_cast<drm_mode_crtc *>(data));
    case _IOC_NR(DRM_IOCTL_MODE_SETCRTC):
        return SetCrtc(f, *static_cast<drm_mode_crtc *>(data), lock);
    case _IOC_NR(DRM_IOCTL_MODE_CURSOR):
    case _IOC_NR(DRM_IOCTL_MODE_CURSOR2):
        return -ENXIO;  // no cursor plane
    case _IOC_NR(DRM_IOCTL_MODE_GETGAMMA):
    case _IOC_NR(DRM_IOCTL_MODE_SETGAMMA): {
        auto *l = static_cast<drm_mode_crtc_lut *>(data);
        if (l->crtc_id != kCrtc || !Holds(f, kCrtc)) return -ENOENT;
        if (l->gamma_size != kGammaSize) return -EINVAL;
        uint16_t *chan[3] = {Ptr<uint16_t>(l->red), Ptr<uint16_t>(l->green), Ptr<uint16_t>(l->blue)};
        for (int c = 0; c < 3; c++) {
            if (!chan[c]) return -EFAULT;
            uint16_t *ours = gamma_.data() + c * kGammaSize;
            if (nr == _IOC_NR(DRM_IOCTL_MODE_SETGAMMA))
                memcpy(ours, chan[c], kGammaSize * 2);
            else
                memcpy(chan[c], ours, kGammaSize * 2);
        }
        return 0;
    }
    case _IOC_NR(DRM_IOCTL_MODE_GETENCODER):
        return GetEncoder(f, *static_cast<drm_mode_get_encoder *>(data));
    case _IOC_NR(DRM_IOCTL_MODE_GETCONNECTOR):
        return GetConnector(f, *static_cast<drm_mode_get_connector *>(data));
    case _IOC_NR(DRM_IOCTL_MODE_GETPROPERTY):
        return GetProperty(*static_cast<drm_mode_get_property *>(data));
    case _IOC_NR(DRM_IOCTL_MODE_SETPROPERTY): {
        auto *p = static_cast<drm_mode_connector_set_property *>(data);
        return ObjSetProperty(f, p->connector_id, DRM_MODE_OBJECT_CONNECTOR, p->prop_id, p->value);
    }
    case _IOC_NR(DRM_IOCTL_MODE_GETPROPBLOB):
        return GetPropBlob(*static_cast<drm_mode_get_blob *>(data));
    case _IOC_NR(DRM_IOCTL_MODE_GETFB):
        return GetFb(f, *static_cast<drm_mode_fb_cmd *>(data));
    case _IOC_NR(DRM_IOCTL_MODE_ADDFB):
        return AddFb(f, *static_cast<drm_mode_fb_cmd *>(data));
    case _IOC_NR(DRM_IOCTL_MODE_RMFB):
        return RmFb(f, *static_cast<uint32_t *>(data), false);
#ifdef DRM_IOCTL_MODE_CLOSEFB
    case _IOC_NR(DRM_IOCTL_MODE_CLOSEFB):
        return RmFb(f, static_cast<drm_mode_closefb *>(data)->fb_id, true);
#endif
    case _IOC_NR(DRM_IOCTL_MODE_PAGE_FLIP):
        return PageFlip(f, *static_cast<drm_mode_crtc_page_flip *>(data));
    case _IOC_NR(DRM_IOCTL_MODE_DIRTYFB):
        return fbs_.count(static_cast<drm_mode_fb_dirty_cmd *>(data)->fb_id) ? 0 : -ENOENT;
    case _IOC_NR(DRM_IOCTL_MODE_CREATE_DUMB):
        return CreateDumb(f, *static_cast<drm_mode_create_dumb *>(data));
    case _IOC_NR(DRM_IOCTL_MODE_MAP_DUMB):
        return MapDumb(f, *static_cast<drm_mode_map_dumb *>(data));
    case _IOC_NR(DRM_IOCTL_MODE_DESTROY_DUMB):
        return f.handles.erase(static_cast<drm_mode_destroy_dumb *>(data)->handle) ? 0 : -ENOENT;
    case _IOC_NR(DRM_IOCTL_MODE_GETPLANERESOURCES):
        return GetPlaneResources(f, *static_cast<drm_mode_get_plane_res *>(data));
    case _IOC_NR(DRM_IOCTL_MODE_GETPLANE):
        return GetPlane(f, *static_cast<drm_mode_get_plane *>(data));
    case _IOC_NR(DRM_IOCTL_MODE_SETPLANE):
        return SetPlane(f, *static_cast<drm_mode_set_plane *>(data));
    case _IOC_NR(DRM_IOCTL_MODE_ADDFB2):
        return AddFb2(f, *static_cast<drm_mode_fb_cmd2 *>(data));
    case _IOC_NR(DRM_IOCTL_MODE_GETFB2):
        return GetFb2(f, *static_cast<drm_mode_fb_cmd2 *>(data));
    case _IOC_NR(DRM_IOCTL_MODE_OBJ_GETPROPERTIES):
        return ObjGetProperties(f, *static_cast<drm_mode_obj_get_properties *>(data));
    case _IOC_NR(DRM_IOCTL_MODE_OBJ_SETPROPERTY): {
        auto *p = static_cast<drm_mode_obj_set_property *>(data);
        return ObjSetProperty(f, p->obj_id, p->obj_type, p->prop_id, p->value);
    }
    case _IOC_NR(DRM_IOCTL_MODE_ATOMIC):
        return Atomic(f, *static_cast<drm_mode_atomic *>(data), lock);
    case _IOC_NR(DRM_IOCTL_MODE_CREATEPROPBLOB):
        return CreatePropBlob(f, *static_cast<drm_mode_create_blob *>(data));
    case _IOC_NR(DRM_IOCTL_MODE_DESTROYPROPBLOB):
        return DestroyPropBlob(f, *static_cast<drm_mode_destroy_blob *>(data));
    case _IOC_NR(DRM_IOCTL_MODE_CREATE_LEASE):
        return CreateLease(f, *static_cast<drm_mode_create_lease *>(data));
    case _IOC_NR(DRM_IOCTL_MODE_LIST_LESSEES):
        return ListLessees(f, *static_cast<drm_mode_list_lessees *>(data));
    case _IOC_NR(DRM_IOCTL_MODE_GET_LEASE):
        return GetLease(f, *static_cast<drm_mode_get_lease *>(data));
    case _IOC_NR(DRM_IOCTL_MODE_REVOKE_LEASE):
        return RevokeLease(f, *static_cast<drm_mode_revoke_lease *>(data));
    case _IOC_NR(DRM_IOCTL_SYNCOBJ_CREATE):
    case _IOC_NR(DRM_IOCTL_SYNCOBJ_DESTROY):
    case _IOC_NR(DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD):
    case _IOC_NR(DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE):
    case _IOC_NR(DRM_IOCTL_SYNCOBJ_WAIT):
    case _IOC_NR(DRM_IOCTL_SYNCOBJ_RESET):
    case _IOC_NR(DRM_IOCTL_SYNCOBJ_SIGNAL):
    case _IOC_NR(DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT):
    case _IOC_NR(DRM_IOCTL_SYNCOBJ_QUERY):
    case _IOC_NR(DRM_IOCTL_SYNCOBJ_TRANSFER):
    case _IOC_NR(DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL):
#ifdef DRM_IOCTL_SYNCOBJ_EVENTFD
    case _IOC_NR(DRM_IOCTL_SYNCOBJ_EVENTFD):
#endif
        return -EOPNOTSUPP;  // DRM_CAP_SYNCOBJ is 0
    default:
        return -EINVAL;  // legacy (DRI1) ioctls
    }
}

// --------------------------------------------------------- identification

int Device::Version(drm_version &v) {
    const char *name = DriverName();
    const bool msm = !strcmp(name, "msm");
    v.version_major = 1;
    v.version_minor = msm ? 12 : 0;
    v.version_patchlevel = 0;
    CopyField(v.name, &v.name_len, name);
    CopyField(v.date, &v.date_len, msm ? "20130625" : "20261226");
    CopyField(v.desc, &v.desc_len, msm ? "MSM Snapdragon DRM" : "Steam2Quest stand-in display");
    return 0;
}

int Device::GetCap(drm_get_cap &c) {
    switch (c.capability) {
    case DRM_CAP_DUMB_BUFFER:
    case DRM_CAP_VBLANK_HIGH_CRTC:
    case DRM_CAP_TIMESTAMP_MONOTONIC:
    case DRM_CAP_ADDFB2_MODIFIERS:
    case DRM_CAP_CRTC_IN_VBLANK_EVENT:
        c.value = 1;
        return 0;
    case DRM_CAP_DUMB_PREFERRED_DEPTH:
        c.value = 24;
        return 0;
    case DRM_CAP_PRIME:
        c.value = DRM_PRIME_CAP_IMPORT | DRM_PRIME_CAP_EXPORT;
        return 0;
    case DRM_CAP_CURSOR_WIDTH:
    case DRM_CAP_CURSOR_HEIGHT:
        c.value = 64;
        return 0;
    case DRM_CAP_DUMB_PREFER_SHADOW:
    case DRM_CAP_ASYNC_PAGE_FLIP:
    case DRM_CAP_PAGE_FLIP_TARGET:
    case DRM_CAP_SYNCOBJ:
    case DRM_CAP_SYNCOBJ_TIMELINE:
#ifdef DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP
    case DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP:
#endif
        c.value = 0;
        return 0;
    default:
        return -EINVAL;
    }
}

int Device::SetClientCap(File &f, drm_set_client_cap &c) {
    switch (c.capability) {
    case DRM_CLIENT_CAP_STEREO_3D:
        if (c.value > 1) return -EINVAL;
        f.stereo = c.value;
        return 0;
    case DRM_CLIENT_CAP_UNIVERSAL_PLANES:
        if (c.value > 1) return -EINVAL;
        f.universal_planes = c.value;
        return 0;
    case DRM_CLIENT_CAP_ATOMIC:
        if (c.value > 2) return -EINVAL;
        f.atomic = f.universal_planes = f.aspect_ratio = c.value != 0;
        return 0;
    case DRM_CLIENT_CAP_ASPECT_RATIO:
        if (c.value > 1) return -EINVAL;
        f.aspect_ratio = c.value;
        return 0;
    case DRM_CLIENT_CAP_WRITEBACK_CONNECTORS:
        if (!f.atomic || c.value > 1) return -EINVAL;
        f.writeback = c.value;
        return 0;
    default:
        return -EINVAL;
    }
}

// ------------------------------------------------------------ resources

int Device::GetResources(File &f, drm_mode_card_res &r) {
    Refresh();
    std::vector<uint32_t> fbs, crtcs, connectors, encoders;
    for (auto &fb : fbs_)
        if (fb.second.owner == &f) fbs.push_back(fb.first);
    if (Holds(f, kCrtc)) crtcs.push_back(kCrtc);
    if (Holds(f, kConnector)) {
        connectors.push_back(kConnector);
        encoders.push_back(kEncoder);
    }
    CopyUpTo(r.fb_id_ptr, r.count_fbs, fbs);
    CopyUpTo(r.crtc_id_ptr, r.count_crtcs, crtcs);
    CopyUpTo(r.connector_id_ptr, r.count_connectors, connectors);
    CopyUpTo(r.encoder_id_ptr, r.count_encoders, encoders);
    r.count_fbs = static_cast<uint32_t>(fbs.size());
    r.count_crtcs = static_cast<uint32_t>(crtcs.size());
    r.count_connectors = static_cast<uint32_t>(connectors.size());
    r.count_encoders = static_cast<uint32_t>(encoders.size());
    r.min_width = r.min_height = 1;
    r.max_width = r.max_height = 16384;
    return 0;
}

int Device::GetConnector(File &f, drm_mode_get_connector &c) {
    if (c.connector_id != kConnector || !Holds(f, kConnector)) return -ENOENT;
    Refresh();
    const drm_mode_modeinfo mode = MakeMode(display_);
    if (c.count_modes >= 1 && c.modes_ptr) *Ptr<drm_mode_modeinfo>(c.modes_ptr) = mode;
    c.count_modes = 1;
    std::vector<uint32_t> props;
    std::vector<uint64_t> values;
    for (uint32_t p : PropsOf(kConnector)) {
        if ((Def(p)->flags & DRM_MODE_PROP_ATOMIC) && !f.atomic) continue;
        props.push_back(p);
        values.push_back(Value(kConnector, p));
    }
    CopyUpTo(c.props_ptr, c.count_props, props);
    CopyUpTo(c.prop_values_ptr, c.count_props, values);
    c.count_props = static_cast<uint32_t>(props.size());
    if (c.count_encoders >= 1 && c.encoders_ptr) *Ptr<uint32_t>(c.encoders_ptr) = kEncoder;
    c.count_encoders = 1;
    c.encoder_id = kms_.conn_crtc ? kEncoder : 0;
    c.connector_type = Connector().connector;
    c.connector_type_id = 1;
    c.connection = 1;  // connected (libdrm's DRM_MODE_CONNECTED)
    c.mm_width = kWidthMm;
    c.mm_height = kHeightMm;
    c.subpixel = 0;  // SubPixelUnknown
    c.pad = 0;
    return 0;
}

int Device::GetEncoder(File &f, drm_mode_get_encoder &e) {
    if (e.encoder_id != kEncoder || !Holds(f, kEncoder)) return -ENOENT;
    e.encoder_type = Connector().encoder;
    e.crtc_id = kms_.conn_crtc;
    e.possible_crtcs = Holds(f, kCrtc) ? 1 : 0;
    e.possible_clones = 0;
    return 0;
}

int Device::GetCrtc(File &f, drm_mode_crtc &c) {
    if (c.crtc_id != kCrtc || !Holds(f, kCrtc)) return -ENOENT;
    c.fb_id = kms_.plane_crtc == kCrtc ? kms_.fb : 0;
    c.x = static_cast<uint32_t>(kms_.src_x >> 16);
    c.y = static_cast<uint32_t>(kms_.src_y >> 16);
    c.gamma_size = kGammaSize;
    c.mode_valid = kms_.mode_blob != 0;
    c.mode = c.mode_valid ? kms_.mode : drm_mode_modeinfo{};
    return 0;
}

int Device::GetPlaneResources(File &f, drm_mode_get_plane_res &r) {
    std::vector<uint32_t> planes;
    // Without universal planes the kernel lists overlays only; ours is primary.
    if (f.universal_planes && Holds(f, kPlane)) planes.push_back(kPlane);
    CopyUpTo(r.plane_id_ptr, r.count_planes, planes);
    r.count_planes = static_cast<uint32_t>(planes.size());
    return 0;
}

int Device::GetPlane(File &f, drm_mode_get_plane &p) {
    if (p.plane_id != kPlane || !Holds(f, kPlane)) return -ENOENT;
    p.crtc_id = kms_.plane_crtc;
    p.fb_id = kms_.fb;
    p.possible_crtcs = Holds(f, kCrtc) ? 1 : 0;
    p.gamma_size = 0;
    if (p.count_format_types >= kFormatCount && p.format_type_ptr)
        memcpy(Ptr<uint32_t>(p.format_type_ptr), kFormats, sizeof kFormats);
    p.count_format_types = kFormatCount;
    return 0;
}

// ------------------------------------------------------------ properties

int Device::ObjGetProperties(File &f, drm_mode_obj_get_properties &p) {
    uint32_t type = 0;
    switch (p.obj_id) {
    case kConnector:
        type = DRM_MODE_OBJECT_CONNECTOR;
        break;
    case kCrtc:
        type = DRM_MODE_OBJECT_CRTC;
        break;
    case kPlane:
        type = DRM_MODE_OBJECT_PLANE;
        break;
    case kEncoder:
        return p.obj_type == 0 || p.obj_type == DRM_MODE_OBJECT_ENCODER ? -EINVAL : -ENOENT;  // no properties
    default:
        return -ENOENT;
    }
    if ((p.obj_type && p.obj_type != type) || !Holds(f, p.obj_id)) return -ENOENT;
    if (p.obj_id == kConnector) Refresh();
    std::vector<uint32_t> props;
    std::vector<uint64_t> values;
    for (uint32_t id : PropsOf(p.obj_id)) {
        if ((Def(id)->flags & DRM_MODE_PROP_ATOMIC) && !f.atomic) continue;
        props.push_back(id);
        values.push_back(Value(p.obj_id, id));
    }
    CopyUpTo(p.props_ptr, p.count_props, props);
    CopyUpTo(p.prop_values_ptr, p.count_props, values);
    p.count_props = static_cast<uint32_t>(props.size());
    return 0;
}

int Device::GetProperty(drm_mode_get_property &p) {
    const PropDef *d = Def(p.prop_id);
    if (!d) return -ENOENT;
    memset(p.name, 0, sizeof p.name);
    strncpy(p.name, d->name, sizeof p.name - 1);
    p.flags = d->flags;
    CopyUpTo(p.values_ptr, p.count_values, d->values);
    p.count_values = static_cast<uint32_t>(d->values.size());
    if (d->flags & (DRM_MODE_PROP_ENUM | DRM_MODE_PROP_BITMASK)) {
        auto *out = Ptr<drm_mode_property_enum>(p.enum_blob_ptr);
        for (size_t i = 0; out && i < d->enums.size() && i < p.count_enum_blobs; i++) {
            out[i].value = d->enums[i].value;
            memset(out[i].name, 0, sizeof out[i].name);
            strncpy(out[i].name, d->enums[i].name, sizeof out[i].name - 1);
        }
        p.count_enum_blobs = static_cast<uint32_t>(d->enums.size());
    } else {
        p.count_enum_blobs = 0;
    }
    return 0;
}

int Device::GetPropBlob(drm_mode_get_blob &b) {
    auto it = blobs_.find(b.blob_id);
    if (it == blobs_.end()) return -ENOENT;
    const std::vector<uint8_t> &data = it->second.data;
    if (b.length >= data.size() && b.data) memcpy(Ptr<void>(b.data), data.data(), data.size());
    b.length = static_cast<uint32_t>(data.size());
    return 0;
}

int Device::CreatePropBlob(File &f, drm_mode_create_blob &b) {
    if (b.length == 0 || b.length > (1u << 20) || !b.data) return -EINVAL;
    const uint8_t *src = Ptr<uint8_t>(b.data);
    b.blob_id = NewBlob(std::vector<uint8_t>(src, src + b.length), &f);
    return 0;
}

int Device::DestroyPropBlob(File &f, drm_mode_destroy_blob &b) {
    auto it = blobs_.find(b.blob_id);
    if (it == blobs_.end() || it->second.released) return -EINVAL;
    if (it->second.owner != &f) return -EPERM;
    it->second.released = true;
    CollectBlobs();
    return 0;
}

bool BlobFits(const std::map<uint32_t, Blob> &blobs, uint64_t id, size_t elem, size_t max_count, bool exact) {
    auto it = blobs.find(static_cast<uint32_t>(id));
    if (it == blobs.end()) return false;
    const size_t n = it->second.data.size();
    if (exact) return n == elem;
    return n % elem == 0 && n / elem <= max_count;
}

int Device::SetProp(File &f, Kms &k, uint32_t obj, uint32_t prop, uint64_t v, Commit *c) {
    if (!HasProp(obj, prop)) return -EINVAL;
    const PropDef *d = Def(prop);
    if (d->flags & DRM_MODE_PROP_IMMUTABLE) return -EINVAL;
    switch (prop) {
    case kPropCrtcId:
        if (v != 0 && (v != kCrtc || !Holds(f, kCrtc))) return -EINVAL;
        if (obj == kConnector)
            k.conn_crtc = static_cast<uint32_t>(v);
        else
            k.plane_crtc = static_cast<uint32_t>(v);
        return 0;
    case kPropDpms:
        if (v > DRM_MODE_DPMS_OFF) return -EINVAL;
        if (c) return -EINVAL;  // legacy path only, as in the kernel
        k.dpms = v;
        return 0;
    case kPropLinkStatus:
        if (v > DRM_MODE_LINK_STATUS_BAD) return -EINVAL;
        if (v == DRM_MODE_LINK_STATUS_GOOD) k.link_status = v;  // "Bad" can't be set
        return 0;
    case kPropActive:
        if (v > 1) return -EINVAL;
        k.active = v != 0;
        return 0;
    case kPropModeId: {
        if (v == 0) {
            k.mode_blob = 0;
            k.mode = drm_mode_modeinfo{};
            return 0;
        }
        if (!BlobFits(blobs_, v, sizeof(drm_mode_modeinfo), 1, true)) return -EINVAL;
        drm_mode_modeinfo m;
        memcpy(&m, blobs_[static_cast<uint32_t>(v)].data.data(), sizeof m);
        if (!ModeOk(m)) return -EINVAL;
        k.mode_blob = static_cast<uint32_t>(v);
        k.mode = m;
        return 0;
    }
    case kPropOutFencePtr:
        if (!c) return -EINVAL;
        c->out_fence = Ptr<int32_t>(v);
        return 0;
    case kPropVrrEnabled:
        if (v > 1) return -EINVAL;
        k.vrr = v != 0;
        return 0;
    case kPropGammaLut:
    case kPropDegammaLut:
        if (v && !BlobFits(blobs_, v, sizeof(drm_color_lut), kGammaSize, false)) return -EINVAL;
        (prop == kPropGammaLut ? k.gamma_lut : k.degamma_lut) = static_cast<uint32_t>(v);
        return 0;
    case kPropCtm:
        if (v && !BlobFits(blobs_, v, sizeof(drm_color_ctm), 1, true)) return -EINVAL;
        k.ctm = static_cast<uint32_t>(v);
        return 0;
    case kPropFbId:
        if (v && !fbs_.count(static_cast<uint32_t>(v))) return -EINVAL;
        k.fb = static_cast<uint32_t>(v);
        return 0;
    case kPropInFenceFd: {
        const int64_t fd = static_cast<int64_t>(v);
        return fd < -1 || fd > INT_MAX ? -EINVAL : 0;  // nothing scans out, so nothing waits
    }
    case kPropCrtcX:
    case kPropCrtcY: {
        const int64_t s = static_cast<int64_t>(v);
        if (s < INT_MIN || s > INT_MAX) return -EINVAL;
        (prop == kPropCrtcX ? k.crtc_x : k.crtc_y) = s;
        return 0;
    }
    case kPropCrtcW:
    case kPropCrtcH:
        if (v > INT_MAX) return -EINVAL;
        (prop == kPropCrtcW ? k.crtc_w : k.crtc_h) = v;
        return 0;
    case kPropSrcX:
    case kPropSrcY:
    case kPropSrcW:
    case kPropSrcH:
        if (v > UINT_MAX) return -EINVAL;
        (prop == kPropSrcX ? k.src_x : prop == kPropSrcY ? k.src_y : prop == kPropSrcW ? k.src_w : k.src_h) = v;
        return 0;
    case kPropRotation:
        if (v != DRM_MODE_ROTATE_0) return -EINVAL;
        k.rotation = v;
        return 0;
    default:
        return -EINVAL;
    }
}

// The kernel's atomic checks that matter for one connector, CRTC and plane.
int Device::Check(const Kms &k) const {
    if (k.active && !k.mode_blob) return -EINVAL;
    if ((k.mode_blob != 0) != (k.conn_crtc == kCrtc)) return -EINVAL;  // enabled CRTC <=> connector on it
    if ((k.fb != 0) != (k.plane_crtc != 0)) return -EINVAL;
    if (k.plane_crtc && !k.mode_blob) return -EINVAL;
    if (k.fb) {
        const Fb &fb = fbs_.at(k.fb);
        if (k.src_x + k.src_w > uint64_t(fb.width) << 16 || k.src_y + k.src_h > uint64_t(fb.height) << 16)
            return -ENOSPC;
    }
    return 0;
}

bool Device::NeedsModeset(const Kms &k) const {
    const bool mode_changed = (k.mode_blob != 0) != (kms_.mode_blob != 0) ||
                              (k.mode_blob && !SameTiming(k.mode, kms_.mode));
    return mode_changed || k.active != kms_.active || k.conn_crtc != kms_.conn_crtc;
}

void Device::Apply(const Kms &k, const char *how) {
    const bool modeset = NeedsModeset(k);
    if (k.fb != kms_.fb) n_flips_++;
    kms_ = k;
    CollectBlobs();
    if (modeset) {
        if (kms_.mode_blob)
            s2q_drm_log("%s: CRTC %s, mode %s at %u Hz, plane showing fb %u", how, kms_.active ? "on" : "off (DPMS)",
                        kms_.mode.name, kms_.mode.vrefresh, kms_.fb);
        else
            s2q_drm_log("%s: CRTC disabled", how);
    }
}

int Device::Atomic(File &f, drm_mode_atomic &a, std::unique_lock<std::mutex> &lock) {
    if (!f.atomic) return -EINVAL;
    if ((a.flags & ~DRM_MODE_ATOMIC_FLAGS) || a.reserved) return -EINVAL;
    if (a.flags & DRM_MODE_PAGE_FLIP_ASYNC) return -EINVAL;  // DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP is 0
    if ((a.flags & DRM_MODE_ATOMIC_TEST_ONLY) && (a.flags & DRM_MODE_PAGE_FLIP_EVENT)) return -EINVAL;
    Refresh();
    const auto *objs = Ptr<const uint32_t>(a.objs_ptr);
    const auto *counts = Ptr<const uint32_t>(a.count_props_ptr);
    const auto *props = Ptr<const uint32_t>(a.props_ptr);
    const auto *values = Ptr<const uint64_t>(a.prop_values_ptr);
    if (a.count_objs && (!objs || !counts)) return -EFAULT;
    Kms k = kms_;
    Commit c;
    std::string what;
    size_t n = 0;
    for (uint32_t i = 0; i < a.count_objs; i++) {
        const uint32_t obj = objs[i];
        if (obj != kConnector && obj != kCrtc && obj != kPlane) return -ENOENT;
        if (!Holds(f, obj)) return -ENOENT;
        if (counts[i] && (!props || !values)) return -EFAULT;
        for (uint32_t j = 0; j < counts[i]; j++, n++) {
            const int r = HasProp(obj, props[n]) ? SetProp(f, k, obj, props[n], values[n], &c) : -ENOENT;
            if (r) {
                if (errors_logged_ < 100) {
                    const PropDef *d = Def(props[n]);
                    s2q_drm_log("atomic commit refused: object %u property %s = %llu: %s", obj,
                                d ? d->name : "(unknown)", static_cast<unsigned long long>(values[n]), strerror(-r));
                }
                return r;
            }
            if (commits_logged_ < 8) {
                const PropDef *d = Def(props[n]);
                what += " " + std::to_string(obj) + "." + (d ? d->name : "?") + "=" + std::to_string(values[n]);
            }
        }
    }
    const bool test_only = (a.flags & DRM_MODE_ATOMIC_TEST_ONLY) != 0;
    if (c.out_fence && !test_only) *c.out_fence = -1;
    int r = Check(k);
    const bool modeset = NeedsModeset(k);
    if (!r && modeset && !(a.flags & DRM_MODE_ATOMIC_ALLOW_MODESET)) r = -EINVAL;
    // An event needs a CRTC that is (or stays) on, as in the kernel.
    if (!r && (a.flags & DRM_MODE_PAGE_FLIP_EVENT) && !k.active && !kms_.active) r = -EINVAL;
    if (commits_logged_ < 8 || (r && errors_logged_ < 100)) {
        commits_logged_++;
        s2q_drm_log("atomic commit (flags 0x%x)%s%s", a.flags, what.c_str(),
                    r ? (modeset && !(a.flags & DRM_MODE_ATOMIC_ALLOW_MODESET) ? " -> needs ALLOW_MODESET" : " -> invalid")
                      : "");
    }
    if (r) return r;
    if (test_only) return 0;
    const int64_t now = Now();
    if ((a.flags & DRM_MODE_ATOMIC_NONBLOCK) && flip_done_ > now) return -EBUSY;
    const int64_t done = timing_.NextAfter(std::max(now, flip_done_));
    if (c.out_fence) {
        const int fence = NewFence(done);
        if (fence < 0) return -ENOMEM;
        *c.out_fence = fence;
    }
    n_commits_++;
    Apply(k, "atomic modeset");
    flip_done_ = done;
    if (a.flags & DRM_MODE_PAGE_FLIP_EVENT)
        Queue(&f, DRM_EVENT_FLIP_COMPLETE, done, a.user_data, timing_.SeqAt(done));
    if (!(a.flags & DRM_MODE_ATOMIC_NONBLOCK)) {
        lock.unlock();
        SleepUntil(done);
        lock.lock();
    }
    return 0;
}

int Device::ObjSetProperty(File &f, uint32_t obj, uint32_t type, uint32_t prop, uint64_t value) {
    uint32_t actual = obj == kConnector ? DRM_MODE_OBJECT_CONNECTOR
                      : obj == kCrtc    ? DRM_MODE_OBJECT_CRTC
                      : obj == kPlane   ? DRM_MODE_OBJECT_PLANE
                                        : 0;
    if (!actual || (type && type != actual) || !Holds(f, obj)) return -ENOENT;
    if (!HasProp(obj, prop)) return -EINVAL;
    Kms k = kms_;
    const int r = SetProp(f, k, obj, prop, value, nullptr);
    if (r) return r;
    if (Check(k)) return -EINVAL;
    Apply(k, "property change");
    return 0;
}

// ------------------------------------------------------- legacy modesetting

int Device::SetCrtc(File &f, drm_mode_crtc &c, std::unique_lock<std::mutex> &lock) {
    if (c.crtc_id != kCrtc || !Holds(f, kCrtc)) return -ENOENT;
    Refresh();
    Kms k = kms_;
    if (c.mode_valid) {
        const uint32_t fb = c.fb_id == 0xffffffffu ? kms_.fb : c.fb_id;
        if (!fb) return -EINVAL;
        auto it = fbs_.find(fb);
        if (it == fbs_.end()) return -ENOENT;
        if (!ModeOk(c.mode)) return -EINVAL;
        if (!c.count_connectors || !c.set_connectors_ptr) return -EINVAL;
        const auto *conns = Ptr<const uint32_t>(c.set_connectors_ptr);
        for (uint32_t i = 0; i < c.count_connectors; i++)
            if (conns[i] != kConnector || !Holds(f, kConnector)) return -ENOENT;
        if (uint64_t(c.x) + c.mode.hdisplay > it->second.width || uint64_t(c.y) + c.mode.vdisplay > it->second.height)
            return -ENOSPC;
        k.active = true;
        k.mode = c.mode;
        const uint8_t *m = reinterpret_cast<const uint8_t *>(&c.mode);
        k.mode_blob = NewBlob(std::vector<uint8_t>(m, m + sizeof c.mode), nullptr, true);
        k.conn_crtc = kCrtc;
        k.fb = fb;
        k.plane_crtc = kCrtc;
        k.crtc_x = k.crtc_y = 0;
        k.crtc_w = c.mode.hdisplay;
        k.crtc_h = c.mode.vdisplay;
        k.src_x = uint64_t(c.x) << 16;
        k.src_y = uint64_t(c.y) << 16;
        k.src_w = uint64_t(c.mode.hdisplay) << 16;
        k.src_h = uint64_t(c.mode.vdisplay) << 16;
    } else {
        k.active = false;
        k.mode_blob = 0;
        k.mode = drm_mode_modeinfo{};
        k.conn_crtc = 0;
        k.fb = 0;
        k.plane_crtc = 0;
    }
    const int64_t now = Now();
    const int64_t done = timing_.NextAfter(std::max(now, flip_done_));
    n_commits_++;
    Apply(k, "SETCRTC");
    flip_done_ = done;
    lock.unlock();
    SleepUntil(done);
    lock.lock();
    return 0;
}

int Device::PageFlip(File &f, drm_mode_crtc_page_flip &p) {
    if (p.crtc_id != kCrtc || !Holds(f, kCrtc)) return -ENOENT;
    if (p.flags & ~DRM_MODE_PAGE_FLIP_FLAGS) return -EINVAL;
    if (p.flags & (DRM_MODE_PAGE_FLIP_ASYNC | DRM_MODE_PAGE_FLIP_TARGET)) return -EINVAL;
    if (!kms_.mode_blob || !kms_.active) return -EINVAL;
    if (!kms_.fb || !fbs_.count(kms_.fb)) return -EBUSY;
    auto it = fbs_.find(p.fb_id);
    if (it == fbs_.end()) return -ENOENT;
    if (it->second.width < kms_.mode.hdisplay || it->second.height < kms_.mode.vdisplay) return -ENOSPC;
    if (it->second.format != fbs_.at(kms_.fb).format) return -EINVAL;
    const int64_t now = Now();
    if (flip_done_ > now) return -EBUSY;
    const int64_t done = timing_.NextAfter(now);
    if (kms_.fb != p.fb_id) n_flips_++;
    kms_.fb = p.fb_id;
    kms_.plane_crtc = kCrtc;
    flip_done_ = done;
    if (p.flags & DRM_MODE_PAGE_FLIP_EVENT) Queue(&f, DRM_EVENT_FLIP_COMPLETE, done, p.user_data, timing_.SeqAt(done));
    return 0;
}

int Device::SetPlane(File &f, drm_mode_set_plane &p) {
    if (p.plane_id != kPlane || !Holds(f, kPlane)) return -ENOENT;
    Kms k = kms_;
    if (p.fb_id == 0) {
        k.fb = 0;
        k.plane_crtc = 0;
    } else {
        if (p.crtc_id != kCrtc || !Holds(f, kCrtc)) return -ENOENT;
        if (!fbs_.count(p.fb_id)) return -ENOENT;
        k.fb = p.fb_id;
        k.plane_crtc = kCrtc;
        k.crtc_x = p.crtc_x;
        k.crtc_y = p.crtc_y;
        k.crtc_w = p.crtc_w;
        k.crtc_h = p.crtc_h;
        k.src_x = p.src_x;
        k.src_y = p.src_y;
        k.src_w = p.src_w;
        k.src_h = p.src_h;
    }
    const int r = Check(k);
    if (r) return r;
    Apply(k, "SETPLANE");
    return 0;
}

// ---------------------------------------------------------------- vblanks

int Device::WaitVblank(File &f, drm_wait_vblank &v, std::unique_lock<std::mutex> &lock) {
    const unsigned type = v.request.type;
    unsigned pipe = (type & _DRM_VBLANK_HIGH_CRTC_MASK) >> _DRM_VBLANK_HIGH_CRTC_SHIFT;
    if (type & _DRM_VBLANK_SECONDARY) pipe = 1;
    if (pipe != 0) return -EINVAL;
    if (type & _DRM_VBLANK_SIGNAL) return -EINVAL;
    if (type & ~(_DRM_VBLANK_TYPES_MASK | _DRM_VBLANK_FLAGS_MASK | _DRM_VBLANK_HIGH_CRTC_MASK)) return -EINVAL;
    Refresh();
    n_vblanks_++;
    const int64_t now = Now();
    const uint64_t cur = timing_.SeqAt(now);
    const uint32_t req = v.request.sequence;
    uint64_t target;
    if (type & _DRM_VBLANK_RELATIVE) {
        target = cur + req;
    } else {
        // 32-bit sequence numbers: widen around the current count.
        const int32_t diff = static_cast<int32_t>(req - static_cast<uint32_t>(cur));
        target = static_cast<uint64_t>(static_cast<int64_t>(cur) + diff);
    }
    // The kernel's vblank_passed(): within 2^23 behind counts as passed.
    if ((type & _DRM_VBLANK_NEXTONMISS) && static_cast<uint32_t>(static_cast<uint32_t>(cur) -
                                                                  static_cast<uint32_t>(target)) <= (1u << 23))
        target = cur + 1;
    if (type & _DRM_VBLANK_EVENT) {
        // A vblank already passed is reported at once, as the kernel does.
        if (target < cur) target = cur;
        Queue(&f, DRM_EVENT_VBLANK, timing_.TimeOf(target), v.request.signal, target);
        v.reply.sequence = static_cast<uint32_t>(target);
        return 0;
    }
    if (target > cur) {
        const int64_t when = timing_.TimeOf(target);
        lock.unlock();
        SleepUntil(when);
        lock.lock();
    } else {
        target = cur;
    }
    const int64_t t = timing_.TimeOf(target);
    v.reply.sequence = static_cast<uint32_t>(target);
    v.reply.tval_sec = static_cast<long>(t / kSecond);
    v.reply.tval_usec = static_cast<long>((t % kSecond) / 1000);
    return 0;
}

int Device::GetSequence(File &f, drm_crtc_get_sequence &s) {
    if (s.crtc_id != kCrtc || !Holds(f, kCrtc)) return -ENOENT;
    Refresh();
    const int64_t now = Now();
    const uint64_t cur = timing_.SeqAt(now);
    s.active = 1;  // the headset's display always runs
    s.sequence = cur;
    s.sequence_ns = timing_.TimeOf(cur);
    return 0;
}

int Device::QueueSequence(File &f, drm_crtc_queue_sequence &s) {
    if (s.crtc_id != kCrtc || !Holds(f, kCrtc)) return -ENOENT;
    if (s.flags & ~(DRM_CRTC_SEQUENCE_RELATIVE | DRM_CRTC_SEQUENCE_NEXT_ON_MISS)) return -EINVAL;
    Refresh();
    const int64_t now = Now();
    const uint64_t cur = timing_.SeqAt(now);
    uint64_t target = (s.flags & DRM_CRTC_SEQUENCE_RELATIVE) ? cur + s.sequence : s.sequence;
    if ((s.flags & DRM_CRTC_SEQUENCE_NEXT_ON_MISS) && target <= cur) target = cur + 1;
    if (target < cur) target = cur;
    Queue(&f, DRM_EVENT_CRTC_SEQUENCE, timing_.TimeOf(target), s.user_data, target);
    s.sequence = target;
    return 0;
}

// --------------------------------------------------------- buffers, PRIME

int Device::CreateDumb(File &f, drm_mode_create_dumb &c) {
    if (!c.width || !c.height || !c.bpp || c.width > 16384 || c.height > 16384 || c.bpp > 128) return -EINVAL;
    const uint64_t pitch = (uint64_t(c.width) * ((c.bpp + 7) / 8) + 63) & ~63ull;
    const uint64_t size = (pitch * c.height + 4095) & ~4095ull;
    const int fd = memfd_create("s2q-dumb", MFD_CLOEXEC);
    if (fd < 0) return -errno;
    if (ftruncate(fd, static_cast<off_t>(size)) != 0) {
        const int e = errno;
        s2q_real_close(fd);
        return -e;
    }
    auto b = std::make_shared<Buffer>();
    b->fd = fd;
    b->size = size;
    b->dumb = true;
    b->width = c.width;
    b->height = c.height;
    b->bpp = c.bpp;
    b->pitch = static_cast<uint32_t>(pitch);
    struct stat st;
    if (s2q_real_fstat(fd, &st) == 0) {
        b->dev = st.st_dev;
        b->ino = st.st_ino;
    }
    c.handle = f.next_handle++;
    c.pitch = static_cast<uint32_t>(pitch);
    c.size = size;
    f.handles[c.handle] = b;
    return 0;
}

int Device::MapDumb(File &f, drm_mode_map_dumb &m) {
    auto it = f.handles.find(m.handle);
    if (it == f.handles.end()) return -ENOENT;
    Buffer &b = *it->second;
    if (!b.dumb) return -EINVAL;
    if (!b.map_offset) {
        b.map_offset = next_map_;
        next_map_ += (b.size + (1ull << 20) - 1) & ~((1ull << 20) - 1);
        maps_[b.map_offset] = it->second;
    }
    m.offset = b.map_offset;
    return 0;
}

void *Device::Mmap(void *addr, size_t len, int prot, int flags, off_t off) {
    BufferRef b;
    {
        std::lock_guard<std::mutex> lock(mu);
        auto it = maps_.upper_bound(static_cast<uint64_t>(off));
        if (it != maps_.begin()) {
            --it;
            b = it->second.lock();
            if (b && static_cast<uint64_t>(off) + len > b->map_offset + b->size) b.reset();
        }
    }
    if (!b) {
        errno = EINVAL;
        return MAP_FAILED;
    }
    return s2q_real_mmap(addr, len, prot, flags, b->fd, off - static_cast<off_t>(b->map_offset));
}

int Device::HandleToFd(File &f, drm_prime_handle &p) {
    auto it = f.handles.find(p.handle);
    if (it == f.handles.end()) return -ENOENT;
    if (p.flags & ~(DRM_CLOEXEC | DRM_RDWR)) return -EINVAL;
    const int fd = s2q_real_dupfd(it->second->fd, (p.flags & DRM_CLOEXEC) != 0);
    if (fd < 0) return -errno;
    p.fd = fd;
    return 0;
}

int Device::FdToHandle(File &f, drm_prime_handle &p) {
    struct stat st;
    if (s2q_real_fstat(p.fd, &st) != 0) return -EBADF;
    for (auto &h : f.handles)
        if (h.second->dev == st.st_dev && h.second->ino == st.st_ino) {
            p.handle = h.first;
            return 0;
        }
    const int fd = s2q_real_dupfd(p.fd, 1);
    if (fd < 0) return -errno;
    auto b = std::make_shared<Buffer>();
    b->fd = fd;
    b->dev = st.st_dev;
    b->ino = st.st_ino;
    const off_t end = lseek(fd, 0, SEEK_END);
    b->size = end > 0 ? static_cast<uint64_t>(end) : 0;
    lseek(fd, 0, SEEK_SET);
    p.handle = f.next_handle++;
    f.handles[p.handle] = b;
    return 0;
}

// ---------------------------------------------------------- framebuffers

int Device::AddFb(File &f, drm_mode_fb_cmd &c) {
    drm_mode_fb_cmd2 c2{};
    c2.width = c.width;
    c2.height = c.height;
    switch ((c.bpp << 8) | c.depth) {
    case (32 << 8) | 24:
        c2.pixel_format = DRM_FORMAT_XRGB8888;
        break;
    case (32 << 8) | 32:
        c2.pixel_format = DRM_FORMAT_ARGB8888;
        break;
    case (32 << 8) | 30:
        c2.pixel_format = DRM_FORMAT_XRGB2101010;
        break;
    case (16 << 8) | 16:
        c2.pixel_format = DRM_FORMAT_RGB565;
        break;
    default:
        return -EINVAL;
    }
    c2.handles[0] = c.handle;
    c2.pitches[0] = c.pitch;
    const int r = AddFb2(f, c2);
    c.fb_id = c2.fb_id;
    return r;
}

int Device::AddFb2(File &f, drm_mode_fb_cmd2 &c) {
    if (c.flags & ~(DRM_MODE_FB_INTERLACED | DRM_MODE_FB_MODIFIERS)) return -EINVAL;
    if (!c.width || !c.height || c.width > 16384 || c.height > 16384) return -EINVAL;
    if (!FormatSupported(c.pixel_format)) return -EINVAL;
    if ((c.flags & DRM_MODE_FB_MODIFIERS) && c.modifier[0] != DRM_FORMAT_MOD_LINEAR) return -EINVAL;
    auto it = f.handles.find(c.handles[0]);
    if (it == f.handles.end()) return -ENOENT;
    for (int i = 1; i < 4; i++)
        if (c.handles[i]) return -EINVAL;  // every format here has one plane
    if (c.pitches[0] < uint64_t(c.width) * BytesPerPixel(c.pixel_format)) return -EINVAL;
    const Buffer &b = *it->second;
    const uint64_t need = uint64_t(c.offsets[0]) + uint64_t(c.pitches[0]) * (c.height - 1) +
                          uint64_t(c.width) * BytesPerPixel(c.pixel_format);
    if (b.size && need > b.size) return -EINVAL;
    Fb fb;
    fb.width = c.width;
    fb.height = c.height;
    fb.format = c.pixel_format;
    fb.flags = c.flags;
    fb.pitches[0] = c.pitches[0];
    fb.offsets[0] = c.offsets[0];
    fb.modifier[0] = (c.flags & DRM_MODE_FB_MODIFIERS) ? c.modifier[0] : DRM_FORMAT_MOD_LINEAR;
    fb.bufs[0] = it->second;
    fb.owner = &f;
    c.fb_id = next_id_++;
    fbs_[c.fb_id] = fb;
    if (fbs_.size() <= 8) {
        const uint32_t fmt = c.pixel_format;
        s2q_drm_log("framebuffer %u: %ux%u %c%c%c%c, pitch %u, %s", c.fb_id, c.width, c.height, fmt & 0xff,
                    (fmt >> 8) & 0xff, (fmt >> 16) & 0xff, fmt >> 24, c.pitches[0],
                    b.dumb ? "dumb buffer" : "imported dma-buf");
    }
    return 0;
}

int Device::RmFb(File &f, uint32_t id, bool close_only) {
    auto it = fbs_.find(id);
    if (it == fbs_.end() || it->second.owner != &f) return -ENOENT;
    if (!close_only && kms_.fb == id) {
        // RMFB takes an FB off the screen; CLOSEFB leaves it there.
        kms_.fb = 0;
        kms_.plane_crtc = 0;
    }
    fbs_.erase(it);
    return 0;
}

int Device::GetFb(File &f, drm_mode_fb_cmd &c) {
    auto it = fbs_.find(c.fb_id);
    if (it == fbs_.end()) return -ENOENT;
    const Fb &fb = it->second;
    c.width = fb.width;
    c.height = fb.height;
    c.pitch = fb.pitches[0];
    c.bpp = BytesPerPixel(fb.format) * 8;
    c.depth = fb.format == DRM_FORMAT_ARGB8888 ? 32 : fb.format == DRM_FORMAT_RGB565 ? 16 : 24;
    c.handle = f.next_handle++;
    f.handles[c.handle] = fb.bufs[0];
    return 0;
}

int Device::GetFb2(File &f, drm_mode_fb_cmd2 &c) {
    auto it = fbs_.find(c.fb_id);
    if (it == fbs_.end()) return -ENOENT;
    const Fb &fb = it->second;
    c.width = fb.width;
    c.height = fb.height;
    c.pixel_format = fb.format;
    c.flags = fb.flags | DRM_MODE_FB_MODIFIERS;
    memset(c.handles, 0, sizeof c.handles);
    c.handles[0] = f.next_handle++;
    f.handles[c.handles[0]] = fb.bufs[0];
    memcpy(c.pitches, fb.pitches, sizeof c.pitches);
    memcpy(c.offsets, fb.offsets, sizeof c.offsets);
    memcpy(c.modifier, fb.modifier, sizeof c.modifier);
    return 0;
}

// ----------------------------------------------------------------- leases

int Device::CreateLease(File &f, drm_mode_create_lease &l) {
    if (f.lessee_id) return -EINVAL;  // no nested leases
    if (l.flags & ~(O_CLOEXEC | O_NONBLOCK)) return -EINVAL;
    if (!l.object_count || !l.object_ids) return -EINVAL;
    const auto *ids = Ptr<const uint32_t>(l.object_ids);
    std::vector<uint32_t> objs;
    bool connector = false, crtc = false, plane = false;
    for (uint32_t i = 0; i < l.object_count; i++) {
        const uint32_t id = ids[i];
        if (id != kConnector && id != kCrtc && id != kPlane) return -EINVAL;
        if (std::find(objs.begin(), objs.end(), id) != objs.end()) return -EBUSY;
        connector |= id == kConnector;
        crtc |= id == kCrtc;
        plane |= id == kPlane;
        objs.push_back(id);
    }
    if (!connector || !crtc || (f.universal_planes && !plane)) return -EINVAL;
    for (auto &o : files_)
        if (o->lessor == &f && !o->revoked)
            for (uint32_t id : objs)
                if (std::find(o->leased.begin(), o->leased.end(), id) != o->leased.end()) return -EBUSY;
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) return -errno;
    if (!(l.flags & O_CLOEXEC)) fcntl(sv[0], F_SETFD, 0);
    if (l.flags & O_NONBLOCK) fcntl(sv[0], F_SETFL, fcntl(sv[0], F_GETFL) | O_NONBLOCK);
    struct stat st;
    if (s2q_real_fstat(sv[0], &st) != 0) {
        const int e = errno;
        s2q_real_close(sv[0]);
        s2q_real_close(sv[1]);
        return -e;
    }
    auto lease = std::make_unique<File>();
    lease->peer = sv[1];
    lease->dev = st.st_dev;
    lease->ino = st.st_ino;
    lease->first_fd = sv[0];
    lease->lessor = &f;
    lease->lessee_id = next_lessee_++;
    lease->master = true;  // a lessee is master of its lease
    lease->leased = objs;
    l.lessee_id = lease->lessee_id;
    l.fd = static_cast<uint32_t>(sv[0]);
    s2q_drm_log("lease %u of %zu objects on fd %d", lease->lessee_id, objs.size(), sv[0]);
    files_.push_back(std::move(lease));
    MarkFd(sv[0], S2Q_DRM_PRIMARY_MINOR, st);
    Start();
    Wake();
    return 0;
}

int Device::ListLessees(File &f, drm_mode_list_lessees &l) {
    std::vector<uint32_t> ids;
    for (auto &o : files_)
        if (o->lessor == &f && !o->revoked) ids.push_back(o->lessee_id);
    CopyUpTo(l.lessees_ptr, l.count_lessees, ids);
    l.count_lessees = static_cast<uint32_t>(ids.size());
    return 0;
}

int Device::GetLease(File &f, drm_mode_get_lease &l) {
    std::vector<uint32_t> ids;
    if (f.lessee_id) {
        if (!f.revoked) ids = f.leased;
    } else {
        ids = {kConnector, kEncoder, kCrtc, kPlane};
    }
    CopyUpTo(l.objects_ptr, l.count_objects, ids);
    l.count_objects = static_cast<uint32_t>(ids.size());
    return 0;
}

int Device::RevokeLease(File &f, drm_mode_revoke_lease &l) {
    for (auto &o : files_)
        if (o->lessor == &f && o->lessee_id == l.lessee_id && !o->revoked) {
            o->revoked = true;
            s2q_drm_log("lease %u revoked", l.lessee_id);
            return 0;
        }
    return -ENOENT;
}

// -------------------------------------------------------- the file tree

bool WriteFile(const std::string &path, const void *data, size_t len) {
    const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    const bool ok = write(fd, data, len) == static_cast<ssize_t>(len);
    s2q_real_close(fd);
    return ok;
}

}  // namespace

// ------------------------------------------------------------------ C API

extern "C" {

int s2q_drm_build_tree(const char *root) {
    const Display d = CurrentDisplay();
    const drm_mode_modeinfo mode = MakeMode(d);
    const std::vector<uint8_t> edid = MakeEdid(mode);
    const std::string r = root;
    const std::string conn = std::string("card0-") + Connector().name + "-1";
    const std::string plat = "/sys/devices/platform/s2q-display";
    const char *driver = DriverName();
    bool ok = true;
    auto dir = [&](const std::string &p) { ok &= mkdir((r + p).c_str(), 0755) == 0 || errno == EEXIST; };
    auto file = [&](const std::string &p, const std::string &text) { ok &= WriteFile(r + p, text.data(), text.size()); };
    auto link = [&](const std::string &target, const std::string &p) {
        ok &= symlink(target.c_str(), (r + p).c_str()) == 0 || errno == EEXIST;
    };
    for (const char *p : {"/dev", "/dev/dri", "/dev/dri/by-path", "/dev/char", "/sys", "/sys/dev", "/sys/dev/char", "/sys/bus",
                          "/sys/bus/platform", "/sys/class", "/sys/class/drm", "/sys/devices", "/sys/devices/platform"})
        dir(p);
    // Device nodes: plain files, which stat reports as character devices.
    file("/dev/dri/card0", "");
    file("/dev/dri/renderD128", "");
    link("../card0", "/dev/dri/by-path/platform-s2q-display-card");
    link("../renderD128", "/dev/dri/by-path/platform-s2q-display-render");
    link("../dri/card0", "/dev/char/226:0");
    link("../dri/renderD128", "/dev/char/226:128");
    // The platform device and its two DRM minors, the way sysfs lays them out.
    dir(plat);
    file(plat + "/uevent", std::string("DRIVER=") + driver +
                               "\nOF_NAME=display-subsystem\nOF_FULLNAME=/soc/display-subsystem@s2q\n"
                               "OF_COMPATIBLE_0=steam2quest,display\nOF_COMPATIBLE_N=1\n"
                               "MODALIAS=of:Ndisplay-subsystemT(null)Csteam2quest,display\n");
    file(plat + "/modalias", "of:Ndisplay-subsystemT(null)Csteam2quest,display\n");
    link("../../../bus/platform", plat + "/subsystem");
    dir(plat + "/drm");
    for (int minor : {S2Q_DRM_PRIMARY_MINOR, S2Q_DRM_RENDER_MINOR}) {
        const std::string name = minor ? "renderD128" : "card0";
        const std::string m = plat + "/drm/" + name;
        dir(m);
        file(m + "/uevent", "MAJOR=226\nMINOR=" + std::to_string(minor) + "\nDEVNAME=dri/" + name +
                                "\nDEVTYPE=drm_minor\n");
        file(m + "/dev", "226:" + std::to_string(minor) + "\n");
        link("../../../../../class/drm", m + "/subsystem");
        link("../../../s2q-display", m + "/device");
        link("../../devices/platform/s2q-display/drm/" + name, "/sys/dev/char/226:" + std::to_string(minor));
        link("../../devices/platform/s2q-display/drm/" + name, "/sys/class/drm/" + name);
    }
    const std::string c = plat + "/drm/card0/" + conn;
    dir(c);
    file(c + "/status", "connected\n");
    file(c + "/enabled", "enabled\n");
    file(c + "/dpms", "On\n");
    file(c + "/modes", std::string(mode.name) + "\n");
    file(c + "/connector_id", std::to_string(kConnector) + "\n");
    file(c + "/uevent", "DEVTYPE=drm_connector\n");
    ok &= WriteFile(r + c + "/edid", edid.data(), edid.size());
    link("../../../../../../class/drm", c + "/subsystem");
    link("../../card0", c + "/device");
    link("../../devices/platform/s2q-display/drm/card0/" + conn, "/sys/class/drm/" + conn);
    file("/sys/class/drm/version", "drm 1.1.0 20060810\n");
    return ok ? 0 : -1;
}

int s2q_drm_open(int minor, int flags) { return Dev().Open(minor, flags); }

int s2q_drm_minor_of(int fd) { return MinorOf(fd); }

void s2q_drm_note_dup(int oldfd, int newfd) {
    if (oldfd < 0 || oldfd >= kMaxFd || newfd < 0 || newfd >= kMaxFd || oldfd == newfd) return;
    const int minor = MinorOf(oldfd);
    if (minor < 0) return;
    struct stat st;
    if (s2q_real_fstat(newfd, &st) == 0) MarkFd(newfd, minor, st);
}

void s2q_drm_note_close(int fd) {
    if (fd >= 0 && fd < kMaxFd) g_fds[fd].tag.store(0, std::memory_order_relaxed);
}

int s2q_drm_ioctl(int fd, unsigned long request, void *arg) { return Dev().Ioctl(fd, request, arg); }

void *s2q_drm_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off) {
    (void)fd;
    return Dev().Mmap(addr, len, prot, flags, off);
}

void s2q_drm_fill_stat(int minor, struct stat *st) {
    static const time_t born = time(nullptr);
    memset(st, 0, sizeof *st);
    st->st_dev = makedev(0, 6);
    st->st_ino = 20000 + static_cast<ino_t>(minor);
    st->st_mode = S_IFCHR | 0666;
    st->st_nlink = 1;
    st->st_rdev = makedev(S2Q_DRM_MAJOR, minor);
    st->st_blksize = 4096;
    st->st_atim.tv_sec = st->st_mtim.tv_sec = st->st_ctim.tv_sec = born;
}

}  // extern "C"
