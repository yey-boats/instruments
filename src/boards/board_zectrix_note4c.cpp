// ZECTRIX NOTE4C board::* implementation (instruments#95).
// 4.2" 400x300 four-colour e-paper (SSD2683, src/epd_ssd2683.cpp), no
// touch, three buttons, battery behind a power latch. Pin map in
// include/board_pins_zectrix_note4c.h.

#if defined(BOARD_ID_ZECTRIX_NOTE4C)

#include "board.h"

#include <Arduino.h>
#include <driver/gpio.h>

#include "app_events.h"
#include "beeper.h"
#include "net.h"  // net::logf

namespace board {

const char *id() {
    return "zectrix_note4c";
}
const char *display_name() {
#if defined(YEYBOATS_EPD_BW)
    return "ZECTRIX NOTE4C 400x300 black-and-white e-paper";
#else
    return "ZECTRIX NOTE4C 400x300 4-colour e-paper";
#endif
}

Geometry geometry() {
    Geometry g{};
    g.width_px = 400;
    g.height_px = 300;
    g.diagonal_tenths_in = 42;
    g.rotation = 0;
    g.square = false;
    g.shape = DisplayShape::Rectangle;
    g.layout_class = LayoutClass::LandscapeCompact;
    g.density_class = DensityClass::Mdpi;  // 400 px / 4.2" ~= 120 ppi
    g.usable_x = 0;
    g.usable_y = 0;
    g.usable_width = g.width_px;
    g.usable_height = g.height_px;
    return g;
}

Capabilities capabilities() {
    Capabilities c{};
    c.psram_required = true;
    c.backlight = BacklightKind::None;  // reflective panel
    c.touch = TouchKind::None;
    c.touch_calibration = false;
    c.beeper = true;  // ES8311 speaker (src/audio_note4c.cpp)
    c.nmea2000_can = false;
    c.sd_card = false;
    c.display_bus = DisplayBus::Spi;
    c.touch_interrupt = false;
    return c;
}

// No backlight. Accept the value so brightness settings, apply_blank and the
// OTA screen behave as on other boards.
static uint8_t s_backlight = 255;
bool set_backlight(uint8_t value_0_255) {
    s_backlight = value_0_255;
    return true;
}
uint8_t backlight() {
    return s_backlight;
}
bool set_power(bool) {
    return true;
}

}  // namespace board

namespace note4c {

// On battery the board runs only while PWR_HOLD (GPIO17) is high: the power
// key starts it, the firmware must latch it before the key is released. Do
// it as a global constructor, before app_main and the Arduino core init
// (hundreds of ms earlier than setup()), and pad-hold the level, as the
// vendor firmware does, so a software reset (OTA, `reboot`, panic) does not
// drop the latch and switch the unit off mid-restart.
static void latch_power() {
    const gpio_num_t pin = (gpio_num_t)PWR_HOLD;
    gpio_hold_dis(pin);
    gpio_set_direction(pin, GPIO_MODE_OUTPUT);
    gpio_set_level(pin, 1);
    gpio_hold_en(pin);
}
__attribute__((constructor)) static void latch_power_at_start() {
    latch_power();
}

// Called first thing in setup(): re-assert the latch (cheap, idempotent).
void early_init() {
    latch_power();
    pinMode(NFC_PWR, OUTPUT);
    digitalWrite(NFC_PWR, LOW);
    pinMode(AUDIO_AMP, OUTPUT);
    digitalWrite(AUDIO_AMP, LOW);
}

namespace {

struct Button {
    const char *name;
    int pin;
    const char *screen;  // ShowScreen argument; nullptr = Select
    bool down;
    uint32_t changed_ms;
};

Button s_buttons[] = {
    {"up", BTN_UP, "prev", false, 0},
    {"down", BTN_DOWN, "next", false, 0},
    {"ok", BTN_OK, nullptr, false, 0},
};

void post(const Button &b) {
    app::Command c;
    if (b.screen) {
        c.type = app::CommandType::ShowScreen;
        strncpy(c.a, b.screen, sizeof c.a - 1);
    } else {
        c.type = app::CommandType::Select;
    }
    app::post(c, 0);
}

void button_task(void *) {
    uint32_t led_off_ms = 0;
    for (;;) {
        const uint32_t now = millis();
        if (led_off_ms && (int32_t)(now - led_off_ms) >= 0) {
            digitalWrite(LED_STATUS, HIGH);
            led_off_ms = 0;
        }
        for (Button &b : s_buttons) {
            const bool down = digitalRead(b.pin) == LOW;
            if (down == b.down || now - b.changed_ms < 30) continue;  // 30 ms debounce
            b.down = down;
            b.changed_ms = now;
            if (down) {
                // The panel takes ~16 s to show the new screen: blink the
                // LED so the press is acknowledged at once.
                digitalWrite(LED_STATUS, LOW);
                led_off_ms = now + 120;
                net::logf("[btn] %s (GPIO%d) -> %s", b.name, b.pin, b.screen ? b.screen : "select");
                beeper::beep_short(30);  // audible click (respects audible-alarms)
                post(b);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

}  // namespace

void buttons_setup() {
    pinMode(LED_STATUS, OUTPUT);
    digitalWrite(LED_STATUS, HIGH);  // off
    for (Button &b : s_buttons) {
        pinMode(b.pin, INPUT_PULLUP);
        // DOWN is also the power key: it is usually still held when the
        // firmware starts, so treat the boot state as "already down".
        b.down = digitalRead(b.pin) == LOW;
        b.changed_ms = millis();
    }
    xTaskCreatePinnedToCore(button_task, "buttons", 3072, nullptr, 1, nullptr, 0);
}

}  // namespace note4c

#endif  // BOARD_ID_ZECTRIX_NOTE4C
