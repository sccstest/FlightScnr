#include "ui/flight_detail_screen.h"

#include <Arduino.h>

#include <cmath>
#include <cstdio>
#include <cstring>

#include "config.h"
#include "hardware/display.h"
#include "hardware/display_font.h"
#include "services/adsb_client.h"
#include "services/aircraft_type_lookup.h"
#include "services/airport_lookup.h"
#include "data/icao_types_lookup.h"
#include "data/airports_lookup.h"
#include "geo/flat_earth.h"
#include "services/map_center.h"
#include "services/route_lookup.h"
#include "services/aircraft_alert.h"
#include "services/airline_logo.h"
#include "services/airline_lookup.h"
#include "services/aircraft_photo.h"
#include "ui/radar_scale.h"
#include "ui/radar_theme.h"
#include "ui/radar_accent.h"
#include "ui/radar_display.h"
#include "ui/ui_scale.h"
#include "util/big_static.h"

namespace ui {

void flightDetailDraw();

namespace {

constexpr int kBezelInsetPx = ui::sc(10);
/** Route line when no route is known; non-airline traffic gets a clearer text. */
const char* s_route_unknown_text = "Route unknown";
constexpr int kTextPadPx = ui::sc(6);
constexpr int kTitleGap = ui::sc(4);
constexpr int kLogoGap = ui::sc(3);
constexpr int kLogoTopMarginPx = ui::sc(2);
constexpr int kPhotoCreditGap = ui::sc(2);
constexpr int kPhotoBelowGap = ui::sc(10);
constexpr int kLineGap = ui::sc(3);
constexpr int kSectionGap = ui::sc(6);
constexpr int kFooterGap = ui::sc(6);
constexpr int kTapPickRadiusPx = ui::sc(36);

PlaneGfxSprite s_detail_sprite(&tft);
bool s_detail_sprite_ready = false;

char s_last_draw_callsign[16] = "";
unsigned long s_last_draw_ms = 0;
bool s_last_draw_had_fetching = false;
bool s_enrich_failsafe = false;

bool s_idle_countdown_active = false;
unsigned long s_idle_countdown_started_ms = 0;
unsigned long s_idle_countdown_timeout_ms = 0;
bool s_idle_ring_drawn_active = false;
int s_idle_ring_drawn_deg = 0;  // remaining degrees last painted (0..360)

bool ensureDetailSprite() {
  if (s_detail_sprite_ready) {
    return true;
  }
  if (!s_detail_sprite.createSprite(config::kDisplayWidth, config::kDisplayHeight)) {
    Serial.println("[detail] sprite alloc failed");
    return false;
  }
  s_detail_sprite_ready = true;
  return true;
}

PlaneGfx& detailGfx() { return s_detail_sprite.gfx(); }

void pushDetailToPanel() {
  if (s_detail_sprite_ready) {
    s_detail_sprite.pushSprite(0, 0);
  }
}

void blitDetailRegion(int16_t x, int16_t y, int16_t w, int16_t h) {
  if (!s_detail_sprite_ready || w <= 0 || h <= 0) {
    return;
  }
  const int16_t stride = s_detail_sprite.width();
  tft.blitRegionFromBuffer(
      x, y, w, h,
      s_detail_sprite.buffer() + static_cast<size_t>(y) * static_cast<size_t>(stride) +
          static_cast<size_t>(x),
      stride);
}

void releaseDetailSprite() {
  if (s_detail_sprite_ready) {
    s_detail_sprite.deleteSprite();
    s_detail_sprite_ready = false;
  }
  services::airline::releaseLogoBuffer();
  // Drop Planespotters RGB565 frame with the sprite so TLS/heap reclaim is real;
  // meta cache remains and tickDebounce will re-fetch if still on this aircraft.
  services::photo::releaseBuffers();
  s_last_draw_callsign[0] = '\0';
  s_last_draw_ms = 0;
  s_last_draw_had_fetching = false;
  s_enrich_failsafe = false;
  s_idle_countdown_active = false;
  s_idle_countdown_started_ms = 0;
  s_idle_countdown_timeout_ms = 0;
  s_idle_ring_drawn_active = false;
  s_idle_ring_drawn_deg = 0;
}

const int kCenterX = config::kDisplayWidth / 2;
const int kCenterY = config::kDisplayHeight / 2;
const int kCircleRadius = kCenterX - kBezelInsetPx;
constexpr int kCircleRadiusConst = config::kDisplayWidth / 2 - kBezelInsetPx;
/** Idle timeout ring: filled annulus near the physical display rim. */
constexpr int kIdleRingOuterR = kCenterX - 1;
constexpr int kIdleRingInnerR = kIdleRingOuterR - ui::sc(4);
constexpr int kIdleRingDegStep = 1;
constexpr float kDegToRad = 0.01745329252f;

// Card palette: deep slate-teal background, white headline, gold airline, muted labels.
uint16_t detailBg() { return tft.color565(16, 44, 52); }
uint16_t detailFg() { return tft.color565(255, 255, 255); }
uint16_t detailSoft() { return tft.color565(206, 224, 228); }
uint16_t detailMuted() { return tft.color565(138, 176, 184); }
uint16_t detailHint() { return tft.color565(98, 138, 146); }
uint16_t detailAccent() { return tft.color565(255, 204, 64); }

/** Small labels: metric names, photo credit, index (12 pt on the 4C). */
UiTextStyle fontSmall() {
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  return displayFontTagCrowded();
#else
  return displayFontPickForHeight(tft, 0, 0, 0);
#endif
}
/** Airport codes on the route row (26 pt on the 4C). */
UiTextStyle fontRoute() { return displayFontPickForHeight(tft, 0, 5, 5); }

/**
 * Home button (touch-only boards): a small round button at the bottom of the glass
 * that goes straight back to the radar. It sits below the "< 1 / 5 >" line, in the
 * middle, so the left / right halves keep stepping through the planes around it.
 * The card is laid out above it (kHomeContentBottom); the rim ring stays clear.
 */
#if !FLIGHTSCNR_HAS_ENCODER
constexpr bool kHomeButton = true;
#else
constexpr bool kHomeButton = false;
#endif
constexpr int kHomeBtnR = ui::sc(13);                               // drawn radius
constexpr int kHomeBtnCy = config::kDisplayHeight - ui::sc(33);     // center row
constexpr int kHomeHitR = ui::sc(26);                               // touch radius
constexpr int kHomeContentBottom = kHomeBtnCy - kHomeBtnR - ui::sc(5);
/** Top of the card when the button takes the bottom: sc(17) of margin (sc(22) without). */
constexpr int kHomeContentTop = kBezelInsetPx + ui::sc(17);

/** Button face: a shade lighter than the card, a thin ring, a muted house. */
void drawHomeButton(bool pressed) {
  if (!kHomeButton) {
    return;
  }
  PlaneGfx& g = detailGfx();
  const int16_t cx = static_cast<int16_t>(kCenterX);
  const int16_t cy = static_cast<int16_t>(kHomeBtnCy);
  const int16_t r = static_cast<int16_t>(kHomeBtnR);
  const int16_t ring_w = 2;
  // Clear the box first: the smoothed edges blend with what is under them.
  g.fillRect(static_cast<int16_t>(cx - r - 2), static_cast<int16_t>(cy - r - 2),
             static_cast<int16_t>(2 * r + 5), static_cast<int16_t>(2 * r + 5), detailBg());
  const uint16_t face = pressed ? tft.color565(72, 116, 126) : tft.color565(26, 64, 74);
  const uint16_t ring = pressed ? detailFg() : detailHint();
  const uint16_t glyph = pressed ? detailFg() : detailMuted();
  g.fillCircle(cx, cy, r, face);
  g.fillArc(cx, cy, r, static_cast<int16_t>(r - ring_w), 0.0f, 360.0f, ring);

  // House: roof triangle over a body with a door cut out (design px, scaled).
  const int16_t roof_top = static_cast<int16_t>(cy - ui::sc(8));
  const int16_t eave_y = static_cast<int16_t>(cy - ui::sc(1));
  const int16_t eave_dx = static_cast<int16_t>(ui::sc(8));
  g.fillTriangle(cx, roof_top, static_cast<int16_t>(cx - eave_dx), eave_y,
                 static_cast<int16_t>(cx + eave_dx), eave_y, glyph);
  const int16_t body_dx = static_cast<int16_t>(ui::sc(5));
  const int16_t body_top = static_cast<int16_t>(eave_y - 1);
  const int16_t body_bottom = static_cast<int16_t>(cy + ui::sc(7));
  g.fillRect(static_cast<int16_t>(cx - body_dx), body_top, static_cast<int16_t>(2 * body_dx + 1),
             static_cast<int16_t>(body_bottom - body_top), glyph);
  const int16_t door_dx = static_cast<int16_t>(ui::sc(2));
  const int16_t door_top = static_cast<int16_t>(cy + ui::sc(2));
  g.fillRect(static_cast<int16_t>(cx - door_dx), door_top, static_cast<int16_t>(2 * door_dx + 1),
             static_cast<int16_t>(body_bottom - door_top), face);
}

/** Map CW-from-top degrees to Arduino_GFX fillArc (0° = 3 o'clock, CW). */
float idleRingToGfxDeg(float deg_cw_from_top) {
  float a = deg_cw_from_top + 270.0f;
  while (a >= 360.0f) {
    a -= 360.0f;
  }
  while (a < 0.0f) {
    a += 360.0f;
  }
  return a;
}

void idleRingPoint(float deg_cw_from_top, int* x, int* y) {
  const float rad = deg_cw_from_top * kDegToRad;
  *x = kCenterX +
       static_cast<int>(lroundf(sinf(rad) * static_cast<float>(kIdleRingOuterR)));
  *y = kCenterY -
       static_cast<int>(lroundf(cosf(rad) * static_cast<float>(kIdleRingOuterR)));
}

uint16_t idleRingAccentColor() {
  uint8_t r = 0;
  uint8_t g = 0;
  uint8_t b = 0;
  radar::accentHighlightRgb(&r, &g, &b);
  return tft.color565(r, g, b);
}

void drawIdleRingArc(float start_deg, float end_deg, uint16_t color) {
  if (!s_detail_sprite_ready || end_deg <= start_deg + 0.05f) {
    return;
  }
  const float span = end_deg - start_deg;
  if (span >= 359.5f) {
    detailGfx().fillArc(static_cast<int16_t>(kCenterX), static_cast<int16_t>(kCenterY),
                        static_cast<int16_t>(kIdleRingOuterR),
                        static_cast<int16_t>(kIdleRingInnerR), 0.0f, 360.0f, color);
    return;
  }

  // One call even across 3 o'clock (end < start wraps): two calls would leave a
  // faint seam where their smoothed ends meet.
  detailGfx().fillArc(static_cast<int16_t>(kCenterX), static_cast<int16_t>(kCenterY),
                      static_cast<int16_t>(kIdleRingOuterR),
                      static_cast<int16_t>(kIdleRingInnerR), idleRingToGfxDeg(start_deg),
                      idleRingToGfxDeg(end_deg), color);
}

/**
 * Repaint the whole rim: a hard-edged background ring, then the smoothed arc for
 * `rem` degrees. Erasing just the depleted tip with the background colour would leave
 * a faint outline (a smoothed edge does not cancel when drawn over again), so the
 * rim is rebuilt each step. Unchanged parts come out pixel-identical, so the caller
 * still only blits the angles that changed.
 */
void repaintIdleRing(int rem_deg, uint16_t accent) {
  if (!s_detail_sprite_ready) {
    return;
  }
  PlaneGfx& g = detailGfx();
  const bool was_smooth = g.smooth();
  g.setSmooth(false);
  g.fillArc(static_cast<int16_t>(kCenterX), static_cast<int16_t>(kCenterY),
            static_cast<int16_t>(kIdleRingOuterR), static_cast<int16_t>(kIdleRingInnerR), 0.0f,
            360.0f, detailBg());
  g.setSmooth(was_smooth);
  if (rem_deg > 0) {
    drawIdleRingArc(0.0f, static_cast<float>(rem_deg), accent);
  }
}

void expandIdleRingDirty(float start_deg, float end_deg, int* min_x, int* min_y, int* max_x,
                         int* max_y) {
  const int pad = kIdleRingOuterR - kIdleRingInnerR + 2;
  const float step = 4.0f;
  for (float a = start_deg; a <= end_deg; a += step) {
    int x = 0;
    int y = 0;
    idleRingPoint(a, &x, &y);
    if (x - pad < *min_x) {
      *min_x = x - pad;
    }
    if (y - pad < *min_y) {
      *min_y = y - pad;
    }
    if (x + pad > *max_x) {
      *max_x = x + pad;
    }
    if (y + pad > *max_y) {
      *max_y = y + pad;
    }
  }
  int x = 0;
  int y = 0;
  idleRingPoint(end_deg, &x, &y);
  if (x - pad < *min_x) {
    *min_x = x - pad;
  }
  if (y - pad < *min_y) {
    *min_y = y - pad;
  }
  if (x + pad > *max_x) {
    *max_x = x + pad;
  }
  if (y + pad > *max_y) {
    *max_y = y + pad;
  }
}

void blitIdleRingDirty(float start_deg, float end_deg) {
  if (end_deg <= start_deg) {
    return;
  }
  int min_x = config::kDisplayWidth;
  int min_y = config::kDisplayHeight;
  int max_x = 0;
  int max_y = 0;
  expandIdleRingDirty(start_deg, end_deg, &min_x, &min_y, &max_x, &max_y);
  if (min_x < 0) {
    min_x = 0;
  }
  if (min_y < 0) {
    min_y = 0;
  }
  if (max_x >= config::kDisplayWidth) {
    max_x = config::kDisplayWidth - 1;
  }
  if (max_y >= config::kDisplayHeight) {
    max_y = config::kDisplayHeight - 1;
  }
  blitDetailRegion(static_cast<int16_t>(min_x), static_cast<int16_t>(min_y),
                   static_cast<int16_t>(max_x - min_x + 1),
                   static_cast<int16_t>(max_y - min_y + 1));
}

int idleCountdownRemainingDeg(unsigned long now_ms) {
  if (!s_idle_countdown_active || s_idle_countdown_timeout_ms == 0) {
    return 0;
  }
  const unsigned long elapsed = now_ms - s_idle_countdown_started_ms;
  if (elapsed >= s_idle_countdown_timeout_ms) {
    return 0;
  }
  const float remaining =
      1.0f - static_cast<float>(elapsed) / static_cast<float>(s_idle_countdown_timeout_ms);
  int deg = static_cast<int>(lroundf(remaining * 360.0f));
  if (deg < 0) {
    deg = 0;
  }
  if (deg > 360) {
    deg = 360;
  }
  // Snap to the draw lattice so erase sectors hit the same pixels as paint.
  deg = (deg / kIdleRingDegStep) * kIdleRingDegStep;
  return deg;
}

/** Paint current remaining ring into the sprite (no panel blit). */
void paintIdleCountdownRingSprite(unsigned long now_ms) {
  if (!s_detail_sprite_ready) {
    return;
  }
  // Caller has just painted content on a cleared canvas; rim is empty.
  const int rem = idleCountdownRemainingDeg(now_ms);
  if (s_idle_countdown_active && rem > 0) {
    drawIdleRingArc(0.0f, static_cast<float>(rem), idleRingAccentColor());
    s_idle_ring_drawn_active = true;
    s_idle_ring_drawn_deg = rem;
  } else {
    s_idle_ring_drawn_active = false;
    s_idle_ring_drawn_deg = 0;
  }
}

/** Incremental rim update + panel blit (for tick animation). */
void tickIdleCountdownRing(unsigned long now_ms) {
  if (!s_detail_sprite_ready) {
    return;
  }
  const int rem = idleCountdownRemainingDeg(now_ms);
  const bool want = s_idle_countdown_active && rem > 0;
  const uint16_t accent = idleRingAccentColor();

  if (!want) {
    if (s_idle_ring_drawn_active && s_idle_ring_drawn_deg > 0) {
      repaintIdleRing(0, accent);
      blitIdleRingDirty(0.0f, static_cast<float>(s_idle_ring_drawn_deg));
    }
    s_idle_ring_drawn_active = false;
    s_idle_ring_drawn_deg = 0;
    return;
  }

  if (!s_idle_ring_drawn_active) {
    repaintIdleRing(rem, accent);
    blitIdleRingDirty(0.0f, static_cast<float>(rem));
    s_idle_ring_drawn_active = true;
    s_idle_ring_drawn_deg = rem;
    return;
  }

  if (rem == s_idle_ring_drawn_deg) {
    return;
  }

  repaintIdleRing(rem, accent);
  blitIdleRingDirty(static_cast<float>(std::min(rem, s_idle_ring_drawn_deg)),
                    static_cast<float>(std::max(rem, s_idle_ring_drawn_deg)));
  s_idle_ring_drawn_deg = rem;
}

uint8_t s_order[services::adsb::kMaxAircraft];
size_t s_order_count = 0;
size_t s_sel = 0;
using PlaneArray = services::adsb::Aircraft[services::adsb::kMaxAircraft];
FS_BIG_STATIC(PlaneArray, s_planes)
#define s_planes FS_BIG_STATIC_REF(s_planes)
size_t s_plane_count = 0;

char s_recent_enrich_redraw_callsign[16] = "";
unsigned long s_recent_enrich_redraw_ms = 0;

float aircraftDistKm(const services::adsb::Aircraft& ac) {
  float dx = 0.0f;
  float dy = 0.0f;
  float dist = 0.0f;
  geo::localOffsetKm(services::map_center::latitude(), services::map_center::longitude(),
                     ac.lat, ac.lon, &dx, &dy, &dist);
  return dist;
}

void latLonToScreen(float lat, float lon, int* out_x, int* out_y) {
  const float outer_km = radar::scaleActive().label_km;
  const float px_per_km =
      static_cast<float>(radar::kGridOuterRadius) / outer_km;
  float dx_km = 0.0f;
  float dy_km = 0.0f;
  float dist_km = 0.0f;
  geo::localOffsetKm(services::map_center::latitude(), services::map_center::longitude(),
                     lat, lon, &dx_km, &dy_km, &dist_km);
  *out_x = radar::kCenterX + static_cast<int>(lroundf(dx_km * px_per_km));
  *out_y = radar::kCenterY - static_cast<int>(lroundf(dy_km * px_per_km));
}

int circleHalfWidthAtRow(int row_y, int row_h) {
  if (kCircleRadius <= 0 || row_h <= 0) {
    return 0;
  }
  const int row_center_y = row_y + row_h / 2;
  const int dy = row_center_y - kCenterY;
  if (std::abs(dy) >= kCircleRadius) {
    return 0;
  }
  const float half =
      std::sqrt(static_cast<float>(kCircleRadius * kCircleRadius - dy * dy));
  const int usable = static_cast<int>(half) - kTextPadPx;
  return usable > 0 ? usable : 0;
}

void fitLineToWidth(char* text, size_t len, UiTextStyle style, int max_width_px) {
  if (max_width_px <= 0 || text[0] == '\0') {
    return;
  }
  displayFontApply(tft, style);
  if (tft.textWidth(text) <= max_width_px) {
    return;
  }
  char original[96];
  strncpy(original, text, sizeof(original) - 1);
  original[sizeof(original) - 1] = '\0';
  const size_t raw_len = strlen(original);
  for (size_t n = raw_len; n > 0; --n) {
    snprintf(text, len, "%.*s...", static_cast<int>(n), original);
    if (tft.textWidth(text) <= max_width_px) {
      return;
    }
  }
  strncpy(text, "...", len);
  text[len - 1] = '\0';
}

bool nextWrappedLine(const char** cursor, char* line, size_t line_len, UiTextStyle style,
                     int max_width_px, bool last_line) {
  if (cursor == nullptr || line_len == 0) {
    return false;
  }
  const char* p = *cursor;
  while (*p == ' ') {
    ++p;
  }
  if (*p == '\0') {
    return false;
  }

  line[0] = '\0';
  displayFontApply(tft, style);

  if (last_line) {
    strncpy(line, p, line_len - 1);
    line[line_len - 1] = '\0';
    fitLineToWidth(line, line_len, style, max_width_px);
    *cursor = p + strlen(p);
    return line[0] != '\0';
  }

  while (*p != '\0') {
    const char* word_start = p;
    while (*p != '\0' && *p != ' ') {
      ++p;
    }
    const size_t word_len = static_cast<size_t>(p - word_start);

    char trial[64];
    if (line[0] == '\0') {
      snprintf(trial, sizeof(trial), "%.*s", static_cast<int>(word_len), word_start);
    } else {
      snprintf(trial, sizeof(trial), "%s %.*s", line,
               static_cast<int>(word_len), word_start);
    }

    if (tft.textWidth(trial) <= max_width_px) {
      strncpy(line, trial, line_len - 1);
      line[line_len - 1] = '\0';
      while (*p == ' ') {
        ++p;
      }
      continue;
    }

    if (line[0] != '\0') {
      *cursor = word_start;
      return true;
    }

    for (size_t n = word_len; n > 0; --n) {
      snprintf(trial, sizeof(trial), "%.*s", static_cast<int>(n), word_start);
      if (tft.textWidth(trial) <= max_width_px) {
        strncpy(line, trial, line_len - 1);
        line[line_len - 1] = '\0';
        *cursor = word_start + n;
        return true;
      }
    }

    line[0] = word_start[0];
    line[1] = '\0';
    *cursor = word_start + 1;
    return true;
  }

  *cursor = p;
  return line[0] != '\0';
}

int wrappedLineCount(const char* text, UiTextStyle style, int start_y, int line_h,
                     int max_lines) {
  if (text == nullptr || text[0] == '\0') {
    return 1;
  }

  const char* cursor = text;
  char line[64];
  int count = 0;
  int y = start_y;

  while (count < max_lines) {
    const int max_w = circleHalfWidthAtRow(y, line_h) * 2;
    if (max_w <= 0) {
      break;
    }
    const bool last_line = count + 1 >= max_lines;
    if (!nextWrappedLine(&cursor, line, sizeof(line), style, max_w, last_line)) {
      break;
    }
    ++count;
    y += line_h + kLineGap;
    if (*cursor == '\0') {
      break;
    }
  }

  return count > 0 ? count : 1;
}

void drawCenterWrapped(const char* text, int* y, UiTextStyle style, uint16_t fg, uint16_t bg,
                       int max_lines) {
  displayFontApply(detailGfx(), style);
  const int line_h = displayFontHeight(tft, style);
  const char* cursor = text;
  char line[64];

  detailGfx().setTextDatum(TextDatum::TopCenter);
  detailGfx().setTextColor(fg, bg);

  for (int i = 0; i < max_lines; ++i) {
    const int max_w = circleHalfWidthAtRow(*y, line_h) * 2;
    if (max_w <= 0) {
      break;
    }
    const bool last_line = i + 1 >= max_lines;
    if (!nextWrappedLine(&cursor, line, sizeof(line), style, max_w, last_line)) {
      break;
    }
    detailGfx().drawString(line, kCenterX, *y);
    *y += line_h + kLineGap;
    if (*cursor == '\0') {
      break;
    }
  }
}

void drawCenterLine(const char* text, int* y, UiTextStyle style, uint16_t fg,
                    uint16_t bg) {
  displayFontApply(detailGfx(), style);
  const int h = displayFontHeight(tft, style);
  const int max_half_w = circleHalfWidthAtRow(*y, h);
  const int max_w = max_half_w * 2;

  char line[48];
  strncpy(line, text, sizeof(line) - 1);
  line[sizeof(line) - 1] = '\0';
  fitLineToWidth(line, sizeof(line), style, max_w);

  detailGfx().setTextDatum(TextDatum::TopCenter);
  detailGfx().setTextColor(fg, bg);
  detailGfx().drawString(line, kCenterX, *y);
  *y += h + kLineGap;
}

void redrawCenterLineAt(int y, const char* text, UiTextStyle style, uint16_t fg,
                        uint16_t bg) {
  if (!ensureDetailSprite()) {
    return;
  }
  displayFontApply(detailGfx(), style);
  const int h = displayFontHeight(tft, style);
  const int max_half_w = circleHalfWidthAtRow(y, h);
  const int max_w = max_half_w * 2;

  char line[48];
  strncpy(line, text, sizeof(line) - 1);
  line[sizeof(line) - 1] = '\0';
  fitLineToWidth(line, sizeof(line), style, max_w);

  if (max_w > 0) {
    detailGfx().fillRect(kCenterX - max_half_w, y, max_w, h, bg);
  }
  detailGfx().setTextDatum(TextDatum::TopCenter);
  detailGfx().setTextColor(fg, bg);
  detailGfx().drawString(line, kCenterX, y);
  if (max_w > 0) {
    blitDetailRegion(static_cast<int16_t>(kCenterX - max_half_w), static_cast<int16_t>(y),
                     static_cast<int16_t>(max_w), static_cast<int16_t>(h));
  }
}

void rebuildOrderByDistance() {
  s_plane_count = services::adsb::copyAircraftSnapshot(s_planes, services::adsb::kMaxAircraft);
  // Only planes the radar shows (hide filters), so next/previous skips hidden ones.
  size_t n = 0;
  for (size_t i = 0; i < s_plane_count; ++i) {
    if (!services::alert::hiddenOnRadar(s_planes[i])) {
      s_order[n++] = static_cast<uint8_t>(i);
    }
  }
  s_order_count = n;

  for (size_t i = 0; i + 1 < n; ++i) {
    for (size_t j = i + 1; j < n; ++j) {
      if (aircraftDistKm(s_planes[s_order[j]]) < aircraftDistKm(s_planes[s_order[i]])) {
        const uint8_t tmp = s_order[i];
        s_order[i] = s_order[j];
        s_order[j] = tmp;
      }
    }
  }
}

bool orderEntryInBounds(size_t order_idx) {
  return order_idx < s_order_count && s_order[order_idx] < s_plane_count;
}

void resyncOrderPreservingSelection() {
  char keep_callsign[sizeof(services::adsb::Aircraft::callsign)] = {};
  char keep_hex[sizeof(services::adsb::Aircraft::hex)] = {};
  if (orderEntryInBounds(s_sel)) {
    const services::adsb::Aircraft& ac = s_planes[s_order[s_sel]];
    if (ac.callsign[0] != '\0') {
      strncpy(keep_callsign, ac.callsign, sizeof(keep_callsign) - 1);
      keep_callsign[sizeof(keep_callsign) - 1] = '\0';
      memcpy(keep_hex, ac.hex, sizeof(keep_hex));
      keep_hex[sizeof(keep_hex) - 1] = '\0';
    }
  }

  rebuildOrderByDistance();

  if (keep_callsign[0] != '\0') {
    // Two planes can share a callsign (a flight school's "ASI98" on two airframes).
    // Keep the same airframe (hex), or stepping from one to the other snaps back to
    // the first and the next/previous gestures get stuck on that pair.
    size_t found = s_order_count;
    for (size_t i = 0; i < s_order_count; ++i) {
      if (!orderEntryInBounds(i)) {
        continue;
      }
      const services::adsb::Aircraft& ac = s_planes[s_order[i]];
      if (strcmp(ac.callsign, keep_callsign) != 0) {
        continue;
      }
      if (found == s_order_count) {
        found = i;  // same callsign: the fallback if the airframe is gone
      }
      if (strcmp(ac.hex, keep_hex) == 0) {
        found = i;
        break;
      }
    }
    if (found < s_order_count) {
      s_sel = found;
      if (config::kSerialTraceDebug) {
        Serial.printf("[detail] resync kept %s sel=%u/%u\n", keep_callsign,
                      static_cast<unsigned>(s_sel + 1), static_cast<unsigned>(s_order_count));
      }
      return;
    }
    if (config::kSerialTraceDebug) {
      Serial.printf("[detail] resync lost %s (off list)\n", keep_callsign);
    }
    s_sel = 0;
  }

  if (s_sel >= s_order_count && s_order_count > 0) {
    s_sel = 0;
  }
  if (keep_callsign[0] == '\0' && config::kSerialTraceDebug) {
    Serial.printf("[detail] resync planes=%u sel=%u\n",
                  static_cast<unsigned>(s_order_count),
                  static_cast<unsigned>(s_sel + 1));
  }
}

bool copySelectedAircraft(services::adsb::Aircraft* out) {
  if (out == nullptr || !orderEntryInBounds(s_sel)) {
    return false;
  }
  *out = s_planes[s_order[s_sel]];
  return true;
}

bool iataForIcao(const char* icao, char* iata_out) {
  if (icao == nullptr || icao[3] == '\0' || iata_out == nullptr) {
    return false;
  }
  for (size_t i = 0; i < data::airports::kIataCount; ++i) {
    data::airports::IataEntry entry;
    memcpy_P(&entry, &data::airports::kIataToIcao[i], sizeof(entry));
    if (entry.icao[0] == icao[0] && entry.icao[1] == icao[1] &&
        entry.icao[2] == icao[2] && entry.icao[3] == icao[3]) {
      iata_out[0] = entry.iata[0];
      iata_out[1] = entry.iata[1];
      iata_out[2] = entry.iata[2];
      iata_out[3] = '\0';
      return iata_out[0] != '\0';
    }
  }
  return false;
}

void routeDisplayCode(const char* route_code, char* out, size_t out_len) {
  if (out_len == 0) {
    return;
  }
  out[0] = '\0';
  if (route_code == nullptr || route_code[0] == '\0') {
    return;
  }

  char icao[5];
  if (services::airport::normalizeRouteCode(route_code, icao, sizeof(icao))) {
    char iata[4];
    if (iataForIcao(icao, iata)) {
      strncpy(out, iata, out_len - 1);
    } else {
      strncpy(out, icao, out_len - 1);
    }
    out[out_len - 1] = '\0';
    return;
  }

  strncpy(out, route_code, out_len - 1);
  out[out_len - 1] = '\0';
}

/** Route end as a short code (IATA, else ICAO) plus the city / airport name if known. */
void routeEndpoint(const char* route_code, char* code_out, size_t code_len, char* city_out,
                   size_t city_len) {
  if (code_len > 0) {
    code_out[0] = '\0';
  }
  if (city_len > 0) {
    city_out[0] = '\0';
  }
  if (route_code == nullptr || route_code[0] == '\0') {
    return;
  }
  routeDisplayCode(route_code, code_out, code_len);
  char name[data::airports::kMaxNameLen + 1];
  if (city_len > 0 && services::airport::lookupName(route_code, name, sizeof(name))) {
    strncpy(city_out, name, city_len - 1);
    city_out[city_len - 1] = '\0';
  }
}

void formatDistanceShort(float km, char* out, size_t out_len) {
  float v = km;
  const char* unit = "km";
  switch (radar::distanceUnit()) {
    case radar::DistanceUnit::StatuteMile:
      v = km / radar::kStatuteMileKm;
      unit = "mi";
      break;
    case radar::DistanceUnit::NauticalMile:
      v = km / radar::kNauticalMileKm;
      unit = "nm";
      break;
    default:
      break;
  }
  if (v < 9.95f) {
    snprintf(out, out_len, "%.1f %s", static_cast<double>(v), unit);
  } else {
    snprintf(out, out_len, "%d %s", static_cast<int>(lroundf(v)), unit);
  }
}

void formatAltitudeShort(const services::adsb::Aircraft& ac, char* out, size_t out_len) {
  char raw[20];
  radar::formatAltitudeDisplay(ac.alt, raw, sizeof(raw));
  if (raw[0] == '\0') {
    strncpy(out, "-", out_len - 1);
    out[out_len - 1] = '\0';
    return;
  }
  int v = 0;
  char unit[8] = {};
  if (sscanf(raw, "%d %7s", &v, unit) == 2 && v >= 1000) {
    snprintf(out, out_len, "%d,%03d %s", v / 1000, v % 1000, unit);
    return;
  }
  strncpy(out, raw, out_len - 1);
  out[out_len - 1] = '\0';
}

void formatSpeedShort(const services::adsb::Aircraft& ac, char* out, size_t out_len) {
  if (ac.gs_knots <= 0.5f) {
    strncpy(out, "-", out_len - 1);
    out[out_len - 1] = '\0';
    return;
  }
  switch (radar::distanceUnit()) {
    case radar::DistanceUnit::Km:
      snprintf(out, out_len, "%d km/h", static_cast<int>(lroundf(ac.gs_knots * radar::kKnotsToKmh)));
      break;
    case radar::DistanceUnit::StatuteMile:
      snprintf(out, out_len, "%d mph", static_cast<int>(lroundf(ac.gs_knots * radar::kKnotsToMph)));
      break;
    default:
      snprintf(out, out_len, "%d kt", static_cast<int>(lroundf(ac.gs_knots)));
      break;
  }
}

constexpr int kMetricColDx = ui::sc(116);
constexpr int kRouteCodeDx = ui::sc(80);
constexpr int kRouteArrowHalf = ui::sc(24);
constexpr int kRouteArrowHead = ui::sc(6);

/** Draw text centered at x, shrunk with an ellipsis to max_w. */
void drawCenteredAt(const char* text, int x, int y, int max_w, UiTextStyle style, uint16_t fg,
                    uint16_t bg) {
  if (text == nullptr || text[0] == '\0' || max_w <= 0) {
    return;
  }
  char line[48];
  strncpy(line, text, sizeof(line) - 1);
  line[sizeof(line) - 1] = '\0';
  fitLineToWidth(line, sizeof(line), style, max_w);
  displayFontApply(detailGfx(), style);
  detailGfx().setTextDatum(TextDatum::TopCenter);
  detailGfx().setTextColor(fg, bg);
  detailGfx().drawString(line, x, y);
}

/** Width allowed for a column centered dx from the middle on a row at y. */
int columnMaxWidth(int y, int h, int dx, int col_w) {
  const int half = circleHalfWidthAtRow(y, h);
  const int edge_room = 2 * (half - dx);
  return edge_room < col_w ? edge_room : col_w;
}

/**
 * DISTANCE / ALTITUDE / SPEED: small labels over larger values, three columns. The side
 * columns slide inward when the round edge is close, so values are not clipped.
 */
void drawMetrics(const char* dist, const char* alt, const char* speed, int y_label,
                 int y_value) {
  static const char* const kLabels[3] = {"DISTANCE", "ALTITUDE", "SPEED"};
  const char* values[3] = {dist, alt, speed};
  const UiTextStyle label_style = fontSmall();
  const int label_h = displayFontHeight(tft, label_style);
  const int value_h = displayFontHeight(tft, displayFontBody());  // row height reserved
  const int half_label = circleHalfWidthAtRow(y_label, label_h);
  const int half_value = circleHalfWidthAtRow(y_value, value_h);
  const int half = half_label < half_value ? half_label : half_value;
  const int pad = ui::sc(4);
  // A little tighter than before: tabular digits are wider than "1"-heavy proportional
  // numbers, and the values should keep the large size where they did.
  const int gap = ui::sc(6);

  // Values step down a size when the three columns don't fit low in the circle
  // (e.g. "288 mph" next to "36,000 ft").
  // Tabular digits: the live values keep their width as they tick.
  const UiTextStyle candidates[3] = {displayFontTabular(displayFontBody()),
                                     displayFontTabular(displayFontTag()),
                                     displayFontTabular(displayFontDetail())};
  UiTextStyle value_style = candidates[0];
  int widths[3];
  for (const UiTextStyle& style : candidates) {
    value_style = style;
    for (int i = 0; i < 3; ++i) {
      const int lw = displayFontWidth(tft, label_style, kLabels[i]);
      const int vw = displayFontWidth(tft, value_style, values[i]);
      widths[i] = lw > vw ? lw : vw;
    }
    // The middle column stays centered, so each side must fit in its own half.
    const int side = widths[0] > widths[2] ? widths[0] : widths[2];
    if ((widths[1] + 1) / 2 + gap + side <= half - pad) {
      break;
    }
  }
  int dxs[3] = {0, 0, 0};
  int max_ws[3] = {widths[1], 0, 0};
  for (int i = 0; i < 3; i += 2) {
    int dx = half - pad - (widths[i] + 1) / 2;
    if (dx > kMetricColDx) {
      dx = kMetricColDx;
    }
    const int min_dx = (widths[1] + 1) / 2 + gap + (widths[i] + 1) / 2;
    if (dx < min_dx) {
      dx = min_dx;
    }
    dxs[i] = i == 0 ? -dx : dx;
    max_ws[i] = 2 * (half - pad - dx);
  }
  max_ws[1] = 2 * (dxs[2] - gap) - widths[2];
  if (max_ws[1] < widths[1]) {
    max_ws[1] = widths[1];
  }
  for (int i = 0; i < 3; ++i) {
    drawCenteredAt(kLabels[i], kCenterX + dxs[i], y_label, max_ws[i], label_style,
                   detailMuted(), detailBg());
    drawCenteredAt(values[i], kCenterX + dxs[i], y_value, max_ws[i], value_style, detailFg(),
                   detailBg());
  }
}

/** "LHR  ->  BOS" in large codes with a drawn arrow, city names underneath. */
void drawRouteRow(const char* origin, const char* dest, const char* origin_city,
                  const char* dest_city, int y, int city_y) {
  const UiTextStyle code_style = fontRoute();
  const int code_h = displayFontHeight(tft, code_style);
  const int code_w = 2 * (kRouteCodeDx - kRouteArrowHalf) - ui::sc(6);
  drawCenteredAt(origin[0] != '\0' ? origin : "?", kCenterX - kRouteCodeDx, y, code_w,
                 code_style, detailFg(), detailBg());
  drawCenteredAt(dest[0] != '\0' ? dest : "?", kCenterX + kRouteCodeDx, y, code_w, code_style,
                 detailFg(), detailBg());

  // Arrow, vertically on the capital letters' middle.
  const int ay = y + (code_h * 9) / 20;
  const int x0 = kCenterX - kRouteArrowHalf;
  const int x1 = kCenterX + kRouteArrowHalf;
  const int t = ui::sc(1);
  const uint16_t arrow = detailMuted();
  detailGfx().fillRect(static_cast<int16_t>(x0), static_cast<int16_t>(ay - t),
                       static_cast<int16_t>(x1 - kRouteArrowHead - x0),
                       static_cast<int16_t>(2 * t + 1), arrow);
  detailGfx().fillTriangle(static_cast<int16_t>(x1), static_cast<int16_t>(ay),
                           static_cast<int16_t>(x1 - 2 * kRouteArrowHead),
                           static_cast<int16_t>(ay - kRouteArrowHead),
                           static_cast<int16_t>(x1 - 2 * kRouteArrowHead),
                           static_cast<int16_t>(ay + kRouteArrowHead), arrow);

  if (city_y < 0) {
    return;
  }
  const UiTextStyle city_style = fontSmall();
  const int city_h = displayFontHeight(tft, city_style);
  const int city_w = columnMaxWidth(city_y, city_h, kRouteCodeDx, 2 * kRouteCodeDx - ui::sc(10));
  drawCenteredAt(origin_city, kCenterX - kRouteCodeDx, city_y, city_w, city_style,
                 detailMuted(), detailBg());
  drawCenteredAt(dest_city, kCenterX + kRouteCodeDx, city_y, city_w, city_style, detailMuted(),
                 detailBg());
}

void formatTypeLine(const services::adsb::Aircraft& ac, char* out, size_t out_len) {
  if (ac.type[0] == '\0') {
    strncpy(out, "-", out_len - 1);
    out[out_len - 1] = '\0';
    return;
  }
  if (services::aircraft_type::lookupDescription(ac.type, out, out_len)) {
    return;
  }
  strncpy(out, ac.type, out_len - 1);
  out[out_len - 1] = '\0';
}

constexpr int kTypeMaxLines = 2;
constexpr int kFailsafeMaxLines = 3;
constexpr char kFetchingDetails[] = "Looking up flight...";
// Shown when the route / photo lookups are still running after 30 s (slow or no
// internet). It used to read "Data fetch took too long, please try again in a few
// seconds": an error, and an instruction the owner can't act on (the page retries).
constexpr char kEnrichFailsafeMsg[] = "Still looking up this flight...";
constexpr char kNoApisEnabled[] = "No APIs Enabled";
constexpr char kAirlineUnknown[] = "Airline unknown";
constexpr char kRouteUnknown[] = "Route unknown";
constexpr unsigned long kNoApisAlternateMs = 1000UL;

enum class EnrichFieldPlaceholder : uint8_t { None, Fetching };

bool alternateNoApisAirline(const services::adsb::Aircraft& ac) {
  return !services::route::liveRouteApiAvailable() && ac.airline[0] == '\0';
}

bool alternateNoApisRoute(const services::adsb::Aircraft& ac) {
  return !services::route::liveRouteApiAvailable() && ac.route_origin[0] == '\0' &&
         ac.route_dest[0] == '\0';
}

uint8_t noApisAlternatePhase(unsigned long now_ms) {
  // Steady text: flashing "No APIs Enabled" every second read as an error to a
  // non-technical owner. Phase 1 is always "Airline unknown" / "Route unknown".
  (void)now_ms;
  (void)kNoApisAlternateMs;
  return 1;
}

EnrichFieldPlaceholder enrichAirlinePlaceholder(const services::adsb::Aircraft& ac) {
  if (ac.airline[0] != '\0' || alternateNoApisAirline(ac)) {
    return EnrichFieldPlaceholder::None;
  }
  if (services::route::liveRouteApiAvailable() &&
      services::route::detailEnrichmentInFlight(ac.callsign)) {
    return EnrichFieldPlaceholder::Fetching;
  }
  return EnrichFieldPlaceholder::None;
}

EnrichFieldPlaceholder enrichRoutePlaceholder(const services::adsb::Aircraft& ac) {
  if (ac.route_origin[0] != '\0' || ac.route_dest[0] != '\0' || alternateNoApisRoute(ac)) {
    return EnrichFieldPlaceholder::None;
  }
  if (services::route::liveRouteApiAvailable() &&
      services::route::detailEnrichmentInFlight(ac.callsign)) {
    return EnrichFieldPlaceholder::Fetching;
  }
  return EnrichFieldPlaceholder::None;
}

uint16_t fetchingDetailColor() { return tft.color565(255, 200, 0); }

uint16_t noApisDetailColor() { return tft.color565(255, 80, 80); }

const char* alternateNoApisAirlineText(unsigned long now_ms) {
  return noApisAlternatePhase(now_ms) == 0 ? kNoApisEnabled : kAirlineUnknown;
}

const char* alternateNoApisRouteText(unsigned long now_ms) {
  return noApisAlternatePhase(now_ms) == 0 ? kNoApisEnabled : kRouteUnknown;
}

uint16_t alternateNoApisAirlineColor(unsigned long now_ms, uint16_t route_fg) {
  return noApisAlternatePhase(now_ms) == 0 ? noApisDetailColor() : route_fg;
}

uint16_t alternateNoApisRouteColor(unsigned long now_ms, uint16_t route_fg) {
  return noApisAlternatePhase(now_ms) == 0 ? noApisDetailColor() : route_fg;
}

void drawEnrichPlaceholder(const char* text, int* y, UiTextStyle style,
                           EnrichFieldPlaceholder placeholder, uint16_t bg) {
  if (placeholder != EnrichFieldPlaceholder::Fetching || text[0] == '\0') {
    return;
  }
  drawCenterLine(text, y, style, fetchingDetailColor(), bg);
}

struct FlightDetailStrings {
  char callsign[16];
  char caption[40];     // "Aircraft", the class ("Helicopter") or a notable label
  bool caption_notable;
  char airline[32];     // airline, registration for GA, or empty
  bool airline_known;   // gold when a real airline name, muted otherwise
  char route_origin[20];  // display code (IATA, else ICAO)
  char route_dest[20];
  char origin_city[data::airports::kMaxNameLen + 1];
  char dest_city[data::airports::kMaxNameLen + 1];
  char type[data::icao_types::kMaxNameLen + 1];
  char dist[16];
  char alt[20];
  char speed[20];
  char index_line[24];
};

struct FlightDetailLayout {
  int y_caption = 0;
  int y_start = 0;  // callsign
  int y_airline = 0;
  int y_type = 0;
  int y_logo = 0;
  int y_photo = 0;
  int y_photo_credit = 0;
  int y_metric_label = 0;
  int y_alt = 0;  // metric values row
  int y_route = 0;
  int y_route_city = -1;
  int y_index = 0;
  int type_lines = 1;
  int logo_h = 0;
  int photo_h = 0;
  int photo_credit_h = 0;
  bool show_airline = false;
};

struct FlightDetailSnapshot {
  bool valid = false;
  size_t sel = 0;
  size_t order_count = 0;
  EnrichFieldPlaceholder airline_placeholder = EnrichFieldPlaceholder::None;
  EnrichFieldPlaceholder route_placeholder = EnrichFieldPlaceholder::None;
  bool alternate_no_apis_airline = false;
  bool alternate_no_apis_route = false;
  uint8_t no_apis_alt_phase = 0;
  FlightDetailStrings text = {};
  FlightDetailLayout layout = {};
};

FlightDetailSnapshot s_snapshot;
FlightDetailStrings s_draw_strings;
FlightDetailLayout s_draw_layout;

/** True when a and b match ignoring dashes and case ("G-ULZE" vs "GULZE"). */
bool sameIgnoringDash(const char* a, const char* b) {
  while (true) {
    while (*a == '-') {
      ++a;
    }
    while (*b == '-') {
      ++b;
    }
    if (*a == '\0' || *b == '\0') {
      return *a == *b;
    }
    if (toupper(static_cast<unsigned char>(*a)) != toupper(static_cast<unsigned char>(*b))) {
      return false;
    }
    ++a;
    ++b;
  }
}

void populateFlightDetailStrings(const services::adsb::Aircraft& ac,
                                 FlightDetailStrings* out) {
  if (ac.callsign[0] != '\0') {
    strncpy(out->callsign, ac.callsign, sizeof(out->callsign) - 1);
    out->callsign[sizeof(out->callsign) - 1] = '\0';
  } else if (ac.registration[0] != '\0') {
    strncpy(out->callsign, ac.registration, sizeof(out->callsign) - 1);
    out->callsign[sizeof(out->callsign) - 1] = '\0';
  } else {
    strncpy(out->callsign, "-", sizeof(out->callsign) - 1);
  }

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  const char* notable = services::alert::notableLabel(ac);
#else
  const char* notable = nullptr;
#endif
  const services::alert::TrafficClass cls = services::alert::trafficClass(ac);
  out->caption_notable = notable != nullptr;
  const char* caption = notable;
  if (caption == nullptr) {
    switch (cls) {
      case services::alert::TrafficClass::Private:
        caption = "Private aircraft";
        break;
      case services::alert::TrafficClass::Helicopter:
        caption = "Helicopter";
        break;
      case services::alert::TrafficClass::Military:
        caption = "Military aircraft";
        break;
      default:
        caption = "Aircraft";
        break;
    }
  }
  strncpy(out->caption, caption, sizeof(out->caption) - 1);
  out->caption[sizeof(out->caption) - 1] = '\0';

  out->airline_known = ac.airline[0] != '\0';
  if (ac.airline[0] != '\0') {
    strncpy(out->airline, ac.airline, sizeof(out->airline) - 1);
  } else if (cls == services::alert::TrafficClass::Airline) {
    strncpy(out->airline, "Airline unknown", sizeof(out->airline) - 1);
  } else if (ac.registration[0] != '\0' && !sameIgnoringDash(ac.registration, out->callsign)) {
    // Non-airline traffic: the tail number is more useful than "no airline".
    strncpy(out->airline, ac.registration, sizeof(out->airline) - 1);
  } else {
    out->airline[0] = '\0';
  }
  out->airline[sizeof(out->airline) - 1] = '\0';

  switch (cls) {
    case services::alert::TrafficClass::Airline:
      s_route_unknown_text = "Route unknown";
      break;
    case services::alert::TrafficClass::Military:
      s_route_unknown_text = "No route (military)";
      break;
    case services::alert::TrafficClass::Helicopter:
      s_route_unknown_text = "No route (helicopter)";
      break;
    default:
      s_route_unknown_text = "No route (private flight)";
      break;
  }

  routeEndpoint(ac.route_origin, out->route_origin, sizeof(out->route_origin), out->origin_city,
                sizeof(out->origin_city));
  routeEndpoint(ac.route_dest, out->route_dest, sizeof(out->route_dest), out->dest_city,
                sizeof(out->dest_city));
  formatTypeLine(ac, out->type, sizeof(out->type));
  formatDistanceShort(aircraftDistKm(ac), out->dist, sizeof(out->dist));
  formatAltitudeShort(ac, out->alt, sizeof(out->alt));
  formatSpeedShort(ac, out->speed, sizeof(out->speed));
#if !FLIGHTSCNR_HAS_ENCODER
  // Touch-only (4C): arrows hint that the left / right half steps back / forward.
  snprintf(out->index_line, sizeof(out->index_line), s_order_count > 1 ? "<   %u / %u   >" : "%u / %u",
           static_cast<unsigned>(s_sel + 1), static_cast<unsigned>(s_order_count));
#else
  snprintf(out->index_line, sizeof(out->index_line), "%u / %u",
           static_cast<unsigned>(s_sel + 1), static_cast<unsigned>(s_order_count));
#endif
}

void resolveAirlineIcao(const services::adsb::Aircraft& ac, char* out, size_t out_len) {
  if (out_len == 0) {
    return;
  }
  out[0] = '\0';
  if (ac.airline_icao[0] != '\0') {
    strncpy(out, ac.airline_icao, out_len - 1);
    out[out_len - 1] = '\0';
    return;
  }
  services::airline::resolveIcaoFromCallsign(ac.callsign, ac.callsign[0] != '\0', out,
                                             out_len);
}

constexpr int kCaptionGap = ui::sc(5);
constexpr int kArtGap = ui::sc(9);
constexpr int kMetricLabelGap = ui::sc(1);
constexpr int kRouteGap = ui::sc(10);
constexpr int kRouteCityGap = ui::sc(1);
constexpr int kIndexGap = ui::sc(8);
/** Tallest card that still clears the round edge at the top and bottom. */
constexpr int kMaxBlockH = 2 * kCircleRadiusConst - 2 * ui::sc(22);

/**
 * Card layout, top to bottom: caption, callsign, airline, type, (fail-safe note),
 * photo or logo, metric labels + values, route row (+ cities), index. The whole block
 * is centered vertically; each element's y is stored so partial redraws hit it exactly.
 */
void computeFlightDetailLayout(const FlightDetailStrings& s, int logo_h, int photo_h,
                               int photo_credit_h, bool show_airline, bool route_as_codes,
                               bool failsafe, FlightDetailLayout* layout) {
  const int caption_h = displayFontHeight(tft, displayFontScale());
  const int callsign_h = displayFontHeight(tft, displayFontTitle());
  const int body_h = displayFontHeight(tft, displayFontBody());
  const int detail_h = displayFontHeight(tft, displayFontDetail());
  const int small_h = displayFontHeight(tft, fontSmall());
  const int route_h = route_as_codes ? displayFontHeight(tft, fontRoute()) : body_h;
  bool cities = route_as_codes && (s.origin_city[0] != '\0' || s.dest_city[0] != '\0');
  bool caption = true;

  int art_h = 0;
  if (photo_h > 0) {
    art_h = photo_h + (photo_credit_h > 0 ? kPhotoCreditGap + photo_credit_h : 0);
  } else if (logo_h > 0) {
    art_h = logo_h;
  }
  layout->logo_h = photo_h > 0 ? 0 : logo_h;
  layout->photo_h = photo_h;
  layout->photo_credit_h = photo_h > 0 ? photo_credit_h : 0;
  layout->show_airline = show_airline;

  // Gaps between sections; a very tall card (under the Home button) tightens them.
  int art_gap = kArtGap;
  int route_gap = kRouteGap;
  int index_gap = kIndexGap;

  auto place = [&](int y0, int type_lines, int failsafe_lines) -> int {
    int y = y0;
    layout->y_caption = caption ? y : -1;
    if (caption) {
      y += caption_h + kCaptionGap;
    }
    layout->y_start = y;
    y += callsign_h + kLineGap;
    layout->y_airline = y;
    if (show_airline) {
      y += body_h + kLineGap;
    }
    layout->y_type = y;
    y += type_lines * (detail_h + kLineGap);
    y += failsafe_lines * (detail_h + kLineGap);
    if (art_h > 0) {
      y += art_gap - kLineGap;
      layout->y_photo = y;
      layout->y_logo = y;
      layout->y_photo_credit = y + photo_h + kPhotoCreditGap;
      y += art_h;
    }
    y += art_gap;
    layout->y_metric_label = y;
    y += small_h + kMetricLabelGap;
    layout->y_alt = y;
    y += body_h + route_gap;
    layout->y_route = y;
    y += route_h;
    layout->y_route_city = -1;
    if (cities) {
      y += kRouteCityGap;
      layout->y_route_city = y;
      y += small_h;
    }
    y += index_gap;
    layout->y_index = y;
    y += small_h;
    return y - y0;
  };

  // Centered on the screen; with the Home button, lifted just enough to clear it.
  const int max_block_h = kHomeButton ? kHomeContentBottom - kHomeContentTop : kMaxBlockH;
  auto centeredTop = [&](int total_h) {
    int y0 = kCenterY - total_h / 2;
    if (kHomeButton && y0 + total_h > kHomeContentBottom) {
      y0 = kHomeContentBottom - total_h;
    }
    return y0 < kBezelInsetPx ? kBezelInsetPx : y0;
  };

  int type_lines = 1;
  int failsafe_lines = failsafe ? 2 : 0;
  int y0 = centeredTop(place(0, type_lines, failsafe_lines));
  place(y0, type_lines, failsafe_lines);
  type_lines = wrappedLineCount(s.type, displayFontDetail(), layout->y_type, detail_h,
                                kTypeMaxLines);
  if (failsafe) {
    failsafe_lines = wrappedLineCount(kEnrichFailsafeMsg, displayFontDetail(),
                                      layout->y_type + type_lines * (detail_h + kLineGap),
                                      detail_h, kFailsafeMaxLines);
  }
  // Too tall for the round screen: drop optional lines until it fits. A notable
  // label stays, since it is the reason the plane is interesting.
  if (place(0, type_lines, failsafe_lines) > max_block_h) {
    cities = false;
  }
  if (place(0, type_lines, failsafe_lines) > max_block_h) {
    type_lines = 1;
  }
  if (place(0, type_lines, failsafe_lines) > max_block_h && !s.caption_notable) {
    caption = false;
  }
  if (kHomeButton && place(0, type_lines, failsafe_lines) > max_block_h) {
    art_gap = ui::sc(5);
    route_gap = ui::sc(6);
    index_gap = ui::sc(4);
  }
  layout->type_lines = type_lines;
  y0 = centeredTop(place(0, type_lines, failsafe_lines));
  place(y0, type_lines, failsafe_lines);
}

bool snapshotStaticMatches(const FlightDetailStrings& s, const FlightDetailLayout& layout,
                           EnrichFieldPlaceholder airline_placeholder,
                           EnrichFieldPlaceholder route_placeholder,
                           bool alternate_no_apis_airline, bool alternate_no_apis_route,
                           uint8_t no_apis_alt_phase) {
  (void)no_apis_alt_phase;
  if (!s_snapshot.valid) {
    return false;
  }
  if (layout.logo_h != s_snapshot.layout.logo_h ||
      layout.y_logo != s_snapshot.layout.y_logo ||
      layout.photo_h != s_snapshot.layout.photo_h ||
      layout.y_photo != s_snapshot.layout.y_photo ||
      layout.y_alt != s_snapshot.layout.y_alt ||
      layout.y_route != s_snapshot.layout.y_route ||
      layout.y_route_city != s_snapshot.layout.y_route_city ||
      layout.y_index != s_snapshot.layout.y_index ||
      layout.show_airline != s_snapshot.layout.show_airline) {
    return false;
  }
  if (strcmp(s.caption, s_snapshot.text.caption) != 0) {
    return false;
  }
  if (airline_placeholder != s_snapshot.airline_placeholder ||
      route_placeholder != s_snapshot.route_placeholder) {
    return false;
  }
  if (alternate_no_apis_airline != s_snapshot.alternate_no_apis_airline ||
      alternate_no_apis_route != s_snapshot.alternate_no_apis_route) {
    return false;
  }
  if (strcmp(s.callsign, s_snapshot.text.callsign) != 0 ||
      strcmp(s.type, s_snapshot.text.type) != 0) {
    return false;
  }
  if (alternate_no_apis_airline || alternate_no_apis_route) {
    return true;
  }
  if (airline_placeholder == EnrichFieldPlaceholder::Fetching ||
      route_placeholder == EnrichFieldPlaceholder::Fetching) {
    return true;
  }
  return strcmp(s.airline, s_snapshot.text.airline) == 0 &&
         strcmp(s.route_origin, s_snapshot.text.route_origin) == 0 &&
         strcmp(s.route_dest, s_snapshot.text.route_dest) == 0;
}

void updateSnapshotSelectionIndex(const FlightDetailStrings& s) {
  if (!s_snapshot.valid) {
    return;
  }
  s_snapshot.sel = s_sel;
  strncpy(s_snapshot.text.index_line, s.index_line, sizeof(s_snapshot.text.index_line) - 1);
  s_snapshot.text.index_line[sizeof(s_snapshot.text.index_line) - 1] = '\0';
}

void saveSnapshot(const FlightDetailStrings& s, const FlightDetailLayout& layout,
                  EnrichFieldPlaceholder airline_placeholder,
                  EnrichFieldPlaceholder route_placeholder,
                  bool alternate_no_apis_airline, bool alternate_no_apis_route,
                  uint8_t no_apis_alt_phase) {
  s_snapshot.valid = true;
  s_snapshot.sel = s_sel;
  s_snapshot.order_count = s_order_count;
  s_snapshot.airline_placeholder = airline_placeholder;
  s_snapshot.route_placeholder = route_placeholder;
  s_snapshot.alternate_no_apis_airline = alternate_no_apis_airline;
  s_snapshot.alternate_no_apis_route = alternate_no_apis_route;
  s_snapshot.no_apis_alt_phase = no_apis_alt_phase;
  s_snapshot.text = s;
  s_snapshot.layout = layout;
}

void tickNoApisAlternateLabels(unsigned long now_ms) {
  if (!s_snapshot.valid) {
    return;
  }
  if (!s_snapshot.alternate_no_apis_airline && !s_snapshot.alternate_no_apis_route) {
    return;
  }

  const uint8_t phase = noApisAlternatePhase(now_ms);
  if (phase == s_snapshot.no_apis_alt_phase) {
    return;
  }

  const uint16_t bg = detailBg();
  const uint16_t route_fg = detailMuted();
  const UiTextStyle body_style = displayFontBody();

  if (s_snapshot.alternate_no_apis_airline) {
    const char* text = alternateNoApisAirlineText(now_ms);
    redrawCenterLineAt(s_snapshot.layout.y_airline, text, body_style,
                       alternateNoApisAirlineColor(now_ms, route_fg), bg);
    strncpy(s_snapshot.text.airline, text, sizeof(s_snapshot.text.airline) - 1);
    s_snapshot.text.airline[sizeof(s_snapshot.text.airline) - 1] = '\0';
  }
  if (s_snapshot.alternate_no_apis_route) {
    const char* text = alternateNoApisRouteText(now_ms);
    redrawCenterLineAt(s_snapshot.layout.y_route, text, body_style,
                       alternateNoApisRouteColor(now_ms, route_fg), bg);
    strncpy(s_snapshot.text.route_origin, text, sizeof(s_snapshot.text.route_origin) - 1);
    s_snapshot.text.route_origin[sizeof(s_snapshot.text.route_origin) - 1] = '\0';
    s_snapshot.text.route_dest[0] = '\0';
  }
  s_snapshot.no_apis_alt_phase = phase;
}

/** Layout inputs that depend on enrichment state and the photo / logo cache. */
void layoutForAircraft(const services::adsb::Aircraft& ac, const FlightDetailStrings& s,
                       EnrichFieldPlaceholder airline_placeholder,
                       EnrichFieldPlaceholder route_placeholder, bool alternate_airline,
                       bool alternate_route, const char* airline_icao,
                       FlightDetailLayout* layout) {
  const int photo_h = services::photo::imageHeight(ac.callsign);
  const char* photographer = services::photo::photographer(ac.callsign);
  const int photo_credit_h =
      (photo_h > 0 && photographer != nullptr && photographer[0] != '\0')
          ? displayFontHeight(tft, fontSmall())
          : 0;
  // Prefer the airframe photo over the airline logo when there is one.
  const int logo_h = photo_h > 0 ? 0 : services::airline::logoHeightForIcao(airline_icao);
  const bool show_airline = airline_placeholder == EnrichFieldPlaceholder::Fetching ||
                            alternate_airline || s.airline[0] != '\0';
  const bool route_as_codes = route_placeholder != EnrichFieldPlaceholder::Fetching &&
                              !alternate_route &&
                              (s.route_origin[0] != '\0' || s.route_dest[0] != '\0');
  computeFlightDetailLayout(s, logo_h, photo_h, photo_credit_h, show_airline, route_as_codes,
                            s_enrich_failsafe, layout);
}

/** Redraw only the live numbers (distance / altitude / speed) and the index line. */
void refreshLiveFields(const FlightDetailStrings& s) {
  const bool index_changed = strcmp(s.index_line, s_snapshot.text.index_line) != 0;
  const bool metrics_changed = strcmp(s.dist, s_snapshot.text.dist) != 0 ||
                               strcmp(s.alt, s_snapshot.text.alt) != 0 ||
                               strcmp(s.speed, s_snapshot.text.speed) != 0;
  updateSnapshotSelectionIndex(s);
  s_snapshot.order_count = s_order_count;
  if (!index_changed && !metrics_changed) {
    return;
  }
  if (!ensureDetailSprite()) {
    flightDetailDraw();
    return;
  }
  if (config::kSerialTraceDebug) {
    Serial.printf("[detail] refresh partial %s%s%s\n", s.callsign, index_changed ? " index" : "",
                  metrics_changed ? " metrics" : "");
  }
  if (index_changed) {
    redrawCenterLineAt(s_snapshot.layout.y_index, s.index_line, fontSmall(), detailHint(),
                       detailBg());
  }
  if (metrics_changed) {
    // Labels and values together: the side columns can shift when a value's width changes.
    const int y = s_snapshot.layout.y_metric_label;
    const int y_value = s_snapshot.layout.y_alt;
    const int h = y_value - y + displayFontHeight(tft, displayFontBody());
    // Same width drawMetrics may use, so the idle ring on the rim is left alone.
    const int half_l = circleHalfWidthAtRow(y, displayFontHeight(tft, fontSmall()));
    const int half_v = circleHalfWidthAtRow(y_value, displayFontHeight(tft, displayFontBody()));
    const int half = half_l < half_v ? half_l : half_v;
    detailGfx().fillRect(static_cast<int16_t>(kCenterX - half), static_cast<int16_t>(y),
                         static_cast<int16_t>(2 * half), static_cast<int16_t>(h), detailBg());
    drawMetrics(s.dist, s.alt, s.speed, y, y_value);
    blitDetailRegion(static_cast<int16_t>(kCenterX - half), static_cast<int16_t>(y),
                     static_cast<int16_t>(2 * half), static_cast<int16_t>(h));
    strncpy(s_snapshot.text.dist, s.dist, sizeof(s_snapshot.text.dist) - 1);
    strncpy(s_snapshot.text.alt, s.alt, sizeof(s_snapshot.text.alt) - 1);
    strncpy(s_snapshot.text.speed, s.speed, sizeof(s_snapshot.text.speed) - 1);
  }
}

}  // namespace

void flightDetailSelectClosest() {
  rebuildOrderByDistance();
  s_sel = 0;
  s_snapshot.valid = false;
}

void flightDetailSelectAtScreen(int16_t x, int16_t y) {
  rebuildOrderByDistance();
  if (s_order_count == 0) {
    s_snapshot.valid = false;
    return;
  }

  int best_i = 0;
  int best_d2 = INT32_MAX;
  const int pick_r2 = kTapPickRadiusPx * kTapPickRadiusPx;

  for (size_t i = 0; i < s_order_count; ++i) {
    if (!orderEntryInBounds(i)) {
      continue;
    }
    const services::adsb::Aircraft& ac = s_planes[s_order[i]];
    int sx = 0;
    int sy = 0;
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
    // Where the radar draws it: planes glide between polls (and the drawn spot
    // includes the Facing rotation). Falls back to the fix when it is not drawn.
    if (!radarDisplayDrawnPosition(ac, &sx, &sy)) {
      latLonToScreen(ac.lat, ac.lon, &sx, &sy);
    }
#else
    latLonToScreen(ac.lat, ac.lon, &sx, &sy);
#endif
    const int dx = sx - x;
    const int dy = sy - y;
    const int d2 = dx * dx + dy * dy;
    if (d2 < best_d2) {
      best_d2 = d2;
      best_i = static_cast<int>(i);
    }
  }

  if (best_d2 <= pick_r2) {
    s_sel = static_cast<size_t>(best_i);
  } else {
    s_sel = 0;
  }
  s_snapshot.valid = false;
}

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
bool flightDetailSelectHex(const char* hex) {
  rebuildOrderByDistance();
  s_sel = 0;
  s_snapshot.valid = false;
  if (hex == nullptr || hex[0] == '\0') {
    return false;
  }
  for (size_t i = 0; i < s_order_count; ++i) {
    if (orderEntryInBounds(i) && strcmp(s_planes[s_order[i]].hex, hex) == 0) {
      s_sel = i;
      return true;
    }
  }
  return false;
}
#endif

bool flightDetailCycle(int delta) {
  resyncOrderPreservingSelection();
  s_snapshot.valid = false;
  if (s_order_count == 0) {
    return false;
  }
  if (delta == 0) {
    return true;
  }
  const int n = static_cast<int>(s_order_count);
  int idx = static_cast<int>(s_sel) + delta;
  while (idx < 0) {
    idx += n;
  }
  while (idx >= n) {
    idx -= n;
  }
  s_sel = static_cast<size_t>(idx);
  s_snapshot.valid = false;
  if (config::kSerialTraceDebug) {
    const char* cs = flightDetailSelectedCallsign();
    Serial.printf("[detail] cycle sel=%u/%u callsign=%s\n",
                  static_cast<unsigned>(s_sel + 1), static_cast<unsigned>(s_order_count),
                  cs != nullptr ? cs : "(none)");
  }
  return true;
}

const char* flightDetailSelectedCallsign() {
  static services::adsb::Aircraft ac;
  if (!copySelectedAircraft(&ac) || ac.callsign[0] == '\0') {
    return nullptr;
  }
  return ac.callsign;
}

const char* flightDetailSelectedHex() {
  static services::adsb::Aircraft ac;
  if (!copySelectedAircraft(&ac) || ac.hex[0] == '\0') {
    return nullptr;
  }
  return ac.hex;
}

const char* flightDetailSelectedType() {
  static services::adsb::Aircraft ac;
  if (!copySelectedAircraft(&ac) || ac.type[0] == '\0') {
    return nullptr;
  }
  return ac.type;
}

void flightDetailDraw() {
  const unsigned long draw_start_ms = millis();
  if (services::route::detailDrawUnsafe()) {
    return;
  }
  if (!ensureDetailSprite()) {
    return;
  }
  const uint16_t bg = detailBg();

  resyncOrderPreservingSelection();

  services::adsb::Aircraft ac = {};
  if (!copySelectedAircraft(&ac)) {
    detailGfx().fillScreen(bg);
    s_snapshot.valid = false;
    int y = kCenterY - ui::sc(20);
    drawCenterLine("No aircraft", &y, displayFontBody(), detailSoft(), bg);
    drawCenterLine("Swipe right", &y, displayFontDetail(), detailMuted(), bg);
    drawCenterLine("for radar", &y, displayFontDetail(), detailMuted(), bg);
    detailGfx().setTextDatum(TextDatum::TopLeft);
    drawHomeButton(false);
    paintIdleCountdownRingSprite(millis());
    pushDetailToPanel();
    if (config::kSerialTraceDebug) {
      Serial.printf("[detail] draw empty (%lums)\n", millis() - draw_start_ms);
    }
    return;
  }

  FlightDetailStrings& s = s_draw_strings;
  FlightDetailLayout& layout = s_draw_layout;
  s = {};
  layout = {};
  populateFlightDetailStrings(ac, &s);
  const EnrichFieldPlaceholder airline_placeholder = enrichAirlinePlaceholder(ac);
  const EnrichFieldPlaceholder route_placeholder = enrichRoutePlaceholder(ac);
  const bool alternate_airline = alternateNoApisAirline(ac);
  const bool alternate_route = alternateNoApisRoute(ac);
  const unsigned long now_ms = millis();
  const uint8_t alt_phase = noApisAlternatePhase(now_ms);
  char airline_icao[4] = {};
  resolveAirlineIcao(ac, airline_icao, sizeof(airline_icao));
  layoutForAircraft(ac, s, airline_placeholder, route_placeholder, alternate_airline,
                    alternate_route, airline_icao, &layout);

  if (config::kSerialTraceDebug) {
    Serial.printf("[detail] draw begin %s layout=%dms\n", s.callsign,
                  static_cast<int>(millis() - draw_start_ms));
  }

  detailGfx().fillScreen(bg);

  // Caption, callsign, airline, type.
  int y = layout.y_caption;
  if (y >= 0) {
    // The top of the circle is narrow: a long notable label drops to the small font.
    UiTextStyle caption_style = displayFontScale();
    const int caption_h = displayFontHeight(tft, caption_style);
    if (displayFontWidth(tft, caption_style, s.caption) >
        2 * circleHalfWidthAtRow(y, caption_h)) {
      caption_style = fontSmall();
      y += caption_h - displayFontHeight(tft, caption_style);  // sit on the same baseline
    }
    drawCenterLine(s.caption, &y, caption_style,
                   s.caption_notable ? detailAccent() : detailMuted(), bg);
  }
  y = layout.y_start;
  drawCenterLine(s.callsign, &y, displayFontTitle(), detailFg(), bg);
  if (layout.show_airline) {
    y = layout.y_airline;
    if (airline_placeholder == EnrichFieldPlaceholder::Fetching) {
      drawEnrichPlaceholder(kFetchingDetails, &y, displayFontBody(), airline_placeholder, bg);
    } else if (alternate_airline) {
      drawCenterLine(alternateNoApisAirlineText(now_ms), &y, displayFontBody(),
                     alternateNoApisAirlineColor(now_ms, detailMuted()), bg);
    } else {
      drawCenterLine(s.airline, &y, displayFontBody(),
                     s.airline_known ? detailAccent() : detailMuted(), bg);
    }
  }
  y = layout.y_type;
  drawCenterWrapped(s.type, &y, displayFontDetail(), detailSoft(), bg, layout.type_lines);
  if (s_enrich_failsafe) {
    drawCenterWrapped(kEnrichFailsafeMsg, &y, displayFontDetail(), fetchingDetailColor(), bg,
                      kFailsafeMaxLines);
  }

  // Photo (with credit) or airline logo.
  if (layout.photo_h > 0) {
    services::photo::draw(detailGfx(), ac.callsign, kCenterX, layout.y_photo);
    if (layout.photo_credit_h > 0) {
      char credit[72];
      snprintf(credit, sizeof(credit), "(c) %s", services::photo::photographer(ac.callsign));
      int credit_y = layout.y_photo_credit;
      drawCenterLine(credit, &credit_y, fontSmall(), detailHint(), bg);
    }
  } else if (layout.logo_h > 0 && airline_icao[0] != '\0') {
    services::airline::drawLogo(detailGfx(), airline_icao, kCenterX, layout.y_logo, bg);
  }

  // Distance / altitude / speed.
  drawMetrics(s.dist, s.alt, s.speed, layout.y_metric_label, layout.y_alt);

  // Route.
  y = layout.y_route;
  if (route_placeholder == EnrichFieldPlaceholder::Fetching) {
    drawEnrichPlaceholder(kFetchingDetails, &y, displayFontBody(), route_placeholder, bg);
  } else if (alternate_route) {
    drawCenterLine(alternateNoApisRouteText(now_ms), &y, displayFontBody(),
                   alternateNoApisRouteColor(now_ms, detailMuted()), bg);
  } else if (s.route_origin[0] == '\0' && s.route_dest[0] == '\0') {
    drawCenterLine(s_route_unknown_text, &y, displayFontDetail(), detailMuted(), bg);
  } else {
    drawRouteRow(s.route_origin, s.route_dest, s.origin_city, s.dest_city, layout.y_route,
                 layout.y_route_city);
  }

  y = layout.y_index;
  drawCenterLine(s.index_line, &y, fontSmall(), detailHint(), bg);

  detailGfx().setTextDatum(TextDatum::TopLeft);
  if (airline_placeholder == EnrichFieldPlaceholder::Fetching) {
    strncpy(s.airline, kFetchingDetails, sizeof(s.airline) - 1);
    s.airline[sizeof(s.airline) - 1] = '\0';
  } else if (alternate_airline) {
    strncpy(s.airline, alternateNoApisAirlineText(now_ms), sizeof(s.airline) - 1);
    s.airline[sizeof(s.airline) - 1] = '\0';
  }
  if (route_placeholder == EnrichFieldPlaceholder::Fetching) {
    strncpy(s.route_origin, kFetchingDetails, sizeof(s.route_origin) - 1);
    s.route_origin[sizeof(s.route_origin) - 1] = '\0';
    s.route_dest[0] = '\0';
  } else if (alternate_route) {
    strncpy(s.route_origin, alternateNoApisRouteText(now_ms), sizeof(s.route_origin) - 1);
    s.route_origin[sizeof(s.route_origin) - 1] = '\0';
    s.route_dest[0] = '\0';
  }
  saveSnapshot(s, layout, airline_placeholder, route_placeholder, alternate_airline,
               alternate_route, alt_phase);
  drawHomeButton(false);
  paintIdleCountdownRingSprite(now_ms);
  pushDetailToPanel();
  strncpy(s_last_draw_callsign, s.callsign, sizeof(s_last_draw_callsign) - 1);
  s_last_draw_callsign[sizeof(s_last_draw_callsign) - 1] = '\0';
  s_last_draw_ms = millis();
  s_last_draw_had_fetching =
      airline_placeholder == EnrichFieldPlaceholder::Fetching ||
      route_placeholder == EnrichFieldPlaceholder::Fetching;
  if (config::kSerialTraceDebug) {
    Serial.printf("[detail] draw done %s (%lums)\n", s.callsign,
                  millis() - draw_start_ms);
  }
}

void flightDetailRefresh() {
  if (services::route::detailDrawUnsafe()) {
    return;
  }
  resyncOrderPreservingSelection();

  services::adsb::Aircraft ac = {};
  if (!copySelectedAircraft(&ac)) {
    flightDetailDraw();
    return;
  }

  FlightDetailStrings& s = s_draw_strings;
  FlightDetailLayout& layout = s_draw_layout;
  s = {};
  layout = {};
  populateFlightDetailStrings(ac, &s);
  const EnrichFieldPlaceholder airline_placeholder = enrichAirlinePlaceholder(ac);
  const EnrichFieldPlaceholder route_placeholder = enrichRoutePlaceholder(ac);
  const bool alternate_airline = alternateNoApisAirline(ac);
  const bool alternate_route = alternateNoApisRoute(ac);
  const uint8_t alt_phase = noApisAlternatePhase(millis());
  char airline_icao[4] = {};
  resolveAirlineIcao(ac, airline_icao, sizeof(airline_icao));
  layoutForAircraft(ac, s, airline_placeholder, route_placeholder, alternate_airline,
                    alternate_route, airline_icao, &layout);

  if (!snapshotStaticMatches(s, layout, airline_placeholder, route_placeholder,
                             alternate_airline, alternate_route, alt_phase)) {
    if (flightDetailRecentlyRedrawn(s.callsign, 400UL) ||
        flightDetailRecentlyShowedRoute(s.callsign, 400UL)) {
      refreshLiveFields(s);
      return;
    }
    if (config::kSerialTraceDebug) {
      Serial.printf("[detail] refresh static changed %s -> full draw\n", s.callsign);
    }
    if (services::route::detailDrawUnsafe()) {
      return;
    }
    flightDetailDraw();
    return;
  }

  refreshLiveFields(s);
}

void flightDetailTick(unsigned long now_ms) {
  tickNoApisAlternateLabels(now_ms);
  tickIdleCountdownRing(now_ms);
}

void flightDetailReleaseSprite() {
  s_recent_enrich_redraw_callsign[0] = '\0';
  s_recent_enrich_redraw_ms = 0;
  releaseDetailSprite();
}

bool flightDetailSpriteReady() { return s_detail_sprite_ready; }

void flightDetailMarkEnrichRedrawn(const char* callsign) {
  if (callsign == nullptr || callsign[0] == '\0') {
    s_recent_enrich_redraw_callsign[0] = '\0';
    s_recent_enrich_redraw_ms = 0;
    return;
  }
  strncpy(s_recent_enrich_redraw_callsign, callsign, sizeof(s_recent_enrich_redraw_callsign) - 1);
  s_recent_enrich_redraw_callsign[sizeof(s_recent_enrich_redraw_callsign) - 1] = '\0';
  s_recent_enrich_redraw_ms = millis();
}

bool flightDetailRecentlyRedrawn(const char* callsign, unsigned long window_ms) {
  if (s_recent_enrich_redraw_ms == 0) {
    return false;
  }
  if (millis() - s_recent_enrich_redraw_ms >= window_ms) {
    return false;
  }
  if (callsign == nullptr || callsign[0] == '\0') {
    return true;
  }
  return strcmp(callsign, s_recent_enrich_redraw_callsign) == 0;
}

bool flightDetailRecentlyShowedRoute(const char* callsign, unsigned long window_ms) {
  if (s_last_draw_ms == 0 || s_last_draw_had_fetching) {
    return false;
  }
  if (millis() - s_last_draw_ms >= window_ms) {
    return false;
  }
  if (callsign == nullptr || callsign[0] == '\0') {
    return true;
  }
  return strcmp(callsign, s_last_draw_callsign) == 0;
}

bool flightDetailHomeButtonHit(int16_t x, int16_t y) {
  if (!kHomeButton) {
    return false;
  }
  const int dx = static_cast<int>(x) - kCenterX;
  const int dy = static_cast<int>(y) - kHomeBtnCy;
  return dx * dx + dy * dy <= kHomeHitR * kHomeHitR;
}

void flightDetailShowHomePressed() {
  if (!kHomeButton || !s_detail_sprite_ready) {
    return;
  }
  drawHomeButton(true);
  const int box = kHomeBtnR + 3;
  blitDetailRegion(static_cast<int16_t>(kCenterX - box), static_cast<int16_t>(kHomeBtnCy - box),
                   static_cast<int16_t>(2 * box + 1), static_cast<int16_t>(2 * box + 1));
}

void flightDetailSetEnrichFailsafe(bool shown) { s_enrich_failsafe = shown; }

bool flightDetailEnrichFailsafe() { return s_enrich_failsafe; }

void flightDetailSetIdleCountdown(bool active, unsigned long started_ms,
                                  unsigned long timeout_ms) {
  s_idle_countdown_active = active && timeout_ms > 0;
  s_idle_countdown_started_ms = started_ms;
  s_idle_countdown_timeout_ms = timeout_ms;
}

}  // namespace ui
