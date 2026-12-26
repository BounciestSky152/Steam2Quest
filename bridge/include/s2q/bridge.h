/*
 * Steam2Quest bridge protocol.
 *
 * The Quest app ("host") and the Steam Frame userland running under PRoot
 * ("guest") share one Linux kernel, so they talk over a Unix socket and a
 * shared memory region. The host creates both:
 *
 *   host (Android app, OpenXR)                guest (SteamOS userland in PRoot)
 *   --------------------------                --------------------------------
 *   writes display info + tracking  ──shm──▶  OpenVR driver reads poses/input
 *   reads haptic events             ◀─shm──   OpenVR driver queues haptics
 *   presents frames to OpenXR       ◀─shm──   compositor capture layer writes frames
 *   "tracking updated" ticks        ──sock─▶  driver wakes up and posts poses
 *   frame-ready notifications       ◀─sock──  compositor capture layer
 *
 * The socket is a SOCK_SEQPACKET Unix socket. Its file lives in the app's
 * private storage (only the app's uid can open it) and is bind-mounted into
 * the guest at S2Q_BRIDGE_DEFAULT_SOCKET. On connect the host sends
 * S2Q_MSG_HELLO with the shared memory fd attached (SCM_RIGHTS).
 *
 * Conventions: OpenXR/OpenVR coordinates (right-handed, +X right, +Y up,
 * -Z forward, metres). Quaternions are stored x, y, z, w (OpenXR order).
 * Velocities are in the tracking (base) space. Times are CLOCK_MONOTONIC
 * nanoseconds, which both sides read from the same kernel.
 *
 * Both sides are LP64 aarch64 (bionic and glibc); the layout uses only
 * fixed-width types and is checked with static asserts below.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef S2Q_BRIDGE_H
#define S2Q_BRIDGE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define S2Q_BRIDGE_MAGIC 0x32515332u /* "S2Q2" */
#define S2Q_BRIDGE_VERSION 1u
#define S2Q_BRIDGE_DEFAULT_SOCKET "/run/steam2quest/bridge.sock"
#define S2Q_BRIDGE_SOCKET_ENV "S2Q_BRIDGE_SOCKET"

/* EDID identity the HMD reports (Prop_EdidVendorID/ProductID) and the
 * stand-in display's EDID carries, so SteamVR's compositor recognises that
 * display as the headset's. Both values read the same in either byte order:
 * SteamVR appears to read the vendor bytes little-endian (the Vive's "HVR",
 * bytes 22 D2, is reported as 0xD222), and this way it can't matter.
 * 0x4E4E is the PNP id "SRN". */
#define S2Q_EDID_VENDOR_ID 0x4E4E
#define S2Q_EDID_PRODUCT_ID 0x5151

#define S2Q_HAND_LEFT 0u
#define S2Q_HAND_RIGHT 1u

#define S2Q_ALIGNED(n) __attribute__((aligned(n)))

/* ---------------------------------------------------------------------- */
/* Poses and input                                                        */
/* ---------------------------------------------------------------------- */

enum s2q_pose_flags {
    S2Q_POSE_ORIENTATION_VALID = 1u << 0,
    S2Q_POSE_POSITION_VALID = 1u << 1,
    S2Q_POSE_ORIENTATION_TRACKED = 1u << 2,
    S2Q_POSE_POSITION_TRACKED = 1u << 3,
    S2Q_POSE_LINEAR_VELOCITY_VALID = 1u << 4,
    S2Q_POSE_ANGULAR_VELOCITY_VALID = 1u << 5,
};

typedef struct s2q_pose {
    float orientation[4];      /* x, y, z, w */
    float position[3];         /* metres */
    float linear_velocity[3];  /* m/s, base space */
    float angular_velocity[3]; /* rad/s, base space */
    uint32_t flags;            /* s2q_pose_flags */
} s2q_pose;

/* Meta Touch / Touch Plus buttons. The left hand reports X/Y as A/B. */
enum s2q_buttons {
    S2Q_BTN_A = 1u << 0, /* A (right) or X (left) */
    S2Q_BTN_B = 1u << 1, /* B (right) or Y (left) */
    S2Q_BTN_MENU = 1u << 2, /* left menu button */
    S2Q_BTN_SYSTEM = 1u << 3, /* reserved by Horizon OS; never set today */
    S2Q_BTN_THUMBSTICK = 1u << 4,
    S2Q_BTN_TRIGGER = 1u << 5, /* host-side threshold of the trigger value */
    S2Q_BTN_SQUEEZE = 1u << 6, /* host-side threshold of the squeeze value */
};

