#ifndef PINS_CONFIG_H
#define PINS_CONFIG_H
// ============================================================================
// STLink — PINS (ESP32-S3 N16R8 NiceMCU + PCM5102A DAC)
// I2S to the DAC: BCK=11 / DIN=9 / LCK=7 (the ones the board was built and tested with).
// If you wire it differently, change them here.
// ============================================================================
#define USE_CSPOT_ENGINE

#include <Arduino.h>

#define I2S_BCLK_PIN   11
#define I2S_DOUT_PIN   9
#define I2S_LRC_PIN    7

// Key panel (active LOW, INPUT_PULLUP). Two pins per key for compatibility with an earlier board (inner/outer).
#define BTN_POWER      21
#define BTN_VOL_PLUS   17
#define BTN_VOL_PLUS_B 18
#define BTN_VOL_MINUS  15
#define BTN_VOL_MINUS_B 16
#define BTN_AUX        13
#define BTN_AUX_B      14

// 6-preset key panel (equivalent to the original Wireless Link's remote)
#define BTN_PRESET_1   5
#define BTN_PRESET_2   2
#define BTN_PRESET_3   3
#define BTN_PRESET_4   41
#define BTN_PRESET_5   40
#define BTN_PRESET_6   38

// Built-in RGB LED (WS2812). The real Wireless Link has a status LED + a Wi-Fi LED.
#define RGB_LED_PIN    48
inline void setRgbLed(uint8_t r, uint8_t g, uint8_t b) { neopixelWrite(RGB_LED_PIN, r, g, b); }

#endif
