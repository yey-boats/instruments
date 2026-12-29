// ES8311 speaker + microphone on the ZECTRIX NOTE4C (instruments#138, #95).
//
// The ESP32 is the I2S master (MCLK 4.096 MHz, BCLK, LRCK at 16 kHz, 16-bit
// stereo frames); the ES8311 is configured over the shared I2C bus (Wire,
// begun in setup()) as a slave. AUDIO_PWR powers the codec, AUDIO_AMP the
// speaker amplifier; the amplifier is switched on only while sound plays.
//
// A single task owns the codec and I2S_NUM_0. Console commands and the
// beeper post jobs to it, so nothing here runs I2S on a small callback
// stack. The recorded clip (up to 5 s, stereo) lives in PSRAM.
//
// Register sequence, volume mapping, tone and level maths: include/audio_pure.h
// (host-tested).

#if defined(BOARD_ID_ZECTRIX_NOTE4C)

#include "audio.h"

#include <Wire.h>
#include <driver/i2s.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

#include "audio_pure.h"
#include "board_pins_zectrix_note4c.h"
#include "net.h"

namespace audio {

namespace {

constexpr i2s_port_t kPort = I2S_NUM_0;
constexpr size_t kChunkFrames = 256;  // 16 ms
constexpr uint32_t kMaxClipMs = 5000;
constexpr size_t kMaxClipFrames = kSampleRate * kMaxClipMs / 1000;
constexpr uint32_t kSettleMs = 100;  // skipped at the start of a recording

enum class Op : uint8_t { Tone, Rec, Play, Vol, Gain, Swap, Status, Off };

struct Job {
    Op op;
    uint32_t a;
    uint32_t b;
    uint32_t c;
};

QueueHandle_t s_q = nullptr;
volatile bool s_ok = false;
volatile uint32_t s_tone_hz = 0;  // continuous tone (beeper); 0 = off
bool s_swapped = false;           // DIN/DOUT exchanged for the direction check
bool s_amp_on = false;
int s_vol_pct = 70;
int s_pga_db = 30;
uint8_t s_id1 = 0, s_id2 = 0;

int16_t s_chunk[2 * kChunkFrames];  // 1 KB, task-owned scratch
int16_t *s_clip = nullptr;          // PSRAM, 2 * kMaxClipFrames
size_t s_clip_frames = 0;
int s_clip_channel = 0;  // louder channel of the last recording (0 = L)

bool wr(uint8_t reg, uint8_t val) {
    Wire.beginTransmission(ES8311_ADDR);
    Wire.write(reg);
    Wire.write(val);
    return Wire.endTransmission() == 0;
}

bool rd(uint8_t reg, uint8_t &val) {
    Wire.beginTransmission(ES8311_ADDR);
    Wire.write(reg);
    if (Wire.endTransmission(false) != 0) return false;
    if (Wire.requestFrom((int)ES8311_ADDR, 1) != 1) return false;
    val = (uint8_t)Wire.read();
    return true;
}

void amp(bool on) {
    if (on == s_amp_on) return;
    digitalWrite(AUDIO_AMP, on ? HIGH : LOW);
    s_amp_on = on;
    if (on) vTaskDelay(pdMS_TO_TICKS(20));  // let the amplifier settle
}

bool set_pins() {
    i2s_pin_config_t pins = {};
    pins.mck_io_num = I2S_MCLK;
    pins.bck_io_num = I2S_BCLK;
    pins.ws_io_num = I2S_LRCK;
    pins.data_out_num = s_swapped ? I2S_DIN : I2S_DOUT;
    pins.data_in_num = s_swapped ? I2S_DOUT : I2S_DIN;
    return i2s_set_pin(kPort, &pins) == ESP_OK;
}

bool i2s_start() {
    i2s_config_t cfg = {};
    cfg.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX | I2S_MODE_RX);
    cfg.sample_rate = kSampleRate;
    cfg.bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT;
    cfg.channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT;
    cfg.communication_format = I2S_COMM_FORMAT_STAND_I2S;
    cfg.intr_alloc_flags = 0;
    cfg.dma_buf_count = 6;
    cfg.dma_buf_len = kChunkFrames;
    cfg.use_apll = false;
    cfg.tx_desc_auto_clear = true;  // silence, not a repeated buffer, on underrun
    cfg.fixed_mclk = 0;
    cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
    if (i2s_driver_install(kPort, &cfg, 0, nullptr) != ESP_OK) return false;
    return set_pins();
}

bool codec_init() {
    // Soft reset, then Espressif's I2C noise-immunity write (done twice:
    // the first write after power-up is sometimes lost).
    if (!wr(0x00, 0x1F)) return false;
    vTaskDelay(pdMS_TO_TICKS(20));
    wr(0x00, 0x00);
    wr(0x44, 0x08);
    wr(0x44, 0x08);
    size_t n = 0;
    const es8311::RegWrite *seq = es8311::init_sequence(n);
    for (size_t i = 0; i < n; ++i) {
        if (!wr(seq[i].reg, seq[i].val)) {
            net::logf("[audio] codec write 0x%02X failed", seq[i].reg);
            return false;
        }
    }
    wr(es8311::kDacVolReg, es8311::volume_reg(s_vol_pct));
    wr(es8311::kPgaReg, es8311::pga_reg(s_pga_db));
    return true;
}

void bring_up() {
    pinMode(AUDIO_AMP, OUTPUT);
    digitalWrite(AUDIO_AMP, LOW);
    pinMode(AUDIO_PWR, OUTPUT);
    digitalWrite(AUDIO_PWR, HIGH);
    vTaskDelay(pdMS_TO_TICKS(50));
    if (!i2s_start()) {
        net::logf("[audio] I2S start failed");
        return;
    }
    vTaskDelay(pdMS_TO_TICKS(10));  // MCLK running before the codec clocks on
    const bool id_ok = rd(es8311::kChipId1Reg, s_id1) && rd(es8311::kChipId2Reg, s_id2);
    if (!id_ok) {
        net::logf("[audio] ES8311 no answer at 0x%02X (SDA %d SCL %d)", ES8311_ADDR, I2C_SDA,
                  I2C_SCL);
        return;
    }
    if (!codec_init()) return;
    s_ok = true;
    net::logf("[audio] ES8311 id %02X%02X%s, %lu Hz, MCLK %d BCLK %d LRCK %d DIN %d DOUT %d", s_id1,
              s_id2,
              (s_id1 == es8311::kChipId1 && s_id2 == es8311::kChipId2) ? "" : " (unexpected)",
              (unsigned long)kSampleRate, I2S_MCLK, I2S_BCLK, I2S_LRCK, I2S_DIN, I2S_DOUT);
}

void write_chunk(size_t frames) {
    size_t written = 0;
    i2s_write(kPort, s_chunk, frames * 4, &written, pdMS_TO_TICKS(200));
}

void play_tone(uint32_t hz, uint32_t ms, int vol) {
    if (vol >= 0) {
        s_vol_pct = vol;
        wr(es8311::kDacVolReg, es8311::volume_reg(vol));
    }
    Tone t;
    t.start(hz, 12000);
    amp(true);
    const size_t total = (size_t)((uint64_t)kSampleRate * ms / 1000);
    for (size_t done = 0; done < total;) {
        const size_t n = total - done < kChunkFrames ? total - done : kChunkFrames;
        t.fill_stereo(s_chunk, n);
        write_chunk(n);
        done += n;
    }
    i2s_zero_dma_buffer(kPort);
}

void log_stats(const char *what, const Stats &l, const Stats &r) {
    net::logf("[audio] %s L: rms %.1f dBFS peak %ld mean %.0f%s | R: rms %.1f dBFS peak %ld "
              "mean %.0f%s",
              what, l.dbfs(), (long)l.peak, l.mean(), l.stuck() ? " STUCK" : "", r.dbfs(),
              (long)r.peak, r.mean(), r.stuck() ? " STUCK" : "");
}

void record(uint32_t ms) {
    if (!s_clip) {
        s_clip = (int16_t *)heap_caps_malloc(kMaxClipFrames * 4, MALLOC_CAP_SPIRAM);
        if (!s_clip) {
            net::logf("[audio] no PSRAM for the clip");
            return;
        }
    }
    if (ms == 0 || ms > kMaxClipMs) ms = 3000;
    amp(false);  // no speaker feedback while recording
    i2s_zero_dma_buffer(kPort);
    // Drop what the DMA held, then the first kSettleMs (codec/HPF settle).
    size_t got = 0;
    for (uint32_t skipped = 0; skipped < kSettleMs; skipped += 16)
        i2s_read(kPort, s_chunk, sizeof s_chunk, &got, pdMS_TO_TICKS(100));
    net::logf("[audio] recording %lu ms ...", (unsigned long)ms);
    const size_t total = (size_t)((uint64_t)kSampleRate * ms / 1000);
    Stats l, r;
    size_t frames = 0;
    while (frames < total) {
        got = 0;
        if (i2s_read(kPort, s_chunk, sizeof s_chunk, &got, pdMS_TO_TICKS(200)) != ESP_OK ||
            got == 0) {
            net::logf("[audio] I2S read timeout after %u frames", (unsigned)frames);
            break;
        }
        size_t n = got / 4;
        if (frames + n > total) n = total - frames;
        add_stereo(l, r, s_chunk, n);
        memcpy(s_clip + 2 * frames, s_chunk, n * 4);
        frames += n;
    }
    s_clip_frames = frames;
    s_clip_channel = r.rms() > l.rms() ? 1 : 0;
    log_stats("rec", l, r);
    net::logf("[audio] clip %u frames, playback uses %s", (unsigned)frames,
              s_clip_channel ? "R" : "L");
}

void play_clip() {
    if (!s_clip || s_clip_frames == 0) {
        net::logf("[audio] no clip: audio rec first");
        return;
    }
    // Normalise: bring the clip peak to about -4 dBFS, at most x16.
    int32_t peak = 1;
    for (size_t i = 0; i < s_clip_frames; ++i) {
        int32_t v = s_clip[2 * i + s_clip_channel];
        if (v < 0) v = -v;
        if (v > peak) peak = v;
    }
    int32_t g = (int32_t)(20000LL * 256 / peak);
    if (g > 16 * 256) g = 16 * 256;
    net::logf("[audio] play %u frames, gain x%.1f", (unsigned)s_clip_frames, g / 256.0);
    amp(true);
    for (size_t done = 0; done < s_clip_frames;) {
        const size_t n = s_clip_frames - done < kChunkFrames ? s_clip_frames - done : kChunkFrames;
        for (size_t i = 0; i < n; ++i) {
            const int16_t s = gain_q8(s_clip[2 * (done + i) + s_clip_channel], g);
            s_chunk[2 * i] = s;
            s_chunk[2 * i + 1] = s;
        }
        write_chunk(n);
        done += n;
    }
    i2s_zero_dma_buffer(kPort);
}

void status() {
    uint8_t vol = 0, pga = 0, adc = 0, dac = 0;
    rd(es8311::kDacVolReg, vol);
    rd(es8311::kPgaReg, pga);
    rd(0x0A, adc);
    rd(0x09, dac);
    net::logf("[audio] ok=%d id=%02X%02X vol=%d%% (0x%02X) pga=%d dB (0x%02X) sdp dac=0x%02X "
              "adc=0x%02X pins DIN %d DOUT %d%s amp=%d clip=%u",
              (int)s_ok, s_id1, s_id2, s_vol_pct, vol, s_pga_db, pga, dac, adc,
              s_swapped ? I2S_DOUT : I2S_DIN, s_swapped ? I2S_DIN : I2S_DOUT,
              s_swapped ? " (SWAPPED)" : "", (int)s_amp_on, (unsigned)s_clip_frames);
}

void handle(const Job &j) {
    switch (j.op) {
    case Op::Tone:
        play_tone(j.a, j.b, (int)j.c);
        break;
    case Op::Rec:
        record(j.a);
        break;
    case Op::Play:
        play_clip();
        break;
    case Op::Vol:
        s_vol_pct = (int)j.a;
        wr(es8311::kDacVolReg, es8311::volume_reg(s_vol_pct));
        net::logf("[audio] vol %d%%", s_vol_pct);
        break;
    case Op::Gain:
        s_pga_db = (int)j.a;
        wr(es8311::kPgaReg, es8311::pga_reg(s_pga_db));
        net::logf("[audio] mic PGA %d dB", s_pga_db);
        break;
    case Op::Swap:
        s_swapped = !s_swapped;
        i2s_zero_dma_buffer(kPort);
        net::logf("[audio] DIN/DOUT %s: DIN %d DOUT %d (%s)", s_swapped ? "swapped" : "restored",
                  s_swapped ? I2S_DOUT : I2S_DIN, s_swapped ? I2S_DIN : I2S_DOUT,
                  set_pins() ? "ok" : "set_pin failed");
        break;
    case Op::Status:
        status();
        break;
    case Op::Off:
        s_tone_hz = 0;
        amp(false);
        i2s_zero_dma_buffer(kPort);
        net::logf("[audio] amp off");
        break;
    }
}

void task(void *) {
    bring_up();
    Tone beep;
    uint32_t beep_hz = 0;
    for (;;) {
        Job j;
        const uint32_t hz = s_tone_hz;
        if (hz) {
            // Beeper: stream the tone in chunks, checking for jobs between.
            if (hz != beep_hz) {
                beep.start(hz, 12000);
                beep_hz = hz;
                if (s_ok) amp(true);
            }
            if (s_ok) {
                beep.fill_stereo(s_chunk, kChunkFrames);
                write_chunk(kChunkFrames);
            } else {
                vTaskDelay(pdMS_TO_TICKS(16));
            }
            if (xQueueReceive(s_q, &j, 0) == pdTRUE && s_ok) handle(j);
            continue;
        }
        if (beep_hz) {
            beep_hz = 0;
            if (s_ok) i2s_zero_dma_buffer(kPort);
        }
        if (xQueueReceive(s_q, &j, pdMS_TO_TICKS(1000)) == pdTRUE) {
            if (!s_ok) {
                net::logf("[audio] codec not ready");
                continue;
            }
            handle(j);
        } else if (s_amp_on && s_ok) {
            amp(false);  // idle for a second: amplifier off, no hiss
        }
    }
}

void post(Op op, uint32_t a = 0, uint32_t b = 0, uint32_t c = 0) {
    if (!s_q) {
        net::logf("[audio] not started");
        return;
    }
    Job j{op, a, b, c};
    if (xQueueSend(s_q, &j, 0) != pdTRUE) net::logf("[audio] busy");
}

}  // namespace

