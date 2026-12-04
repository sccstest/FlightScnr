/**
 * FlightScnr — WiFi setup, then radar UI on the T-Encoder Pro AMOLED display.
 */

#include <Arduino.h>
#include <WiFi.h>

#include <esp_heap_caps.h>
#include <esp_system.h>
#include <freertos/task.h>
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C) && !defined(FLIGHTSCNR_SIM)
#include <esp_task_wdt.h>
#endif

#include "config.h"
#include "util/heap_diag.h"
#include "util/loop_watchdog.h"
#include "services/route_cache_store.h"
#include "hardware/buzzer.h"
#include "hardware/board_marker.h"
#include "hardware/display.h"
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
#include "hardware/p4_dsi_panel.h"
#endif
#include "hardware/plane_gfx.h"
#include "hardware/display_brightness.h"
#include "hardware/input.h"
#include "hardware/panel.h"
#include "services/adsb_client.h"
#include "services/https_lock.h"
#include "services/https_heap.h"
#include "services/clock_time.h"
#include "services/tz_lookup.h"
#include "services/map_center.h"
#include "services/radar_basemap.h"
#include "services/rain_radar.h"
#include "services/ceiling.h"
#include "services/route_lookup.h"
#include "services/aircraft_photo.h"
#include "services/settings_web.h"
#include "services/weather.h"
#include "services/weather_icon.h"
#include "services/settings_apply.h"
#include "services/wifi_setup.h"
#include "services/off_hours.h"
#include "services/aircraft_alert.h"
#include "services/disclaimer_acceptance.h"
#include "services/ota_github.h"
#include "ui/alert_flash.h"
#include "ui/clock_screen.h"
#include "ui/clock_settings_screen.h"
#include "ui/details_screen.h"
#include "ui/disclaimer_screen.h"
#include "ui/display_prefs.h"
#include "ui/look_prefs.h"
#include "ui/boot_screens.h"
#include "ui/flight_detail_screen.h"
#include "ui/info_screen.h"
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
#include "ui/overhead_sign.h"
#endif
#include "ui/radar_accent.h"
#include "ui/radar_display.h"
#include "ui/radar_scale.h"
#include "ui/radar_theme.h"
#include "ui/screen_fx.h"
#include "ui/weather_screen.h"
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
#include "services/sky_events.h"
#include "ui/sky_banner.h"
#endif

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C) && !defined(FLIGHTSCNR_SIM)
// The precompiled P4 core sets CONFIG_ARDUINO_LOOP_STACK_SIZE=8192 (the 16 KB build
// flag in platformio.ini only reaches the S3 core). loop() runs the map/radar redraws,
// JSON handling and the web server, so give it 16 KB. FreeRTOS takes task stacks from
// internal RAM: this costs 8 KB of it (watch the [heap] dma figures and stk_loop).
SET_LOOP_TASK_STACK_SIZE(16 * 1024);
#endif

namespace {

enum class AppScreen : uint8_t {
  Radar,
  FlightDetail,
  Settings,
  Details,
  Clock,
  ClockSettings,
  Weather,
  Orientation,
  Disclaimer,
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  SkyEvent,  // rocket launch / ISS pass detail (tap the top banner)
#endif
};

AppScreen g_screen = AppScreen::Radar;
bool g_radar_visible = false;
unsigned long g_wifi_down_since = 0;
unsigned long g_last_reconnect_ms = 0;
/** Set while night mode skips the loop's network checks; see restartOutageTimersAfterNight(). */
bool g_outage_timers_paused = false;
/** Feeds, NTP, routes etc. have been started (needs Wi-Fi once). */
bool g_online_services_started = false;
/** First failed adsb.fi DNS probe of the current streak (0 = resolving fine). */
unsigned long g_adsb_dns_fail_since_ms = 0;
/** "[wifi] lost" already logged for the current outage. */
bool g_wifi_loss_logged = false;
unsigned long g_last_adsb_fetch_ms = 0;
unsigned long g_last_adsb_ssl_recover_ms = 0;
unsigned long g_last_tls_proactive_refresh_ms = 0;
unsigned long g_last_radar_frame_ms = 0;
unsigned long g_radar_visible_since_ms = 0;
unsigned long g_last_sweep_done_ms = 0;
unsigned long g_secondary_activity_ms = 0;
unsigned long g_clock_weather_activity_ms = 0;
unsigned long g_detail_page_started_ms = 0;
bool g_detail_page_settled = false;
bool g_detail_enrich_failsafe_shown = false;
bool g_auto_idle_clock = false;
bool g_hold_empty_radar = false;
bool g_manual_radar_timed_visit = false;
unsigned long g_ignore_swipes_until_ms = 0;
unsigned long g_boot_details_until_ms = 0;
/** Non-zero while a remembered disclaimer is counting down to auto-continue. */
unsigned long g_disclaimer_auto_until_ms = 0;
int g_disclaimer_last_countdown_sec = -1;
uint32_t g_last_clock_minute_stamp = UINT32_MAX;
unsigned long g_last_heap_log_ms = 0;
unsigned long g_loop_max_ms = 0;
bool g_radar_full_draw_pending = false;
unsigned long g_radar_full_draw_pending_since_ms = 0;
bool g_flight_detail_draw_pending = false;
uint16_t g_facing_saved_deg = 0;

bool g_off_hours_active = false;
unsigned long g_off_hours_last_check_ms = 0;
unsigned long g_off_hours_wake_override_until_ms = 0;

uint32_t g_diag_sweep_frames = 0;
uint32_t g_diag_slow_loops = 0;
uint32_t g_diag_interval_min_heap = UINT32_MAX;
unsigned long g_diag_adsb_process_max_ms = 0;
/** [diag] printed during this pass: reset loop_max once the pass has been measured,
 *  so the diag pass itself is not reported as the next interval's maximum. */
bool g_diag_loop_stats_reset_pending = false;
/** The boot weather check is queued once the first radar frame is up. */
bool g_weather_boot_check_pending = false;

// --- [perf] loop: once-a-minute summary of slow loop passes and what caused them. ---
enum PerfPart : uint8_t {
  kPerfOffHours,
  kPerfInput,
  kPerfScreens,
  kPerfRainTz,
  kPerfWebOta,
  kPerfDetail,
  kPerfSky,
  kPerfDiag,
  kPerfSweep,
  kPerfFetch,
  kPerfLink,
  kPerfAlert,
  kPerfPartCount,
};
constexpr const char* kPerfPartNames[kPerfPartCount] = {
    "offhours", "input+nav", "screens", "rain+tz", "web+ota", "detail",
    "sky", "diag", "sweep", "fetch", "wifi_link", "alert_end"};
constexpr unsigned long kPerfLoopLogIntervalMs = 60000UL;
unsigned long g_perf_mark_ms = 0;
unsigned long g_perf_part_max_ms[kPerfPartCount] = {};
unsigned long g_perf_window_start_ms = 0;
uint32_t g_perf_passes = 0;
uint32_t g_perf_over50 = 0;
uint32_t g_perf_over100 = 0;
uint32_t g_perf_over250 = 0;
unsigned long g_perf_loop_max_ms = 0;

/** Attribute the time since the previous mark to `part` (max per window). */
inline void perfMark(PerfPart part) {
  const unsigned long now = millis();
  const unsigned long ms = now - g_perf_mark_ms;
  g_perf_mark_ms = now;
  if (ms > g_perf_part_max_ms[part]) {
    g_perf_part_max_ms[part] = ms;
  }
}

void perfLoopPassDone(unsigned long loop_ms) {
  ++g_perf_passes;
  if (loop_ms > 50) ++g_perf_over50;
  if (loop_ms > 100) ++g_perf_over100;
  if (loop_ms > 250) ++g_perf_over250;
  if (loop_ms > g_perf_loop_max_ms) g_perf_loop_max_ms = loop_ms;
  const unsigned long now = millis();
  if (g_perf_window_start_ms == 0) {
    g_perf_window_start_ms = now;
    return;
  }
  if (now - g_perf_window_start_ms < kPerfLoopLogIntervalMs) {
    return;
  }
  // The three slowest parts of the window, slowest first.
  int top[3] = {-1, -1, -1};
  for (int p = 0; p < kPerfPartCount; ++p) {
    for (int k = 0; k < 3; ++k) {
      if (top[k] < 0 || g_perf_part_max_ms[p] > g_perf_part_max_ms[top[k]]) {
        for (int j = 2; j > k; --j) top[j] = top[j - 1];
        top[k] = p;
        break;
      }
    }
  }
  char parts[96];
  size_t len = 0;
  parts[0] = '\0';
  for (int k = 0; k < 3; ++k) {
    if (top[k] < 0 || g_perf_part_max_ms[top[k]] == 0) break;
    const int n = snprintf(parts + len, sizeof(parts) - len, "%s%s=%lums", k > 0 ? " " : "",
                           kPerfPartNames[top[k]], g_perf_part_max_ms[top[k]]);
    if (n <= 0 || static_cast<size_t>(n) >= sizeof(parts) - len) break;
    len += static_cast<size_t>(n);
  }
  Serial.printf("[perf] loop passes=%lu >50ms=%lu >100ms=%lu >250ms=%lu max=%lums slowest: %s\n",
                static_cast<unsigned long>(g_perf_passes), static_cast<unsigned long>(g_perf_over50),
                static_cast<unsigned long>(g_perf_over100),
                static_cast<unsigned long>(g_perf_over250), g_perf_loop_max_ms,
                parts[0] != '\0' ? parts : "-");
  g_perf_window_start_ms = now;
  g_perf_passes = g_perf_over50 = g_perf_over100 = g_perf_over250 = 0;
  g_perf_loop_max_ms = 0;
  for (int p = 0; p < kPerfPartCount; ++p) g_perf_part_max_ms[p] = 0;
}

// --- Internal-RAM gates ---
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
/** On the P4, ESP.getFreeHeap()/getMaxAllocHeap() include a 31 KB RTC block that the
 *  Wi-Fi link (ESP-Hosted) and lwIP cannot use. The recovery ladder judges the
 *  DMA-capable internal RAM instead, sampled at most every 250 ms (the walk over the
 *  heap's free blocks is not free, and the ladder runs every loop pass). */
struct DmaHeapSample {
  uint32_t free_bytes = 0;
  uint32_t largest = 0;
};
DmaHeapSample dmaHeap() {
  static DmaHeapSample s_sample;
  static unsigned long s_at_ms = 0;
  static bool s_valid = false;
  const unsigned long now = millis();
  if (!s_valid || now - s_at_ms >= 250UL) {
    constexpr uint32_t caps = MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL;
    s_sample.free_bytes = static_cast<uint32_t>(heap_caps_get_free_size(caps));
    s_sample.largest = static_cast<uint32_t>(heap_caps_get_largest_free_block(caps));
    s_at_ms = now;
    s_valid = true;
  }
  return s_sample;
}
bool ladderHeapReadyForAdsb() {
  const DmaHeapSample h = dmaHeap();
  return h.free_bytes >= config::kMinFreeHeapForAdsbHttps &&
         h.largest >= config::kMinContiguousHeapForAdsbTls;
}
uint32_t ladderFreeHeap() { return dmaHeap().free_bytes; }
uint32_t ladderMaxBlock() { return dmaHeap().largest; }
#else
bool ladderHeapReadyForAdsb() { return services::https::heapReadyForAdsb(); }
uint32_t ladderFreeHeap() { return ESP.getFreeHeap(); }
uint32_t ladderMaxBlock() { return ESP.getMaxAllocHeap(); }
#endif

const char* resetReasonName() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON:
      return "poweron";
    case ESP_RST_SW:
      return "sw";
    case ESP_RST_PANIC:
      return "panic";
    case ESP_RST_INT_WDT:
      return "int_wdt";
    case ESP_RST_TASK_WDT:
      return "task_wdt";
    case ESP_RST_WDT:
      return "wdt";
    case ESP_RST_BROWNOUT:
      return "brownout";
    case ESP_RST_DEEPSLEEP:
      return "deepsleep";
    default:
      return "other";
  }
}

const char* screenName(AppScreen screen) {
  switch (screen) {
    case AppScreen::Radar:
      return "radar";
    case AppScreen::FlightDetail:
      return "detail";
    case AppScreen::Settings:
      return "settings";
    case AppScreen::Details:
      return "details";
    case AppScreen::Clock:
      return "clock";
    case AppScreen::ClockSettings:
      return "clock_set";
    case AppScreen::Weather:
      return "weather";
    case AppScreen::Orientation:
      return "orient";
    case AppScreen::Disclaimer:
      return "disclaimer";
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
    case AppScreen::SkyEvent:
      return "sky";
#endif
    default:
      return "?";
  }
}

void logNavContext(const char* event) {
  if (!config::kOvernightPerfLog) {
    return;
  }
  Serial.printf(
      "[nav] %s screen=%s radar_vis=%d auto_idle=%d hold=%d idle_clk=%d ac=%u ac_in=%u "
      "heap=%u\n",
      event, screenName(g_screen), g_radar_visible ? 1 : 0, g_auto_idle_clock ? 1 : 0,
      g_hold_empty_radar ? 1 : 0, ui::displayPrefsAutoIdleClockEnabled() ? 1 : 0,
      static_cast<unsigned>(services::adsb::aircraftCount()),
      static_cast<unsigned>(ui::radarDisplayInRangeAircraftCount()), ESP.getFreeHeap());
}

void logRadarDebugState(const char* tag) {
  if (!config::kRadarResumeDebug) {
    return;
  }
  const unsigned long now = millis();
  const unsigned long pending_ms =
      g_radar_full_draw_pending && g_radar_full_draw_pending_since_ms != 0
          ? now - g_radar_full_draw_pending_since_ms
          : 0UL;
  const unsigned long sweep_age_ms =
      g_last_sweep_done_ms != 0 ? now - g_last_sweep_done_ms : 0UL;
  const uint32_t adsb_age_ms = services::adsb::lastFetchOkAgeMs();
  char adsb_age_buf[16];
  if (adsb_age_ms == UINT32_MAX) {
    strncpy(adsb_age_buf, "never", sizeof(adsb_age_buf) - 1);
  } else {
    snprintf(adsb_age_buf, sizeof(adsb_age_buf), "%lus", adsb_age_ms / 1000UL);
  }
  adsb_age_buf[sizeof(adsb_age_buf) - 1] = '\0';

  Serial.printf(
      "[radar] %s screen=%s full_draw=%d pending_ms=%lu radar_vis=%d sweep_age_ms=%lu "
      "bg=%d content=%d base=%d detail_sp=%d https=%d adsb_busy=%d adsb_ready=%d adsb_age=%s "
      "route_wkr=%d route_pause=%d step=%s sprite_rel=%d heap=%u max_blk=%u\n",
      tag, screenName(g_screen), g_radar_full_draw_pending ? 1 : 0, pending_ms,
      g_radar_visible ? 1 : 0, sweep_age_ms, ui::radarDisplayDebugBgReady() ? 1 : 0,
      ui::radarDisplayDebugContentReady() ? 1 : 0, ui::radarDisplayDebugContentBaseValid() ? 1 : 0,
      ui::flightDetailSpriteReady() ? 1 : 0, services::https::busy() ? 1 : 0,
      services::adsb::fetchInProgress() ? 1 : 0, services::adsb::fetchReady() ? 1 : 0, adsb_age_buf,
      services::route::detailWorkerBusy() ? 1 : 0, services::route::detailAdsbFetchPaused() ? 1 : 0,
      services::route::detailWorkerDebugStepTag(),
      services::route::detailWorkerDebugSpriteReleasePending() ? 1 : 0, ESP.getFreeHeap(),
      ESP.getMaxAllocHeap());
}

void logFetchDefer(const char* reason) {
  if (!config::kRadarResumeDebug && !config::kSerialTraceDebug) {
    return;
  }
  static unsigned long s_last_log_ms = 0;
  const unsigned long now = millis();
  if (now - s_last_log_ms < 3000UL) {
    return;
  }
  s_last_log_ms = now;
  Serial.printf("[fetch] defer: %s screen=%s radar_vis=%d https=%d adsb_busy=%d route_pause=%d "
                "heap=%u max_blk=%u\n",
                reason, screenName(g_screen), g_radar_visible ? 1 : 0, services::https::busy() ? 1 : 0,
                services::adsb::fetchInProgress() ? 1 : 0,
                services::route::detailAdsbFetchPaused() ? 1 : 0, ESP.getFreeHeap(),
                ESP.getMaxAllocHeap());
}

