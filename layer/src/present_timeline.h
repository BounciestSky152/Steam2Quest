// The presentation engine of the headset's fake swapchain: when each
// presented image reaches the display, on the Quest's vblank clock, when an
// image can be acquired again, and which present IDs have been shown
// (VK_KHR_present_id and VK_KHR_present_wait).
//
// A real display swapchain in FIFO mode shows one image per vblank, in
// order, and gives an image back when the next one replaces it on the
// screen. A compositor that renders as fast as its swapchain lets it is held
// to the display's rate that way. Without it, it would render as fast as it
// can, on a GPU it shares with the Quest's own compositor.
//
// Times are CLOCK_MONOTONIC nanoseconds.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <utility>
#include <vector>

namespace s2q {

enum class Pacing {
    kFifo,       // one image per vblank, in order
    kMailbox,    // shown at the next vblank; a newer present replaces it until then
    kImmediate,  // shown at once
};

class PresentTimeline {
public:
    static constexpr int64_t kNever = INT64_MAX;

    explicit PresentTimeline(uint32_t images = 0) : free_at_(images, 0) {}

    // A swapchain of `images` images, none of them shown.
    void Reset(uint32_t images) {
        free_at_.assign(images, 0);
        shown_ = -1;
        last_shown_ = 0;
    }

    // Image `index` is presented at `now`; `vblank` is the display's first
    // vblank after `now` and `period` its frame time. Returns when the image
    // is shown. Not thread-safe: the swapchain's acquires and presents are
    // externally synchronized.
    int64_t Present(uint32_t index, Pacing pacing, int64_t now, int64_t vblank, int64_t period) {
        if (index >= free_at_.size()) return now;
        int64_t at = now;
        if (pacing == Pacing::kFifo) {
            // Behind the images already waiting for their vblank.
            at = last_shown_ >= vblank ? last_shown_ + period : vblank;
        } else if (pacing == Pacing::kMailbox) {
            at = vblank;
        }
        // The image this one replaces is free once it is off the screen: at
        // this image's vblank in FIFO mode, even if it is still waiting for its
        // own. Otherwise at once if it never reached the screen (mailbox: this
        // one replaces it there) or the screen changes now (immediate).
        if (shown_ >= 0 && static_cast<uint32_t>(shown_) != index) {
            int64_t freed = at;
            if (pacing == Pacing::kImmediate || (pacing == Pacing::kMailbox && last_shown_ > now)) freed = now;
            free_at_[shown_] = freed;
        }
        // Unlike FIFO, these don't queue behind earlier presents: anything
        // still due to leave the screen later (queued by FIFO presents before
        // a switch of mode) is off it once this image is shown.
        if (pacing != Pacing::kFifo)
            for (int64_t &f : free_at_)
                if (f != kNever && f > at) f = at;
        free_at_[index] = kNever;
        shown_ = static_cast<int32_t>(index);
        last_shown_ = at;
        return at;
    }

    // When image `index` can be acquired: at once if not after `now`, kNever
    // if not before another present.
    int64_t FreeAt(uint32_t index) const { return index < free_at_.size() ? free_at_[index] : kNever; }

    // Present ID `id` (0: none) is shown at `at`. Thread-safe.
    void NoteShown(uint64_t id, int64_t at) {
        if (!id) return;
        std::lock_guard<std::mutex> lock(ids_lock_);
        shown_ids_.emplace_back(id, at);
        while (shown_ids_.size() > kKeep) {
            dropped_ = shown_ids_.front();
            shown_ids_.pop_front();
        }
        ids_cv_.notify_all();
    }

    // When the first present with an ID of at least `id` is shown, once it has
    // been presented; kNever if none has been by `deadline`. `now` is the
    // clock. Thread-safe.
    template <typename Clock>
    int64_t ShownAt(uint64_t id, int64_t deadline, Clock now) {
        std::unique_lock<std::mutex> lock(ids_lock_);
        for (;;) {
            if (dropped_.first >= id && dropped_.first) return dropped_.second;
            for (const auto &e : shown_ids_)
                if (e.first >= id) return e.second;
            const int64_t t = now();
            if (t >= deadline) return kNever;
            // Re-checked at least every 100 ms.
            ids_cv_.wait_for(lock, std::chrono::nanoseconds(std::min<int64_t>(deadline - t, 100000000)));
        }
    }

private:
    static constexpr size_t kKeep = 64;

    std::vector<int64_t> free_at_;
    int32_t shown_ = -1;     // the image last presented
    int64_t last_shown_ = 0;  // when it is shown

    std::mutex ids_lock_;
    std::condition_variable ids_cv_;
    std::deque<std::pair<uint64_t, int64_t>> shown_ids_;  // in present order, so increasing
    std::pair<uint64_t, int64_t> dropped_{0, 0};           // the newest one no longer kept
};

}  // namespace s2q
