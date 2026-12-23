#include "epd_pack.h"

#include <string.h>

namespace epd {

constexpr int kInkLuma = 160;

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
    // Antialiasing edges up to light grey go to ink: strokes come out a
    // little bolder, which reads better on the reflective panel.
    return y < kInkLuma ? Ink::Black : Ink::White;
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

uint8_t bw_full_byte(uint8_t ink4) {
    uint8_t out = 0;
    for (int s = 0; s < 8; s += 2)
        if (((ink4 >> s) & 0x03) == (uint8_t)Ink::White) out |= (uint8_t)(0x01 << s);
    return out;
}

uint8_t bw_diff_byte(uint8_t old4, uint8_t new4) {
    return (uint8_t)((bw_full_byte(old4) << 1) | bw_full_byte(new4));
}

namespace {
constexpr int kMaxGrid = 64;  // up to 1024 x 1024 px at 16 px blocks

bool overlaps_or_touches(const Rect &p, const Rect &q, int gap) {
    return p.x <= q.x + q.w + gap && q.x <= p.x + p.w + gap && p.y <= q.y + q.h + gap &&
           q.y <= p.y + p.h + gap;
}
}  // namespace

int changed_regions(const uint8_t *a, const uint8_t *b, int width, int height, Rect *out,
                    int max_out) {
    const int gw = (width + kBlockPx - 1) / kBlockPx;
    const int gh = (height + kBlockPx - 1) / kBlockPx;
    if (gw > kMaxGrid || gh > kMaxGrid || max_out <= 0) return max_out + 1;
    const size_t rb = row_bytes(width);
    const int block_bytes = kBlockPx / 4;
    // Mark changed blocks, then grow each into a region by merging blocks
    // and regions that touch within one block of gap.
    Rect regs[kMaxGrid * 2];
    int n = 0;
    const int cap = (int)(sizeof regs / sizeof regs[0]);
    for (int by = 0; by < gh; ++by) {
        for (int bx = 0; bx < gw; ++bx) {
            bool diff = false;
            const int y1 = by * kBlockPx;
            const int y2 = y1 + kBlockPx < height ? y1 + kBlockPx : height;
            const size_t off = (size_t)bx * block_bytes;
            size_t len = (size_t)block_bytes;
            if (off + len > rb) len = rb - off;
            for (int y = y1; y < y2 && !diff; ++y)
                diff = memcmp(a + (size_t)y * rb + off, b + (size_t)y * rb + off, len) != 0;
            if (!diff) continue;
            Rect blk{bx * kBlockPx, y1, kBlockPx, kBlockPx};
            bool merged = false;
            for (int i = 0; i < n && !merged; ++i) {
                if (overlaps_or_touches(regs[i], blk, kBlockPx)) {
                    const int x2 = regs[i].x + regs[i].w > blk.x + blk.w ? regs[i].x + regs[i].w
                                                                         : blk.x + blk.w;
                    const int yy2 = regs[i].y + regs[i].h > blk.y + blk.h ? regs[i].y + regs[i].h
                                                                          : blk.y + blk.h;
                    regs[i].x = regs[i].x < blk.x ? regs[i].x : blk.x;
                    regs[i].y = regs[i].y < blk.y ? regs[i].y : blk.y;
                    regs[i].w = x2 - regs[i].x;
                    regs[i].h = yy2 - regs[i].y;
                    merged = true;
                }
            }
            if (!merged) {
                if (n == cap) return max_out + 1;
                regs[n++] = blk;
            }
        }
    }
    // Growing a region can make it reach another one: merge until stable.
    for (bool again = true; again;) {
        again = false;
        for (int i = 0; i < n && !again; ++i) {
            for (int j = i + 1; j < n; ++j) {
                if (!overlaps_or_touches(regs[i], regs[j], kBlockPx)) continue;
                const int x1 = regs[i].x < regs[j].x ? regs[i].x : regs[j].x;
                const int y1 = regs[i].y < regs[j].y ? regs[i].y : regs[j].y;
                const int x2 = regs[i].x + regs[i].w > regs[j].x + regs[j].w
                                   ? regs[i].x + regs[i].w
                                   : regs[j].x + regs[j].w;
                const int y2 = regs[i].y + regs[i].h > regs[j].y + regs[j].h
                                   ? regs[i].y + regs[i].h
                                   : regs[j].y + regs[j].h;
                regs[i] = Rect{x1, y1, x2 - x1, y2 - y1};
                regs[j] = regs[--n];
                again = true;
                break;
            }
        }
    }
    if (n > max_out) return max_out + 1;
    for (int i = 0; i < n; ++i) {
        Rect r = regs[i];
        if (r.x + r.w > width) r.w = width - r.x;
        if (r.y + r.h > height) r.h = height - r.y;
        out[i] = r;
    }
    return n;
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
