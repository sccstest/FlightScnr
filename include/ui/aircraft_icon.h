#pragma once

#include <cstdint>

class PlaneGfx;

namespace hardware {
class RowClip;
}

namespace services::adsb {
struct Aircraft;
}

namespace ui::aircraft_icon {

/** Resolve Pi-style icon category id for an aircraft (ICAO type + heuristics). */
uint8_t resolveCategory(const services::adsb::Aircraft& aircraft);

/** True when a flash silhouette exists for this category id. */
bool hasIcon(uint8_t category);

/** Icon category is a (civil or military) helicopter. */
bool isHelicopterIcon(uint8_t category);
/** Icon category is typical private / general aviation: single or twin prop,
 *  business jet, glider, balloon. */
bool isGeneralAviationIcon(uint8_t category);

/** Draw tinted, heading-rotated silhouette. Returns false → caller should vector-fallback.
 *  With a clip (RAM targets only), only the pixels it lets through are painted; false
 *  then also when the target has no framebuffer. */
bool draw(PlaneGfx& gfx, int cx, int cy, float heading_deg, uint16_t color, uint8_t category,
          int base_side_px, const hardware::RowClip* clip = nullptr);

/** Pixels draw() can touch for one icon, relative to its center: [x0, x1) x [y0, y1).
 *  A plain aggregate (no member initializers), so Extent{x0, y0, x1, y1} also builds
 *  with the S3 toolchain's C++11; Extent{} is all zero. */
struct Extent {
  int16_t x0;
  int16_t y0;
  int16_t x1;
  int16_t y1;
};

/** Exact extent of what draw() paints for this icon at this heading (drop shadow
 *  included), from its cached mask (built on a miss; draw() then reuses it). False
 *  when draw() would not draw it (no icon, absurd size, out of memory). */
bool extent(uint8_t category, int base_side_px, float heading_deg, Extent* out);

/** Farthest pixel offset from the center that draw() can touch at this base side,
 *  for the largest icon (some are scaled up, e.g. the glider at 150%), drop shadow
 *  included. */
int maxReachPx(int base_side_px);

/** Drop shadow opacity under icons drawn into RAM targets, 0 (none) to 255 (full).
 *  The radar sets it from how light the map is. 4C only; a no-op elsewhere. */
void setShadowStrength(uint8_t strength);

}  // namespace ui::aircraft_icon
