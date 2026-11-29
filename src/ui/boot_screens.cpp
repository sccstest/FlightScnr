#include "ui/boot_screens.h"

#include <Arduino.h>

#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>

#include "config.h"
#include "hardware/aa_raster.h"
#include "hardware/display.h"
#include "hardware/display_font.h"
#include "services/device_identity.h"
#include "ui/qr_draw.h"
#include "ui/ui_scale.h"

// Setup / connecting screens. On the 4C they share the flight detail page's look:
// deep slate-teal background, white headline, soft and muted secondary lines, the
// amber accent for icons and step numbers (lightness contrast, not hue, carries the
// meaning: the owner is red-green colour blind). Pages are composed in RAM
// (beginOffscreen) so circles, rings and check marks come out anti-aliased and each
// page lands in one piece. The S3 AMOLED boards keep a black background.

namespace {

constexpr int kLineGap = ui::sc(10);
const int kCenterX = config::kDisplayWidth / 2;
const int kCenterY = config::kDisplayHeight / 2;

// --- Palette -----------------------------------------------------------------------

uint16_t pageBg() {
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  return tft.color565(16, 44, 52);
#else
  return config::kColorBlack;
#endif
}
uint16_t pageFg() { return tft.color565(255, 255, 255); }
uint16_t pageSoft() { return tft.color565(206, 224, 228); }
uint16_t pageMuted() { return tft.color565(138, 176, 184); }
uint16_t pageAccent() { return tft.color565(255, 204, 64); }
/** Sonar guide rings: a quiet step lighter than the page. */
uint16_t pageGuide() {
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  return tft.color565(44, 84, 94);
#else
  return tft.color565(0, 100, 0);
#endif
}

// --- Page helpers ------------------------------------------------------------------

/** Start a full page: RAM compose where it helps (4C, CO5300), then the background. */
void beginPage() {
  tft.beginOffscreen();
  tft.fillScreen(pageBg());
}

void endPage() {
  tft.setTextDatum(TextDatum::TopLeft);
  tft.endOffscreen();
}

enum class Icon : uint8_t { None, Check, Alert, Wifi };

/** Small round badge with a glyph (check mark, "!" or Wi-Fi), `d` pixels across. */
void drawIcon(Icon icon, int cx, int cy, int d) {
  if (icon == Icon::None) {
    return;
  }
  const int r = d / 2;
  const uint16_t accent = pageAccent();
  const int ring = ui::sc(3) > 2 ? ui::sc(3) : 2;
  tft.fillArc(cx, cy, r, r - ring, 0.0f, 360.0f, accent);
  const float stroke = static_cast<float>(ring) * 0.55f;
  switch (icon) {
    case Icon::Check: {
      const int s = r / 2;
      tft.drawWideLine(cx - s, cy, cx - s / 3, cy + s * 2 / 3, stroke, accent);
      tft.drawWideLine(cx - s / 3, cy + s * 2 / 3, cx + s, cy - s / 2, stroke, accent);
      tft.fillCircle(cx - s / 3, cy + s * 2 / 3, static_cast<int>(stroke), accent);
      break;
    }
    case Icon::Alert: {
      const int bar_h = r * 9 / 10;
      const int bar_w = ring + 1;
      tft.fillRect(cx - bar_w / 2, cy - bar_h * 2 / 3, bar_w, bar_h, accent);
      tft.fillCircle(cx, cy + r * 5 / 10, (bar_w + 1) / 2, accent);
      break;
    }
    case Icon::Wifi: {
      // Three arcs over a dot, opening upwards (Arduino_GFX angles: 270 = 12 o'clock).
      const int base = cy + r / 3;
      tft.fillCircle(cx, base, ring, accent);
      for (int i = 1; i <= 2; ++i) {
        const int ro = ring + i * (r * 3 / 10);
        tft.fillArc(cx, base, ro, ro - ring, 225.0f, 315.0f, accent);
      }
      break;
    }
    case Icon::None:
      break;
  }
}

struct Line {
  const char* text;
  UiTextStyle style;
  uint16_t color;
  int gap_after;  ///< space below this line (px); -1 = kLineGap
};

int lineGap(const Line& l) { return l.gap_after >= 0 ? l.gap_after : kLineGap; }

/** Icon (optional) and lines, centered as one block on the page. */
void drawStack(Icon icon, const Line* lines, size_t count) {
  const int icon_d = icon != Icon::None ? ui::sc(40) : 0;
  const int icon_gap = icon != Icon::None ? ui::sc(14) : 0;
  int total_h = icon_d + icon_gap;
  for (size_t i = 0; i < count; ++i) {
    total_h += displayFontHeight(tft, lines[i].style);
    if (i + 1 < count) {
      total_h += lineGap(lines[i]);
    }
  }
  int y = kCenterY - total_h / 2;
  if (icon != Icon::None) {
    drawIcon(icon, kCenterX, y + icon_d / 2, icon_d);
    y += icon_d + icon_gap;
  }
  tft.setTextDatum(TextDatum::MiddleCenter);
  for (size_t i = 0; i < count; ++i) {
    const int h = displayFontHeight(tft, lines[i].style);
    displayFontApply(tft, lines[i].style);
    tft.setTextColor(lines[i].color, pageBg());
    tft.drawString(lines[i].text, kCenterX, y + h / 2);
    y += h + lineGap(lines[i]);
  }
}

// --- Connecting: sonar -------------------------------------------------------------

constexpr int kSonarOuterRadius = ui::sc(186);
constexpr int kSonarInnerRadius = ui::sc(118);
constexpr int kSonarRingStepPx = ui::sc(6);

char s_connecting_ssid[33];
char s_ssid_line[33];
char s_portal_ip_alt[32];
constexpr int kConnectingTextMaxWidthPx = ui::sc(300);

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
// 4C: every pulse composes the whole page (a few ms in PSRAM), so the ping is a smooth,
// fading ring that never leaves stair-steps or erase marks behind.
constexpr bool kComposeSonar = true;
#else
// S3 panels: full-screen blits are slow over QSPI; keep drawing the ping in place.
constexpr bool kComposeSonar = false;
#endif
/** One ping from the inner to the outer guide ring (time based, so it stays smooth). */
constexpr unsigned long kPingPeriodMs = 1800;
unsigned long s_ping_started_ms = 0;

int s_ping_radius = kSonarInnerRadius;
int s_ping_erase_radius = 0;
bool s_connecting_text_drawn = false;
bool s_sonar_guides_drawn = false;

void fitSsidLine() {
  strncpy(s_ssid_line, s_connecting_ssid, sizeof(s_ssid_line) - 1);
  s_ssid_line[sizeof(s_ssid_line) - 1] = '\0';
  displayFontApply(tft, displayFontBody());
  if (tft.textWidth(s_ssid_line) <= kConnectingTextMaxWidthPx) {
    return;
  }
  const size_t len = strlen(s_connecting_ssid);
  for (size_t n = len; n > 0; --n) {
    snprintf(s_ssid_line, sizeof(s_ssid_line), "%.*s...", static_cast<int>(n),
             s_connecting_ssid);
    if (tft.textWidth(s_ssid_line) <= kConnectingTextMaxWidthPx) {
      return;
    }
  }
  strncpy(s_ssid_line, "...", sizeof(s_ssid_line) - 1);
  s_ssid_line[sizeof(s_ssid_line) - 1] = '\0';
}

/** "Connecting to" over the network name, centered inside the sonar. */
void drawConnectingLabel() {
  const Line lines[] = {
      {"Connecting to", displayFontDetail(), pageMuted(), ui::sc(6)},
      {s_ssid_line, displayFontBody(), pageFg(), -1},
  };
  drawStack(Icon::None, lines, sizeof(lines) / sizeof(lines[0]));
}

/** Composed sonar frame: guides plus two pings half a period apart, each fading
 *  (by lightness) as it grows from the inner to the outer ring. */
void drawSonarFrame(unsigned long now_ms) {
  const uint16_t bg = pageBg();
  const uint16_t guide = pageGuide();
  tft.drawCircle(kCenterX, kCenterY, kSonarOuterRadius, guide);
  tft.drawCircle(kCenterX, kCenterY, kSonarInnerRadius, guide);
  const int span = kSonarOuterRadius - kSonarInnerRadius;
  const unsigned long t = (now_ms - s_ping_started_ms) % kPingPeriodMs;
  for (int k = 0; k < 2; ++k) {
    const unsigned long tk = (t + k * (kPingPeriodMs / 2)) % kPingPeriodMs;
    const float phase = static_cast<float>(tk) / static_cast<float>(kPingPeriodMs);
    const int r = kSonarInnerRadius + static_cast<int>(phase * static_cast<float>(span));
    // Bright as it leaves the inner ring, gone by the outer one.
    const uint32_t a = static_cast<uint32_t>((1.0f - phase) * 255.0f);
    const uint16_t c = hardware::aa::blend565(pageSoft(), bg, a);
    const int half = ui::sc(1) > 1 ? ui::sc(1) : 1;
    tft.fillArc(kCenterX, kCenterY, r + half, r - half, 0.0f, 360.0f, c);
  }
}

void composeConnectingPage() {
  beginPage();
  drawSonarFrame(millis());
  drawConnectingLabel();
  endPage();
  s_connecting_text_drawn = true;
  s_sonar_guides_drawn = true;
}

// Incremental path (S3): text once, guides on the panel, the ping drawn and erased in
// place with hard edges (a smoothed edge would not erase by redrawing).
void drawConnectingText() {
  beginPage();
  drawConnectingLabel();
  endPage();
  s_connecting_text_drawn = true;
  // Circles are drawn on the panel after the blit; force guides/ping redo.
  s_sonar_guides_drawn = false;
}

void drawSonarGuides() {
  tft.drawCircle(kCenterX, kCenterY, kSonarOuterRadius, pageGuide());
  tft.drawCircle(kCenterX, kCenterY, kSonarInnerRadius, pageGuide());
  s_sonar_guides_drawn = true;
}

void eraseSonarPing() {
  if (s_ping_erase_radius <= 0) {
    return;
  }
  tft.drawCircle(kCenterX, kCenterY, s_ping_erase_radius, pageBg());
  tft.drawCircle(kCenterX, kCenterY, s_ping_erase_radius - 1, pageBg());
  s_ping_erase_radius = 0;
}

void drawSonarPing() {
  const int span = kSonarOuterRadius - kSonarInnerRadius;
  const int phase = s_ping_radius - kSonarInnerRadius;
  const uint32_t a = 255u - static_cast<uint32_t>((200 * phase) / span);
  tft.drawCircle(kCenterX, kCenterY, s_ping_radius,
                 hardware::aa::blend565(pageSoft(), pageBg(), a));
  s_ping_erase_radius = s_ping_radius;
}

void advanceSonarPing() {
  s_ping_radius += kSonarRingStepPx;
  if (s_ping_radius > kSonarOuterRadius) {
    s_ping_radius = kSonarInnerRadius;
  }
}

// --- Setup portal: numbered steps --------------------------------------------------

/** "(n) text": an amber number badge, then the text, centered as a pair at cy. */
void drawStep(int number, const char* text, int cy, UiTextStyle style, uint16_t color) {
  displayFontApply(tft, style);
  const int h = displayFontHeight(tft, style);
  const int d = h + ui::sc(6);
  const int gap = ui::sc(6);
  const int text_w = tft.textWidth(text);
  const int left = kCenterX - (d + gap + text_w) / 2;
  tft.fillCircle(left + d / 2, cy, d / 2, pageAccent());
  char num[4];
  snprintf(num, sizeof(num), "%d", number);
  displayFontApply(tft, displayFontDetail());
  tft.setTextDatum(TextDatum::MiddleCenter);
  tft.setTextColor(pageBg(), pageAccent());
  tft.drawString(num, left + d / 2, cy);
  displayFontApply(tft, style);
  tft.setTextDatum(TextDatum::MiddleLeft);
  tft.setTextColor(color, pageBg());
  tft.drawString(text, left + d + gap, cy);
  tft.setTextDatum(TextDatum::MiddleCenter);
}

}  // namespace

