// The framebuffer bus copies and fills every screen pixel; the framework default is -Os.
#pragma GCC optimize("O2")

#include "hardware/p4_dsi_panel.h"

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)

#include <Arduino.h>
#include <esp_cache.h>
#include <esp_err.h>
#include <esp_lcd_mipi_dsi.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <esp_ldo_regulator.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <algorithm>
#include <cstring>

#include "config.h"

// ---------------------------------------------------------------------------
// P4FramebufferBus
// ---------------------------------------------------------------------------

void P4FramebufferBus::attachFramebuffer(uint16_t* fb, uint16_t width, uint16_t height) {
  fb_ = fb;
  panel_fb_ = fb;
  fb_w_ = width;
  fb_h_ = height;
  setWindow(0, 0, width, height);
}

void P4FramebufferBus::setWindow(int16_t x, int16_t y, uint16_t w, uint16_t h) {
  win_x0_ = x;
  win_y0_ = y;
  win_x1_ = static_cast<int16_t>(x + static_cast<int16_t>(w) - 1);
  win_y1_ = static_cast<int16_t>(y + static_cast<int16_t>(h) - 1);
  cur_x_ = x;
  cur_y_ = y;
  have_msb_ = false;
}

void P4FramebufferBus::markDirty(int16_t y0, int16_t y1) {
  if (y0 < dirty_y0_) dirty_y0_ = y0;
  if (y1 > dirty_y1_) dirty_y1_ = y1;
  if (y0 < touch_y0_) touch_y0_ = y0;
  if (y1 > touch_y1_) touch_y1_ = y1;
  if (win_x0_ < touch_x0_) touch_x0_ = win_x0_;
  if (win_x1_ > touch_x1_) touch_x1_ = win_x1_;
  if (presenter_ != nullptr) {
    if (y0 < present_y0_) present_y0_ = y0;
    if (y1 > present_y1_) present_y1_ = y1;
  }
}

void P4FramebufferBus::redirect(uint16_t* buf) {
  flushDirty();  // rows already written to the old target reach memory first
  fb_ = buf != nullptr ? buf : panel_fb_;
}

bool P4FramebufferBus::takeTouched(int16_t* x0, int16_t* y0, int16_t* x1, int16_t* y1) {
  const int16_t tx0 = std::max<int16_t>(0, touch_x0_);
  const int16_t ty0 = std::max<int16_t>(0, touch_y0_);
  const int16_t tx1 = std::min<int16_t>(static_cast<int16_t>(fb_w_ - 1), touch_x1_);
  const int16_t ty1 = std::min<int16_t>(static_cast<int16_t>(fb_h_ - 1), touch_y1_);
  touch_x0_ = INT16_MAX;
  touch_y0_ = INT16_MAX;
  touch_x1_ = -1;
  touch_y1_ = -1;
  if (tx1 < tx0 || ty1 < ty0) {
    return false;
  }
  *x0 = tx0;
  *y0 = ty0;
  *x1 = tx1;
  *y1 = ty1;
  return true;
}

bool P4FramebufferBus::takePresentRows(int16_t* y0, int16_t* y1) {
  const int16_t a = std::max<int16_t>(0, present_y0_);
  const int16_t b = std::min<int16_t>(static_cast<int16_t>(fb_h_ - 1), present_y1_);
  present_y0_ = INT16_MAX;
  present_y1_ = -1;
  if (fb_ == nullptr || b < a) {
    return false;
  }
  *y0 = a;
  *y1 = b;
  return true;
}

