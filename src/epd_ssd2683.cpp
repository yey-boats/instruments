// SSD2683 four-colour e-paper driver (ZECTRIX NOTE4C, instruments#95).
// Command sequence ported from the MIT reference firmware
// (LazyYoun/youn-ink-fourcolor-firmware, branch 2bp,
// main/boards/zectrix-s3-epaper-4.2/custom_lcd_display.cc): reset, E9 01,
// DTM1 (0x10) with the 2 bpp frame, power on (0x04), refresh (0x12 00),
// power off (0x02 00), deep sleep (0x07 A5), then panel power cut.

#if defined(BOARD_ID_ZECTRIX_NOTE4C)

#include "epd_ssd2683.h"

#include <driver/gpio.h>

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <string.h>

#include "board_pins.h"

namespace {
constexpr uint32_t kSpiHz = 20 * 1000 * 1000;
constexpr uint32_t kBusyTimeoutMs = 60000;
constexpr uint32_t kTickMs = 100;
}  // namespace

Yey_SSD2683::Yey_SSD2683(int16_t w, int16_t h) : Arduino_GFX(w, h) {
}

bool Yey_SSD2683::begin(int32_t) {
    const size_t n = epd::frame_bytes(WIDTH, HEIGHT);
    frame_ = (uint8_t *)heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
    shown_ = (uint8_t *)heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
    tx_ = (uint8_t *)heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
    mtx_ = xSemaphoreCreateMutex();
    if (!frame_ || !shown_ || !tx_ || !mtx_) return false;
    memset(frame_, epd::solid_byte(epd::Ink::White), n);
    // Unknown panel content at boot: force the first frame out.
    memset(shown_, 0xA5, n);

    pinMode(EPD_PWR, OUTPUT);
    digitalWrite(EPD_PWR, LOW);
    pinMode(EPD_RST, OUTPUT);
    digitalWrite(EPD_RST, HIGH);
    pinMode(EPD_DC, OUTPUT);
    pinMode(EPD_CS, OUTPUT);
    digitalWrite(EPD_CS, HIGH);
    pinMode(EPD_BUSY, INPUT_PULLUP);

    spi_bus_config_t bus = {};
    bus.mosi_io_num = EPD_MOSI;
    bus.miso_io_num = -1;
    bus.sclk_io_num = EPD_SCK;
    bus.quadwp_io_num = -1;
    bus.quadhd_io_num = -1;
    bus.max_transfer_sz = (int)epd::row_bytes(WIDTH);
    if (spi_bus_initialize(EPD_SPI_HOST, &bus, SPI_DMA_CH_AUTO) != ESP_OK) return false;
    spi_device_interface_config_t dev = {};
    dev.clock_speed_hz = kSpiHz;
    dev.mode = 0;
    dev.spics_io_num = -1;  // CS is driven by hand around command + data runs
    dev.queue_size = 1;
    if (spi_bus_add_device(EPD_SPI_HOST, &dev, &spi_) != ESP_OK) return false;
#if defined(YEYBOATS_EPD_BW)
    // Reads (the panel temperature) come back on the data line: 3-wire,
    // half duplex, slower.
    spi_device_interface_config_t rd = dev;
    rd.clock_speed_hz = 1000000;
    rd.flags = SPI_DEVICE_3WIRE | SPI_DEVICE_HALFDUPLEX;
    if (spi_bus_add_device(EPD_SPI_HOST, &rd, &spi_rd_) != ESP_OK) return false;
#endif

    state_.urgent = true;  // boot frame settles like a screen change
    state_.urgent_since_ms = millis();
    // Core 0, low priority: the refresh is mostly waiting on BUSY.
    xTaskCreatePinnedToCore(task_entry, "epd", 4096, this, 1, &task_, 0);
    return task_ != nullptr;
}

void Yey_SSD2683::writePixelPreclipped(int16_t x, int16_t y, uint16_t color) {
    epd::set_px(frame_, WIDTH, x, y, epd::quantize_rgb565(color));
    state_.last_write_ms = millis();
    state_.written_since_urgent = true;
}

