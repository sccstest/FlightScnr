#include "hardware/display_brightness.h"

#include <Preferences.h>
#include <cmath>
#include <cstdlib>

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#endif

#include "hardware/display.h"
#include "hardware/pin_config.h"
#include "services/settings_state.h"

namespace hardware {

namespace {

constexpr char kStoreNs[] = "flightscnr";
constexpr char kBrightPctKey[] = "bright_pct";

constexpr uint8_t kLevels[] = {20, 40, 60, 80, 100};
constexpr size_t kLevelCount = sizeof(kLevels) / sizeof(kLevels[0]);

#if FLIGHTSCNR_HAS_LCD_BACKLIGHT_PWM
constexpr int kBlLedcChannel = 3;
constexpr int kBlLedcFreqHz = 5000;
constexpr int kBlLedcResolution = 8;
bool s_bl_pwm_ready = false;
#endif

uint8_t s_percent = 100;

size_t levelIndexFor(uint8_t pct) {
  for (size_t i = 0; i < kLevelCount; ++i) {
    if (kLevels[i] == pct) {
      return i;
    }
  }
  return kLevelCount - 1;
}

#if !(defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C) && FLIGHTSCNR_HAS_LCD_BACKLIGHT_PWM)
uint8_t panelLevelForPercent(uint8_t pct) {
  return static_cast<uint8_t>((static_cast<uint16_t>(pct) * 255u + 50u) / 100u);
}
#endif

#if FLIGHTSCNR_HAS_LCD_BACKLIGHT_PWM
void ensureBacklightPwm() {
  if (s_bl_pwm_ready) {
    return;
  }
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcAttachChannel(LCD_BL, kBlLedcFreqHz, kBlLedcResolution, kBlLedcChannel);
#else
  ledcSetup(kBlLedcChannel, kBlLedcFreqHz, kBlLedcResolution);
  ledcAttachPin(LCD_BL, kBlLedcChannel);
#endif
  s_bl_pwm_ready = true;
}

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
/** Backlight at a fractional percent (fades need finer steps than whole percents). */
void writeBacklightPercent(float pct) {
  if (pct < 0.0f) pct = 0.0f;
  if (pct > 100.0f) pct = 100.0f;
  // The 4C's LCD_BL_PWM is active-low: Waveshare's board config sets LEDC output_invert
  // ("a larger duty is always brighter" only after that inversion). Writing the level
  // straight gave ~5% brightness at "100%", which looked like a dead screen on first
  // hardware boot. Waveshare's BSP also caps the backlight at 95% duty.
  const uint32_t level = static_cast<uint32_t>(lroundf(pct * 255.0f * 0.95f / 100.0f));
  ledcWrite(LCD_BL, 255u - level);
}
#else

// (The 4C writes the backlight only through the fade timer below.)
void applyBacklightPwm(uint8_t pct) {
  ensureBacklightPwm();
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcWrite(LCD_BL, panelLevelForPercent(pct));
#else
  ledcWrite(kBlLedcChannel, panelLevelForPercent(pct));
#endif
}
#endif
#endif

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C) && FLIGHTSCNR_HAS_LCD_BACKLIGHT_PWM
// ---- Backlight fades ---------------------------------------------------------------
// A one-shot esp_timer that re-arms itself every 10 ms while a fade moves. The loop
// only sets the target; every PWM write happens in the timer task, so a fade started
// from setup() (boot) or before a slow pass still runs smoothly.
constexpr uint64_t kFadeTickUs = 10000;
constexpr uint32_t kApplyFadeMs = 350;
constexpr uint32_t kStepFadeMs = 200;
constexpr uint32_t kOverrideFadeMs = 600;
constexpr uint32_t kRestoreFadeMs = 450;
constexpr uint32_t kBootFadeMs = 600;

[[maybe_unused]] portMUX_TYPE s_fade_mux = portMUX_INITIALIZER_UNLOCKED;  // unused by the sim
esp_timer_handle_t s_fade_timer = nullptr;
bool s_fade_running = false;
bool s_fade_first = true;  // nothing written yet: the boot fade starts from dark
float s_fade_from = 0.0f;
float s_fade_to = 0.0f;
float s_fade_now = 0.0f;  // percent last computed (the light the panel has now)
int64_t s_fade_t0_us = 0;
int64_t s_fade_dur_us = 0;

void fadeTimerCb(void*) {
  float value = 0.0f;
  bool rearm = false;
  portENTER_CRITICAL(&s_fade_mux);
  const int64_t el = esp_timer_get_time() - s_fade_t0_us;
  if (s_fade_dur_us <= 0 || el >= s_fade_dur_us) {
    value = s_fade_to;
    s_fade_running = false;
  } else {
    // Smoothstep in square-root space: the eye sees backlight roughly as its square
    // root, so this reads as an even ease-in/ease-out of light, not a fast start.
    const float t = static_cast<float>(el) / static_cast<float>(s_fade_dur_us);
    const float e = t * t * (3.0f - 2.0f * t);
    const float a = sqrtf(s_fade_from);
    const float b = sqrtf(s_fade_to);
    const float v = a + (b - a) * e;
    value = v * v;
    rearm = true;
  }
  s_fade_now = value;
  portEXIT_CRITICAL(&s_fade_mux);
  writeBacklightPercent(value);
  if (rearm) {
    esp_timer_start_once(s_fade_timer, kFadeTickUs);
  }
}

bool fadeTimerReady() {
  if (s_fade_timer != nullptr) {
    return true;
  }
  esp_timer_create_args_t args = {};
  args.callback = fadeTimerCb;
  args.arg = nullptr;
  args.dispatch_method = ESP_TIMER_TASK;
  args.name = "bl_fade";
  return esp_timer_create(&args, &s_fade_timer) == ESP_OK;
}

void startFade(float pct, uint32_t ms) {
  ensureBacklightPwm();
  if (!fadeTimerReady()) {
    writeBacklightPercent(pct);  // no timer: switch at once, as before
    return;
  }
  if (s_fade_first) {
    // ledcAttach starts at duty 0, which this active-low pin shows as full light:
    // go dark at once, then the boot fade starts from there.
    writeBacklightPercent(0.0f);
  }
  portENTER_CRITICAL(&s_fade_mux);
  s_fade_first = false;
  s_fade_from = s_fade_now;
  s_fade_to = pct;
  s_fade_t0_us = esp_timer_get_time();
  s_fade_dur_us = static_cast<int64_t>(ms) * 1000;
  s_fade_running = true;
  portEXIT_CRITICAL(&s_fade_mux);
  // Already armed (a fade in progress) -> that callback picks up the new target.
  esp_timer_start_once(s_fade_timer, 1000);
}
#endif

}  // namespace

