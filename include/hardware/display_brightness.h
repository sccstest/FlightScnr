#pragma once

#include <cstdint>

namespace hardware {

/** Load saved brightness from flash (call after displayInit). */
void displayBrightnessBootLoad();

/** Current UI brightness level: 20, 40, 60, 80, or 100 (percent). */
uint8_t displayBrightnessPercent();

/** Step brightness by one 20% level; +1 brighter, -1 dimmer (wraps). */
void displayBrightnessStep(int8_t delta);

/** Persist brightness from web form (20, 40, 60, 80, or 100). */
void displayBrightnessSaveFromForm(const char* percent_str);

/** Apply current level to the panel. */
void displayApplyBrightness();

/** Temporarily override brightness (does NOT persist). */
void displayBrightnessOverride(uint8_t percent);

/** Restore brightness to the user's saved level. */
void displayBrightnessRestore();

/**
 * Move the backlight to `percent` (0 = dark) over `ms`, eased; 0 ms is immediate.
 * The 4C runs the fade from a 10 ms esp_timer, so it never blocks the loop and keeps
 * going through slow passes and setup()'s boot delays. Other boards switch at once.
 * The 4C's displayApplyBrightness / Override / Restore fade too (boot, night dim,
 * screen on/off).
 */
void displayBrightnessFadeTo(uint8_t percent, uint32_t ms);

/** True while a fade is still moving (4C). */
bool displayBrightnessFading();

}  // namespace hardware
