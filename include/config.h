#pragma once

#include <cstdint>

#include <driver/gpio.h>

#include "hardware/pin_config.h"

namespace config {

#ifndef FLIGHTSCNR_FIRMWARE_VERSION
#define FLIGHTSCNR_FIRMWARE_VERSION "dev"
#endif

/** Build-time firmware version (release CI sets FLIGHTSCNR_FIRMWARE_VERSION). */
constexpr char kFirmwareVersion[] = FLIGHTSCNR_FIRMWARE_VERSION;

/** Project source repository (linked on device web UIs). */
constexpr char kGithubRepoUrl[] =
    "https://github.com/yashmulgaonkar/FlightScnr";

/** Captive portal footer link (placeholder until author page is ready). */
constexpr char kPortalAuthorUrl[] = "https://github.com/yashmulgaonkar/FlightScnr";

// --- Wi-Fi portal ---
/** SoftAP SSID prefix; full name is prefix + "-" + MAC suffix (see device_identity). */
constexpr char kPortalApNamePrefix[] = "FlightScnr-AP";
constexpr char kPortalIp[] = "4.3.2.1";
/** mDNS hostname prefix; full host is prefix + "-" + MAC suffix (lowercase). */
constexpr char kPortalHostnamePrefix[] = "flightscnr";

/** Per-attempt STA connect wait (ms); retried kWifiConnectAttempts times per SSID. */
constexpr unsigned long kWifiConnectAttemptMs = 15000;
constexpr uint8_t kWifiConnectAttempts = 3;
constexpr unsigned long kWifiPortalTimeoutSec = 0;  // 0 = no timeout while configuring
constexpr unsigned long kWifiConnectingFrameMs = 50;
/** Wait after disconnect before reconnecting (avoids portal on brief drops). */
constexpr unsigned long kWifiDownGraceMs = 4000;
/** Minimum interval between background reconnect tries. */
constexpr unsigned long kWifiReconnectIntervalMs = 15000;

/** Multi-SSID store: up to this many SSID+password pairs (preference = slot order). */
constexpr uint8_t kWifiMaxNetworks = 3;
/** Consecutive failed connects against one SSID before session demotion. */
constexpr uint8_t kWifiDemoteAfterFails = 3;
/**
 * After this many full silent-reconnect rounds where every saved SSID failed,
 * open the setup portal (without wiping) so the user can add/fix a network.
 */
constexpr uint8_t kWifiPortalAfterReconnectFails = 3;
/**
 * While the setup portal is open and nobody is connected to its hotspot, close it
 * this often and retry the saved networks (e.g. the router came back after a power
 * cut), then reopen it if none connects. Without this the device sat in the portal
 * forever once the router had been slower to boot than the device.
 */
constexpr unsigned long kWifiPortalRetrySavedMs = 120000UL;

// --- Knob button (active LOW; absent on Waveshare — see FLIGHTSCNR_HAS_KNOB_BUTTON) ---
#if FLIGHTSCNR_HAS_KNOB_BUTTON
constexpr gpio_num_t kKnobKeyPin = static_cast<gpio_num_t>(KNOB_KEY);
#else
constexpr gpio_num_t kKnobKeyPin = static_cast<gpio_num_t>(-1);
#endif
constexpr unsigned long kKnobResetHoldMs = 5000UL;
/** Show Wi-Fi reset countdown UI after this hold (avoids flash on short presses). */
constexpr unsigned long kKnobResetCountdownStartMs = 250UL;
/** Ignore knob taps shorter than this (debounce). */
constexpr unsigned long kKnobTapMinMs = 40UL;
/** Ignore swipe gestures briefly after a screen change (prevents one gesture
 *  from triggering two transitions, e.g. clock→radar then radar→details). */
constexpr unsigned long kSwipeNavDebounceMs = 300UL;

// --- Rotary encoder ---
constexpr gpio_num_t kKnobPinA = static_cast<gpio_num_t>(KNOB_DATA_A);
constexpr gpio_num_t kKnobPinB = static_cast<gpio_num_t>(KNOB_DATA_B);

// --- Display size from selected board (compile-time) ---
constexpr int kDisplayWidth = LCD_WIDTH;
constexpr int kDisplayHeight = LCD_HEIGHT;

/** Flight detail / device settings return to radar; clock settings return to clock (ms). */
constexpr unsigned long kSecondaryScreenTimeoutMs = 10000;
/** Wall-clock wait on flight detail before showing enrich failsafe (no auto-return). */
constexpr unsigned long kFlightDetailEnrichFailsafeMs = 30000;
/** Minimum time radar stays visible before idle-clock can reclaim (ms).
 *  Gives ADS-B a chance to deliver aircraft data after screen opens. */
constexpr unsigned long kRadarMinVisibleMs = 5000;
/** Details splash shown at boot before radar (ms). */
constexpr unsigned long kBootDetailsDurationMs = 5000;
/** "Connected" screen with the IP address, shown right after Wi-Fi joins at boot (ms). */
constexpr unsigned long kBootConnectedIpMs = 2500;
/** When disclaimer acceptance is remembered, show it this long then continue. */
constexpr unsigned long kDisclaimerRememberedTimeoutMs = 5000;

// --- Factory defaults (portal / settings can override; Reset to defaults returns here) ---
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
// Gift unit presets: 1900 Gunn Hwy, Odessa FL, clean look, special-traffic alerts.
constexpr double kFactoryLatitude = 28.1858871582507;
constexpr double kFactoryLongitude = -82.59020475337591;
constexpr uint8_t kFactoryRangeMiles = 20;
constexpr uint8_t kFactoryDistUnit = 1;        // DistanceUnit::StatuteMile
constexpr uint8_t kFactoryGridMode = 2;        // GridMode::Off (home "+" only)
constexpr bool kFactoryCompassRose = false;
constexpr bool kFactorySweepLine = false;
constexpr bool kFactoryAutoIdleClock = false;
constexpr uint8_t kFactoryRadarAccent = 4;     // RadarAccentColor::White
constexpr bool kFactoryAlertMilitary = true;
constexpr bool kFactoryAlertEmergency = true;
constexpr bool kFactoryAlertHelicopter = true;
constexpr bool kFactoryAlertPrivate = true;
constexpr bool kFactoryAlertOnApproach = true;  // class alerts fire when heading overhead
constexpr bool kFactoryAlertOverheadAny = true;
constexpr bool kFactoryHideAirliners = false;   // radar shows airliners and cargo jets
constexpr bool kFactoryOverheadSign = true;     // closest-plane banner on the radar
/** The overhead sign only names a plane that is low and close: one you could step out
 *  and see. Higher or farther traffic leaves the bottom band empty. */
constexpr int kOverheadSignMaxAltFt = 5000;
constexpr float kOverheadSignMaxMiles = 3.0f;
constexpr bool kFactoryAlertNotable = true;     // 'go look' alarm for notable aircraft
// Settings page preselects this map style (services::basemap::Style: 0 dark, 1 light,
// 2 FAA VFR, 3 CARTO Voyager). Voyager is the Google-Maps-like look; it needs a free
// CARTO key entered on the settings page for the one-time bake.
constexpr uint8_t kFactoryBasemapStyle = 3;
constexpr bool kFactoryRainOverlay = true;      // live NEXRAD rain over the radar (keyless IEM)
constexpr bool kFactorySkyLaunchAlerts = true;  // Space Coast launch banner + chime
constexpr bool kFactorySkyIssAlerts = true;     // visible ISS pass banner + chime
#else
constexpr double kFactoryLatitude = 37.61977;
constexpr double kFactoryLongitude = -122.37227;
constexpr uint8_t kFactoryRangeMiles = 6;          // what a fresh S3 unit has always booted with
constexpr uint8_t kFactoryDistUnit = 0;        // Km
constexpr uint8_t kFactoryGridMode = 0;        // Full
constexpr bool kFactoryCompassRose = true;
constexpr bool kFactorySweepLine = true;
constexpr bool kFactoryAutoIdleClock = true;
constexpr uint8_t kFactoryRadarAccent = 3;     // Green
constexpr bool kFactoryAlertMilitary = false;
constexpr bool kFactoryAlertEmergency = false;
constexpr bool kFactoryAlertHelicopter = false;
constexpr bool kFactoryAlertPrivate = false;
constexpr bool kFactoryAlertOnApproach = false;
constexpr bool kFactoryAlertOverheadAny = false;
constexpr bool kFactoryHideAirliners = false;
constexpr bool kFactoryAlertNotable = false;
constexpr uint8_t kFactoryBasemapStyle = 0;  // dark
#endif

/** Alert zone, the one place for these two numbers. An aircraft alert (chime, edge ring
 *  and blinking icon) only comes for a plane that is airborne, below kAlertMaxAltFt, and
 *  within kAlertMaxMiles of home horizontally: now, or with "Alert when: overhead"
 *  predicted to pass that close in the next 3 min (5 min for the notable alarm). The
 *  overhead moment uses the same zone. Emergency squawks are the one exception: they
 *  alert anywhere on the radar. (The overhead sign has its own, wider numbers above.) */
constexpr float kAlertMaxMiles = 1.0f;
constexpr int kAlertMaxAltFt = 5000;

/** ADS-B poll interval (adsb.fi public limit ~1 req/s).
 *  The fetch worker is pinned to core 0 and the render loop is decoupled, so a
 *  faster poll no longer stutters the sweep. Effective blip refresh is
 *  max(this, fetch duration); fetches take ~3-8s due to a fresh TLS handshake
 *  per request, so 2s keeps us well under the ~1 req/s API limit. */
constexpr unsigned long kTrafficPollIntervalMs = 2000;

/** Planes glide between polls: each flies on along its track at its ground speed and
 *  eases into the next fix instead of jumping (ui/plane_motion.h). 4C only: the S3
 *  boards' QSPI panels cannot afford the extra partial redraws. */
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
constexpr bool kRadarSmoothMotion = true;
#else
constexpr bool kRadarSmoothMotion = false;
#endif
/** Glide frames at most this often (ms); the radar stretches it when frames get
 *  expensive (many planes), down to one every kRadarGlideFrameMaxMs. */
constexpr unsigned long kRadarGlideFrameMs = 45;
constexpr unsigned long kRadarGlideFrameMaxMs = 200;

/** ADS-B poll interval on flight detail when route enrichment is idle (ms). */
constexpr unsigned long kAdsbFetchPollIntervalDetailMs = 10000UL;

/** NTP servers (applied after Wi-Fi connect; timezone from clock settings). */
constexpr char kNtpServer1[] = "pool.ntp.org";
constexpr char kNtpServer2[] = "time.nist.gov";

/** timeapi.io host for lat/lon -> IANA timezone lookup (HTTPS, no API key). */
constexpr char kTimeApiHost[] = "timeapi.io";
constexpr uint32_t kTzLookupTimeoutMs = 8000;
constexpr unsigned long kTzLookupRetryBackoffMs = 60000UL;

/** Route API limit defaults (monthly; reset on calendar month when time is synced). */
/** AirLabs free tier: up to 1,000 queries/month. */
constexpr uint32_t kDefaultAirLabsMaxCalls = 1000;
constexpr uint32_t kDefaultFlightAwareBudgetUsdMicro = 5000000UL;  // $5.00 (Personal free tier)
/** GET /flights/{ident} — $0.005/result set per FlightAware AeroAPI pricing. */
constexpr uint32_t kDefaultFlightAwareCostUsdMicro = 5000UL;       // $0.005
constexpr uint32_t kDefaultFr24BudgetUsdMicro = 9000000UL;         // $9.00
constexpr uint32_t kDefaultFr24CostUsdMicro = 300UL;             // $0.0003
constexpr unsigned kRouteLookupCacheTtlSec = 3600;
/** Debounced write of /route_cache.csv to the ~3.4 MB LittleFS partition. */
constexpr unsigned long kRouteCacheFlushIntervalMs = 600000UL;
constexpr size_t kRouteCacheFileMaxEntries = 1500;
/** Minimum altitude (ft); 0 disables the floor and includes ground traffic. */
constexpr int kFactoryAltitudeFloorFt = 500;
/** Maximum altitude (ft); 0 disables the filter. */
constexpr int kFactoryAltitudeCeilingFt = 0;

/** Serial [gfx]/[radar] SPI debug (set false once stable). */
constexpr bool kGfxDebug = false;

/** Serial [detail]/[fetch] trace for scroll, draw, enrich, TLS (disable once stable). */
constexpr bool kSerialTraceDebug = false;

/** Serial [sweep] radar animation / blit stall diagnostics (disable once stable).
 *  Off by default: the per-frame Serial.printf costs ~5ms of a 33ms frame budget
 *  and, under HTTPS load, dropped TX lines make the angle log look like it jumps
 *  ~35° even though the sweep actually rendered every intermediate frame. */
constexpr bool kRadarSweepTraceDebug = false;

/** [radar] resume diagnostics: detail->radar hang / full_draw_pending (disable once fixed). */
constexpr bool kRadarResumeDebug = false;

/** Full ADS-B aircraft table on serial (very verbose). */
constexpr bool kAdsbVerboseAircraftLog = false;

/** Interval for [diag] serial diagnostics (ms). 0 = off. */
constexpr unsigned long kDiagLogIntervalMs = 60000UL;  // 1 min

/** Expanded overnight performance logging: richer [diag], [perf], [nav], sweep gaps. */
constexpr bool kOvernightPerfLog = false;

/** Log [perf] slow_loop when loop() exceeds this (ms). 0 = off. */
constexpr unsigned long kDiagSlowLoopMs = 75UL;

/** Log [perf] sweep_gap when inter-frame gap exceeds kSweepFrameMs * this. 0 = off. */
constexpr unsigned kDiagSweepGapFrameMult = 3;

/** Proactive WiFi/TLS refresh interval (0 = disabled). */
constexpr unsigned long kTlsProactiveRefreshMs = 4UL * 60UL * 60UL * 1000UL;

/** Reactive TLS recovery: recycle WiFi after this many consecutive ADS-B failures. */
constexpr uint32_t kTlsRecoverFailStreak = 3;
/** ...and no successful ADS-B fetch for at least this long (ms). */
constexpr uint32_t kTlsRecoverStaleMs = 15000UL;
/** Minimum time between proactive or reactive WiFi recycles (ms). */
constexpr unsigned long kTlsRecoverCooldownMs = 90000UL;
/** Shorter cooldown after mbedTLS memory allocation failures (ms). */
constexpr unsigned long kTlsMemoryRecoverCooldownMs = 15000UL;

/** ADS-B poll interval while TLS failures are stacking (ms). */
constexpr unsigned long kAdsbFetchBackoffMs = 15000UL;

/** Pause ADS-B polling this long after an adsb.fi HTTP 429 (rate limit).
 *  A 429 is throttling, not a TLS fault, so we back off instead of recycling
 *  WiFi (which would reconnect and immediately hammer the API again). */
constexpr unsigned long kAdsbRateLimitBackoffMs = 15000UL;

/** The radar shows "Flight data offline" after this many polls in a row failed
 *  (connect/TLS/parse error, hung fetch or HTTP 429). With the 2 s poll and 15 s
 *  back-off that is roughly 20-30 s of no data. Cleared by the next good poll. */
constexpr uint32_t kFeedDownAfterFails = 3;
/** ...or after adsb.fi's name has failed to resolve for this long (ms): with the
 *  router up but the internet down, polls are skipped rather than failed. */
constexpr unsigned long kFeedDownDnsFailMs = 20000UL;
/** Wi-Fi must be down this long before the radar shows "No Wi-Fi" (ms); kept
 *  below kWifiDownGraceMs so the badge is painted before the first (blocking)
 *  reconnect attempt. */
constexpr unsigned long kNoWifiBadgeAfterMs = 3000UL;
/** During an outage ("No Wi-Fi" / "Flight data offline" showing) the last planes
 *  glide on briefly (ui/plane_motion) and then hold; once the newest good data is
 *  this old (ms) they are faded off the scope instead of sitting there frozen. A
 *  short blip (under ~30 s) keeps them; the next good poll brings them back. */
constexpr unsigned long kOutageClearAircraftMs = 45000UL;

/** Defer radar SPI panel writes when largest contiguous block is below this.
 *  The ESP-IDF SPI master driver uses internal DMA descriptors; corrupted driver
 *  state from prior heap exhaustion causes `spi_device_polling_end` assertion panics.
 *  Post-TLS steady state often sits ~6–8 KB max_blk — gate must stay under that
 *  floor or full radar draws stall forever (sweep_skip / defer_spi_heap). */
constexpr uint32_t kMinContiguousHeapForPanelSpi = 5500;

/** Defer ADS-B HTTPS if internal free heap is below this.
 *  mbedTLS buffers (https_lock PSRAM allocator), the response payload, and the
 *  parsed JsonDocument all live in PSRAM now, so a fetch only needs internal RAM
 *  for lwIP socket buffers and small client structs (~2-4KB observed). Sized for
 *  the observed flight-detail steady state (~20–22 KB free, ~9–12 KB max_blk). */
constexpr uint32_t kMinFreeHeapForAdsbHttps = 16000;
/** ADS-B TLS needs only small internal blocks now; panel SPI has its own guard. */
constexpr uint32_t kMinContiguousHeapForAdsbTls = 6000;

/** Defer route API HTTPS if internal free heap is below this.
 *  Sized for the residual after the route_detail worker stack is carved
 *  (~21KB free → ~13KB with an 8KB stack). Live APIs must pass this gate while
 *  the worker is alive, not only before create. */
constexpr uint32_t kMinFreeHeapForRouteHttps = 10000;
/** Route API TLS + JSON — PSRAM-backed like ADS-B. */
constexpr uint32_t kMinContiguousHeapForRouteTls = 6000;
/** Planespotters photo TLS — JPEG body lives in PSRAM. Match the post-route
 *  worker residual (~13KB free after an 8KB carve) so photos are not stuck
 *  behind the ADS-B free bar while route enrichment is active. */
constexpr uint32_t kMinFreeHeapForPhotoHttps = 10000;
constexpr uint32_t kMinContiguousHeapForPhotoTls = 6000;
/** Soft max_blk target while draining a prior TLS session. */
constexpr uint32_t kMinContiguousHeapForTlsReconnect = 10000;

/** FreeRTOS stack (bytes) for the lazy route_detail worker. 16KB left only
 *  ~5KB free on a ~21KB detail steady-state heap — too low for TLS gates. */
constexpr uint32_t kRouteDetailWorkerStackBytes = 8192;

/** Route detail API connect/read timeout (ms). Keep short for fast scroll cancel. */
constexpr uint32_t kDetailApiTimeoutMs = 4000;
/** Planespotters photo API + JPEG download timeout (ms). */
constexpr uint32_t kAircraftPhotoTimeoutMs = 5000;
/** Debounce before starting a photo fetch after encoder settle (ms). */
constexpr unsigned long kAircraftPhotoDebounceMs = 450UL;
/**
 * ADS-B feed endpoint. Keep host and URL here only, so a feed outage or move
 * (adsb.lol / airplanes.live closed their public APIs in 2026) is a one-line OTA fix.
 */
#define FLIGHTSCNR_ADSB_HOST "opendata.adsb.fi"
constexpr char kAdsbHost[] = FLIGHTSCNR_ADSB_HOST;
constexpr char kAdsbApiBase[] = "https://" FLIGHTSCNR_ADSB_HOST "/api/v3/lat/";
/** Identifying User-Agent sent to adsb.fi so the public feed can see who is polling. */
constexpr char kAdsbUserAgent[] =
    "FlightScnr/" FLIGHTSCNR_FIRMWARE_VERSION
    " (ADS-B desk display; +https://github.com/yashmulgaonkar/FlightScnr)";
/** Descriptive User-Agent required by Planespotters Photo API. */
constexpr char kPlanespottersUserAgent[] =
    "FlightScnr/" FLIGHTSCNR_FIRMWARE_VERSION
    " (+https://github.com/yashmulgaonkar/FlightScnr)";
/** Restart route worker if stuck on a stale callsign (ms). */
constexpr unsigned long kDetailWorkerStallMs = 12000UL;
/** Faster recovery when the worker is enriching a callsign you scrolled past. */
constexpr unsigned long kDetailWorkerStaleStallMs = 6000UL;
/** Longer flight-detail enrich debounce when max_blk is below pressure threshold. */
constexpr unsigned long kDetailEnrichDebouncePressureMs = 1200UL;
/** Enter enrich pressure mode (longer debounce) below this max_blk. */
constexpr uint32_t kDetailEnrichHeapPressureBlk = 6000;

// --- Weather (Tomorrow.io) ---
/** Tomorrow.io API host (HTTPS). One realtime + one daily-forecast GET per refresh. */
constexpr char kWeatherApiHost[] = "api.tomorrow.io";
/** Refresh weather at most this often while the clock screen is left on (ms). */
constexpr unsigned long kWeatherClockRefreshMs = 30UL * 60UL * 1000UL;  // 30 min
/** Re-fetch on screen open only if the cache is older than this (ms). */
constexpr unsigned long kWeatherStaleMs = 30UL * 60UL * 1000UL;  // 30 min
/** Connect/read timeout for a weather request (ms). */
constexpr uint32_t kWeatherApiTimeoutMs = 6000;
/** After a failed weather fetch, wait this long before retrying (ms).
 *  Weather is low priority and shares TLS/heap with ADS-B, so failures back off
 *  instead of hammering connects (which fragments the heap and spams -32512). */
constexpr unsigned long kWeatherRetryBackoffMs = 60000UL;
/** Longer back-off after an HTTP 429 (Tomorrow.io free tier ~25 req/hour). */
constexpr unsigned long kWeatherRateLimitBackoffMs = 5UL * 60UL * 1000UL;  // 5 min
/** Minimum spacing between weather fetch attempts — throttles rapid screen
 *  switching so a burst of opens can't blow the API's per-second limit. */
constexpr unsigned long kWeatherMinFetchIntervalMs = 20000UL;  // 20 s
/** Weather is the lowest-priority HTTPS user — keep its bar above ADS-B so it
 *  defers when memory is tight. */
constexpr uint32_t kMinFreeHeapForWeather = 18000;
constexpr uint32_t kMinContiguousHeapForWeather = 6000;
/** Default unit system when the user has not overridden it (true = °F/imperial). */
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
constexpr bool kWeatherUseImperialDefault = true;   // gift unit: °F
#else
constexpr bool kWeatherUseImperialDefault = false;
#endif

// --- Off-hours (night mode) ---
constexpr uint16_t kOffHoursDefaultStartMin = 1320;  // 22:00
constexpr uint16_t kOffHoursDefaultEndMin = 420;      // 07:00
constexpr unsigned long kOffHoursCheckIntervalMs = 60000;  // RTC poll every 60s

// --- FreeRTOS core affinity (ESP32-S3: 0 = PRO_CPU / WiFi, 1 = APP_CPU / UI) ---
/** HTTPS workers, WiFi event callbacks, mbedTLS — keep off the render loop core. */
constexpr uint8_t kCoreNetwork = 0;
/** Arduino loop(), display compositing, input — never block on TLS here. */
constexpr uint8_t kCoreUi = 1;

// --- UI colors (RGB565) — status screens ---
constexpr uint16_t kColorBlack = 0x0000;
constexpr uint16_t kTextOnBlack = 0xFFFF;

#ifndef FLIGHTSCNR_PANEL_DOUBLE_BUFFER
#define FLIGHTSCNR_PANEL_DOUBLE_BUFFER 0
#endif
/**
 * P4 only: tear-free panel output. Two DPI framebuffers (one more ~1 MB in PSRAM):
 * everything draws into the hidden one, which is shown at the next vsync once per
 * loop() pass (or after each draw outside loop(), e.g. the setup screens); the rows
 * that changed are then copied to the other buffer so both stay the same.
 *
 * OFF until tested on the board. To test: build with
 *   -D FLIGHTSCNR_PANEL_DOUBLE_BUFFER=1   (platformio.ini [p4] build_flags)
 * flash, and check: the boot log says "DSI: double buffer on"; the radar sweep and a
 * pinch zoom show no diagonal tear line; the loop time in [diag] stays near 2 ms when
 * idle (each pass with drawing waits for one vsync, ~16 ms); setup screens and the
 * Wi-Fi reset countdown still animate. The simulator can run it too (same flag).
 */
constexpr bool kPanelDoubleBuffer = FLIGHTSCNR_PANEL_DOUBLE_BUFFER != 0;

}  // namespace config

