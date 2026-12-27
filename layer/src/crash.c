// The crash reporter, libs2q_crash.so. The guest session preloads it into
// SteamVR's processes, next to the stand-in display. When one of them
// crashes (SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP) or aborts (SIGABRT), it
// appends what crashed and where to $S2Q_CRASH_LOG (default: stderr): the
// signal and its cause, the thread, the registers that point into code, and
// a backtrace, each address as a file and an offset from where that file is
// loaded (what `addr2line -e FILE` takes). Then the signal does what it
// would have done without it: a handler that was there before runs, and
// without one the process ends on the signal, as before.
//
// It leaves alone a signal the program handles itself, and the program can
// replace its handler at any time (crash reporters that chain to the
// previous handler, as Breakpad does, then still reach it). In the handler
// it only makes async-signal-safe calls, except backtrace(3), which it calls
// once at start so that libgcc_s is loaded then and not in the handler.
//
// S2Q_CRASH=0 turns it off.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#define _GNU_SOURCE
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

static const int kSignals[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGTRAP};
#define kCount (sizeof kSignals / sizeof kSignals[0])

static struct sigaction g_old[kCount];  // what each signal did before
static char g_log[512];                 // "": stderr
static char g_program[64];
static int g_busy;                      // a thread is writing its report (atomic)
static char g_altstack[64 * 1024];      // for a crash on an overflowed stack (the main thread's)
static char g_maps[1 << 20];            // /proc/self/maps, read when a crash comes
static size_t g_maps_len;

// ------------------------------------------------------------------ output

struct out {
    int fd;
    size_t n;
    char buf[1024];
};

static void put(struct out *o, const char *s) {
    while (*s && o->n < sizeof o->buf - 1) o->buf[o->n++] = *s++;
}

static void put_n(struct out *o, const char *s, size_t len) {
    for (size_t i = 0; i < len && o->n < sizeof o->buf - 1; i++) o->buf[o->n++] = s[i];
}

static void put_dec(struct out *o, long long v) {
    char tmp[24];
    int i = 0;
    unsigned long long u = v < 0 ? 0ull - (unsigned long long)v : (unsigned long long)v;
    do {
        tmp[i++] = (char)('0' + u % 10);
        u /= 10;
    } while (u);
    if (v < 0) tmp[i++] = '-';
    while (i) put_n(o, &tmp[--i], 1);
}

static void put_dec2(struct out *o, unsigned v) {  // two digits
    char tmp[2] = {(char)('0' + v / 10 % 10), (char)('0' + v % 10)};
    put_n(o, tmp, 2);
}

static void put_hex(struct out *o, uint64_t v) {
    char tmp[16];
    int i = 0;
    do {
        tmp[i++] = "0123456789abcdef"[v & 15];
        v >>= 4;
    } while (v);
    put(o, "0x");
    while (i) put_n(o, &tmp[--i], 1);
}

static void line(struct out *o) {
    o->buf[o->n++] = '\n';
    size_t done = 0;
    while (done < o->n) {
        ssize_t w = write(o->fd, o->buf + done, o->n - done);
        if (w > 0) done += (size_t)w;
        else if (w < 0 && errno == EINTR) continue;
        else break;
    }
    o->n = 0;
    put(o, "[s2q-crash] ");
}

// The time in UTC, from the days since 1970 (Howard Hinnant's civil_from_days).
static void put_utc(struct out *o) {
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) return;
    long long days = ts.tv_sec / 86400, secs = ts.tv_sec % 86400;
    const long long z = days + 719468;
    const long long era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = (unsigned)(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    const unsigned d = doy - (153 * mp + 2) / 5 + 1;
    const unsigned m = mp < 10 ? mp + 3 : mp - 9;
    put_dec(o, (long long)yoe + era * 400 + (m <= 2));
    put(o, "-");
    put_dec2(o, m);
    put(o, "-");
    put_dec2(o, d);
    put(o, " ");
    put_dec2(o, (unsigned)(secs / 3600));
    put(o, ":");
    put_dec2(o, (unsigned)(secs / 60 % 60));
    put(o, ":");
    put_dec2(o, (unsigned)(secs % 60));
    put(o, " UTC");
}

