/* The stand-in display's view of the file system, in the processes that
 * look for the headset's display (vrcompositor and vrserver; S2Q_DRM_PROCESS
 * names others).
 *
 * Loaded with LD_PRELOAD into every SteamVR process, it stays inert except in
 * those. There it writes a small tree of files the way the kernel lays out
 * a DRM device in /dev and /sys (drm_device.cpp's s2q_drm_build_tree), sends
 * every path under /dev/dri, /sys/class/drm, /sys/dev/char/226:* and the
 * device's own sysfs directory into that tree, and turns opens of its two
 * device nodes into descriptors of the device drm_device.cpp emulates. libdrm
 * then finds a platform device with a primary and a render node, and every
 * stat, readlink and directory listing it does agrees with that.
 *
 * Plain files stand in for the nodes; stat reports them as character devices
 * 226:0 and 226:128.
 *
 * Built without _FORTIFY_SOURCE, which would turn these definitions into its
 * own inline wrappers.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "drm_internal.h"

#define EXPORT __attribute__((visibility("default")))

/* ---------------------------------------------------------- libc itself */

static void *Resolve(void **slot, const char *name) {
    void *p = __atomic_load_n(slot, __ATOMIC_RELAXED);
    if (!p) {
        p = dlsym(RTLD_NEXT, name);
        __atomic_store_n(slot, p, __ATOMIC_RELAXED);
    }
    return p;
}

