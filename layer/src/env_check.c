// What works in the guest: the system calls, devices and files that desktop
// Linux programs (SteamVR, Steam, its browser, an X server) use, and that
// Android's seccomp filter, SELinux or kernel configuration may refuse, or
// PRoot emulate, under Steam2Quest. The session runs it at each start and
// keeps its output in env-check.txt; its last line, which says what doesn't
// work, goes into the session log.
//
// Output: the kernel and the limits, then a line per check, "<name>
// ok|<ERRNO>|fails [(<detail>)]" (a file's name is its path), then
// "summary: N of M work; not: <name> (<ERRNO>), ...". Every check undoes
// what it did. It exits 0.
//
// Statically linked, so that it runs whatever the guest's C library is.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-heap.h>
#include <linux/filter.h>
#include <linux/netlink.h>
#include <linux/seccomp.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/msg.h>
#include <sys/prctl.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

// Newer system calls have the same number on every architecture.
#ifndef SYS_io_uring_setup
#define SYS_io_uring_setup 425
#endif
#ifndef SYS_pidfd_open
#define SYS_pidfd_open 434
#endif
#ifndef SYS_clone3
#define SYS_clone3 435
#endif
#ifndef SYS_close_range
#define SYS_close_range 436
#endif

#define FAILS (-1)  // a check's own failure, which its detail explains

static int g_count, g_ok;
static char g_not[2048];

static const char *errname(int e) {
    if (e == FAILS) return "fails";
#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 32))
    const char *name = strerrorname_np(e);
    if (name) return name;
#endif
    static char buf[24];
    snprintf(buf, sizeof buf, "errno %d", e);
    return buf;
}

static void report(const char *name, int err, const char *detail) {
    g_count++;
    if (!err) g_ok++;
    printf("%-24s %s", name, err ? errname(err) : "ok");
    if (detail && *detail) printf(" (%s)", detail);
    putchar('\n');
    if (err) {
        size_t used = strlen(g_not);
        snprintf(g_not + used, sizeof g_not - used, "%s%s (%s)", used ? ", " : "", name, errname(err));
    }
}

// A fact, not a check: not counted.
static void info(const char *name, const char *text) { printf("%-24s %s\n", name, text); }

static int fail(void) { return errno ? errno : EIO; }

// A limit's value, or "unlimited".
static const char *limit(rlim_t v, char *buf, size_t n) {
    if (v == RLIM_INFINITY) return "unlimited";
    snprintf(buf, n, "%llu", (unsigned long long)v);
    return buf;
}

// Runs fn in a child process that can't outlive 5 s; its exit status is
// the check's result.
static int in_child(int (*fn)(void)) {
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) return fail();
    if (pid == 0) {
        alarm(5);
        _exit(fn() & 0xff);
    }
    int status;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return fail();
    }
    if (WIFSIGNALED(status)) return EINTR;
    return WEXITSTATUS(status);
}

// Runs fn on a thread of its own (a scheduling change stays with it).
static int on_thread(void *(*fn)(void *)) {
    pthread_t t;
    void *ret = NULL;
    int e = pthread_create(&t, NULL, fn, NULL);
    if (e) return e;
    pthread_join(t, &ret);
    return (int)(intptr_t)ret;
}

// ------------------------------------------------------------ shared memory

static int g_shm_id;

static int shm_attach_and_write(void) {
    volatile char *q = shmat(g_shm_id, NULL, 0);
    if (q == (void *)-1) return 1;
    q[1] = (char)(q[0] + 41);
    shmdt((void *)q);
    return 0;
}

static int check_sysv_shm(char *d, size_t n) {
    int id = shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0600);
    if (id < 0) return fail();
    int err = 0;
    volatile char *p = shmat(id, NULL, 0);
    if (p == (void *)-1) {
        err = fail();
    } else {
        // Another process attaches the same segment, as an X server does a
        // client's (MIT-SHM).
        p[0] = 1;
        g_shm_id = id;
        int child = in_child(shm_attach_and_write);
        if (child) {
            err = FAILS;
            snprintf(d, n, "another process can't attach it");
        } else if (p[1] != 42) {
            err = FAILS;
            snprintf(d, n, "another process's write doesn't show");
        } else {
            snprintf(d, n, "shared with another process");
        }
        shmdt((void *)p);
    }
    shmctl(id, IPC_RMID, NULL);
    return err;
}