// --------------------------------------------------------------- addresses

static void read_maps(void) {
    g_maps_len = 0;
    int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    while (g_maps_len < sizeof g_maps) {
        ssize_t r = read(fd, g_maps + g_maps_len, sizeof g_maps - g_maps_len);
        if (r > 0) g_maps_len += (size_t)r;
        else if (r < 0 && errno == EINTR) continue;
        else break;
    }
    close(fd);
}

struct mapping {
    uint64_t start, end, offset;
    char perms[5];
    const char *path;  // in g_maps; "" for an anonymous mapping
    size_t path_len;
};

static uint64_t parse_hex(const char **p, const char *end) {
    uint64_t v = 0;
    for (; *p < end; (*p)++) {
        const char c = **p;
        if (c >= '0' && c <= '9') v = v * 16 + (uint64_t)(c - '0');
        else if (c >= 'a' && c <= 'f') v = v * 16 + (uint64_t)(c - 'a' + 10);
        else break;
    }
    return v;
}

// The next line of /proc/self/maps from *pos: "start-end perms offset dev inode path".
static int next_mapping(size_t *pos, struct mapping *m) {
    if (*pos >= g_maps_len) return 0;
    const char *p = g_maps + *pos, *end = g_maps + g_maps_len;
    const char *eol = memchr(p, '\n', (size_t)(end - p));
    if (!eol) eol = end;
    *pos = (size_t)(eol - g_maps) + 1;
    m->start = parse_hex(&p, eol);
    if (p < eol && *p == '-') p++;
    m->end = parse_hex(&p, eol);
    if (p < eol && *p == ' ') p++;
    for (int i = 0; i < 4; i++) m->perms[i] = p < eol ? *p++ : '-';
    m->perms[4] = 0;
    if (p < eol && *p == ' ') p++;
    m->offset = parse_hex(&p, eol);
    // Past the device and the inode to the path, if there is one.
    for (int field = 0; field < 2; field++) {
        while (p < eol && *p == ' ') p++;
        while (p < eol && *p != ' ') p++;
    }
    while (p < eol && *p == ' ') p++;
    m->path = p;
    m->path_len = (size_t)(eol - p);
    return 1;
}

static int find_mapping(uint64_t addr, struct mapping *found) {
    size_t pos = 0;
    struct mapping m;
    while (next_mapping(&pos, &m)) {
        if (addr >= m.start && addr < m.end) {
            *found = m;
            return 1;
        }
    }
    return 0;
}

// Where `path` is loaded: its first mapping's start, less that mapping's offset.
static uint64_t load_base(const struct mapping *of) {
    size_t pos = 0;
    struct mapping m;
    while (next_mapping(&pos, &m)) {
        if (m.path_len == of->path_len && memcmp(m.path, of->path, m.path_len) == 0) return m.start - m.offset;
    }
    return of->start - of->offset;
}

static int readable(uint64_t addr, size_t len) {
    struct mapping m;
    return find_mapping(addr, &m) && m.perms[0] == 'r' && addr + len <= m.end;
}

// "0x7f12345678 /path/to/lib.so+0x1234", or "0x... (anonymous memory)".
static void put_where(struct out *o, uint64_t addr) {
    put_hex(o, addr);
    struct mapping m;
    if (!find_mapping(addr, &m)) {
        put(o, " (not mapped)");
        return;
    }
    if (!m.path_len) {
        put(o, " (anonymous memory)");
        return;
    }
    put(o, " ");
    put_n(o, m.path, m.path_len);
    if (m.path[0] == '/') {
        put(o, "+");
        put_hex(o, addr - load_base(&m));
    }
}

// ------------------------------------------------------------------ report