void logDiagLine(const char* tag, unsigned long diag_ivl_ms = config::kDiagLogIntervalMs) {
  fs_util::logInternalHeap(tag);
  const unsigned long uptime_sec = millis() / 1000UL;
  const unsigned hours = static_cast<unsigned>(uptime_sec / 3600UL);
  const unsigned mins = static_cast<unsigned>((uptime_sec % 3600UL) / 60UL);

  const bool wifi_up = WiFi.status() == WL_CONNECTED;
  // RSSI is an RPC to the C6 on the P4 (it can block up to ~5 s when the link is
  // busy): ask at most every 5 min and report the last value in between.
  static int s_rssi = 0;
  static unsigned long s_rssi_at_ms = 0;
  static bool s_rssi_valid = false;
  if (!wifi_up) {
    s_rssi_valid = false;
  } else if (!s_rssi_valid || millis() - s_rssi_at_ms >= 5UL * 60UL * 1000UL) {
    s_rssi = WiFi.RSSI();
    s_rssi_at_ms = millis();
    s_rssi_valid = true;
  }
  const int rssi = wifi_up ? s_rssi : 0;

  char adsb_ok[16];
  const uint32_t adsb_age_ms = services::adsb::lastFetchOkAgeMs();
  if (adsb_age_ms == UINT32_MAX) {
    strncpy(adsb_ok, "never", sizeof(adsb_ok) - 1);
  } else {
    snprintf(adsb_ok, sizeof(adsb_ok), "%lus", adsb_age_ms / 1000UL);
  }
  adsb_ok[sizeof(adsb_ok) - 1] = '\0';

  size_t lfs_used = 0;
  size_t lfs_total = 0;
  const bool lfs_ok = services::route_cache::flashUsage(&lfs_used, &lfs_total);
  char lfs_buf[24];
  if (lfs_ok && lfs_total > 0) {
    snprintf(lfs_buf, sizeof(lfs_buf), "%u/%uKB",
             static_cast<unsigned>(lfs_used / 1024U),
             static_cast<unsigned>(lfs_total / 1024U));
  } else {
    strncpy(lfs_buf, "n/a", sizeof(lfs_buf) - 1);
    lfs_buf[sizeof(lfs_buf) - 1] = '\0';
  }

  const uint32_t loop_stack =
      static_cast<uint32_t>(uxTaskGetStackHighWaterMark(nullptr) * sizeof(StackType_t));

  char wx_ok[16];
  const uint32_t wx_age_ms = services::weather::dataAgeMs();
  if (wx_age_ms == UINT32_MAX) {
    strncpy(wx_ok, "never", sizeof(wx_ok) - 1);
  } else {
    snprintf(wx_ok, sizeof(wx_ok), "%lus", wx_age_ms / 1000UL);
  }
  wx_ok[sizeof(wx_ok) - 1] = '\0';

  const unsigned long sweep_gap_ms =
      (g_screen == AppScreen::Radar && g_radar_visible && g_last_sweep_done_ms != 0)
          ? millis() - g_last_sweep_done_ms
          : 0UL;

  const unsigned diag_ivl_sec =
      diag_ivl_ms > 0 ? static_cast<unsigned>(diag_ivl_ms / 1000UL) : 0U;
  const unsigned sweep_fps =
      diag_ivl_sec > 0 ? static_cast<unsigned>(g_diag_sweep_frames / diag_ivl_sec) : 0U;

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  // "ppa/123/4100us/9800us": turned by the PPA, turns since boot, avg / max turn time.
  char turn_buf[48];
  uint32_t turn_avg_us = 0;
  uint32_t turn_max_us = 0;
  p4rot::takeStats(&turn_avg_us, &turn_max_us);
  snprintf(turn_buf, sizeof(turn_buf), "%s/%lu/%luus/%luus", p4rot::modeName(),
           static_cast<unsigned long>(p4rot::turnCount()),
           static_cast<unsigned long>(turn_avg_us), static_cast<unsigned long>(turn_max_us));
  // Scan-out underrun frames since boot (should stay 0; see p4scan).
  const unsigned long scan_under = static_cast<unsigned long>(p4scan::underrunFrames());
#else
  const char* turn_buf = "off";
  const unsigned long scan_under = 0;
#endif

  Serial.printf(
      "[diag] %s uptime=%uh%02um free=%u min=%u ivl_min=%u max_blk=%u psram=%u wifi=%s rssi=%d "
      "screen=%s radar_vis=%d ac=%u ac_in=%u adsb_ok=%s adsb_busy=%u adsb_fail=%u "
      "adsb_proc_max=%lums wx_ok=%s wx_valid=%d wx_busy=%d wx_ready=%d wx_backoff=%lus "
      "tz_auto=%d tz_resolved=%d tz_busy=%d "
      "https=%d idle=%d hold=%d idle_clk=%d full_draw=%d route_wkr=%d route_pause=%d "
      "sweep_gap=%lums sweep_fps=%u bg=%d ct=%d base=%d detail_sp=%d slow_loops=%u stk_loop=%u "
      "stk_adsb=%u loop_max=%lums lfs=%s turn=%s under=%lu\n",
      tag, hours, mins, ESP.getFreeHeap(), ESP.getMinFreeHeap(), g_diag_interval_min_heap,
      ESP.getMaxAllocHeap(), heap_caps_get_free_size(MALLOC_CAP_SPIRAM), wifi_up ? "up" : "down",
      rssi, screenName(g_screen), g_radar_visible ? 1 : 0,
      static_cast<unsigned>(services::adsb::aircraftCount()),
      static_cast<unsigned>(ui::radarDisplayInRangeAircraftCount()), adsb_ok,
      services::adsb::fetchInProgress() ? 1U : 0U, services::adsb::fetchFailStreak(),
      g_diag_adsb_process_max_ms, wx_ok, services::weather::hasData() ? 1 : 0,
      services::weather::fetchInProgress() ? 1 : 0, services::weather::fetchReady() ? 1 : 0,
      services::weather::retryBackoffMs() / 1000UL, services::clock::useAutoTimezone() ? 1 : 0,
      services::tzlookup::hasResolvedTimezone() ? 1 : 0,
      services::tzlookup::lookupInProgress() ? 1 : 0,
      services::https::busy() ? 1 : 0,
      g_auto_idle_clock ? 1 : 0, g_hold_empty_radar ? 1 : 0,
      ui::displayPrefsAutoIdleClockEnabled() ? 1 : 0, g_radar_full_draw_pending ? 1 : 0,
      services::route::detailWorkerBusy() ? 1 : 0, services::route::detailAdsbFetchPaused() ? 1 : 0,
      sweep_gap_ms, sweep_fps, ui::radarDisplayDebugBgReady() ? 1 : 0,
      ui::radarDisplayDebugContentReady() ? 1 : 0, ui::radarDisplayDebugContentBaseValid() ? 1 : 0,
      ui::flightDetailSpriteReady() ? 1 : 0, g_diag_slow_loops, loop_stack,
      services::adsb::fetchTaskStackFreeBytes(), g_loop_max_ms, lfs_buf, turn_buf, scan_under);

  // loop_max resets at the end of this pass, after it has been measured (loop()).
  g_diag_loop_stats_reset_pending = true;
  g_diag_sweep_frames = 0;
  g_diag_slow_loops = 0;
  g_diag_adsb_process_max_ms = 0;
  g_diag_interval_min_heap = ESP.getFreeHeap();
}

void tickDiagLog() {
  const unsigned long now = millis();
  if (g_last_heap_log_ms != 0 && now - g_last_heap_log_ms < config::kDiagLogIntervalMs) {
    return;
  }
  const unsigned long diag_ivl_ms =
      g_last_heap_log_ms != 0 ? now - g_last_heap_log_ms : config::kDiagLogIntervalMs;
  g_last_heap_log_ms = now;
  logDiagLine("tick", diag_ivl_ms);
}

bool bootDetailsActive() { return g_boot_details_until_ms != 0; }
bool disclaimerActive() { return g_screen == AppScreen::Disclaimer; }

bool adsbFetchScreenActive() {
  if (WiFi.status() != WL_CONNECTED) {
    return false;
  }
  if (g_screen == AppScreen::Radar && g_radar_visible) {
    return true;
  }
  if (g_screen == AppScreen::FlightDetail) {
    return true;
  }
  if (g_auto_idle_clock &&
      (g_screen == AppScreen::Clock || g_screen == AppScreen::Weather)) {
    return true;
  }
  return bootDetailsActive();
}

bool adsbDnsReady(unsigned long now) {
  (void)now;
  // There used to be a WiFi.hostByName() probe here, on the loop. With Wi-Fi up but
  // the internet down it blocked 5-15 s every 1.5 s, freezing the radar and dropping
  // taps. The fetch worker resolves the name itself on core 0; a dead DNS / internet
  // now shows up as failed polls (fail streak -> "Flight data offline" badge and
  // poll back-off), so g_adsb_dns_fail_since_ms stays 0.
  g_adsb_dns_fail_since_ms = 0;
  return WiFi.status() == WL_CONNECTED;
}

void noteSecondaryActivity() {
  if (g_screen != AppScreen::Radar) {
    g_secondary_activity_ms = millis();
  }
}

void resetFlightDetailPageSettle() {
  g_detail_page_settled = false;
  g_detail_enrich_failsafe_shown = false;
  g_detail_page_started_ms = millis();
  ui::flightDetailSetEnrichFailsafe(false);
  ui::flightDetailSetIdleCountdown(false, 0, 0);
}

/** Drop detail session UI/state after reclaiming sprite/photo/route worker heap. */
void clearFlightDetailSessionAfterLeave() {
  g_detail_page_settled = false;
  g_detail_enrich_failsafe_shown = false;
  g_detail_page_started_ms = 0;
  ui::flightDetailSetEnrichFailsafe(false);
  ui::flightDetailSetIdleCountdown(false, 0, 0);
}

void noteClockWeatherActivity() { g_clock_weather_activity_ms = millis(); }

void releaseHttpsPressureMemory() {
  ui::flightDetailReleaseSprite();
  services::route::cancelDetailEnrichment();
  services::route::tickDetailSpriteRelease();
  services::photo::cancel();
}

/** After leaving flight detail: drop route worker stack (16KB internal) so max_blk recovers. */
void releaseDetailWorkerForHeap() {
  services::route::shutdownDetailWorker();
}

/** Drop radar PSRAM sprites and drain TLS when max_blk is still tight after detail. */
void recoverRadarHeapPressure(const char* reason, uint32_t drain_ms = 1200) {
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  // 4C: the radar sprites live in PSRAM and the panel is MIPI-DSI (no SPI DMA), so
  // dropping them frees no internal RAM; draining TLS here only stalled the UI.
  (void)reason;
  (void)drain_ms;
  return;
#endif
  const uint32_t blk_now = ESP.getMaxAllocHeap();
  if (blk_now >= config::kMinContiguousHeapForAdsbTls) {
    return;
  }

  // Mid-TLS sprite teardown does not coalesce heap; it only forces expensive redraws.
  if ((services::https::busy() || services::adsb::fetchInProgress()) &&
      strcmp(reason, "detail_resume") != 0) {
    return;
  }

  static unsigned long s_last_recover_ms = 0;
  static uint32_t s_last_recover_blk = 0;
  const unsigned long now = millis();
  if (s_last_recover_ms != 0 && now - s_last_recover_ms < 10000UL &&
      blk_now + 512U >= s_last_recover_blk) {
    return;
  }

  const uint32_t free_before = ESP.getFreeHeap();
  ui::radarDisplayReleasePressureSprites();
  if (drain_ms > 0) {
    services::https::drainTlsHeapAfterSession(drain_ms);
  }
  s_last_recover_ms = now;
  s_last_recover_blk = ESP.getMaxAllocHeap();

  if (config::kRadarResumeDebug || config::kSerialTraceDebug) {
    static unsigned long s_last_log_ms = 0;
    if (now - s_last_log_ms >= 2000UL) {
      s_last_log_ms = now;
      Serial.printf("[radar] heap_pressure %s free=%u->%u blk=%u->%u\n", reason, free_before,
                    ESP.getFreeHeap(), blk_now, ESP.getMaxAllocHeap());
    }
  }
}

void noteRadarFullDrawComplete() {
  const unsigned long now = millis();
  g_last_sweep_done_ms = now;
  g_last_radar_frame_ms = now;
}

/** After flight detail, release detail/route pressure and let TLS buffers drain.
 *  Internal free heap settles at ~39KB post-enrichment; WiFi recycle does not
 *  restore it and stalls the UI for seconds — the ADS-B floor matches route APIs. */
void reclaimHeapAfterFlightDetail() {
  const uint32_t heap_before = ESP.getFreeHeap();
  const uint32_t blk_before = ESP.getMaxAllocHeap();

  releaseHttpsPressureMemory();
  releaseDetailWorkerForHeap();
#if !defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  // 4C: no drain on the loop (it always slept >=150 ms and up to 2.5 s on every exit
  // from flight detail). The next HTTPS user drains before its own TLS session.
  services::https::drainTlsHeapAfterSession(2500);
  recoverRadarHeapPressure("detail_resume");
#endif

  if (config::kRadarResumeDebug || config::kSerialTraceDebug) {
    Serial.printf("[radar] resume_reclaim heap=%u->%u blk=%u->%u adsb_ok=%d\n", heap_before,
                  ESP.getFreeHeap(), blk_before, ESP.getMaxAllocHeap(),
                  services::https::heapReadyForAdsb() ? 1 : 0);
  }
}

bool heapBlocksPanel() {
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  // The 4C's MIPI-DSI panel is a framebuffer in PSRAM: drawing needs no SPI DMA
  // descriptors, so internal-heap fragmentation can never block it.
  return false;
#else
  return ESP.getMaxAllocHeap() < config::kMinContiguousHeapForPanelSpi;
#endif
}

/** Flight detail draw uses RAM/sprite only — not the HTTPS lock.
 *  Only the brief sprite-release handshake (loop frees the PSRAM sprite for TLS
 *  heap) must hold off drawing; a merely-busy worker does not, so scroll redraws
 *  stay instant and the route line fills in async when enrichment lands. */
bool detailDrawBlocked() {
  return services::route::detailDrawUnsafe();
}


void completeDeferredRadarDraw() {
  if (!g_radar_full_draw_pending || g_screen != AppScreen::Radar || !g_radar_visible) {
    return;
  }
  if (heapBlocksPanel()) {
    recoverRadarHeapPressure("deferred_draw", 600);
  }
  if (heapBlocksPanel()) {
    if (config::kRadarResumeDebug) {
      static unsigned long s_last_defer_log_ms = 0;
      const unsigned long now = millis();
      if (now - s_last_defer_log_ms >= 2000UL) {
        logRadarDebugState("defer_spi_heap");
        s_last_defer_log_ms = now;
      }
    }
    return;
  }
  PanelSession panel(tft);
  ui::radarDisplayDraw();
  g_radar_full_draw_pending = false;
  g_radar_full_draw_pending_since_ms = 0;
  noteRadarFullDrawComplete();
  if (config::kSerialTraceDebug || config::kRadarResumeDebug) {
    Serial.println("[radar] deferred full draw complete");
  }
}

void showRadar() {
  // Drawn with or without Wi-Fi: during an outage the radar keeps sweeping with its
  // "No Wi-Fi" pill. (It used to return here, so any way back to the radar while the
  // link was down -- the boot splash ending, a detail or settings timeout, night mode
  // ending -- left the previous screen frozen on the panel until Wi-Fi returned.)
  // Before the first connect the boot / setup screen stays: the radar has no map
  // or disclaimer yet (startOnlineServices() starts that flow).
  if (!g_online_services_started) {
    g_radar_visible = false;
    return;
  }
  ui::flightDetailReleaseSprite();
  g_radar_visible = true;
  g_radar_visible_since_ms = millis();
  g_last_adsb_fetch_ms = 0;

  if (heapBlocksPanel()) {
    recoverRadarHeapPressure("show_radar", 600);
  }

  if (heapBlocksPanel()) {
    g_radar_full_draw_pending = true;
    g_radar_full_draw_pending_since_ms = millis();
    if (config::kSerialTraceDebug || config::kRadarResumeDebug) {
      logRadarDebugState("show_defer_heap");
    }
    return;
  }

  PanelSession panel(tft);
  ui::radarDisplayDraw();
  g_radar_full_draw_pending = false;
  g_radar_full_draw_pending_since_ms = 0;
  noteRadarFullDrawComplete();
  if (config::kRadarResumeDebug) {
    logRadarDebugState("show_drew");
  }
}