void setup() {
    if (s_q) return;
    s_q = xQueueCreate(4, sizeof(Job));
    xTaskCreatePinnedToCore(task, "audio", 4096, nullptr, 3, nullptr, 0);
}

bool available() {
    return s_ok;
}

void tone_on(uint32_t hz) {
    s_tone_hz = hz ? hz : 2000;
}

void tone_off() {
    s_tone_hz = 0;
}

bool handleSerialCommand(const String &line) {
    if (line != "audio" && !line.startsWith("audio ")) return false;
    String rest = line.length() > 6 ? line.substring(6) : String("");
    rest.trim();
    if (rest.length() == 0 || rest == "status") {
        post(Op::Status);
        return true;
    }
    // Split "<cmd> <n1> <n2> <n3>".
    long v[3] = {-1, -1, -1};
    String cmd = rest;
    const int sp = rest.indexOf(' ');
    if (sp > 0) {
        cmd = rest.substring(0, sp);
        String args = rest.substring(sp + 1);
        for (int i = 0; i < 3 && args.length(); ++i) {
            args.trim();
            const int s2 = args.indexOf(' ');
            v[i] = (s2 > 0 ? args.substring(0, s2) : args).toInt();
            args = s2 > 0 ? args.substring(s2 + 1) : String("");
        }
    }
    if (cmd == "tone") {
        const uint32_t hz = v[0] > 0 ? (uint32_t)v[0] : 1000;
        const uint32_t ms = v[1] > 0 ? (uint32_t)(v[1] > 10000 ? 10000 : v[1]) : 1000;
        post(Op::Tone, hz, ms, (uint32_t)(v[2] >= 0 ? (v[2] > 100 ? 100 : v[2]) : -1));
    } else if (cmd == "vol" && v[0] >= 0) {
        post(Op::Vol, (uint32_t)(v[0] > 100 ? 100 : v[0]));
    } else if (cmd == "gain" && v[0] >= 0) {
        post(Op::Gain, (uint32_t)(v[0] > 30 ? 30 : v[0]));
    } else if (cmd == "rec") {
        post(Op::Rec, v[0] > 0 ? (uint32_t)v[0] : 3000);
    } else if (cmd == "play") {
        post(Op::Play);
    } else if (cmd == "swap") {
        post(Op::Swap);
    } else if (cmd == "off") {
        post(Op::Off);
    } else {
        net::logf("[audio] usage: audio [status] | tone <hz> [ms] [vol%%] | vol <0-100> | "
                  "gain <0-30> | rec [ms<=5000] | play | swap | off");
    }
    return true;
}

}  // namespace audio

#endif  // BOARD_ID_ZECTRIX_NOTE4C