static const char *signal_name(int sig) {
    switch (sig) {
        case SIGSEGV: return "SIGSEGV";
        case SIGBUS: return "SIGBUS";
        case SIGILL: return "SIGILL";
        case SIGFPE: return "SIGFPE";
        case SIGABRT: return "SIGABRT";
        case SIGTRAP: return "SIGTRAP";
    }
    return "a signal";
}

static const char *fault_cause(int sig, int code) {
    switch (sig) {
        case SIGSEGV:
            if (code == SEGV_MAPERR) return "not mapped";
            if (code == SEGV_ACCERR) return "not allowed there";
            break;
        case SIGBUS:
            if (code == BUS_ADRALN) return "misaligned";
            if (code == BUS_ADRERR) return "no such physical address";
            if (code == BUS_OBJERR) return "past the end of a mapped file";
            break;
        case SIGILL:
            if (code == ILL_ILLOPC) return "an instruction this CPU doesn't have";
            if (code == ILL_PRVOPC) return "a privileged instruction";
            break;
        case SIGFPE:
            if (code == FPE_INTDIV) return "integer division by zero";
            break;
        case SIGTRAP:
            if (code == TRAP_BRKPT) return "a breakpoint, as a failed check makes";
            break;
    }
    return "";
}

static void report(int sig, const siginfo_t *info, const ucontext_t *uc) {
    struct out o = {.fd = 2, .n = 0};
    if (g_log[0]) {
        int fd = open(g_log, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
        if (fd < 0) return;  // nowhere to write: stay out of the way
        o.fd = fd;
    }
    read_maps();
    char thread[17] = {0};
    prctl(PR_GET_NAME, thread, 0, 0, 0);
    const pid_t pid = getpid();
    const long tid = syscall(SYS_gettid);

    put(&o, "[s2q-crash] ");
    put_utc(&o);
    put(&o, " ");
    put(&o, g_program);
    put(&o, " (pid ");
    put_dec(&o, pid);
    put(&o, ", thread ");
    put_dec(&o, tid);
    put(&o, " \"");
    put(&o, thread);
    put(&o, "\"): ");
    put(&o, signal_name(sig));
    if (info->si_code > 0 && sig != SIGABRT) {
        put(&o, " at address ");
        put_hex(&o, (uint64_t)(uintptr_t)info->si_addr);
        const char *cause = fault_cause(sig, info->si_code);
        if (*cause) {
            put(&o, " (");
            put(&o, cause);
            put(&o, ")");
        }
    } else if (info->si_pid == pid) {
        put(&o, ", raised by the process itself (abort() and failed assertions do that)");
    } else {
        put(&o, ", sent by process ");
        put_dec(&o, info->si_pid);
    }
    line(&o);

    uint64_t pc = 0, fp = 0;
#if defined(__aarch64__)
    pc = uc->uc_mcontext.pc;
    fp = uc->uc_mcontext.regs[29];
    put(&o, "  pc ");
    put_where(&o, pc);
    line(&o);
    put(&o, "  lr ");
    put_where(&o, uc->uc_mcontext.regs[30]);
    line(&o);
    put(&o, "  sp ");
    put_hex(&o, uc->uc_mcontext.sp);
    line(&o);
#elif defined(__x86_64__)
    pc = (uint64_t)uc->uc_mcontext.gregs[REG_RIP];
    fp = (uint64_t)uc->uc_mcontext.gregs[REG_RBP];
    put(&o, "  pc ");
    put_where(&o, pc);
    line(&o);
    put(&o, "  sp ");
    put_hex(&o, (uint64_t)uc->uc_mcontext.gregs[REG_RSP]);
    line(&o);
#else
    (void)uc;
#endif

    // The unwinder's backtrace, from the crashed frame on: the frames before
    // it are this handler's.
    void *frames[64];
    const int n = backtrace(frames, 64);
    int first = pc ? -1 : 0;
    for (int i = 0; pc && i < n; i++) {
        const uint64_t a = (uint64_t)(uintptr_t)frames[i];
        if (a >= pc - 4 && a <= pc + 4) {
            first = i;
            break;
        }
    }
    int shown = 0;
    if (n <= 0) {
        // glibc's backtrace() needs libgcc_s.so.1, which it loads itself.
        put(&o, "  backtrace: none (no unwinder: libgcc_s.so.1 didn't load)");
        line(&o);
    } else if (first < 0) {
        put(&o, "  backtrace: none (the unwinder didn't get past the signal)");
        line(&o);
    } else {
        put(&o, "  backtrace:");
        line(&o);
        for (int i = first; i < n; i++, shown++) {
            put(&o, "    #");
            put_dec(&o, shown);
            put(&o, " ");
            put_where(&o, (uint64_t)(uintptr_t)frames[i]);
            line(&o);
        }
    }
    // Code built without unwind tables stops the unwinder early; frame
    // records (frame pointer, return address) may still go on.
    if (shown < 4 && fp) {
        put(&o, "  frame records:");
        line(&o);
        for (int i = 0; i < 32 && fp && !(fp & 7) && readable(fp, 16); i++) {
            const uint64_t *rec = (const uint64_t *)(uintptr_t)fp;
            const uint64_t next = rec[0], ret = rec[1];
            if (!ret) break;
            put(&o, "    ");
            put_where(&o, ret);
            line(&o);
            if (next <= fp) break;
            fp = next;
        }
    }
    if (o.fd != 2) close(o.fd);
}

// After the report: the signal goes where it would have gone without this.
static void pass_on(int sig, const siginfo_t *info, int k) {
    sigaction(sig, &g_old[k], NULL);
    // A fault happens again once the handler returns, and goes to the handler
    // restored here (or ends the process). Anything else is raised again.
    const int fault = (sig == SIGSEGV || sig == SIGBUS || sig == SIGILL || sig == SIGFPE) && info->si_code > 0;
    if (!fault) syscall(SYS_tgkill, getpid(), syscall(SYS_gettid), sig);
}

static void handler(int sig, siginfo_t *info, void *uc) {
    const int saved = errno;
    int k = 0;
    while (k < (int)kCount && kSignals[k] != sig) k++;
    if (k == (int)kCount) return;
    if (__atomic_exchange_n(&g_busy, 1, __ATOMIC_ACQ_REL)) {
        // Another thread is writing its report: let it finish.
        for (int i = 0; i < 200 && __atomic_load_n(&g_busy, __ATOMIC_ACQUIRE); i++) {
            struct timespec ts = {0, 10 * 1000 * 1000};
            nanosleep(&ts, NULL);
        }
    } else {
        report(sig, info, (const ucontext_t *)uc);
        __atomic_store_n(&g_busy, 0, __ATOMIC_RELEASE);
    }
    pass_on(sig, info, k);
    errno = saved;
}

__attribute__((constructor)) static void s2q_crash_init(void) {
    const char *off = getenv("S2Q_CRASH");
    if (off && strcmp(off, "0") == 0) return;
    const char *log = getenv("S2Q_CRASH_LOG");
    if (log && *log) strncpy(g_log, log, sizeof g_log - 1);
    strncpy(g_program, program_invocation_short_name, sizeof g_program - 1);

    // Load libgcc_s now, not at the first crash.
    void *warm[2];
    backtrace(warm, 2);

    // An alternate stack for this thread, unless it has one.
    stack_t ss;
    if (sigaltstack(NULL, &ss) == 0 && (ss.ss_flags & SS_DISABLE)) {
        ss.ss_sp = g_altstack;
        ss.ss_size = sizeof g_altstack;
        ss.ss_flags = 0;
        sigaltstack(&ss, NULL);
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    for (size_t k = 0; k < kCount; k++) {
        struct sigaction cur;
        if (sigaction(kSignals[k], NULL, &cur) != 0) continue;
        if ((cur.sa_flags & SA_SIGINFO) || cur.sa_handler != SIG_DFL) continue;  // the program's own, or ignored
        sigaction(kSignals[k], &sa, &g_old[k]);
    }
}