// --- Network resilience (owned by the network code; appended here on purpose) ---
namespace config {

/** P4: a Wi-Fi recycle is only worth it when internal DMA-capable RAM is really
 *  short (the largest free block is below this). Normal is ~90-120 KB. HTTP
 *  errors, parse errors and one host's connect failures never recycle. */
constexpr uint32_t kTlsRecycleDmaBlockBytes = 16u * 1024u;

/** adsb.fi poll back-off while polls keep failing (feed fail streak). */
constexpr uint32_t kAdsbBackoffFails1 = 2;
constexpr unsigned long kAdsbBackoff1Ms = 15000UL;
constexpr uint32_t kAdsbBackoffFails2 = 6;
constexpr unsigned long kAdsbBackoff2Ms = 60000UL;
constexpr uint32_t kAdsbBackoffFails3 = 10;
constexpr unsigned long kAdsbBackoff3Ms = 5UL * 60UL * 1000UL;

/** Non-blocking Wi-Fi reconnect: how often the loop looks at the link (ms). */
constexpr unsigned long kWifiReconnectPollMs = 500UL;
/** Settings web server: check this often that it is running while connected (ms). */
constexpr unsigned long kWebServerRestartCheckMs = 5000UL;

/** Escalation to esp_restart() (only a P4 reset re-initializes the C6). */
constexpr unsigned long kEscalateWifiDownMs = 30UL * 60UL * 1000UL;
constexpr unsigned long kEscalateNoAdsbMs = 20UL * 60UL * 1000UL;
/** At most one escalation restart per hour of uptime... */
constexpr unsigned long kEscalateMinUptimeMs = 60UL * 60UL * 1000UL;
/** ...except the first one after a power-on / non-software reset. */
constexpr unsigned long kEscalateFirstMinUptimeMs = 3UL * 60UL * 1000UL;

/** If SNTP has not set the clock this long after Wi-Fi came up, take the time
 *  from adsb.fi's HTTP Date header instead (ms). */
constexpr unsigned long kHttpDateClockFallbackMs = 10UL * 60UL * 1000UL;

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
/** Built-in time zone for the preset (Odessa FL) when the online lookup fails or
 *  comes back without a DST rule. Used only near the preset location. */
constexpr char kPresetFallbackPosixTz[] = "EST5EDT,M3.2.0,M11.1.0";
constexpr char kPresetFallbackIanaTz[] = "America/New_York";
/** "Near the preset": within this many degrees of kFactoryLatitude/Longitude. */
constexpr double kPresetFallbackTzRadiusDeg = 2.0;
#endif

/** Runtime Wi-Fi outage: the setup portal opens on its own only once the link has
 *  been down this long without a break (a changed router password is the case it
 *  serves). Shorter outages (router reboot, ISP/Wi-Fi drop) keep the normal screens
 *  with the "No Wi-Fi" badge and keep retrying in the background. Overrides the
 *  round count in kWifiPortalAfterReconnectFails, which alone was ~80 s. */
constexpr unsigned long kWifiPortalAfterDownMs = 30UL * 60UL * 1000UL;

/** A new OTA image is marked valid (no rollback) after loop() has run this long. */
constexpr unsigned long kOtaConfirmAfterLoopMs = 2UL * 60UL * 1000UL;

/** Clock already set but SNTP silent this long (network blocks UDP 123): compare
 *  with adsb.fi's HTTP Date, at most this often, and correct it when it is off by
 *  more than kHttpDateMaxSkewSec. */
constexpr unsigned long kHttpDateResyncMs = 3UL * 60UL * 60UL * 1000UL;
constexpr long kHttpDateMaxSkewSec = 30;

}  // namespace config
