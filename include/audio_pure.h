#pragma once

// Pure audio helpers for the ES8311 bring-up (instruments#138): the codec
// register sequence, volume mapping, a sine generator and level statistics.
// No Arduino/IDF headers, so the rules are host-tested
// (test/test_audio_pure). The device half is src/audio_note4c.cpp.

#include <math.h>
#include <stddef.h>
#include <stdint.h>

namespace audio {

constexpr uint32_t kSampleRate = 16000;
constexpr uint32_t kMclkHz = kSampleRate * 256;  // 4.096 MHz from the ESP32

namespace es8311 {

constexpr uint8_t kChipId1Reg = 0xFD;  // reads 0x83
constexpr uint8_t kChipId2Reg = 0xFE;  // reads 0x11
constexpr uint8_t kChipId1 = 0x83;
constexpr uint8_t kChipId2 = 0x11;
constexpr uint8_t kDacVolReg = 0x32;  // 0x00 = -95.5 dB ... 0xBF = 0 dB, 0.5 dB steps
constexpr uint8_t kAdcVolReg = 0x17;
constexpr uint8_t kPgaReg = 0x14;  // bit4 = MIC1P/1N, bits3:0 = PGA gain, 3 dB steps
constexpr uint8_t kDacMuteReg = 0x31;

struct RegWrite {
    uint8_t reg;
    uint8_t val;
};

// Slave mode, MCLK from the MCLK pin, 16 kHz from 4.096 MHz (pre_div 1,
// adc/dac div 1, OSR 0x10, LRCK divider 0x00FF -> 4096000 / 256), 16-bit
// I2S on both serial ports, ADC on MIC1P/1N with 30 dB PGA, DAC at 0 dB.
// Follows the ES8311 user guide start-up order: clocks and format first,
// then reset release, then the analog power-up.
inline const RegWrite *init_sequence(size_t &count) {
    static const RegWrite seq[] = {
        {0x45, 0x00},                      // GP: default
        {0x01, 0x30},                      // clocks off while configuring
        {0x02, 0x00},                      // pre_div 1, pre_multi x1
        {0x03, 0x10},                      // single speed, ADC OSR 16
        {0x16, 0x24},                      // ADC gain scale (as Espressif's reference)
        {0x04, 0x10},                      // DAC OSR 16
        {0x05, 0x00},                      // ADC/DAC clock dividers 1
        {0x0B, 0x00},                      // system: default power-up timing
        {0x0C, 0x00},       {0x10, 0x1F},  // VMID/reference: fast start
        {0x11, 0x7F},       {0x00, 0x80},  // reset release, slave mode (bit6 = 0)
        {0x01, 0x3F},                      // MCLK from pin, all clocks on, not inverted
        {0x06, 0x03},                      // BCLK divider (master mode only), not inverted
        {0x07, 0x00},                      // LRCK divider high
        {0x08, 0xFF},                      // LRCK divider low: 256
        {0x09, 0x0C},                      // DAC serial port: I2S, 16-bit, unmuted
        {0x0A, 0x0C},                      // ADC serial port: I2S, 16-bit, unmuted
        {0x13, 0x10},                      // system: HP drive on
        {0x1B, 0x0A},                      // ADC: HPF
        {0x1C, 0x6A},                      // ADC: EQ bypass, HPF on
        {0x0E, 0x02},                      // analog: power up PGA + ADC modulator
        {0x12, 0x00},                      // DAC power up
        {0x14, 0x1A},                      // MIC1P/1N, PGA 30 dB
        {0x0D, 0x01},                      // analog power up
        {0x15, 0x40},                      // ADC ramp rate
        {0x37, 0x08},                      // DAC ramp, EQ bypass
        {kAdcVolReg, 0xBF},                // ADC 0 dB
        {kDacVolReg, 0xBF},                // DAC 0 dB (volume set later)
    };
    count = sizeof seq / sizeof seq[0];
    return seq;
}

// 0..100 % onto the DAC register, 0.5 dB per percent: 100 -> 0 dB (0xBF),
// 70 -> -15 dB, 1 -> -49.5 dB, 0 -> mute (0x00). (A linear map over the
// full -95.5 dB range left 60-70 % near inaudible on the bench.)
inline uint8_t volume_reg(int pct) {
    if (pct <= 0) return 0;
    if (pct >= 100) return 0xBF;
    return (uint8_t)(0xBF - (100 - pct));
}

// PGA gain in dB (0..30, 3 dB steps) -> register 0x14 value on MIC1.
inline uint8_t pga_reg(int db) {
    if (db < 0) db = 0;
    if (db > 30) db = 30;
    return (uint8_t)(0x10 | (db / 3));
}

}  // namespace es8311

// Sine generator with a phase accumulator: writes `frames` interleaved
// stereo frames (same sample left and right; the ES8311 DAC takes the left
// slot). `amp` is the peak in int16 units.
struct Tone {
    double phase = 0.0;  // 0..1
    double step = 0.0;   // cycles per sample
    int16_t amp = 0;

    void start(uint32_t hz, int16_t peak) {
        phase = 0.0;
        step = (double)hz / (double)kSampleRate;
        amp = peak;
    }
    void fill_stereo(int16_t *out, size_t frames) {
        for (size_t i = 0; i < frames; ++i) {
            const int16_t s = (int16_t)lround(amp * sin(2.0 * M_PI * phase));
            out[2 * i] = s;
            out[2 * i + 1] = s;
            phase += step;
            if (phase >= 1.0) phase -= 1.0;
        }
    }
};

// Running level statistics of one channel. `stuck` tells a dead data line
// (every sample equal, e.g. all 0 or all -1) from a quiet room, which still
// shows a few LSBs of noise.
struct Stats {
    uint32_t n = 0;
    int32_t peak = 0;  // max |x|
    double sum = 0.0;
    double sum_sq = 0.0;
    int16_t first = 0;
    bool all_same = true;

    void add(int16_t x) {
        if (n == 0)
            first = x;
        else if (x != first)
            all_same = false;
        ++n;
        const int32_t a = x < 0 ? -(int32_t)x : (int32_t)x;
        if (a > peak) peak = a;
        sum += x;
        sum_sq += (double)x * x;
    }
    double mean() const { return n ? sum / n : 0.0; }
    double rms() const { return n ? sqrt(sum_sq / n) : 0.0; }
    bool stuck() const { return n > 0 && all_same; }
    // RMS in dB relative to int16 full scale (-inf -> -120).
    double dbfs() const {
        const double r = rms();
        return r > 0.0 ? 20.0 * log10(r / 32768.0) : -120.0;
    }
};

// Collect left/right statistics from interleaved stereo frames.
inline void add_stereo(Stats &l, Stats &r, const int16_t *in, size_t frames) {
    for (size_t i = 0; i < frames; ++i) {
        l.add(in[2 * i]);
        r.add(in[2 * i + 1]);
    }
}

// Scale a sample by gain_q8 (256 = x1) with saturation, for playback of a
// recorded clip at a usable level.
inline int16_t gain_q8(int16_t x, int32_t g) {
    int32_t v = ((int32_t)x * g) / 256;
    if (v > 32767) v = 32767;
    if (v < -32768) v = -32768;
    return (int16_t)v;
}

}  // namespace audio
