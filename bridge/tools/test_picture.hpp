// The test picture `s2q-bridge-probe --picture` sends to the headset, to check
// the way from the guest to the Quest's display without SteamVR. Each eye's
// half shows:
// - its name, "LEFT" or "RIGHT": swapped eyes, or a picture upside down or
//   mirrored, show at once;
// - a ring that must look round (aspect ratio) around a cross at the image's
//   centre, on a grid in eighths;
// - red, green and blue squares under their letters (channel order);
// - a grey ramp from black to white (gamma: an even ramp, no bands);
// - a frame counter, which keeps counting while frames arrive.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace s2q {
namespace test_picture {

struct Rgb {
    uint8_t r, g, b;
};

constexpr Rgb kBackground{24, 24, 28};
constexpr Rgb kGrid{72, 72, 84};
constexpr Rgb kWhite{240, 240, 240};
constexpr Rgb kRed{255, 0, 0};
constexpr Rgb kGreen{0, 255, 0};
constexpr Rgb kBlue{0, 0, 255};

// 5x7 glyphs, rows top to bottom, bit 4 the leftmost column. Characters
// other than digits, capital letters and space are blank.
inline const uint8_t *Glyph(char c) {
    static const uint8_t kDigits[10][7] = {
        {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}, {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},
        {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}, {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E},
        {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}, {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},
        {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}, {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},
        {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}, {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C},
    };
    static const uint8_t kLetters[26][7] = {
        {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}, {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E},  // A B
        {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E}, {0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C},  // C D
        {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}, {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10},  // E F
        {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F}, {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11},  // G H
        {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}, {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C},  // I J
        {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}, {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F},  // K L
        {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}, {0x11, 0x11, 0x19, 0x15, 0x13, 0x11, 0x11},  // M N
        {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}, {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10},  // O P
        {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D}, {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11},  // Q R
        {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}, {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04},  // S T
        {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}, {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04},  // U V
        {0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0A}, {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11},  // W X
        {0x11, 0x11, 0x11, 0x0A, 0x04, 0x04, 0x04}, {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F},  // Y Z
    };
    static const uint8_t kBlank[7] = {};
    if (c >= '0' && c <= '9') return kDigits[c - '0'];
    if (c >= 'A' && c <= 'Z') return kLetters[c - 'A'];
    return kBlank;
}

// Drawing on an RGBA8 picture (alpha always 255), clipped to it.
class Canvas {
public:
    Canvas(uint8_t *rgba, uint32_t w, uint32_t h, size_t stride) : px_(rgba), w_(w), h_(h), stride_(stride) {}

    // Fills [x0, x1) x [y0, y1).
    void Fill(int64_t x0, int64_t y0, int64_t x1, int64_t y1, Rgb c) {
        x0 = std::max<int64_t>(x0, 0);
        y0 = std::max<int64_t>(y0, 0);
        x1 = std::min<int64_t>(x1, w_);
        y1 = std::min<int64_t>(y1, h_);
        for (int64_t y = y0; y < y1; y++) {
            uint8_t *p = px_ + static_cast<size_t>(y) * stride_ + 4 * static_cast<size_t>(x0);
            for (int64_t x = x0; x < x1; x++, p += 4) {
                p[0] = c.r;
                p[1] = c.g;
                p[2] = c.b;
                p[3] = 255;
            }
        }
    }

    // Text with its top left corner at (x, y), each font pixel `scale` wide.
    void Text(int64_t x, int64_t y, int64_t scale, const char *s, Rgb c) {
        for (; *s; s++, x += 6 * scale) {
            const uint8_t *g = Glyph(*s);
            for (int row = 0; row < 7; row++)
                for (int col = 0; col < 5; col++)
                    if (g[row] & (0x10 >> col))
                        Fill(x + col * scale, y + row * scale, x + (col + 1) * scale, y + (row + 1) * scale, c);
        }
    }

    static int64_t TextWidth(const char *s, int64_t scale) {
        const auto n = static_cast<int64_t>(strlen(s));
        return n ? (6 * n - 1) * scale : 0;
    }

