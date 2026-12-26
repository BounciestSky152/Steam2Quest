// Tests the stand-in display (libs2q_drm.so) through real libdrm, the way a
// compositor uses a DRM device: find it, read its connector and EDID, set a
// mode, flip, wait for vblanks, lease it.
//
// The test is its own child: the parent runs a bridge with a display unlike
// the stand-in's defaults, then runs itself again with the stand-in active
// (it activates when the library loads, so the bridge must be up by then).
// Built twice: linked with the library (works under sanitizers), and without
// it for a run with LD_PRELOAD, as in the guest.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include <cmath>
#include <string>
#include <vector>

#include "s2q/bridge.h"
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

#define CHECK_EQ(a, b)                                                                                \
    do {                                                                                              \
        const long long a_ = static_cast<long long>(a), b_ = static_cast<long long>(b);               \
        if (a_ != b_) {                                                                               \
            fprintf(stderr, "%s:%d: CHECK failed: %s == %s (%lld vs %lld)\n", __FILE__, __LINE__, #a, \
                    #b, a_, b_);                                                                      \
            g_failures++;                                                                             \
        }                                                                                             \
    } while (0)

constexpr uint32_t kEyeW = 1200, kEyeH = 1000;  // unlike the stand-in's default 1680x1760
constexpr float kHz = 72.0f;
constexpr int64_t kPeriod = static_cast<int64_t>(1e9 / kHz);
constexpr int64_t kPoseTime = 1234567;  // the phase of the Quest's vsync, as the bridge reports it

using StandInFn = int (*)(unsigned *, unsigned *, unsigned *);

StandInFn StandIn() { return reinterpret_cast<StandInFn>(dlsym(RTLD_DEFAULT, "s2q_drm_stand_in")); }

int64_t Now() { return s2q::NowNs(); }

std::string ReadFile(const char *path) {
    std::string out;
    if (FILE *f = fopen(path, "rb")) {
        char buf[512];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
        fclose(f);
    }
    return out;
}

uint32_t PropId(int fd, uint32_t obj, uint32_t type, const char *name, uint64_t *value = nullptr) {
    drmModeObjectProperties *props = drmModeObjectGetProperties(fd, obj, type);
    if (!props) return 0;
    uint32_t id = 0;
    for (uint32_t i = 0; i < props->count_props && !id; i++) {
        drmModePropertyRes *p = drmModeGetProperty(fd, props->props[i]);
        if (p && !strcmp(p->name, name)) {
            id = p->prop_id;
            if (value) *value = props->prop_values[i];
        }
        drmModeFreeProperty(p);
    }
    drmModeFreeObjectProperties(props);
    return id;
}

bool WaitReadable(int fd, int ms) {
    pollfd p{fd, POLLIN, 0};
    return poll(&p, 1, ms) == 1 && (p.revents & POLLIN);
}

struct Events {
    int flips = 0, vblanks = 0, sequences = 0;
    unsigned flip_crtc = 0, flip_seq = 0;
    uint64_t flip_data = 0, vblank_data = 0, seq_data = 0, seq = 0;
    int64_t seq_ns = 0;
};
Events *g_events = nullptr;

void OnFlip(int, unsigned seq, unsigned, unsigned, unsigned crtc, void *data) {
    Events *e = g_events;
    e->flips++;
    e->flip_seq = seq;
    e->flip_crtc = crtc;
    e->flip_data = reinterpret_cast<uintptr_t>(data);
}

void OnVblank(int, unsigned, unsigned, unsigned, void *data) {
    g_events->vblanks++;
    g_events->vblank_data = reinterpret_cast<uintptr_t>(data);
}

void OnSequence(int, uint64_t seq, uint64_t ns, uint64_t data) {
    g_events->sequences++;
    g_events->seq = seq;
    g_events->seq_ns = static_cast<int64_t>(ns);
    g_events->seq_data = data;
}

int HandleEvents(int fd, Events *e) {
    drmEventContext ctx{};
    ctx.version = 4;
    ctx.vblank_handler = OnVblank;
    ctx.page_flip_handler2 = OnFlip;
    ctx.sequence_handler = OnSequence;
    g_events = e;
    return drmHandleEvent(fd, &ctx);
}

struct Dumb {
    uint32_t handle = 0, pitch = 0, fb = 0;
    uint64_t size = 0;
    uint8_t *map = nullptr;
};

Dumb MakeDumb(int fd, uint32_t w, uint32_t h, uint8_t fill) {
    Dumb d;
    CHECK_EQ(drmModeCreateDumbBuffer(fd, w, h, 32, 0, &d.handle, &d.pitch, &d.size), 0);
    CHECK(d.pitch >= w * 4);
    CHECK(d.size >= uint64_t(d.pitch) * h);
    uint64_t offset = 0;
    CHECK_EQ(drmModeMapDumbBuffer(fd, d.handle, &offset), 0);
    void *m = mmap(nullptr, d.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, static_cast<off_t>(offset));
    CHECK(m != MAP_FAILED);
    if (m != MAP_FAILED) {
        d.map = static_cast<uint8_t *>(m);
        memset(d.map, fill, d.size);
    }
    uint32_t handles[4] = {d.handle}, pitches[4] = {d.pitch}, offsets[4] = {0};
    uint64_t mods[4] = {DRM_FORMAT_MOD_LINEAR};
    CHECK_EQ(drmModeAddFB2WithModifiers(fd, w, h, DRM_FORMAT_XRGB8888, handles, pitches, offsets, mods, &d.fb,
                                        DRM_MODE_FB_MODIFIERS),
             0);
    return d;
}

// ------------------------------------------------------------------ child

void TestFiles() {
    struct stat st;
    CHECK_EQ(access("/dev/dri/card0", F_OK), 0);
    CHECK_EQ(stat("/dev/dri/card0", &st), 0);
    CHECK(S_ISCHR(st.st_mode));
    CHECK_EQ(major(st.st_rdev), 226);
    CHECK_EQ(minor(st.st_rdev), 0);
    CHECK_EQ(stat("//dev//dri/renderD128", &st), 0);
    CHECK_EQ(minor(st.st_rdev), 128);
    CHECK_EQ(lstat("/dev/char/226:0", &st), 0);
    CHECK(S_ISLNK(st.st_mode));
    CHECK_EQ(stat("/dev/char/226:0", &st), 0);
    CHECK(S_ISCHR(st.st_mode));

    // The paths libdrm takes through sysfs.
    CHECK_EQ(stat("/sys/dev/char/226:0/device/drm", &st), 0);
    char link[PATH_MAX] = {};
    CHECK(readlink("/sys/dev/char/226:0/device/subsystem", link, sizeof link - 1) > 0);
    CHECK(strstr(link, "/platform") != nullptr);
    char real[PATH_MAX];
    CHECK(realpath("/sys/dev/char/226:0", real) != nullptr);
    CHECK(!strcmp(real, "/sys/devices/platform/s2q-display/drm/card0"));
    const std::string uevent = ReadFile("/sys/dev/char/226:128/uevent");
    CHECK(uevent.find("DEVNAME=dri/renderD128") != std::string::npos);
    CHECK(ReadFile("/sys/class/drm/card0-DSI-1/status") == "connected\n");
    const std::string modes = ReadFile("/sys/class/drm/card0-DSI-1/modes");
    CHECK(modes == std::to_string(kEyeW * 2) + "x" + std::to_string(kEyeH) + "\n");
    CHECK_EQ(ReadFile("/sys/class/drm/card0-DSI-1/edid").size(), 128);

    // Other paths are left alone.
    CHECK_EQ(stat("/dev/null", &st), 0);
    CHECK(S_ISCHR(st.st_mode) && major(st.st_rdev) == 1 && minor(st.st_rdev) == 3);
    CHECK_EQ(stat("/", &st), 0);
    CHECK(S_ISDIR(st.st_mode));
}

void TestDiscovery() {
    drmDevicePtr devices[8];
    const int n = drmGetDevices2(0, devices, 8);
    CHECK_EQ(n, 1);
    if (n >= 1) {
        drmDevicePtr d = devices[0];
        CHECK_EQ(d->bustype, DRM_BUS_PLATFORM);
        CHECK(d->available_nodes & (1 << DRM_NODE_PRIMARY));
        CHECK(d->available_nodes & (1 << DRM_NODE_RENDER));
        CHECK(!strcmp(d->nodes[DRM_NODE_PRIMARY], "/dev/dri/card0"));
        CHECK(!strcmp(d->nodes[DRM_NODE_RENDER], "/dev/dri/renderD128"));
        CHECK(!strcmp(d->businfo.platform->fullname, "/soc/display-subsystem@s2q"));
        CHECK(d->deviceinfo.platform->compatible[0] &&
              !strcmp(d->deviceinfo.platform->compatible[0], "steam2quest,display"));
    }
    if (n > 0) drmFreeDevices(devices, n);
}

void TestDevice() {
    const int fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    CHECK(fd >= 0);
    if (fd < 0) return;
    struct stat st;
    CHECK_EQ(fstat(fd, &st), 0);
    CHECK(S_ISCHR(st.st_mode) && st.st_rdev == makedev(226, 0));

    drmDevicePtr dev = nullptr;
    CHECK_EQ(drmGetDevice2(fd, 0, &dev), 0);
    if (dev) {
        CHECK_EQ(dev->bustype, DRM_BUS_PLATFORM);
        drmFreeDevice(&dev);
    }
    char *name = drmGetDeviceNameFromFd2(fd);
    CHECK(name && !strcmp(name, "/dev/dri/card0"));
    free(name);
    name = drmGetRenderDeviceNameFromFd(fd);
    CHECK(name && !strcmp(name, "/dev/dri/renderD128"));
    free(name);
    CHECK_EQ(drmGetNodeTypeFromFd(fd), DRM_NODE_PRIMARY);
    char link[64] = {};
    CHECK(readlink(("/proc/self/fd/" + std::to_string(fd)).c_str(), link, sizeof link - 1) > 0);
    CHECK(!strcmp(link, "/dev/dri/card0"));

    drmVersionPtr v = drmGetVersion(fd);
    CHECK(v != nullptr);
    if (v) {
        CHECK(!strcmp(v->name, "msm"));
        CHECK_EQ(v->version_major, 1);
        drmFreeVersion(v);
    }
    char *busid = drmGetBusid(fd);
    CHECK(busid && !strcmp(busid, "s2q-display"));
    drmFreeBusid(busid);
    CHECK(drmIsMaster(fd));
    CHECK(drmIsKMS(fd));

    uint64_t cap = 0;
    CHECK(drmGetCap(fd, DRM_CAP_DUMB_BUFFER, &cap) == 0 && cap == 1);
    CHECK(drmGetCap(fd, DRM_CAP_TIMESTAMP_MONOTONIC, &cap) == 0 && cap == 1);
    CHECK(drmGetCap(fd, DRM_CAP_ADDFB2_MODIFIERS, &cap) == 0 && cap == 1);
    CHECK(drmGetCap(fd, DRM_CAP_PRIME, &cap) == 0 && cap == 3);
    CHECK(drmGetCap(fd, DRM_CAP_CRTC_IN_VBLANK_EVENT, &cap) == 0 && cap == 1);
    CHECK(drmGetCap(fd, 0x7777, &cap) != 0 && errno == EINVAL);

    // Before the atomic cap: no atomic-only properties, no primary plane.
    drmModeConnector *conn0 = nullptr;
    {
        drmModeRes *res = drmModeGetResources(fd);
        CHECK(res && res->count_connectors == 1 && res->count_crtcs == 1 && res->count_encoders == 1);
        if (res) conn0 = drmModeGetConnector(fd, res->connectors[0]);
        CHECK(conn0 != nullptr);
        if (conn0) CHECK_EQ(PropId(fd, conn0->connector_id, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID"), 0);
        drmModePlaneRes *planes = drmModeGetPlaneResources(fd);
        CHECK(planes && planes->count_planes == 0);
        drmModeFreePlaneResources(planes);
        drmModeFreeResources(res);
    }
    drmModeFreeConnector(conn0);

    CHECK_EQ(drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1), 0);
    CHECK_EQ(drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1), 0);

    drmModeRes *res = drmModeGetResources(fd);
    CHECK(res != nullptr);
    if (!res) return;
    const uint32_t crtc_id = res->crtcs[0], conn_id = res->connectors[0];
    drmModeConnector *conn = drmModeGetConnector(fd, conn_id);
    CHECK(conn != nullptr);
    if (!conn) return;
    CHECK_EQ(conn->connection, DRM_MODE_CONNECTED);
    CHECK_EQ(conn->connector_type, DRM_MODE_CONNECTOR_DSI);
    CHECK_EQ(conn->count_modes, 1);
    CHECK_EQ(conn->mmWidth, 130);
    const drmModeModeInfo mode = conn->modes[0];
    CHECK_EQ(mode.hdisplay, kEyeW * 2);
    CHECK_EQ(mode.vdisplay, kEyeH);
    CHECK_EQ(mode.vrefresh, 72);
    CHECK(mode.type & DRM_MODE_TYPE_PREFERRED);
    const double hz = mode.clock * 1000.0 / (double(mode.htotal) * mode.vtotal);
    CHECK(std::fabs(hz - kHz) < 0.1);

    uint64_t value = 0;
    CHECK(PropId(fd, conn_id, DRM_MODE_OBJECT_CONNECTOR, "non-desktop", &value) != 0);
    CHECK_EQ(value, 1);
    CHECK(PropId(fd, conn_id, DRM_MODE_OBJECT_CONNECTOR, "EDID", &value) != 0);
    drmModePropertyBlobRes *edid = drmModeGetPropertyBlob(fd, static_cast<uint32_t>(value));
    CHECK(edid && edid->length == 128);
    if (edid && edid->length == 128) {
        const uint8_t *e = static_cast<const uint8_t *>(edid->data);
        static const uint8_t header[8] = {0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0};
        CHECK(!memcmp(e, header, 8));
        CHECK(e[8] == (S2Q_EDID_VENDOR_ID >> 8) && e[9] == (S2Q_EDID_VENDOR_ID & 0xff));
        CHECK(e[10] == (S2Q_EDID_PRODUCT_ID & 0xff) && e[11] == (S2Q_EDID_PRODUCT_ID >> 8));
        unsigned sum = 0;
        for (int i = 0; i < 128; i++) sum += e[i];
        CHECK_EQ(sum % 256, 0);
        // The detailed timing is the mode.
        CHECK_EQ(e[54] | (e[55] << 8), mode.clock / 10);
        CHECK_EQ(e[56] | ((e[58] >> 4) << 8), mode.hdisplay);
        CHECK_EQ(e[59] | ((e[61] >> 4) << 8), mode.vdisplay);
        CHECK(memmem(e, 128, "Steam2Quest", 11) != nullptr);
        CHECK(ReadFile("/sys/class/drm/card0-DSI-1/edid") == std::string(reinterpret_cast<const char *>(e), 128));
    }
    drmModeFreePropertyBlob(edid);
    CHECK(PropId(fd, conn_id, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID") != 0);

    drmModeEncoder *enc = drmModeGetEncoder(fd, conn->encoders[0]);
    CHECK(enc && enc->encoder_type == DRM_MODE_ENCODER_DSI && enc->possible_crtcs == 1);
    drmModeFreeEncoder(enc);
    drmModeCrtc *crtc = drmModeGetCrtc(fd, crtc_id);
    CHECK(crtc && !crtc->mode_valid);
    drmModeFreeCrtc(crtc);

    drmModePlaneRes *planes = drmModeGetPlaneResources(fd);
    CHECK(planes && planes->count_planes == 1);
    const uint32_t plane_id = planes && planes->count_planes ? planes->planes[0] : 0;
    drmModeFreePlaneResources(planes);
    drmModePlane *plane = drmModeGetPlane(fd, plane_id);
    CHECK(plane && plane->possible_crtcs == 1 && plane->count_formats >= 4);
    bool xrgb = false;
    for (uint32_t i = 0; plane && i < plane->count_formats; i++) xrgb |= plane->formats[i] == DRM_FORMAT_XRGB8888;
    CHECK(xrgb);
    drmModeFreePlane(plane);
    CHECK(PropId(fd, plane_id, DRM_MODE_OBJECT_PLANE, "type", &value) != 0);
    CHECK_EQ(value, DRM_PLANE_TYPE_PRIMARY);
    CHECK(PropId(fd, plane_id, DRM_MODE_OBJECT_PLANE, "IN_FORMATS", &value) != 0);
    drmModePropertyBlobRes *fmts = drmModeGetPropertyBlob(fd, static_cast<uint32_t>(value));
    CHECK(fmts != nullptr);
    if (fmts) {
        drmModeFormatModifierIterator iter{};
        bool linear_xrgb = false;
        while (drmModeFormatModifierBlobIterNext(fmts, &iter))
            linear_xrgb |= iter.fmt == DRM_FORMAT_XRGB8888 && iter.mod == DRM_FORMAT_MOD_LINEAR;
        CHECK(linear_xrgb);
        drmModeFreePropertyBlob(fmts);
    }

    // A mode set, then page flips.
    const uint32_t w = mode.hdisplay, h = mode.vdisplay;
    Dumb a = MakeDumb(fd, w, h, 0x11), b = MakeDumb(fd, w, h, 0x22);
    uint32_t mode_blob = 0;
    CHECK_EQ(drmModeCreatePropertyBlob(fd, &mode, sizeof mode, &mode_blob), 0);
    const uint32_t p_conn_crtc = PropId(fd, conn_id, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID");
    const uint32_t p_mode = PropId(fd, crtc_id, DRM_MODE_OBJECT_CRTC, "MODE_ID");
    const uint32_t p_active = PropId(fd, crtc_id, DRM_MODE_OBJECT_CRTC, "ACTIVE");
    const uint32_t p_fence = PropId(fd, crtc_id, DRM_MODE_OBJECT_CRTC, "OUT_FENCE_PTR");
    const uint32_t p_fb = PropId(fd, plane_id, DRM_MODE_OBJECT_PLANE, "FB_ID");
    const uint32_t p_plane_crtc = PropId(fd, plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_ID");
    const char *geometry[] = {"SRC_X", "SRC_Y", "SRC_W", "SRC_H", "CRTC_X", "CRTC_Y", "CRTC_W", "CRTC_H"};
    const uint64_t geometry_values[] = {0, 0, uint64_t(w) << 16, uint64_t(h) << 16, 0, 0, w, h};
    auto modeset = [&](drmModeAtomicReq *req, uint32_t fb) {
        drmModeAtomicAddProperty(req, conn_id, p_conn_crtc, crtc_id);
        drmModeAtomicAddProperty(req, crtc_id, p_mode, mode_blob);
        drmModeAtomicAddProperty(req, crtc_id, p_active, 1);
        drmModeAtomicAddProperty(req, plane_id, p_fb, fb);
        drmModeAtomicAddProperty(req, plane_id, p_plane_crtc, crtc_id);
        for (int i = 0; i < 8; i++)
            drmModeAtomicAddProperty(req, plane_id, PropId(fd, plane_id, DRM_MODE_OBJECT_PLANE, geometry[i]),
                                     geometry_values[i]);
    };
    drmModeAtomicReq *req = drmModeAtomicAlloc();
    modeset(req, a.fb);
    CHECK_EQ(drmModeAtomicCommit(fd, req, 0, nullptr), -EINVAL);  // a mode set needs ALLOW_MODESET
    CHECK_EQ(drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr), 0);
    crtc = drmModeGetCrtc(fd, crtc_id);
    CHECK(crtc && !crtc->mode_valid);  // a test changes nothing
    drmModeFreeCrtc(crtc);
    CHECK_EQ(drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr), 0);
    drmModeAtomicFree(req);
    crtc = drmModeGetCrtc(fd, crtc_id);
    CHECK(crtc && crtc->mode_valid && crtc->buffer_id == a.fb && crtc->mode.hdisplay == w);
    drmModeFreeCrtc(crtc);

    // Unknown properties and immutable ones are refused.
    req = drmModeAtomicAlloc();
    drmModeAtomicAddProperty(req, conn_id, 9999, 1);
    CHECK_EQ(drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_TEST_ONLY, nullptr), -ENOENT);
    drmModeAtomicFree(req);
    req = drmModeAtomicAlloc();
    drmModeAtomicAddProperty(req, conn_id, PropId(fd, conn_id, DRM_MODE_OBJECT_CONNECTOR, "non-desktop"), 0);
    CHECK_EQ(drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_TEST_ONLY, nullptr), -EINVAL);
    drmModeAtomicFree(req);

    // A non-blocking flip with an event; a second one before it lands is EBUSY.
    req = drmModeAtomicAlloc();
    drmModeAtomicAddProperty(req, plane_id, p_fb, b.fb);
    const int64_t t0 = Now();
    CHECK_EQ(drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT,
                                 reinterpret_cast<void *>(0x1234)),
             0);
    CHECK_EQ(drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_NONBLOCK, nullptr), -EBUSY);
    drmModeAtomicFree(req);
    Events ev;
    CHECK(WaitReadable(fd, 1000));
    CHECK(Now() - t0 <= kPeriod + 50000000);
    CHECK_EQ(HandleEvents(fd, &ev), 0);
    CHECK_EQ(ev.flips, 1);
    CHECK_EQ(ev.flip_crtc, crtc_id);
    CHECK_EQ(ev.flip_data, 0x1234);

    // OUT_FENCE_PTR: a descriptor that becomes readable when the commit lands.
    int fence = -2;
    req = drmModeAtomicAlloc();
    drmModeAtomicAddProperty(req, plane_id, p_fb, a.fb);
    drmModeAtomicAddProperty(req, crtc_id, p_fence, reinterpret_cast<uintptr_t>(&fence));
    CHECK_EQ(drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_NONBLOCK, nullptr), 0);
    drmModeAtomicFree(req);
    CHECK(fence >= 0);
    if (fence >= 0) {
        CHECK(WaitReadable(fence, 1000));
        close(fence);
    }
    CHECK(!WaitReadable(fd, 0));  // no event was asked for

    // Legacy page flip.
    usleep(30000);
    CHECK_EQ(drmModePageFlip(fd, crtc_id, b.fb, DRM_MODE_PAGE_FLIP_EVENT, reinterpret_cast<void *>(0x99)), 0);
    CHECK(WaitReadable(fd, 1000));
    ev = Events();
    CHECK_EQ(HandleEvents(fd, &ev), 0);
    CHECK(ev.flips == 1 && ev.flip_data == 0x99);

    // Vblanks follow the bridge's refresh rate and the Quest's vsync phase.
    uint64_t seq = 0, ns = 0;
    CHECK_EQ(drmCrtcGetSequence(fd, crtc_id, &seq, &ns), 0);
    CHECK(seq > 0);
    int64_t phase = (static_cast<int64_t>(ns) - kPoseTime) % kPeriod;
    if (phase > kPeriod / 2) phase -= kPeriod;
    CHECK(std::llabs(phase) < 100000);
    drmVBlank vbl{};
    vbl.request.type = DRM_VBLANK_RELATIVE;
    vbl.request.sequence = 1;
    CHECK_EQ(drmWaitVBlank(fd, &vbl), 0);
    const uint32_t s1 = vbl.reply.sequence;
    const int64_t first = vbl.reply.tval_sec * 1000000LL + vbl.reply.tval_usec;
    memset(&vbl, 0, sizeof vbl);
    vbl.request.type = DRM_VBLANK_RELATIVE;
    vbl.request.sequence = 3;
    CHECK_EQ(drmWaitVBlank(fd, &vbl), 0);
    // Three on, or four if this thread missed one.
    CHECK(vbl.reply.sequence == s1 + 3 || vbl.reply.sequence == s1 + 4);
    const int64_t third = vbl.reply.tval_sec * 1000000LL + vbl.reply.tval_usec;
    const int64_t expect = (static_cast<int64_t>(vbl.reply.sequence) - s1) * kPeriod / 1000;
    CHECK(std::llabs((third - first) - expect) <= 2);
    memset(&vbl, 0, sizeof vbl);
    vbl.request.type = static_cast<drmVBlankSeqType>(DRM_VBLANK_RELATIVE | DRM_VBLANK_EVENT);
    vbl.request.sequence = 1;
    vbl.request.signal = 0x77;
    CHECK_EQ(drmWaitVBlank(fd, &vbl), 0);
    CHECK(WaitReadable(fd, 1000));
    ev = Events();
    CHECK_EQ(HandleEvents(fd, &ev), 0);
    CHECK(ev.vblanks == 1 && ev.vblank_data == 0x77);
    uint64_t queued = 0;
    CHECK_EQ(drmCrtcQueueSequence(fd, crtc_id, DRM_CRTC_SEQUENCE_RELATIVE, 2, &queued, 0x55), 0);
    CHECK(WaitReadable(fd, 1000));
    ev = Events();
    CHECK_EQ(HandleEvents(fd, &ev), 0);
    CHECK(ev.sequences == 1 && ev.seq == queued && ev.seq_data == 0x55);

    // PRIME: a buffer's descriptor, and back to the same handle.
    int prime = -1;
    CHECK_EQ(drmPrimeHandleToFD(fd, a.handle, DRM_CLOEXEC, &prime), 0);
    uint32_t back = 0;
    CHECK_EQ(drmPrimeFDToHandle(fd, prime, &back), 0);
    CHECK_EQ(back, a.handle);
    if (prime >= 0) {
        void *m = mmap(nullptr, a.size, PROT_READ, MAP_SHARED, prime, 0);
        CHECK(m != MAP_FAILED && static_cast<uint8_t *>(m)[100] == 0x11);
        if (m != MAP_FAILED) munmap(m, a.size);
        close(prime);
    }

    // Leases.
    uint32_t objects[] = {conn_id, crtc_id, plane_id};
    uint32_t lessee = 0;
    const int lease = drmModeCreateLease(fd, objects, 3, O_CLOEXEC, &lessee);
    CHECK(lease >= 0 && lessee > 0);
    uint32_t again = 0;
    CHECK(drmModeCreateLease(fd, objects, 3, O_CLOEXEC, &again) < 0);  // already leased
    drmModeLesseeListRes *lessees = drmModeListLessees(fd);
    CHECK(lessees && lessees->count == 1 && lessees->lessees[0] == lessee);
    drmFree(lessees);
    if (lease >= 0) {
        drmModeObjectListRes *leased = drmModeGetLease(lease);
        CHECK(leased && leased->count == 3);
        drmFree(leased);
        drmModeRes *lres = drmModeGetResources(lease);
        CHECK(lres && lres->count_connectors == 1 && lres->count_crtcs == 1);
        drmModeFreeResources(lres);
        CHECK(drmIsMaster(lease));
        CHECK_EQ(drmModeRevokeLease(fd, lessee), 0);
        lessees = drmModeListLessees(fd);
        CHECK(lessees && lessees->count == 0);
        drmFree(lessees);
        lres = drmModeGetResources(lease);
        CHECK(lres && lres->count_connectors == 0);
        drmModeFreeResources(lres);
        close(lease);
    }

    // Descriptors copied or opened again.
    const int copy = dup(fd);
    CHECK(copy >= 0);
    v = drmGetVersion(copy);
    CHECK(v && !strcmp(v->name, "msm"));
    drmFreeVersion(v);
    const int high = fcntl(fd, F_DUPFD_CLOEXEC, 200);
    CHECK(high >= 200);
    CHECK(drmIsMaster(high));
    close(high);
    close(copy);
    const int second = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    CHECK(second >= 0 && !drmIsMaster(second));
    CHECK_EQ(drmSetMaster(second), 0);
    CHECK(drmIsMaster(second) && !drmIsMaster(fd));
    CHECK_EQ(drmDropMaster(second), 0);
    CHECK_EQ(drmSetMaster(fd), 0);
    close(second);

    // The render node does no mode setting.
    const int render = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    CHECK(render >= 0);
    CHECK_EQ(drmGetNodeTypeFromFd(render), DRM_NODE_RENDER);
    v = drmGetVersion(render);
    CHECK(v != nullptr);
    drmFreeVersion(v);
    CHECK(drmModeGetResources(render) == nullptr);
    CHECK(!drmIsMaster(render));
    close(render);

    // Things it doesn't do.
    uint32_t syncobj = 0;
    CHECK(drmSyncobjCreate(fd, 0, &syncobj) < 0);
    CHECK(drmIoctl(fd, DRM_IOWR(DRM_COMMAND_BASE + 1, uint64_t), &value) < 0 && errno == EINVAL);
    errno = 0;
    CHECK(mmap(nullptr, 4096, PROT_READ, MAP_SHARED, fd, 0) == MAP_FAILED && errno == EINVAL);

    // Turning the display off.
    req = drmModeAtomicAlloc();
    drmModeAtomicAddProperty(req, conn_id, p_conn_crtc, 0);
    drmModeAtomicAddProperty(req, crtc_id, p_mode, 0);
    drmModeAtomicAddProperty(req, crtc_id, p_active, 0);
    drmModeAtomicAddProperty(req, plane_id, p_fb, 0);
    drmModeAtomicAddProperty(req, plane_id, p_plane_crtc, 0);
    CHECK_EQ(drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr), 0);
    drmModeAtomicFree(req);
    crtc = drmModeGetCrtc(fd, crtc_id);
    CHECK(crtc && !crtc->mode_valid);
    drmModeFreeCrtc(crtc);

    CHECK_EQ(drmModeRmFB(fd, a.fb), 0);
    CHECK_EQ(drmModeRmFB(fd, b.fb), 0);
    CHECK(drmModeRmFB(fd, b.fb) != 0);
    for (Dumb *d : {&a, &b}) {
        if (d->map) munmap(d->map, d->size);
        CHECK_EQ(drmModeDestroyDumbBuffer(fd, d->handle), 0);
    }
    CHECK_EQ(drmModeDestroyPropertyBlob(fd, mode_blob), 0);
    drmModeFreeConnector(conn);
    drmModeFreeResources(res);
    close(fd);
}