void Yey_SSD2683::writeFillRectPreclipped(int16_t x, int16_t y, int16_t w, int16_t h,
                                          uint16_t color) {
    const epd::Ink ink = epd::quantize_rgb565(color);
    xSemaphoreTake(mtx_, portMAX_DELAY);
    for (int j = 0; j < h; ++j)
        for (int i = 0; i < w; ++i)
            epd::set_px(frame_, WIDTH, x + i, y + j, ink);
    state_.last_write_ms = millis();
    state_.written_since_urgent = true;
    xSemaphoreGive(mtx_);
}

void Yey_SSD2683::draw16bitRGBBitmap(int16_t x, int16_t y, uint16_t *bitmap, int16_t w, int16_t h) {
    // LVGL hands clipped tiles; clip anyway so a stray area cannot scribble.
    if (x < 0 || y < 0 || x + w > WIDTH || y + h > HEIGHT) {
        for (int j = 0; j < h; ++j)
            for (int i = 0; i < w; ++i) {
                const int px = x + i, py = y + j;
                if (px >= 0 && py >= 0 && px < WIDTH && py < HEIGHT)
                    epd::set_px(frame_, WIDTH, px, py,
                                epd::quantize_rgb565(bitmap[(size_t)j * w + i]));
            }
        state_.last_write_ms = millis();
        state_.written_since_urgent = true;
        return;
    }
    xSemaphoreTake(mtx_, portMAX_DELAY);
    epd::blit_rgb565(frame_, WIDTH, x, y, bitmap, w, h);
    state_.last_write_ms = millis();
    state_.written_since_urgent = true;
    xSemaphoreGive(mtx_);
}

void Yey_SSD2683::request_urgent() {
    xSemaphoreTake(mtx_, portMAX_DELAY);
    test_hold_ = false;
    if (!state_.urgent) {
        state_.urgent = true;
        state_.urgent_since_ms = millis();
    }
    state_.written_since_urgent = false;  // wait for the new screen's pixels
    xSemaphoreGive(mtx_);
}

void Yey_SSD2683::show_test_pattern() {
    xSemaphoreTake(mtx_, portMAX_DELAY);
    test_hold_ = true;
    epd::test_pattern(tx_, WIDTH, HEIGHT);
    xSemaphoreGive(mtx_);
    xTaskNotifyGive(task_);
}

void Yey_SSD2683::set_interval_s(uint32_t s) {
    if (s < 15) s = 15;  // below one refresh cycle the panel just flashes
    policy_.interval_ms = s * 1000;
}

void Yey_SSD2683::task_entry(void *arg) {
    static_cast<Yey_SSD2683 *>(arg)->task_loop();
}

