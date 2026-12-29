// Host tests for the four-colour e-paper helpers (include/epd_pack.h):
// RGB565 -> ink quantization, SSD2683 2 bpp packing, and the refresh policy
// that keeps a 5 Hz UI from driving a 10-20 s full-refresh panel.

#include <unity.h>
#include <string.h>

#include "epd_pack.h"

using epd::Ink;

void setUp(void) {
}
void tearDown(void) {
}

static uint16_t rgb(int r, int g, int b) {
    return (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}

static void test_quantize_neutrals() {
    TEST_ASSERT_EQUAL(Ink::Black, epd::quantize_rgb565(rgb(0, 0, 0)));
    TEST_ASSERT_EQUAL(Ink::White, epd::quantize_rgb565(rgb(255, 255, 255)));
    TEST_ASSERT_EQUAL(Ink::Black, epd::quantize_rgb565(rgb(90, 90, 90)));     // AA edge, dark
    TEST_ASSERT_EQUAL(Ink::White, epd::quantize_rgb565(rgb(200, 200, 200)));  // AA edge, light
}

static void test_quantize_warm_colours_get_their_inks() {
    TEST_ASSERT_EQUAL(Ink::Red, epd::quantize_rgb565(rgb(255, 0, 0)));
    TEST_ASSERT_EQUAL(Ink::Red, epd::quantize_rgb565(rgb(220, 40, 40)));
    TEST_ASSERT_EQUAL(Ink::Yellow, epd::quantize_rgb565(rgb(255, 255, 0)));
    TEST_ASSERT_EQUAL(Ink::Yellow, epd::quantize_rgb565(rgb(255, 220, 0)));  // golden yellow
    // Amber warnings print in red ink: legible on white, and still colour.
    TEST_ASSERT_EQUAL(Ink::Red, epd::quantize_rgb565(rgb(255, 170, 0)));       // bright amber
    TEST_ASSERT_EQUAL(Ink::Red, epd::quantize_rgb565(rgb(0xa0, 0x5a, 0x00)));  // sun `warn`
    TEST_ASSERT_EQUAL(Ink::Red, epd::quantize_rgb565(rgb(0xff, 0xb8, 0x4d)));  // night `warn`
    TEST_ASSERT_EQUAL(Ink::Red, epd::quantize_rgb565(rgb(0xc0, 0x00, 0x00)));  // sun `alarm`
}

static void test_quantize_cool_colours_fall_to_ink_or_paper() {
    TEST_ASSERT_EQUAL(Ink::Black, epd::quantize_rgb565(rgb(0, 0, 200)));      // dark blue
    TEST_ASSERT_EQUAL(Ink::Black, epd::quantize_rgb565(rgb(0, 120, 0)));      // dark green
    TEST_ASSERT_EQUAL(Ink::White, epd::quantize_rgb565(rgb(150, 220, 255)));  // pale sky
}

static void test_pack_layout_msb_first() {
    uint8_t row[2];
    memset(row, epd::solid_byte(Ink::White), sizeof row);
    TEST_ASSERT_EQUAL_HEX8(0x55, row[0]);
    epd::set_px(row, 8, 0, 0, Ink::Black);   // bits 7..6
    epd::set_px(row, 8, 1, 0, Ink::Red);     // bits 5..4
    epd::set_px(row, 8, 3, 0, Ink::Yellow);  // bits 1..0
    TEST_ASSERT_EQUAL_HEX8(0x36, row[0]);    // 00 11 01 10
    TEST_ASSERT_EQUAL_HEX8(0x55, row[1]);
    TEST_ASSERT_EQUAL(Ink::Red, epd::get_px(row, 8, 1, 0));
    TEST_ASSERT_EQUAL(Ink::White, epd::get_px(row, 8, 2, 0));
}

static void test_frame_size_400x300() {
    TEST_ASSERT_EQUAL_UINT32(100, epd::row_bytes(400));
    TEST_ASSERT_EQUAL_UINT32(30000, epd::frame_bytes(400, 300));
}

static void test_blit_and_pattern() {
    static uint8_t f[epd::frame_bytes(8, 2)];
    memset(f, epd::solid_byte(Ink::White), sizeof f);
    const uint16_t src[2] = {rgb(0, 0, 0), rgb(255, 0, 0)};
    epd::blit_rgb565(f, 8, 6, 1, src, 2, 1);
    TEST_ASSERT_EQUAL(Ink::Black, epd::get_px(f, 8, 6, 1));
    TEST_ASSERT_EQUAL(Ink::Red, epd::get_px(f, 8, 7, 1));
    TEST_ASSERT_EQUAL(Ink::White, epd::get_px(f, 8, 5, 1));

    static uint8_t t[epd::frame_bytes(400, 2)];
    epd::test_pattern(t, 400, 2);
    TEST_ASSERT_EQUAL(Ink::Black, epd::get_px(t, 400, 0, 0));
    TEST_ASSERT_EQUAL(Ink::White, epd::get_px(t, 400, 100, 1));
    TEST_ASSERT_EQUAL(Ink::Red, epd::get_px(t, 400, 250, 0));
    TEST_ASSERT_EQUAL(Ink::Yellow, epd::get_px(t, 400, 399, 1));
}

static void test_policy_unchanged_never_pushes() {
    epd::Policy p;
    epd::State s;
    s.urgent = true;
    TEST_ASSERT_FALSE(epd::decide(p, s, 100000, false));
}

static void test_policy_boot_frame_settles() {
    epd::Policy p;
    epd::State s;
    s.urgent = true;
    s.urgent_since_ms = 1000;
    s.last_write_ms = 1200;
    s.written_since_urgent = true;
    TEST_ASSERT_FALSE(epd::decide(p, s, 1300, true));  // still drawing
    TEST_ASSERT_TRUE(epd::decide(p, s, 1700, true));   // quiet for 500 ms
}

static void test_policy_live_values_wait_for_interval() {
    epd::Policy p;  // 60 s
    epd::State s;
    s.pushed_once = true;
    s.last_push_end_ms = 10000;
    s.last_write_ms = 10000;
    TEST_ASSERT_FALSE(epd::decide(p, s, 30000, true));
    TEST_ASSERT_FALSE(epd::decide(p, s, 69999, true));
    TEST_ASSERT_TRUE(epd::decide(p, s, 70000, true));
}

static void test_policy_urgent_respects_gap_then_cap() {
    epd::Policy p;
    epd::State s;
    s.pushed_once = true;
    s.last_push_end_ms = 5000;
    s.urgent = true;
    s.urgent_since_ms = 5500;
    s.last_write_ms = 5500;
    s.written_since_urgent = true;
    TEST_ASSERT_FALSE(epd::decide(p, s, 6000, true));  // inside min_gap
    s.last_write_ms = 8200;                            // UI keeps writing at 5 Hz
    TEST_ASSERT_FALSE(epd::decide(p, s, 8300, true));
    TEST_ASSERT_TRUE(epd::decide(p, s, 8500, true));  // urgent_max (3 s) reached
}

static void test_policy_wraps_millis() {
    epd::Policy p;
    epd::State s;
    s.pushed_once = true;
    s.last_push_end_ms = 0xFFFFF000u;
    TEST_ASSERT_FALSE(epd::decide(p, s, 0x00001000u, true));  // 8 s later
    TEST_ASSERT_TRUE(epd::decide(p, s, 0xFFFFF000u + 60000u, true));
}

// Navigation requests a refresh before the new screen is drawn: an old,
// quiet frame must not go out; the new screen's first write arms the settle.
static void test_policy_urgent_waits_for_new_screen_pixels() {
    epd::Policy p;
    epd::State s;
    s.pushed_once = true;
    s.last_push_end_ms = 1000;
    s.last_write_ms = 2000;  // previous screen, long quiet
    s.urgent = true;
    s.urgent_since_ms = 50000;
    TEST_ASSERT_FALSE(epd::decide(p, s, 50500, true));  // nothing drawn yet
    s.written_since_urgent = true;
    s.last_write_ms = 50600;
    TEST_ASSERT_FALSE(epd::decide(p, s, 50800, true));  // still drawing
    TEST_ASSERT_TRUE(epd::decide(p, s, 51100, true));   // settled
    s.written_since_urgent = false;
    TEST_ASSERT_TRUE(epd::decide(p, s, 53000, true));  // cap: never stuck
}

// Sectional refresh: changed pixels -> rectangles the panel redraws alone.
static uint8_t s_fa[30000], s_fb[30000];
static void fill_white(uint8_t *f) {
    memset(f, 0x55, 30000);  // 01 01 01 01 = white
}
static void paint(uint8_t *f, int x, int y, int w, int h) {
    for (int j = y; j < y + h; ++j)
        for (int i = x; i < x + w; ++i)
            epd::set_px(f, 400, i, j, Ink::Black);
}

static void test_regions_identical_is_zero() {
    fill_white(s_fa);
    fill_white(s_fb);
    epd::Rect r[4];
    TEST_ASSERT_EQUAL_INT(0, epd::changed_regions(s_fa, s_fb, 400, 300, r, 4));
}

static void test_regions_one_tile_change() {
    fill_white(s_fa);
    fill_white(s_fb);
    paint(s_fb, 230, 40, 50, 30);  // a digit in the top-right tile
    epd::Rect r[4];
    TEST_ASSERT_EQUAL_INT(1, epd::changed_regions(s_fa, s_fb, 400, 300, r, 4));
    TEST_ASSERT_TRUE(r[0].x <= 230 && r[0].x + r[0].w >= 280);
    TEST_ASSERT_TRUE(r[0].y <= 40 && r[0].y + r[0].h >= 70);
    TEST_ASSERT_EQUAL_INT(0, r[0].x % 4);
    TEST_ASSERT_EQUAL_INT(0, r[0].w % 4);
    TEST_ASSERT_TRUE(r[0].w * r[0].h < 400 * 300 / 4);  // stays inside its quarter
}

static void test_regions_far_apart_stay_separate_near_ones_merge() {
    fill_white(s_fa);
    fill_white(s_fb);
    paint(s_fb, 20, 20, 10, 10);    // top-left
    paint(s_fb, 40, 25, 10, 10);    // close by: same region
    paint(s_fb, 350, 260, 10, 10);  // bottom-right: its own region
    epd::Rect r[4];
    TEST_ASSERT_EQUAL_INT(2, epd::changed_regions(s_fa, s_fb, 400, 300, r, 4));
}

static void test_regions_too_many_asks_for_full() {
    fill_white(s_fa);
    fill_white(s_fb);
    for (int i = 0; i < 6; ++i)
        paint(s_fb, 10 + i * 64, 10 + (i % 2) * 200, 4, 4);
    epd::Rect r[4];
    TEST_ASSERT_EQUAL_INT(5, epd::changed_regions(s_fa, s_fb, 400, 300, r, 4));
}

// Black-and-white panel rows (vendor EPD_Display / EPD_DisplayPart format).
static void test_bw_bytes() {
    // pixels left->right: black, white, red, yellow
    const uint8_t mixed = 0x00 << 6 | 0x01 << 4 | 0x03 << 2 | 0x02;
    TEST_ASSERT_EQUAL_HEX8(0x10, epd::bw_full_byte(mixed));  // only the white pixel
    TEST_ASSERT_EQUAL_HEX8(0x55, epd::bw_full_byte(0x55));   // all white
    TEST_ASSERT_EQUAL_HEX8(0x00, epd::bw_full_byte(0xFF));   // all red -> black
    // old all white, new all black: every pair = 10 (was white, now black)
    TEST_ASSERT_EQUAL_HEX8(0xAA, epd::bw_diff_byte(0x55, 0x00));
    // unchanged white stays 11, unchanged black stays 00
    TEST_ASSERT_EQUAL_HEX8(0xFF, epd::bw_diff_byte(0x55, 0x55));
    TEST_ASSERT_EQUAL_HEX8(0x00, epd::bw_diff_byte(0x00, 0x00));
}

int main(int, char **) {
    UNITY_BEGIN();
    RUN_TEST(test_quantize_neutrals);
    RUN_TEST(test_quantize_warm_colours_get_their_inks);
    RUN_TEST(test_quantize_cool_colours_fall_to_ink_or_paper);
    RUN_TEST(test_pack_layout_msb_first);
    RUN_TEST(test_frame_size_400x300);
    RUN_TEST(test_blit_and_pattern);
    RUN_TEST(test_policy_unchanged_never_pushes);
    RUN_TEST(test_policy_boot_frame_settles);
    RUN_TEST(test_policy_live_values_wait_for_interval);
    RUN_TEST(test_policy_urgent_respects_gap_then_cap);
    RUN_TEST(test_policy_wraps_millis);
    RUN_TEST(test_policy_urgent_waits_for_new_screen_pixels);
    RUN_TEST(test_regions_identical_is_zero);
    RUN_TEST(test_bw_bytes);
    RUN_TEST(test_regions_one_tile_change);
    RUN_TEST(test_regions_far_apart_stay_separate_near_ones_merge);
    RUN_TEST(test_regions_too_many_asks_for_full);
    return UNITY_END();
}