    // A ring of radius r around (cx, cy), `thickness` wide.
    void Ring(int64_t cx, int64_t cy, int64_t r, int64_t thickness, Rgb c) {
        const int64_t outer = r + (thickness + 1) / 2, inner = std::max<int64_t>(0, r - thickness / 2);
        for (int64_t y = cy - outer; y <= cy + outer; y++)
            for (int64_t x = cx - outer; x <= cx + outer; x++) {
                const int64_t d2 = (x - cx) * (x - cx) + (y - cy) * (y - cy);
                if (d2 <= outer * outer && d2 >= inner * inner) Fill(x, y, x + 1, y + 1, c);
            }
    }

private:
    uint8_t *px_;
    int64_t w_, h_;
    size_t stride_;
};

// Where an eye's parts go, in an ew x eh half whose left edge is at x0.
struct EyeLayout {
    int64_t x0, ew, eh;
    int64_t cx() const { return x0 + ew / 2; }
    int64_t cy() const { return eh / 2; }
    int64_t m() const { return std::min(ew, eh); }
    int64_t big() const { return std::max<int64_t>(1, eh / 110); }    // the eye's name
    int64_t small() const { return std::max<int64_t>(1, big() / 2); }  // the other text
    int64_t name_y() const { return eh * 20 / 100; }
    int64_t square() const { return std::max<int64_t>(3, m() / 14); }
    int64_t squares_y() const { return eh * 75 / 100; }
    // The left edge of colour square k (0 red, 1 green, 2 blue).
    int64_t square_x(int k) const {
        const int64_t q = square(), gap = q / 2;
        return cx() - (3 * q + 2 * gap) / 2 + k * (q + gap);
    }
    int64_t ramp_x0() const { return x0 + ew * 25 / 100; }
    int64_t ramp_x1() const { return x0 + ew * 75 / 100; }
    int64_t ramp_y() const { return eh * 87 / 100; }
    int64_t ramp_h() const { return std::max<int64_t>(2, eh / 30); }
    int64_t counter_y() const { return eh * 92 / 100; }
};

inline EyeLayout Eye(int e, uint32_t w, uint32_t h) {
    const int64_t half = w / 2;
    return e == 0 ? EyeLayout{0, half, h} : EyeLayout{half, static_cast<int64_t>(w) - half, h};
}

inline void DrawEye(Canvas &cv, const EyeLayout &l, const char *name) {
    cv.Fill(l.x0, 0, l.x0 + l.ew, l.eh, kBackground);
    const int64_t line = std::max<int64_t>(1, l.m() / 600);
    for (int i = 1; i < 8; i++) {
        const int64_t gx = l.x0 + l.ew * i / 8 - line / 2, gy = l.eh * i / 8 - line / 2;
        cv.Fill(gx, 0, gx + line, l.eh, kGrid);
        cv.Fill(l.x0, gy, l.x0 + l.ew, gy + line, kGrid);
    }
    const int64_t cx = l.cx(), cy = l.cy(), arm = std::max<int64_t>(2, l.m() / 25),
                  t = std::max<int64_t>(1, l.m() / 400);
    cv.Ring(cx, cy, l.m() * 18 / 100, std::max<int64_t>(2, l.m() / 300), kWhite);
    cv.Fill(cx - arm, cy - t / 2, cx + arm + 1, cy - t / 2 + t, kWhite);
    cv.Fill(cx - t / 2, cy - arm, cx - t / 2 + t, cy + arm + 1, kWhite);
    cv.Text(cx - Canvas::TextWidth(name, l.big()) / 2, l.name_y(), l.big(), name, kWhite);
    const Rgb colors[3] = {kRed, kGreen, kBlue};
    const char *letters[3] = {"R", "G", "B"};
    const int64_t q = l.square(), s = l.small();
    for (int k = 0; k < 3; k++) {
        const int64_t sx = l.square_x(k);
        cv.Text(sx + q / 2 - Canvas::TextWidth(letters[k], s) / 2, l.squares_y() - 9 * s, s, letters[k], kWhite);
        cv.Fill(sx, l.squares_y(), sx + q, l.squares_y() + q, colors[k]);
    }
    const int64_t rx0 = l.ramp_x0(), rx1 = l.ramp_x1(), span = std::max<int64_t>(1, rx1 - rx0 - 1);
    for (int64_t x = rx0; x < rx1; x++) {
        const auto v = static_cast<uint8_t>(255 * (x - rx0) / span);
        cv.Fill(x, l.ramp_y(), x + 1, l.ramp_y() + l.ramp_h(), Rgb{v, v, v});
    }
}

// The whole picture, w x h with both eyes side by side, without the counter.
inline void Draw(uint8_t *rgba, uint32_t w, uint32_t h, size_t stride) {
    Canvas cv(rgba, w, h, stride);
    DrawEye(cv, Eye(0, w, h), "LEFT");
    DrawEye(cv, Eye(1, w, h), "RIGHT");
}

// The frame counter, in both eyes, over what was there.
inline void DrawCounter(uint8_t *rgba, uint32_t w, uint32_t h, size_t stride, uint64_t n) {
    Canvas cv(rgba, w, h, stride);
    char text[32];
    snprintf(text, sizeof text, "FRAME %llu", static_cast<unsigned long long>(n));
    for (int e = 0; e < 2; e++) {
        const EyeLayout l = Eye(e, w, h);
        const int64_t s = l.small(), box = Canvas::TextWidth("FRAME 0000000000", s);
        cv.Fill(l.cx() - box / 2 - s, l.counter_y() - s, l.cx() + box / 2 + s, l.counter_y() + 8 * s, kBackground);
        cv.Text(l.cx() - Canvas::TextWidth(text, s) / 2, l.counter_y(), s, text, kWhite);
    }
}

}  // namespace test_picture
}  // namespace s2q