void bootScreenConnectingStart(const char* ssid) {
  const char* name = (ssid != nullptr && ssid[0] != '\0') ? ssid : "network";
  strncpy(s_connecting_ssid, name, sizeof(s_connecting_ssid) - 1);
  s_connecting_ssid[sizeof(s_connecting_ssid) - 1] = '\0';
  fitSsidLine();
  s_ping_radius = kSonarInnerRadius;
  s_ping_erase_radius = 0;
  s_ping_started_ms = millis();
  s_connecting_text_drawn = false;
  s_sonar_guides_drawn = false;
  if (kComposeSonar) {
    composeConnectingPage();
    return;
  }
  drawConnectingText();
  if (!s_sonar_guides_drawn) {
    drawSonarGuides();
  }
  drawSonarPing();
}

void bootScreenConnectingPulse() {
  if (kComposeSonar) {
    composeConnectingPage();
    return;
  }
  if (!s_connecting_text_drawn) {
    drawConnectingText();
  }
  if (!s_sonar_guides_drawn) {
    drawSonarGuides();
  }
  eraseSonarPing();
  advanceSonarPing();
  drawSonarPing();
}

void bootScreenShowPortalHint() {
  services::device_identity::init();
  const char* ssid = services::device_identity::portalApName();
  // Two numbered steps, so the setup address can't be mistaken for a second network.
  snprintf(s_portal_ip_alt, sizeof(s_portal_ip_alt), "or go to %s", config::kPortalIp);

  // Round panel: keep the whole stack inside a safe chord so the text lines at
  // the top and bottom are not cropped by the bezel.
  constexpr int kBezelInsetPx = ui::sc(20);
  constexpr int kSafeRadius = config::kDisplayWidth / 2 - kBezelInsetPx;
  // Max |y - center| for the widest step line (half-width about 108 design px).
  constexpr int kTextHalfWidthPx = ui::sc(108);
  const int max_dy =
      static_cast<int>(sqrtf(static_cast<float>(kSafeRadius * kSafeRadius -
                                                 kTextHalfWidthPx * kTextHalfWidthPx)));
  const int safe_band = 2 * max_dy;

  const UiTextStyle header_style = displayFontDetail();
  const UiTextStyle detail_style = displayFontDetail();
  const UiTextStyle small_style = displayFontScale();
  const int header_h = displayFontHeight(tft, header_style) + ui::sc(6);  // badge
  const int detail_h = displayFontHeight(tft, detail_style);
  const int small_h = displayFontHeight(tft, small_style);
  constexpr int kGap = ui::sc(8);
  constexpr int kTight = ui::sc(3);
  const int fixed_h = header_h + kGap + kGap + small_h + kGap + header_h + kTight + small_h;

  // Largest module size whose QR box (version 3 + quiet zone) fits the band.
  constexpr int kQrModules = 4 * 3 + 17 + 2 * 4;  // 37
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  // 720 px face: up to 9 px modules (a ~330 px code a phone camera locks onto
  // from arm's length). The box corners stay well inside the bezel.
  constexpr int kMaxModulePx = 9;
#else
  // Cap so the white square corners stay inside the round bezel.
  constexpr int kMaxModulePx = 5;
#endif
  int module_px = (safe_band - fixed_h) / kQrModules;
  if (module_px < 2) {
    module_px = 2;
  } else if (module_px > kMaxModulePx) {
    module_px = kMaxModulePx;
  }
  const int qr_box_px = kQrModules * module_px;
  const int total_h = fixed_h + qr_box_px;
  int y = kCenterY - total_h / 2;
  (void)detail_h;

  beginPage();
  tft.setTextDatum(TextDatum::MiddleCenter);

  drawStep(1, "Scan to join Wi-Fi", y + header_h / 2, header_style, pageFg());
  y += header_h + kGap;

  const int qr_cy = y + qr_box_px / 2;
  if (!drawWifiJoinQr(kCenterX, qr_cy, module_px, ssid)) {
    displayFontApply(tft, displayFontBody());
    tft.setTextColor(pageFg(), pageBg());
    tft.drawString(ssid, kCenterX, qr_cy);
  }
  y += qr_box_px + kGap;

  // The network name under the code, for joining by hand.
  displayFontApply(tft, small_style);
  tft.setTextColor(pageSoft(), pageBg());
  tft.drawString(ssid, kCenterX, y + small_h / 2);
  y += small_h + kGap;

  drawStep(2, "A setup page opens", y + header_h / 2, header_style, pageFg());
  y += header_h + kTight;
  displayFontApply(tft, small_style);
  tft.setTextColor(pageMuted(), pageBg());
  tft.drawString(s_portal_ip_alt, kCenterX, y + small_h / 2);
  endPage();
}