void showFlightDetail() {
  // Drawn without Wi-Fi too (planes held from the last poll; route and photo lookups
  // fail softly). Returning here left the radar frozen behind a detail screen that
  // never appeared after a tap during an outage.
  // Detail compositing uses a PSRAM sprite; only the brief sprite-release
  // handshake must block. Do not hard-gate on panel SPI max_blk — that left
  // devices stuck at ~9.7 KB max_blk never redrawing / never enriching.
  if (detailDrawBlocked()) {
    g_flight_detail_draw_pending = true;
    if (config::kSerialTraceDebug || config::kRadarResumeDebug) {
      static unsigned long s_last_detail_block_log_ms = 0;
      const unsigned long now_ms = millis();
      if (now_ms - s_last_detail_block_log_ms >= 2000UL) {
        s_last_detail_block_log_ms = now_ms;
        Serial.printf("[radar] detail_draw_block sprite_rel=%d route_wkr=%d heap=%u max_blk=%u\n",
                      services::route::detailWorkerDebugSpriteReleasePending() ? 1 : 0,
                      services::route::detailWorkerBusy() ? 1 : 0, ESP.getFreeHeap(),
                      ESP.getMaxAllocHeap());
      }
    }
    g_radar_visible = false;
    return;
  }
  g_flight_detail_draw_pending = false;
  PanelSession panel(tft);
  ui::flightDetailDraw();
  if (!ui::flightDetailSpriteReady()) {
    g_flight_detail_draw_pending = true;
  }
  g_radar_visible = false;
}

void requestFlightDetailRouteEnrich(const bool immediate) {
  const char* callsign = ui::flightDetailSelectedCallsign();
  const char* hex = ui::flightDetailSelectedHex();
  if (config::kSerialTraceDebug) {
    Serial.printf("[detail] enrich request %s hex=%s immediate=%d\n",
                  callsign != nullptr ? callsign : "(none)",
                  hex != nullptr ? hex : "(none)", immediate ? 1 : 0);
  }
  if (callsign != nullptr) {
    services::route::onFlightDetailSelected(callsign, immediate);
    services::photo::onFlightDetailSelected(callsign, hex, immediate,
                                            ui::flightDetailSelectedType());
  }
}

void tickFlightDetailRouteEnrich() {
  static bool s_detail_enrich_in_flight = false;
  if (g_screen != AppScreen::FlightDetail) {
    s_detail_enrich_in_flight = false;
    return;
  }
  const unsigned long now = millis();
  services::route::tickDetailSpriteRelease();
  services::route::tickDetailEnrichDebounce(now);
  services::route::tickDetailWorkerWatchdog(now);
  services::photo::tickDebounce(now);

  const char* ui_callsign = ui::flightDetailSelectedCallsign();
  const char* route_callsign = services::route::detailSelectionCallsign();
  if (ui_callsign != nullptr && route_callsign != nullptr &&
      strcmp(ui_callsign, route_callsign) != 0) {
    services::route::onFlightDetailSelected(ui_callsign, false);
    services::photo::onFlightDetailSelected(ui_callsign, ui::flightDetailSelectedHex(),
                                            false, ui::flightDetailSelectedType());
  }

  if (services::photo::ready()) {
    bool needs_redraw = true;
    if (services::photo::consume(&needs_redraw) && needs_redraw) {
      if (config::kSerialTraceDebug) {
        const char* cs = ui::flightDetailSelectedCallsign();
        Serial.printf("[detail] photo ready -> redraw %s\n",
                      cs != nullptr ? cs : "(none)");
      }
      const ui::fx::ScreenChange fx_change(ui::fx::Transition::Crossfade);  // photo fades in
      showFlightDetail();
    }
  }

  if (services::route::detailEnrichmentReady()) {
    bool needs_redraw = true;
    if (services::route::detailEnrichmentConsume(&needs_redraw)) {
      s_detail_enrich_in_flight = false;
      if (needs_redraw) {
        if (config::kSerialTraceDebug) {
          const char* cs = ui::flightDetailSelectedCallsign();
          Serial.printf("[detail] enrich ready -> redraw %s\n",
                        cs != nullptr ? cs : "(none)");
        }
        const ui::fx::ScreenChange fx_change(ui::fx::Transition::Crossfade);  // route fades in
        showFlightDetail();
        ui::flightDetailMarkEnrichRedrawn(ui::flightDetailSelectedCallsign());
      } else if (config::kSerialTraceDebug) {
        const char* cs = ui::flightDetailSelectedCallsign();
        Serial.printf("[detail] enrich skip redraw %s (already on screen)\n",
                      cs != nullptr ? cs : "(none)");
      }
    }
  }

  const char* callsign = ui::flightDetailSelectedCallsign();
  const bool in_flight =
      callsign != nullptr && services::route::detailEnrichmentInFlight(callsign);
  if (in_flight != s_detail_enrich_in_flight) {
    s_detail_enrich_in_flight = in_flight;
    // Opening flight detail already drew the screen; completion redraws via consume().
  }

  if (!g_detail_page_settled) {
    const bool route_photo_done =
        callsign == nullptr ||
        (!services::route::detailEnrichmentInFlight(callsign) &&
         services::photo::settled(callsign));
    if (route_photo_done) {
      g_detail_page_settled = true;
      const unsigned long timeout_ms = ui::displayPrefsFlightDetailTimeoutMs();
      // Arm 10s/20s idle only once route+photo have settled; 30s stays wall-clock.
      if (timeout_ms == 10000UL || timeout_ms == 20000UL) {
        g_secondary_activity_ms = now;
      }
      if (config::kSerialTraceDebug) {
        Serial.printf("[detail] page settled %s (arm timeout=%lu)\n",
                      callsign != nullptr ? callsign : "(none)", timeout_ms);
      }
    }
  }

  // Enrich failsafe (Manual / 10s / 20s / 30s): wall-clock from page open/selection.
  // Message only — never auto-returns. Auto-return rules are in tickSecondaryScreenTimeout.
  if (!g_detail_page_settled && !g_detail_enrich_failsafe_shown &&
      static_cast<long>(now - g_detail_page_started_ms) >=
          static_cast<long>(config::kFlightDetailEnrichFailsafeMs)) {
    g_detail_enrich_failsafe_shown = true;
    ui::flightDetailSetEnrichFailsafe(true);
    if (config::kSerialTraceDebug) {
      Serial.println("[detail] enrich failsafe message");
    }
    showFlightDetail();
  }

  {
    const unsigned long timeout_ms = ui::displayPrefsFlightDetailTimeoutMs();
    bool countdown_active = false;
    if (timeout_ms == 30000UL) {
      countdown_active = true;
    } else if ((timeout_ms == 10000UL || timeout_ms == 20000UL) && g_detail_page_settled) {
      countdown_active = true;
    }
    ui::flightDetailSetIdleCountdown(countdown_active, g_secondary_activity_ms, timeout_ms);
  }

  ui::flightDetailTick(now);
}

void showSettings() {
  ui::flightDetailReleaseSprite();
  ui::infoScreenDraw();
  g_radar_visible = false;
}

void showClock() {
  ui::flightDetailReleaseSprite();
  services::weather::requestOnScreenOpen();
  ui::clockScreenDraw();
  g_radar_visible = false;
  g_last_clock_minute_stamp = services::clock::localMinuteStamp();
  noteClockWeatherActivity();
}

void showClockSettings() {
  ui::flightDetailReleaseSprite();
  ui::clockSettingsScreenDraw();
  g_radar_visible = false;
}

void showWeather() {
  ui::flightDetailReleaseSprite();
  services::weather::requestOnScreenOpen();
  ui::weatherScreenDraw();
  g_radar_visible = false;
  noteClockWeatherActivity();
}

void showDetails(bool boot_splash = false) {
  ui::flightDetailReleaseSprite();
  ui::detailsScreenDraw(boot_splash);
  g_radar_visible = false;
}

void showDisclaimer() {
  ui::flightDetailReleaseSprite();
  int countdown_sec = -1;
  if (g_disclaimer_auto_until_ms != 0) {
    const long remaining_ms =
        static_cast<long>(g_disclaimer_auto_until_ms - millis());
    countdown_sec = remaining_ms > 0
                        ? static_cast<int>((remaining_ms + 999L) / 1000L)
                        : 0;
  }
  g_disclaimer_last_countdown_sec = countdown_sec;
  ui::disclaimerScreenDraw(countdown_sec);
  g_radar_visible = false;
}

void beginBootDetailsSplash() {
  const ui::fx::ScreenChange fx_change(ui::fx::Transition::Crossfade);
  g_screen = AppScreen::Details;
  g_boot_details_until_ms = millis() + config::kBootDetailsDurationMs;
  showDetails(true);
  Serial.println("Screen: details (boot splash)");
  logNavContext("boot_splash");
}

void acceptDisclaimerAndContinue() {
  hardware::buzzerClick();
  inputDiscardPendingInteractions();
  g_disclaimer_auto_until_ms = 0;
  g_disclaimer_last_countdown_sec = -1;
  // Persistence only when the touchscreen Accept path left the checkbox on.
  if (ui::disclaimerScreenRememberChecked()) {
    services::disclaimer::rememberCurrent();
    Serial.println("[disclaimer] accepted (remembered)");
  } else {
    // One-time Accept: clear any prior remembered version if the user unchecked.
    if (services::disclaimer::storedVersion() != 0) {
      services::disclaimer::clear();
    }
    Serial.println("[disclaimer] accepted (once)");
  }
  beginBootDetailsSplash();
  logNavContext("disclaimer_accepted");
}

void continueAfterRememberedDisclaimer() {
  inputDiscardPendingInteractions();
  g_disclaimer_auto_until_ms = 0;
  g_disclaimer_last_countdown_sec = -1;
  beginBootDetailsSplash();
  logNavContext("disclaimer_timeout");
}

void beginDisclaimerScreen() {
  const bool remembered = services::disclaimer::isRemembered();
  ui::disclaimerScreenReset(remembered);
  g_disclaimer_auto_until_ms =
      remembered ? (millis() + config::kDisclaimerRememberedTimeoutMs) : 0;
  g_disclaimer_last_countdown_sec = -1;
  g_screen = AppScreen::Disclaimer;
  showDisclaimer();
  Serial.printf("Screen: disclaimer (%s)\n",
                remembered ? "remembered countdown" : "wait for Accept");
  logNavContext(remembered ? "disclaimer_countdown" : "disclaimer");
}

void applySettingsLive() {
  services::route::cancelDetailEnrichment();
  services::photo::cancel();
  ui::flightDetailReleaseSprite();
  g_last_adsb_fetch_ms = 0;

  // Night mode: a phone Save (or a map upload) must not relight the dimmed clock or
  // draw the day screen behind a sleeping panel. Keep the night look until morning.
  if (g_off_hours_active) {
    if (services::offhours::mode() == services::offhours::Mode::Dim) {
      g_screen = AppScreen::Clock;
      showClock();
      hardware::displayBrightnessOverride(20);
    }
    return;
  }
  hardware::displayApplyBrightness();

  switch (g_screen) {
    case AppScreen::Radar:
      showRadar();
      break;
    case AppScreen::FlightDetail:
      showFlightDetail();
      requestFlightDetailRouteEnrich(true);
      break;
    case AppScreen::Settings:
      showSettings();
      break;
    case AppScreen::Details:
      showDetails();
      break;
    case AppScreen::Clock:
      showClock();
      break;
    case AppScreen::ClockSettings:
      showClockSettings();
      break;
    case AppScreen::Weather:
      showWeather();
      break;
    case AppScreen::Orientation:
      ui::radarDisplayDrawOrientationPreview();
      break;
    case AppScreen::Disclaimer:
      if (!services::disclaimer::isRemembered()) {
        ui::disclaimerScreenSetRememberChecked(false);
        g_disclaimer_auto_until_ms = 0;
        g_disclaimer_last_countdown_sec = -1;
      }
      showDisclaimer();
      break;
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
    case AppScreen::SkyEvent:
      ui::sky::detailDraw();
      break;
#endif
  }
  Serial.println("[settings] applied live");
}

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
/** Rocket launch / Space Station detail page: back to the radar after this long (ms). */
constexpr unsigned long kSkyEventTimeoutMs = 30000UL;
#endif

void returnToRadar(bool from_idle_timeout = false, bool manual_navigation = false) {
  // Crossfade unless a swipe already set up a slide (the outer change wins).
  const ui::fx::ScreenChange fx_change(ui::fx::Transition::Crossfade);
  const AppScreen from_screen = g_screen;
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  if (from_screen == AppScreen::SkyEvent) {
    ui::sky::detailRelease();
  }
#endif
  g_auto_idle_clock = false;
  g_hold_empty_radar = false;
  g_manual_radar_timed_visit = false;
  if (manual_navigation) {
    if (ui::displayPrefsAutoIdleClockEnabled()) {
      // Manual visit grace only applies when clock/forecast has a timed return;
      // with Manual (0) timeout, fall through to normal idle-clock after
      // kRadarMinVisibleMs so empty radar can still reclaim the clock screen.
      if (ui::displayPrefsClockWeatherTimeoutMs() != 0) {
        g_manual_radar_timed_visit = true;
        g_clock_weather_activity_ms = millis();
      }
    } else {
      g_hold_empty_radar = true;
    }
  }
  if (g_screen == AppScreen::Clock || g_screen == AppScreen::Weather) {
    services::weather_icon::releaseBuffer();
  }
  if (from_screen == AppScreen::FlightDetail && config::kRadarResumeDebug) {
    const char* cs = ui::flightDetailSelectedCallsign();
    Serial.printf("[radar] resume_pre callsign=%s step=%s sprite_rel=%d detail_sp=%d "
                  "route_wkr=%d route_pause=%d https=%d adsb_busy=%d heap=%u\n",
                  cs != nullptr ? cs : "(none)", services::route::detailWorkerDebugStepTag(),
                  services::route::detailWorkerDebugSpriteReleasePending() ? 1 : 0,
                  ui::flightDetailSpriteReady() ? 1 : 0, services::route::detailWorkerBusy() ? 1 : 0,
                  services::route::detailAdsbFetchPaused() ? 1 : 0, services::https::busy() ? 1 : 0,
                  services::adsb::fetchInProgress() ? 1 : 0, ESP.getFreeHeap());
  }
  if (g_screen == AppScreen::FlightDetail) {
    reclaimHeapAfterFlightDetail();
    clearFlightDetailSessionAfterLeave();
  } else {
    services::route::cancelDetailEnrichment();
    services::photo::cancel();
  }
  if (from_idle_timeout) {
    ui::infoScreenResetToMain();
    ui::clockSettingsResetFocus();
  }
  // Every return drops queued input. Clock, weather and About ignore taps and pinches,
  // so they stayed queued; an automatic return ("aircraft appeared", feed back) then
  // opened flight detail or changed the range on its own minutes later.
  inputDiscardPendingInteractions();
  g_screen = AppScreen::Radar;
  g_radar_visible = false;
  showRadar();
  // Settings / detail / clock leave: re-alert any watch targets still in range.
  if (from_screen != AppScreen::Radar) {
    services::alert::notifyRadarResumed();
  }
  if (from_screen == AppScreen::FlightDetail && config::kRadarResumeDebug) {
    logRadarDebugState(from_idle_timeout ? "resume_timeout" : "resume");
  }
  Serial.println(from_idle_timeout ? "Screen: radar (timeout)"
                                   : "Screen: radar");
  logNavContext(from_idle_timeout ? "radar_timeout" : "radar");
}

void returnToClockFromIdleTimeout() {
  const ui::fx::ScreenChange fx_change(ui::fx::Transition::Crossfade);
  ui::clockSettingsResetFocus();
  inputDiscardPendingInteractions();
  g_screen = AppScreen::Clock;
  showClock();
  Serial.println("Screen: clock (timeout)");
  logNavContext("clock_timeout");
}

void openSettingsFromRadar() {
  const ui::fx::ScreenChange fx_change(ui::fx::Transition::Crossfade);
  ui::infoScreenResetToMain();
  g_screen = AppScreen::Settings;
  noteSecondaryActivity();
  showSettings();
  Serial.println("Screen: settings (1, Status)");
  logNavContext("settings_p1");
}

void showOrientationPreview() {
  g_radar_visible = false;
  ui::radarDisplayDrawOrientationPreview();
}

