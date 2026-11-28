#include "ui/alert_flash.h"

#include <Arduino.h>
#include <cmath>

#include "config.h"
#include "ui/radar_display.h"
#include "ui/ui_scale.h"

namespace ui {
namespace {

constexpr unsigned long kAlertFlashMs = 10000;
/** Ring blink interval: 500ms on, 500ms off. */
constexpr unsigned long kRingBlinkPhaseMs = 500;
/** Outer bezel inset so the ring stays on the visible round panel. */
constexpr int kRingOuterInsetPx = ui::sc(2);
/** Radial thickness of the alert ring (px). Thin enough that it stays a frame and
 *  does not reach the tags, banner text and range labels near the edge. */
constexpr int kRingThicknessPx = ui::sc(12);

constexpr int kRingOuterRadiusPx = config::kDisplayWidth / 2 - kRingOuterInsetPx;
constexpr int kRingInnerRadiusPx = kRingOuterRadiusPx - kRingThicknessPx;

unsigned long s_flash_end_ms = 0;
unsigned long s_flash_start_ms = 0;
bool s_active = false;
AlertFlashKind s_kind = AlertFlashKind::Tracked;

/** Fill [x0, x1] of one row, clipped to [lo, hi]; pixels set in `keep` stay. */
void fillRowSpan(uint16_t* row, int x0, int x1, int lo, int hi, uint16_t color,
                 const uint8_t* keep) {
  if (x0 < lo) {
    x0 = lo;
  }
  if (x1 > hi) {
    x1 = hi;
  }
  for (int x = x0; x <= x1; ++x) {
    if (keep != nullptr && (keep[x >> 3] & (1u << (x & 7))) != 0) {
      continue;
    }
    row[x] = color;
  }
}

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
// Colour-blind-friendly rings (the 4C's owner is red-green colour blind). Kinds differ
// by lightness, blue vs yellow and pattern, never by red vs green alone:
//   military   red, steady blink (dark next to the yellow overhead ring)
//   helicopter blue, private white, overhead yellow
//   watched    black-and-white dashes (was green, which merged with yellow and red)
//   emergency  fast double flash, white then red (see emergencyStep)
//   notable    magenta / gold alternating (reads as blue / yellow when colour blind)
// Every ring has a dark inner edge so the white and yellow ones show on light maps.
constexpr uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b) {
  return static_cast<uint16_t>(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}
constexpr uint16_t kRingMilitary = rgb565(200, 40, 30);
constexpr uint16_t kRingHelicopter = rgb565(64, 170, 255);
constexpr uint16_t kRingPrivate = rgb565(235, 235, 235);
constexpr uint16_t kRingOverhead = rgb565(255, 212, 0);
constexpr uint16_t kRingNotableMagenta = rgb565(255, 0, 230);
constexpr uint16_t kRingNotableGold = rgb565(255, 180, 0);
constexpr uint16_t kRingDashLight = rgb565(240, 240, 240);
constexpr uint16_t kRingDashDark = rgb565(20, 20, 20);
constexpr uint16_t kRingEmergencyWhite = rgb565(255, 255, 255);
constexpr uint16_t kRingEmergencyRed = rgb565(230, 30, 30);
constexpr uint16_t kRingEdge = rgb565(20, 20, 20);
/** Dark band on the ring's inner side (px). */
constexpr int kRingEdgePx = ui::sc(2);
/** Watched ring: this many dashes around the circle (alternating light / dark). */
constexpr int kRingDashCount = 24;

/** Emergency double flash, one cycle per second: on, off, on, long off (ms). */
constexpr unsigned long kEmergencyCycleMs = 1000;
constexpr unsigned long kEmergencyFlash1EndMs = 150;
constexpr unsigned long kEmergencyFlash2StartMs = 250;
constexpr unsigned long kEmergencyFlash2EndMs = 400;

/** Step of the emergency cycle: 0 flash 1, 1 gap, 2 flash 2, 3 long gap. */
int emergencyStep(unsigned long elapsed) {
  const unsigned long t = elapsed % kEmergencyCycleMs;
  if (t < kEmergencyFlash1EndMs) return 0;
  if (t < kEmergencyFlash2StartMs) return 1;
  if (t < kEmergencyFlash2EndMs) return 2;
  return 3;
}

/** 4C painter: per-pixel colour for the dashes and the dark inner edge. */
void paintRingBuffer4c(uint16_t* buf, int16_t w, int16_t h, int lo_x, int hi_x, int lo_y,
                       int hi_y, const uint8_t* keep_mask) {
  const size_t mask_stride = (static_cast<size_t>(w) + 7) / 8;
  const int cx = w / 2;
  const int cy = h / 2;
  const int ro = kRingOuterRadiusPx;
  const int ri = kRingInnerRadiusPx;
  const int ro2 = ro * ro;
  const int ri2 = ri * ri;
  const int re = ri + kRingEdgePx;
  const int re2 = re * re;
  const unsigned long elapsed = millis() - s_flash_start_ms;

  uint16_t ring_color = kRingDashLight;
  bool dashed = false;
  switch (s_kind) {
    case AlertFlashKind::Military:
      ring_color = kRingMilitary;
      break;
    case AlertFlashKind::Helicopter:
      ring_color = kRingHelicopter;
      break;
    case AlertFlashKind::Private:
      ring_color = kRingPrivate;
      break;
    case AlertFlashKind::Overhead:
      ring_color = kRingOverhead;
      break;
    case AlertFlashKind::Notable:
      ring_color = (elapsed / (2 * kRingBlinkPhaseMs)) % 2 == 0 ? kRingNotableMagenta
                                                                 : kRingNotableGold;
      break;
    case AlertFlashKind::Emergency:
      ring_color = emergencyStep(elapsed) == 0 ? kRingEmergencyWhite : kRingEmergencyRed;
      break;
    default:  // Tracked: watch list
      dashed = true;
      break;
  }
  constexpr float kDashRad = 6.28318531f / static_cast<float>(kRingDashCount);

  for (int y = lo_y; y <= hi_y; ++y) {
    const int dy = y - cy;
    const int dy2 = dy * dy;
    if (dy2 > ro2) continue;
    const int xo = static_cast<int>(sqrtf(static_cast<float>(ro2 - dy2)));
    uint16_t* row = buf + static_cast<size_t>(y) * static_cast<size_t>(w);
    const uint8_t* keep =
        keep_mask != nullptr ? keep_mask + static_cast<size_t>(y) * mask_stride : nullptr;
    const int x0 = cx - xo < lo_x ? lo_x : cx - xo;
    const int x1 = cx + xo > hi_x ? hi_x : cx + xo;
    for (int x = x0; x <= x1; ++x) {
      const int dx = x - cx;
      const int d2 = dx * dx + dy2;
      if (d2 < ri2) {
        // Inside the hole: jump to its right edge.
        const int xi = static_cast<int>(sqrtf(static_cast<float>(ri2 - dy2)));
        if (cx + xi - 1 > x) x = cx + xi - 1;
        continue;
      }
      if (d2 > ro2) continue;
      if (keep != nullptr && (keep[x >> 3] & (1u << (x & 7))) != 0) continue;
      uint16_t c = ring_color;
      if (d2 < re2) {
        c = kRingEdge;
      } else if (dashed) {
        const float a = atan2f(static_cast<float>(dy), static_cast<float>(dx)) + 3.14159265f;
        c = (static_cast<int>(a / kDashRad) & 1) == 0 ? kRingDashLight : kRingDashDark;
      }
      row[x] = c;
    }
  }
}
#endif

/** Solid annulus via horizontal spans into RAM — no SPI, no fillArc wedges. */
void paintRingBuffer(uint16_t* buf, int16_t w, int16_t h, int clip_x, int clip_y, int clip_w,
                     int clip_h, const uint8_t* keep_mask) {
  if (buf == nullptr || w <= 0 || h <= 0) {
    return;
  }
  const int lo_x = clip_x < 0 ? 0 : clip_x;
  const int hi_x = clip_x + clip_w > w ? w - 1 : clip_x + clip_w - 1;
  const int lo_y = clip_y < 0 ? 0 : clip_y;
  const int hi_y = clip_y + clip_h > h ? h - 1 : clip_y + clip_h - 1;
  if (hi_x < lo_x || hi_y < lo_y) {
    return;
  }
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  paintRingBuffer4c(buf, w, h, lo_x, hi_x, lo_y, hi_y, keep_mask);
  return;
#endif
  const size_t mask_stride = (static_cast<size_t>(w) + 7) / 8;

  const int cx = w / 2;
  const int cy = h / 2;
  const int ro = kRingOuterRadiusPx;
  const int ri = kRingInnerRadiusPx;
  const int ro2 = ro * ro;
  const int ri2 = ri * ri;
  // Same colors as the radar's type colors: red military, blue helicopter,
  // white private; green for other tracked (watch-list / emergency) aircraft.
  constexpr uint16_t kMilitaryRed = 0xD882;
  constexpr uint16_t kHelicopterBlue = 0x455F;  // ~(64,170,255)
  constexpr uint16_t kPrivateWhite = 0xE73C;    // ~(230,230,230)
  constexpr uint16_t kOverheadYellow = 0xFEA0;  // ~(255,212,0)
  constexpr uint16_t kTrackedGreen = 0x0666;
  constexpr uint16_t kNotableMagenta = 0xF81C;  // ~(255,0,230)
  constexpr uint16_t kNotableGold = 0xFDA0;     // ~(255,180,0)
  uint16_t ring_color = kTrackedGreen;
  switch (s_kind) {
    case AlertFlashKind::Military:
      ring_color = kMilitaryRed;
      break;
    case AlertFlashKind::Helicopter:
      ring_color = kHelicopterBlue;
      break;
    case AlertFlashKind::Private:
      ring_color = kPrivateWhite;
      break;
    case AlertFlashKind::Overhead:
      ring_color = kOverheadYellow;
      break;
    case AlertFlashKind::Notable:
      // Alternates every blink so it reads as "something special", not a class color.
      ring_color = ((millis() - s_flash_start_ms) / (2 * kRingBlinkPhaseMs)) % 2 == 0
                       ? kNotableMagenta
                       : kNotableGold;
      break;
    default:
      break;
  }

  for (int dy = -ro; dy <= ro; ++dy) {
    const int y = cy + dy;
    if (y < lo_y || y > hi_y) {
      continue;
    }
    const int dy2 = dy * dy;
    const int xo2 = ro2 - dy2;
    if (xo2 < 0) {
      continue;
    }
    const int xo = static_cast<int>(sqrtf(static_cast<float>(xo2)));
    uint16_t* row = buf + static_cast<size_t>(y) * static_cast<size_t>(w);
    const uint8_t* keep =
        keep_mask != nullptr ? keep_mask + static_cast<size_t>(y) * mask_stride : nullptr;

    if (dy2 >= ri2) {
      fillRowSpan(row, cx - xo, cx + xo, lo_x, hi_x, ring_color, keep);
      continue;
    }
    const int xi = static_cast<int>(sqrtf(static_cast<float>(ri2 - dy2)));
    fillRowSpan(row, cx - xo, cx - xi - 1, lo_x, hi_x, ring_color, keep);
    fillRowSpan(row, cx + xi + 1, cx + xo, lo_x, hi_x, ring_color, keep);
  }
}

}  // namespace

void alertFlashStart(AlertFlashKind kind) {
  const unsigned long now = millis();
  s_flash_start_ms = now;
  s_flash_end_ms = now + kAlertFlashMs;
  // Do not downgrade an active military alert when a tracked alert follows it, and
  // never downgrade the notable "go look" ring.
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  // An emergency outranks everything, the notable ring included.
  if (!s_active || kind == AlertFlashKind::Emergency ||
      (s_kind != AlertFlashKind::Emergency &&
       (kind == AlertFlashKind::Notable ||
        (kind == AlertFlashKind::Military && s_kind != AlertFlashKind::Notable)))) {
    s_kind = kind;
  }
#else
  if (!s_active || kind == AlertFlashKind::Notable ||
      (kind == AlertFlashKind::Military && s_kind != AlertFlashKind::Notable)) {
    s_kind = kind;
  }
#endif
  s_active = true;
  Serial.printf("[alert] outer %s ring %lums thick=%dpx\n",
                s_kind == AlertFlashKind::Military     ? "red military"
                : s_kind == AlertFlashKind::Helicopter ? "blue helicopter"
                : s_kind == AlertFlashKind::Private    ? "white private"
                : s_kind == AlertFlashKind::Overhead   ? "yellow overhead"
                : s_kind == AlertFlashKind::Notable    ? "magenta/gold notable"
                : s_kind == AlertFlashKind::Emergency  ? "double-flash emergency"
                                                       : "green tracked",
                static_cast<unsigned long>(kAlertFlashMs), kRingThicknessPx);
  // Bake into the next radar content rebuild + blit — keeps SPI off the hot path.
  radarDisplayInvalidateAircraft();
}

bool alertFlashActive() { return s_active; }

void alertFlashPaintBuffer(uint16_t* buf, int16_t w, int16_t h) {
  alertFlashPaintBufferRect(buf, w, h, 0, 0, w, h, nullptr);
}

void alertFlashPaintBufferRect(uint16_t* buf, int16_t w, int16_t h, int clip_x, int clip_y,
                               int clip_w, int clip_h, const uint8_t* keep_mask) {
  if (alertFlashRingShown()) {
    paintRingBuffer(buf, w, h, clip_x, clip_y, clip_w, clip_h, keep_mask);
  }
}

bool alertFlashRingShown() {
  if (!s_active) {
    return false;
  }
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  if (s_kind == AlertFlashKind::Emergency) {
    const int step = emergencyStep(millis() - s_flash_start_ms);
    return step == 0 || step == 2;
  }
#endif
  const unsigned long phase = (millis() - s_flash_start_ms) / kRingBlinkPhaseMs;
  return (phase % 2UL) == 0;
}

uint32_t alertFlashPhase() {
  if (!s_active) {
    return 0;
  }
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  if (s_kind == AlertFlashKind::Emergency) {
    // Changes at every step of the double flash, so each one gets repainted.
    const unsigned long elapsed = millis() - s_flash_start_ms;
    return static_cast<uint32_t>((elapsed / kEmergencyCycleMs) * 4U +
                                 static_cast<unsigned long>(emergencyStep(elapsed))) +
           1U;
  }
#endif
  return static_cast<uint32_t>((millis() - s_flash_start_ms) / kRingBlinkPhaseMs) + 1U;
}

void alertFlashRingRadii(int* outer, int* inner) {
  *outer = kRingOuterRadiusPx;
  *inner = kRingInnerRadiusPx;
}

bool alertFlashPoll() {
  if (!s_active) {
    return false;
  }

  if (static_cast<long>(millis() - s_flash_end_ms) >= 0) {
    s_active = false;
    s_flash_start_ms = 0;
    s_flash_end_ms = 0;
    Serial.println("[alert] outer red ring end");
    return true;
  }
  return false;
}

}  // namespace ui