void bootScreenShowConnectFailed() {
  const Line lines[] = {
      {"Could not connect", displayFontTitle(), pageFg(), ui::sc(12)},
      {"Check the Wi-Fi password", displayFontDetail(), pageSoft(), ui::sc(4)},
      {"and signal strength.", displayFontDetail(), pageSoft(), ui::sc(14)},
#if FLIGHTSCNR_HAS_KNOB_BUTTON
      {"Hold knob 5 sec", displayFontDetail(), pageMuted(), ui::sc(4)},
      {"to reset Wi-Fi", displayFontDetail(), pageMuted(), -1},
#else
      // No knob button: the firmware keeps retrying, then reopens Wi-Fi setup.
      {"Retrying; Wi-Fi setup", displayFontDetail(), pageMuted(), ui::sc(4)},
      {"reopens if it fails", displayFontDetail(), pageMuted(), -1},
#endif
  };
  beginPage();
  drawStack(Icon::Alert, lines, sizeof(lines) / sizeof(lines[0]));
  endPage();
}

void bootScreenShowConnected(const char* ssid, const char* ip) {
  strncpy(s_connecting_ssid, (ssid != nullptr && ssid[0] != '\0') ? ssid : "Wi-Fi",
          sizeof(s_connecting_ssid) - 1);
  s_connecting_ssid[sizeof(s_connecting_ssid) - 1] = '\0';
  fitSsidLine();
  char host[48];
  snprintf(host, sizeof(host), "%s.local", services::device_identity::portalHostname());
  char url[40];
  snprintf(url, sizeof(url), "or http://%s", ip != nullptr ? ip : "");
  const Line lines[] = {
      {"Connected", displayFontTitle(), pageFg(), ui::sc(6)},
      {s_ssid_line, displayFontDetail(), pageSoft(), ui::sc(18)},
      {"Phone settings", displayFontScale(), pageMuted(), ui::sc(4)},
      {host, displayFontBody(), pageFg(), ui::sc(4)},
      {url, displayFontDetail(), pageMuted(), -1},
  };
  beginPage();
  drawStack(Icon::Check, lines, sizeof(lines) / sizeof(lines[0]));
  endPage();
}

