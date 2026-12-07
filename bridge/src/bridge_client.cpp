// SPDX-License-Identifier: GPL-3.0-or-later
#include "s2q/bridge_client.hpp"

#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "socket_util.hpp"

namespace s2q {

using detail::ErrnoString;

namespace {
constexpr int kSeqlockTries = 1000;
}

int64_t NowNs() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

std::string DefaultSocketPath() {
    const char *env = getenv(S2Q_BRIDGE_SOCKET_ENV);
    if (env && *env) return env;
    return S2Q_BRIDGE_DEFAULT_SOCKET;
}

BridgeClient::~BridgeClient() { Close(); }

void BridgeClient::Close() {
    if (fd_ >= 0) {
        detail::SendMessage(fd_, s2q_msg{S2Q_MSG_BYE, 0, 0}, -1, false);
        close(fd_);
        fd_ = -1;
    }
    if (shared_) {
        munmap(shared_, region_size_);
        shared_ = nullptr;
        region_size_ = 0;
    }
}

bool BridgeClient::Connect(const std::string &socket_path, uint32_t role, std::string *error,
                           int timeout_ms) {
    Close();
    sockaddr_un addr;
    socklen_t addr_len;
    if (!detail::MakeAddress(socket_path, &addr, &addr_len, error)) return false;

    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        if (error) *error = ErrnoString("socket");
        return false;
    }
    if (connect(fd, reinterpret_cast<sockaddr *>(&addr), addr_len) != 0) {
        if (error) *error = ErrnoString(("connect " + socket_path).c_str());
        close(fd);
        return false;
    }

    pollfd pfd{fd, POLLIN, 0};
    int pr;
    do {
        pr = poll(&pfd, 1, timeout_ms);
    } while (pr < 0 && errno == EINTR);
    if (pr <= 0) {
        if (error) *error = pr == 0 ? "timed out waiting for the host's hello" : ErrnoString("poll");
        close(fd);
        return false;
    }

    s2q_msg hello{};
    int shm_fd = -1;
    int r = detail::ReceiveMessage(fd, &hello, &shm_fd);
    if (r != 1 || hello.type != S2Q_MSG_HELLO || shm_fd < 0) {
        if (error) *error = r == 0 ? "host closed the connection" : "bad hello from host";
        if (shm_fd >= 0) close(shm_fd);
        close(fd);
        return false;
    }
    if (hello.a != S2Q_BRIDGE_VERSION) {
        if (error) {
            *error = "bridge version mismatch: host speaks " + std::to_string(hello.a) +
                     ", this build speaks " + std::to_string(S2Q_BRIDGE_VERSION);
        }
        close(shm_fd);
        close(fd);
        return false;
    }

    struct stat st;
    if (fstat(shm_fd, &st) != 0 || static_cast<uint64_t>(st.st_size) != hello.b ||
        hello.b < sizeof(s2q_shared)) {
        if (error) *error = "shared memory size does not match the hello";
        close(shm_fd);
        close(fd);
        return false;
    }
    size_t size = static_cast<size_t>(hello.b);
    void *p = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, 0);
    close(shm_fd);
    if (p == MAP_FAILED) {
        if (error) *error = ErrnoString("mmap");
        close(fd);
        return false;
    }
    auto *shared = static_cast<s2q_shared *>(p);
    bool ok = shared->magic == S2Q_BRIDGE_MAGIC && shared->version == S2Q_BRIDGE_VERSION &&
              shared->total_size == size && shared->header_size == sizeof(s2q_shared) &&
              shared->frame_slot_count <= S2Q_MAX_FRAME_SLOTS;
    for (uint32_t i = 0; ok && i < shared->frame_slot_count; i++) {
        const s2q_frame_slot &s = shared->frames[i];
        ok = s.data_offset >= sizeof(s2q_shared) && s.data_offset <= size &&
             s.data_size <= size - s.data_offset &&
             static_cast<uint64_t>(s.stride) * s.height <= s.data_size;
    }
    if (!ok) {
        if (error) *error = "shared memory header is not valid";
        munmap(p, size);
        close(fd);
        return false;
    }

    fd_ = fd;
    shared_ = shared;
    region_size_ = size;
    if (!Send(s2q_msg{S2Q_MSG_CLIENT_HELLO, role, static_cast<uint64_t>(getpid())})) {
        if (error) *error = ErrnoString("sending hello");
        Close();
        return false;
    }
    return true;
}

bool BridgeClient::Send(const s2q_msg &msg) {
    return fd_ >= 0 && detail::SendMessage(fd_, msg, -1, true);
}

bool BridgeClient::ReadTracking(s2q_tracking *out, uint32_t *seq) const {
    if (!shared_) return false;
    for (int i = 0; i < kSeqlockTries; i++) {
        uint32_t s = s2q_seq_read_begin(&shared_->tracking_seq);
        memcpy(out, &shared_->tracking, sizeof(*out));
        if (!s2q_seq_read_retry(&shared_->tracking_seq, s)) {
            if (seq) *seq = s;
            return true;
        }
    }
    return false;
}