void openOrientationAdjust(int8_t first_delta) {
  const ui::fx::ScreenChange fx_change(ui::fx::Transition::Crossfade);
  g_facing_saved_deg = ui::radar::facingDeg();
  if (first_delta != 0) {
    ui::radar::facingStep(first_delta);
  }
  g_screen = AppScreen::Orientation;
  noteSecondaryActivity();
  showOrientationPreview();
  Serial.printf("Screen: orientation (facing %u)\n",
                static_cast<unsigned>(ui::radar::facingDeg()));
  logNavContext("orient");
}

void saveOrientationAdjust() {
  const ui::fx::ScreenChange fx_change(ui::fx::Transition::Crossfade);
  ui::radar::persistFacingDeg();
  ui::infoScreenSetPage(ui::InfoSettingsPage::Display);
  g_screen = AppScreen::Settings;
  noteSecondaryActivity();
  showSettings();
  Serial.println("Screen: settings (2, Display) facing saved");
  logNavContext("orient_save");
}

void cancelOrientationAdjust() {
  const ui::fx::ScreenChange fx_change(ui::fx::Transition::Crossfade);
  ui::radar::applyFacingDeg(g_facing_saved_deg);
  ui::infoScreenSetPage(ui::InfoSettingsPage::Display);
  g_screen = AppScreen::Settings;
  noteSecondaryActivity();
  showSettings();
  Serial.println("Screen: settings (2, Display) facing cancelled");
  logNavContext("orient_cancel");
}

void openClockFromRadar() {
  const ui::fx::ScreenChange fx_change(ui::fx::Transition::Crossfade);
  g_auto_idle_clock = false;
  g_hold_empty_radar = false;
  g_manual_radar_timed_visit = false;
  g_screen = AppScreen::Clock;
  showClock();
  Serial.println("Screen: clock");
  logNavContext("clock");
}

void openClockFromIdleRadar() {
  const ui::fx::ScreenChange fx_change(ui::fx::Transition::Crossfade);
  g_hold_empty_radar = false;
  g_manual_radar_timed_visit = false;
  g_auto_idle_clock = true;
  g_screen = AppScreen::Clock;
  showClock();
  Serial.println("Screen: clock (idle)");
  logNavContext("clock_idle");
}

void openDetailsFromRadar() {
  const ui::fx::ScreenChange fx_change(ui::fx::Transition::Crossfade);
  g_screen = AppScreen::Details;
  noteSecondaryActivity();
  showDetails();
  Serial.println("Screen: details");
  logNavContext("details");
}

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
void openSkyEventFromRadar() {
  const ui::fx::ScreenChange fx_change(ui::fx::Transition::Crossfade);
  ui::flightDetailReleaseSprite();
  inputDiscardPendingInteractions();  // a double tap on the banner must not close it again
  g_screen = AppScreen::SkyEvent;
  g_radar_visible = false;
  noteSecondaryActivity();
  ui::sky::detailSetCountdown(g_secondary_activity_ms, kSkyEventTimeoutMs);
  ui::sky::detailDraw();
  Serial.println("Screen: sky event");
  logNavContext("sky");
}
#endif

void openWeatherFromClock() {
  const ui::fx::ScreenChange fx_change(ui::fx::Transition::Crossfade);
  g_screen = AppScreen::Weather;
  showWeather();
  Serial.println("Screen: weather");
  logNavContext("weather");
}

void openClockSettingsFromClock() {
  const ui::fx::ScreenChange fx_change(ui::fx::Transition::Crossfade);
  ui::clockSettingsResetFocus();
  g_screen = AppScreen::ClockSettings;
  noteSecondaryActivity();
  showClockSettings();
  Serial.println("Screen: clock settings");
  logNavContext("clock_settings");
}

void openFlightDetailFromRadar(int16_t tap_x, int16_t tap_y, bool from_screen_tap) {
  if (from_screen_tap) {
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
    // A tap on the overhead sign opens the plane it names.
    char sign_hex[7];
    if (!ui::overheadSignHitTest(tap_x, tap_y, sign_hex, sizeof(sign_hex)) ||
        !ui::flightDetailSelectHex(sign_hex)) {
      ui::flightDetailSelectAtScreen(tap_x, tap_y);
    }
#else
    ui::flightDetailSelectAtScreen(tap_x, tap_y);
#endif
  } else {
    ui::flightDetailSelectClosest();
  }
  const ui::fx::ScreenChange fx_change(ui::fx::Transition::Crossfade);
  g_screen = AppScreen::FlightDetail;
  noteSecondaryActivity();
  resetFlightDetailPageSettle();
  inputDiscardPendingInteractions();
  requestFlightDetailRouteEnrich(true);
  showFlightDetail();
  if (config::kRadarResumeDebug) {
    const char* cs = ui::flightDetailSelectedCallsign();
    Serial.printf("[radar] detail_open callsign=%s detail_sp=%d route_wkr=%d route_pause=%d "
                  "https=%d adsb_busy=%d heap=%u max_blk=%u\n",
                  cs != nullptr ? cs : "(none)", ui::flightDetailSpriteReady() ? 1 : 0,
                  services::route::detailWorkerBusy() ? 1 : 0,
                  services::route::detailAdsbFetchPaused() ? 1 : 0, services::https::busy() ? 1 : 0,
                  services::adsb::fetchInProgress() ? 1 : 0, ESP.getFreeHeap(),
                  ESP.getMaxAllocHeap());
  }
  Serial.println("Screen: flight detail");
  logNavContext("flight_detail");
}

void onFlightDetailStep(int8_t delta) {
  if (g_screen != AppScreen::FlightDetail || delta == 0) {
    return;
  }
  noteSecondaryActivity();
  if (config::kSerialTraceDebug) {
    Serial.printf("[detail] encoder step %+d\n", static_cast<int>(delta));
  }
  if (ui::flightDetailCycle(delta)) {
    // Taps and swipes set up a slide around this; anything else crossfades.
    const ui::fx::ScreenChange fx_change(ui::fx::Transition::Crossfade);
    resetFlightDetailPageSettle();
    requestFlightDetailRouteEnrich(false);
    showFlightDetail();
  }
}

void onRangeStep(int8_t delta) {
  if (g_screen != AppScreen::Radar || delta == 0) {
    return;
  }

  // Several steps (a fast pinch gathered during a redraw) change the range once and
  // redraw once.
  const float old_coverage_km = ui::radar::scaleActive().coverage_km;
  const int steps = delta > 0 ? delta : -delta;
  for (int i = 0; i < steps; ++i) {
    if (delta > 0) {
      ui::radar::scaleIncrease();
    } else {
      ui::radar::scaleDecrease();
    }
  }
  char range_label[12];
  ui::radar::formatActiveScaleTag(range_label, sizeof(range_label));
  Serial.printf("Scale: %s (coverage ~%.0f km)\n", range_label,
                ui::radar::scaleActive().coverage_km);
  services::alert::notifyRangeChanged();

  if (g_radar_visible && WiFi.status() == WL_CONNECTED) {
    recoverRadarHeapPressure("range_change", 400);
    if (heapBlocksPanel()) {
      g_radar_full_draw_pending = true;
      g_radar_full_draw_pending_since_ms = millis();
      return;
    }
    // Eased zoom (4C): the new range draws off-screen, then the old view scales
    // toward it and the sharp new frame takes over (ui/screen_fx).
    const float new_coverage_km = ui::radar::scaleActive().coverage_km;
    ui::fx::beginScreenChange();
    {
      PanelSession panel(tft);
      ui::radarDisplayDraw();
    }
    ui::fx::endZoom(new_coverage_km > 0.0f ? old_coverage_km / new_coverage_km : 1.0f);
    noteRadarFullDrawComplete();
  }
}

void noteSwipeNavigation() {
  g_ignore_swipes_until_ms = millis() + config::kSwipeNavDebounceMs;
  if (g_ignore_swipes_until_ms == 0) {
    g_ignore_swipes_until_ms = 1;  // 0 means "no debounce pending"
  }
  inputDiscardPendingInteractions();
}

/** Clock settings opened by swiping past the last settings page: swipe right goes back there. */
bool g_clock_settings_from_settings = false;

void showSettingsPageLogged() {
  showSettings();
  Serial.printf("Screen: settings (%d/%d)\n", ui::infoScreenPageNumber(),
                ui::infoScreenPageCount());
  logNavContext("settings_page");
}

void handleNavigation() {
  if (bootDetailsActive() || disclaimerActive()) {
    inputConsumeSwipe();
    return;
  }

  // Signed difference: a plain millis() < until comparison breaks when millis()
  // wraps after 49.7 days (and would block swipes for days once it does).
  if (g_ignore_swipes_until_ms != 0) {
    if (static_cast<long>(millis() - g_ignore_swipes_until_ms) < 0) {
      inputConsumeSwipe();
      return;
    }
    g_ignore_swipes_until_ms = 0;
  }

  const SwipeGesture swipe = inputConsumeSwipe();
  if (swipe == SwipeNone) {
    return;
  }
  // Whatever page this swipe opens slides in the way the finger moved (4C). The
  // screen functions below crossfade on their own; this outer change wins.
  const ui::fx::ScreenChange fx_change(
      swipe == SwipeLeft    ? ui::fx::Transition::SlideLeft
      : swipe == SwipeRight ? ui::fx::Transition::SlideRight
      : swipe == SwipeUp    ? ui::fx::Transition::SlideUp
                            : ui::fx::Transition::SlideDown);

  if (g_screen != AppScreen::Radar && g_screen != AppScreen::Clock &&
      g_screen != AppScreen::Weather) {
    noteSecondaryActivity();
  }
  if (g_screen == AppScreen::Clock || g_screen == AppScreen::Weather) {
    noteClockWeatherActivity();
  }

  // One rule for the owner: swipe up or down closes any secondary screen and goes
  // back to the radar. (Flight detail is the exception: up/down there steps
  // through the aircraft on touch boards.)
  const bool vertical = swipe == SwipeUp || swipe == SwipeDown;

  bool navigated = false;
  if (swipe == SwipeDown && g_screen == AppScreen::Radar) {
    openClockFromRadar();
    navigated = true;
  } else if (swipe == SwipeUp && g_screen == AppScreen::Radar) {
    openDetailsFromRadar();
    navigated = true;
  } else if (g_screen == AppScreen::Details) {
    // About: any swipe closes it (it used to need exactly a swipe down).
    returnToRadar(false, true);
    navigated = true;
  } else if (vertical && (g_screen == AppScreen::Clock || g_screen == AppScreen::Weather ||
                          g_screen == AppScreen::Settings ||
                          g_screen == AppScreen::ClockSettings)) {
    g_clock_settings_from_settings = false;
    returnToRadar(false, true);
    navigated = true;
  } else if (swipe == SwipeRight && g_screen == AppScreen::Clock) {
    openWeatherFromClock();
    navigated = true;
  } else if (swipe == SwipeLeft && g_screen == AppScreen::Weather) {
    g_screen = AppScreen::Clock;
    showClock();
    Serial.println("Screen: clock");
    logNavContext("clock_swipe");
    navigated = true;
  } else if (swipe == SwipeLeft && g_screen == AppScreen::Clock) {
    g_clock_settings_from_settings = false;
    openClockSettingsFromClock();
    navigated = true;
  } else if (swipe == SwipeRight && g_screen == AppScreen::ClockSettings) {
    if (g_clock_settings_from_settings) {
      g_clock_settings_from_settings = false;
      g_screen = AppScreen::Settings;
      showSettingsPageLogged();
    } else {
      g_screen = AppScreen::Clock;
      showClock();
      Serial.println("Screen: clock");
      logNavContext("clock_swipe");
    }
    navigated = true;
  } else if (swipe == SwipeLeft && g_screen == AppScreen::Radar) {
    openSettingsFromRadar();
    navigated = true;
  } else if (swipe == SwipeLeft && g_screen == AppScreen::Settings) {
    if (ui::infoScreenNextPage()) {
      ui::infoScreenResetDisplayFocus();
      showSettingsPageLogged();
      navigated = true;
    } else if (ui::infoScreenOnLastPage()) {
      // Past the last settings page: clock settings (otherwise only reachable by
      // swiping left on the clock).
      openClockSettingsFromClock();
      g_clock_settings_from_settings = true;
      navigated = true;
    }
#if !FLIGHTSCNR_HAS_ENCODER
  } else if (vertical && g_screen == AppScreen::FlightDetail) {
    // Touch only (4C): swipe up = next aircraft, down = previous (the dial's job).
    noteSecondaryActivity();
    onFlightDetailStep(swipe == SwipeUp ? 1 : -1);
    hardware::buzzerClick();
    navigated = true;
#endif
  } else if (swipe == SwipeRight && g_screen == AppScreen::FlightDetail) {
    returnToRadar(false, true);
    navigated = true;
  } else if (swipe == SwipeRight && g_screen == AppScreen::Orientation) {
    cancelOrientationAdjust();
    navigated = true;
  } else if (vertical && g_screen == AppScreen::Orientation) {
    // Same rule as the other secondary screens: up/down goes back to the radar
    // (without saving the previewed facing).
    ui::radar::applyFacingDeg(g_facing_saved_deg);
    returnToRadar(false, true);
    navigated = true;
  } else if (swipe == SwipeRight && g_screen == AppScreen::Settings) {
    if (ui::infoScreenPrevPage()) {
      ui::infoScreenResetDisplayFocus();
      showSettingsPageLogged();
    } else {
      returnToRadar(false, true);
    }
    navigated = true;
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  } else if (g_screen == AppScreen::SkyEvent) {
    returnToRadar(false, true);
    navigated = true;
#endif
  }

  if (navigated) {
    noteSwipeNavigation();
  }
}

void tickBootDetailsSplash() {
  if (g_boot_details_until_ms == 0) {
    return;
  }
  if (millis() < g_boot_details_until_ms) {
    return;
  }

  g_boot_details_until_ms = 0;
  inputDiscardPendingInteractions();
  returnToRadar(false);
  Serial.println("Screen: radar (boot splash done)");
  logNavContext("boot_splash_done");
}

void tickDisclaimerCountdown() {
  if (g_screen != AppScreen::Disclaimer || g_disclaimer_auto_until_ms == 0) {
    return;
  }

  const unsigned long now = millis();
  if (static_cast<long>(now - g_disclaimer_auto_until_ms) >= 0) {
    Serial.println("[disclaimer] auto-continue after remembered timeout");
    continueAfterRememberedDisclaimer();
    return;
  }

  const long remaining_ms = static_cast<long>(g_disclaimer_auto_until_ms - now);
  const int countdown_sec =
      remaining_ms > 0 ? static_cast<int>((remaining_ms + 999L) / 1000L) : 0;
  if (countdown_sec != g_disclaimer_last_countdown_sec) {
    g_disclaimer_last_countdown_sec = countdown_sec;
    ui::disclaimerScreenUpdateCountdown(countdown_sec);
  }
}

void tickSecondaryScreenTimeout() {
  if (bootDetailsActive() || disclaimerActive()) {
    return;
  }
  if (g_screen == AppScreen::Clock || g_screen == AppScreen::Weather) {
    const unsigned long timeout_ms = ui::displayPrefsClockWeatherTimeoutMs();
    if (timeout_ms != 0 && millis() - g_clock_weather_activity_ms >= timeout_ms) {
      // Clock/forecast timeout returns to radar after a manual visit only.
      // When idle-clock put us here (empty radar), stay on clock until visible
      // traffic appears — tickAutoIdleClock() is the only path back to radar.
      if (!g_auto_idle_clock) {
        returnToRadar(true);
      } else {
        g_clock_weather_activity_ms = millis();
      }
    }
    return;
  }
  if (g_screen == AppScreen::Radar) {
    if (g_manual_radar_timed_visit && ui::displayPrefsAutoIdleClockEnabled()) {
      const unsigned long timeout_ms = ui::displayPrefsClockWeatherTimeoutMs();
      if (timeout_ms != 0 && millis() - g_clock_weather_activity_ms >= timeout_ms) {
        g_manual_radar_timed_visit = false;
        openClockFromIdleRadar();
      }
    }
    return;
  }
  if (g_screen == AppScreen::Orientation) {
    // Tap-save or swipe-cancel normally ends it; left alone for 2 minutes, cancel (the
    // facing preview is not saved) and go back to the radar so it never sticks there.
    if (millis() - g_secondary_activity_ms >= 120000UL) {
      ui::radar::applyFacingDeg(g_facing_saved_deg);
      returnToRadar(true);
    }
    return;
  }
  if (g_screen == AppScreen::FlightDetail) {
    const unsigned long timeout_ms = ui::displayPrefsFlightDetailTimeoutMs();
    if (timeout_ms == 0) {
      // Manual: no auto-return (30s enrich failsafe still runs in enrich tick).
      return;
    }
    if (timeout_ms == 30000UL) {
      // Keep wall-clock idle from open/activity (30s enrich failsafe still runs if not settled).
      if (millis() - g_secondary_activity_ms >= timeout_ms) {
        returnToRadar(true);
      }
      return;
    }
    // 10s / 20s: idle only after settle; 30s enrich failsafe still runs while waiting.
    if (g_detail_page_settled && millis() - g_secondary_activity_ms >= timeout_ms) {
      returnToRadar(true);
    }
    return;
  }
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  if (g_screen == AppScreen::SkyEvent) {
    // Long enough to read the launch / pass details; the rim ring shows the time left.
    if (millis() - g_secondary_activity_ms >= kSkyEventTimeoutMs) {
      returnToRadar(true);
    }
    return;
  }
#endif
  if (millis() - g_secondary_activity_ms >= config::kSecondaryScreenTimeoutMs) {
    if (g_screen == AppScreen::ClockSettings) {
      returnToClockFromIdleTimeout();
    } else {
      returnToRadar(true);
    }
  }
}

