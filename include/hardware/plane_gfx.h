#pragma once

#include <Arduino_GFX_Library.h>
#include <cstdint>

#include "hardware/aa_font.h"

namespace hardware::aa {
struct Target;
}

enum class TextDatum : uint8_t {
  TopLeft,
  TopCenter,
  TopRight,
  MiddleLeft,
  MiddleCenter,
  MiddleRight,
  BottomLeft,
  BottomCenter,
  BottomRight,
};

/** Drawing helpers and text layout on top of Arduino_GFX (SH8601). */
class PlaneGfx {
 public:
  PlaneGfx() = default;

  void attach(Arduino_GFX* gfx, bool hardware_panel = false) {
    gfx_ = gfx;
    hardware_panel_ = hardware_panel;
  }
  /** Optional RGB565 framebuffer for AA text blending (sprites / offscreen). */
  void setFramebuffer(uint16_t* buf, int16_t w, int16_t h) {
    fb_ = buf;
    fb_w_ = w;
    fb_h_ = h;
  }
  Arduino_GFX* raw() const { return gfx_; }
  /** Anti-aliased circles, arcs, triangles and wide lines on RAM targets (sprites,
   *  offscreen canvas). On by default; panel targets always draw hard edges. Turn it
   *  off around code that erases a shape by drawing it again in the background
   *  colour: a smoothed edge does not cancel out that way. */
  void setSmooth(bool on) { smooth_ = on; }
  bool smooth() const { return smooth_; }
  /** RAM pixels this target draws into (sprites / offscreen compose), or null for a
   *  panel. Fast paths write here directly instead of going through Arduino_GFX. */
  uint16_t* framebuffer() const { return fb_; }
  int16_t framebufferWidth() const { return fb_w_; }
  int16_t framebufferHeight() const { return fb_h_; }

  void fillScreen(uint16_t color);
  void fillRect(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t color);
  void fillCircle(int16_t x, int16_t y, int16_t r, uint16_t color);
  void drawCircle(int16_t x, int16_t y, int16_t r, uint16_t color);
  /** Filled annulus sector. Angles: 0° = 3 o'clock, clockwise (Arduino_GFX). */
  void fillArc(int16_t x, int16_t y, int16_t r_outer, int16_t r_inner, float start_deg,
               float end_deg, uint16_t color);
  void fillTriangle(int16_t x0, int16_t y0, int16_t x1, int16_t y1, int16_t x2,
                    int16_t y2, uint16_t color);
  /** Convex quad, corners in order; one smooth shape (no seam along a diagonal). */
  void fillQuad(int16_t x0, int16_t y0, int16_t x1, int16_t y1, int16_t x2, int16_t y2,
                int16_t x3, int16_t y3, uint16_t color);
  void drawLine(int16_t x0, int16_t y0, int16_t x1, int16_t y1, uint16_t color);
  void drawWideLine(int16_t x0, int16_t y0, int16_t x1, int16_t y1, float half_width,
                    uint16_t color);

  uint16_t color565(uint8_t r, uint8_t g, uint8_t b) const;

  void setTextColor(uint16_t fg);
  void setTextColor(uint16_t fg, uint16_t bg);
  void setTextSize(uint8_t size);
  void setFont(const GFXfont* font);
  void setFont(const AaFont* font);
  void setTextDatum(TextDatum datum);
  void setTextWrap(bool wrap);
  /**
   * Tabular figures for anti-aliased fonts: digits 0-9 step by one fixed advance (the
   * widest digit's), each glyph centered in its cell, so a number that changes in
   * place (altitude, clock, countdown) keeps its width and does not jiggle. Digits
   * then count as their whole cell in textWidth() and the datum, so measuring and
   * drawing agree. Off by default; setFont() turns it off (displayFontApply() sets it
   * from the style, see displayFontTabular()).
   */
  void setTabularDigits(bool on) { tabular_digits_ = on; }
  bool tabularDigits() const { return tabular_digits_; }

