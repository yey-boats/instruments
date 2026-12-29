#pragma once

// Speaker + microphone through an I2S codec (instruments#138). Only the
// ZECTRIX NOTE4C has one (ES8311, src/audio_note4c.cpp); on every other
// board available() is false and the calls do nothing.
//
// One FreeRTOS task owns the codec and the I2S port; the calls below only
// post to it, so they are safe from any task (console, BLE, buttons).

#include <Arduino.h>
#include <stdint.h>

namespace audio {

#if defined(BOARD_ID_ZECTRIX_NOTE4C)

// Power the codec, start I2S and the audio task. Call once from setup().
void setup();

// True once the codec answered on I2C and was configured.
bool available();

// Continuous tone until tone_off(); used by the beeper backend.
void tone_on(uint32_t hz);
void tone_off();

// Console: audio [status] | audio tone <hz> [ms] [vol%] | audio vol <0-100>
//          | audio gain <0-30 dB> | audio rec [ms] | audio play
//          | audio swap | audio off
bool handleSerialCommand(const String &line);

#else

inline void setup() {
}
inline bool available() {
    return false;
}
inline void tone_on(uint32_t) {
}
inline void tone_off() {
}
inline bool handleSerialCommand(const String &) {
    return false;
}

#endif

}  // namespace audio
