#pragma once

// Time-window averaging of the fused boat::View for slow displays
// (instruments#95). An e-paper panel refreshes about once a minute, so the
// last sample it happens to catch is noise; the screen shows the average over
// the window instead. Pure C++, host-tested in test/test_view_average.
//
//  - scalars (speeds, depth, temperatures, electrical, xte, vmg ...): mean
//  - directions and wind angles: circular mean of unit vectors, so 359 deg
//    and 1 deg average to 0 deg, never 180 deg
//  - position, distance to waypoint, logs, battery charge (%), tank levels,
//    targets and autopilot state: latest value (an average of these lags or
//    means nothing)
//  - a field with no sample inside the window renders as missing (NaN), the
//    same "--" a stale value shows elsewhere

#include <stdint.h>

#include "boat_data.h"

namespace boat {

class ViewAverager {
  public:
    static constexpr int kMaxSamples = 120;  // 2 min at 1 Hz

    // window_s <= 0 disables averaging (averaged() returns the latest view).
    void set_window_s(int window_s);
    int window_s() const { return window_s_; }

    // Store one sample; at most one per `period_ms` (1 Hz by default).
    void add(const View &v, uint32_t now_ms);
    // Average of the samples inside the window, applied on top of `latest`.
    void averaged(const View &latest, uint32_t now_ms, View &out) const;
    void clear();
    int count() const { return count_; }

  private:
    View samples_[kMaxSamples];
    uint32_t at_ms_[kMaxSamples] = {};
    int head_ = 0;   // next write slot
    int count_ = 0;  // valid samples
    int window_s_ = 60;
    uint32_t period_ms_ = 1000;
    bool have_last_ = false;
    uint32_t last_add_ms_ = 0;
};

}  // namespace boat

#if defined(ARDUINO)
namespace boat {
// The view screens render from. On boards that define YEYBOATS_AVERAGE_VIEW
// (slow e-paper) this samples boat::current_view at 1 Hz and returns the
// window average; elsewhere it is boat::current_view. UI task only.
void display_view(View &out);
// Averaging window in seconds (0 = instantaneous values).
void set_display_average_s(int window_s);
int display_average_s();
}  // namespace boat
#endif