void tickOffHours() {
  const unsigned long now = millis();
  if (now - g_off_hours_last_check_ms < config::kOffHoursCheckIntervalMs) {
    return;
  }
  g_off_hours_last_check_ms = now;

  if (g_off_hours_wake_override_until_ms != 0 && now < g_off_hours_wake_override_until_ms) {
    return;
  }
  if (g_off_hours_wake_override_until_ms != 0 && now >= g_off_hours_wake_override_until_ms) {
    g_off_hours_wake_override_until_ms = 0;
  }

  const bool was_active = g_off_hours_active;
  const bool is_active = services::offhours::active();
  g_off_hours_active = is_active;

  if (!was_active && is_active) {
    if (g_screen == AppScreen::Orientation) {
      ui::radar::applyFacingDeg(g_facing_saved_deg);  // drop an unsaved facing preview
    }
    const auto mode = services::offhours::mode();
    if (mode == services::offhours::Mode::DisplayOff) {
      ui::fx::finishNow();
      displaySleep();  // 4C: fades out, then the panel sleeps
      Serial.println("[offhours] entering night mode (display off)");
    } else {
      const ui::fx::ScreenChange fx_change(ui::fx::Transition::Crossfade);
      g_screen = AppScreen::Clock;
      showClock();
      hardware::displayBrightnessOverride(20);  // 4C: eased down to the night level
      Serial.println("[offhours] entering night mode (dim)");
    }
  } else if (was_active && !is_active) {
    const ui::fx::ScreenChange fx_change(ui::fx::Transition::Crossfade);
    const auto mode = services::offhours::mode();
    if (mode == services::offhours::Mode::DisplayOff) {
      displayWake();
    }
    hardware::displayBrightnessRestore();
    g_auto_idle_clock = false;
    g_screen = AppScreen::Radar;
    showRadar();
    Serial.println("[offhours] exiting night mode");
  }
}

void tickAutoIdleClock() {
  if (bootDetailsActive() || disclaimerActive()) {
    return;
  }
  if (g_screen == AppScreen::FlightDetail || g_screen == AppScreen::Settings ||
      g_screen == AppScreen::Details || g_screen == AppScreen::ClockSettings ||
      g_screen == AppScreen::Orientation) {
    return;
  }

  // Idle-clock uses in-range visible planes only (hide filter, no edge blips).
  // ac_in in [diag] is raw in-range total without hide filter.
  const size_t ac_vis = ui::radarDisplayVisibleAircraftCount();
  if (ac_vis > 0) {
    g_hold_empty_radar = false;
    g_manual_radar_timed_visit = false;
  }

  if (g_auto_idle_clock && ac_vis > 0 &&
      (g_screen == AppScreen::Clock || g_screen == AppScreen::Weather)) {
    returnToRadar(false);
    Serial.println("Screen: radar (aircraft)");
    logNavContext("radar_aircraft");
    return;
  }

  // While the feed is down the sky looks empty, so the idle clock would hide the
  // "Flight data offline" badge and the owner would never learn why there are no
  // planes. Stay on (or go back to) the radar until data flows again.
  const bool link_down = ui::radarDisplayLinkStatus() != ui::RadarLinkStatus::Ok;
  if (g_auto_idle_clock && link_down && WiFi.status() == WL_CONNECTED &&
      (g_screen == AppScreen::Clock || g_screen == AppScreen::Weather)) {
    returnToRadar(false);
    Serial.println("Screen: radar (feed down)");
    logNavContext("radar_feed_down");
    return;
  }

  const bool idle_pref = ui::displayPrefsAutoIdleClockEnabled();
  const unsigned long radar_vis_age_ms =
      g_radar_visible_since_ms != 0 ? millis() - g_radar_visible_since_ms : 0UL;
  const bool radar_min_met = radar_vis_age_ms >= config::kRadarMinVisibleMs;

  if (!g_auto_idle_clock && !g_hold_empty_radar && !g_manual_radar_timed_visit &&
      g_screen == AppScreen::Radar && g_radar_visible && ac_vis == 0 && idle_pref &&
      radar_min_met && !link_down) {
    openClockFromIdleRadar();
    return;
  }

  if (config::kRadarResumeDebug && idle_pref && g_screen == AppScreen::Radar &&
      !g_auto_idle_clock) {
    static unsigned long s_last_idle_defer_ms = 0;
    const unsigned long now = millis();
    if (now - s_last_idle_defer_ms >= 10000UL) {
      s_last_idle_defer_ms = now;
      const char* reason = nullptr;
      if (g_hold_empty_radar) {
        reason = "hold";
      } else if (g_manual_radar_timed_visit) {
        reason = "manual_visit";
      } else if (!g_radar_visible) {
        reason = "radar_not_visible";
      } else if (ac_vis > 0) {
        reason = "ac_visible";
      } else if (!radar_min_met) {
        reason = "radar_min_wait";
      }
      if (reason != nullptr) {
        Serial.printf("[idle_clk] defer: %s ac_vis=%u ac_in=%u manual=%d hold=%d "
                      "radar_vis=%d vis_age_ms=%lu\n",
                      reason, static_cast<unsigned>(ac_vis),
                      static_cast<unsigned>(ui::radarDisplayInRangeAircraftCount()),
                      g_manual_radar_timed_visit ? 1 : 0, g_hold_empty_radar ? 1 : 0,
                      g_radar_visible ? 1 : 0, radar_vis_age_ms);
      }
    }
  }
}

void tickClockDisplay() {
  if (g_screen != AppScreen::Clock) {
    return;
  }
  const uint32_t stamp = services::clock::localMinuteStamp();
  if (stamp == g_last_clock_minute_stamp) {
    return;
  }
  g_last_clock_minute_stamp = stamp;
  ui::clockScreenDraw();
}

// Weather is fetched only while the clock or forecast screen is open: a missing
// or >30-min-stale cache triggers a background refresh, and a finished fetch
// redraws the live screen. No background polling on any other screen.
void tickWeather() {
  if (g_screen != AppScreen::Clock && g_screen != AppScreen::Weather) {
    return;
  }
  if (WiFi.status() == WL_CONNECTED) {
    services::weather::requestRefresh(false);
  }
  if (services::weather::processReady()) {
    if (config::kOvernightPerfLog) {
      Serial.printf("[weather] data applied screen=%s age=%lus heap=%u\n", screenName(g_screen),
                    services::weather::dataAgeMs() / 1000UL, ESP.getFreeHeap());
    }
    if (g_screen == AppScreen::Clock) {
      showClock();
    } else {
      showWeather();
    }
  }
}

void handleInput() {
  inputPoll();
  inputPollLongPress();
  if (inputConsumeWifiResetUiCancelled()) {
    applySettingsLive();
  }
  handleNavigation();

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  // One-touch airliners: long-press anywhere on the radar shows or hides airliners and
  // cargo jets (the "Airliners" row on settings page 2; special ones still show). Alert
  // Sound stays on settings page 3 and the web page. The touch that long-pressed
  // produces no tap, so no flight detail opens.
  {
    int16_t lx = 0;
    int16_t ly = 0;
    if (inputConsumeLongPress(&lx, &ly) && g_screen == AppScreen::Radar) {
      ui::fx::touchFeedback(lx, ly);
      services::alert::toggleHideAirliners();
      ui::radarDisplayInvalidateAircraft();
      ui::radarDisplayShowAirlinersToast(!services::alert::airlinersHidden());
      return;
    }
  }
  if (g_screen == AppScreen::Radar) {
    ui::radarDisplayTickSoundOverlay();
  }
#endif

  if (g_screen == AppScreen::Radar) {
    int16_t tx = 0;
    int16_t ty = 0;
    if (inputConsumeScreenTap(&tx, &ty)) {
      ui::fx::touchFeedback(tx, ty);
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
      if (ui::sky::bannerHit(tx, ty)) {
        hardware::buzzerClick();
        openSkyEventFromRadar();
        return;
      }
#endif
      openFlightDetailFromRadar(tx, ty, true);
      return;
    }
    if (inputConsumeKnobTap()) {
      openFlightDetailFromRadar(0, 0, false);
      return;
    }
    const int8_t enc = inputConsumeEncoderDelta();
    if (enc != 0) {
      onRangeStep(enc);
      hardware::buzzerClick();
    }
    // Two-finger pinch (4C): spread = zoom in = smaller range preset.
    // Unlike the dial, a pinch stops at the ends instead of wrapping 2 mi <-> 30 mi.
    const int8_t pinch = inputConsumePinchStep();
    if (pinch != 0) {
      // Apply every step the touch task gathered, clamped to the presets left in that
      // direction (one step per pass used to drop the rest of a fast pinch).
      const uint8_t mi = ui::radar::scaleActiveMiles();
      const int count = static_cast<int>(ui::radar::kRangeMileOptionCount);
      int idx = 0;  // first preset at or above the live range
      while (idx < count - 1 && ui::radar::kRangeMileOptions[idx] < mi) {
        ++idx;
      }
      int want = -pinch;  // spread (pinch > 0) = zoom in = smaller range preset
      if (want < -idx) {
        want = -idx;
      }
      if (want > count - 1 - idx) {
        want = count - 1 - idx;
      }
      if (want != 0) {
        onRangeStep(static_cast<int8_t>(want));
      }
    }
    return;
  }

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  if (g_screen == AppScreen::SkyEvent) {
    int16_t tx = 0;
    int16_t ty = 0;
    const bool tapped = inputConsumeScreenTap(&tx, &ty);
    if (tapped || inputConsumeKnobTap()) {
      if (tapped) {
        ui::fx::touchFeedback(tx, ty);
      }
      hardware::buzzerClick();
      returnToRadar(false, true);
    }
    (void)inputConsumeEncoderDelta();
    return;
  }
#endif

  if (g_screen == AppScreen::FlightDetail) {
#if !FLIGHTSCNR_HAS_KNOB_BUTTON
    // No knob button — tap advances to the next aircraft (same as encoder +1).
    // Touch-only boards (4C): the left half steps back, the right half forward.
    int16_t tap_x = 0;
    int16_t tap_y = 0;
    if (inputConsumeScreenTap(&tap_x, &tap_y)) {
      noteSecondaryActivity();
#if !FLIGHTSCNR_HAS_ENCODER
      // Home button (bottom middle) first: straight back to the radar, sliding out
      // to the right like the swipe-right "back".
      if (ui::flightDetailHomeButtonHit(tap_x, tap_y)) {
        ui::flightDetailShowHomePressed();
        ui::fx::touchFeedback(tap_x, tap_y);
        hardware::buzzerClick();
        Serial.println("[detail] home button");
        const ui::fx::ScreenChange fx_change(ui::fx::Transition::SlideRight);
        returnToRadar(false, true);
        return;
      }
#endif
      ui::fx::touchFeedback(tap_x, tap_y);
#if !FLIGHTSCNR_HAS_ENCODER
      {
        // Right half = next aircraft: the page moves left, like turning a page.
        const bool back = tap_x < config::kDisplayWidth / 2;
        const ui::fx::ScreenChange fx_change(back ? ui::fx::Transition::SlideRight
                                                  : ui::fx::Transition::SlideLeft);
        onFlightDetailStep(back ? -1 : 1);
      }
#else
      onFlightDetailStep(1);
#endif
      hardware::buzzerClick();
      return;
    }
#endif
    const int8_t enc = inputConsumeEncoderDelta();
    if (enc != 0) {
      noteSecondaryActivity();
      onFlightDetailStep(enc);
      hardware::buzzerClick();
    }
    return;
  }

  if (g_screen == AppScreen::Settings) {
    if (ui::infoScreenPage() == ui::InfoSettingsPage::Display) {
      if (inputConsumeKnobPress()) {
        noteSecondaryActivity();
        hardware::buzzerClick();
      }
#if !FLIGHTSCNR_HAS_ENCODER
      // Touch only (4C): tap a row to select it; tap the selected row's left/right
      // half to step its value. Facing opens the orientation screen like the dial.
      {
        int16_t tx = 0;
        int16_t ty = 0;
        if (inputConsumeScreenTap(&tx, &ty)) {
          noteSecondaryActivity();
          hardware::buzzerClick();
          ui::fx::touchFeedback(tx, ty);
          const int8_t step = ui::infoScreenTouch(tx, ty);
          if (step != 0 && ui::infoScreenFacingFocused()) {
            openOrientationAdjust(step);
          } else if (step != 0) {
            ui::infoScreenHandleKnob(step);
          } else {
            showSettings();
          }
          return;
        }
      }
#endif
      // Waveshare has no knob button — screen tap advances the focused row.
      if (inputConsumeKnobTap()
#if !FLIGHTSCNR_HAS_KNOB_BUTTON
          || inputConsumeScreenTap(nullptr, nullptr)
#endif
      ) {
        noteSecondaryActivity();
        ui::infoScreenCycleDisplayFocus();
        showSettings();
        return;
      }
    } else if (ui::infoScreenPage() == ui::InfoSettingsPage::Alerts) {
      if (inputConsumeKnobPress()) {
        noteSecondaryActivity();
        hardware::buzzerClick();
      }
#if !FLIGHTSCNR_HAS_ENCODER
      {
        int16_t tx = 0;
        int16_t ty = 0;
        if (inputConsumeScreenTap(&tx, &ty)) {
          noteSecondaryActivity();
          hardware::buzzerClick();
          ui::fx::touchFeedback(tx, ty);
          const int8_t step = ui::infoScreenTouch(tx, ty);
          if (step != 0) {
            ui::infoScreenHandleKnob(step);
          } else {
            showSettings();
          }
          return;
        }
      }
#endif
      if (inputConsumeKnobTap()
#if !FLIGHTSCNR_HAS_KNOB_BUTTON
          || inputConsumeScreenTap(nullptr, nullptr)
#endif
      ) {
        noteSecondaryActivity();
        ui::infoScreenCycleAlertsFocus();
        showSettings();
        return;
      }
    } else if (ui::infoScreenPage() == ui::InfoSettingsPage::Colors) {
      if (inputConsumeKnobPress()) {
        noteSecondaryActivity();
        hardware::buzzerClick();
      }
#if !FLIGHTSCNR_HAS_ENCODER
      {
        int16_t tx = 0;
        int16_t ty = 0;
        if (inputConsumeScreenTap(&tx, &ty)) {
          noteSecondaryActivity();
          hardware::buzzerClick();
          ui::fx::touchFeedback(tx, ty);
          const int8_t step = ui::infoScreenTouch(tx, ty);
          if (step != 0) {
            ui::infoScreenHandleKnob(step);
          } else {
            showSettings();
          }
          return;
        }
      }
#endif
      if (inputConsumeKnobTap()
#if !FLIGHTSCNR_HAS_KNOB_BUTTON
          || inputConsumeScreenTap(nullptr, nullptr)
#endif
      ) {
        noteSecondaryActivity();
        ui::infoScreenCycleColorsFocus();
        showSettings();
        return;
      }
    }
#if FLIGHTSCNR_HAS_KNOB_BUTTON
    // Discard stray taps on settings pages that do not use them.
#else
    else {
      // Page 1: the "Reset Wi-Fi" row (tap, then tap again to confirm) stands in
      // for the knob-hold reset these boards can't do.
      int16_t tx = 0;
      int16_t ty = 0;
      if (inputConsumeScreenTap(&tx, &ty)) {
        noteSecondaryActivity();
        const ui::MainPageTap tap = ui::infoScreenMainTap(tx, ty);
        if (tap != ui::MainPageTap::None) {
          ui::fx::touchFeedback(tx, ty);
        }
        if (tap == ui::MainPageTap::ResetConfirmed) {
          hardware::buzzerClick();
          Serial.println("[wifi] reset confirmed on settings page 1");
          wifiResetCredentialsAndReboot();
          showSettings();  // Only reached in the simulator (reset is a no-op there).
          return;
        }
        if (tap != ui::MainPageTap::None) {
          hardware::buzzerClick();
          showSettings();
        }
        return;
      }
      if (ui::infoScreenWifiResetTimedOut()) {
        showSettings();
      }
    }
#endif
    const int8_t enc = inputConsumeEncoderDelta();
    if (enc != 0) {
      noteSecondaryActivity();
      if (ui::infoScreenFacingFocused()) {
        openOrientationAdjust(enc);
        hardware::buzzerClick();
        return;
      }
      ui::infoScreenHandleKnob(enc);
      hardware::buzzerClick();
    }
    return;
  }

  if (g_screen == AppScreen::Orientation) {
#if !FLIGHTSCNR_HAS_ENCODER
    // Touch only (4C): left third rotates one step back, right third one step
    // forward, middle saves (same as the dial + press on knob boards).
    {
      int16_t tx = 0;
      int16_t ty = 0;
      if (inputConsumeScreenTap(&tx, &ty)) {
        noteSecondaryActivity();
        hardware::buzzerClick();
        ui::fx::touchFeedback(tx, ty);
        if (tx < config::kDisplayWidth / 3) {
          ui::radar::facingStep(-1);
          showOrientationPreview();
        } else if (tx >= (config::kDisplayWidth * 2) / 3) {
          ui::radar::facingStep(1);
          showOrientationPreview();
        } else {
          saveOrientationAdjust();
        }
        return;
      }
    }
#endif
    if (inputConsumeScreenTap(nullptr, nullptr)) {
      noteSecondaryActivity();
      hardware::buzzerClick();
      saveOrientationAdjust();
      return;
    }
    if (inputConsumeKnobTap()) {
      noteSecondaryActivity();
      hardware::buzzerClick();
      saveOrientationAdjust();
      return;
    }
    const int8_t enc = inputConsumeEncoderDelta();
    if (enc != 0) {
      noteSecondaryActivity();
      ui::radar::facingStep(enc);
      showOrientationPreview();
      hardware::buzzerClick();
    }
    return;
  }

  if (g_screen == AppScreen::Disclaimer) {
    int16_t tx = 0;
    int16_t ty = 0;
    if (inputConsumeScreenTap(&tx, &ty)) {
      if (ui::disclaimerScreenHitRemember(tx, ty)) {
        ui::fx::touchFeedback(tx, ty);
        ui::disclaimerScreenToggleRemember();
        if (!ui::disclaimerScreenRememberChecked()) {
          // Unchecking cancels auto-continue and clears any stored acceptance.
          if (services::disclaimer::isRemembered()) {
            services::disclaimer::clear();
          }
          g_disclaimer_auto_until_ms = 0;
          g_disclaimer_last_countdown_sec = -1;
          Serial.println("[disclaimer] remember cleared — waiting for Accept");
        } else {
          Serial.println("[disclaimer] remember checked (touch)");
        }
        hardware::buzzerClick();
        showDisclaimer();
        return;
      }
      if (ui::disclaimerScreenHitAccept(tx, ty)) {
        ui::fx::touchFeedback(tx, ty);
        Serial.printf("[disclaimer] tap Accept @ %d,%d\n", tx, ty);
        acceptDisclaimerAndContinue();
        return;
      }
      Serial.printf("[disclaimer] tap @ %d,%d ignored (outside controls)\n", tx, ty);
      return;
    }
    // Knob/encoder must never accept or toggle remember — accidental nudge risk.
    (void)inputConsumeKnobPress();
    (void)inputConsumeKnobTap();
    (void)inputConsumeEncoderDelta();
    return;
  }

  if (g_screen == AppScreen::ClockSettings) {
    if (inputConsumeKnobPress()) {
      noteSecondaryActivity();
      hardware::buzzerClick();
    }
#if !FLIGHTSCNR_HAS_ENCODER
    {
      int16_t tx = 0;
      int16_t ty = 0;
      if (inputConsumeScreenTap(&tx, &ty)) {
        noteSecondaryActivity();
        hardware::buzzerClick();
        ui::fx::touchFeedback(tx, ty);
        const int8_t step = ui::clockSettingsTouch(tx, ty);
        if (step != 0) {
          ui::clockSettingsHandleKnob(step);
        } else {
          showClockSettings();
        }
        return;
      }
    }
#endif
    if (inputConsumeKnobTap()
#if !FLIGHTSCNR_HAS_KNOB_BUTTON
        || inputConsumeScreenTap(nullptr, nullptr)
#endif
    ) {
      noteSecondaryActivity();
      ui::clockSettingsCycleFocus();
      showClockSettings();
      return;
    }
    const int8_t enc = inputConsumeEncoderDelta();
    if (enc != 0) {
      noteSecondaryActivity();
      ui::clockSettingsHandleKnob(enc);
      hardware::buzzerClick();
    }
    return;
  }
}