enum s2q_touches {
    S2Q_TOUCH_A = 1u << 0,
    S2Q_TOUCH_B = 1u << 1,
    S2Q_TOUCH_TRIGGER = 1u << 2,
    S2Q_TOUCH_THUMBSTICK = 1u << 3,
    S2Q_TOUCH_THUMBREST = 1u << 4,
};

typedef struct s2q_hand {
    s2q_pose grip; /* OpenXR grip pose */
    s2q_pose aim;  /* OpenXR aim pose */
    uint32_t active;  /* the runtime currently reports this controller */
    uint32_t buttons; /* s2q_buttons */
    uint32_t touches; /* s2q_touches */
    float trigger;    /* 0..1 */
    float squeeze;    /* 0..1 */
    float thumbstick[2]; /* -1..1, +Y up */
    float battery;    /* 0..1, or negative if unknown */
    uint32_t reserved[3];
} s2q_hand;

typedef struct s2q_tracking {
    int64_t sample_time_ns; /* when the host wrote this sample */
    int64_t pose_time_ns;   /* the time the poses describe */
    s2q_pose head;          /* OpenXR VIEW space located in the tracking space */
    s2q_hand hands[2];
    uint32_t user_present;  /* headset is being worn */
    uint32_t reserved[7];
} s2q_tracking;

/* ---------------------------------------------------------------------- */
/* Display description                                                    */
/* ---------------------------------------------------------------------- */

typedef struct s2q_display {
    uint32_t eye_width;   /* recommended render size per eye, pixels */
    uint32_t eye_height;
    float refresh_hz;
    float ipd_m;
    float fov[2][4];      /* per eye: angleLeft, angleRight, angleUp, angleDown (radians) */
    s2q_pose eye_pose[2]; /* each eye relative to the head (VIEW space) */
    float seconds_vsync_to_photons;
    uint32_t reserved[7];
} s2q_display;

/* ---------------------------------------------------------------------- */
/* Haptics (guest -> host)                                                */
/* ---------------------------------------------------------------------- */

typedef struct s2q_haptic {
    uint32_t hand;
    float duration_s;   /* 0 = shortest pulse the runtime supports */
    float frequency_hz; /* 0 = runtime default */
    float amplitude;    /* 0..1 */
} s2q_haptic;

#define S2Q_HAPTIC_RING_SIZE 32u /* power of two */

/* ---------------------------------------------------------------------- */
/* Frames (guest -> host), CPU-copy path                                  */
/* ---------------------------------------------------------------------- */

#define S2Q_MAX_FRAME_SLOTS 4u

enum s2q_frame_state {
    S2Q_FRAME_FREE = 0,    /* producer may claim it */
    S2Q_FRAME_WRITING = 1, /* producer owns it */
    S2Q_FRAME_READY = 2,   /* complete; consumer may claim it */
    S2Q_FRAME_READING = 3, /* consumer owns it */
};

enum s2q_pixel_format {
    S2Q_FORMAT_RGBA8_SRGB = 1,
    S2Q_FORMAT_RGBA8_UNORM = 2,
};

/* Both eyes side by side: left eye in x [0, eye_width), right eye after it. */
typedef struct s2q_frame_slot {
    uint32_t state; /* s2q_frame_state, accessed atomically */
    uint32_t format;
    uint64_t frame_index;
    int64_t pose_time_ns; /* the head pose this frame was rendered for */
    s2q_pose head;
    uint32_t width;  /* whole image: 2 * eye width */
    uint32_t height;
    uint32_t stride; /* bytes per row */
    uint32_t reserved0;
    uint64_t data_offset; /* from the start of the shared region */
    uint64_t data_size;
} s2q_frame_slot;

/* ---------------------------------------------------------------------- */
/* The shared region                                                      */
/* ---------------------------------------------------------------------- */

enum s2q_host_state {
    S2Q_HOST_IDLE = 0,
    S2Q_HOST_RUNNING = 1, /* OpenXR session running (visible) */
    S2Q_HOST_FOCUSED = 2, /* OpenXR session focused: input is ours */
    S2Q_HOST_STOPPING = 3,
};

typedef struct s2q_shared {
    /* Written once by the host before the region is shared. */
    uint32_t magic;
    uint32_t version;
    uint64_t total_size;
    uint32_t header_size; /* sizeof(s2q_shared) on the host */
    uint32_t frame_slot_count;

    /* Host -> guest. */
    S2Q_ALIGNED(64) uint32_t host_state;
    uint32_t display_seq; /* seqlock: odd while being written */
    s2q_display display;

    S2Q_ALIGNED(64) uint32_t tracking_seq; /* seqlock */
    uint32_t reserved1;
    s2q_tracking tracking;

    /* Guest -> host (single producer: the driver; single consumer: the host). */
    S2Q_ALIGNED(64) uint32_t haptic_write;
    S2Q_ALIGNED(64) uint32_t haptic_read;
    s2q_haptic haptic[S2Q_HAPTIC_RING_SIZE];

    /* Frames: slot headers here, pixel data later in the region. */
    S2Q_ALIGNED(64) s2q_frame_slot frames[S2Q_MAX_FRAME_SLOTS];
} s2q_shared;