/* REAL(name) is libc's name(), typed like ours. */
#define REAL_DECL(ret, name, args) \
    static ret(*real_##name) args; \
    static ret(*Real_##name(void)) args { return (ret(*) args)Resolve((void **)&real_##name, #name); }
#define REAL(name) (Real_##name())

REAL_DECL(int, openat, (int, const char *, int, ...))
REAL_DECL(FILE *, fopen, (const char *, const char *))
REAL_DECL(FILE *, fopen64, (const char *, const char *))
REAL_DECL(DIR *, opendir, (const char *))
REAL_DECL(int, scandir,
          (const char *, struct dirent ***, int (*)(const struct dirent *),
           int (*)(const struct dirent **, const struct dirent **)))
REAL_DECL(int, scandir64,
          (const char *, struct dirent64 ***, int (*)(const struct dirent64 *),
           int (*)(const struct dirent64 **, const struct dirent64 **)))
REAL_DECL(int, glob, (const char *, int, int (*)(const char *, int), glob_t *))
REAL_DECL(int, glob64, (const char *, int, int (*)(const char *, int), glob64_t *))
REAL_DECL(int, statx, (int, const char *, int, unsigned, struct statx *))
REAL_DECL(int, faccessat, (int, const char *, int, int))
REAL_DECL(ssize_t, readlinkat, (int, const char *, char *, size_t))
REAL_DECL(char *, realpath, (const char *, char *))
REAL_DECL(int, inotify_add_watch, (int, const char *, uint32_t))
REAL_DECL(int, ioctl, (int, unsigned long, ...))
REAL_DECL(void *, mmap, (void *, size_t, int, int, int, off_t))
REAL_DECL(int, close, (int))
REAL_DECL(int, close_range, (unsigned, unsigned, int))
REAL_DECL(void, closefrom, (int))
REAL_DECL(int, dup, (int))
REAL_DECL(int, dup2, (int, int))
REAL_DECL(int, dup3, (int, int, int))
REAL_DECL(int, fcntl, (int, int, ...))
REAL_DECL(int, fcntl64, (int, int, ...))

/* stat goes straight to the kernel: libc's stat functions have changed names
 * over the years (__xstat before glibc 2.33), and this way it doesn't matter
 * which ones the libc underneath has. */
static int SysFstatat(int dirfd, const char *path, struct stat *st, int flags) {
    return (int)syscall(SYS_newfstatat, dirfd, path, st, flags);
}

static int SysFstat(int fd, struct stat *st) { return (int)syscall(SYS_fstat, fd, st); }

int s2q_real_close(int fd) { return REAL(close) ? REAL(close)(fd) : (int)syscall(SYS_close, fd); }

int s2q_real_fstat(int fd, struct stat *st) { return SysFstat(fd, st); }

int s2q_real_dupfd(int fd, int cloexec) {
    return REAL(fcntl)(fd, cloexec ? F_DUPFD_CLOEXEC : F_DUPFD, 0);
}

void *s2q_real_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off) {
    return REAL(mmap)(addr, len, prot, flags, fd, off);
}

/* ------------------------------------------------------------- logging */

static int g_log_fd = -1;

void s2q_drm_log(const char *fmt, ...) {
    char line[1024];
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    int n = snprintf(line, sizeof line, "[s2q-drm %d %ld.%03ld] ", (int)getpid(), (long)ts.tv_sec,
                     ts.tv_nsec / 1000000);
    va_list ap;
    va_start(ap, fmt);
    int m = vsnprintf(line + n, sizeof line - (size_t)n - 1, fmt, ap);
    va_end(ap);
    if (m < 0) m = 0;
    n += m;
    if ((size_t)n > sizeof line - 2) n = (int)sizeof line - 2;
    line[n++] = '\n';
    ssize_t w = write(g_log_fd >= 0 ? g_log_fd : 2, line, (size_t)n);
    (void)w;
}

static void OpenLog(void) {
    const char *path = getenv("S2Q_DRM_LOG");
    if (!path || !*path) path = getenv("S2Q_CAPTURE_LOG");
    if (path && *path) g_log_fd = REAL(openat)(AT_FDCWD, path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
}

/* --------------------------------------------------------- the tree */

static int g_active;     /* this process has the stand-in display */
static pid_t g_owner;    /* the process that made the tree */
static char g_root[256]; /* the tree, e.g. /tmp/s2q-drm-123-AbCdEf */
static size_t g_root_len;
static dev_t g_node_dev; /* the files standing in for the two nodes */
static ino_t g_node_ino[2];

/* The paths that lead into the tree. */
static const char *const kVirtual[] = {
    "/dev/dri",
    "/dev/char/226:0",
    "/dev/char/226:128",
    "/sys/class/drm",
    "/sys/dev/char/226:0",
    "/sys/dev/char/226:128",
    "/sys/devices/platform/s2q-display",
};

/* path, or the same path inside the tree (in buf) if it's one of ours. */
static const char *Redirect(const char *path, char *buf, size_t size) {
    if (!g_active || !path || path[0] != '/') return path;
    /* Tolerate repeated slashes: compare a copy with them squeezed. */
    char norm[PATH_MAX];
    size_t n = 0;
    for (const char *p = path; *p && n < sizeof norm - 1; p++)
        if (!(p[0] == '/' && n && norm[n - 1] == '/')) norm[n++] = *p;
    norm[n] = 0;
    for (size_t i = 0; i < sizeof kVirtual / sizeof kVirtual[0]; i++) {
        const size_t len = strlen(kVirtual[i]);
        if (strncmp(norm, kVirtual[i], len) == 0 && (norm[len] == 0 || norm[len] == '/')) {
            if (g_root_len + n + 1 > size) return path;
            memcpy(buf, g_root, g_root_len);
            memcpy(buf + g_root_len, norm, n + 1);
            return buf;
        }
    }
    return path;
}

static int InTree(const char *path) {
    return g_active && path && strncmp(path, g_root, g_root_len) == 0 &&
           (path[g_root_len] == 0 || path[g_root_len] == '/');
}

/* Takes the tree's location off a path that came back from libc. */
static void StripRoot(char *path) {
    if (!InTree(path)) return;
    if (path[g_root_len] == 0) {
        strcpy(path, "/");
        return;
    }
    memmove(path, path + g_root_len, strlen(path + g_root_len) + 1);
}

/* 0 or 128 if st is one of the tree's node files, else -1. */
static int NodeMinor(const struct stat *st) {
    if (!g_active || st->st_dev != g_node_dev) return -1;
    if (st->st_ino == g_node_ino[0]) return S2Q_DRM_PRIMARY_MINOR;
    if (st->st_ino == g_node_ino[1]) return S2Q_DRM_RENDER_MINOR;
    return -1;
}

static void PatchStat(struct stat *st) {
    const int minor = NodeMinor(st);
    if (minor >= 0) s2q_drm_fill_stat(minor, st);
}

static int Wanted(void) {
    const char *on = getenv("S2Q_DRM");
    if (on && !strcmp(on, "0")) return 0;
    const char *want = getenv("S2Q_DRM_PROCESS");
    if (!want || !*want) want = "vrcompositor,vrserver";
    const char *me = program_invocation_short_name;
    for (const char *p = want; *p;) {
        const char *end = strchr(p, ',');
        const size_t len = end ? (size_t)(end - p) : strlen(p);
        if ((len == 1 && *p == '*') || (len == strlen(me) && !strncmp(p, me, len))) return 1;
        if (!end) break;
        p = end + 1;
    }
    return 0;
}

static void RemoveTree(void) {
    if (!g_root_len || getpid() != g_owner) return;  /* not in forked children */
    /* Everything in it is ours: delete deepest first, never following links. */
    static const char *const files[] = {
        "/dev/dri/by-path/platform-s2q-display-card",
        "/dev/dri/by-path/platform-s2q-display-render",
        "/dev/dri/by-path",
        "/dev/dri/card0",
        "/dev/dri/renderD128",
        "/dev/char/226:0",
        "/dev/char/226:128",
        "/dev/char",
        "/dev/dri",
        "/dev",
    };
    char p[PATH_MAX];
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
        snprintf(p, sizeof p, "%s%s", g_root, files[i]);
        if (unlink(p) != 0) rmdir(p);
    }
    /* /sys: walk it bottom-up. */
    snprintf(p, sizeof p, "%s/sys", g_root);
    char *stack[64];
    int depth = 0;
    stack[depth++] = strdup(p);
    while (depth > 0) {
        char *dir = stack[depth - 1];
        DIR *d = REAL(opendir)(dir);
        int pushed = 0;
        if (d) {
            struct dirent *e;
            while ((e = readdir(d))) {
                if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
                char child[PATH_MAX];
                snprintf(child, sizeof child, "%s/%s", dir, e->d_name);
                if (e->d_type == DT_DIR && depth < 64) {
                    stack[depth++] = strdup(child);
                    pushed = 1;
                    break;
                }
                unlink(child);
            }
            closedir(d);
        }
        if (!pushed) {
            rmdir(dir);
            free(dir);
            depth--;
        }
    }
    rmdir(g_root);
}

static void Activate(void) {
    OpenLog();
    const char *tmp = getenv("TMPDIR");
    if (!tmp || tmp[0] != '/' || strlen(tmp) > 128) tmp = "/tmp";
    snprintf(g_root, sizeof g_root, "%s/s2q-drm-%d-XXXXXX", tmp, (int)getpid());
    if (!mkdtemp(g_root)) {
        s2q_drm_log("can't make the stand-in display's files under %s: %s; it is off", tmp, strerror(errno));
        return;
    }
    g_root_len = strlen(g_root);
    g_owner = getpid();
    if (s2q_drm_build_tree(g_root) != 0) {
        s2q_drm_log("can't write the stand-in display's files under %s: %s; it is off", g_root, strerror(errno));
        RemoveTree();
        return;
    }
    char p[PATH_MAX];
    struct stat st;
    snprintf(p, sizeof p, "%s/dev/dri/card0", g_root);
    if (SysFstatat(AT_FDCWD, p, &st, 0) != 0) {
        RemoveTree();
        return;
    }
    g_node_dev = st.st_dev;
    g_node_ino[0] = st.st_ino;
    snprintf(p, sizeof p, "%s/dev/dri/renderD128", g_root);
    if (SysFstatat(AT_FDCWD, p, &st, 0) != 0 || st.st_dev != g_node_dev) {
        RemoveTree();
        return;
    }
    g_node_ino[1] = st.st_ino;
    atexit(RemoveTree);
    __atomic_store_n(&g_active, 1, __ATOMIC_RELEASE);
    s2q_drm_log("stand-in display active in %s: /dev/dri/card0 and renderD128, files in %s",
                program_invocation_short_name, g_root);
}

__attribute__((constructor)) static void Init(void) {
    if (Wanted()) Activate();
}

/* For the capture layer (found with dlsym): whether the stand-in display runs
 * in this process, and its device numbers. */
EXPORT int s2q_drm_stand_in(unsigned *major, unsigned *primary_minor, unsigned *render_minor) {
    if (!g_active) return 0;
    if (major) *major = S2Q_DRM_MAJOR;
    if (primary_minor) *primary_minor = S2Q_DRM_PRIMARY_MINOR;
    if (render_minor) *render_minor = S2Q_DRM_RENDER_MINOR;
    return 1;
}

/* --------------------------------------------------------------- open */

static int Open(int dirfd, const char *path, int flags, mode_t mode) {
    if (!g_active || !path) return REAL(openat)(dirfd, path, flags, mode);
    char buf[PATH_MAX];
    const char *p = Redirect(path, buf, sizeof buf);
    const int fd = REAL(openat)(dirfd, p, flags, mode);
    if (fd < 0 || (flags & (O_PATH | O_DIRECTORY))) return fd;
    /* Only paths that can lead into the tree can be one of its nodes. */
    if (p == path && path[0] == '/' && !InTree(path)) return fd;
    struct stat st;
    if (SysFstat(fd, &st) != 0) return fd;
    const int minor = NodeMinor(&st);
    if (minor < 0) return fd;
    s2q_real_close(fd);
    return s2q_drm_open(minor, flags);
}

static mode_t ModeArg(int flags, va_list ap) {
    return (flags & O_CREAT) || (flags & O_TMPFILE) == O_TMPFILE ? (mode_t)va_arg(ap, int) : 0;
}

EXPORT int open(const char *path, int flags, ...) {
    va_list ap;
    va_start(ap, flags);
    const mode_t mode = ModeArg(flags, ap);
    va_end(ap);
    return Open(AT_FDCWD, path, flags, mode);
}

EXPORT int open64(const char *path, int flags, ...) {
    va_list ap;
    va_start(ap, flags);
    const mode_t mode = ModeArg(flags, ap);
    va_end(ap);
    return Open(AT_FDCWD, path, flags, mode);
}

EXPORT int openat(int dirfd, const char *path, int flags, ...) {
    va_list ap;
    va_start(ap, flags);
    const mode_t mode = ModeArg(flags, ap);
    va_end(ap);
    return Open(dirfd, path, flags, mode);
}

EXPORT int openat64(int dirfd, const char *path, int flags, ...) {
    va_list ap;
    va_start(ap, flags);
    const mode_t mode = ModeArg(flags, ap);
    va_end(ap);
    return Open(dirfd, path, flags, mode);
}

/* What _FORTIFY_SOURCE builds call instead. */
EXPORT int __open_2(const char *path, int flags) { return Open(AT_FDCWD, path, flags, 0); }
EXPORT int __open64_2(const char *path, int flags) { return Open(AT_FDCWD, path, flags, 0); }
EXPORT int __openat_2(int dirfd, const char *path, int flags) { return Open(dirfd, path, flags, 0); }
EXPORT int __openat64_2(int dirfd, const char *path, int flags) { return Open(dirfd, path, flags, 0); }

EXPORT FILE *fopen(const char *path, const char *mode) {
    char buf[PATH_MAX];
    return REAL(fopen)(Redirect(path, buf, sizeof buf), mode);
}

EXPORT FILE *fopen64(const char *path, const char *mode) {
    char buf[PATH_MAX];
    return (REAL(fopen64) ? REAL(fopen64) : REAL(fopen))(Redirect(path, buf, sizeof buf), mode);
}

/* -------------------------------------------------------- directories */

EXPORT DIR *opendir(const char *path) {
    char buf[PATH_MAX];
    return REAL(opendir)(Redirect(path, buf, sizeof buf));
}

EXPORT int scandir(const char *path, struct dirent ***list, int (*filter)(const struct dirent *),
                   int (*compar)(const struct dirent **, const struct dirent **)) {
    char buf[PATH_MAX];
    return REAL(scandir)(Redirect(path, buf, sizeof buf), list, filter, compar);
}

EXPORT int scandir64(const char *path, struct dirent64 ***list, int (*filter)(const struct dirent64 *),
                     int (*compar)(const struct dirent64 **, const struct dirent64 **)) {
    char buf[PATH_MAX];
    return REAL(scandir64)(Redirect(path, buf, sizeof buf), list, filter, compar);
}

EXPORT int glob(const char *pattern, int flags, int (*errfunc)(const char *, int), glob_t *g) {
    char buf[PATH_MAX];
    const char *p = Redirect(pattern, buf, sizeof buf);
    const int r = REAL(glob)(p, flags, errfunc, g);
    if (p != pattern && (r == 0 || r == GLOB_NOMATCH) && g->gl_pathv)
        for (size_t i = 0; i < g->gl_pathc; i++)
            if (g->gl_pathv[g->gl_offs + i]) StripRoot(g->gl_pathv[g->gl_offs + i]);
    return r;
}

EXPORT int glob64(const char *pattern, int flags, int (*errfunc)(const char *, int), glob64_t *g) {
    char buf[PATH_MAX];
    const char *p = Redirect(pattern, buf, sizeof buf);
    const int r = REAL(glob64)(p, flags, errfunc, g);
    if (p != pattern && (r == 0 || r == GLOB_NOMATCH) && g->gl_pathv)
        for (size_t i = 0; i < g->gl_pathc; i++)
            if (g->gl_pathv[g->gl_offs + i]) StripRoot(g->gl_pathv[g->gl_offs + i]);
    return r;
}

EXPORT int inotify_add_watch(int fd, const char *path, uint32_t mask) {
    char buf[PATH_MAX];
    return REAL(inotify_add_watch)(fd, Redirect(path, buf, sizeof buf), mask);
}

/* ---------------------------------------------------------------- stat */

static int Fstat(int fd, struct stat *st) {
    if (g_active) {
        const int minor = s2q_drm_minor_of(fd);
        if (minor >= 0) {
            s2q_drm_fill_stat(minor, st);
            return 0;
        }
    }
    const int r = SysFstat(fd, st);
    if (r == 0) PatchStat(st);
    return r;
}

static int Fstatat(int dirfd, const char *path, struct stat *st, int flags) {
    if ((flags & AT_EMPTY_PATH) && path && !*path) return Fstat(dirfd, st);
    char buf[PATH_MAX];
    const int r = SysFstatat(dirfd, Redirect(path, buf, sizeof buf), st, flags);
    if (r == 0) PatchStat(st);
    return r;
}

EXPORT int stat(const char *path, struct stat *st) { return Fstatat(AT_FDCWD, path, st, 0); }
EXPORT int stat64(const char *path, struct stat64 *st) { return Fstatat(AT_FDCWD, path, (struct stat *)st, 0); }
EXPORT int lstat(const char *path, struct stat *st) {
    return Fstatat(AT_FDCWD, path, st, AT_SYMLINK_NOFOLLOW);
}
EXPORT int lstat64(const char *path, struct stat64 *st) {
    return Fstatat(AT_FDCWD, path, (struct stat *)st, AT_SYMLINK_NOFOLLOW);
}
EXPORT int fstat(int fd, struct stat *st) { return Fstat(fd, st); }
EXPORT int fstat64(int fd, struct stat64 *st) { return Fstat(fd, (struct stat *)st); }
EXPORT int fstatat(int dirfd, const char *path, struct stat *st, int flags) {
    return Fstatat(dirfd, path, st, flags);
}
EXPORT int fstatat64(int dirfd, const char *path, struct stat64 *st, int flags) {
    return Fstatat(dirfd, path, (struct stat *)st, flags);
}

/* The names programs built against glibc before 2.33 call. On the 64-bit
 * targets here every version of struct stat has the kernel's layout. */
EXPORT int __xstat(int ver, const char *path, struct stat *st) { return Fstatat(AT_FDCWD, path, st, 0); }
EXPORT int __xstat64(int ver, const char *path, struct stat64 *st) {
    return Fstatat(AT_FDCWD, path, (struct stat *)st, 0);
}
EXPORT int __lxstat(int ver, const char *path, struct stat *st) {
    return Fstatat(AT_FDCWD, path, st, AT_SYMLINK_NOFOLLOW);
}
EXPORT int __lxstat64(int ver, const char *path, struct stat64 *st) {
    return Fstatat(AT_FDCWD, path, (struct stat *)st, AT_SYMLINK_NOFOLLOW);
}
EXPORT int __fxstat(int ver, int fd, struct stat *st) { return Fstat(fd, st); }
EXPORT int __fxstat64(int ver, int fd, struct stat64 *st) { return Fstat(fd, (struct stat *)st); }
EXPORT int __fxstatat(int ver, int dirfd, const char *path, struct stat *st, int flags) {
    return Fstatat(dirfd, path, st, flags);
}
EXPORT int __fxstatat64(int ver, int dirfd, const char *path, struct stat64 *st, int flags) {
    return Fstatat(dirfd, path, (struct stat *)st, flags);
}

static void FillStatx(const struct stat *st, unsigned mask, struct statx *x) {
    memset(x, 0, sizeof *x);
    (void)mask;
    x->stx_mask = STATX_BASIC_STATS;
    x->stx_blksize = (uint32_t)st->st_blksize;
    x->stx_nlink = (uint32_t)st->st_nlink;
    x->stx_uid = st->st_uid;
    x->stx_gid = st->st_gid;
    x->stx_mode = (uint16_t)st->st_mode;
    x->stx_ino = st->st_ino;
    x->stx_size = (uint64_t)st->st_size;
    x->stx_blocks = (uint64_t)st->st_blocks;
    x->stx_atime.tv_sec = st->st_atim.tv_sec;
    x->stx_mtime.tv_sec = st->st_mtim.tv_sec;
    x->stx_ctime.tv_sec = st->st_ctim.tv_sec;
    x->stx_rdev_major = major(st->st_rdev);
    x->stx_rdev_minor = minor(st->st_rdev);
    x->stx_dev_major = major(st->st_dev);
    x->stx_dev_minor = minor(st->st_dev);
}

static int SysStatx(int dirfd, const char *path, int flags, unsigned mask, struct statx *x) {
    if (REAL(statx)) return REAL(statx)(dirfd, path, flags, mask, x);
#ifdef SYS_statx
    return (int)syscall(SYS_statx, dirfd, path, flags, mask, x);
#else
    errno = ENOSYS;
    return -1;
#endif
}

EXPORT int statx(int dirfd, const char *path, int flags, unsigned mask, struct statx *x) {
    if (!g_active) return SysStatx(dirfd, path, flags, mask, x);
    if ((flags & AT_EMPTY_PATH) && path && !*path) {
        const int minor = s2q_drm_minor_of(dirfd);
        if (minor >= 0) {
            struct stat st;
            s2q_drm_fill_stat(minor, &st);
            FillStatx(&st, mask, x);
            return 0;
        }
    }
    char buf[PATH_MAX];
    const int r = SysStatx(dirfd, Redirect(path, buf, sizeof buf), flags, mask, x);
    if (r == 0 && makedev(x->stx_dev_major, x->stx_dev_minor) == g_node_dev &&
        (x->stx_ino == g_node_ino[0] || x->stx_ino == g_node_ino[1])) {
        struct stat st;
        s2q_drm_fill_stat(x->stx_ino == g_node_ino[0] ? S2Q_DRM_PRIMARY_MINOR : S2Q_DRM_RENDER_MINOR, &st);
        FillStatx(&st, mask, x);
    }
    return r;
}

/* -------------------------------------------------------------- access */

static int Access(int dirfd, const char *path, int mode, int flags) {
    char buf[PATH_MAX];
    return REAL(faccessat)(dirfd, Redirect(path, buf, sizeof buf), mode, flags);
}

EXPORT int access(const char *path, int mode) { return Access(AT_FDCWD, path, mode, 0); }
EXPORT int faccessat(int dirfd, const char *path, int mode, int flags) { return Access(dirfd, path, mode, flags); }
EXPORT int euidaccess(const char *path, int mode) { return Access(AT_FDCWD, path, mode, AT_EACCESS); }
EXPORT int eaccess(const char *path, int mode) { return Access(AT_FDCWD, path, mode, AT_EACCESS); }

/* ---------------------------------------------------- links and names */

/* A decimal number at *p (advancing p), or -1. Not strtol: with glibc 2.38's
 * headers that becomes __isoc23_strtol, which older guests' libc lacks. */
static long Number(const char **p) {
    long n = 0;
    const char *s = *p;
    if (*s < '0' || *s > '9') return -1;
    for (; *s >= '0' && *s <= '9'; s++) {
        if (n > (INT_MAX - 9) / 10) return -1;
        n = n * 10 + (*s - '0');
    }
    *p = s;
    return n;
}

/* The fd number in /proc/self/fd/N (or /proc/<our pid>/fd/N, thread-self),
 * or -1. */
static int ProcFd(const char *path) {
    const char *p;
    if (!strncmp(path, "/proc/self/fd/", 14))
        p = path + 14;
    else if (!strncmp(path, "/proc/thread-self/fd/", 21))
        p = path + 21;
    else if (!strncmp(path, "/proc/", 6)) {
        p = path + 6;
        const long pid = Number(&p);
        if (pid != getpid() || strncmp(p, "/fd/", 4)) return -1;
        p += 4;
    } else {
        return -1;
    }
    const long fd = Number(&p);
    return fd >= 0 && !*p ? (int)fd : -1;
}

static ssize_t Readlink(int dirfd, const char *path, char *out, size_t size) {
    if (!g_active || !path) return REAL(readlinkat)(dirfd, path, out, size);
    const int fd = ProcFd(path);
    if (fd >= 0) {
        const int minor = s2q_drm_minor_of(fd);
        if (minor >= 0) {
            const char *name = minor ? "/dev/dri/renderD128" : "/dev/dri/card0";
            const size_t n = strlen(name) < size ? strlen(name) : size;
            memcpy(out, name, n);
            return (ssize_t)n;
        }
    }
    char buf[PATH_MAX];
    const ssize_t r = REAL(readlinkat)(dirfd, Redirect(path, buf, sizeof buf), out, size);
    if (r > 0 && (size_t)r > g_root_len && !strncmp(out, g_root, g_root_len) && out[g_root_len] == '/') {
        memmove(out, out + g_root_len, (size_t)r - g_root_len);
        return r - (ssize_t)g_root_len;
    }
    return r;
}

EXPORT ssize_t readlink(const char *path, char *out, size_t size) { return Readlink(AT_FDCWD, path, out, size); }
EXPORT ssize_t readlinkat(int dirfd, const char *path, char *out, size_t size) {
    return Readlink(dirfd, path, out, size);
}
EXPORT ssize_t __readlink_chk(const char *path, char *out, size_t size, size_t outlen) {
    return Readlink(AT_FDCWD, path, out, size);
}
EXPORT ssize_t __readlinkat_chk(int dirfd, const char *path, char *out, size_t size, size_t outlen) {
    return Readlink(dirfd, path, out, size);
}

EXPORT char *realpath(const char *path, char *resolved) {
    char buf[PATH_MAX];
    char *r = REAL(realpath)(Redirect(path, buf, sizeof buf), resolved);
    if (r) StripRoot(r);
    return r;
}

EXPORT char *canonicalize_file_name(const char *path) { return realpath(path, NULL); }

EXPORT char *__realpath_chk(const char *path, char *resolved, size_t resolvedlen) {
    return realpath(path, resolved);
}

/* ------------------------------------------------- the device's fds */

/* A DRM ioctl that failed on a descriptor that is not the stand-in's: one
 * from another process (a lease, say, passed over a socket) or another
 * device. The first few are logged with what the descriptor is. */
static void NoteForeignIoctl(int fd, unsigned long request, int err) {
    static int logged;
    if (__atomic_fetch_add(&logged, 1, __ATOMIC_RELAXED) >= 5) return;
    char link[40], target[PATH_MAX];
    snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
    const long n = syscall(SYS_readlinkat, AT_FDCWD, link, target, sizeof target - 1);
    target[n > 0 ? n : 0] = 0;
    s2q_drm_log("DRM ioctl 0x%lx on fd %d (%s), which is not the stand-in display's: %s", request, fd,
                n > 0 ? target : "?", strerror(err));
}

EXPORT int ioctl(int fd, unsigned long request, ...) {
    va_list ap;
    va_start(ap, request);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    if (g_active && _IOC_TYPE(request) == 'd' /* DRM_IOCTL_BASE */) {
        if (s2q_drm_minor_of(fd) >= 0) return s2q_drm_ioctl(fd, request, arg);
        const int r = REAL(ioctl)(fd, request, arg);
        if (r < 0) {
            const int err = errno;
            NoteForeignIoctl(fd, request, err);
            errno = err;
        }
        return r;
    }
    return REAL(ioctl)(fd, request, arg);
}

EXPORT void *mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off) {
    if (g_active && fd >= 0 && !(flags & MAP_ANONYMOUS) && s2q_drm_minor_of(fd) >= 0)
        return s2q_drm_mmap(addr, len, prot, flags, fd, off);
    return REAL(mmap)(addr, len, prot, flags, fd, off);
}

