#pragma once

#include "hardware/plane_gfx.h"

/**
 * Sky events UI (Waveshare 4C): the countdown banner along the top band of the radar,
 * the ISS marker on the radar edge during a pass, and the tap-through detail page.
 * Data comes from services/sky_events.h.
 */
namespace ui::sky {

/** Call every loop(). Repaints the banner strip on the radar when its text changes. */
void tick(bool radar_visible);

/** Draw the banner + ISS marker into the radar frame being composed. */
void drawRadarOverlay(PlaneGfx& gfx);
/** The two halves of drawRadarOverlay(), in its order: ISS marker, then banner. */
void drawRadarMarker(PlaneGfx& gfx);
void drawRadarBanner(PlaneGfx& gfx);

/** Area the banner can cover while one is shown (false when none is). Plane tags
 *  keep out of it. */
bool bannerBounds(int* x, int* y, int* w, int* h);

/** Pixels drawRadarOverlay() can touch right now: the banner (b*) and the ISS marker
 *  (m*). An absent part gets w = h = 0. False when neither is shown. */
bool overlayDrawBounds(int* bx, int* by, int* bw, int* bh, int* mx, int* my, int* mw,
                       int* mh);

/** True when a radar tap at (x, y) lands on the banner. */
bool bannerHit(int x, int y);

/** Full-screen detail page for the event the banner shows. Drawn into a RAM sprite
 *  and copied to the panel in one go, so the once-a-second refresh never flashes. */
void detailDraw();
/** While the detail page is open: redraw once a second (countdowns) and shrink the
 *  auto-return ring on the rim. */
void detailTick();
/** Auto-return countdown shown as a ring on the rim, like the flight detail page:
 *  full at started_ms, gone timeout_ms later (when the caller returns to the radar). */
void detailSetCountdown(unsigned long started_ms, unsigned long timeout_ms);
/** Free the detail page's sprite (call when leaving the page). */
void detailRelease();

}  // namespace ui::sky
