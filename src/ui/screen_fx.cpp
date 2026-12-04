// Every effect frame blends or copies the whole 720x720 screen; the framework
// default is -Os.
#pragma GCC optimize("O2")

#include "ui/screen_fx.h"

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)

#include <Arduino.h>
#include <esp_cache.h>
#include <esp_heap_caps.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "config.h"
#include "hardware/display.h"
#include "ui/look_prefs.h"
#include "ui/ui_scale.h"

#if !defined(FLIGHTSCNR_SIM)
#include <driver/ppa.h>
#define FS_FX_PPA 1
#else
#define FS_FX_PPA 0  // the simulator has no PPA: the CPU path runs there
#endif

namespace ui::fx {
namespace {

constexpr int kW = config::kDisplayWidth;
constexpr int kH = config::kDisplayHeight;
constexpr size_t kPixels = static_cast<size_t>(kW) * static_cast<size_t>(kH);
constexpr size_t kBytes = kPixels * sizeof(uint16_t);
constexpr size_t kRowBytes = static_cast<size_t>(kW) * sizeof(uint16_t);
/** L1/L2 cache line: what the PPA needs for an output buffer. */
constexpr size_t kAlign = 128;

// Durations: short enough never to feel like waiting, long enough to read as motion.
constexpr unsigned long kCrossfadeMs = 220;
constexpr unsigned long kSlideMs = 260;
constexpr unsigned long kZoomMs = 240;
constexpr unsigned long kRippleMs = 420;
/** At most ~70 frames per second; the loop gets the rest of the time. */
constexpr unsigned long kMinFrameGapMs = 14;
/** One scan-out is ~7.6 ms (80 MHz DPI clock, 800x760 total), so this always sees one. */
constexpr uint32_t kVsyncWaitMs = 12;
/** Give the 1-3 MB of PSRAM back after this long without an effect. */
constexpr unsigned long kReleaseAfterIdleMs = 60000;
/** CPU frames are written in bands; each band is written back from cache at once, so
 *  the scan-out sees the frame top-down, roughly in step with the writer. */
constexpr int kBandRows = 48;

// ---- buffers -------------------------------------------------------------------

uint16_t* s_shadow = nullptr;  // where the app draws while an effect runs
uint16_t* s_old = nullptr;     // the picture before a screen change
uint16_t* s_tmp = nullptr;     // PPA zoom: the scaled frame before its blend

uint16_t* allocScreen() {
  return static_cast<uint16_t*>(
      heap_caps_aligned_alloc(kAlign, kBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
}

bool ensureBuffer(uint16_t** buf, const char* what) {
  if (*buf != nullptr) {
    return true;
  }
  *buf = allocScreen();
  if (*buf == nullptr) {
    static unsigned long s_last_log_ms = 0;
    const unsigned long now = millis();
    if (s_last_log_ms == 0 || now - s_last_log_ms > 60000UL) {
      s_last_log_ms = now;
      Serial.printf("[fx] no PSRAM for the %s buffer (%lu B): instant switch\n", what,
                    static_cast<unsigned long>(kBytes));
    }
    return false;
  }
  return true;
}

#if FS_FX_PPA
/** Full-screen scratch for a self-check reference (only its check band is used). */
uint16_t* checkScratch() { return ensureBuffer(&s_tmp, "check") ? s_tmp : nullptr; }
#endif

void freeBuffer(uint16_t** buf) {
  if (*buf != nullptr) {
    heap_caps_free(*buf);
    *buf = nullptr;
  }
}

/** CPU wrote `bytes` at p: push it to PSRAM so the DSI / PPA DMA see it. */
inline void writeBack(void* p, size_t bytes) {
  esp_cache_msync(p, bytes, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
}

inline uint16_t* panelFb() { return hardware::panelScanoutBuffer(); }

void discardTouched() {
  int16_t a = 0, b = 0, c = 0, d = 0;
  (void)hardware::panelTakeTouched(&a, &b, &c, &d);
}

// ---- pixel helpers -------------------------------------------------------------

inline uint32_t spread565(uint16_t c) {
  return (c | (static_cast<uint32_t>(c) << 16)) & 0x07E0F81Fu;
}

/** fg over bg, a5 = 0..32. */
inline uint16_t mix565(uint16_t fg, uint16_t bg, uint32_t a5) {
  const uint32_t m = ((spread565(fg) * a5 + spread565(bg) * (32u - a5)) >> 5) & 0x07E0F81Fu;
  return static_cast<uint16_t>(m | (m >> 16));
}

inline uint32_t luma565(uint16_t c) {
  const uint32_t r = (c >> 11) & 0x1F;
  const uint32_t g = (c >> 5) & 0x3F;
  const uint32_t b = c & 0x1F;
  return (r * 8u * 77u + g * 4u * 150u + b * 8u * 29u) >> 8;  // 0..255
}

inline float clamp01(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }
inline float easeOutCubic(float t) {
  const float u = 1.0f - clamp01(t);
  return 1.0f - u * u * u;
}
inline float smoothstep(float e0, float e1, float t) {
  const float x = clamp01((t - e0) / (e1 - e0));
  return x * x * (3.0f - 2.0f * x);
}
inline uint32_t toA5(float f) { return static_cast<uint32_t>(lroundf(clamp01(f) * 32.0f)); }

// ---- CPU kernels -----------------------------------------------------------------
// All write rows [y0, y1) of dst and leave them written back for the DSI.

void cpuBlend(uint16_t* dst, const uint16_t* bg, const uint16_t* fg, uint32_t a5, int y0,
              int y1) {
  for (int b0 = y0; b0 < y1; b0 += kBandRows) {
    const int b1 = std::min(y1, b0 + kBandRows);
    const size_t off = static_cast<size_t>(b0) * kW;
    const size_t n = static_cast<size_t>(b1 - b0) * kW;
    if (a5 == 0) {
      memcpy(dst + off, bg + off, n * sizeof(uint16_t));
    } else if (a5 >= 32) {
      memcpy(dst + off, fg + off, n * sizeof(uint16_t));
    } else {
      const uint32_t ia = 32u - a5;
      uint16_t* d = dst + off;
      const uint16_t* b = bg + off;
      const uint16_t* f = fg + off;
      for (size_t i = 0; i < n; ++i) {
        const uint32_t m = ((spread565(f[i]) * a5 + spread565(b[i]) * ia) >> 5) & 0x07E0F81Fu;
        d[i] = static_cast<uint16_t>(m | (m >> 16));
      }
    }
    writeBack(dst + off, n * sizeof(uint16_t));
  }
}

/** Push slide: `from` leaves by `d` pixels in the slide direction, `to` follows it in. */
void cpuSlide(uint16_t* dst, const uint16_t* from, const uint16_t* to, Transition dir, int d) {
  for (int b0 = 0; b0 < kH; b0 += kBandRows) {
    const int b1 = std::min(kH, b0 + kBandRows);
    for (int y = b0; y < b1; ++y) {
      uint16_t* row = dst + static_cast<size_t>(y) * kW;
      switch (dir) {
        case Transition::SlideLeft: {
          const uint16_t* a = from + static_cast<size_t>(y) * kW;
          const uint16_t* b = to + static_cast<size_t>(y) * kW;
          memcpy(row, a + d, static_cast<size_t>(kW - d) * sizeof(uint16_t));
          memcpy(row + (kW - d), b, static_cast<size_t>(d) * sizeof(uint16_t));
          break;
        }
        case Transition::SlideRight: {
          const uint16_t* a = from + static_cast<size_t>(y) * kW;
          const uint16_t* b = to + static_cast<size_t>(y) * kW;
          memcpy(row, b + (kW - d), static_cast<size_t>(d) * sizeof(uint16_t));
          memcpy(row + d, a, static_cast<size_t>(kW - d) * sizeof(uint16_t));
          break;
        }
        case Transition::SlideUp: {
          const int sy = y + d;
          const uint16_t* src = sy < kH ? from + static_cast<size_t>(sy) * kW
                                        : to + static_cast<size_t>(sy - kH) * kW;
          memcpy(row, src, kRowBytes);
          break;
        }
        case Transition::SlideDown:
        default: {
          const uint16_t* src = y < d ? to + static_cast<size_t>(kH - d + y) * kW
                                      : from + static_cast<size_t>(y - d) * kW;
          memcpy(row, src, kRowBytes);
          break;
        }
      }
    }
    writeBack(dst + static_cast<size_t>(b0) * kW,
              static_cast<size_t>(b1 - b0) * kRowBytes);
  }
}

/** Source index for magnification k about the screen center (nearest pixel). */
inline int magSrc(int x, int size, float k) {
  const float c = 0.5f * static_cast<float>(size);
  const int s = static_cast<int>(floorf(c + (static_cast<float>(x) + 0.5f - c) / k));
  return s < 0 ? 0 : (s >= size ? size - 1 : s);
}

/** dst = mag(p, k) with q blended over it at q_a5 (rows y0..y1). */
void cpuZoom(uint16_t* dst, const uint16_t* p, const uint16_t* q, float k, uint32_t q_a5,
             int y0, int y1) {
  // Column lookup for this frame's scale (in PSRAM: internal RAM is kept for Wi-Fi).
  static int16_t* s_cols = nullptr;
  if (s_cols == nullptr) {
    s_cols = static_cast<int16_t*>(
        heap_caps_malloc(kW * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (s_cols == nullptr) {
      cpuBlend(dst, s_shadow, s_shadow, 0, y0, y1);  // no table: the end picture at once
      return;
    }
  }
  for (int x = 0; x < kW; ++x) {
    s_cols[x] = static_cast<int16_t>(magSrc(x, kW, k));
  }
  for (int b0 = y0; b0 < y1; b0 += kBandRows) {
    const int b1 = std::min(y1, b0 + kBandRows);
    for (int y = b0; y < b1; ++y) {
      uint16_t* d = dst + static_cast<size_t>(y) * kW;
      if (q_a5 >= 32) {
        memcpy(d, q + static_cast<size_t>(y) * kW, kRowBytes);
        continue;
      }
      const uint16_t* prow = p + static_cast<size_t>(magSrc(y, kH, k)) * kW;
      if (q_a5 == 0) {
        for (int x = 0; x < kW; ++x) d[x] = prow[s_cols[x]];
      } else {
        const uint16_t* qrow = q + static_cast<size_t>(y) * kW;
        for (int x = 0; x < kW; ++x) d[x] = mix565(qrow[x], prow[s_cols[x]], q_a5);
      }
    }
    writeBack(dst + static_cast<size_t>(b0) * kW,
              static_cast<size_t>(b1 - b0) * kRowBytes);
  }
}

// ---- PPA (device only) -----------------------------------------------------------
// The PPA blends / scales the full screen in a few ms, far quicker than the CPU, so a
// frame ends well inside one scan-out. Each operation is checked once against the
// CPU kernel on a band of the first frame that uses it; any mismatch or error turns
// it off for good and the CPU path takes over.

enum class PpaState : uint8_t { Untested, On, Off };

#if FS_FX_PPA
PpaState s_ppa_blend = PpaState::Untested;
PpaState s_ppa_srm = PpaState::Untested;
ppa_client_handle_t s_blend_client = nullptr;
ppa_client_handle_t s_srm_client = nullptr;

constexpr int kCheckY0 = kH / 2 - 16;
constexpr int kCheckRows = 32;

bool ppaClient(ppa_operation_t op, ppa_client_handle_t* out) {
  if (*out != nullptr) {
    return true;
  }
  ppa_client_config_t cc = {};
  cc.oper_type = op;
  cc.max_pending_trans_num = 1;
  const esp_err_t err = ppa_register_client(&cc, out);
  if (err != ESP_OK || *out == nullptr) {
    Serial.printf("[fx] ppa client: %s\n", esp_err_to_name(err));
    *out = nullptr;
    return false;
  }
  return true;
}

/** Clients are held only while an effect runs: an idle PPA keeps no DMA channel or
 *  descriptors (internal RAM is what the Wi-Fi link needs). */
void releasePpaClients() {
  if (s_blend_client != nullptr) {
    ppa_unregister_client(s_blend_client);
    s_blend_client = nullptr;
  }
  if (s_srm_client != nullptr) {
    ppa_unregister_client(s_srm_client);
    s_srm_client = nullptr;
  }
}

/** Before the PPA writes `buf`: write back and drop its cached lines. */
inline void dropForDma(void* buf, size_t bytes) {
  esp_cache_msync(buf, bytes,
                  ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_INVALIDATE |
                      ESP_CACHE_MSYNC_FLAG_UNALIGNED);
}
/** After the PPA wrote `buf`: make CPU reads fetch the new pixels. */
inline void invalidateAfterDma(void* buf, size_t bytes) {
  esp_cache_msync(buf, bytes, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
}

/** fg over bg at a8 into out (full screen). */
bool ppaBlend(uint16_t* out, const uint16_t* bg, const uint16_t* fg, uint32_t a8) {
  if (!ppaClient(PPA_OPERATION_BLEND, &s_blend_client)) {
    return false;
  }
  ppa_blend_oper_config_t op;
  memset(&op, 0, sizeof(op));
  op.in_bg.buffer = bg;
  op.in_bg.pic_w = kW;
  op.in_bg.pic_h = kH;
  op.in_bg.block_w = kW;
  op.in_bg.block_h = kH;
  op.in_bg.blend_cm = PPA_BLEND_COLOR_MODE_RGB565;
  op.in_fg.buffer = fg;
  op.in_fg.pic_w = kW;
  op.in_fg.pic_h = kH;
  op.in_fg.block_w = kW;
  op.in_fg.block_h = kH;
  op.in_fg.blend_cm = PPA_BLEND_COLOR_MODE_RGB565;
  op.out.buffer = out;
  op.out.buffer_size = kBytes;
  op.out.pic_w = kW;
  op.out.pic_h = kH;
  op.out.blend_cm = PPA_BLEND_COLOR_MODE_RGB565;
  op.bg_alpha_update_mode = PPA_ALPHA_FIX_VALUE;
  op.bg_alpha_fix_val = 255;
  op.fg_alpha_update_mode = PPA_ALPHA_FIX_VALUE;
  op.fg_alpha_fix_val = a8 > 255 ? 255 : a8;
  op.mode = PPA_TRANS_MODE_BLOCKING;
  dropForDma(out, kBytes);
  const esp_err_t err = ppa_do_blend(s_blend_client, &op);
  invalidateAfterDma(out, kBytes);
  if (err != ESP_OK) {
    Serial.printf("[fx] ppa blend: %s\n", esp_err_to_name(err));
    return false;
  }
  return true;
}

/** out = src magnified by n/16 about the center. The PPA's scale has 1/16 steps; the
 *  output can be up to ~2 px short of the edges, where the round bezel hides it. */
bool ppaMagnify(uint16_t* out, const uint16_t* src, int n16) {
  if (!ppaClient(PPA_OPERATION_SRM, &s_srm_client)) {
    return false;
  }
  const int crop = (kW * 16) / n16;
  const int out_w = (crop * n16) / 16;
  ppa_srm_oper_config_t op;
  memset(&op, 0, sizeof(op));
  op.in.buffer = src;
  op.in.pic_w = kW;
  op.in.pic_h = kH;
  op.in.block_w = static_cast<uint32_t>(crop);
  op.in.block_h = static_cast<uint32_t>(crop);
  op.in.block_offset_x = static_cast<uint32_t>((kW - crop) / 2);
  op.in.block_offset_y = static_cast<uint32_t>((kH - crop) / 2);
  op.in.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
  op.out.buffer = out;
  op.out.buffer_size = kBytes;
  op.out.pic_w = kW;
  op.out.pic_h = kH;
  op.out.block_offset_x = static_cast<uint32_t>((kW - out_w) / 2);
  op.out.block_offset_y = static_cast<uint32_t>((kH - out_w) / 2);
  op.out.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
  op.rotation_angle = PPA_SRM_ROTATION_ANGLE_0;
  op.scale_x = static_cast<float>(n16) / 16.0f;
  op.scale_y = op.scale_x;
  op.mode = PPA_TRANS_MODE_BLOCKING;
  dropForDma(out, kBytes);
  const esp_err_t err = ppa_do_scale_rotate_mirror(s_srm_client, &op);
  invalidateAfterDma(out, kBytes);
  if (err != ESP_OK) {
    Serial.printf("[fx] ppa scale: %s\n", esp_err_to_name(err));
    return false;
  }
  return true;
}

/** Mean |diff| and mean signed diff per channel (8-bit units x100) of two bands. */
struct BandDiff {
  long mean_abs_x100 = 0;
  long bias_x100[3] = {0, 0, 0};
};

BandDiff compareBand(const uint16_t* a, const uint16_t* b, size_t n) {
  long abs_sum = 0;
  long bias[3] = {0, 0, 0};
  for (size_t i = 0; i < n; ++i) {
    const int ar = ((a[i] >> 11) & 0x1F) << 3, ag = ((a[i] >> 5) & 0x3F) << 2,
              ab = (a[i] & 0x1F) << 3;
    const int br = ((b[i] >> 11) & 0x1F) << 3, bgc = ((b[i] >> 5) & 0x3F) << 2,
              bb = (b[i] & 0x1F) << 3;
    abs_sum += std::abs(ar - br) + std::abs(ag - bgc) + std::abs(ab - bb);
    bias[0] += ar - br;
    bias[1] += ag - bgc;
    bias[2] += ab - bb;
  }
  BandDiff d;
  const long cnt = static_cast<long>(n);
  d.mean_abs_x100 = abs_sum * 100 / (cnt * 3);
  for (int c = 0; c < 3; ++c) d.bias_x100[c] = bias[c] * 100 / cnt;
  return d;
}

/** Exact 8-bit-alpha blend of rows y0..y1 (self-check reference only). */
void refBlend8(uint16_t* dst, const uint16_t* bg, const uint16_t* fg, uint32_t a8, int y0,
               int y1) {
  const uint32_t ia = 255u - a8;
  for (size_t i = static_cast<size_t>(y0) * kW; i < static_cast<size_t>(y1) * kW; ++i) {
    const uint32_t f = fg[i];
    const uint32_t b = bg[i];
    const uint32_t r = (((f >> 11) & 0x1F) * a8 + ((b >> 11) & 0x1F) * ia + 127) / 255;
    const uint32_t g = (((f >> 5) & 0x3F) * a8 + ((b >> 5) & 0x3F) * ia + 127) / 255;
    const uint32_t bl = ((f & 0x1F) * a8 + (b & 0x1F) * ia + 127) / 255;
    dst[i] = static_cast<uint16_t>((r << 11) | (g << 5) | bl);
  }
}

/** Check the PPA output band in fb against the CPU kernel's band in `ref`. */
bool ppaMatches(const char* what, const uint16_t* fb, const uint16_t* ref, long max_abs_x100,
                long max_bias_x100) {
  const size_t off = static_cast<size_t>(kCheckY0) * kW;
  const BandDiff d = compareBand(fb + off, ref + off, static_cast<size_t>(kCheckRows) * kW);
  const bool ok = d.mean_abs_x100 <= max_abs_x100 && std::abs(d.bias_x100[0]) <= max_bias_x100 &&
                  std::abs(d.bias_x100[1]) <= max_bias_x100 &&
                  std::abs(d.bias_x100[2]) <= max_bias_x100;
  Serial.printf("[fx] ppa %s self-check: %s (diff=%ld bias=%ld/%ld/%ld)\n", what,
                ok ? "ok, using PPA" : "no match, using CPU", d.mean_abs_x100, d.bias_x100[0],
                d.bias_x100[1], d.bias_x100[2]);
  return ok;
}

#endif  // FS_FX_PPA

// ---- state -----------------------------------------------------------------------

enum class Mode : uint8_t {
  Idle,    // the app draws straight to the panel
  Shadow,  // redirected; only an overlay (ripple) is drawn on the panel
  Anim,    // redirected; a transition or zoom renders full frames
};

Mode s_mode = Mode::Idle;
int s_depth = 0;
bool s_capturing = false;
unsigned long s_last_active_ms = 0;

struct Anim {
  bool zoom = false;
  Transition kind = Transition::Crossfade;
  float mag = 1.0f;
  unsigned long t0 = 0;
  unsigned long dur = 0;
  unsigned long last_frame_ms = 0;
  uint16_t frames = 0;
  uint32_t sum_us = 0;
  uint32_t max_us = 0;
  bool used_ppa = false;
  bool vsync = false;
  bool slow = false;  // endSlowCrossfade(): eased in and out, ~30 frames a second
};
Anim s_anim;
/** Slow crossfades (day / night map) step at ~30 fps: the change is gentle, and the
 *  radar keeps most of each loop pass for its own drawing meanwhile. */
constexpr unsigned long kSlowFrameGapMs = 33;

struct Ripple {
  bool on = false;
  int16_t x = 0;
  int16_t y = 0;
  unsigned long t0 = 0;
  unsigned long last_frame_ms = 0;
  bool box_valid = false;  // a ripple is on the panel inside box (Shadow mode)
  int16_t bx0 = 0, by0 = 0, bx1 = 0, by1 = 0;
};
Ripple s_ripple;

const char* kindName() {
  if (s_anim.zoom) {
    return s_anim.mag > 1.0f ? "zoom in" : "zoom out";
  }
  switch (s_anim.kind) {
    case Transition::Crossfade:
      return "crossfade";
    case Transition::SlideLeft:
      return "slide left";
    case Transition::SlideRight:
      return "slide right";
    case Transition::SlideUp:
      return "slide up";
    case Transition::SlideDown:
      return "slide down";
  }
  return "?";
}

void redirectToShadow() {
  hardware::panelRedirectWrites(s_shadow);
  discardTouched();
}

void redirectToPanel() { hardware::panelRedirectWrites(nullptr); }

/** Copy rows y0..y1, columns x0..x1 of the shadow to the panel. */
void copyShadowRect(int x0, int y0, int x1, int y1) {
  uint16_t* fb = panelFb();
  if (fb == nullptr || x1 < x0 || y1 < y0) {
    return;
  }
  const size_t w = static_cast<size_t>(x1 - x0 + 1);
  for (int y = y0; y <= y1; ++y) {
    const size_t off = static_cast<size_t>(y) * kW + static_cast<size_t>(x0);
    memcpy(fb + off, s_shadow + off, w * sizeof(uint16_t));
    writeBack(fb + off, w * sizeof(uint16_t));
  }
  hardware::panelScanoutChanged(static_cast<int16_t>(x0), static_cast<int16_t>(y0),
                                static_cast<int16_t>(x1), static_cast<int16_t>(y1));
}

void copyShadowFull() {
  uint16_t* fb = panelFb();
  if (fb == nullptr) {
    return;
  }
  for (int b0 = 0; b0 < kH; b0 += kBandRows) {
    const int b1 = std::min(kH, b0 + kBandRows);
    const size_t off = static_cast<size_t>(b0) * kW;
    const size_t bytes = static_cast<size_t>(b1 - b0) * kRowBytes;
    memcpy(fb + off, s_shadow + off, bytes);
    writeBack(fb + off, bytes);
  }
  hardware::panelScanoutChanged(0, 0, kW - 1, kH - 1);
}

/** App draws that landed in the shadow since the last call -> panel. */
void flushShadowTouched() {
  int16_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;
  if (hardware::panelTakeTouched(&x0, &y0, &x1, &y1)) {
    copyShadowRect(x0, y0, x1, y1);
  }
}

// ---- ripple ----------------------------------------------------------------------

constexpr float kRippleR0 = static_cast<float>(ui::sc(6));
constexpr float kRippleR1 = static_cast<float>(ui::sc(32));

/** Draw the ripple at its age t (0..1) over the panel pixels; returns its box. */
void drawRipple(uint16_t* fb, float t, int16_t* bx0, int16_t* by0, int16_t* bx1,
                int16_t* by1) {
  const float e = easeOutCubic(t);
  const float r = kRippleR0 + (kRippleR1 - kRippleR0) * e;
  const float hw = 3.5f - 1.8f * t;                    // ring half-width, px
  const float ring_a = 0.62f * powf(1.0f - t, 1.4f);   // ring strength
  const float fill_a = 0.18f * (1.0f - t) * (1.0f - t);  // soft disc inside
  const float outer = r + hw + 1.0f;
  const int x0 = std::max(0, static_cast<int>(floorf(s_ripple.x - outer)));
  const int x1 = std::min(kW - 1, static_cast<int>(ceilf(s_ripple.x + outer)));
  const int y0 = std::max(0, static_cast<int>(floorf(s_ripple.y - outer)));
  const int y1 = std::min(kH - 1, static_cast<int>(ceilf(s_ripple.y + outer)));
  *bx0 = static_cast<int16_t>(x0);
  *by0 = static_cast<int16_t>(y0);
  *bx1 = static_cast<int16_t>(x1);
  *by1 = static_cast<int16_t>(y1);
  if (x1 < x0 || y1 < y0) {
    return;
  }
  const float outer2 = outer * outer;
  for (int y = y0; y <= y1; ++y) {
    uint16_t* row = fb + static_cast<size_t>(y) * kW;
    const float dy = static_cast<float>(y) - s_ripple.y;
    for (int x = x0; x <= x1; ++x) {
      const float dx = static_cast<float>(x) - s_ripple.x;
      const float d2 = dx * dx + dy * dy;
      if (d2 > outer2) {
        continue;
      }
      const float d = sqrtf(d2);
      const float ring = clamp01(hw + 0.5f - fabsf(d - r)) * ring_a;
      const float disc = clamp01(r + 0.5f - d) * fill_a;
      const float a = ring + (1.0f - ring) * disc;
      const uint32_t a5 = toA5(a);
      if (a5 == 0) {
        continue;
      }
      // Lightness contrast, not hue (the owner is red-green colour blind): light ink
      // on dark pixels, dark ink on light ones (light map styles, white cards).
      const uint16_t px = row[x];
      const uint16_t ink = luma565(px) < 150 ? 0xFFFF : 0x18E3;
      row[x] = mix565(ink, px, a5);
    }
    writeBack(row + x0, static_cast<size_t>(x1 - x0 + 1) * sizeof(uint16_t));
  }
}

float rippleAge(unsigned long now) {
  return static_cast<float>(now - s_ripple.t0) / static_cast<float>(kRippleMs);
}

/** Shadow mode: put back the panel pixels under the last ripple frame. */
void eraseRipple() {
  if (s_ripple.box_valid) {
    copyShadowRect(s_ripple.bx0, s_ripple.by0, s_ripple.bx1, s_ripple.by1);
    s_ripple.box_valid = false;
  }
}

void enterShadow() {
  uint16_t* fb = panelFb();
  if (fb == nullptr || !ensureBuffer(&s_shadow, "shadow")) {
    s_ripple.on = false;
    return;
  }
  memcpy(s_shadow, fb, kBytes);
  writeBack(s_shadow, kBytes);
  redirectToShadow();
  s_mode = Mode::Shadow;
}

void leaveToIdle() {
#if defined(FLIGHTSCNR_SIM)
  // Simulator self-test: handing the panel back, it must hold exactly the app's own
  // picture (what the instant switch would show): no ripple or frame left behind.
  if (s_shadow != nullptr && panelFb() != nullptr) {
    const uint16_t* fb = panelFb();
    size_t differ = 0;
    for (size_t i = 0; i < kPixels; ++i) {
      differ += fb[i] != s_shadow[i] ? 1 : 0;
    }
    Serial.printf("[fx] handback check: %s (%lu px differ)\n", differ == 0 ? "ok" : "MISMATCH",
                  static_cast<unsigned long>(differ));
  }
#endif
  redirectToPanel();
  s_mode = Mode::Idle;
  s_last_active_ms = millis();
}

// ---- animation frames ------------------------------------------------------------

/** Zoom frame inputs at time t: p is magnified by k, q is laid over it at q_a5. */
void zoomFrame(float t, const uint16_t** p, const uint16_t** q, float* k, uint32_t* q_a5) {
  const float s = s_anim.mag;
  const float e = easeOutCubic(t);
  if (s > 1.0f) {
    // Zoom in: the old view grows toward the new range, then the sharp new frame
    // fades in over it (they line up: same center, same scale by then).
    *p = s_old;
    *q = s_shadow;
    *k = 1.0f + (s - 1.0f) * e;
    *q_a5 = toA5(smoothstep(0.55f, 1.0f, t));
  } else {
    // Zoom out: never shrink (that would leave an empty rim). The new frame starts
    // magnified to the old range and settles to 1:1; the old view fades out over it
    // early on so the first frame matches what was on screen.
    const float k0 = 1.0f / s;
    *p = s_shadow;
    *q = s_old;
    *k = k0 + (1.0f - k0) * e;
    *q_a5 = toA5(1.0f - smoothstep(0.0f, 0.4f, t));
  }
}

void renderZoom(uint16_t* fb, float t) {
  const uint16_t* p = nullptr;
  const uint16_t* q = nullptr;
  float k = 1.0f;
  uint32_t q_a5 = 0;
  zoomFrame(t, &p, &q, &k, &q_a5);
#if FS_FX_PPA
  const int n16 = std::max(16, std::min(64, static_cast<int>(lroundf(k * 16.0f))));
  if (q_a5 == 0 && s_ppa_srm != PpaState::Off) {
    if (ppaMagnify(fb, p, n16)) {
      s_anim.used_ppa = true;
      if (s_ppa_srm == PpaState::Untested) {
        uint16_t* ref = checkScratch();
        if (ref != nullptr) {
          cpuZoom(ref, p, q, static_cast<float>(n16) / 16.0f, 0, kCheckY0,
                  kCheckY0 + kCheckRows);
          // A bilinear vs nearest-pixel stretch differs a little on edges; this only
          // has to catch a wrong colour order or garbage.
          s_ppa_srm = ppaMatches("scale", fb, ref, 1600, 500) ? PpaState::On : PpaState::Off;
        }
        if (s_ppa_srm == PpaState::Off) {
          cpuZoom(fb, p, q, k, q_a5, 0, kH);
        }
      }
      return;
    }
    s_ppa_srm = PpaState::Off;
  } else if (q_a5 > 0 && q_a5 < 32 && s_ppa_srm == PpaState::On &&
             s_ppa_blend == PpaState::On && ensureBuffer(&s_tmp, "zoom")) {
    if (ppaMagnify(s_tmp, p, n16) && ppaBlend(fb, s_tmp, q, (q_a5 * 255u + 16u) / 32u)) {
      s_anim.used_ppa = true;
      return;
    }
  }
#endif
  cpuZoom(fb, p, q, k, q_a5, 0, kH);
}

void renderCrossfade(uint16_t* fb, float t) {
  // Ease-out: most of the change lands early, so the new page reads at once. A slow
  // fade arrives here already eased (smoothstep).
  const float a = s_anim.slow ? t : easeOutCubic(t);
#if FS_FX_PPA
  if (s_ppa_blend != PpaState::Off) {
    const uint32_t a8 = static_cast<uint32_t>(lroundf(a * 255.0f));
    if (ppaBlend(fb, s_old, s_shadow, a8)) {
      s_anim.used_ppa = true;
      if (s_ppa_blend == PpaState::Untested) {
        uint16_t* ref = checkScratch();
        if (ref != nullptr) {
          refBlend8(ref, s_old, s_shadow, a8, kCheckY0, kCheckY0 + kCheckRows);
          // Rounding differs by up to one 565 step; a wrong colour order is far off.
          s_ppa_blend = ppaMatches("blend", fb, ref, 800, 400) ? PpaState::On : PpaState::Off;
        }
        if (s_ppa_blend == PpaState::Off) {
          cpuBlend(fb, s_old, s_shadow, toA5(a), 0, kH);
        }
      }
      return;
    }
    s_ppa_blend = PpaState::Off;
  }
#endif
  cpuBlend(fb, s_old, s_shadow, toA5(a), 0, kH);
}

void renderSlide(uint16_t* fb, float t) {
  const bool horizontal =
      s_anim.kind == Transition::SlideLeft || s_anim.kind == Transition::SlideRight;
  const int span = horizontal ? kW : kH;
  int d = static_cast<int>(lroundf(easeOutCubic(t) * static_cast<float>(span)));
  d = std::max(0, std::min(span, d));
  cpuSlide(fb, s_old, s_shadow, s_anim.kind, d);
}

void completeAnim() {
  copyShadowFull();  // the exact picture the instant switch would have left
  discardTouched();
#if FS_FX_PPA
  releasePpaClients();
#endif
  const unsigned long took = millis() - s_anim.t0;
  Serial.printf("[fx] %s %lu ms: %u frames, %lu us avg, %lu us max (%s%s)\n", kindName(), took,
                static_cast<unsigned>(s_anim.frames),
                s_anim.frames > 0 ? static_cast<unsigned long>(s_anim.sum_us / s_anim.frames)
                                  : 0UL,
                static_cast<unsigned long>(s_anim.max_us),
                s_anim.used_ppa ? "ppa" : "cpu", s_anim.vsync ? ", vsync" : "");
  s_ripple.box_valid = false;
  if (s_ripple.on) {
    s_mode = Mode::Shadow;
  } else {
    leaveToIdle();
  }
}

void tickAnim(unsigned long now) {
  const unsigned long gap = s_anim.slow ? kSlowFrameGapMs : kMinFrameGapMs;
  if (s_anim.last_frame_ms != 0 && now - s_anim.last_frame_ms < gap) {
    return;
  }
  if (now - s_anim.t0 >= s_anim.dur) {
    completeAnim();
    return;
  }
  // Start the write as a new scan-out begins: a write that finishes inside about two
  // scan-outs then never shows a tear line.
  if (hardware::panelWaitVsync(kVsyncWaitMs)) {
    s_anim.vsync = true;
  }
  uint16_t* fb = panelFb();
  if (fb == nullptr) {
    completeAnim();
    return;
  }
  const unsigned long t_ms = millis() - s_anim.t0;
  const float t = clamp01(static_cast<float>(t_ms) / static_cast<float>(s_anim.dur));
  const uint32_t us0 = micros();
  if (s_anim.zoom) {
    renderZoom(fb, t);
  } else if (s_anim.kind == Transition::Crossfade) {
    // Slow fades ease in and out (smoothstep): no visible start or stop.
    renderCrossfade(fb, s_anim.slow ? t * t * (3.0f - 2.0f * t) : t);
  } else {
    renderSlide(fb, t);
  }
  if (s_ripple.on) {
    const float rt = rippleAge(millis());
    if (rt >= 1.0f) {
      s_ripple.on = false;  // the next full frame covers it
    } else {
      int16_t a, b, c, d;
      drawRipple(fb, rt, &a, &b, &c, &d);
    }
  }
  hardware::panelScanoutChanged(0, 0, kW - 1, kH - 1);  // turned panel: show the frame
  const uint32_t us = micros() - us0;
  s_anim.sum_us += us;
  if (us > s_anim.max_us) s_anim.max_us = us;
  s_anim.frames++;
  s_anim.last_frame_ms = millis();
}

void tickShadow(unsigned long now) {
  uint16_t* fb = panelFb();
  if (fb == nullptr) {
    leaveToIdle();
    return;
  }
  // The app's own drawing shows up within the same pass.
  int16_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;
  const bool touched = hardware::panelTakeTouched(&x0, &y0, &x1, &y1);
  if (touched) {
    copyShadowRect(x0, y0, x1, y1);
  }
  if (!s_ripple.on) {
    eraseRipple();
    leaveToIdle();
    return;
  }
  // That copy may have cut into the ripple (the sweep passing under it): redraw now.
  const bool cut = touched && s_ripple.box_valid && x0 <= s_ripple.bx1 &&
                   x1 >= s_ripple.bx0 && y0 <= s_ripple.by1 && y1 >= s_ripple.by0;
  if (!cut && s_ripple.last_frame_ms != 0 && now - s_ripple.last_frame_ms < kMinFrameGapMs) {
    return;
  }
  const float t = rippleAge(now);
  eraseRipple();
  if (t >= 1.0f) {
    s_ripple.on = false;
    leaveToIdle();
    return;
  }
  drawRipple(fb, t, &s_ripple.bx0, &s_ripple.by0, &s_ripple.bx1, &s_ripple.by1);
  hardware::panelScanoutChanged(s_ripple.bx0, s_ripple.by0, s_ripple.bx1, s_ripple.by1);
  s_ripple.box_valid = true;
  s_ripple.last_frame_ms = now;
}

void endChange(bool zoom, Transition kind, float mag, unsigned long slow_ms = 0) {
  if (s_depth <= 0) {
    s_depth = 0;
    return;
  }
  if (--s_depth > 0 || !s_capturing) {
    return;
  }
  s_capturing = false;
  int16_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;
  const bool drew = hardware::panelTakeTouched(&x0, &y0, &x1, &y1);
  const unsigned long now = millis();
  if (!drew) {
    // Nothing new was drawn (e.g. the radar waits for Wi-Fi): no animation.
    if (s_mode == Mode::Anim) {
      completeAnim();
    } else if (s_mode == Mode::Idle) {
      redirectToPanel();
    }
    return;
  }
  if (zoom && !(mag > 1.01f || mag < 0.99f)) {
    zoom = false;
    kind = Transition::Crossfade;
  }
  s_anim = Anim();
  s_anim.zoom = zoom;
  s_anim.kind = kind;
  s_anim.mag = mag;
  s_anim.t0 = now;
  s_anim.dur = zoom ? kZoomMs : (kind == Transition::Crossfade ? kCrossfadeMs : kSlideMs);
  if (!zoom && slow_ms > 0) {
    s_anim.slow = true;
    s_anim.kind = Transition::Crossfade;
    s_anim.dur = slow_ms;
  }
  s_mode = Mode::Anim;
  s_last_active_ms = now;
  // A slow draw (photo decode, map swap) froze the ripple on screen; let it carry on
  // from about where it was instead of having aged out meanwhile.
  if (s_ripple.on && now - s_ripple.t0 > 60UL && now - s_ripple.t0 < 2000UL) {
    s_ripple.t0 = now - 60UL;
  }
}

}  // namespace

void beginScreenChange() {
  if (s_depth++ > 0) {
    return;
  }
  s_capturing = false;
  if (!ui::look::enabled(ui::look::Feature::ScreenTransitions)) {
    return;  // switched off under Look: instant switches, eased zoom included
  }
  uint16_t* fb = panelFb();
  if (fb == nullptr || !ensureBuffer(&s_shadow, "shadow") || !ensureBuffer(&s_old, "old")) {
    return;  // no effect: the app draws straight to the panel as before
  }
  if (s_mode == Mode::Idle) {
    memcpy(s_old, fb, kBytes);
    memcpy(s_shadow, s_old, kBytes);
    writeBack(s_shadow, kBytes);
    redirectToShadow();
  } else {
    // Already redirected: the shadow is the true current picture (the panel may show a
    // ripple or a frame of an effect that is now cut short).
    memcpy(s_old, s_shadow, kBytes);
    if (s_mode == Mode::Shadow) {
      flushShadowTouched();  // in case nothing new gets drawn after all
    } else {
      discardTouched();
    }
  }
  writeBack(s_old, kBytes);
  s_capturing = true;
}

void endScreenChange(Transition kind) { endChange(false, kind, 1.0f); }

void endZoom(float magnification) { endChange(true, Transition::Crossfade, magnification); }

void endSlowCrossfade(unsigned long duration_ms) {
  endChange(false, Transition::Crossfade, 1.0f, duration_ms);
}

void touchFeedback(int16_t x, int16_t y) {
  if (!ui::look::enabled(ui::look::Feature::TapRipple)) {
    return;
  }
  s_ripple.on = true;
  s_ripple.x = x;
  s_ripple.y = y;
  s_ripple.t0 = millis();
  s_ripple.last_frame_ms = 0;
  if (s_depth > 0) {
    return;  // inside a screen change: the animation frames carry the ripple
  }
  if (s_mode == Mode::Idle) {
    enterShadow();
    if (s_mode != Mode::Shadow) {
      return;
    }
  }
  if (s_mode == Mode::Shadow) {
    // First frame right away: the action this tap starts may draw for a while (a
    // flight-detail photo) before the next tick.
    tickShadow(millis());
  }
}

void finishNow() {
  if (s_depth > 0) {
    return;
  }
  if (s_mode == Mode::Anim) {
    s_ripple.on = false;
    completeAnim();
  }
  if (s_mode == Mode::Shadow) {
    s_ripple.on = false;
    flushShadowTouched();
    eraseRipple();
    leaveToIdle();
  }
}

void tick() {
  if (s_depth > 0) {
    return;
  }
  if (s_mode == Mode::Idle) {
    s_ripple.on = false;  // asked for inside a screen change that could not run
    if (s_shadow != nullptr && millis() - s_last_active_ms > kReleaseAfterIdleMs) {
      freeBuffer(&s_shadow);
      freeBuffer(&s_old);
      freeBuffer(&s_tmp);
    }
    return;
  }
  const unsigned long now = millis();
  if (s_mode == Mode::Anim) {
    tickAnim(now);
  } else {
    tickShadow(now);
  }
}

bool busy() { return s_mode != Mode::Idle || s_depth > 0; }

}  // namespace ui::fx

#endif  // FLIGHTSCNR_BOARD_WAVESHARE_P4_4C