void tickRadarAnimation() {
  if (g_radar_full_draw_pending) {
    if (config::kOvernightPerfLog || config::kRadarSweepTraceDebug || config::kRadarResumeDebug) {
      static unsigned long s_last_skip_log_ms = 0;
      const unsigned long now = millis();
      const unsigned long log_ivl =
          config::kRadarResumeDebug ? 2000UL
                                    : (config::kOvernightPerfLog ? 30000UL : 2000UL);
      if (now - s_last_skip_log_ms >= log_ivl) {
        if (config::kRadarResumeDebug) {
          logRadarDebugState("sweep_skip");
        } else {
          Serial.printf("[perf] sweep_skip full_draw_pending https=%d heap=%u\n",
                        services::https::busy() ? 1 : 0, ESP.getFreeHeap());
        }
        s_last_skip_log_ms = now;
      }
    }
    return;
  }
  if (g_screen != AppScreen::Radar || !g_radar_visible) {
    if (config::kRadarResumeDebug && g_screen == AppScreen::Radar) {
      static unsigned long s_last_vis_skip_ms = 0;
      const unsigned long now = millis();
      if (now - s_last_vis_skip_ms >= 3000UL) {
        logRadarDebugState("sweep_skip_vis");
        s_last_vis_skip_ms = now;
      }
    }
    return;
  }

  const unsigned long now = millis();
  if (now - g_last_radar_frame_ms < ui::radar::kSweepFrameMs) {
    return;
  }

  if (config::kOvernightPerfLog && config::kDiagSweepGapFrameMult > 0 &&
      g_last_sweep_done_ms != 0) {
    const unsigned long gap = now - g_last_sweep_done_ms;
    const unsigned long threshold =
        ui::radar::kSweepFrameMs * static_cast<unsigned long>(config::kDiagSweepGapFrameMult);
    if (gap > threshold) {
      Serial.printf("[perf] sweep_gap %lums https=%d fetch_busy=%d fetch_ready=%d full_draw=%d\n",
                    gap, services::https::busy() ? 1 : 0,
                    services::adsb::fetchInProgress() ? 1 : 0,
                    services::adsb::fetchReady() ? 1 : 0, g_radar_full_draw_pending ? 1 : 0);
    }
  } else if (config::kRadarSweepTraceDebug && g_last_sweep_done_ms != 0) {
    const unsigned long gap = now - g_last_sweep_done_ms;
    if (gap > ui::radar::kSweepFrameMs * 2) {
      Serial.printf("[sweep] gap %lums https=%d fetch_busy=%d fetch_ready=%d\n", gap,
                    services::https::busy() ? 1 : 0, services::adsb::fetchInProgress() ? 1 : 0,
                    services::adsb::fetchReady() ? 1 : 0);
    }
  }

  if (heapBlocksPanel()) {  // never on the 4C (see heapBlocksPanel)
    static unsigned long s_last_spi_defer_ms = 0;
    if (now - s_last_spi_defer_ms >= 2000UL) {
      logRadarDebugState("defer_spi_heap");
      s_last_spi_defer_ms = now;
    }
    return;
  }

  g_last_radar_frame_ms = now;
  PanelSession panel(tft);
  ui::radarDisplayRefreshSweep();
  g_last_sweep_done_ms = millis();
  g_diag_sweep_frames++;
}

void tickRadarSweepHeartbeat() {
  if (!config::kRadarResumeDebug || g_screen != AppScreen::Radar || !g_radar_visible ||
      g_radar_full_draw_pending) {
    return;
  }
  static unsigned long s_last_hb_ms = 0;
  const unsigned long now = millis();
  if (now - s_last_hb_ms < 5000UL) {
    return;
  }
  logRadarDebugState("sweep_ok");
  s_last_hb_ms = now;
}

void tickRadarStallWatchdog() {
  if (!config::kRadarResumeDebug || g_screen != AppScreen::Radar || !g_radar_visible) {
    return;
  }
  static unsigned long s_last_stall_log_ms = 0;
  const unsigned long now = millis();
  if (now - s_last_stall_log_ms < 5000UL) {
    return;
  }

  const unsigned long sweep_age_ms =
      g_last_sweep_done_ms != 0 ? now - g_last_sweep_done_ms : 999999UL;
  const uint32_t adsb_age_ms = services::adsb::lastFetchOkAgeMs();
  const bool full_draw_stall =
      g_radar_full_draw_pending && g_radar_full_draw_pending_since_ms != 0 &&
      now - g_radar_full_draw_pending_since_ms >= 5000UL;
  const bool sweep_stall = !g_radar_full_draw_pending && sweep_age_ms >= 3000UL;
  const bool adsb_stall = adsb_age_ms != UINT32_MAX && adsb_age_ms >= 15000UL &&
                          !services::adsb::fetchInProgress() && !services::adsb::fetchReady();

  if (!full_draw_stall && !sweep_stall && !adsb_stall) {
    return;
  }

  if (full_draw_stall && sweep_stall && adsb_stall) {
    logRadarDebugState("stall_frozen");
  } else if (full_draw_stall) {
    logRadarDebugState("stall_full_draw");
  } else if (sweep_stall && adsb_stall) {
    logRadarDebugState("stall_frozen");
  } else if (sweep_stall) {
    logRadarDebugState("stall_no_sweep");
  } else if (adsb_stall) {
    logRadarDebugState("stall_no_adsb");
  }

  s_last_stall_log_ms = now;
}

bool canRecycleWifiForTlsMemory(unsigned long now) {
  return WiFi.status() == WL_CONNECTED && !services::adsb::fetchInProgress() &&
         !services::https::busy() &&
         now - g_last_adsb_ssl_recover_ms >= config::kTlsMemoryRecoverCooldownMs;
}

bool canRecycleWifiForTls(unsigned long now) {
  return WiFi.status() == WL_CONNECTED && !services::adsb::fetchInProgress() &&
         !services::https::busy() &&
         now - g_last_adsb_ssl_recover_ms >= config::kTlsRecoverCooldownMs;
}

void recycleWifiForTls(unsigned long now, const char* reason) {
  releaseHttpsPressureMemory();
  services::route::resetTlsHardFail();
  g_last_adsb_fetch_ms = 0;
  g_last_adsb_ssl_recover_ms = now;
  g_last_tls_proactive_refresh_ms = now;
  services::adsb::fetchResetFailStreak();
  Serial.printf("[adsb] %s — recycling WiFi\n", reason);
  wifiSoftRecycle();
}

void tryTlsWifiRefresh(unsigned long now) {
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  // P4: recycle Wi-Fi only when internal DMA-capable RAM is really short. HTTP status
  // codes, parse errors, DNS failures and one host's connect failures never recycle:
  // tearing the link down cannot fix them, and the 15 s / 90 s recycles turned every
  // internet or adsb.fi outage into a Wi-Fi storm. The S3-era 4 h proactive refresh
  // is off here too. A dead C6 link is caught by the no-data escalation instead.
  if (services::route::tlsRecoverRequested()) {
    const bool dma_low = services::https::tlsDmaRamLow();
    if (!dma_low) {
      services::route::consumeTlsRecoverRequest();
      static unsigned long s_last_log_ms = 0;
      if (s_last_log_ms == 0 || now - s_last_log_ms >= 60000UL) {
        s_last_log_ms = now != 0 ? now : 1;
        Serial.printf("[adsb] TLS failure noted; DMA RAM ok (largest %u B) - no Wi-Fi recycle\n",
                      static_cast<unsigned>(services::https::dmaLargestFreeBlock()));
      }
    } else if (canRecycleWifiForTlsMemory(now)) {
      services::route::consumeTlsRecoverRequest();
      recycleWifiForTls(now, "TLS memory pressure (DMA RAM low)");
      return;
    }
  }
  if (!canRecycleWifiForTls(now)) {
    return;
  }
  if (services::adsb::fetchFailStreak() >= config::kTlsRecoverFailStreak &&
      services::adsb::lastFetchOkAgeMs() > config::kTlsRecoverStaleMs &&
      services::https::tlsDmaRamLow()) {
    recycleWifiForTls(now, "repeated TLS failures with DMA RAM low");
  }
#else
  if (services::route::tlsRecoverRequested() && canRecycleWifiForTlsMemory(now)) {
    services::route::consumeTlsRecoverRequest();
    recycleWifiForTls(now, "TLS memory pressure");
    return;
  }
  if (!canRecycleWifiForTls(now)) {
    return;
  }

  if (config::kTlsProactiveRefreshMs > 0 &&
      now - g_last_tls_proactive_refresh_ms >= config::kTlsProactiveRefreshMs) {
    recycleWifiForTls(now, "proactive TLS refresh");
    return;
  }

  if (services::adsb::fetchFailStreak() >= config::kTlsRecoverFailStreak &&
      services::adsb::lastFetchOkAgeMs() > config::kTlsRecoverStaleMs) {
    recycleWifiForTls(now, "repeated TLS failures");
  }
#endif
}

/** Last-resort restarts, checked every loop pass (cheap; acts at most once a
 *  minute). Wi-Fi up but no adsb.fi data for 20 min while the radar wants it: only a
 *  full P4 reset re-initializes the C6. Wi-Fi down: the reconnect rounds open the
 *  setup portal at 30 min (wifi_setup.cpp; the portal has its own escalation), so
 *  the Wi-Fi-down restart here is only a backstop at 60 min in case it never did. */
unsigned long s_esc_no_data_since_ms = 0;
unsigned long s_esc_force_poll_ms = 0;

/** Night mode returns from loop() before the reconnect and the escalation checks run,
 *  so their timers would read the whole night as an outage at wake and restart the
 *  device before it even tried to reconnect or fetch. Restart them on wake. */
void restartOutageTimersAfterNight() {
  s_esc_no_data_since_ms = 0;
  s_esc_force_poll_ms = 0;
  if (g_wifi_down_since != 0) {
    g_wifi_down_since = millis() != 0 ? millis() : 1;
  }
  g_last_reconnect_ms = 0;  // first reconnect round right after the grace period
  wifiRestartOutageClock();
}

void tickNetworkEscalation(unsigned long now) {
  static unsigned long s_last_try_ms = 0;
  const bool wifi_up = WiFi.status() == WL_CONNECTED;

  if (!wifi_up || !adsbFetchScreenActive() ||
      services::adsb::lastFetchOkAgeMs() < 60000UL) {
    s_esc_no_data_since_ms = 0;
    s_esc_force_poll_ms = 0;
  } else if (s_esc_no_data_since_ms == 0) {
    s_esc_no_data_since_ms = now != 0 ? now : 1;
  }

  const char* why = nullptr;
  if (!wifi_up && g_wifi_down_since != 0 &&
      now - g_wifi_down_since >= config::kEscalateWifiDownMs + config::kWifiPortalAfterDownMs) {
    why = "Wi-Fi down for 60 min";
  } else if (s_esc_no_data_since_ms != 0 &&
             now - s_esc_no_data_since_ms >= config::kEscalateNoAdsbMs) {
    // Failing polls back off to 5 min, so the internet may have come back since the
    // last one: restart only on a poll that failed within the last minute. Otherwise
    // ask for one poll now; if it cannot even run within 2 min (worker stuck, heap
    // gate), restart anyway.
    if (services::adsb::lastFetchFailAgeMs() <= 60000UL) {
      s_esc_force_poll_ms = 0;
      why = "Wi-Fi up but no adsb.fi data for 20 min";
    } else if (s_esc_force_poll_ms == 0) {
      s_esc_force_poll_ms = now != 0 ? now : 1;
      g_last_adsb_fetch_ms = 0;  // poll on the next radar pass
      Serial.println("[net] no adsb.fi data for 20 min - one more poll before a restart");
    } else if (now - s_esc_force_poll_ms >= 120000UL) {
      s_esc_force_poll_ms = 0;
      why = "Wi-Fi up but no adsb.fi data for 20 min (poll could not run)";
    }
  }
  if (why == nullptr || (s_last_try_ms != 0 && now - s_last_try_ms < 60000UL)) {
    return;
  }
  s_last_try_ms = now != 0 ? now : 1;
  wifiEscalationRestart(why);
}