static int check_sysv_sem(char *d, size_t n) {
    (void)d, (void)n;
    int id = semget(IPC_PRIVATE, 1, IPC_CREAT | 0600);
    if (id < 0) return fail();
    struct sembuf up = {0, 1, 0}, down = {0, -1, IPC_NOWAIT};
    int err = 0;
    if (semop(id, &up, 1) < 0 || semop(id, &down, 1) < 0) err = fail();
    semctl(id, 0, IPC_RMID);
    return err;
}

static int check_sysv_msg(char *d, size_t n) {
    (void)d, (void)n;
    int id = msgget(IPC_PRIVATE, IPC_CREAT | 0600);
    if (id < 0) return fail();
    struct {
        long type;
        char text[8];
    } m = {1, "s2q"}, r;
    int err = 0;
    if (msgsnd(id, &m, sizeof m.text, IPC_NOWAIT) < 0 || msgrcv(id, &r, sizeof r.text, 0, IPC_NOWAIT) < 0) {
        err = fail();
    }
    msgctl(id, IPC_RMID, NULL);
    return err;
}

static int map_and_touch(int fd) {
    if (ftruncate(fd, 4096) < 0) return fail();
    void *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) return fail();
    ((volatile char *)p)[0] = 1;
    munmap(p, 4096);
    return 0;
}

static int check_posix_shm(char *d, size_t n) {
    char name[64];
    snprintf(name, sizeof name, "/s2q-env-check-%d", (int)getpid());
    int fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return fail();
    shm_unlink(name);
    int err = map_and_touch(fd);
    close(fd);
    struct statvfs vfs;
    if (!err && statvfs("/dev/shm", &vfs) == 0) {
        snprintf(d, n, "/dev/shm: %llu MiB free", (unsigned long long)vfs.f_bavail * vfs.f_frsize >> 20);
    }
    return err;
}

static int check_memfd(char *d, size_t n) {
    int fd = memfd_create("s2q-env-check", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0) return fail();
    int err = map_and_touch(fd);
    if (!err) {
        if (fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW) < 0) {
            snprintf(d, n, "no seals: %s", errname(errno));
        } else {
            snprintf(d, n, "seals too");
        }
    }
    close(fd);
    return err;
}

// ------------------------------------------------------------------ events

static int check_eventfd(char *d, size_t n) {
    (void)d, (void)n;
    int fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (fd < 0) return fail();
    uint64_t v = 1;
    int err = 0;
    if (write(fd, &v, sizeof v) != sizeof v || read(fd, &v, sizeof v) != sizeof v) err = fail();
    close(fd);
    return err;
}

static int check_timerfd(char *d, size_t n) {
    (void)d, (void)n;
    int fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    if (fd < 0) return fail();
    struct itimerspec its = {{0, 0}, {0, 1000}};
    int err = timerfd_settime(fd, 0, &its, NULL) < 0 ? fail() : 0;
    close(fd);
    return err;
}

static int check_signalfd(char *d, size_t n) {
    (void)d, (void)n;
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR2);
    int fd = signalfd(-1, &set, SFD_CLOEXEC | SFD_NONBLOCK);
    if (fd < 0) return fail();
    close(fd);
    return 0;
}

static int check_epoll(char *d, size_t n) {
    (void)d, (void)n;
    int ep = epoll_create1(EPOLL_CLOEXEC);
    if (ep < 0) return fail();
    int ev = eventfd(1, EFD_CLOEXEC | EFD_NONBLOCK);
    int err = 0;
    struct epoll_event e = {.events = EPOLLIN}, out;
    if (ev < 0 || epoll_ctl(ep, EPOLL_CTL_ADD, ev, &e) < 0) {
        err = fail();
    } else {
        errno = 0;
        if (epoll_wait(ep, &out, 1, 100) != 1) err = errno ? errno : FAILS;
    }
    if (ev >= 0) close(ev);
    close(ep);
    return err;
}

