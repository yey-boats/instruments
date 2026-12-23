// Device half of include/epaper_status.h.

#if defined(YEYBOATS_EPAPER)

#include "epaper_status.h"

#include <Arduino.h>
#include <NimBLEDevice.h>
#include <WiFi.h>
#include <lvgl.h>
#include <string.h>

#include "signalk.h"
#include "ui_theme.h"

LV_FONT_DECLARE(lv_font_montserrat_16);  // LVGL symbols (Wi-Fi, BLE, battery)
LV_FONT_DECLARE(font_b612_14);

namespace epaper_status {
namespace {

lv_obj_t *s_left = nullptr;   // link glyphs
lv_obj_t *s_live = nullptr;   // filled / hollow dot
lv_obj_t *s_right = nullptr;  // battery glyph + bolt
lv_obj_t *s_pct = nullptr;    // "85%"
char s_left_txt[48], s_right_txt[24], s_pct_txt[8];
int s_live_state = -1;
int s_batt_pct = -1;
uint32_t s_batt_ms = 0;

void set_if_changed(lv_obj_t *l, char *cache, size_t cap, const char *txt) {
    if (strncmp(cache, txt, cap) == 0) return;
    strncpy(cache, txt, cap - 1);
    cache[cap - 1] = 0;
    lv_label_set_text(l, cache);
}

lv_obj_t *label(lv_obj_t *parent, const lv_font_t *f, lv_align_t al, int x) {
    lv_obj_t *l = lv_label_create(parent);
    lv_label_set_text(l, "");
    lv_obj_set_style_text_font(l, f, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(ui::theme.fg), 0);
    lv_obj_align(l, al, x, 0);
    return l;
}

int read_battery_pct() {
    uint32_t sum = 0;
    for (int i = 0; i < 8; ++i)
        sum += analogReadMilliVolts(BAT_ADC);
    return battery_percent((int)(sum / 8) * 2);  // 1:2 divider
}

void tick(lv_timer_t *) {
    // Left: links, each glyph only while it is up.
    const bool wifi = WiFi.status() == WL_CONNECTED;
    NimBLEServer *srv = NimBLEDevice::getInitialized() ? NimBLEDevice::getServer() : nullptr;
    const bool ble = srv && srv->getConnectedCount() > 0;
    const String sk_state = sk::connectionStatus();
    const bool sk_up = sk_state == "live" || sk_state == "no-data";
    char left[48];
    snprintf(left, sizeof left, "%s%s%s", wifi ? LV_SYMBOL_WIFI " " : "",
             ble ? LV_SYMBOL_BLUETOOTH " " : "", sk_up ? "SK" : "");
    set_if_changed(s_left, s_left_txt, sizeof s_left_txt, left);
    lv_obj_align_to(s_live, s_left, LV_ALIGN_OUT_RIGHT_MID, 6, 0);

    // Live: SignalK values arrived in the last 15 s.
    boat::View v;
    boat::current_view(v);
    const int live = (v.connected && v.lastUpdateMs && millis() - v.lastUpdateMs < 15000) ? 1 : 0;
    if (live != s_live_state) {
        s_live_state = live;
        lv_obj_set_style_bg_opa(s_live, live ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    }

    // Right: battery, sampled every 10 s, 5 % steps with a 1-step hysteresis.
    const uint32_t now = millis();
    if (s_batt_pct < 0 || now - s_batt_ms > 10000) {
        s_batt_ms = now;
        const int p = read_battery_pct();
        if (s_batt_pct < 0 || p >= s_batt_pct + 5 || p <= s_batt_pct - 5 ||
            (p != s_batt_pct && (p == 0 || p == 100)))
            s_batt_pct = p;
    }
    const bool charging = digitalRead(CHG_CHARGING) == LOW;
    const char *glyph = s_batt_pct >= 90   ? LV_SYMBOL_BATTERY_FULL
                        : s_batt_pct >= 65 ? LV_SYMBOL_BATTERY_3
                        : s_batt_pct >= 40 ? LV_SYMBOL_BATTERY_2
                        : s_batt_pct >= 15 ? LV_SYMBOL_BATTERY_1
                                           : LV_SYMBOL_BATTERY_EMPTY;
    char right[24];
    snprintf(right, sizeof right, "%s%s", charging ? LV_SYMBOL_CHARGE " " : "", glyph);
    set_if_changed(s_right, s_right_txt, sizeof s_right_txt, right);
    char pct[8];
    snprintf(pct, sizeof pct, "%d%%", s_batt_pct);
    set_if_changed(s_pct, s_pct_txt, sizeof s_pct_txt, pct);
    lv_obj_set_style_text_color(
        s_pct, lv_color_hex(s_batt_pct <= 15 && !charging ? ui::theme.alarm : ui::theme.fg), 0);
    lv_obj_align_to(s_right, s_pct, LV_ALIGN_OUT_LEFT_MID, -4, 0);
}

}  // namespace

void setup() {
    pinMode(CHG_CHARGING, INPUT_PULLUP);
    analogSetPinAttenuation(BAT_ADC, ADC_11db);
    lv_obj_t *bar = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(bar);
    lv_obj_set_size(bar, LCD_W, kHeightPx);
    lv_obj_set_pos(bar, 0, LCD_H - kHeightPx);
    lv_obj_set_style_bg_color(bar, lv_color_hex(ui::theme.bg), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(bar, LV_BORDER_SIDE_TOP, 0);
    lv_obj_set_style_border_width(bar, 1, 0);
    lv_obj_set_style_border_color(bar, lv_color_hex(ui::theme.fg), 0);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_CLICKABLE);
    s_left = label(bar, &lv_font_montserrat_16, LV_ALIGN_LEFT_MID, 6);
    s_live = lv_obj_create(bar);
    lv_obj_remove_style_all(s_live);
    lv_obj_set_size(s_live, 9, 9);
    lv_obj_set_style_radius(s_live, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(s_live, 2, 0);
    lv_obj_set_style_border_color(s_live, lv_color_hex(ui::theme.fg), 0);
    lv_obj_set_style_bg_color(s_live, lv_color_hex(ui::theme.fg), 0);
    s_pct = label(bar, &font_b612_14, LV_ALIGN_RIGHT_MID, -6);
    s_right = label(bar, &lv_font_montserrat_16, LV_ALIGN_RIGHT_MID, -40);
    tick(nullptr);
    lv_timer_create(tick, 1000, nullptr);
}

}  // namespace epaper_status

#endif  // YEYBOATS_EPAPER
