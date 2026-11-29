#pragma once

#include <cstdint>

/**
 * Anti-aliased shapes into an RGB565 RAM buffer (sprites, compose buffers).
 *
 * Edge pixels are blended with what is already in the buffer by how much of the
 * pixel the shape covers, so curves and diagonals come out smooth instead of as
 * hard stair-steps. Every shape stays inside the pixels the matching Arduino_GFX
 * primitive lights (coverage reaches zero at its boundary), so dirty-rect and
 * clip bounds sized for the old hard-edged shapes still hold.
 *
 * Pixel (x, y) has its center at (x, y). Angles: 0 deg = 3 o'clock, clockwise
 * (Arduino_GFX fillArc convention).
 */
namespace hardware::aa {

struct Target {
  uint16_t* px = nullptr;
  int stride = 0;  ///< pixels per row
  int w = 0;
  int h = 0;
};

/** fg over bg at coverage a (0..255), RGB565. */
inline uint16_t blend565(uint16_t fg, uint16_t bg, uint32_t a) {
  if (a >= 248) {
    return fg;
  }
  if (a < 8) {
    return bg;
  }
  // Spread 5-6-5 into 32 bits so all three channels mix in one multiply.
  const uint32_t f = (fg | (static_cast<uint32_t>(fg) << 16)) & 0x07E0F81Fu;
  const uint32_t b = (bg | (static_cast<uint32_t>(bg) << 16)) & 0x07E0F81Fu;
  const uint32_t a5 = (a + 4) >> 3;  // 0..32
  const uint32_t m = ((f * a5 + b * (32u - a5)) >> 5) & 0x07E0F81Fu;
  return static_cast<uint16_t>(m | (m >> 16));
}

/** Filled disc; lights the same pixels as Arduino_GFX fillCircle(cx, cy, r). */
void fillCircle(const Target& t, int cx, int cy, int r, uint16_t color);

/** One-pixel outline; same footprint as Arduino_GFX drawCircle. */
void drawCircle(const Target& t, int cx, int cy, int r, uint16_t color);

/**
 * Filled annulus sector between r_inner and r_outer (Arduino_GFX fillArc radii),
 * from start_deg clockwise through span_deg. span_deg >= 360 is a full ring. One
 * call may cross 3 o'clock: splitting there would leave a faint seam.
 */
void fillArc(const Target& t, int cx, int cy, int r_outer, int r_inner, float start_deg,
             float span_deg, uint16_t color);

/** Straight stroke of width 2 * half_width with square ends at the endpoints. */
void wideLine(const Target& t, float x0, float y0, float x1, float y1, float half_width,
              uint16_t color);

/** Filled convex polygon of 3..8 vertices in order (either winding). One call for a
 *  quad: two triangles sharing an edge leave a faint seam along it. */
void fillConvex(const Target& t, const float* vx, const float* vy, int n, uint16_t color);

/** Filled triangle (any winding). */
void fillTriangle(const Target& t, float x0, float y0, float x1, float y1, float x2,
                  float y2, uint16_t color);

/** Box blur of radius r along the rows (horizontal) or the columns of a w x h 8-bit
 *  grid, src into dst (not in place). Outside the grid counts as 0. Two passes each
 *  way come close to a Gaussian; used for soft shadows and text halos. */
void boxBlur8(const uint8_t* src, uint8_t* dst, int w, int h, int r, bool horizontal);

}  // namespace hardware::aa