  int textWidth(const char* text) const;
  int fontHeight() const;
  /**
   * Average luma (0–255) of framebuffer pixels in the rect. False when this
   * target has no framebuffer or the rect misses it.
   */
  bool averageLuma(int16_t x, int16_t y, int16_t w, int16_t h, uint8_t* out) const;
  void drawString(const char* text, int16_t x, int16_t y);
  /**
   * Coverage drawString() would paint for `text` at (x, y) with the current font and
   * datum, max-combined into an 8-bit mask (mask_w x mask_h, x/y in mask pixels).
   * For halos and shadows behind text. False without an anti-aliased font.
   */
  bool stringCoverage(const char* text, int16_t x, int16_t y, uint8_t* mask, int mask_w,
                      int mask_h) const;
  /** One pixel of a string: 4-bit coverage a4 (1..15) at (x, y). */
  using StringPixelFn = void (*)(void* ctx, int x, int y, uint8_t a4);
  /**
   * Every pixel drawString(text, x, y) blends into a RAM target (transparent text)
   * with `datum` and the current font, in the order it blends them and unclipped:
   * same glyph placement (datum, tabular digits, 2x2 snap). Blending each one with
   * hardware::aa::blend565a4() in that order gives exactly drawString()'s pixels, so
   * a caller can cache a string and replay it. False without an anti-aliased font.
   */
  bool forEachStringPixel(const char* text, int16_t x, int16_t y, TextDatum datum,
                          StringPixelFn fn, void* ctx) const;
  /** Box [x0, x1) x [y0, y1) holding every pixel forEachStringPixel() can report (the
   *  glyph cells). False when the string draws nothing or there is no AA font. */
  bool stringInkBounds(const char* text, int16_t x, int16_t y, TextDatum datum, int16_t* x0,
                       int16_t* y0, int16_t* x1, int16_t* y1) const;

  void startWrite();
  void endWrite();

  /**
   * Frames for the tear-free panel option (config::kPanelDoubleBuffer, P4): drawing
   * between beginFrame() and endFrame() is shown at once, at the next vsync, when the
   * outermost endFrame() runs. Without the option, or on other boards, these do
   * nothing. Use PanelFrame below.
   */
  void beginFrame();
  void endFrame();

  /** Redirect all drawing into a full-screen RAM canvas, then blit it to the
   *  panel in one aligned pass on endOffscreen(). Lets 1-bit glyphs render at
   *  full resolution on panels that quantize direct pixel writes to a 2x2 grid
   *  (CO5300 / pixelAlign2). On the P4 framebuffer panel it is how full-screen
   *  pages get anti-aliased shapes (the canvas is a RAM target) and land in one
   *  piece instead of drawing step by step. No-op returning false on the other
   *  panels, when a panel write session is open, or when the canvas allocation
   *  fails. */
  bool beginOffscreen();
  void endOffscreen();
  /**
   * Finish an offscreen compose but flush only one region. The cached canvas
   * retains the rest of the previous frame, allowing small dynamic labels to
   * update without a full-screen redraw.
   */
  void endOffscreenRegion(int16_t x, int16_t y, int16_t w, int16_t h);

  void draw16bitRGBBitmap(int16_t x, int16_t y, const uint16_t* bitmap, int16_t w,
                          int16_t h);
  void draw16bitRGBBitmap(int16_t x, int16_t y, const uint16_t* bitmap,
                          uint16_t transparent_color, int16_t w, int16_t h);
  /** Copies a screen region to the hardware panel. */
  void blitRegionFromBuffer(int16_t x, int16_t y, int16_t w, int16_t h,
                            const uint16_t* src, int16_t src_stride);

 private:
  Arduino_GFX* gfx_ = nullptr;
  bool hardware_panel_ = false;
  TextDatum datum_ = TextDatum::TopLeft;
  uint8_t write_depth_ = 0;

  const AaFont* aa_font_ = nullptr;
  uint16_t text_fg_ = 0xFFFF;
  uint16_t text_bg_ = 0xFFFF;
  bool text_transparent_ = true;

  uint16_t* fb_ = nullptr;
  int16_t fb_w_ = 0;
  int16_t fb_h_ = 0;
  bool smooth_ = true;
  bool tabular_digits_ = false;
  // Tabular digit advance of the current AA font (computed on first use).
  mutable const AaFont* tab_font_ = nullptr;
  mutable int16_t tab_advance_ = 0;