bool BridgeClient::ReadDisplay(s2q_display *out, uint32_t *seq) const {
    if (!shared_) return false;
    for (int i = 0; i < kSeqlockTries; i++) {
        uint32_t s = s2q_seq_read_begin(&shared_->display_seq);
        memcpy(out, &shared_->display, sizeof(*out));
        if (!s2q_seq_read_retry(&shared_->display_seq, s)) {
            if (seq) *seq = s;
            return true;
        }
    }
    return false;
}

uint32_t BridgeClient::HostState() const {
    return shared_ ? __atomic_load_n(&shared_->host_state, __ATOMIC_ACQUIRE)
                   : static_cast<uint32_t>(S2Q_HOST_IDLE);
}

uint32_t BridgeClient::TrackingSeq() const {
    return shared_ ? __atomic_load_n(&shared_->tracking_seq, __ATOMIC_ACQUIRE) : 0;
}

int BridgeClient::Wait(int timeout_ms, s2q_msg *msg) {
    if (fd_ < 0) return -1;
    pollfd pfd{fd_, POLLIN, 0};
    int pr;
    do {
        pr = poll(&pfd, 1, timeout_ms);
    } while (pr < 0 && errno == EINTR);
    if (pr == 0) return 0;
    if (pr < 0) return -1;
    s2q_msg m{};
    int passed = -1;
    int r = detail::ReceiveMessage(fd_, &m, &passed);
    if (passed >= 0) close(passed);
    if (r == 1) {
        if (msg) *msg = m;
        return static_cast<int>(m.type);
    }
    if (r == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
    Close();
    return -1;
}

bool BridgeClient::PushHaptic(const s2q_haptic &event) {
    if (!shared_) return false;
    uint32_t w = __atomic_load_n(&shared_->haptic_write, __ATOMIC_RELAXED);
    uint32_t r = __atomic_load_n(&shared_->haptic_read, __ATOMIC_ACQUIRE);
    if (w - r >= S2Q_HAPTIC_RING_SIZE) return false;
    shared_->haptic[w % S2Q_HAPTIC_RING_SIZE] = event;
    __atomic_store_n(&shared_->haptic_write, w + 1, __ATOMIC_RELEASE);
    detail::SendMessage(fd_, s2q_msg{S2Q_MSG_HAPTIC, 0, 0}, -1, false);
    return true;
}

int BridgeClient::BeginFrame() {
    if (!shared_) return -1;
    const uint32_t n = shared_->frame_slot_count;
    // Prefer a free slot; otherwise overwrite the oldest frame nobody took.
    for (uint32_t i = 0; i < n; i++) {
        uint32_t expected = S2Q_FRAME_FREE;
        if (__atomic_compare_exchange_n(&shared_->frames[i].state, &expected, S2Q_FRAME_WRITING,
                                        false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return static_cast<int>(i);
        }
    }
    int oldest = -1;
    uint64_t oldest_index = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (__atomic_load_n(&shared_->frames[i].state, __ATOMIC_ACQUIRE) != S2Q_FRAME_READY) continue;
        uint64_t idx = __atomic_load_n(&shared_->frames[i].frame_index, __ATOMIC_RELAXED);
        if (oldest < 0 || idx < oldest_index) {
            oldest = static_cast<int>(i);
            oldest_index = idx;
        }
    }
    if (oldest >= 0) {
        uint32_t expected = S2Q_FRAME_READY;
        if (__atomic_compare_exchange_n(&shared_->frames[oldest].state, &expected,
                                        S2Q_FRAME_WRITING, false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) {
            return oldest;
        }
    }
    return -1;
}

uint8_t *BridgeClient::FrameData(int slot) {
    if (!shared_ || slot < 0 || static_cast<uint32_t>(slot) >= shared_->frame_slot_count)
        return nullptr;
    return reinterpret_cast<uint8_t *>(shared_) + shared_->frames[slot].data_offset;
}

const s2q_frame_slot *BridgeClient::FrameSlot(int slot) const {
    if (!shared_ || slot < 0 || static_cast<uint32_t>(slot) >= shared_->frame_slot_count)
        return nullptr;
    return &shared_->frames[slot];
}

bool BridgeClient::SubmitFrame(int slot, uint64_t frame_index, const s2q_pose &head,
                               int64_t pose_time_ns) {
    if (!shared_ || slot < 0 || static_cast<uint32_t>(slot) >= shared_->frame_slot_count)
        return false;
    s2q_frame_slot &s = shared_->frames[slot];
    s.head = head;
    s.pose_time_ns = pose_time_ns;
    __atomic_store_n(&s.frame_index, frame_index, __ATOMIC_RELAXED);
    __atomic_store_n(&s.state, static_cast<uint32_t>(S2Q_FRAME_READY), __ATOMIC_RELEASE);
    return Send(s2q_msg{S2Q_MSG_FRAME_READY, static_cast<uint32_t>(slot), frame_index});
}

}  // namespace s2q