void Yey_SSD2683::task_loop() {
    const size_t n = epd::frame_bytes(WIDTH, HEIGHT);
    for (;;) {
        const bool notified = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(kTickMs)) > 0;
        if (notified && test_hold_) {
            push(tx_);  // tx_ already holds the pattern
            memset(shown_, 0xA5, n);
            continue;
        }
        if (test_hold_) continue;

        xSemaphoreTake(mtx_, portMAX_DELAY);
        const bool changed = memcmp(frame_, shown_, n) != 0;
        const uint32_t now = millis();
        const bool go = epd::decide(policy_, state_, now, changed);
        if (!changed && state_.urgent) state_.urgent = false;  // nothing to show
        // A screen change redraws everything anyway; so does the first push.
        const bool full = state_.urgent || !state_.pushed_once || !sections_;
        if (go) {
            memcpy(tx_, frame_, n);
            state_.urgent = false;
        }
        xSemaphoreGive(mtx_);
        if (!go) continue;

#if defined(YEYBOATS_EPD_BW)
        // 1-bit panel: value updates use the quick old->new refresh over the
        // whole frame (nothing flashes); screen changes, the first push and
        // every kBwFullEvery-th update run the full waveform to clear ghosts.
        {
            const bool quick = !full && sections_ && bw_quick_ < kBwFullEvery;
            push_bw(tx_, shown_, quick);
            bw_quick_ = quick ? bw_quick_ + 1 : 0;
            memcpy(shown_, tx_, n);
            xSemaphoreTake(mtx_, portMAX_DELAY);
            state_.pushed_once = true;
            state_.last_push_end_ms = millis();
            xSemaphoreGive(mtx_);
            continue;
        }
#endif
        // Value update: redraw only what changed, one rectangle at a time;
        // the rest of the panel stays still. Most of the screen changed (or
        // too many scattered regions): one full refresh is quicker.
        static epd::Rect regs[kMaxRegions];
        int nr = full ? kMaxRegions + 1
                      : epd::changed_regions(shown_, tx_, WIDTH, HEIGHT, regs, kMaxRegions);
        if (nr > kMaxSections && nr <= kMaxRegions) {
            epd::Rect u = regs[0];  // one window around every changed region
            for (int i = 1; i < nr; ++i) {
                const int x2 =
                    u.x + u.w > regs[i].x + regs[i].w ? u.x + u.w : regs[i].x + regs[i].w;
                const int y2 =
                    u.y + u.h > regs[i].y + regs[i].h ? u.y + u.h : regs[i].y + regs[i].h;
                u.x = u.x < regs[i].x ? u.x : regs[i].x;
                u.y = u.y < regs[i].y ? u.y : regs[i].y;
                u.w = x2 - u.x;
                u.h = y2 - u.y;
            }
            regs[0] = u;
            nr = 1;
        }
        int area = 0;
        for (int i = 0; i < nr && i <= kMaxSections; ++i)
            area += regs[i].w * regs[i].h;
        if (nr > kMaxSections || area * 100 > WIDTH * HEIGHT * kFullAreaPct) {
            push(tx_);
            memcpy(shown_, tx_, n);
        } else {
            const size_t rb = epd::row_bytes(WIDTH);
            for (int i = 0; i < nr; ++i) {
                const epd::Rect &r = regs[i];
                push_window(tx_, r.x, r.y, r.w, r.h);
                for (int y = r.y; y < r.y + r.h; ++y)
                    memcpy(shown_ + (size_t)y * rb + r.x / 4, tx_ + (size_t)y * rb + r.x / 4,
                           (size_t)r.w / 4);
                xSemaphoreTake(mtx_, portMAX_DELAY);
                const bool nav = state_.urgent;  // a screen change came in: stop here
                xSemaphoreGive(mtx_);
                if (nav) break;
            }
        }
        xSemaphoreTake(mtx_, portMAX_DELAY);
        state_.pushed_once = true;
        state_.last_push_end_ms = millis();
        xSemaphoreGive(mtx_);
    }
}

void Yey_SSD2683::cmd(uint8_t c) {
    digitalWrite(EPD_DC, LOW);
    digitalWrite(EPD_CS, LOW);
    data_buf(&c, 1);
    digitalWrite(EPD_CS, HIGH);
}

void Yey_SSD2683::data(uint8_t d) {
    digitalWrite(EPD_DC, HIGH);
    digitalWrite(EPD_CS, LOW);
    data_buf(&d, 1);
    digitalWrite(EPD_CS, HIGH);
}

#if defined(YEYBOATS_EPD_BW)
uint8_t Yey_SSD2683::read_byte() {
    uint8_t rx = 0;
    spi_transaction_t t = {};
    t.length = 0;
    t.rxlength = 8;
    t.rx_buffer = &rx;
    digitalWrite(EPD_DC, HIGH);
    digitalWrite(EPD_CS, LOW);
    spi_device_polling_transmit(spi_rd_, &t);
    digitalWrite(EPD_CS, HIGH);
    return rx;
}

