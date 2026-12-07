// Guest side of the Steam2Quest bridge: connects to the Quest app and maps
// its shared memory. Used by the OpenVR driver (and, later, the compositor
// capture layer). Plain POSIX; no OpenVR or Android dependencies.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <string>

#include "s2q/bridge.h"

namespace s2q {

// The socket path the guest should use: $S2Q_BRIDGE_SOCKET, else the default.
std::string DefaultSocketPath();

class BridgeClient {
public:
    BridgeClient() = default;
    ~BridgeClient();
    BridgeClient(const BridgeClient &) = delete;
    BridgeClient &operator=(const BridgeClient &) = delete;

    // Connects, receives the shared memory and answers the hello.
    // Blocks for at most timeout_ms waiting for the host's hello.
    bool Connect(const std::string &socket_path, uint32_t role, std::string *error,
                 int timeout_ms = 2000);
    void Close();
    bool connected() const { return fd_ >= 0 && shared_ != nullptr; }
    int fd() const { return fd_; }

    const s2q_shared *shared() const { return shared_; }

    // Consistent snapshots of host-written data. Return false if the host was
    // mid-write for every attempt (very unlikely) or not connected.
    bool ReadTracking(s2q_tracking *out, uint32_t *seq = nullptr) const;
    bool ReadDisplay(s2q_display *out, uint32_t *seq = nullptr) const;
    uint32_t HostState() const;
    uint32_t TrackingSeq() const;

    // Waits for one message from the host. Returns the message type, 0 on
    // timeout, or -1 if the host went away (the client is then closed).
    int Wait(int timeout_ms, s2q_msg *msg = nullptr);

    // Queues a haptic event for the host. False if the ring is full.
    bool PushHaptic(const s2q_haptic &event);

    // Frame producer API (compositor capture layer).
    int BeginFrame();                       // slot index, or -1
    uint8_t *FrameData(int slot);
    const s2q_frame_slot *FrameSlot(int slot) const;
    bool SubmitFrame(int slot, uint64_t frame_index, const s2q_pose &head,
                     int64_t pose_time_ns);

private:
    bool Send(const s2q_msg &msg);

    int fd_ = -1;
    s2q_shared *shared_ = nullptr;
    size_t region_size_ = 0;
};

// Monotonic clock in nanoseconds (the bridge's time base).
int64_t NowNs();

}  // namespace s2q
