// Host side of the Steam2Quest bridge: owns the socket and shared memory.
// Used by the Quest app's native code and by the s2q-bridge-sim test tool.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "s2q/bridge.h"

namespace s2q {

struct ServerConfig {
    std::string socket_path;  // filesystem path, or "@name" for the abstract namespace
    s2q_display display{};
    uint32_t frame_slots = 3; // 0 disables the CPU frame path
    uint32_t frame_format = S2Q_FORMAT_RGBA8_SRGB;
};

struct ClientInfo {
    int fd = -1;
    uint32_t role = 0;
    int64_t pid = 0;
    uint32_t uid = 0;
};

class BridgeServer {
public:
    BridgeServer();
    ~BridgeServer();
    BridgeServer(const BridgeServer &) = delete;
    BridgeServer &operator=(const BridgeServer &) = delete;

    bool Start(const ServerConfig &config, std::string *error);
    void Stop();
    bool running() const { return running_.load(); }

    s2q_shared *shared() const { return shared_; }
    size_t region_size() const { return region_size_; }

    void SetHostState(uint32_t state);
    void PublishTracking(const s2q_tracking &tracking);
    void UpdateDisplay(const s2q_display &display);
    bool PopHaptic(s2q_haptic *out);

    // Frames written by the guest's compositor capture layer.
    // Returns the newest ready slot (and frees older ready ones), or -1.
    int AcquireLatestFrame();
    const uint8_t *FrameData(int slot) const;
    const s2q_frame_slot *FrameSlot(int slot) const;
    void ReleaseFrame(int slot);
    uint32_t frame_width() const { return frame_width_; }
    uint32_t frame_height() const { return frame_height_; }
    uint32_t frame_stride() const { return frame_stride_; }

    size_t client_count() const;
    std::vector<ClientInfo> clients() const;

    // Called on the I/O thread, without internal locks held. Set before Start().
    std::function<void(const ClientInfo &)> on_client_connected;
    std::function<void(const ClientInfo &)> on_client_disconnected;
    std::function<void(int slot, uint64_t frame_index)> on_frame_ready;
    std::function<void()> on_haptic;
    std::function<void(const std::string &)> on_log;

private:
    void IoThread();
    void Broadcast(uint32_t role, const s2q_msg &msg);
    void Log(const std::string &msg);
    ClientInfo DropClient(size_t index);

    ServerConfig config_;
    std::atomic<bool> running_{false};
    int listen_fd_ = -1;
    int wake_fd_ = -1;
    int shm_fd_ = -1;
    s2q_shared *shared_ = nullptr;
    uint8_t *region_ = nullptr;
    size_t region_size_ = 0;
    uint32_t frame_width_ = 0, frame_height_ = 0, frame_stride_ = 0;
    uint64_t frame_offset_[S2Q_MAX_FRAME_SLOTS] = {};
    uint64_t frame_size_ = 0;
    std::string bound_path_;

    mutable std::mutex clients_mutex_;
    std::vector<ClientInfo> clients_;
    std::thread io_thread_;
};

}  // namespace s2q