/** Bring the settings web server back after a short link blip: it is stopped while
 *  the link is down, and only a full reconnect used to restart it, so a blip the
 *  driver healed by itself left the phone settings page dead until a reboot. */
void tickSettingsWebKeepAlive(unsigned long now) {
  static unsigned long s_last_check_ms = 0;
  if (now - s_last_check_ms < config::kWebServerRestartCheckMs) {
    return;
  }
  s_last_check_ms = now;
  if (!settingsWebActive()) {
    Serial.println("[wifi] link up but settings web server stopped - restarting it");
    settingsWebStart();
  }
}

unsigned long adsbFetchPollIntervalMs(bool on_detail) {
  // Back off while adsb.fi keeps failing (outage, blocked, rate limit): 15 s, then
  // 60 s, then 5 min. The "Flight data offline" badge shows meanwhile; the first good
  // poll resets the streak.
  const uint32_t fails = services::adsb::feedFailStreak();
  if (fails >= config::kAdsbBackoffFails3) {
    return config::kAdsbBackoff3Ms;
  }
  if (fails >= config::kAdsbBackoffFails2) {
    return config::kAdsbBackoff2Ms;
  }
  if (fails >= config::kAdsbBackoffFails1 ||
      services::adsb::fetchFailStreak() >= config::kAdsbBackoffFails1) {
    return config::kAdsbBackoff1Ms;
  }
  if (on_detail) {
    return config::kAdsbFetchPollIntervalDetailMs;
  }
  return config::kTrafficPollIntervalMs;
}

void tickAdsbFetch() {
  const unsigned long now = millis();
  services::adsb::fetchWatchdog(now);

  const bool on_radar = g_screen == AppScreen::Radar && g_radar_visible;
  const bool on_detail = g_screen == AppScreen::FlightDetail;
  const bool prefetch = bootDetailsActive();
  if (!adsbFetchScreenActive()) {
    if (config::kRadarResumeDebug && g_screen == AppScreen::Radar) {
      static unsigned long s_last_inactive_ms = 0;
      if (now - s_last_inactive_ms >= 3000UL) {
        logRadarDebugState("fetch_inactive");
        s_last_inactive_ms = now;
      }
    }
    return;
  }

  if (on_detail) {
    services::route::tickDetailSpriteRelease();
  }

  if (services::adsb::fetchReady()) {
    // Route cache on ADS-B poll only while flight detail is open (radar tags
    // do not use route fields; skipping enrich avoids LittleFS work on the loop).
    const bool enrich_routes = g_screen == AppScreen::FlightDetail;
    const unsigned long process_start = millis();
    services::adsb::fetchProcessReady(enrich_routes);
    services::alert::checkNewAircraft(services::adsb::aircraftList(),
                                      services::adsb::aircraftCount());
    const unsigned long process_ms = millis() - process_start;
    if (process_ms > g_diag_adsb_process_max_ms) {
      g_diag_adsb_process_max_ms = process_ms;
    }
    if (config::kOvernightPerfLog && process_ms >= 10) {
      Serial.printf("[perf] adsb_process ms=%lu ac=%u ac_in=%u enrich=%d heap=%u\n", process_ms,
                    static_cast<unsigned>(services::adsb::aircraftCount()),
                    static_cast<unsigned>(ui::radarDisplayInRangeAircraftCount()),
                    enrich_routes ? 1 : 0, ESP.getFreeHeap());
    } else if (on_radar && config::kRadarSweepTraceDebug && process_ms >= 5) {
      Serial.printf("[sweep] fetch_ready process_ms=%lu ac=%u\n", process_ms,
                    static_cast<unsigned>(services::adsb::aircraftCount()));
    } else if (on_radar && config::kRadarResumeDebug) {
      const services::adsb::FetchStats& fs = services::adsb::lastFetchStats();
      Serial.printf("[fetch] done ac=%u ac_in=%u full_draw=%d proc_ms=%lu feed=%u raw=%u "
                    "alt_skip=%u center=%.5f,%.5f km=%.1f\n",
                    static_cast<unsigned>(services::adsb::aircraftCount()),
                    static_cast<unsigned>(ui::radarDisplayInRangeAircraftCount()),
                    g_radar_full_draw_pending ? 1 : 0, process_ms,
                    static_cast<unsigned>(fs.feed_total), static_cast<unsigned>(fs.feed_raw),
                    static_cast<unsigned>(fs.skipped_alt), fs.center_lat, fs.center_lon,
                    fs.radius_km);
    }
    if (g_radar_full_draw_pending && g_screen == AppScreen::Radar && g_radar_visible) {
      completeDeferredRadarDraw();
      if (config::kRadarResumeDebug && g_radar_full_draw_pending) {
        static unsigned long s_last_ac_skip_log_ms = 0;
        const unsigned long ac_now = millis();
        if (ac_now - s_last_ac_skip_log_ms >= 2000UL) {
          logRadarDebugState("ac_refresh_skip");
          s_last_ac_skip_log_ms = ac_now;
        }
      }
    } else if (on_radar) {
      ui::radarDisplayRefreshAircraft();
      if (config::kRadarSweepTraceDebug) {
        Serial.println("[sweep] aircraft_refresh noted");
      }
    } else if (on_detail) {
      if (!detailDrawBlocked() && !heapBlocksPanel()) {
        PanelSession panel(tft);
        ui::flightDetailRefresh();
      }
    }
  }

  completeDeferredRadarDraw();

  if (g_flight_detail_draw_pending && on_detail && !detailDrawBlocked()) {
    showFlightDetail();
  }

  tryTlsWifiRefresh(now);

  if (now - g_last_adsb_fetch_ms < adsbFetchPollIntervalMs(on_detail)) {
    return;
  }
  if (services::adsb::rateLimitBackoffActive(now)) {
    logFetchDefer("adsb.fi rate limited");
    return;
  }
  if (services::adsb::fetchInProgress()) {
    return;
  }
  if (services::https::busy()) {
    logFetchDefer("https busy");
    return;
  }
  if (on_detail && services::route::detailAdsbFetchPaused()) {
    logFetchDefer("detail route active");
    return;
  }
  if (!adsbDnsReady(now)) {
    logFetchDefer("DNS not ready");
    return;
  }
  // Recovery ladder. On the 4C it judges DMA-capable internal RAM (ladderHeap*), the
  // RAM the Wi-Fi link and TLS actually need; elsewhere the classic getFreeHeap gate.
  if (!ladderHeapReadyForAdsb()) {
    if (on_detail) {
      ui::flightDetailReleaseSprite();
    }
    static unsigned long s_last_heap_recover_ms = 0;
    static uint8_t s_heap_recover_attempts = 0;
    static uint8_t s_stuck_recycles = 0;
    if ((on_radar || prefetch || on_detail) && now - s_last_heap_recover_ms >= 5000UL) {
      s_last_heap_recover_ms = now;
      releaseHttpsPressureMemory();
      ++s_heap_recover_attempts;

      // Prefer reclaiming the route_detail stack over WiFi recycle.
      if (!on_detail) {
        const uint32_t free_before = ladderFreeHeap();
        const uint32_t blk_before = ladderMaxBlock();
        releaseDetailWorkerForHeap();
#if !defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
        services::https::drainTlsHeapAfterSession(400);  // 4C: never sleep on the loop
#endif
        if (config::kSerialTraceDebug || config::kRadarResumeDebug) {
          Serial.printf("[fetch] route_worker_release free=%u->%u max_blk=%u->%u\n", free_before,
                        ladderFreeHeap(), blk_before, ladderMaxBlock());
        }
        if (ladderHeapReadyForAdsb()) {
          s_heap_recover_attempts = 0;
          s_stuck_recycles = 0;
        }
      }

#if !defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
      // 4C: the radar sprites live in PSRAM (see recoverRadarHeapPressure), so dropping
      // them frees no internal DMA RAM and only forced full rebuilds every 5 s.
      if (!ladderHeapReadyForAdsb() && s_heap_recover_attempts >= 3 &&
          (on_radar || on_detail)) {
        ui::radarDisplayReleasePressureSprites();
        Serial.printf("[fetch] sprite_release free=%u max_blk=%u\n", ladderFreeHeap(),
                      ladderMaxBlock());
      }
#endif
      if (!ladderHeapReadyForAdsb() && s_heap_recover_attempts >= 5 &&
          canRecycleWifiForTlsMemory(now)) {
        // Last resort: recycling WiFi can only reclaim TLS/TCP memory. If the
        // fragmentation is held by something else (e.g. a stray long-lived
        // allocation splitting the heap), repeated recycles change nothing and
        // the device sits frozen forever — reboot instead; recovery takes ~15s.
        if (s_stuck_recycles < 255) {
          ++s_stuck_recycles;
        }
        if (s_stuck_recycles >= 3) {
          Serial.printf(
              "[fetch] heap unrecoverable after %u recycles free=%u max_blk=%u — restart\n",
              s_stuck_recycles, ladderFreeHeap(), ladderMaxBlock());
          fs_util::logInternalHeap("restart");
          // Same once-per-hour limit as the other escalation restarts; while held,
          // keep recycling Wi-Fi below.
          wifiEscalationRestart("heap unrecoverable after 3 Wi-Fi recycles");
        }
        recycleWifiForTls(now, "heap stuck — WiFi recycle");
        s_heap_recover_attempts = 0;
        s_last_heap_recover_ms = now;
        return;
      }
      if (config::kSerialTraceDebug || config::kRadarResumeDebug) {
        Serial.printf("[fetch] heap recover free=%u max_blk=%u\n", ladderFreeHeap(),
                      ladderMaxBlock());
      }
    }
    if (!ladderHeapReadyForAdsb()) {
      logFetchDefer("heap low");
      return;
    }
    s_heap_recover_attempts = 0;
    s_stuck_recycles = 0;
  }

  const float fetch_km = ui::radar::adsbQueryRadiusKm();
  if (services::adsb::fetchRequest(services::map_center::latitude(),
                                   services::map_center::longitude(), fetch_km)) {
    g_last_adsb_fetch_ms = now;
    if (config::kSerialTraceDebug || config::kRadarResumeDebug) {
      const char* where = prefetch ? "prefetch" : (on_detail ? "detail" : "radar");
      Serial.printf("[fetch] queued screen=%s km=%.1f full_draw=%d heap=%u\n", where, fetch_km,
                    g_radar_full_draw_pending ? 1 : 0, ESP.getFreeHeap());
    }
  }
}

/** Boot weather check, once the radar has drawn its first frame and the first adsb.fi
 *  poll has come back (or 90 s after it was scheduled, whatever screen is up). It runs
 *  on the shared HTTPS worker ahead of ADS-B polls, so queueing it at the first radar
 *  frame made the first planes wait behind Tomorrow.io + Open-Meteo. */
void tickWeatherBootCheck() {
  static unsigned long s_scheduled_ms = 0;
  if (!g_weather_boot_check_pending) {
    return;
  }
  const unsigned long now = millis();
  if (s_scheduled_ms == 0) {
    s_scheduled_ms = now != 0 ? now : 1;
  }
  const bool radar_drawn = g_screen == AppScreen::Radar && g_radar_visible &&
                           g_last_sweep_done_ms != 0;
  const bool first_planes_in = services::adsb::lastFetchOkAgeMs() != UINT32_MAX;
  if (!(radar_drawn && first_planes_in) && now - s_scheduled_ms < 90000UL) {
    return;
  }
  if (WiFi.status() != WL_CONNECTED) {
    return;
  }
  // Queued on the HTTPS worker so the loop (and touch) never waits on TLS. If the
  // worker is busy, try again on a later pass.
  if (services::weather::queueBootCheck()) {
    g_weather_boot_check_pending = false;
  }
}

}  // namespace

/** Start everything that needs the network. Runs once: at boot, or on the first
 *  successful reconnect if Wi-Fi was not available at boot. */
static void startOnlineServices() {
  if (g_online_services_started) {
    return;
  }
  g_online_services_started = true;
  services::clock::startNtp();
  services::tzlookup::init();
  services::tzlookup::requestForMapCenter();
  services::route::init();
  services::basemap::init();
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  services::rain::init();
#endif
  services::adsb::fetchInit();
  // One weather check after the first radar frame, queued on the HTTPS worker
  // (see tickWeatherBootCheck), so it never holds back the disclaimer or the loop.
  g_weather_boot_check_pending = true;
  settingsSetSavedCallback(applySettingsLive);
  g_last_adsb_fetch_ms = 0;
  g_last_tls_proactive_refresh_ms = millis();
  beginDisclaimerScreen();
  logDiagLine("boot");
}

/** Pick the radar's link badge: "No Wi-Fi" once the link has been down a few
 *  seconds, "Flight data offline" while adsb.fi polls keep failing, else none. */
static void tickLinkStatus() {
  ui::RadarLinkStatus status = ui::RadarLinkStatus::Ok;
  if (WiFi.status() != WL_CONNECTED) {
    const bool past_grace = g_wifi_down_since != 0 &&
                            millis() - g_wifi_down_since >= config::kNoWifiBadgeAfterMs;
    // Within the grace period keep whatever was showing (avoids a flash on blips).
    status = past_grace ? ui::RadarLinkStatus::NoWifi : ui::radarDisplayLinkStatus();
  } else if (services::adsb::feedLooksDown() ||
             (g_adsb_dns_fail_since_ms != 0 &&
              millis() - g_adsb_dns_fail_since_ms >= config::kFeedDownDnsFailMs)) {
    status = ui::RadarLinkStatus::FeedDown;
  }
  if (status != ui::radarDisplayLinkStatus()) {
    Serial.printf("[link] radar badge: %s\n",
                  status == ui::RadarLinkStatus::NoWifi     ? "no Wi-Fi"
                  : status == ui::RadarLinkStatus::FeedDown ? "flight data offline"
                                                            : "cleared");
    ui::radarDisplaySetLinkStatus(status);
  }
}

/** Outage ("No Wi-Fi" / "Flight data offline" up): the last planes glide on for a
 *  few seconds (ui/plane_motion) and then hold. Once the newest good data is
 *  kOutageClearAircraftMs old, fade them off the scope rather than leave them frozen
 *  where they were; the pill says why it is empty, and the next good poll brings
 *  the traffic back. Not while flight detail is open (it would turn into "No
 *  aircraft" under the reader); that page times out to the radar, which clears then. */
static void tickOutageAircraft() {
#if !defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  // 4C only (it has the status pill and gliding planes); other boards keep the
  // last planes on screen during an outage, as before.
  return;
#endif
  if (ui::radarDisplayLinkStatus() == ui::RadarLinkStatus::Ok ||
      services::adsb::aircraftCount() == 0 || g_screen == AppScreen::FlightDetail) {
    return;
  }
  const uint32_t age_ms = services::adsb::lastFetchOkAgeMs();
  if (age_ms == UINT32_MAX || age_ms < config::kOutageClearAircraftMs) {
    return;
  }
  Serial.printf("[link] outage: data %lus old, clearing %u stale aircraft\n",
                static_cast<unsigned long>(age_ms / 1000UL),
                static_cast<unsigned>(services::adsb::aircraftCount()));
  services::adsb::clearAircraft();
  if (g_screen == AppScreen::Radar && g_radar_visible && !g_radar_full_draw_pending) {
    if (ui::look::enabled(ui::look::Feature::PlaneFades)) {
      // Each plane fades out by itself (radar ghosts on the glide frames).
      ui::radarDisplayRefreshAircraft();
    } else {
      const ui::fx::ScreenChange fx_change(ui::fx::Transition::Crossfade);
      ui::radarDisplayRefreshAircraft();
    }
  } else {
    ui::radarDisplayInvalidateAircraft();
  }
}

void setup() {
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C) && !defined(FLIGHTSCNR_SIM)
  // Must precede begin(). With the zero timeout below, a line that does not fit in
  // the ring is cut off; the default 256 B truncated the ~800 B [diag] lines even
  // with a serial monitor reading.
  Serial.setTxBufferSize(8192);
