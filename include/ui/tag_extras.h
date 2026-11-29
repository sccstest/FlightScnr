#pragma once

#include <cstddef>
#include <cstdint>

/**
 * Two extras on the radar's plane tags (4C, each behind its look switch):
 *  - a climb / descent arrow at the end of line 1 (ui::look::Feature::ClimbArrows),
 *  - the route on line 2 ("TPA -> JFK") in place of the model when it is already
 *    cached (ui::look::Feature::RouteOnTags).
 *
 * The fonts are ASCII only, so both arrows are drawn shapes, not glyphs. This module
 * is the pure part: the climb hysteresis, the route text, and the shapes with their
 * 4-bit coverage (the same coverage the tag text carries, so the tag cache stores and
 * replays them like glyph pixels). radar_display measures with the tag font, places
 * the shapes and draws them. No graphics or services here, so the native tests run it.
 */
namespace ui::tag_extras {

/** The arrow appears at this vertical rate (ft/min, either way)... */
constexpr int kClimbOnFpm = 500;
/** ...and stays until the rate drops below this, so a rate wobbling around 500 ft/min
 *  (readsb reports it in 64 ft/min steps) cannot make it flicker. */
constexpr int kClimbOffFpm = 300;

/**
 * Arrow for this poll given last poll's: +1 climbing, -1 descending, 0 none. No arrow
 * without a rate or on the ground. Applying it twice with the same rate gives the same
 * answer, so extra view rebuilds within one poll are harmless.
 */
int8_t climbState(int8_t previous, int rate_fpm, bool rate_known, bool on_ground);

/** Spaces between the two codes on a route line; the arrow is drawn in that gap. */
constexpr char kRouteGap[] = "   ";
constexpr size_t kRouteGapLen = sizeof(kRouteGap) - 1;

/**
 * origin + kRouteGap + dest into out ("TPA   JFK"). Returns the origin's length (where
 * the gap starts; 1..), or 0 with out empty when a code is missing or it does not fit.
 */
uint8_t formatRoute(const char* origin, const char* dest, char* out, size_t out_len);

/** Tag font numbers the shapes scale with, so they shrink with the busy-sky font. */
struct Metrics {
  int cap_h = 0;      ///< cap height above the baseline, px
  int space_adv = 0;  ///< advance of a space, px
};

/** Px between line 1's ink and the climb arrow. */
int climbGapPx(const Metrics& m);
/** Width of the climb arrow, px. */
int climbWidthPx(const Metrics& m);
/** What the climb arrow adds to line 1's width. */
inline int climbExtraPx(const Metrics& m) { return climbGapPx(m) + climbWidthPx(m); }

/** One or two convex polygons (3..4 vertices each). A pixel's coverage counts the
 *  samples inside either part, so a two-part arrow has no seam where they meet. */
struct Shape {
  float x[2][4] = {};
  float y[2][4] = {};
  uint8_t n[2] = {0, 0};
  uint8_t parts = 0;
};

/** Up (dir > 0) or down triangle, left edge at x_left, centered on the cap height of
 *  a line whose baseline is at `baseline`. Empty for dir == 0. */
Shape climbArrow(int8_t dir, int x_left, int baseline, const Metrics& m);

/** Right-pointing arrow in the gap [x0, x1) between two codes on a line with this
 *  baseline. Empty when the gap is too narrow to hold one. */
Shape routeArrow(int x0, int x1, int baseline, const Metrics& m);

/** Box [x0, x1) x [y0, y1) holding every pixel forEachPixel() can report. False when
 *  the shape is empty. */
bool bounds(const Shape& s, int* x0, int* y0, int* x1, int* y1);

/** Every pixel the shape covers, row by row, left to right, with its 4-bit coverage
 *  (1..15) from 4 x 4 samples. Pixel (x, y) is the square [x, x + 1) x [y, y + 1). */
using PixelFn = void (*)(void* ctx, int x, int y, uint8_t a4);
void forEachPixel(const Shape& s, PixelFn fn, void* ctx);

}  // namespace ui::tag_extras