EXPORT void *mmap64(void *addr, size_t len, int prot, int flags, int fd, off_t off) {
    return mmap(addr, len, prot, flags, fd, off);
}

EXPORT int close(int fd) {
    if (g_active) s2q_drm_note_close(fd);
    return s2q_real_close(fd);
}

static void ForgetRange(unsigned first, unsigned last) {
    if (!g_active) return;
    for (unsigned fd = first; fd <= last && fd < 65536; fd++) s2q_drm_note_close((int)fd);
}

EXPORT int close_range(unsigned first, unsigned last, int flags) {
#ifdef CLOSE_RANGE_CLOEXEC
    if (!(flags & CLOSE_RANGE_CLOEXEC)) ForgetRange(first, last);
#else
    ForgetRange(first, last);
#endif
    if (REAL(close_range)) return REAL(close_range)(first, last, flags);
#ifdef SYS_close_range
    return (int)syscall(SYS_close_range, first, last, flags);
#else
    errno = ENOSYS;
    return -1;
#endif
}

EXPORT void closefrom(int lowfd) {
    if (lowfd < 0) lowfd = 0;
    ForgetRange((unsigned)lowfd, ~0u);
    if (REAL(closefrom)) {
        REAL(closefrom)(lowfd);
        return;
    }
#ifdef SYS_close_range
    syscall(SYS_close_range, (unsigned)lowfd, ~0u, 0);
#endif
}

