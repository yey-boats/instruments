// Host tests for boat::ViewAverager (include/view_average.h): the 60 s
// window the e-paper display shows instead of instantaneous values.

#include <unity.h>
#include <math.h>
#include <string.h>

#include "view_average.h"

using boat::View;
using boat::ViewAverager;

static ViewAverager s_avg;  // ~60 KB: static, not on the test stack

void setUp(void) {
    s_avg.clear();
    s_avg.set_window_s(60);
}
void tearDown(void) {
}

static double deg(double d) {
    return d * M_PI / 180.0;
}
static double todeg(double r) {
    return r * 180.0 / M_PI;
}

static void test_scalar_mean_over_window() {
    View v;
    for (int i = 0; i < 10; ++i) {
        v.sog = i;  // 0..9 -> mean 4.5
        s_avg.add(v, 1000u * i);
    }
    View out;
    s_avg.averaged(v, 9000, out);
    TEST_ASSERT_DOUBLE_WITHIN(1e-9, 4.5, out.sog);
}

static void test_samples_older_than_window_drop_out() {
    View v;
    v.sog = 100;
    s_avg.add(v, 0);
    v.sog = 2;
    s_avg.add(v, 61000);
    View out;
    s_avg.averaged(v, 61000, out);
    TEST_ASSERT_DOUBLE_WITHIN(1e-9, 2.0, out.sog);
}

static void test_one_sample_per_second() {
    View v;
    v.sog = 10;
    s_avg.add(v, 0);
    v.sog = 0;
    for (int i = 1; i < 5; ++i)
        s_avg.add(v, 200u * i);  // within the same second: ignored
    TEST_ASSERT_EQUAL_INT(1, s_avg.count());
}

static void test_direction_wraps_through_north() {
    View v;
    v.headingTrue = deg(350);
    s_avg.add(v, 0);
    v.headingTrue = deg(10);
    s_avg.add(v, 1000);
    View out;
    s_avg.averaged(v, 1000, out);
    double h = todeg(out.headingTrue);
    if (h > 180) h -= 360;
    TEST_ASSERT_DOUBLE_WITHIN(1e-6, 0.0, h);
    TEST_ASSERT_TRUE(out.headingTrue >= 0);  // stays in [0, 2pi)
}

static void test_signed_wind_angle_stays_signed() {
    View v;
    v.awa = deg(-170);
    s_avg.add(v, 0);
    v.awa = deg(170);
    s_avg.add(v, 1000);
    View out;
    s_avg.averaged(v, 1000, out);
    TEST_ASSERT_DOUBLE_WITHIN(1e-6, 180.0, fabs(todeg(out.awa)));  // dead downwind
    v.awa = deg(-30);
    s_avg.clear();
    s_avg.add(v, 0);
    s_avg.averaged(v, 0, out);
    TEST_ASSERT_DOUBLE_WITHIN(1e-6, -30.0, todeg(out.awa));
}

static void test_latest_fields_not_averaged() {
    View v;
    v.lat = 10;
    v.dtw = 1000;
    v.battSoc = 0.9;
    strcpy(v.apState, "auto");
    s_avg.add(v, 0);
    v.lat = 11;
    v.dtw = 500;
    v.battSoc = 0.8;
    strcpy(v.apState, "standby");
    s_avg.add(v, 1000);
    View out;
    s_avg.averaged(v, 1000, out);
    TEST_ASSERT_EQUAL_DOUBLE(11, out.lat);
    TEST_ASSERT_EQUAL_DOUBLE(500, out.dtw);
    TEST_ASSERT_EQUAL_DOUBLE(0.8, out.battSoc);
    TEST_ASSERT_EQUAL_STRING("standby", out.apState);
}

static void test_missing_samples_skipped_and_empty_is_nan() {
    View v;
    v.depth = 10;
    s_avg.add(v, 0);
    v.depth = NAN;  // dropout
    s_avg.add(v, 1000);
    v.depth = 20;
    s_avg.add(v, 2000);
    View out;
    s_avg.averaged(v, 2000, out);
    TEST_ASSERT_DOUBLE_WITHIN(1e-9, 15.0, out.depth);
    TEST_ASSERT_TRUE(isnan(out.tws));  // never seen in the window: shown as missing
}

static void test_window_zero_passes_latest_through() {
    View v;
    v.sog = 1;
    s_avg.add(v, 0);
    v.sog = 9;
    s_avg.add(v, 1000);
    s_avg.set_window_s(0);
    View out;
    s_avg.averaged(v, 1000, out);
    TEST_ASSERT_EQUAL_DOUBLE(9, out.sog);
}

static void test_ring_keeps_newest_when_full() {
    View v;
    for (int i = 0; i < ViewAverager::kMaxSamples + 30; ++i) {
        v.stw = i;
        s_avg.add(v, 1000u * i);
    }
    const uint32_t now = 1000u * (ViewAverager::kMaxSamples + 29);
    View out;
    s_avg.averaged(v, now, out);
    // last 60 samples: 90..149 -> mean 119.5
    TEST_ASSERT_DOUBLE_WITHIN(1e-9, 119.5, out.stw);
}

int main(int, char **) {
    UNITY_BEGIN();
    RUN_TEST(test_scalar_mean_over_window);
    RUN_TEST(test_samples_older_than_window_drop_out);
    RUN_TEST(test_one_sample_per_second);
    RUN_TEST(test_direction_wraps_through_north);
    RUN_TEST(test_signed_wind_angle_stays_signed);
    RUN_TEST(test_latest_fields_not_averaged);
    RUN_TEST(test_missing_samples_skipped_and_empty_is_nan);
    RUN_TEST(test_window_zero_passes_latest_through);
    RUN_TEST(test_ring_keeps_newest_when_full);
    return UNITY_END();
}
