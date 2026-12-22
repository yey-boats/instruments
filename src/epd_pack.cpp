#include "epd_pack.h"

#include <string.h>

namespace epd {

Ink quantize_rgb565(uint16_t c) {
    const int r = ((c >> 11) & 0x1F) * 255 / 31;
    const int g = ((c >> 5) & 0x3F) * 255 / 63;
    const int b = (c & 0x1F) * 255 / 31;
    int mx = r > g ? r : g;
    if (b > mx) mx = b;
    int mn = r < g ? r : g;
    if (b < mn) mn = b;
    // Saturated warm colours carry meaning (alarm and port red, warning
    // amber), so they get the panel's own inks. Everything else is
    // ink-or-paper: the themes' blue hero values and green "good" values
    // print black, because yellow ink on white is too faint for text.
    // Rec.601 luma; the midpoint split snaps antialiasing greys.
    const int y = (77 * r + 150 * g + 29 * b) >> 8;
    if (mx - mn >= 96 && r == mx && r >= 128) {
        // Bright yellow (fills, highlights): green close to red, blue low.
        if (g * 100 >= r * 80 && b * 100 < g * 60 && y >= 128) return Ink::Yellow;
        // Red, crimson, orange and amber (the light themes' `warn` text,
        // e.g. sun 0xa05a00, and the night themes' 0xffb84d): red ink.
        if (b * 100 < r * 50) return Ink::Red;
    }
    return y < 128 ? Ink::Black : Ink::White;
}

void set_px(uint8_t *frame, int width, int x, int y, Ink ink) {
    uint8_t *p = frame + (size_t)y * row_bytes(width) + (x >> 2);
    const int shift = 6 - ((x & 3) << 1);
    *p = (uint8_t)((*p & ~(0x03 << shift)) | (((uint8_t)ink & 0x03) << shift));
}

Ink get_px(const uint8_t *frame, int width, int x, int y) {
    const uint8_t v = frame[(size_t)y * row_bytes(width) + (x >> 2)];
    return (Ink)((v >> (6 - ((x & 3) << 1))) & 0x03);
}

void blit_rgb565(uint8_t *frame, int width, int x, int y, const uint16_t *src, int w, int h) {
    for (int j = 0; j < h; ++j) {
        const uint16_t *row = src + (size_t)j * w;
        for (int i = 0; i < w; ++i) {
            set_px(frame, width, x + i, y + j, quantize_rgb565(row[i]));
        }
    }
}

void test_pattern(uint8_t *frame, int width, int height) {
    static const Ink bars[4] = {Ink::Black, Ink::White, Ink::Red, Ink::Yellow};
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            set_px(frame, width, x, y, bars[(x * 4) / width]);
        }
    }
}

static bool elapsed(uint32_t now, uint32_t since, uint32_t ms) {
    return (uint32_t)(now - since) >= ms;
}

bool decide(const Policy &p, const State &s, uint32_t now_ms, bool changed) {
    if (!changed) return false;
    if (s.pushed_once && !elapsed(now_ms, s.last_push_end_ms, p.min_gap_ms)) return false;
    // The boot frame is urgent (the driver raises it), so it settles like a
    // screen change. Without a first push there is no interval to wait out.
    if (!s.pushed_once && !s.urgent) return true;
    if (s.urgent) {
        if (s.written_since_urgent && elapsed(now_ms, s.last_write_ms, p.settle_ms)) return true;
        if (elapsed(now_ms, s.urgent_since_ms, p.urgent_max_ms)) return true;
        return false;
    }
    return elapsed(now_ms, s.last_push_end_ms, p.interval_ms);
}

}  // namespace epd
