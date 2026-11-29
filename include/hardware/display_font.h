#pragma once

#include "hardware/aa_font.h"
#include "hardware/plane_gfx.h"

/** Montserrat Bold 4-bit antialiased font preset for UI text. */
struct UiTextStyle {
  const AaFont* font;
  /** Tabular digits (fixed-width 0-9) for numbers that change in place; see
   *  PlaneGfx::setTabularDigits(). Brace-initialized styles leave it off. */
  bool tabular;
};

/** The same style with tabular digits: for live numbers (altitude, speed, distance,
 *  clock, countdowns) so they keep their width as the digits change. */
inline UiTextStyle displayFontTabular(UiTextStyle style) {
  style.tabular = true;
  return style;
}

UiTextStyle displayFontTitle();
UiTextStyle displayFontBody();
UiTextStyle displayFontDetail();
UiTextStyle displayFontCardinal();
UiTextStyle displayFontScale();
UiTextStyle displayFontTag();
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
/** Smallest radar tag text, for a crowded sky (4C only). */
UiTextStyle displayFontTagCrowded();
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
/** Radar tag size for the busy-sky level: 0 normal, 1 busier, 2 crowded. */
UiTextStyle displayFontTagLevel(uint8_t level);
#endif
#endif
/** Native large sizes for clock (avoid textSize scaling — looks pixelated). */
UiTextStyle displayFontClockTime();
UiTextStyle displayFontClockAmPm();
UiTextStyle displayFontClockDate();

/** Pick the font whose cap height is closest to target_px (inclusive index range). */
UiTextStyle displayFontPickForHeight(PlaneGfx& gfx, int target_px, size_t lo_index,
                                     size_t hi_index);

void displayFontApply(PlaneGfx& gfx, UiTextStyle style);

int displayFontHeight(PlaneGfx& gfx, UiTextStyle style);
int displayFontWidth(PlaneGfx& gfx, UiTextStyle style, const char* text);
