#pragma once
// E-paper status strip (YEYBOATS_EPAPER boards): a thin bar along the bottom
// with link glyphs on the left (Wi-Fi, BLE, SignalK, each shown only while
// connected, and a live dot: filled while data is fresh) and the battery on
// the right (glyph, percent in 5 % steps, charging bolt). Every state is
// discrete, so the strip changes, and the panel redraws that corner, only
// when something actually changes. MIDL screens are solved above it.
#include "board_pins.h"

namespace epaper_status {
constexpr int kHeightPx = 16;
// Usable height for MIDL screens.
constexpr int content_height() {
#if defined(YEYBOATS_EPAPER)
    return LCD_H - kHeightPx;
#else
    return LCD_H;
#endif
}
// Pure: battery percent from the cell voltage (vendor curve), clamped
// 0..100, then rounded to the nearest 5 % step.
int battery_percent(int cell_mv);
#if defined(ARDUINO)
void setup();  // UI task, after the display exists
#endif
}  // namespace epaper_status
