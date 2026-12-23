#pragma once

// SSD2683 four-colour e-paper as an Arduino_GFX target (ZECTRIX NOTE4C,
// instruments#95). LVGL flushes RGB565 tiles into draw16bitRGBBitmap as on
// every other board; this class quantizes them into a 2 bpp PSRAM frame
// (epd_pack.h) and a core-0 task pushes that frame to the panel when the
// refresh policy says so. The panel needs 10-20 s per full refresh, so the
// UI never waits on it.

#if defined(BOARD_ID_ZECTRIX_NOTE4C)

#include <Arduino_GFX_Library.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <driver/spi_master.h>

#include "epd_pack.h"

class Yey_SSD2683 : public Arduino_GFX {
  public:
    Yey_SSD2683(int16_t w, int16_t h);

    bool begin(int32_t speed = GFX_NOT_DEFINED) override;
    void writePixelPreclipped(int16_t x, int16_t y, uint16_t color) override;
    void writeFillRectPreclipped(int16_t x, int16_t y, int16_t w, int16_t h,
                                 uint16_t color) override;
    void draw16bitRGBBitmap(int16_t x, int16_t y, uint16_t *bitmap, int16_t w, int16_t h) override;

    // Refresh soon (screen change, button): settles, then pushes ahead of
    // the glance interval.
    void request_urgent();
    // Show the four-bar colour check (black, white, red, yellow) until the
    // next urgent request.
    void show_test_pattern();
    // Sectional refresh (default on): a value update redraws only the
    // regions that changed; a screen change still redraws the whole panel.
    void set_sections(bool on) { sections_ = on; }
    bool sections() const { return sections_; }

    void set_interval_s(uint32_t s);
    uint32_t interval_s() const { return policy_.interval_ms / 1000; }
    uint32_t pushes() const { return pushes_; }
    uint32_t last_refresh_ms() const { return last_refresh_ms_; }
    bool busy() const { return refreshing_; }

  private:
    // Each region costs a full ~16 s waveform, so at most two run one after
    // the other; more become one window around them all.
    static constexpr int kMaxSections = 2;
    static constexpr int kMaxRegions = 16;
    static constexpr int kFullAreaPct = 60;  // above this, one full refresh
    static void task_entry(void *arg);
    void task_loop();
    void push(const uint8_t *frame);
    void push_window(const uint8_t *frame, int x, int y, int w, int h);
    void turn_on_display();
    uint32_t waveform_ms_ = 0;
#if defined(YEYBOATS_EPD_BW)
    void push_bw(const uint8_t *frame, const uint8_t *old, bool quick);
    static constexpr int kBwFullEvery = 10;  // vendor: a full refresh after 10 partials
    int bw_quick_ = 0;
    uint8_t read_byte();
    void load_bw_waveform();
    spi_device_handle_t spi_rd_ = nullptr;
    uint8_t temp_c_ = 0;
#endif
    void panel_init();
    void wait_busy(uint32_t timeout_ms);
    void cmd(uint8_t c);
    void data(uint8_t d);
    void data_buf(const uint8_t *buf, size_t len);

    epd::Policy policy_;
    epd::State state_;
    uint8_t *frame_ = nullptr;  // live, written by the UI task
    uint8_t *shown_ = nullptr;  // what the panel shows
    uint8_t *tx_ = nullptr;     // snapshot being sent
    SemaphoreHandle_t mtx_ = nullptr;
    TaskHandle_t task_ = nullptr;
    spi_device_handle_t spi_ = nullptr;
    volatile bool refreshing_ = false;
    volatile bool test_hold_ = false;
    volatile bool sections_ = true;
    uint32_t partials_ = 0;

  public:
    uint32_t partials() const { return partials_; }
    uint32_t waveform_ms() const { return waveform_ms_; }  // BUSY time of the last 0x12
    // Panel temperature read before the last full refresh (1-bit panel), else -1.
#if defined(YEYBOATS_EPD_BW)
    int panel_temp() const { return temp_c_; }
#else
    int panel_temp() const { return -1; }
#endif
    uint32_t pushes_ = 0;
    uint32_t last_refresh_ms_ = 0;
};

#endif  // BOARD_ID_ZECTRIX_NOTE4C