static long read_long(const char *path) {
    FILE *f = fopen(path, "re");
    long v = -1;
    if (f) {
        if (fscanf(f, "%ld", &v) != 1) v = -1;
        fclose(f);
    }
    return v;
}

static int check_inotify(char *d, size_t n) {
    int fd = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
    if (fd < 0) return fail();
    int err = inotify_add_watch(fd, "/tmp", IN_CREATE) < 0 ? fail() : 0;
    close(fd);
    long watches = read_long("/proc/sys/fs/inotify/max_user_watches");
    if (watches > 0) snprintf(d, n, "at most %ld watches", watches);
    return err;
}

static int check_pidfd(char *d, size_t n) {
    (void)d, (void)n;
    long fd = syscall(SYS_pidfd_open, getpid(), 0);
    if (fd < 0) return fail();
    close((int)fd);
    return 0;
}

// --------------------------------------------------------- newer syscalls

static int check_io_uring(char *d, size_t n) {
    (void)d, (void)n;
    unsigned char params[120] = {0};  // struct io_uring_params
    long fd = syscall(SYS_io_uring_setup, 1, params);
    if (fd < 0) return fail();
    close((int)fd);
    return 0;
}

static int check_clone3(char *d, size_t n) {
    // An empty request: refused as invalid where clone3 exists, before it
    // starts anything. glibc falls back to clone when it gets ENOSYS.
    if (syscall(SYS_clone3, NULL, 0) < 0 && errno == ENOSYS) return ENOSYS;
    snprintf(d, n, "present");
    return 0;
}

static int check_close_range(char *d, size_t n) {
    (void)d, (void)n;
    return syscall(SYS_close_range, 1000000u, 1000000u, 0) < 0 ? fail() : 0;
}

static int check_getrandom(char *d, size_t n) {
    (void)d, (void)n;
    char buf[16];
    return getrandom(buf, sizeof buf, GRND_NONBLOCK) < 0 ? fail() : 0;
}

// ------------------------------------------------------------------ memory

static int check_jit_memory(char *d, size_t n) {
    // Writable, then executable memory, as JavaScript engines need.
    void *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return fail();
    int err = mprotect(p, 4096, PROT_READ | PROT_EXEC) < 0 ? fail() : 0;
    munmap(p, 4096);
    if (err) return err;
    p = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        snprintf(d, n, "but not writable and executable at once: %s", errname(errno));
    } else {
        munmap(p, 4096);
    }
    return 0;
}

static int check_mlock(char *d, size_t n) {
    struct rlimit rl;
    if (getrlimit(RLIMIT_MEMLOCK, &rl) == 0) {
        char buf[24];
        snprintf(d, n, "limit %s%s", rl.rlim_cur == RLIM_INFINITY ? "none" : limit(rl.rlim_cur >> 10, buf, sizeof buf),
                 rl.rlim_cur == RLIM_INFINITY ? "" : " KiB");
    }
    static char buf[16384] __attribute__((aligned(4096)));
    if (mlock(buf, sizeof buf) < 0) return fail();
    munlock(buf, sizeof buf);
    return 0;
}

// -------------------------------------------------------------- scheduling

static void *try_fifo(void *arg) {
    (void)arg;
    struct sched_param sp = {.sched_priority = 1};
    return (void *)(intptr_t)(sched_setscheduler(0, SCHED_FIFO, &sp) < 0 ? fail() : 0);
}

static int check_sched_fifo(char *d, size_t n) {
    struct rlimit rl;
    if (getrlimit(RLIMIT_RTPRIO, &rl) == 0) snprintf(d, n, "realtime priority limit %llu", (unsigned long long)rl.rlim_cur);
    return on_thread(try_fifo);
}

static void *try_nice(void *arg) {
    (void)arg;
    return (void *)(intptr_t)(setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), -5) < 0 ? fail() : 0);
}