/* ---------------------------------------------------------------------- */
/* Socket messages                                                        */
/* ---------------------------------------------------------------------- */

enum s2q_msg_type {
    S2Q_MSG_HELLO = 1,          /* host -> guest, fd attached; a = version, b = region size */
    S2Q_MSG_CLIENT_HELLO = 2,   /* guest -> host; a = role, b = pid */
    S2Q_MSG_TRACKING = 3,       /* host -> guest; b = tracking_seq */
    S2Q_MSG_DISPLAY = 4,        /* host -> guest; display info changed */
    S2Q_MSG_HAPTIC = 5,         /* guest -> host; haptic events queued */
    S2Q_MSG_FRAME_READY = 6,    /* guest -> host; a = slot, b = frame_index */
    S2Q_MSG_STATE = 7,          /* host -> guest; a = s2q_host_state */
    S2Q_MSG_BYE = 8,
};

enum s2q_client_role {
    S2Q_ROLE_DRIVER = 1,     /* OpenVR driver in vrserver */
    S2Q_ROLE_COMPOSITOR = 2, /* capture layer in vrcompositor */
    S2Q_ROLE_TOOL = 3,       /* diagnostics */
};

typedef struct s2q_msg {
    uint32_t type;
    uint32_t a;
    uint64_t b;
} s2q_msg;

/* ---------------------------------------------------------------------- */
/* Layout checks                                                          */
/* ---------------------------------------------------------------------- */

#ifdef __cplusplus
#define S2Q_STATIC_ASSERT(c, m) static_assert(c, m)
#else
#define S2Q_STATIC_ASSERT(c, m) _Static_assert(c, m)
#endif

S2Q_STATIC_ASSERT(sizeof(s2q_pose) == 56, "s2q_pose layout");
S2Q_STATIC_ASSERT(sizeof(s2q_hand) == 156, "s2q_hand layout");
S2Q_STATIC_ASSERT(sizeof(s2q_tracking) == 416, "s2q_tracking layout");
S2Q_STATIC_ASSERT(sizeof(s2q_display) == 192, "s2q_display layout");
S2Q_STATIC_ASSERT(sizeof(s2q_frame_slot) == 112, "s2q_frame_slot layout");
S2Q_STATIC_ASSERT(sizeof(s2q_msg) == 16, "s2q_msg layout");
S2Q_STATIC_ASSERT(offsetof(s2q_shared, host_state) == 64, "s2q_shared layout");
S2Q_STATIC_ASSERT(offsetof(s2q_shared, tracking_seq) == 320, "s2q_shared layout");
S2Q_STATIC_ASSERT(offsetof(s2q_shared, haptic_write) == 768, "s2q_shared layout");
S2Q_STATIC_ASSERT(offsetof(s2q_shared, frames) == 1408, "s2q_shared layout");
S2Q_STATIC_ASSERT(sizeof(s2q_shared) == 1856, "s2q_shared layout");

/* ---------------------------------------------------------------------- */
/* Seqlock and ring helpers                                               */
/* ---------------------------------------------------------------------- */

static inline void s2q_seq_write_begin(uint32_t *seq) {
    uint32_t s = __atomic_load_n(seq, __ATOMIC_RELAXED);
    __atomic_store_n(seq, s + 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
}

static inline void s2q_seq_write_end(uint32_t *seq) {
    uint32_t s = __atomic_load_n(seq, __ATOMIC_RELAXED);
    __atomic_store_n(seq, s + 1, __ATOMIC_RELEASE);
}

/* Returns the sequence to pass to s2q_seq_read_retry, or an odd value if a
 * write is in progress (the caller should try again). */
static inline uint32_t s2q_seq_read_begin(const uint32_t *seq) {
    return __atomic_load_n(seq, __ATOMIC_ACQUIRE);
}

/* Non-zero if the data read since s2q_seq_read_begin may be torn. */
static inline int s2q_seq_read_retry(const uint32_t *seq, uint32_t start) {
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return (start & 1u) || __atomic_load_n(seq, __ATOMIC_RELAXED) != start;
}

#ifdef __cplusplus
}
#endif

#endif /* S2Q_BRIDGE_H */
