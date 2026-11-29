#pragma once

#include <cstddef>
#include <cstdint>

#include "config.h"

namespace services::basemap {

/** Raster style used when the basemap JPEG was baked. */
enum class Style : uint8_t {
  Dark = 0,     // CARTO Dark Matter, no place labels
  Light = 1,    // CARTO Positron, no place labels
  Vfr = 2,      // FAA VFR Sectional
  Voyager = 3,  // CARTO Voyager, no place labels (richer light map)
};

/** Call after LittleFS is mountable (route_cache::mount). Loads NVS prefs. */
void init();

/** True when the user enabled basemap and a matching JPEG is on flash. */
bool enabled();

/** Persist enable checkbox from settings form ("T"/missing). */
void saveEnabledFromForm(const char* checkbox_value);

/**
 * Bake adjustments (browser-side when generating; stored in NVS for the portal).
 * Dark/light: contrast 0–200% (100 = unchanged, lower flattens, higher boosts).
 * VFR: wash 0–100% toward white.
 */
uint8_t contrastPercentDark();
uint8_t contrastPercentLight();
uint8_t washPercentVfr();
void saveBakeAdjustFromForm(const char* dark_contrast_pct, const char* light_contrast_pct,
                            const char* vfr_wash_pct);

/** Drop cached decode; next blit reloads from LittleFS. */
void invalidateCache();

/**
 * If enabled and metadata matches current map center / facing, and live range
 * is within the baked coverage, copy decoded RGB565 into dst (w*h little-endian).
 * When zoomed in vs bake, crops/scales from center. Returns false → solid fill.
 */
bool blitRgb565(uint16_t* dst, int w, int h);

/** True when /basemap.jpg exists and metadata is present. */
bool hasImage();

/** Human status for the settings portal (into buf). */
void statusText(char* buf, size_t len);

/** Metadata stamped when the image was baked. */
struct Meta {
  double lat = 0;
  double lon = 0;
  uint8_t range_miles = 0;
  uint16_t facing_deg = 0;
  Style style = Style::Dark;
  bool valid = false;
};

Meta storedMeta();

/** Style stamped on the stored bake (Dark if none). */
Style storedStyle();

/** True when enabled + valid bake should appear under the radar. */
bool wantsDisplay();

/** Style of the picture blitRgb565() paints now: the stored style by day, Dark while
 *  the night look shows (4C day / night map). */
Style displayedStyle();
/** A light map (Positron, Voyager, VFR) is under the radar right now. */
bool lightMapShown();

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
/**
 * Day / night map (look switch DayNightMap): re-check the sun at the map center (at
 * most every 10 s, and at once after a look switch changed). True when the picture
 * to show flipped; the radar then redraws its background with a slow crossfade.
 * Night starts part-way through civil twilight (services/sun_position.h).
 */
bool tickDayNight();
/** The night look is wanted and differs from the day map: the night bake when one is
 *  on flash, else the day map dimmed in software. */
bool nightShown();
/** A night (Dark Matter) set for the current bake is on flash. */
bool hasNightBake();
#endif

/** True when the decoded RGB565 cache is ready in PSRAM. */
bool cacheReady();

/**
 * Stored center/facing match live, and live range ≤ baked coverage miles.
 * Zooming in does not require regenerate; zooming past bake or moving center does.
 */
bool metaMatchesLive();

/**
 * Begin/abort/finish multipart upload of a baseline JPEG (board pixel size).
 * finish stamps meta from live center/facing, bake coverage miles, and style.
 */
void uploadBegin();
bool uploadWrite(const uint8_t* data, size_t len);
bool uploadFinish(size_t total_bytes, Style style, uint8_t range_miles);
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
/** Store the upload as the sharper copy for a smaller range under the current main
 *  bake (the settings page sends one per smaller preset right after the main one). */
bool uploadFinishDetail(uint8_t range_miles);
/** Store the upload as part of the night set for the current bake: the main night
 *  image (range_miles = the bake's coverage) or, with detail, a smaller range's copy.
 *  The page sends them after the day set when the day / night switch is on. */
bool uploadFinishNight(uint8_t range_miles, bool detail);
#endif
void uploadAbort();

/** Delete /basemap.jpg and clear meta/cache. */
bool clear();

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
// 720x720 bakes (VFR charts especially) run well past the 390 px boards' budget;
// the 4C has 32 MB of PSRAM and a 6.75 MB LittleFS partition.
constexpr size_t kMaxJpegBytes = 768 * 1024;
#else
constexpr size_t kMaxJpegBytes = 180 * 1024;
#endif
constexpr int kPixelSize = config::kDisplayWidth;

}  // namespace services::basemap