#endif
  Serial.begin(115200);
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C) && !defined(FLIGHTSCNR_SIM)
  // Serial is the P4's USB Serial/JTAG port. When a computer is attached but no
  // program reads it, the core waits up to 20 x tx_timeout (100 ms) per write before
  // giving up, so every log line could stall the UI for ~2 s: the device crawled
  // whenever it sat on a PC's USB port without a serial monitor open. Drop log lines
  // instead of waiting. (On a phone charger there is no USB host, so it never waited.)
  Serial.setTxTimeoutMs(0);
#endif
  delay(500);
  Serial.println();
  Serial.printf("[diag] boot reset=%s fw=%s overnight=%d radar_resume_dbg=%d diag_ivl=%lus slow>%lums\n",
                resetReasonName(), config::kFirmwareVersion, config::kOvernightPerfLog ? 1 : 0,
                config::kRadarResumeDebug ? 1 : 0, config::kDiagLogIntervalMs / 1000UL,
                config::kDiagSlowLoopMs);
  Serial.printf("FlightScnr (%s)\n", kFlightScnrBoardMarker + 8);

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C) && !defined(FLIGHTSCNR_SIM)
  // Send ordinary heap allocations of 256 bytes or more to PSRAM first (the core's
  // default is 4096). Internal RAM is scarce on the P4 and the Wi-Fi link
  // (ESP-Hosted), lwIP's timers and mbedTLS must have it; network packet buffers,
  // strings and JSON do not. Code that needs internal or DMA RAM asks for it by
  // capability and is not affected.
  heap_caps_malloc_extmem_enable(256);
#endif
  fs_util::logInternalHeap("boot");

  // The ADS-B fetch worker is pinned to core 0 so its CPU-bound mbedTLS handshake
  // never stalls the render loop on core 1. That heavy crypto, together with the
  // WiFi/lwIP tasks, can starve core 0's idle task past the 5s task-watchdog window
  // and reboot the device. We intentionally run heavy work there, so unsubscribe
  // core 0's idle task from the watchdog.
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C) && !defined(FLIGHTSCNR_SIM)
  // IDF 5.x (P4): disableCore0WDT() deletes the idle task but leaves IDF's idle
  // hook registered, which then logs "esp_task_wdt_reset: task not found" every
  // few ms (seen on the first hardware boot). Reconfiguring with no idle cores
  // removes the hook too. After this no task is watched until the end of setup(),
  // where util::loopwdt::start() arms the loop watchdog (the Arduino loop task is
  // NOT subscribed by default; nothing else watches loop()).
  {
    const esp_task_wdt_config_t wdt_cfg = {
        .timeout_ms = CONFIG_ESP_TASK_WDT_TIMEOUT_S * 1000U,
        .idle_core_mask = 0,
        .trigger_panic = true,
    };
    esp_task_wdt_reconfigure(&wdt_cfg);
  }
#else
  disableCore0WDT();
#endif

  hardware::panelBootResolve();
  displayInit();
  inputInit();
  hardware::buzzerInit();
  hardware::buzzerBootLoad();
  services::map_center::bootLoad();
  ui::radar::scaleBootLoad();
  ui::radar::accentBootLoad();
  ui::displayPrefsBootLoad();
  ui::look::bootLoad();
  services::adsb::trafficFilterBootLoad();
  services::clock::bootLoad();
  services::weather::bootLoad();
  services::tzlookup::bootLoad();
  services::offhours::bootLoad();
  services::alert::bootLoad();
  services::disclaimer::bootLoad();
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  services::sky::bootLoad();
#endif
  services::ota_github::init();

  if (wifiSetupConnect()) {
    // Show where the settings page lives: `.local` names fail on many networks.
    bootScreenShowConnected(WiFi.SSID().c_str(), WiFi.localIP().toString().c_str());
    delay(config::kBootConnectedIpMs);
    startOnlineServices();
  }
  // Otherwise loop() keeps retrying the saved networks and starts the services
  // (and the disclaimer -> radar flow) once one connects.

  // From here on a loop() that stops making progress restarts the device (4C).
  util::loopwdt::start();
}

#if defined(FLIGHTSCNR_SIM)
/** Sim only: FLIGHTSCNR_SIM_LOOP_STALL_MS=<ms> makes every loop pass that much slower,
 *  to test input and timing under a heavy loop (e.g. 300). */
static unsigned long simLoopStallMs() {
  static long s_ms = -1;
  if (s_ms < 0) {
    const char* v = getenv("FLIGHTSCNR_SIM_LOOP_STALL_MS");
    s_ms = v != nullptr ? strtol(v, nullptr, 10) : 0;
    if (s_ms < 0) s_ms = 0;
    if (s_ms > 0) Serial.printf("[sim] loop stall %ld ms per pass\n", s_ms);
  }
  return static_cast<unsigned long>(s_ms);
}
#endif

static void loopBody();

void loop() {
  const unsigned long loop_start = millis();
  g_perf_mark_ms = loop_start;
  util::loopwdt::notePass();
#if defined(FLIGHTSCNR_SIM)
  if (simLoopStallMs() > 0) {
    delay(simLoopStallMs());
  }
#endif
  {
    // Tear-free option (config::kPanelDoubleBuffer): one present per pass. No-op off.
    PanelFrame frame(tft);
    loopBody();
  }
  // Screen effects render their next frame after everything this pass drew; the
  // backlight finishes a deferred sleep. Both return at once when nothing is moving.
  ui::fx::tick();
  displayTick();
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  // Turned panel: show this pass's drawing and effect frame. Free when upright.
  hardware::panelSync();
#endif

  // A new OTA image boots "pending verify" and the bootloader rolls it back on any
  // reset before it is confirmed. Waiting for the first adsb.fi fetch (or 30 min) let
  // an internet outage, a no-data/heap/watchdog restart or a power cut roll back a
  // good update. Two minutes of normal loop() passes (display up, loop running)
  // prove the image works, network or not. No-op for a serial-flashed image.
  static unsigned long s_first_pass_ms = 0;
  static bool s_image_confirmed = false;
  if (!s_image_confirmed) {
    if (s_first_pass_ms == 0) {
      s_first_pass_ms = loop_start != 0 ? loop_start : 1;
    } else if (loop_start - s_first_pass_ms >= config::kOtaConfirmAfterLoopMs) {
      s_image_confirmed = true;
      services::ota_github::confirmRunningImage("2 min of normal running");
    }
  }

  const unsigned long loop_ms = millis() - loop_start;
  if (g_diag_loop_stats_reset_pending) {
    // [diag] printed during this pass: start the next interval clean.
    g_diag_loop_stats_reset_pending = false;
    g_loop_max_ms = 0;
  } else if (loop_ms > g_loop_max_ms) {
    g_loop_max_ms = loop_ms;
  }
  perfLoopPassDone(loop_ms);
}

static void loopBody() {
  const unsigned long loop_start = millis();
  hardware::buzzerPoll();
  tickOffHours();
  perfMark(kPerfOffHours);
  if (g_off_hours_active) {
    inputPoll();
    if (inputConsumeKnobPress() || inputConsumeScreenTap(nullptr, nullptr)
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
        || inputConsumeLongPress(nullptr, nullptr)  // a held finger still wakes it
#endif
    ) {
      const ui::fx::ScreenChange fx_change(ui::fx::Transition::Crossfade);
      g_off_hours_active = false;
      if (services::offhours::mode() == services::offhours::Mode::DisplayOff) {
        displayWake();
      }
      hardware::displayBrightnessRestore();
      g_off_hours_wake_override_until_ms = millis() + 5UL * 60UL * 1000UL;
      // The waking tap is used up; taps, swipes and pinches made in the dark (or while
      // the panel relights) must not open flight detail or the clock a moment later.
      inputDiscardPendingInteractions();
      g_screen = AppScreen::Radar;
      showRadar();
      Serial.println("[offhours] manual wake (knob press, 5 min override)");
    } else {
      if (services::offhours::mode() == services::offhours::Mode::Dim) {
        tickClockDisplay();
      }
      // Only a tap wakes it; drop swipes and pinches so none is replayed after a wake.
      (void)inputConsumeSwipe();
      (void)inputConsumePinchStep();
      settingsWebPoll();
      tickDiagLog();
      g_outage_timers_paused = true;
      // Same 1 ms yield as the end of a day pass: without it the night loop spun
      // flat out all night (millions of passes a minute in the simulator).
      delay(1);
      return;
    }
  }
  if (g_outage_timers_paused) {
    // First full pass after night mode (scheduled end or a tap).
    g_outage_timers_paused = false;
    restartOutageTimersAfterNight();
  }
  tickBootDetailsSplash();
  tickDisclaimerCountdown();
  handleInput();
  perfMark(kPerfInput);
  if (bootScreenWifiResetCountdownActive()) {
    settingsWebPoll();
    tickDiagLog();
    return;
  }
  tickSecondaryScreenTimeout();
  tickAutoIdleClock();
  tickClockDisplay();
  tickWeather();
  tickWeatherBootCheck();
  perfMark(kPerfScreens);
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  services::rain::tick(g_screen == AppScreen::Radar && g_radar_visible,
                       WiFi.status() == WL_CONNECTED);
  services::ceiling::tick(g_screen == AppScreen::Radar && g_radar_visible,
                          WiFi.status() == WL_CONNECTED);
#endif
  services::tzlookup::tick();
  perfMark(kPerfRainTz);
  settingsWebPoll();
  services::ota_github::pollIfDue();  // only queues the check on the HTTPS worker
  services::route::tickCacheFlush(millis());
  perfMark(kPerfWebOta);
  tickFlightDetailRouteEnrich();
  perfMark(kPerfDetail);
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  services::sky::tick();
  ui::sky::tick(g_screen == AppScreen::Radar && g_radar_visible);
  if (g_screen == AppScreen::SkyEvent) {
    ui::sky::detailSetCountdown(g_secondary_activity_ms, kSkyEventTimeoutMs);
    ui::sky::detailTick();
  }
#endif
  perfMark(kPerfSky);
  tickDiagLog();
  tickRadarSweepHeartbeat();
  tickRadarStallWatchdog();
  perfMark(kPerfDiag);

  // Non-blocking reconnect: one small step per loop pass (see wifi_setup.cpp), so the
  // radar keeps sweeping and taps keep working during an outage. Polled in both
  // branches: the driver may bring the link back on its own mid-round.
  const bool wifi_reconnected = wifiReconnectPoll();
  tickNetworkEscalation(millis());

  if (WiFi.status() != WL_CONNECTED || wifi_reconnected) {
    if (!wifi_reconnected) {
      if (settingsWebActive()) {
        settingsWebStop();
      }
      if (!g_wifi_loss_logged) {
        Serial.println("[wifi] lost — will reconnect");
        g_wifi_loss_logged = true;
      }

      if (g_wifi_down_since == 0) {
        g_wifi_down_since = millis();
      }

      // Keep the radar sweeping with a "No Wi-Fi" badge instead of freezing the
      // last frame, so the outage doesn't look like a hung device.
      tickLinkStatus();
      tickOutageAircraft();
      // Not before the first connect: the boot setup / "could not connect" screen
      // stays until startOnlineServices() runs the disclaimer -> radar flow.
      if (g_online_services_started && g_screen == AppScreen::Radar) {
        if (!g_radar_visible) {
          showRadar();
        } else {
          completeDeferredRadarDraw();
          tickRadarAnimation();
        }
      }

      const unsigned long down_ms = millis() - g_wifi_down_since;
      if (wifiReconnectActive()) {
        g_last_reconnect_ms = millis();  // next round's interval counts from this one's end
      } else if (down_ms >= config::kWifiDownGraceMs &&
                 millis() - g_last_reconnect_ms >= config::kWifiReconnectIntervalMs) {
        g_last_reconnect_ms = millis();
        wifiReconnectStart();
      }
    }
    if (wifi_reconnected || WiFi.status() == WL_CONNECTED) {
      g_wifi_down_since = 0;
      g_wifi_loss_logged = false;
      wifiNoteLinkUp();
      tickLinkStatus();
      if (!g_online_services_started) {
        // Wi-Fi was unavailable at boot: start the services and the normal
        // disclaimer -> radar flow now.
        startOnlineServices();
        return;
      }
      services::clock::startNtp();
      if (g_screen == AppScreen::Radar) {
        showRadar();
      } else if (g_screen == AppScreen::FlightDetail) {
        showFlightDetail();
      } else if (g_screen == AppScreen::Clock) {
        showClock();
      } else if (g_screen == AppScreen::ClockSettings) {
        showClockSettings();
      } else if (g_screen == AppScreen::Details) {
        showDetails();
      } else if (g_screen == AppScreen::Disclaimer) {
        showDisclaimer();
      } else if (g_screen == AppScreen::Weather) {
        showWeather();
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
      } else if (g_screen == AppScreen::SkyEvent) {
        ui::sky::detailDraw();
#endif
      } else {
        showSettings();
      }
    }
  } else {
    g_wifi_down_since = 0;
    g_wifi_loss_logged = false;
    wifiNoteLinkUp();  // RAM only: clears failed-round counts the driver's own rejoin left
    if (!g_online_services_started) {
      // Came up on its own (auto-reconnect) after a boot without Wi-Fi.
      startOnlineServices();
    }
    tickSettingsWebKeepAlive(millis());
    tickLinkStatus();
    tickOutageAircraft();
    if (g_screen == AppScreen::Radar) {
      if (!g_radar_visible) {
        showRadar();
      } else {
        const unsigned long radar_loop_start = millis();
        perfMark(kPerfLink);
        tickRadarAnimation();
        perfMark(kPerfSweep);
        const unsigned long after_sweep = millis();
        tickAdsbFetch();
        perfMark(kPerfFetch);
        const unsigned long after_fetch = millis();
        if (config::kOvernightPerfLog || config::kRadarSweepTraceDebug) {
          const unsigned long total = after_fetch - radar_loop_start;
          const unsigned long sweep_ms = after_sweep - radar_loop_start;
          const unsigned long fetch_ms = after_fetch - after_sweep;
          const unsigned long stall_threshold = config::kOvernightPerfLog ? 30UL : 40UL;
          if (total >= stall_threshold) {
            Serial.printf("[perf] radar_tick total=%lums sweep=%lu fetch=%lu https=%d "
                          "fetch_busy=%d fetch_ready=%d\n",
                          total, sweep_ms, fetch_ms, services::https::busy() ? 1 : 0,
                          services::adsb::fetchInProgress() ? 1 : 0,
                          services::adsb::fetchReady() ? 1 : 0);
          }
        }
      }
    } else if (g_screen == AppScreen::FlightDetail) {
      perfMark(kPerfLink);
      tickAdsbFetch();
      perfMark(kPerfFetch);
    } else if (g_auto_idle_clock &&
               (g_screen == AppScreen::Clock || g_screen == AppScreen::Weather)) {
      perfMark(kPerfLink);
      tickAdsbFetch();
      perfMark(kPerfFetch);
    }
  }
  perfMark(kPerfLink);

  // loop_max for [diag] is kept by loop(), around this whole pass.
  const unsigned long loop_ms = millis() - loop_start;
  const uint32_t free_heap = ESP.getFreeHeap();
  if (free_heap < g_diag_interval_min_heap) {
    g_diag_interval_min_heap = free_heap;
  }
  if (config::kOvernightPerfLog && config::kDiagSlowLoopMs > 0 &&
      loop_ms >= config::kDiagSlowLoopMs) {
    g_diag_slow_loops++;
    Serial.printf(
        "[perf] slow_loop ms=%lu screen=%s radar_vis=%d https=%d adsb_busy=%d wx_busy=%d "
        "tz_busy=%d full_draw=%d heap=%u max_blk=%u\n",
        loop_ms, screenName(g_screen), g_radar_visible ? 1 : 0, services::https::busy() ? 1 : 0,
        services::adsb::fetchInProgress() ? 1 : 0, services::weather::fetchInProgress() ? 1 : 0,
        services::tzlookup::lookupInProgress() ? 1 : 0,
        g_radar_full_draw_pending ? 1 : 0, free_heap, ESP.getMaxAllocHeap());
  }

  // The alert ring is painted only into the radar's aircraft layer, so when it ends
  // only that layer needs a repaint (the next sweep frame does it, as a dirty patch).
  // Other screens never show the ring; marking the layer stale is enough for the next
  // radar visit. Never the full settings path: that rebuilt the map background and
  // cancelled a flight-detail photo/route fetch in progress.
  if (ui::alertFlashPoll()) {
    ui::radarDisplayInvalidateAircraft();
  }
  perfMark(kPerfAlert);

  delay(1);
}