// Vendor EPD_Display (1-bit panel): read the panel temperature and load the
// matching waveform before a full refresh. Without it the panel runs no
// waveform and the image does not change.
void Yey_SSD2683::load_bw_waveform() {
    cmd(0x40);
    wait_busy(kBusyTimeoutMs);
    const uint8_t t = read_byte();
    const uint8_t v = t <= 5     ? 232
                      : t <= 10  ? 235
                      : t <= 20  ? 238
                      : t <= 30  ? 241
                      : t <= 127 ? 244
                                 : 232;
    cmd(0xE0);
    data(0x02);
    cmd(0xE6);
    data(v);
    cmd(0xA5);
    wait_busy(kBusyTimeoutMs);
    vTaskDelay(pdMS_TO_TICKS(10));
    temp_c_ = t;
}
#endif

void Yey_SSD2683::data_buf(const uint8_t *buf, size_t len) {
    spi_transaction_t t = {};
    t.length = len * 8;
    t.tx_buffer = buf;
    spi_device_polling_transmit(spi_, &t);
}

void Yey_SSD2683::wait_busy(uint32_t timeout_ms) {
    const uint32_t t0 = millis();
    while (digitalRead(EPD_BUSY) == LOW) {
        if (millis() - t0 > timeout_ms) {
            printf("[epd] BUSY timeout after %lu ms\n", (unsigned long)timeout_ms);
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

void Yey_SSD2683::panel_init() {
    // The vendor firmware latches this pin with a pad hold, which can outlive
    // a reset: release it, or the panel's drive supply stays off while the
    // controller still answers.
    gpio_hold_dis((gpio_num_t)EPD_PWR);
    digitalWrite(EPD_PWR, HIGH);
    vTaskDelay(pdMS_TO_TICKS(10));
    digitalWrite(EPD_RST, LOW);
    vTaskDelay(pdMS_TO_TICKS(20));
    digitalWrite(EPD_RST, HIGH);
    vTaskDelay(pdMS_TO_TICKS(10));
    wait_busy(kBusyTimeoutMs);
#if defined(YEYBOATS_EPD_BW)
    cmd(0x00);  // PSR, vendor "ssd2683 init for otp" (1-bit panel)
    data(0x2F);
    data(0x2E);
#endif
    cmd(0xE9);  // vendor init (four-colour: the only command it sends)
    data(0x01);
#if defined(YEYBOATS_EPD_BW)
    wait_busy(kBusyTimeoutMs);
#endif
}

// Panel on, refresh, panel off (vendor EPD_TurnOnDisplay). The 1-bit panel
// skips deep sleep, as the vendor does.
void Yey_SSD2683::turn_on_display() {
    cmd(0x04);  // power on
    wait_busy(kBusyTimeoutMs);
    vTaskDelay(pdMS_TO_TICKS(10));
    cmd(0x12);  // display refresh
    data(0x00);
    const uint32_t t_ref = millis();
    vTaskDelay(pdMS_TO_TICKS(10));
    wait_busy(kBusyTimeoutMs);
    waveform_ms_ = millis() - t_ref;
    cmd(0x02);  // power off
    data(0x00);
    wait_busy(kBusyTimeoutMs);
#if !defined(YEYBOATS_EPD_BW)
    vTaskDelay(pdMS_TO_TICKS(20));
    cmd(0x07);  // deep sleep
    data(0xA5);
#endif
    digitalWrite(EPD_PWR, LOW);
}

#if defined(YEYBOATS_EPD_BW)
// Whole frame, one of two ways: full (white mask, the panel's full
// waveform) or quick (old/new pairs: only changed pixels are driven, no
// flash).
void Yey_SSD2683::push_bw(const uint8_t *frame, const uint8_t *old, bool quick) {
    refreshing_ = true;
    const uint32_t t0 = millis();
    panel_init();
    if (!quick) load_bw_waveform();
    cmd(0x10);
    if (quick) wait_busy(kBusyTimeoutMs);  // vendor: only the partial path waits here
    static DRAM_ATTR uint8_t row[epd::row_bytes(LCD_W)];
    const size_t rb = epd::row_bytes(WIDTH);
    digitalWrite(EPD_DC, HIGH);
    digitalWrite(EPD_CS, LOW);
    for (int y = 0; y < HEIGHT; ++y) {
        const uint8_t *n = frame + (size_t)y * rb;
        const uint8_t *o = old + (size_t)y * rb;
        for (size_t i = 0; i < rb; ++i)
            row[i] = quick ? epd::bw_diff_byte(o[i], n[i]) : epd::bw_full_byte(n[i]);
        data_buf(row, rb);
    }
    digitalWrite(EPD_CS, HIGH);
    turn_on_display();
    last_refresh_ms_ = millis() - t0;
    pushes_++;
    if (quick) partials_++;
    refreshing_ = false;
    printf("[epd] bw %s refresh took %lu ms (panel %u C)\n", quick ? "quick" : "full",
           (unsigned long)last_refresh_ms_, (unsigned)temp_c_);
}
#endif

void Yey_SSD2683::push(const uint8_t *frame) {
#if defined(YEYBOATS_EPD_BW)
    push_bw(frame, frame, false);
    return;
#endif
    refreshing_ = true;
    const uint32_t t0 = millis();
    panel_init();
    cmd(0x10);  // DTM1: the whole 2 bpp frame
    wait_busy(kBusyTimeoutMs);
    // SPI DMA cannot read PSRAM on this core build; bounce each row through
    // a small internal buffer.
    static DRAM_ATTR uint8_t row[epd::row_bytes(LCD_W)];
    const size_t rb = epd::row_bytes(WIDTH);
    digitalWrite(EPD_DC, HIGH);
    digitalWrite(EPD_CS, LOW);
    for (int y = 0; y < HEIGHT; ++y) {
        memcpy(row, frame + (size_t)y * rb, rb);
        data_buf(row, rb);
    }
    digitalWrite(EPD_CS, HIGH);
    turn_on_display();
    last_refresh_ms_ = millis() - t0;
    pushes_++;
    refreshing_ = false;
    printf("[epd] refresh #%lu took %lu ms\n", (unsigned long)pushes_,
           (unsigned long)last_refresh_ms_);
}

// Partial window, as the GDEY0420F51 (HX8717) driver in GxEPD2 does it:
// 0x83 PTL (x start/end, y start/end, partial flag), DTM1 with only the
// window's bytes, refresh. Outside the window the panel is not driven:
// camera-checked on the NOTE4C, the rest of the panel stays still while
// the window runs the full four-colour waveform (~16 s).
void Yey_SSD2683::push_window(const uint8_t *frame, int x, int y, int w, int h) {
    refreshing_ = true;
    const uint32_t t0 = millis();
    panel_init();
    auto ptl = [&]() {
        cmd(0x83);
        data((uint8_t)(x >> 8));
        data((uint8_t)x);
        data((uint8_t)((x + w - 1) >> 8));
        data((uint8_t)(x + w - 1));
        data((uint8_t)(y >> 8));
        data((uint8_t)y);
        data((uint8_t)((y + h - 1) >> 8));
        data((uint8_t)(y + h - 1));
        data(0x01);
    };
    ptl();
    cmd(0x10);
    wait_busy(kBusyTimeoutMs);
    static DRAM_ATTR uint8_t row[epd::row_bytes(LCD_W)];
    const size_t rb = epd::row_bytes(WIDTH);
    const size_t wb = (size_t)w / 4;
    digitalWrite(EPD_DC, HIGH);
    digitalWrite(EPD_CS, LOW);
    for (int j = y; j < y + h; ++j) {
        memcpy(row, frame + (size_t)j * rb + x / 4, wb);
        data_buf(row, wb);
    }
    digitalWrite(EPD_CS, HIGH);
    ptl();
    turn_on_display();
    last_refresh_ms_ = millis() - t0;
    pushes_++;
    partials_++;
    refreshing_ = false;
    printf("[epd] partial %dx%d@%d,%d took %lu ms\n", w, h, x, y, (unsigned long)last_refresh_ms_);
}

#endif  // BOARD_ID_ZECTRIX_NOTE4C
