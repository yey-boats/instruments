// Device half of include/view_average.h: the averaged view MIDL screens draw.

#include <Arduino.h>

#include "board_pins.h"
#include "psram_static.h"
#include "signalk.h"  // boat::current_view
#include "view_average.h"

namespace boat {

#if defined(YEYBOATS_AVERAGE_VIEW)
static ViewAverager &averager() {
    static ViewAverager &a = *yeyboats::psram_new<ViewAverager>();  // ~60 KB
    return a;
}
static volatile int s_window_s = 120;

void display_view(View &out) {
    View &latest = *[] {
        static View *v = yeyboats::psram_new<View>();
        return v;
    }();
    current_view(latest);
    ViewAverager &a = averager();
    if (a.window_s() != s_window_s) a.set_window_s(s_window_s);
    const uint32_t now = millis();
    a.add(latest, now);
    a.averaged(latest, now, out);
}
void set_display_average_s(int window_s) {
    if (window_s < 0) window_s = 0;
    if (window_s > ViewAverager::kMaxSamples) window_s = ViewAverager::kMaxSamples;
    s_window_s = window_s;
}
int display_average_s() {
    return s_window_s;
}
#else
void display_view(View &out) {
    current_view(out);
}
void set_display_average_s(int) {
}
int display_average_s() {
    return 0;
}
#endif

}  // namespace boat
