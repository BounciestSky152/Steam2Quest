/* The stand-in display: a DRM/KMS device emulated inside vrcompositor.
 *
 * drm_hooks.c interposes on libc (open, stat, ioctl, mmap, ...) so that
 * /dev/dri/card0 and the sysfs files libdrm reads exist in that process;
 * drm_device.cpp is the device behind them. This header is their interface.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef S2Q_DRM_INTERNAL_H
#define S2Q_DRM_INTERNAL_H

#include <stddef.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

#define S2Q_DRM_MAJOR 226
#define S2Q_DRM_PRIMARY_MINOR 0
#define S2Q_DRM_RENDER_MINOR 128

/* ---- provided by drm_hooks.c */

void s2q_drm_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* libc's own functions, bypassing the hooks. */
int s2q_real_close(int fd);
int s2q_real_fstat(int fd, struct stat *st);
int s2q_real_dupfd(int fd, int cloexec);
void *s2q_real_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off);

/* ---- provided by drm_device.cpp */

/* Writes the device's /dev and /sys files under root (a fresh directory). */
int s2q_drm_build_tree(const char *root);

/* Opens the device: a new file descriptor, or -1 with errno set. */
int s2q_drm_open(int minor, int flags);

/* The minor number (0 or 128) if fd is one of the device's descriptors,
 * else -1. Cheap for any other descriptor. */
int s2q_drm_minor_of(int fd);

/* Bookkeeping for descriptors the application copies or closes. */
void s2q_drm_note_dup(int oldfd, int newfd);
void s2q_drm_note_close(int fd);

/* An ioctl on one of the device's descriptors: the result, or -1 with errno. */
int s2q_drm_ioctl(int fd, unsigned long request, void *arg);

/* mmap of a dumb buffer through the device's descriptor. */
void *s2q_drm_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off);

/* What stat reports for the device node. */
void s2q_drm_fill_stat(int minor, struct stat *st);

#ifdef __cplusplus
}
#endif

#endif