void bootScreenShowWifiCleared() {
  const Line lines[] = {
      {"Resetting Wi-Fi", displayFontTitle(), pageFg(), -1},
  };
  beginPage();
  drawStack(Icon::Wifi, lines, sizeof(lines) / sizeof(lines[0]));
  endPage();
}

namespace {

constexpr int kWifiResetCx = config::kDisplayWidth / 2;
constexpr int kWifiResetCy = config::kDisplayHeight / 2;
constexpr int kWifiResetRingOuterR = kWifiResetCx - 1;
constexpr int kWifiResetRingInnerR = kWifiResetRingOuterR - ui::sc(4);
constexpr int kWifiResetRingDegStep = 1;

bool s_wifi_reset_ui_active = false;
int s_wifi_reset_last_sec = -1;
int s_wifi_reset_last_deg = -1;
char s_wifi_reset_line[36];

float wifiResetToGfxDeg(float deg_cw_from_top) {
  float a = deg_cw_from_top + 270.0f;
  while (a >= 360.0f) {
    a -= 360.0f;
  }
  while (a < 0.0f) {
    a += 360.0f;
  }
  return a;
}

void drawWifiResetRingArc(float start_deg, float end_deg, uint16_t color) {
  if (end_deg <= start_deg + 0.05f) {
    return;
  }
  const float span = end_deg - start_deg;
  if (span >= 359.5f) {
    tft.fillArc(static_cast<int16_t>(kWifiResetCx), static_cast<int16_t>(kWifiResetCy),
                static_cast<int16_t>(kWifiResetRingOuterR),
                static_cast<int16_t>(kWifiResetRingInnerR), 0.0f, 360.0f, color);
    return;
  }
  // One call even across 3 o'clock (fillArc wraps when end < start): a split there
  // would leave a seam in the smoothed ring.
  tft.fillArc(static_cast<int16_t>(kWifiResetCx), static_cast<int16_t>(kWifiResetCy),
              static_cast<int16_t>(kWifiResetRingOuterR),
              static_cast<int16_t>(kWifiResetRingInnerR), wifiResetToGfxDeg(start_deg),
              wifiResetToGfxDeg(end_deg), color);
}

void paintWifiResetCountdown(int sec, int rem_deg) {
  snprintf(s_wifi_reset_line, sizeof(s_wifi_reset_line), "%d", sec);

  beginPage();
  // Faint full track, then the remaining time in the accent.
  drawWifiResetRingArc(0.0f, 360.0f, pageGuide());
  if (rem_deg > 0) {
    drawWifiResetRingArc(0.0f, static_cast<float>(rem_deg), pageAccent());
  }
  const Line lines[] = {
      {"Resetting Wi-Fi in", displayFontDetail(), pageSoft(), ui::sc(8)},
      {s_wifi_reset_line, displayFontTabular(displayFontClockAmPm()), pageFg(), ui::sc(8)},
      {"Let go to cancel", displayFontScale(), pageMuted(), -1},
  };
  drawStack(Icon::None, lines, sizeof(lines) / sizeof(lines[0]));
  endPage();
}

}  // namespace

