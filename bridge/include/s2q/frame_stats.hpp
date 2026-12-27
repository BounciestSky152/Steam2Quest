// Frame statistics for the logs. Over each period they count the frames a
// stage passed on, how long it spent on each, how old their poses were, and
// what a sample of the picture holds. The capture layer writes them to
// capture.log and the Quest app to its log and status panel, so a black
// headset shows on which side of the bridge the picture is lost.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace s2q {

// What a grid of pixels of an RGBA8 picture holds.
struct Picture {
    static constexpr uint8_t kBlack = 8;  // a channel at most this is black

    uint32_t samples = 0;   // pixels looked at
    uint32_t lit = 0;       // of them, not black
    uint32_t mean[3] = {};  // their mean red, green and blue
};

// Looks at up to cols x rows pixels, spread evenly over a w x h RGBA8 picture
// with `stride` bytes per row.
inline Picture SamplePicture(const void *rgba, uint32_t w, uint32_t h, size_t stride, uint32_t cols = 64,
                             uint32_t rows = 32) {
    Picture p;
    if (!rgba || !w || !h || !cols || !rows || stride < static_cast<size_t>(w) * 4) return p;
    cols = std::min(cols, w);
    rows = std::min(rows, h);
    const auto *base = static_cast<const uint8_t *>(rgba);
    uint64_t sum[3] = {};
    for (uint32_t r = 0; r < rows; r++) {
        const uint64_t y = (2 * static_cast<uint64_t>(r) + 1) * h / (2 * static_cast<uint64_t>(rows));
        for (uint32_t c = 0; c < cols; c++) {
            const uint64_t x = (2 * static_cast<uint64_t>(c) + 1) * w / (2 * static_cast<uint64_t>(cols));
            const uint8_t *px = base + y * stride + x * 4;
            for (int k = 0; k < 3; k++) sum[k] += px[k];
            if (px[0] > Picture::kBlack || px[1] > Picture::kBlack || px[2] > Picture::kBlack) p.lit++;
            p.samples++;
        }
    }
    for (int k = 0; k < 3; k++) p.mean[k] = static_cast<uint32_t>(sum[k] / p.samples);
    return p;
}

// How much of the picture is not black: "64%", "under 1%" or "none".
inline std::string LitShare(const Picture &p) {
    if (!p.lit) return "none";
    const uint64_t pct = (100 * static_cast<uint64_t>(p.lit) + p.samples / 2) / p.samples;
    return pct ? std::to_string(pct) + "%" : "under 1%";
}

// "64% not black, mean RGB 41 38 35", "all black", or "" if not sampled.
inline std::string Describe(const Picture &p) {
    if (!p.samples) return "";
    if (!p.lit) return "all black";
    char buf[96];
    snprintf(buf, sizeof buf, "%s not black, mean RGB %u %u %u", LitShare(p).c_str(), p.mean[0], p.mean[1],
             p.mean[2]);
    return buf;
}

// Writes a w x h RGBA8 picture with `stride` bytes per row to `path` as a
// binary PPM (RGB, alpha dropped). It is written next to `path` first and
// then renamed, so a reader never sees half of it. The bytes are written as
// they are: a picture in sRGB looks right in a viewer, a linear one dark.
inline bool WritePpm(const std::string &path, const void *rgba, uint32_t w, uint32_t h, size_t stride) {
    if (!rgba || !w || !h || stride < static_cast<size_t>(w) * 4) return false;
    const std::string part = path + ".part";
    FILE *f = fopen(part.c_str(), "wb");
    if (!f) return false;
    bool ok = fprintf(f, "P6\n%u %u\n255\n", w, h) > 0;
    std::vector<uint8_t> row(static_cast<size_t>(w) * 3);
    const auto *base = static_cast<const uint8_t *>(rgba);
    for (uint32_t y = 0; ok && y < h; y++) {
        const uint8_t *src = base + static_cast<size_t>(y) * stride;
        for (uint32_t x = 0; x < w; x++) {
            row[3 * x] = src[4 * x];
            row[3 * x + 1] = src[4 * x + 1];
            row[3 * x + 2] = src[4 * x + 2];
        }
        ok = fwrite(row.data(), 1, row.size(), f) == row.size();
    }
    ok = fclose(f) == 0 && ok;
    if (ok) ok = rename(part.c_str(), path.c_str()) == 0;
    if (!ok) {
        const int err = errno;  // the reason, not remove()'s
        remove(part.c_str());
        errno = err;
    }
    return ok;
}

// Counts frames over periods: the first one `first_ns` long, so the first
// line comes soon, then `period_ns` each.
class FrameStats {
public:
    static constexpr int64_t kNoAge = INT64_MIN;

    struct Period {
        double seconds = 0;
        uint32_t done = 0;       // frames passed on
        uint32_t missed = 0;     // frames dropped or repeated
        double busy_ms = 0;      // mean time spent on a frame passed on
        double busy_max_ms = 0;  // the longest
        double part_ms = 0;      // mean of the part of it measured apart
        double age_ms = -1;      // mean age of their poses (-1: not known)

        double Rate() const { return seconds > 0 ? done / seconds : 0; }
    };

    explicit FrameStats(int64_t first_ns = 2000000000LL, int64_t period_ns = 10000000000LL)
        : first_ns_(first_ns), period_ns_(period_ns) {}

    // A frame at `now`, passed on or not. For one passed on: `busy_ns` spent
    // on it, `part_ns` of that measured apart, and how old its pose was.
    void Note(int64_t now, bool done, int64_t busy_ns = 0, int64_t part_ns = 0, int64_t age_ns = kNoAge) {
        if (!started_) {
            started_ = true;
            start_ = now;
        }
        if (!done) {
            missed_++;
            return;
        }
        done_++;
        busy_ += busy_ns;
        busy_max_ = std::max(busy_max_, busy_ns);
        part_ += part_ns;
        if (age_ns != kNoAge) {
            age_ += age_ns;
            aged_++;
        }
    }

    bool Started() const { return started_; }
    int64_t start() const { return start_; }

    // Whether the period is over.
    bool Due(int64_t now) const { return started_ && now - start_ >= (periods_ ? period_ns_ : first_ns_); }

    // The period's numbers; the next period starts at `now`.
    Period End(int64_t now) {
        Period p;
        p.seconds = static_cast<double>(now - start_) / 1e9;
        p.done = done_;
        p.missed = missed_;
        if (done_) {
            p.busy_ms = static_cast<double>(busy_) / 1e6 / done_;
            p.part_ms = static_cast<double>(part_) / 1e6 / done_;
        }
        p.busy_max_ms = static_cast<double>(busy_max_) / 1e6;
        if (aged_) p.age_ms = static_cast<double>(age_) / 1e6 / aged_;
        start_ = now;
        periods_++;
        done_ = missed_ = aged_ = 0;
        busy_ = busy_max_ = part_ = age_ = 0;
        return p;
    }

private:
    int64_t first_ns_, period_ns_;
    bool started_ = false;
    int64_t start_ = 0;
    uint64_t periods_ = 0;
    uint32_t done_ = 0, missed_ = 0, aged_ = 0;
    int64_t busy_ = 0, busy_max_ = 0, part_ = 0, age_ = 0;
};

}  // namespace s2q
