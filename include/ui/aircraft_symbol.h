#pragma once

#include <cstdint>

#include "ui/aircraft_icon.h"

class PlaneGfx;

namespace hardware {
class RowClip;
}

namespace services::adsb {
struct Aircraft;
}

namespace ui::aircraft_symbol {

/** Top-down aircraft glyph radius in pixels (for layout / dirty rects). */
int radiusPx();

/** Half the side of the compact (beyond-range rim) symbol, in pixels. */
int compactHalfPx();

/** Farthest pixel from the center that the full / compact symbol can light, at any
 *  heading and for any icon (some are drawn larger than the base side). */
int fullReachPx();
int compactReachPx();

/** Full-size symbol on the radar grid, rotated so nose points along heading_deg.
 *  Uses Pi-style category PNG silhouette when available; else vector V-wing.
 *  With a clip (RAM targets), only what it lets through is painted; when the icon
 *  cannot be drawn that way (the vector fallback does not clip) nothing is drawn and
 *  the result is false. */
bool draw(PlaneGfx& gfx, int cx, int cy, float heading_deg, uint16_t color,
          const services::adsb::Aircraft* aircraft = nullptr,
          const hardware::RowClip* clip = nullptr);

/** Smaller symbol for beyond-range rim markers; clip as for draw(). */
bool drawCompact(PlaneGfx& gfx, int cx, int cy, float heading_deg, uint16_t color,
                 const services::adsb::Aircraft* aircraft = nullptr,
                 const hardware::RowClip* clip = nullptr);

/** Every pixel draw() / drawCompact() can touch for this aircraft at this heading,
 *  relative to (cx, cy). Exact for icons (from the icon cache, shadow included); covers
 *  the vector fallback too, so it holds even if the icon cannot be drawn. */
aircraft_icon::Extent fullExtent(float heading_deg, const services::adsb::Aircraft* aircraft);
aircraft_icon::Extent compactExtent(float heading_deg,
                                    const services::adsb::Aircraft* aircraft);

}  // namespace ui::aircraft_symbol