int Child() {
    StandInFn stand_in = StandIn();
    CHECK(stand_in != nullptr);
    unsigned maj = 0, primary = 1, render = 0;
    CHECK(stand_in && stand_in(&maj, &primary, &render) == 1);
    CHECK(maj == 226 && primary == 0 && render == 128);
    TestFiles();
    TestDiscovery();
    TestDevice();
    return g_failures ? 1 : 0;
}

// ----------------------------------------------------------------- parent

int Parent(char **argv) {
    // Loaded but not active here: nothing changes.
    StandInFn stand_in = StandIn();
    if (!stand_in) {
        fprintf(stderr, "libs2q_drm.so is not loaded (run this test through ctest)\n");
        return 1;
    }
    CHECK_EQ(stand_in(nullptr, nullptr, nullptr), 0);
    struct stat st;
    if (stat("/dev/dri/card0", &st) == 0) CHECK(st.st_ino != 20000);

    char dir[] = "/tmp/s2q-drm-test-XXXXXX";
    if (!mkdtemp(dir)) return 1;
    const std::string sock = std::string(dir) + "/bridge.sock", log = std::string(dir) + "/drm.log";
    s2q::BridgeServer server;
    s2q::ServerConfig cfg;
    cfg.socket_path = sock;
    cfg.display.eye_width = kEyeW;
    cfg.display.eye_height = kEyeH;
    cfg.display.refresh_hz = kHz;
    cfg.frame_slots = 0;
    std::string err;
    if (!server.Start(cfg, &err)) {
        fprintf(stderr, "bridge server: %s\n", err.c_str());
        return 1;
    }
    s2q_tracking tr{};
    tr.sample_time_ns = Now();
    tr.pose_time_ns = kPoseTime;
    tr.head.orientation[3] = 1.0f;
    tr.user_present = 1;
    server.PublishTracking(tr);

    const pid_t pid = fork();
    if (pid == 0) {
        setenv("S2Q_DRM_TEST_CHILD", "1", 1);
        setenv("S2Q_DRM_PROCESS", program_invocation_short_name, 1);
        setenv("S2Q_DRM_LOG", log.c_str(), 1);
        setenv("S2Q_BRIDGE_SOCKET", sock.c_str(), 1);
        setenv("TMPDIR", dir, 1);
        execv("/proc/self/exe", argv);
        _exit(127);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    server.Stop();
    printf("----- stand-in display log -----\n%s", ReadFile(log.c_str()).c_str());
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "the test process failed (status 0x%x)\n", status);
        g_failures++;
    }
    // The stand-in removes its files when its process exits.
    std::string left;
    if (DIR *d = opendir(dir)) {
        while (dirent *e = readdir(d))
            if (!strncmp(e->d_name, "s2q-drm-", 8)) left += e->d_name;
        closedir(d);
    }
    CHECK(left.empty());
    unlink(log.c_str());
    unlink(sock.c_str());
    rmdir(dir);
    printf("%s\n", g_failures ? "FAILED" : "PASSED");
    return g_failures ? 1 : 0;
}

}  // namespace

int main(int argc, char **argv) {
    (void)argc;
    const char *child = getenv("S2Q_DRM_TEST_CHILD");
    return child && *child ? Child() : Parent(argv);
}