void bootScreenWifiResetCountdownTick(unsigned long held_ms, unsigned long total_ms) {
  if (total_ms == 0) {
    return;
  }
  if (held_ms > total_ms) {
    held_ms = total_ms;
  }

  const unsigned long rem_ms = total_ms - held_ms;
  int sec = static_cast<int>((rem_ms + 999UL) / 1000UL);
  if (sec < 1) {
    sec = 1;
  }

  float frac = static_cast<float>(rem_ms) / static_cast<float>(total_ms);
  if (frac < 0.0f) {
    frac = 0.0f;
  }
  if (frac > 1.0f) {
    frac = 1.0f;
  }
  int deg = static_cast<int>(lroundf(frac * 360.0f));
  deg = (deg / kWifiResetRingDegStep) * kWifiResetRingDegStep;

  if (!s_wifi_reset_ui_active || sec != s_wifi_reset_last_sec || deg != s_wifi_reset_last_deg) {
    paintWifiResetCountdown(sec, deg);
    s_wifi_reset_ui_active = true;
    s_wifi_reset_last_sec = sec;
    s_wifi_reset_last_deg = deg;
  }
}

void bootScreenWifiResetCountdownCancel() {
  s_wifi_reset_ui_active = false;
  s_wifi_reset_last_sec = -1;
  s_wifi_reset_last_deg = -1;
}

bool bootScreenWifiResetCountdownActive() { return s_wifi_reset_ui_active; }