EXPORT int dup(int fd) {
    const int r = REAL(dup)(fd);
    if (g_active && r >= 0) s2q_drm_note_dup(fd, r);
    return r;
}

EXPORT int dup2(int fd, int fd2) {
    if (g_active && fd != fd2) s2q_drm_note_close(fd2);
    const int r = REAL(dup2)(fd, fd2);
    if (g_active && r >= 0) s2q_drm_note_dup(fd, r);
    return r;
}

EXPORT int dup3(int fd, int fd2, int flags) {
    if (g_active && fd != fd2) s2q_drm_note_close(fd2);
    const int r = REAL(dup3)(fd, fd2, flags);
    if (g_active && r >= 0) s2q_drm_note_dup(fd, r);
    return r;
}

static int Fcntl(int (*real)(int, int, ...), int fd, int cmd, void *arg) {
    const int r = real(fd, cmd, arg);
    if (g_active && r >= 0 && (cmd == F_DUPFD || cmd == F_DUPFD_CLOEXEC)) s2q_drm_note_dup(fd, r);
    return r;
}

EXPORT int fcntl(int fd, int cmd, ...) {
    va_list ap;
    va_start(ap, cmd);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    return Fcntl(REAL(fcntl), fd, cmd, arg);
}

EXPORT int fcntl64(int fd, int cmd, ...) {
    va_list ap;
    va_start(ap, cmd);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    return Fcntl(REAL(fcntl64) ? REAL(fcntl64) : REAL(fcntl), fd, cmd, arg);
}
