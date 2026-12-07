// SPDX-License-Identifier: GPL-3.0-or-later
#include "s2q/bridge_server.hpp"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>

#include "socket_util.hpp"

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif

namespace s2q {

using detail::ErrnoString;

namespace {

constexpr size_t kPage = 4096;

size_t RoundUp(size_t n, size_t to) { return (n + to - 1) / to * to; }

int CreateSharedMemory(size_t size, std::string *error) {
    // memfd_create through syscall(): works on bionic before API 30 and glibc.
    int fd = static_cast<int>(syscall(SYS_memfd_create, "steam2quest-bridge", MFD_CLOEXEC));
    if (fd < 0) {
        if (error) *error = ErrnoString("memfd_create");
        return -1;
    }
    if (ftruncate(fd, static_cast<off_t>(size)) != 0) {
        if (error) *error = ErrnoString("ftruncate");
        close(fd);
        return -1;
    }
    return fd;
}

}  // namespace

BridgeServer::BridgeServer() = default;

BridgeServer::~BridgeServer() { Stop(); }

void BridgeServer::Log(const std::string &msg) {
    if (on_log) on_log(msg);
}

bool BridgeServer::Start(const ServerConfig &config, std::string *error) {
    if (running_) {
        if (error) *error = "already running";
        return false;
    }
    config_ = config;
    config_.frame_slots = std::min<uint32_t>(config_.frame_slots, S2Q_MAX_FRAME_SLOTS);

    // Region: header, then one page-aligned buffer per frame slot.
    frame_width_ = config_.display.eye_width * 2;
    frame_height_ = config_.display.eye_height;
    frame_stride_ = frame_width_ * 4;
    frame_size_ = RoundUp(static_cast<size_t>(frame_stride_) * frame_height_, kPage);
    size_t header = RoundUp(sizeof(s2q_shared), kPage);
    region_size_ = header + (config_.frame_slots ? frame_size_ * config_.frame_slots : 0);

    shm_fd_ = CreateSharedMemory(region_size_, error);
    if (shm_fd_ < 0) return false;
    void *p = mmap(nullptr, region_size_, PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd_, 0);
    if (p == MAP_FAILED) {
        if (error) *error = ErrnoString("mmap");
        Stop();
        return false;
    }
    region_ = static_cast<uint8_t *>(p);
    shared_ = reinterpret_cast<s2q_shared *>(region_);
    memset(shared_, 0, sizeof(*shared_));
    shared_->magic = S2Q_BRIDGE_MAGIC;
    shared_->version = S2Q_BRIDGE_VERSION;
    shared_->total_size = region_size_;
    shared_->header_size = sizeof(s2q_shared);
    shared_->frame_slot_count = config_.frame_slots;
    shared_->display = config_.display;
    for (uint32_t i = 0; i < config_.frame_slots; i++) {
        s2q_frame_slot &slot = shared_->frames[i];
        frame_offset_[i] = header + frame_size_ * i;
        slot.state = S2Q_FRAME_FREE;
        slot.format = config_.frame_format;
        slot.width = frame_width_;
        slot.height = frame_height_;
        slot.stride = frame_stride_;
        slot.data_offset = frame_offset_[i];
        slot.data_size = frame_size_;
    }

    sockaddr_un addr;
    socklen_t addr_len;
    if (!detail::MakeAddress(config_.socket_path, &addr, &addr_len, error)) {
        Stop();
        return false;
    }
    listen_fd_ = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (listen_fd_ < 0) {
        if (error) *error = ErrnoString("socket");
        Stop();
        return false;
    }
    if (config_.socket_path[0] != '@') {
        unlink(config_.socket_path.c_str());  // stale socket from a previous run
    }
    if (bind(listen_fd_, reinterpret_cast<sockaddr *>(&addr), addr_len) != 0) {
        if (error) *error = ErrnoString("bind");
        Stop();
        return false;
    }
    if (config_.socket_path[0] != '@') {
        bound_path_ = config_.socket_path;
        chmod(bound_path_.c_str(), 0600);
    }
    if (listen(listen_fd_, 8) != 0) {
        if (error) *error = ErrnoString("listen");
        Stop();
        return false;
    }
    wake_fd_ = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (wake_fd_ < 0) {
        if (error) *error = ErrnoString("eventfd");
        Stop();
        return false;
    }

    running_ = true;
    io_thread_ = std::thread(&BridgeServer::IoThread, this);
    Log("bridge listening on " + config_.socket_path);
    return true;
}

void BridgeServer::Stop() {
    if (running_.exchange(false)) {
        uint64_t one = 1;
        (void)!write(wake_fd_, &one, sizeof(one));
    }
    if (io_thread_.joinable()) io_thread_.join();
    {
        std::lock_guard<std::mutex> lock(clients_mutex_);
        for (auto &c : clients_) close(c.fd);
        clients_.clear();
    }
    if (listen_fd_ >= 0) close(listen_fd_);
    if (wake_fd_ >= 0) close(wake_fd_);
    listen_fd_ = wake_fd_ = -1;
    if (!bound_path_.empty()) {
        unlink(bound_path_.c_str());
        bound_path_.clear();
    }
    if (region_) munmap(region_, region_size_);
    region_ = nullptr;
    shared_ = nullptr;
    if (shm_fd_ >= 0) close(shm_fd_);
    shm_fd_ = -1;
}

ClientInfo BridgeServer::DropClient(size_t index) {
    // clients_mutex_ must be held. The caller reports the drop after unlocking.
    ClientInfo c = clients_[index];
    close(c.fd);
    clients_.erase(clients_.begin() + static_cast<long>(index));
    return c;
}

void BridgeServer::IoThread() {
    std::vector<pollfd> fds;
    while (running_) {
        fds.clear();
        fds.push_back({wake_fd_, POLLIN, 0});
        fds.push_back({listen_fd_, POLLIN, 0});
        {
            std::lock_guard<std::mutex> lock(clients_mutex_);
            for (auto &c : clients_) fds.push_back({c.fd, POLLIN, 0});
        }
        int n = poll(fds.data(), fds.size(), 1000);
        if (n < 0) {
            if (errno == EINTR) continue;
            Log(ErrnoString("poll"));
            break;
        }
        if (!running_) break;

        if (fds[1].revents & POLLIN) {
            int cfd = accept4(listen_fd_, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
            if (cfd >= 0) {
                ClientInfo info;
                info.fd = cfd;
                ucred cred{};
                socklen_t len = sizeof(cred);
                bool ok = getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0;
                // Only processes of our own uid (the PRoot guest runs as the
                // app's uid) may see head tracking or submit frames.
                if (!ok || cred.uid != getuid()) {
                    Log("rejected bridge client with uid " + std::to_string(cred.uid));
                    close(cfd);
                } else {
                    info.pid = cred.pid;
                    info.uid = cred.uid;
                    s2q_msg hello{S2Q_MSG_HELLO, S2Q_BRIDGE_VERSION, region_size_};
                    if (detail::SendMessage(cfd, hello, shm_fd_)) {
                        std::lock_guard<std::mutex> lock(clients_mutex_);
                        clients_.push_back(info);
                    } else {
                        Log(ErrnoString("sending hello"));
                        close(cfd);
                    }
                }
            }
        }

        for (size_t i = 2; i < fds.size(); i++) {
            if (!(fds[i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            for (;;) {
                s2q_msg msg{};
                int passed = -1;
                int r = detail::ReceiveMessage(fds[i].fd, &msg, &passed);
                if (passed >= 0) close(passed);  // clients never send fds
                if (r == 1) {
                    std::unique_lock<std::mutex> lock(clients_mutex_);
                    auto it = std::find_if(clients_.begin(), clients_.end(),
                                           [&](const ClientInfo &c) { return c.fd == fds[i].fd; });
                    if (it == clients_.end()) break;
                    switch (msg.type) {
                    case S2Q_MSG_CLIENT_HELLO: {
                        it->role = msg.a;
                        ClientInfo copy = *it;
                        lock.unlock();
                        if (on_client_connected) on_client_connected(copy);
                        break;
                    }
                    case S2Q_MSG_FRAME_READY:
                        lock.unlock();
                        if (on_frame_ready && msg.a < config_.frame_slots)
                            on_frame_ready(static_cast<int>(msg.a), msg.b);
                        break;
                    case S2Q_MSG_HAPTIC:
                        lock.unlock();
                        if (on_haptic) on_haptic();
                        break;
                    case S2Q_MSG_BYE: {
                        ClientInfo gone = DropClient(static_cast<size_t>(it - clients_.begin()));
                        lock.unlock();
                        if (on_client_disconnected) on_client_disconnected(gone);
                        break;
                    }
                    default:
                        break;
                    }
                    if (msg.type == S2Q_MSG_BYE) break;
                    continue;
                }
                if (r == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
                // Closed or broken.
                std::unique_lock<std::mutex> lock(clients_mutex_);
                auto it = std::find_if(clients_.begin(), clients_.end(),
                                       [&](const ClientInfo &c) { return c.fd == fds[i].fd; });
                if (it != clients_.end()) {
                    ClientInfo gone = DropClient(static_cast<size_t>(it - clients_.begin()));
                    lock.unlock();
                    if (on_client_disconnected) on_client_disconnected(gone);
                }
                break;
            }
        }
    }
}

void BridgeServer::Broadcast(uint32_t role, const s2q_msg &msg) {
    std::lock_guard<std::mutex> lock(clients_mutex_);
    for (auto &c : clients_) {
        if (role == 0 || c.role == role) {
            // Non-blocking: a slow client just misses a tick and reads the
            // latest state next time.
            detail::SendMessage(c.fd, msg, -1, false);
        }
    }
}

void BridgeServer::SetHostState(uint32_t state) {
    if (!shared_) return;
    __atomic_store_n(&shared_->host_state, state, __ATOMIC_RELEASE);
    Broadcast(0, s2q_msg{S2Q_MSG_STATE, state, 0});
}

void BridgeServer::PublishTracking(const s2q_tracking &tracking) {
    if (!shared_) return;
    s2q_seq_write_begin(&shared_->tracking_seq);
    shared_->tracking = tracking;
    s2q_seq_write_end(&shared_->tracking_seq);
    uint32_t seq = __atomic_load_n(&shared_->tracking_seq, __ATOMIC_RELAXED);
    Broadcast(S2Q_ROLE_DRIVER, s2q_msg{S2Q_MSG_TRACKING, 0, seq});
}

void BridgeServer::UpdateDisplay(const s2q_display &display) {
    if (!shared_) return;
    s2q_seq_write_begin(&shared_->display_seq);
    shared_->display = display;
    s2q_seq_write_end(&shared_->display_seq);
    Broadcast(0, s2q_msg{S2Q_MSG_DISPLAY, 0, 0});
}

bool BridgeServer::PopHaptic(s2q_haptic *out) {
    if (!shared_) return false;
    uint32_t r = __atomic_load_n(&shared_->haptic_read, __ATOMIC_RELAXED);
    uint32_t w = __atomic_load_n(&shared_->haptic_write, __ATOMIC_ACQUIRE);
    if (r == w) return false;
    if (w - r > S2Q_HAPTIC_RING_SIZE) {
        // A misbehaving producer ran ahead; skip to the newest events.
        r = w - S2Q_HAPTIC_RING_SIZE;
    }
    *out = shared_->haptic[r % S2Q_HAPTIC_RING_SIZE];
    __atomic_store_n(&shared_->haptic_read, r + 1, __ATOMIC_RELEASE);
    if (out->hand > S2Q_HAND_RIGHT) return PopHaptic(out);
    return true;
}

int BridgeServer::AcquireLatestFrame() {
    if (!shared_) return -1;
    int best = -1;
    uint64_t best_index = 0;
    for (uint32_t i = 0; i < config_.frame_slots; i++) {
        s2q_frame_slot &s = shared_->frames[i];
        if (__atomic_load_n(&s.state, __ATOMIC_ACQUIRE) != S2Q_FRAME_READY) continue;
        uint64_t idx = __atomic_load_n(&s.frame_index, __ATOMIC_RELAXED);
        if (best < 0 || idx > best_index) {
            best = static_cast<int>(i);
            best_index = idx;
        }
    }
    if (best < 0) return -1;
    uint32_t expected = S2Q_FRAME_READY;
    if (!__atomic_compare_exchange_n(&shared_->frames[best].state, &expected, S2Q_FRAME_READING,
                                     false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return -1;  // the producer reclaimed it; try again next frame
    }
    // Older ready frames will never be shown: hand them back to the producer.
    for (uint32_t i = 0; i < config_.frame_slots; i++) {
        if (static_cast<int>(i) == best) continue;
        s2q_frame_slot &s = shared_->frames[i];
        expected = S2Q_FRAME_READY;
        if (__atomic_load_n(&s.frame_index, __ATOMIC_RELAXED) < best_index) {
            __atomic_compare_exchange_n(&s.state, &expected, S2Q_FRAME_FREE, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        }
    }
    return best;
}

const uint8_t *BridgeServer::FrameData(int slot) const {
    if (!region_ || slot < 0 || static_cast<uint32_t>(slot) >= config_.frame_slots) return nullptr;
    // Use our own offsets, never the (guest-writable) ones in the region.
    return region_ + frame_offset_[slot];
}

const s2q_frame_slot *BridgeServer::FrameSlot(int slot) const {
    if (!shared_ || slot < 0 || static_cast<uint32_t>(slot) >= config_.frame_slots) return nullptr;
    return &shared_->frames[slot];
}

void BridgeServer::ReleaseFrame(int slot) {
    if (!shared_ || slot < 0 || static_cast<uint32_t>(slot) >= config_.frame_slots) return;
    uint32_t expected = S2Q_FRAME_READING;
    __atomic_compare_exchange_n(&shared_->frames[slot].state, &expected, S2Q_FRAME_FREE, false,
                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

size_t BridgeServer::client_count() const {
    std::lock_guard<std::mutex> lock(clients_mutex_);
    return clients_.size();
}

std::vector<ClientInfo> BridgeServer::clients() const {
    std::lock_guard<std::mutex> lock(clients_mutex_);
    return clients_;
}

}  // namespace s2q