static int check_nice(char *d, size_t n) {
    struct rlimit rl;
    if (getrlimit(RLIMIT_NICE, &rl) == 0) snprintf(d, n, "nice limit %llu", (unsigned long long)rl.rlim_cur);
    return on_thread(try_nice);
}

// --------------------------------------------------------------- sandboxes

static int try_user_namespace(void) { return unshare(CLONE_NEWUSER) < 0 ? fail() : 0; }

static int check_user_namespace(char *d, size_t n) {
    snprintf(d, n, "for bwrap and the Steam runtime's container");
    return in_child(try_user_namespace);
}

static int try_seccomp(void) {
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) < 0) return fail();
    struct sock_filter allow[] = {BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW)};
    struct sock_fprog prog = {.len = 1, .filter = allow};
    return prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog, 0, 0) < 0 ? fail() : 0;
}

static int check_seccomp(char *d, size_t n) {
    snprintf(d, n, "for the browser's sandbox");
    return in_child(try_seccomp);
}

// ----------------------------------------------------------------- sockets

static int check_netlink(int protocol, unsigned groups) {
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, protocol);
    if (fd < 0) return fail();
    struct sockaddr_nl a = {.nl_family = AF_NETLINK, .nl_groups = groups};
    int err = bind(fd, (struct sockaddr *)&a, sizeof a) < 0 ? fail() : 0;
    close(fd);
    return err;
}

static int check_uevents(char *d, size_t n) {
    snprintf(d, n, "udev's device events");
    return check_netlink(NETLINK_KOBJECT_UEVENT, 1);
}

static int check_route(char *d, size_t n) {
    snprintf(d, n, "network changes");
    return check_netlink(NETLINK_ROUTE, 1);
}

static int unix_pair(struct sockaddr_un *a, socklen_t len) {
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) return fail();
    int c = -1, err = 0;
    if (bind(s, (struct sockaddr *)a, len) < 0 || listen(s, 1) < 0) {
        err = fail();
    } else if ((c = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0 || connect(c, (struct sockaddr *)a, len) < 0) {
        err = fail();
    }
    if (c >= 0) close(c);
    close(s);
    return err;
}

static int check_unix_socket(char *d, size_t n) {
    (void)d, (void)n;
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    snprintf(a.sun_path, sizeof a.sun_path, "/tmp/s2q-env-check-%d.sock", (int)getpid());
    unlink(a.sun_path);
    int err = unix_pair(&a, sizeof a);
    unlink(a.sun_path);
    return err;
}

static int check_unix_abstract(char *d, size_t n) {
    (void)d, (void)n;
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    int len = snprintf(a.sun_path + 1, sizeof a.sun_path - 1, "s2q-env-check-%d", (int)getpid());
    return unix_pair(&a, (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + len));
}

