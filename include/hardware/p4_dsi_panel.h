#pragma once

/**
 * ESP32-P4 MIPI-DSI panel driver for the vendored Arduino_GFX 1.3.7.
 *
 * The rest of FlightScnr talks to the panel as an Arduino_TFT (address window +
 * writePixels / writeRepeat). On the P4 the panel is a DPI framebuffer in PSRAM
 * that the DSI peripheral scans out continuously, so this driver:
 *   - P4FramebufferBus: an Arduino_DataBus whose "pixel stream" lands in the
 *     current address window of the framebuffer, and which writes dirty rows
 *     back from cache on endWrite() so the DSI DMA sees them.
 *   - Arduino_P4Dsi: an Arduino_TFT that brings up the DSI bus, sends the
 *     vendor init table and maps writeAddrWindow() onto the bus window.
 *
 * Rotation (FLIGHTSCNR_DISPLAY_ROTATION, board header): the app always draws an
 * upright 720x720 picture into a buffer of its own; a small task turns each changed
 * box onto the scanned-out framebuffer (PPA, CPU fallback). Nothing above this
 * driver knows the screen is turned. Single buffer only.
 */

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)

#include <Arduino_GFX_Library.h>
#include <cstddef>
#include <cstdint>

struct P4DsiInitCmd {
  uint8_t cmd;
  const uint8_t* data;
  uint8_t data_bytes;
  uint16_t delay_ms;
};

struct P4DsiConfig {
  uint16_t width;
  uint16_t height;
  uint8_t lanes;
  uint32_t lane_mbps;
  uint32_t dpi_clock_mhz;
  uint32_t hsync_pulse;
  uint32_t hsync_back_porch;
  uint32_t hsync_front_porch;
  uint32_t vsync_pulse;
  uint32_t vsync_back_porch;
  uint32_t vsync_front_porch;
  int phy_ldo_chan;
  int phy_ldo_mv;
  const P4DsiInitCmd* init_cmds;
  size_t init_cmds_len;
};

class Arduino_P4Dsi;

class P4FramebufferBus : public Arduino_DataBus {
 public:
  P4FramebufferBus() = default;

  void attachFramebuffer(uint16_t* fb, uint16_t width, uint16_t height);
  void setWindow(int16_t x, int16_t y, uint16_t w, uint16_t h);
  /** Write back cached framebuffer rows touched since the last flush. */
  void flushDirty();
  /**
   * Send every later pixel write to `buf` (panel-sized, RGB565) instead of the
   * scanned-out framebuffer; nullptr goes back to the panel. Screen effects
   * (ui/screen_fx) use it so the app draws its next picture off-screen while the
   * effect owns the visible framebuffer.
   */
  void redirect(uint16_t* buf);
  /** The framebuffer the DSI scans out (never the redirect target). Null with the
   *  double buffer (config::kPanelDoubleBuffer): the scanned-out buffer alternates, so
   *  screen effects (ui/screen_fx) turn themselves off and screens switch instantly. */
  uint16_t* panelBuffer() const { return presenter_ != nullptr ? nullptr : panel_fb_; }
  /** Bounding box of every pixel window written since the last call; false if none. */
  bool takeTouched(int16_t* x0, int16_t* y0, int16_t* x1, int16_t* y1);

  /** The buffer draws land in (the hidden one with a double buffer). */
  uint16_t* drawBuffer() const { return fb_; }
  /** Double buffer: the panel to ask for a present when a write session ends. */
  void setPresenter(Arduino_P4Dsi* panel) { presenter_ = panel; }
  /** Rows written since the last present; false when none. Clears the range. */
  bool takePresentRows(int16_t* y0, int16_t* y1);
  /** Double buffer: draw into `fb` from now on (after a swap). */
  void switchDrawBuffer(uint16_t* fb) { fb_ = fb; }
  /** Turned panel: told the box (inclusive) of panel-buffer pixels each flush wrote
   *  back from cache. Writes that went to a redirect target are not reported. */
  using FlushListener = void (*)(int16_t x0, int16_t y0, int16_t x1, int16_t y1);
  void setFlushListener(FlushListener fn) { flush_listener_ = fn; }

  bool begin(int32_t speed = GFX_NOT_DEFINED, int8_t dataMode = GFX_NOT_DEFINED) override;
  void beginWrite() override;
  void endWrite() override;
  void writeCommand(uint8_t c) override;
  void writeCommand16(uint16_t c) override;
  void write(uint8_t d) override;
  void write16(uint16_t d) override;
  void writeRepeat(uint16_t p, uint32_t len) override;
  void writePixels(uint16_t* data, uint32_t len) override;
  void writeC8D8(uint8_t c, uint8_t d) override;
  void writeC16D16(uint16_t c, uint16_t d) override;
  void writeC8D16(uint8_t c, uint16_t d) override;
  void writeC8D16D16(uint8_t c, uint16_t d1, uint16_t d2) override;
  void writeC8D16D16Split(uint8_t c, uint16_t d1, uint16_t d2) override;
  void batchOperation(const uint8_t* operations, size_t len) override;
  void writeBytes(uint8_t* data, uint32_t len) override;

 private:
  inline void putPixel(uint16_t color);
  void markDirty(int16_t y0, int16_t y1);

