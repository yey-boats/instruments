#include "view_average.h"

#include <math.h>
#include <string.h>

namespace boat {

namespace {

// Averaged as plain means.
constexpr double View::*kMean[] = {
    &View::sog,
    &View::stw,
    &View::aws,
    &View::tws,
    &View::depth,
    &View::depthKeel,
    &View::waterTemp,
    &View::battVoltage,
    &View::xte,
    &View::vmg,
    &View::vmgWind,
    &View::rudder,
    &View::currentDrift,
    &View::roll,
    &View::pitch,
    &View::rateOfTurn,
    &View::outsideTemp,
    &View::outsidePressure,
    &View::humidity,
    &View::battCurrent,
    &View::battTemp,
    &View::engineRevs,
    &View::engineCoolantTemp,
    &View::engineOilPressure,
    &View::engineFuelRate,
};

// Directions / angles (rad): circular mean. Wind angles are signed
// (-pi..pi], compass directions [0, 2pi); atan2 + the sign of the inputs
// keeps each in its own convention.
constexpr double View::*kSignedAngle[] = {&View::awa, &View::twa};
constexpr double View::*kDirection[] = {
    &View::cogTrue, &View::headingTrue, &View::headingMag,
    &View::btw,     &View::cts,         &View::currentSetTrue,
};

// Everything else (lat/lon, dtw, logs, battSoc, tanks, apTargetHdg,
// beat/gybe angles, variation, engineHours, apState, connection fields)
// stays at the latest value.

bool inside(uint32_t now, uint32_t at, uint32_t window_ms) {
    return (uint32_t)(now - at) < window_ms;
}

}  // namespace

void ViewAverager::set_window_s(int window_s) {
    if (window_s > kMaxSamples) window_s = kMaxSamples;
    window_s_ = window_s;
}

void ViewAverager::clear() {
    head_ = 0;
    count_ = 0;
    have_last_ = false;
}

void ViewAverager::add(const View &v, uint32_t now_ms) {
    if (have_last_ && (uint32_t)(now_ms - last_add_ms_) < period_ms_) return;
    have_last_ = true;
    last_add_ms_ = now_ms;
    memcpy(&samples_[head_], &v, sizeof(View));
    at_ms_[head_] = now_ms;
    head_ = (head_ + 1) % kMaxSamples;
    if (count_ < kMaxSamples) ++count_;
}

void ViewAverager::averaged(const View &latest, uint32_t now_ms, View &out) const {
    memcpy(&out, &latest, sizeof(View));
    if (window_s_ <= 0) return;
    const uint32_t window_ms = (uint32_t)window_s_ * 1000u;

    for (double View::*f : kMean) {
        double sum = 0;
        int n = 0;
        for (int i = 0; i < count_; ++i) {
            if (!inside(now_ms, at_ms_[i], window_ms)) continue;
            const double x = samples_[i].*f;
            if (isnan(x)) continue;
            sum += x;
            ++n;
        }
        out.*f = n ? sum / n : NAN;
    }

    auto circular = [&](double View::*f, bool wrap_positive) {
        double s = 0, c = 0;
        int n = 0;
        for (int i = 0; i < count_; ++i) {
            if (!inside(now_ms, at_ms_[i], window_ms)) continue;
            const double a = samples_[i].*f;
            if (isnan(a)) continue;
            s += sin(a);
            c += cos(a);
            ++n;
        }
        if (!n) {
            out.*f = NAN;
            return;
        }
        double m = atan2(s, c);  // (-pi, pi]
        if (wrap_positive && m < 0) m += 2 * M_PI;
        out.*f = m;
    };
    for (double View::*f : kSignedAngle)
        circular(f, false);
    for (double View::*f : kDirection)
        circular(f, true);
}

}  // namespace boat
