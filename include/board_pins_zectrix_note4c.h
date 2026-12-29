#pragma once

// clang-format off

// ZECTRIX NOTE4C (instruments#95)
// ESP32-S3 N16R8 (16 MB flash, 8 MB octal PSRAM), native USB (303a:1001).
// 4.2" 400x300 four-colour (black/white/red/yellow) e-paper, SSD2683 over
// SPI. Full refresh only (measured 21.6 s on the bench unit, 2026-12-22;
// colour codes and orientation camera-verified), no touch: three buttons.
// ES8311 codec + mic + speaker, PCF8563 RTC (I2C 0x51), NFC (0x55),
// 2000 mAh battery behind a power latch.
//
// Pin map: vendor wiki (wiki.zectrix.com/en/hardware/note4c), schematic
// v1.0, and the MIT reference firmware (LazyYoun/youn-ink-fourcolor-firmware,
// branch 2bp, main/boards/zectrix-s3-epaper-4.2/config.h).

#ifndef LCD_W
#define LCD_W   400
#endif
#ifndef LCD_H
#define LCD_H   300
#endif

// E-paper panel (SSD2683, write-only SPI, manual CS/DC).
#define EPD_SPI_HOST  SPI3_HOST
#define EPD_PWR   6     // panel power enable, active high
#define EPD_BUSY  8     // low while the controller is busy
#define EPD_RST   9
#define EPD_DC    10
#define EPD_CS    11
#define EPD_SCK   12
#define EPD_MOSI  13

// Power latch: drive high at boot or the board turns off on battery.
#define PWR_HOLD  17

// Buttons, all active low. DOWN doubles as the power key.
#define BTN_UP    39
#define BTN_DOWN  18
#define BTN_OK    0     // BOOT
#define LED_STATUS 3    // green LED, active low; blinks on a button press

// Battery and charger.
#define BAT_ADC       4
#define CHG_CHARGING  2   // low while charging
#define CHG_STANDBY   1   // low when full

// Shared I2C (ES8311 codec, PCF8563 RTC 0x51, NFC 0x55). No touch
// controller: TOUCH_* exist only for the shared setup() path, which skips
// the touch probe on this board (YEYBOATS_NO_TOUCH).
#define I2C_SDA   47
#define I2C_SCL   48
#define TOUCH_SDA I2C_SDA
#define TOUCH_SCL I2C_SCL
#ifndef TOUCH_INT
#define TOUCH_INT -1
#endif
#define TOUCH_RST -1
#ifndef TOUCH_INT_ACTIVE_LOW
#define TOUCH_INT_ACTIVE_LOW 1
#endif
#define YEYBOATS_NO_TOUCH 1

#define RTC_INT   5
#define NFC_FD    7
#define NFC_PWR   21    // held low: NFC postponed (owner decision 2026-11-15)

// Audio (instruments#138, src/audio_note4c.cpp): ES8311 at I2C 0x18 in
// I2S slave mode, MCLK = 256 x 16 kHz from the ESP32. DIN/DOUT are seen from
// the ESP32: DIN carries mic samples from the codec (ASDOUT), DOUT carries
// speaker samples to it (DSDIN). The vendor firmware's config.h has DIN 16 /
// DOUT 45; the earlier note here had them the other way round. `audio swap`
// tries the other direction at run time for the bench check.
#define I2S_MCLK  14
#define I2S_BCLK  15
#define I2S_LRCK  38
#define I2S_DIN   16
#define I2S_DOUT  45
#define AUDIO_PWR 42    // codec supply enable, active high
#define AUDIO_AMP 46    // speaker amplifier enable, active high
#define ES8311_ADDR 0x18

// Paper-white UI by default; the dark themes render mostly black.
#define YEYBOATS_DEFAULT_THEME "sun"

// The panel shows a value for a minute or more, so screens draw the average
// over the window (default 60 s, `epd avg <s>`), not the last sample
// (include/view_average.h).
#define YEYBOATS_AVERAGE_VIEW 1

// clang-format on