void displayBrightnessFadeTo(uint8_t percent, uint32_t ms) {
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C) && FLIGHTSCNR_HAS_LCD_BACKLIGHT_PWM
  startFade(static_cast<float>(percent > 100 ? 100 : percent), ms);
#else
  (void)ms;
  displayBrightnessOverride(percent);
#endif
}

bool displayBrightnessFading() {
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C) && FLIGHTSCNR_HAS_LCD_BACKLIGHT_PWM
  portENTER_CRITICAL(&s_fade_mux);
  const bool running = s_fade_running;
  portEXIT_CRITICAL(&s_fade_mux);
  return running;
#else
  return false;
#endif
}

void displayBrightnessBootLoad() {
  Preferences prefs;
  if (!prefs.begin(kStoreNs, true)) {
    return;
  }
  const uint8_t stored = prefs.getUChar(kBrightPctKey, 100);
  prefs.end();
  s_percent = kLevels[levelIndexFor(stored)];
}

uint8_t displayBrightnessPercent() { return s_percent; }

void displayApplyBrightness() {
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C) && FLIGHTSCNR_HAS_LCD_BACKLIGHT_PWM
  // The first call (displayInit) is the boot fade-in from a dark backlight.
  startFade(static_cast<float>(s_percent), s_fade_first ? kBootFadeMs : kApplyFadeMs);
#elif FLIGHTSCNR_HAS_LCD_BACKLIGHT_PWM
  applyBacklightPwm(s_percent);
#else
  Arduino_GFX* const panel = tft.raw();
  if (panel == nullptr) {
    return;
  }
  panel->Display_Brightness(panelLevelForPercent(s_percent));
#endif
}

void displayBrightnessStep(int8_t delta) {
  if (delta == 0) {
    return;
  }

  // Stop at the ends: wrapping from 100% straight to 20% looked like a fault.
  size_t idx = levelIndexFor(s_percent);
  if (delta > 0) {
    if (idx + 1 >= kLevelCount) {
      return;
    }
    ++idx;
  } else {
    if (idx == 0) {
      return;
    }
    --idx;
  }
  s_percent = kLevels[idx];

  Preferences prefs;
  if (prefs.begin(kStoreNs, false)) {
    prefs.putUChar(kBrightPctKey, s_percent);
    prefs.end();
  }

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C) && FLIGHTSCNR_HAS_LCD_BACKLIGHT_PWM
  startFade(static_cast<float>(s_percent), kStepFadeMs);
#else
  displayApplyBrightness();
#endif
  settingsStateBump();
  Serial.printf("Brightness: %u%%\n", static_cast<unsigned>(s_percent));
}

void displayBrightnessSaveFromForm(const char* percent_str) {
  if (percent_str == nullptr || percent_str[0] == '\0') {
    return;
  }
  char* end = nullptr;
  const long v = strtol(percent_str, &end, 10);
  if (end == percent_str || (end != nullptr && *end != '\0')) {
    return;
  }
  if (v < 0 || v > 100) {
    return;
  }
  s_percent = kLevels[levelIndexFor(static_cast<uint8_t>(v))];

  Preferences prefs;
  if (prefs.begin(kStoreNs, false)) {
    prefs.putUChar(kBrightPctKey, s_percent);
    prefs.end();
  }
  settingsStateBump();
  Serial.printf("Brightness: %u%%\n", static_cast<unsigned>(s_percent));
}

void displayBrightnessOverride(uint8_t percent) {
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C) && FLIGHTSCNR_HAS_LCD_BACKLIGHT_PWM
  startFade(static_cast<float>(percent > 100 ? 100 : percent), kOverrideFadeMs);
#elif FLIGHTSCNR_HAS_LCD_BACKLIGHT_PWM
  applyBacklightPwm(percent);
#else
  Arduino_GFX* const panel = tft.raw();
  if (panel == nullptr) {
    return;
  }
  panel->Display_Brightness(panelLevelForPercent(percent));
#endif
}

void displayBrightnessRestore() {
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C) && FLIGHTSCNR_HAS_LCD_BACKLIGHT_PWM
  startFade(static_cast<float>(s_percent), kRestoreFadeMs);
#else
  displayApplyBrightness();
#endif
}

}  // namespace hardware
