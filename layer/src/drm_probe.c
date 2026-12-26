/* s2q-drm-probe: what a program sees of a DRM display device through the
 * kernel's interface alone (no libdrm): the device node, its driver, the
 * first connected connector and its mode, and the vblank clock. The session
 * runs it inside the guest to check the stand-in display:
 *
 *   S2Q_DRM_PROCESS=s2q-drm-probe LD_PRELOAD=.../libs2q_drm.so s2q-drm-probe
 *
 * It prints one line, such as
 *
 *   /dev/dri/card0: 226:0, msm 1.12.0; DSI-1 connected, 2400x1000 at 72.00 Hz; vblank every 13.9 ms
 *
 * and exits 0 if it found a connected connector with a mode, 1 if not.
 *
 * With --hold it then keeps the device open and waits for vblanks until it
 * is killed, whatever it found, as a compositor would: the PRoot integration
 * test runs it as SteamVR's vrcompositor.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

static int Ioctl(int fd, unsigned long request, void *arg) {
    int r;
    do r = ioctl(fd, request, arg);
    while (r == -1 && (errno == EINTR || errno == EAGAIN));
    return r;
}

static const char *ConnectorType(uint32_t type) {
    switch (type) {
    case DRM_MODE_CONNECTOR_VGA: return "VGA";
    case DRM_MODE_CONNECTOR_DVII: return "DVI-I";
    case DRM_MODE_CONNECTOR_DVID: return "DVI-D";
    case DRM_MODE_CONNECTOR_LVDS: return "LVDS";
    case DRM_MODE_CONNECTOR_DisplayPort: return "DP";
    case DRM_MODE_CONNECTOR_HDMIA: return "HDMI-A";
    case DRM_MODE_CONNECTOR_HDMIB: return "HDMI-B";
    case DRM_MODE_CONNECTOR_eDP: return "eDP";
    case DRM_MODE_CONNECTOR_VIRTUAL: return "Virtual";
    case DRM_MODE_CONNECTOR_DSI: return "DSI";
    case DRM_MODE_CONNECTOR_DPI: return "DPI";
    case DRM_MODE_CONNECTOR_WRITEBACK: return "Writeback";
    default: return "Unknown";
    }
}

static double NowMs(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}

static int WaitVblank(int fd) {
    union drm_wait_vblank vb;
    memset(&vb, 0, sizeof vb);
    vb.request.type = _DRM_VBLANK_RELATIVE;
    vb.request.sequence = 1;
    return Ioctl(fd, DRM_IOCTL_WAIT_VBLANK, &vb);
}

/* The line so far, and what is added to it. */
static char g_line[1024];

static void Add(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void Add(const char *fmt, ...) {
    const size_t used = strlen(g_line);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_line + used, sizeof g_line - used, fmt, ap);
    va_end(ap);
}

/* Fills in the connector's modes; 0 if it has none or the call fails. */
static struct drm_mode_modeinfo *Modes(int fd, uint32_t id, struct drm_mode_get_connector *c) {
    memset(c, 0, sizeof *c);
    c->connector_id = id;
    if (Ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, c) != 0 || c->count_modes == 0) return NULL;
    /* All of them or none: the kernel copies modes only if they all fit. */
    const uint32_t n = c->count_modes;
    struct drm_mode_modeinfo *modes = calloc(n, sizeof *modes);
    if (!modes) return NULL;
    memset(c, 0, sizeof *c);
    c->connector_id = id;
    c->count_modes = n;
    c->modes_ptr = (uintptr_t)modes;
    if (Ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, c) != 0 || c->count_modes == 0 || c->count_modes > n) {
        free(modes);
        return NULL;
    }
    return modes;
}

/* What the device shows; 0 if a connected connector has a mode. */
static int Probe(int fd, const char *path) {
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISCHR(st.st_mode)) {
        Add("%s: not a character device", path);
        return 1;
    }
    Add("%s: %u:%u", path, major(st.st_rdev), minor(st.st_rdev));

    char name[64] = "";
    struct drm_version v;
    memset(&v, 0, sizeof v);
    v.name = name;
    v.name_len = sizeof name - 1;
    if (Ioctl(fd, DRM_IOCTL_VERSION, &v) != 0) {
        Add(", DRM_IOCTL_VERSION: %s", strerror(errno));
        return 1;
    }
    name[v.name_len < sizeof name ? v.name_len : sizeof name - 1] = 0;
    Add(", %s %d.%d.%d", name, v.version_major, v.version_minor, v.version_patchlevel);

    struct drm_mode_card_res res;
    memset(&res, 0, sizeof res);
    if (Ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) != 0) {
        Add("; not a display device (%s)", strerror(errno));
        return 1;
    }
    const uint32_t n = res.count_connectors;
    uint32_t *ids = calloc(n ? n : 1, sizeof *ids);
    if (!ids) return 1;
    memset(&res, 0, sizeof res);
    res.count_connectors = n;
    res.connector_id_ptr = (uintptr_t)ids;
    if (n == 0 || Ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) != 0) {
        Add("; no connectors");
        free(ids);
        return 1;
    }
    /* The kernel fills in as many as there is room for. */
    const uint32_t listed = res.count_connectors < n ? res.count_connectors : n;

    int found = 0;
    for (uint32_t i = 0; i < listed && !found; i++) {
        struct drm_mode_get_connector c;
        struct drm_mode_modeinfo *modes = Modes(fd, ids[i], &c);
        if (!modes) continue;
        if (c.connection == 1 /* connected */) {
            const struct drm_mode_modeinfo *m = &modes[0];
            for (uint32_t k = 0; k < c.count_modes; k++)
                if (modes[k].type & DRM_MODE_TYPE_PREFERRED) {
                    m = &modes[k];
                    break;
                }
            const double hz = m->htotal && m->vtotal ? m->clock * 1000.0 / ((double)m->htotal * m->vtotal) : m->vrefresh;
            Add("; %s-%u connected, %ux%u at %.2f Hz", ConnectorType(c.connector_type), c.connector_type_id,
                m->hdisplay, m->vdisplay, hz);
            found = 1;
        }
        free(modes);
    }
    free(ids);
    if (!found) {
        Add("; no connected connector with a mode (%u connectors)", n);
        return 1;
    }

    /* The first wait lines up with a vblank; then five intervals. */
    if (WaitVblank(fd) != 0) {
        Add("; DRM_IOCTL_WAIT_VBLANK: %s", strerror(errno));
        return 0;
    }
    const double t0 = NowMs();
    for (int i = 0; i < 5; i++) {
        if (WaitVblank(fd) != 0) {
            Add("; DRM_IOCTL_WAIT_VBLANK: %s", strerror(errno));
            return 0;
        }
    }
    Add("; vblank every %.1f ms", (NowMs() - t0) / 5);
    return 0;
}

int main(int argc, char **argv) {
    int hold = 0;
    const char *path = "/dev/dri/card0";
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--hold")) {
            hold = 1;
        } else if (argv[i][0] != '-') {
            path = argv[i];
        } else {
            fprintf(stderr, "usage: %s [--hold] [DEVICE]\n", argv[0]);
            return 2;
        }
    }
    int rc = 1;
    const int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0)
        Add("%s: %s", path, strerror(errno));
    else
        rc = Probe(fd, path);
    printf("%s\n", g_line);
    fflush(stdout);
    if (!hold) return rc;
    for (;;) {
        if (fd < 0 || WaitVblank(fd) != 0) sleep(1);
    }
}
