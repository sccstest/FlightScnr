#pragma once

#include "hardware/plane_gfx.h"

extern PlaneGfx tft;

void displayInit();
void planeGfxPanelLockInit();

/** Put the panel into sleep mode (display off, low power). On the 4C the backlight
 *  fades out first and the panel sleeps once it is dark (see displayTick). */
void displaySleep();
/** Wake the panel from sleep mode (4C: the backlight fades back in). */
void displayWake();
/** Finish a deferred sleep once its fade-out is done. Call every loop pass; ~free. */
void displayTick();

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
namespace hardware {
/** The framebuffer the DSI scans out. With a turned panel (FLIGHTSCNR_DISPLAY_ROTATION)
 *  this is the upright picture the driver turns onto the panel: after writing it
 *  directly (and writing back from cache), call panelScanoutChanged(). */
uint16_t* panelScanoutBuffer();
/** Pixels in this box (inclusive) of panelScanoutBuffer() were written directly and are
 *  in memory: show them. Needed only on a turned panel; free otherwise. */
void panelScanoutChanged(int16_t x0, int16_t y0, int16_t x1, int16_t y1);
/** Turned panel: show everything drawn so far. Call once per loop pass; ~free. */
void panelSync();
/** Send later panel writes to `buf` (720x720 RGB565) instead; nullptr = the panel. */
void panelRedirectWrites(uint16_t* buf);
/** Bounding box of panel writes since the last call (wherever they landed). */
bool panelTakeTouched(int16_t* x0, int16_t* y0, int16_t* x1, int16_t* y1);
/** Wait up to timeout_ms for the next VSYNC; false if none came or none exist. */
bool panelWaitVsync(uint32_t timeout_ms);
}  // namespace hardware
#endif