static int check_inet(int family) {
    int fd = socket(family, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return fail();
    close(fd);
    return 0;
}

static int check_inet4(char *d, size_t n) { (void)d, (void)n; return check_inet(AF_INET); }
static int check_inet6(char *d, size_t n) { (void)d, (void)n; return check_inet(AF_INET6); }

// Memory the GPU driver can share with another process. Turnip on KGSL takes
// every exportable allocation from the system dma-buf heap, or from ION on
// older kernels: without one, no texture of a game's or of gamescope's
// overlay reaches the compositor. Allocates as Turnip does.
static int check_dma_heap(char *d, size_t n) {
    int fd = open("/dev/dma_heap/system", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        struct dma_heap_allocation_data a = {.len = 65536, .fd_flags = O_RDWR | O_CLOEXEC};
        int r = ioctl(fd, DMA_HEAP_IOCTL_ALLOC, &a);
        int err = r == 0 ? 0 : fail();
        close(fd);
        if (!err) {
            close((int)a.fd);
            snprintf(d, n, "/dev/dma_heap/system: textures can be shared");
            return 0;
        }
        snprintf(d, n, "/dev/dma_heap/system opens but won't allocate: no textures shared");
        return err;
    }
    int heap_err = fail();
    fd = open("/dev/ion", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        close(fd);
        snprintf(d, n, "/dev/ion; /dev/dma_heap/system: %s", errname(heap_err));
        return 0;
    }
    snprintf(d, n, "/dev/dma_heap/system, nor /dev/ion: no textures shared between processes");
    return heap_err;
}

// ------------------------------------------------------------------- files

// The path is the check's name: read, or opened read-write (a device).
static void check_file(const char *path, int flags) {
    int fd = open(path, flags | O_CLOEXEC);
    int err = 0;
    if (fd < 0) {
        err = fail();
    } else {
        char c;
        if (flags != O_RDWR && read(fd, &c, 1) < 0) err = fail();
        close(fd);
    }
    report(path, err, flags == O_RDWR ? "read-write" : NULL);
}

// -------------------------------------------------------------------- main

struct check {
    const char *name;
    int (*fn)(char *detail, size_t n);
};

static const struct check kChecks[] = {
    {"sysv-shm", check_sysv_shm},
    {"sysv-sem", check_sysv_sem},
    {"sysv-msg", check_sysv_msg},
    {"posix-shm", check_posix_shm},
    {"memfd", check_memfd},
    {"eventfd", check_eventfd},
    {"timerfd", check_timerfd},
    {"signalfd", check_signalfd},
    {"epoll", check_epoll},
    {"inotify", check_inotify},
    {"pidfd", check_pidfd},
    {"io_uring", check_io_uring},
    {"clone3", check_clone3},
    {"close_range", check_close_range},
    {"getrandom", check_getrandom},
    {"jit-memory", check_jit_memory},
    {"mlock", check_mlock},
    {"sched-fifo", check_sched_fifo},
    {"nice", check_nice},
    {"user-namespace", check_user_namespace},
    {"seccomp", check_seccomp},
    {"netlink-uevent", check_uevents},
    {"netlink-route", check_route},
    {"unix-socket", check_unix_socket},
    {"unix-abstract", check_unix_abstract},
    {"inet", check_inet4},
    {"inet6", check_inet6},
    {"dma-heap", check_dma_heap},
};

static const char *const kReadable[] = {
    "/proc/stat", "/proc/loadavg", "/proc/uptime", "/proc/version", "/proc/vmstat", "/proc/meminfo",
    "/proc/cpuinfo", "/proc/self/maps", "/proc/self/mountinfo", "/proc/net/unix",
    "/proc/sys/kernel/cap_last_cap", "/proc/sys/fs/inotify/max_user_watches", "/proc/sys/kernel/pid_max",
    "/sys/devices/system/cpu/online",
};

static void limits(void) {
    struct rlimit nofile = {0, 0}, nproc = {0, 0};
    getrlimit(RLIMIT_NOFILE, &nofile);
    getrlimit(RLIMIT_NPROC, &nproc);
    char a[24], b[24], c[24], d[160];
    snprintf(d, sizeof d, "open files %s (at most %s), processes %s", limit(nofile.rlim_cur, a, sizeof a),
             limit(nofile.rlim_max, b, sizeof b), limit(nproc.rlim_cur, c, sizeof c));
    info("limits", d);
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    struct utsname u;
    if (uname(&u) == 0) {
        char d[200];
        cpu_set_t cpus;
        int n = sched_getaffinity(0, sizeof cpus, &cpus) == 0 ? CPU_COUNT(&cpus) : 0;
        snprintf(d, sizeof d, "%s %s, %d CPUs", u.release, u.machine, n);
        info("kernel", d);
    }
    limits();
    for (size_t i = 0; i < sizeof kChecks / sizeof kChecks[0]; i++) {
        char detail[160] = "";
        errno = 0;
        int err = kChecks[i].fn(detail, sizeof detail);
        report(kChecks[i].name, err, detail);
    }
    check_file("/dev/kgsl-3d0", O_RDWR);
    for (size_t i = 0; i < sizeof kReadable / sizeof kReadable[0]; i++) check_file(kReadable[i], O_RDONLY);
    printf("summary: %d of %d work%s%s\n", g_ok, g_count, *g_not ? "; not: " : "", g_not);
    return 0;
}