void P4FramebufferBus::flushDirty() {
  if (fb_ == nullptr || dirty_y1_ < 0) {
    return;
  }
  const int16_t y0 = std::max<int16_t>(0, dirty_y0_);
  const int16_t y1 = std::min<int16_t>(static_cast<int16_t>(fb_h_ - 1), dirty_y1_);
  dirty_y0_ = INT16_MAX;
  dirty_y1_ = -1;
  if (y1 < y0) {
    return;
  }
  uint16_t* start = fb_ + static_cast<size_t>(y0) * fb_w_;
  const size_t bytes = static_cast<size_t>(y1 - y0 + 1) * fb_w_ * sizeof(uint16_t);
  esp_cache_msync(start, bytes,
                  ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
}

inline void P4FramebufferBus::putPixel(uint16_t color) {
  if (cur_y_ > win_y1_) {
    return;  // stream overran the window; drop like a real panel would
  }
  if (cur_x_ >= 0 && cur_x_ < fb_w_ && cur_y_ >= 0 && cur_y_ < fb_h_) {
    fb_[static_cast<size_t>(cur_y_) * fb_w_ + cur_x_] = color;
  }
  if (++cur_x_ > win_x1_) {
    cur_x_ = win_x0_;
    ++cur_y_;
  }
}

bool P4FramebufferBus::begin(int32_t speed, int8_t dataMode) {
  _speed = speed;
  _dataMode = dataMode;
  return true;
}

void P4FramebufferBus::beginWrite() { ++write_depth_; }

void P4FramebufferBus::endWrite() {
  if (write_depth_ > 0) {
    --write_depth_;
  }
  if (write_depth_ == 0) {
    flushDirty();
    if (presenter_ != nullptr) {
      presenter_->onWriteSessionEnd();
    }
  }
}

void P4FramebufferBus::writeCommand(uint8_t) {}
void P4FramebufferBus::writeCommand16(uint16_t) {}
void P4FramebufferBus::writeC8D8(uint8_t, uint8_t) {}
void P4FramebufferBus::writeC16D16(uint16_t, uint16_t) {}
void P4FramebufferBus::writeC8D16(uint8_t, uint16_t) {}
void P4FramebufferBus::writeC8D16D16(uint8_t, uint16_t, uint16_t) {}
void P4FramebufferBus::writeC8D16D16Split(uint8_t, uint16_t, uint16_t) {}
void P4FramebufferBus::batchOperation(const uint8_t*, size_t) {}

void P4FramebufferBus::write(uint8_t d) {
  // Byte stream = big-endian RGB565 (Arduino_GFX writeIndexedPixelsDouble, writeBytes).
  if (!have_msb_) {
    msb_ = d;
    have_msb_ = true;
    return;
  }
  have_msb_ = false;
  const int16_t y = cur_y_;
  putPixel(static_cast<uint16_t>((msb_ << 8) | d));
  markDirty(y, y);
}

void P4FramebufferBus::write16(uint16_t d) {
  const int16_t y = cur_y_;
  putPixel(d);
  markDirty(y, y);
}

void P4FramebufferBus::writeBytes(uint8_t* data, uint32_t len) {
  while (len--) {
    write(*data++);
  }
}

void P4FramebufferBus::writeRepeat(uint16_t p, uint32_t len) {
  if (fb_ == nullptr || len == 0) {
    return;
  }
  const int16_t y_start = cur_y_;
  // Fast path: whole rows inside the framebuffer.
  while (len > 0 && cur_y_ <= win_y1_) {
    const uint32_t row_left = static_cast<uint32_t>(win_x1_ - cur_x_ + 1);
    const uint32_t n = std::min(len, row_left);
    if (cur_y_ >= 0 && cur_y_ < fb_h_) {
      const int16_t x0 = std::max<int16_t>(0, cur_x_);
      const int16_t x1 =
          std::min<int16_t>(static_cast<int16_t>(fb_w_ - 1),
                            static_cast<int16_t>(cur_x_ + static_cast<int16_t>(n) - 1));
      if (x0 <= x1) {
        std::fill_n(fb_ + static_cast<size_t>(cur_y_) * fb_w_ + x0,
                    static_cast<size_t>(x1 - x0 + 1), p);
      }
    }
    len -= n;
    cur_x_ = static_cast<int16_t>(cur_x_ + static_cast<int16_t>(n));
    if (cur_x_ > win_x1_) {
      cur_x_ = win_x0_;
      ++cur_y_;
    }
  }
  markDirty(y_start, static_cast<int16_t>(cur_y_));
}

void P4FramebufferBus::writePixels(uint16_t* data, uint32_t len) {
  if (fb_ == nullptr || data == nullptr || len == 0) {
    return;
  }
  const int16_t y_start = cur_y_;
  while (len > 0 && cur_y_ <= win_y1_) {
    const uint32_t row_left = static_cast<uint32_t>(win_x1_ - cur_x_ + 1);
    const uint32_t n = std::min(len, row_left);
    if (cur_y_ >= 0 && cur_y_ < fb_h_) {
      int16_t x0 = cur_x_;
      const uint16_t* src = data;
      int32_t count = static_cast<int32_t>(n);
      if (x0 < 0) {
        src += -x0;
        count += x0;
        x0 = 0;
      }
      if (x0 + count > fb_w_) {
        count = fb_w_ - x0;
      }
      if (count > 0) {
        memcpy(fb_ + static_cast<size_t>(cur_y_) * fb_w_ + x0, src,
               static_cast<size_t>(count) * sizeof(uint16_t));
      }
    }
    data += n;
    len -= n;
    cur_x_ = static_cast<int16_t>(cur_x_ + static_cast<int16_t>(n));
    if (cur_x_ > win_x1_) {
      cur_x_ = win_x0_;
      ++cur_y_;
    }
  }
  markDirty(y_start, static_cast<int16_t>(cur_y_));
  if (write_depth_ == 0) {
    flushDirty();
    if (presenter_ != nullptr) {
      presenter_->onWriteSessionEnd();
    }
  }
}

// ---------------------------------------------------------------------------
// Arduino_P4Dsi
// ---------------------------------------------------------------------------

namespace {
// Given by the DPI controller's VSYNC interrupt (about 130 per second at 80 MHz and
// these porches); taken by waitVsync() when a screen effect wants to start a frame.
SemaphoreHandle_t s_vsync_sem = nullptr;

#if !defined(FLIGHTSCNR_SIM)
IRAM_ATTR bool onDpiVsync(esp_lcd_panel_handle_t, esp_lcd_dpi_panel_event_data_t*, void*) {
  BaseType_t woken = pdFALSE;
  if (s_vsync_sem != nullptr) {
    xSemaphoreGiveFromISR(s_vsync_sem, &woken);
  }
  return woken == pdTRUE;
}
#endif

/** DPI frame finished (ISR): a buffer switch requested before it has taken effect. */
bool IRAM_ATTR onDpiFrameDone(esp_lcd_panel_handle_t, esp_lcd_dpi_panel_event_data_t*,
                              void* user_ctx) {
  BaseType_t woken = pdFALSE;
  xSemaphoreGiveFromISR(static_cast<SemaphoreHandle_t>(user_ctx), &woken);
  return woken == pdTRUE;
}

/** Longest a frame may run without showing anything (blocking loops inside loop()). */
constexpr unsigned long kMaxUnpresentedMs = 50;

}  // namespace

bool Arduino_P4Dsi::waitVsync(uint32_t timeout_ms) {
  if (s_vsync_sem == nullptr) {
    return false;
  }
  (void)xSemaphoreTake(s_vsync_sem, 0);  // drop a VSYNC that is already old
  return xSemaphoreTake(s_vsync_sem, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

Arduino_P4Dsi::Arduino_P4Dsi(P4FramebufferBus* bus, int8_t rst, const P4DsiConfig& cfg)
    : Arduino_TFT(bus, rst, 0, true, cfg.width, cfg.height, 0, 0, 0, 0),
      fb_bus_(bus),
      cfg_(cfg) {}

void Arduino_P4Dsi::present() {
  if (!doubleBuffered() || presenting_ || dpi_panel_ == nullptr) {
    return;
  }
  int16_t y0 = 0;
  int16_t y1 = 0;
  if (!fb_bus_->takePresentRows(&y0, &y1)) {
    return;
  }
  presenting_ = true;
  fb_bus_->flushDirty();
  const size_t w = cfg_.width;
  const uint8_t hidden = static_cast<uint8_t>(shown_ ^ 1);
  uint16_t* drawn = fbs_[hidden];
  auto* sem = static_cast<SemaphoreHandle_t>(vsync_sem_);
  xSemaphoreTake(sem, 0);  // drop a stale frame event
  // A pointer inside one of the panel's own buffers: the driver only writes back the
  // given rows from cache and scans out that buffer from the next frame on.
  esp_lcd_panel_draw_bitmap(static_cast<esp_lcd_panel_handle_t>(dpi_panel_), 0, y0,
                            static_cast<int>(w), y1 + 1, drawn + static_cast<size_t>(y0) * w);
  // The frame in flight still reads the old buffer; once it is done the old buffer is
  // free. A missed event (timeout) only risks a brief tear, never a hang.
  xSemaphoreTake(sem, pdMS_TO_TICKS(40));
  shown_ = hidden;
  // Bring the other buffer up to date with the rows just shown, then draw into it.
  uint16_t* next = fbs_[shown_ ^ 1];
  const size_t offset = static_cast<size_t>(y0) * w;
  const size_t bytes = static_cast<size_t>(y1 - y0 + 1) * w * sizeof(uint16_t);
  memcpy(next + offset, drawn + offset, bytes);
  esp_cache_msync(next + offset, bytes,
                  ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
  fb_bus_->switchDrawBuffer(next);
  frame_mark_ms_ = millis();
  presenting_ = false;
}

void Arduino_P4Dsi::beginFrame() {
  if (frame_depth_++ == 0) {
    frame_mark_ms_ = millis();
  }
}

void Arduino_P4Dsi::endFrame() {
  if (frame_depth_ > 0) {
    --frame_depth_;
  }
  if (frame_depth_ == 0) {
    present();
  }
}

void Arduino_P4Dsi::onWriteSessionEnd() {
  if (!doubleBuffered()) {
    return;
  }
  if (frame_depth_ == 0 || millis() - frame_mark_ms_ >= kMaxUnpresentedMs) {
    present();
  }
}

void Arduino_P4Dsi::sendDcs(uint8_t cmd, const uint8_t* data, size_t len) {
  if (dbi_io_ == nullptr) {
    return;
  }
  esp_lcd_panel_io_tx_param(static_cast<esp_lcd_panel_io_handle_t>(dbi_io_), cmd, data,
                            len);
}

void Arduino_P4Dsi::tftInit() {
  if (_rst != GFX_NOT_DEFINED) {
    pinMode(_rst, OUTPUT);
    digitalWrite(_rst, HIGH);
  }

  esp_ldo_channel_handle_t ldo = nullptr;
  esp_ldo_channel_config_t ldo_cfg = {};
  ldo_cfg.chan_id = cfg_.phy_ldo_chan;
  ldo_cfg.voltage_mv = cfg_.phy_ldo_mv;
  esp_err_t err = esp_ldo_acquire_channel(&ldo_cfg, &ldo);
  if (err != ESP_OK) {
    Serial.printf("DSI: PHY LDO failed: %s\n", esp_err_to_name(err));
    return;
  }

  esp_lcd_dsi_bus_config_t bus_cfg = {};
  bus_cfg.bus_id = 0;
  bus_cfg.num_data_lanes = cfg_.lanes;
  // 0 lets ESP-IDF pick the PHY PLL reference for this silicon revision
  // (pre-v3: PLL_F20M, rev3.x: XTAL) — same as Waveshare's BSP.
  bus_cfg.phy_clk_src = static_cast<mipi_dsi_phy_pllref_clock_source_t>(0);
  bus_cfg.lane_bit_rate_mbps = cfg_.lane_mbps;
  esp_lcd_dsi_bus_handle_t dsi_bus = nullptr;
  err = esp_lcd_new_dsi_bus(&bus_cfg, &dsi_bus);
  if (err != ESP_OK) {
    Serial.printf("DSI: bus failed: %s\n", esp_err_to_name(err));
    return;
  }

  esp_lcd_dbi_io_config_t dbi_cfg = {};
  dbi_cfg.virtual_channel = 0;
  dbi_cfg.lcd_cmd_bits = 8;
  dbi_cfg.lcd_param_bits = 8;
  esp_lcd_panel_io_handle_t io = nullptr;
  err = esp_lcd_new_panel_io_dbi(dsi_bus, &dbi_cfg, &io);
  if (err != ESP_OK) {
    Serial.printf("DSI: DBI io failed: %s\n", esp_err_to_name(err));
    return;
  }
  dbi_io_ = io;

  esp_lcd_dpi_panel_config_t dpi_cfg = {};
  dpi_cfg.virtual_channel = 0;
  dpi_cfg.dpi_clk_src = MIPI_DSI_DPI_CLK_SRC_DEFAULT;
  dpi_cfg.dpi_clock_freq_mhz = cfg_.dpi_clock_mhz;
  dpi_cfg.pixel_format = LCD_COLOR_PIXEL_FORMAT_RGB565;
  // Second buffer only for the tear-free option (one more ~1 MB of PSRAM).
  dpi_cfg.num_fbs = config::kPanelDoubleBuffer ? 2 : 1;
  dpi_cfg.video_timing.h_size = cfg_.width;
  dpi_cfg.video_timing.v_size = cfg_.height;
  dpi_cfg.video_timing.hsync_pulse_width = cfg_.hsync_pulse;
  dpi_cfg.video_timing.hsync_back_porch = cfg_.hsync_back_porch;
  dpi_cfg.video_timing.hsync_front_porch = cfg_.hsync_front_porch;
  dpi_cfg.video_timing.vsync_pulse_width = cfg_.vsync_pulse;
  dpi_cfg.video_timing.vsync_back_porch = cfg_.vsync_back_porch;
  dpi_cfg.video_timing.vsync_front_porch = cfg_.vsync_front_porch;
  dpi_cfg.flags.use_dma2d = true;

  esp_lcd_panel_handle_t panel = nullptr;
  err = esp_lcd_new_panel_dpi(dsi_bus, &dpi_cfg, &panel);
  if (err != ESP_OK) {
    Serial.printf("DSI: DPI panel failed: %s\n", esp_err_to_name(err));
    return;
  }
  dpi_panel_ = panel;

  // Hardware reset once the DSI bus and DPI panel exist, the same order as Waveshare's
  // BSP (esp_lcd_new_panel_jd9365 -> esp_lcd_panel_reset -> init), so the panel
  // leaves reset with the lanes already idle in LP-11.
  if (_rst != GFX_NOT_DEFINED) {
    digitalWrite(_rst, HIGH);
    vTaskDelay(pdMS_TO_TICKS(5));
    digitalWrite(_rst, LOW);
    vTaskDelay(pdMS_TO_TICKS(10));
    digitalWrite(_rst, HIGH);
    vTaskDelay(pdMS_TO_TICKS(120));
  }

  // Same preamble as Waveshare's esp_lcd_jd9365 driver (the one the factory firmware
  // uses): user page, MADCTL, and COLMOD = 16 bpp to match the RGB565 DPI stream.
  // Without COLMOD the panel reports 24 bpp (0x0C reads 0x70).
  {
    static const uint8_t kPageUser[] = {0x00};
    static const uint8_t kMadctlRgb[] = {0x00};
    static const uint8_t kColmod565[] = {0x55};
    sendDcs(0xE0, kPageUser, 1);
    sendDcs(0x36, kMadctlRgb, 1);
    sendDcs(0x3A, kColmod565, 1);
  }

  for (size_t i = 0; i < cfg_.init_cmds_len; ++i) {
    const P4DsiInitCmd& c = cfg_.init_cmds[i];
    sendDcs(c.cmd, c.data, c.data_bytes);
    if (c.delay_ms > 0) {
      vTaskDelay(pdMS_TO_TICKS(c.delay_ms));
    }
  }

  // ALL DCS READS GO HERE, before esp_lcd_panel_init() starts the video stream.
  // In IDF 5.5 every read (mipi_dsi_hal_host_gen_read_short_packet) forces the DSI
  // host into command mode ("make sure command mode is on") and nothing switches it
  // back to video. This driver used to read the panel ID after panel init, which
  // stopped video for good: a lit, blank screen on the first hardware boot, with the
  // panel still answering every command. Writes are fine at any time.
  //
  // The ID confirms the init table matches the unit (Waveshare changed the 4" round
  // panel's chipset mid-production; this is the JD9365 table from the XC repo,
  // Nov 2026). Power mode 0x0A: bit 4 = sleep out. Its display-on bit (2) never sets
  // on this panel, even after 0x29, so it is not reported. 0x0C is the pixel format
  // (0x50 = 16 bpp).
  {
    uint8_t id[3] = {};
    if (esp_lcd_panel_io_rx_param(io, 0x04, id, sizeof(id)) == ESP_OK) {
      Serial.printf("DSI: panel ID %02X %02X %02X\n", id[0], id[1], id[2]);
    } else {
      Serial.println("DSI: panel ID read not supported");
    }
    uint8_t pm = 0, pf = 0;
    esp_lcd_panel_io_rx_param(io, 0x0A, &pm, 1);
    esp_lcd_panel_io_rx_param(io, 0x0C, &pf, 1);
    Serial.printf("DSI: panel power=0x%02X (sleep_out=%d) pixfmt=0x%02X\n", pm,
                  (pm >> 4) & 1, pf);
  }

  err = esp_lcd_panel_init(panel);
  if (err != ESP_OK) {
    Serial.printf("DSI: panel init failed: %s\n", esp_err_to_name(err));
    return;
  }

#if !defined(FLIGHTSCNR_SIM)
  // VSYNC events let screen effects (ui/screen_fx) start a full-screen write just
  // as a new scan-out begins, so the write stays ahead of the beam (no tear line).
  // Optional: without them the effects simply run unsynchronised.
  if (s_vsync_sem == nullptr) {
    s_vsync_sem = xSemaphoreCreateBinary();
  }
  if (s_vsync_sem != nullptr) {
    esp_lcd_dpi_panel_event_callbacks_t cbs;
    memset(&cbs, 0, sizeof(cbs));
    cbs.on_vsync = onDpiVsync;
    if (esp_lcd_dpi_panel_register_event_callbacks(panel, &cbs, nullptr) != ESP_OK) {
      Serial.println("DSI: no VSYNC events (screen effects run unsynchronised)");
      vSemaphoreDelete(s_vsync_sem);
      s_vsync_sem = nullptr;
    }
  }
#endif

  void* fb = nullptr;
  void* fb_second = nullptr;
  if (config::kPanelDoubleBuffer) {
    err = esp_lcd_dpi_panel_get_frame_buffer(panel, 2, &fb, &fb_second);
  } else {
    err = esp_lcd_dpi_panel_get_frame_buffer(panel, 1, &fb);
  }
  if (err != ESP_OK || fb == nullptr) {
    Serial.printf("DSI: no framebuffer: %s\n", esp_err_to_name(err));
    return;
  }
  fb_ = static_cast<uint16_t*>(fb);
  if (config::kPanelDoubleBuffer && fb_second != nullptr) {
    // Buffer 0 is on screen after init; drawing starts in buffer 1. Both start black
    // so the first present only has to carry the rows that were drawn.
    const size_t bytes = static_cast<size_t>(cfg_.width) * cfg_.height * sizeof(uint16_t);
    fbs_[0] = fb_;
    fbs_[1] = static_cast<uint16_t*>(fb_second);
    for (uint16_t* b : fbs_) {
      memset(b, 0, bytes);
      esp_cache_msync(b, bytes, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
    }
    shown_ = 0;
    SemaphoreHandle_t sem = xSemaphoreCreateBinary();
    esp_lcd_dpi_panel_event_callbacks_t cbs = {};
    cbs.on_frame_buf_complete = onDpiFrameDone;
#if !defined(FLIGHTSCNR_SIM)
    // Registering replaces the earlier callback set: keep the VSYNC event too.
    if (s_vsync_sem != nullptr) {
      cbs.on_vsync = onDpiVsync;
    }
#endif
    if (sem != nullptr &&
        esp_lcd_dpi_panel_register_event_callbacks(panel, &cbs, sem) == ESP_OK) {
      vsync_sem_ = sem;
      fb_bus_->attachFramebuffer(fbs_[1], cfg_.width, cfg_.height);
      fb_bus_->setPresenter(this);
      Serial.println("DSI: double buffer on (tear-free present)");
    } else {
      // No vsync event: stay single-buffered on buffer 0 (the one on screen).
      Serial.println("DSI: double buffer callback failed, using one buffer");
      fbs_[0] = fbs_[1] = nullptr;
      fb_bus_->attachFramebuffer(fb_, cfg_.width, cfg_.height);
    }
  } else {
    fb_bus_->attachFramebuffer(fb_, cfg_.width, cfg_.height);
  }
#if defined(FLIGHTSCNR_DSI_PROBE)
  // Diagnostic build only (-DFLIGHTSCNR_DSI_PROBE=1): loop a visible test forever.
  // Phase 1 is the DSI host's own colour-bar generator (no framebuffer involved);
  // phase 2 fills the framebuffer with solid colours.
  // Backlight full on for the test: BL_EN (GPIO 33) high, LCD_BL_PWM (GPIO 26) low.
  pinMode(33, OUTPUT);
  digitalWrite(33, HIGH);
  pinMode(26, OUTPUT);
  digitalWrite(26, LOW);
  for (;;) {
    // DSI_HOST_MODE_CFG bit 0: 0 = video mode, 1 = command mode (no picture).
    Serial.printf("DSI test: host colour bars (MODE_CFG=%lu, 0 = video)\n",
                  static_cast<unsigned long>(
                      *reinterpret_cast<volatile uint32_t*>(0x500A0034UL) & 1U));
    esp_lcd_dpi_panel_set_pattern(panel, MIPI_DSI_PATTERN_BAR_VERTICAL);
    delay(5000);
    esp_lcd_dpi_panel_set_pattern(panel, MIPI_DSI_PATTERN_NONE);
    static const uint16_t kFills[] = {0xF800, 0x07E0, 0x001F, 0xFFFF};
    static const char* const kNames[] = {"red", "green", "blue", "white"};
    for (int c = 0; c < 4; ++c) {
      Serial.printf("DSI test: framebuffer %s\n", kNames[c]);
      const size_t n = static_cast<size_t>(cfg_.width) * cfg_.height;
      for (size_t i = 0; i < n; ++i) fb_[i] = kFills[c];
      esp_cache_msync(fb_, n * sizeof(uint16_t),
                      ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
      delay(3000);
    }
  }
#endif
  // DSI_HOST_MODE_CFG bit 0: 0 = video mode (picture), 1 = command mode (no picture).
  // Real hardware only: the desktop simulator has no DSI registers to read.
#if defined(FLIGHTSCNR_SIM)
  const bool video_mode = true;
#else
  const bool video_mode = (*reinterpret_cast<volatile uint32_t*>(0x500A0034UL) & 1U) == 0;
#endif
  Serial.printf("DSI: %ux%u up, %u lanes @ %u Mbps, DPI %u MHz, host in %s mode\n",
                cfg_.width, cfg_.height, cfg_.lanes, static_cast<unsigned>(cfg_.lane_mbps),
                static_cast<unsigned>(cfg_.dpi_clock_mhz),
                video_mode ? "video" : "COMMAND (no picture!)");
}

void Arduino_P4Dsi::writeAddrWindow(int16_t x, int16_t y, uint16_t w, uint16_t h) {
  fb_bus_->setWindow(x, y, w, h);
}

void Arduino_P4Dsi::setRotation(uint8_t r) {
  // Framebuffer writes are unrotated; keep the logical size fixed at rotation 0.
  (void)r;
  Arduino_TFT::setRotation(0);
}

void Arduino_P4Dsi::invertDisplay(bool i) { sendDcs(i ? 0x21 : 0x20, nullptr, 0); }

void Arduino_P4Dsi::displayOn() {
  sendDcs(0x11, nullptr, 0);
  delay(120);
  sendDcs(0x29, nullptr, 0);
}

void Arduino_P4Dsi::displayOff() {
  sendDcs(0x28, nullptr, 0);
  delay(20);
  sendDcs(0x10, nullptr, 0);
}

void Arduino_P4Dsi::Display_Brightness(uint8_t brightness) { (void)brightness; }

#endif  // FLIGHTSCNR_BOARD_WAVESHARE_P4_4C