  // Offscreen compose state (see beginOffscreen): a cached full-screen canvas
  // that temporarily replaces gfx_ so draws bypass the panel's 2x2 alignment.
  Arduino_GFX* offscreen_canvas_ = nullptr;
  uint16_t* offscreen_buf_ = nullptr;
  Arduino_GFX* saved_gfx_ = nullptr;
  bool saved_hardware_panel_ = false;
  bool offscreen_active_ = false;

  bool targetUsesPixelAlign2() const;
  /** Whether beginOffscreen() composes in RAM for this panel (see there). */
  bool offscreenWorthwhile() const;
  /** Fixed digit advance when tabular digits are on, else 0. */
  int16_t tabularAdvance() const;
  /** The RAM buffer for anti-aliased shapes, or false (hard-edged Arduino_GFX). */
  bool smoothTarget(hardware::aa::Target* out) const;
  void drawLinePixelAlign2(int16_t x0, int16_t y0, int16_t x1, int16_t y1,
                           uint16_t color);
  /** Single SPI flush to the hardware panel. */
  void panelFlushBitmap(int16_t x, int16_t y, int16_t w, int16_t h,
                        const uint16_t* src);
  void drawLineInternal(int16_t x0, int16_t y0, int16_t x1, int16_t y1,
                        uint16_t color);
  void mapDatum(const char* text, int16_t x, int16_t y, int16_t* out_x,
                int16_t* out_y) const;
  void mapDatumAs(TextDatum datum, const char* text, int16_t x, int16_t y, int16_t* out_x,
                  int16_t* out_y) const;
  /** drawAaString()'s glyph walk: fn(ox, oy, glyph) for each glyph with pixels, at its
   *  top-left, from the datum-mapped and snapped cursor. */
  template <typename Fn>
  void forEachAaGlyph(const char* text, int16_t x, int16_t y, TextDatum datum, Fn&& fn) const;
  void getAaTextBounds(const char* text, int16_t x, int16_t y, int16_t* x1,
                       int16_t* y1, uint16_t* w, uint16_t* h) const;
  void drawAaString(const char* text, int16_t cursor_x, int16_t cursor_y);
};

/** Drawing-time counters. Each add() sums time per kind; about every 10 s one
 *  "[perf] ..." line reports the totals since the previous line (nothing when idle). */
namespace gfx_perf {
enum class Kind : uint8_t { Icon, IconMiss, Text, Flush, kCount };
void add(Kind kind, uint32_t us);
}  // namespace gfx_perf

/** RAII hardware panel SPI session for one composited frame. */
class PanelSession {
 public:
  explicit PanelSession(PlaneGfx& gfx) : gfx_(&gfx) { gfx_->startWrite(); }
  ~PanelSession() { gfx_->endWrite(); }

  PanelSession(const PanelSession&) = delete;
  PanelSession& operator=(const PanelSession&) = delete;

 private:
  PlaneGfx* gfx_;
};

/** RAII frame for PlaneGfx::beginFrame() / endFrame() (tear-free panel option). */
class PanelFrame {
 public:
  explicit PanelFrame(PlaneGfx& gfx) : gfx_(&gfx) { gfx_->beginFrame(); }
  ~PanelFrame() { gfx_->endFrame(); }

  PanelFrame(const PanelFrame&) = delete;
  PanelFrame& operator=(const PanelFrame&) = delete;

 private:
  PlaneGfx* gfx_;
};

/** Off-screen buffer for static radar grid (uses PSRAM when available). */
class PlaneGfxSprite {
 public:
  explicit PlaneGfxSprite(PlaneGfx* parent);
  ~PlaneGfxSprite();

  bool createSprite(int16_t w, int16_t h);
  void deleteSprite();
  bool ready() const { return buffer_ != nullptr; }
  int16_t width() const { return width_; }
  int16_t height() const { return height_; }
  const uint16_t* buffer() const { return buffer_; }
  uint16_t* bufferMut() { return buffer_; }

  PlaneGfx& gfx() { return canvas_; }
  void pushSprite(int16_t x, int16_t y);
  /** Blit sprite skipping pixels equal to transparent_color (non-blocking overlay). */
  void pushSprite(int16_t x, int16_t y, uint16_t transparent_color);

 private:
  PlaneGfx* parent_ = nullptr;
  PlaneGfx canvas_;
  uint16_t* buffer_ = nullptr;
  int16_t width_ = 0;
  int16_t height_ = 0;
};
