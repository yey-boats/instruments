// SSD2683 four-colour e-paper driver (ZECTRIX NOTE4C, instruments#95).
// Command sequence ported from the MIT reference firmware
// (LazyYoun/youn-ink-fourcolor-firmware, branch 2bp,
// main/boards/zectrix-s3-epaper-4.2/custom_lcd_display.cc): reset, E9 01,
// DTM1 (0x10) with the 2 bpp frame, power on (0x04), refresh (0x12 00),
// power off (0x02 00), deep sleep (0x07 A5), then panel power cut.

#if defined(BOARD_ID_ZECTRIX_NOTE4C)

#include "epd_ssd2683.h"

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
        if (go) {
            memcpy(tx_, frame_, n);
            state_.urgent = false;
        }
        xSemaphoreGive(mtx_);
        if (!go) continue;

        push(tx_);
        memcpy(shown_, tx_, n);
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
    digitalWrite(EPD_PWR, HIGH);
    vTaskDelay(pdMS_TO_TICKS(10));
    digitalWrite(EPD_RST, LOW);
    vTaskDelay(pdMS_TO_TICKS(20));
    digitalWrite(EPD_RST, HIGH);
    vTaskDelay(pdMS_TO_TICKS(10));
    wait_busy(kBusyTimeoutMs);
    cmd(0xE9);  // four-colour mode (vendor init)
    data(0x01);
}

void Yey_SSD2683::push(const uint8_t *frame) {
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
    cmd(0x04);  // power on
    wait_busy(kBusyTimeoutMs);
    vTaskDelay(pdMS_TO_TICKS(10));
    cmd(0x12);  // display refresh
    data(0x00);
    vTaskDelay(pdMS_TO_TICKS(10));
    wait_busy(kBusyTimeoutMs);
    cmd(0x02);  // power off
    data(0x00);
    wait_busy(kBusyTimeoutMs);
    vTaskDelay(pdMS_TO_TICKS(20));
    cmd(0x07);  // deep sleep
    data(0xA5);
    digitalWrite(EPD_PWR, LOW);
    last_refresh_ms_ = millis() - t0;
    pushes_++;
    refreshing_ = false;
    printf("[epd] refresh #%lu took %lu ms\n", (unsigned long)pushes_,
           (unsigned long)last_refresh_ms_);
}

#endif  // BOARD_ID_ZECTRIX_NOTE4C
