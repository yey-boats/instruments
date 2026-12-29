// Host tests for the ES8311 bring-up helpers (instruments#138,
// include/audio_pure.h).

#include <unity.h>

#include <initializer_list>

#include "audio_pure.h"

using namespace audio;

void setUp(void) {
}
void tearDown(void) {
}

static uint8_t find_reg(uint8_t reg, bool &found) {
    size_t n = 0;
    const es8311::RegWrite *seq = es8311::init_sequence(n);
    uint8_t v = 0;
    found = false;
    for (size_t i = 0; i < n; ++i) {
        if (seq[i].reg == reg) {
            v = seq[i].val;  // last write wins
            found = true;
        }
    }
    return v;
}

// LRCK = MCLK / (divider + 1) must give the 16 kHz the I2S driver runs at.
static void test_clock_dividers_give_16k() {
    bool hi = false, lo = false;
    const uint32_t div = ((uint32_t)find_reg(0x07, hi) << 8) | find_reg(0x08, lo);
    TEST_ASSERT_TRUE(hi && lo);
    TEST_ASSERT_EQUAL_UINT32(kSampleRate, kMclkHz / (div + 1));
}

// The codec must stay an I2S slave (the ESP32 drives BCLK/LRCK) and take
// MCLK from the pin.
static void test_slave_mode_mclk_from_pin() {
    bool f = false;
    TEST_ASSERT_EQUAL_HEX8(0x00, find_reg(0x00, f) & 0x40);
    TEST_ASSERT_TRUE(f);
    TEST_ASSERT_EQUAL_HEX8(0x00, find_reg(0x01, f) & 0x80);
}

// Both serial ports: standard I2S, 16-bit words, not muted.
static void test_serial_ports_16bit_i2s_unmuted() {
    bool f = false;
    for (uint8_t reg : {(uint8_t)0x09, (uint8_t)0x0A}) {
        const uint8_t v = find_reg(reg, f);
        TEST_ASSERT_TRUE(f);
        TEST_ASSERT_EQUAL_HEX8(0x0C, v & 0x1C);  // word length 16
        TEST_ASSERT_EQUAL_HEX8(0x00, v & 0x03);  // I2S
        TEST_ASSERT_EQUAL_HEX8(0x00, v & 0x40);  // not muted
    }
}

// Analog mic on MIC1P/1N, not the digital mic input.
static void test_mic_input_analog_mic1() {
    bool f = false;
    const uint8_t v = find_reg(es8311::kPgaReg, f);
    TEST_ASSERT_TRUE(f);
    TEST_ASSERT_EQUAL_HEX8(0x10, v & 0x10);
    TEST_ASSERT_EQUAL_HEX8(0x00, v & 0x40);
}

static void test_volume_mapping() {
    TEST_ASSERT_EQUAL_HEX8(0x00, es8311::volume_reg(0));
    TEST_ASSERT_EQUAL_HEX8(0x00, es8311::volume_reg(-5));
    TEST_ASSERT_EQUAL_HEX8(0xBF, es8311::volume_reg(100));
    TEST_ASSERT_EQUAL_HEX8(0xBF, es8311::volume_reg(150));
    TEST_ASSERT_TRUE(es8311::volume_reg(50) > es8311::volume_reg(40));
    TEST_ASSERT_EQUAL_HEX8(0x8D, es8311::volume_reg(50));  // -25 dB
    TEST_ASSERT_EQUAL_HEX8(0xA1, es8311::volume_reg(70));  // -15 dB
    TEST_ASSERT_EQUAL_HEX8(0x5C, es8311::volume_reg(1));   // -49.5 dB
}

static void test_pga_mapping() {
    TEST_ASSERT_EQUAL_HEX8(0x10, es8311::pga_reg(0));
    TEST_ASSERT_EQUAL_HEX8(0x1A, es8311::pga_reg(30));
    TEST_ASSERT_EQUAL_HEX8(0x1A, es8311::pga_reg(99));
    TEST_ASSERT_EQUAL_HEX8(0x14, es8311::pga_reg(12));
}

// 1 kHz at 16 kHz: 16 samples per cycle, both channels equal, peak = amp,
// RMS = amp / sqrt(2).
static void test_tone_shape() {
    static int16_t buf[2 * 1600];
    Tone t;
    t.start(1000, 10000);
    t.fill_stereo(buf, 1600);
    Stats l, r;
    add_stereo(l, r, buf, 1600);
    TEST_ASSERT_EQUAL_INT16(0, buf[0]);
    TEST_ASSERT_EQUAL_INT16(buf[2 * 4], 10000);  // quarter period
    for (int i = 0; i < 1600; ++i)
        TEST_ASSERT_EQUAL_INT16(buf[2 * i], buf[2 * i + 1]);
    TEST_ASSERT_EQUAL_INT32(10000, l.peak);
    TEST_ASSERT_DOUBLE_WITHIN(5.0, 10000.0 / sqrt(2.0), l.rms());
    TEST_ASSERT_DOUBLE_WITHIN(1.0, 0.0, l.mean());
    TEST_ASSERT_FALSE(l.stuck());
}

// Phase carries over between chunks: two halves equal one whole fill.
static void test_tone_continuous_across_chunks() {
    static int16_t whole[2 * 300], parts[2 * 300];
    Tone a, b;
    a.start(440, 8000);
    b.start(440, 8000);
    a.fill_stereo(whole, 300);
    b.fill_stereo(parts, 137);
    b.fill_stereo(parts + 2 * 137, 163);
    TEST_ASSERT_EQUAL_INT16_ARRAY(whole, parts, 600);
}

// A dead DIN line reads all 0 or all -1; a quiet mic still has noise.
static void test_stuck_line_detection() {
    Stats zero, ones, noise;
    for (int i = 0; i < 100; ++i) {
        zero.add(0);
        ones.add(-1);
        noise.add((int16_t)((i % 3) - 1));
    }
    TEST_ASSERT_TRUE(zero.stuck());
    TEST_ASSERT_TRUE(ones.stuck());
    TEST_ASSERT_FALSE(noise.stuck());
    TEST_ASSERT_TRUE(zero.dbfs() <= -120.0);
    Stats empty;
    TEST_ASSERT_FALSE(empty.stuck());
}

static void test_gain_saturates() {
    TEST_ASSERT_EQUAL_INT16(200, gain_q8(100, 512));
    TEST_ASSERT_EQUAL_INT16(32767, gain_q8(20000, 512));
    TEST_ASSERT_EQUAL_INT16(-32768, gain_q8(-20000, 512));
    TEST_ASSERT_EQUAL_INT16(-50, gain_q8(-100, 128));
}

int main(int, char **) {
    UNITY_BEGIN();
    RUN_TEST(test_clock_dividers_give_16k);
    RUN_TEST(test_slave_mode_mclk_from_pin);
    RUN_TEST(test_serial_ports_16bit_i2s_unmuted);
    RUN_TEST(test_mic_input_analog_mic1);
    RUN_TEST(test_volume_mapping);
    RUN_TEST(test_pga_mapping);
    RUN_TEST(test_tone_shape);
    RUN_TEST(test_tone_continuous_across_chunks);
    RUN_TEST(test_stuck_line_detection);
    RUN_TEST(test_gain_saturates);
    return UNITY_END();
}