  uint16_t* fb_ = nullptr;        // where writes land (panel_fb_ or a redirect)
  uint16_t* panel_fb_ = nullptr;  // scanned out by the DSI
  uint16_t fb_w_ = 0;
  uint16_t fb_h_ = 0;

  int16_t win_x0_ = 0;
  int16_t win_y0_ = 0;
  int16_t win_x1_ = 0;  // inclusive
  int16_t win_y1_ = 0;  // inclusive
  int16_t cur_x_ = 0;
  int16_t cur_y_ = 0;

  int16_t dirty_y0_ = INT16_MAX;
  int16_t dirty_y1_ = -1;
  // Accumulated for takeTouched(): window x span and written rows.
  int16_t touch_x0_ = INT16_MAX;
  int16_t touch_x1_ = -1;
  int16_t touch_y0_ = INT16_MAX;
  int16_t touch_y1_ = -1;
  // Rows changed since the last present (double buffer only).
  int16_t present_y0_ = INT16_MAX;
  int16_t present_y1_ = -1;
  // Box written since the last flush, for the flush listener (turned panel).
  int16_t flush_x0_ = INT16_MAX;
  int16_t flush_x1_ = -1;
  FlushListener flush_listener_ = nullptr;
  uint8_t write_depth_ = 0;
  Arduino_P4Dsi* presenter_ = nullptr;

  bool have_msb_ = false;
  uint8_t msb_ = 0;
};

class Arduino_P4Dsi : public Arduino_TFT {
 public:
  Arduino_P4Dsi(P4FramebufferBus* bus, int8_t rst, const P4DsiConfig& cfg);

  void writeAddrWindow(int16_t x, int16_t y, uint16_t w, uint16_t h) override;
  void setRotation(uint8_t r) override;
  void invertDisplay(bool i) override;
  void displayOn() override;
  void displayOff() override;
  /** Brightness is the LCD_BL PWM (display_brightness.cpp), not a DCS command. */
  void Display_Brightness(uint8_t brightness) override;

  /** The framebuffer draws go to (PSRAM). Reading it is fine; writes go through the
   *  bus so the dirty rows are written back from cache. With the double buffer this
   *  is the hidden buffer, which always holds the latest drawing. */
  uint16_t* framebuffer() const { return fb_bus_->drawBuffer(); }

  /**
   * Double buffer (config::kPanelDoubleBuffer): show what was drawn since the last
   * present. Waits for the vsync that switches buffers, then copies the changed
   * rows into the other buffer, which becomes the new draw buffer. No-op with one
   * buffer or when nothing changed.
   */
  void present();
  /** Frames: between beginFrame() and endFrame() writes are not presented on their
   *  own (endFrame() presents once). Outside a frame each finished write session is
   *  presented, so blocking screens (setup, portal) still update. Nestable. */
  void beginFrame();
  void endFrame();
  /** Called by the bus when its outermost write session ends. */
  void onWriteSessionEnd();
  bool doubleBuffered() const { return fbs_[1] != nullptr; }

  /**
   * Wait (up to timeout_ms) for the next VSYNC from the DPI controller, so a
   * full-screen write that starts now stays ahead of the scan-out (no tear line).
   * False on timeout, or right away when VSYNC events are unavailable.
   */
  bool waitVsync(uint32_t timeout_ms);

 protected:
  void tftInit() override;

 private:
  void sendDcs(uint8_t cmd, const uint8_t* data, size_t len);

  P4FramebufferBus* fb_bus_;
  P4DsiConfig cfg_;
  uint16_t* fb_ = nullptr;
  void* dbi_io_ = nullptr;     // esp_lcd_panel_io_handle_t
  void* dpi_panel_ = nullptr;  // esp_lcd_panel_handle_t
  // Double buffer state: both buffers, the one on screen, the vsync semaphore.
  uint16_t* fbs_[2] = {nullptr, nullptr};
  uint8_t shown_ = 0;
  void* vsync_sem_ = nullptr;  // SemaphoreHandle_t
  uint8_t frame_depth_ = 0;
  bool presenting_ = false;
  /** Start of the open frame, or the last present inside it. */
  unsigned long frame_mark_ms_ = 0;
};

namespace p4rot {
/** True once the picture is being turned onto the panel. */
bool active();
/** Pixels in this box (inclusive) of the upright picture changed and are written back
 *  from cache: turn them onto the panel soon. For code that writes the buffer
 *  hardware::panelScanoutBuffer() returns directly (screen effects). */
void markChanged(int16_t x0, int16_t y0, int16_t x1, int16_t y1);
/** Turn what changed since the last call onto the panel. Call once per loop pass;
 *  does nothing on other tasks or when nothing changed. */
void sync();
/** For the [diag] line: "off", "ppa" or "cpu", and the turns done since boot. */
const char* modeName();
uint32_t turnCount();
/** Average and longest turn (us) since the last call. */
void takeStats(uint32_t* avg_us, uint32_t* max_us);
}  // namespace p4rot

namespace p4scan {
/** Frames since boot in which the scan-out ran out of pixels (PSRAM too busy); each
 *  shows as a dark line or band. 0 when VSYNC events are not available. */
uint32_t underrunFrames();
/** Log "[dsi] scan-out underrun" when the count went up (at most once a second).
 *  Call from the loop. */
void poll();
}  // namespace p4scan

#endif  // FLIGHTSCNR_BOARD_WAVESHARE_P4_4C
