#pragma once

// Pure e-paper helpers for the four-colour (B/W/Y/R) SSD2683 panel on the
// ZECTRIX NOTE4C (instruments#95). No Arduino, no LVGL: host-tested in
// test/test_epd_pack.
//
//  - quantize: LVGL renders RGB565 as on every other board; each pixel is
//    mapped to one of the four inks (antialiasing greys snap to black or
//    white, saturated reds to red, ambers/yellows to yellow).
//  - pack: 2 bpp, 4 px per byte, MSB first, row-major. Codes follow the
//    vendor driver: 00 black, 01 white, 10 yellow, 11 red. A 400x300 frame
//    is 30 000 bytes.
//  - refresh policy: a four-colour full refresh takes 10-20 s and the panel
//    has no partial mode (21.6 s measured on the NOTE4C), so the live UI
//    (5 Hz) cannot drive it directly.
//    decide() turns "content changed" into at most one refresh per glance
//    interval, plus an early refresh when the user navigates (urgent).

#include <stddef.h>
#include <stdint.h>

namespace epd {

enum class Ink : uint8_t { Black = 0, White = 1, Yellow = 2, Red = 3 };

Ink quantize_rgb565(uint16_t c);

constexpr size_t row_bytes(int width) {
    return (size_t)(width + 3) / 4;
}
constexpr size_t frame_bytes(int width, int height) {
    return row_bytes(width) * (size_t)height;
}

// Byte with all four pixels set to `ink` (fills/clears).
inline uint8_t solid_byte(Ink ink) {
    uint8_t v = (uint8_t)ink & 0x03;
    return (uint8_t)((v << 6) | (v << 4) | (v << 2) | v);
}

void set_px(uint8_t *frame, int width, int x, int y, Ink ink);
Ink get_px(const uint8_t *frame, int width, int x, int y);

// Quantize a w*h RGB565 block (row stride w) into `frame` at (x, y). The
// caller clips to the frame.
void blit_rgb565(uint8_t *frame, int width, int x, int y, const uint16_t *src, int w, int h);

// Four vertical bars black/white/red/yellow (bring-up colour check).
void test_pattern(uint8_t *frame, int width, int height);

struct Policy {
    uint32_t interval_ms = 60000;   // glance period for live-value changes
    uint32_t settle_ms = 400;       // urgent: wait this long after the last pixel write
    uint32_t urgent_max_ms = 3000;  // urgent: push anyway after this long
    uint32_t min_gap_ms = 2000;     // quiet time after a refresh before the next
};

struct State {
    bool pushed_once = false;
    uint32_t last_push_end_ms = 0;
    bool urgent = false;
    uint32_t urgent_since_ms = 0;
    uint32_t last_write_ms = 0;
    // Set by any pixel write after the urgent request. A screen change is
    // requested before LVGL draws the new screen, so "quiet since the last
    // write" alone would push the previous screen.
    bool written_since_urgent = false;
};

// true = start a refresh now. `changed` = frame differs from what the panel
// shows. Wrap-safe on the 32-bit millis() counter.
bool decide(const Policy &p, const State &s, uint32_t now_ms, bool changed);

// Black-and-white NOTE4C panel (same SSD2683, 1-bit OTP). It takes the same
// 2 bpp rows, but only white (01) stays white; every other ink prints
// black. Its quick partial refresh takes, per pixel, (old white, new white)
// in the two bits, and drives only the pixels that change.
// bw_full_byte: 2 bpp ink byte -> 01 per white pixel, 00 otherwise.
// bw_diff_byte: old + new ink bytes -> (old_white << 1 | new_white) per pixel.
uint8_t bw_full_byte(uint8_t ink4);
uint8_t bw_diff_byte(uint8_t old4, uint8_t new4);

// Sectional refresh. The panel's partial window (command 0x83) redraws one
// rectangle with the full four-colour waveform and leaves the rest still,
// so a value update flashes only the tiles that changed.
struct Rect {
    int x, y, w, h;
};
constexpr int kBlockPx = 16;  // diff granularity; a multiple of 4 (one byte = 4 px)
// Rectangles covering every pixel that differs between frames `a` and `b`
// (2 bpp, `width` x `height`). Changed 16 px blocks closer than two blocks
// join one region; overlapping regions merge. x and w are multiples of 4.
// Returns the region count (0 = identical); when more than `max_out`
// regions are needed it returns max_out + 1 and the caller refreshes the
// whole panel.
int changed_regions(const uint8_t *a, const uint8_t *b, int width, int height, Rect *out,
                    int max_out);

}  // namespace epd
