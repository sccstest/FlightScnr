#pragma once

#include <ArduinoJson.h>

#include <cstddef>
#include <cstdint>

/**
 * Cloud ceiling and visibility (look switch "Cloud awareness", 4C): the pure part.
 * Parses the US Aviation Weather Center METAR JSON, estimates a cloud base from
 * Open-Meteo when no station reports, decides which planes you could not see from
 * the ground, and words the radar's sky line. No hardware, no network: unit-tested
 * natively (test/test_ceiling_parse). The fetching lives in services/ceiling.cpp.
 */
namespace services::ceiling {

/** Sky cover of a layer, in order of how much it hides. */
enum class Cover : uint8_t { Unknown, Clear, Few, Scattered, Broken, Overcast, Obscured };

struct SkyReport {
  bool valid = false;
  /** An estimate from model data (Open-Meteo), not an observation. Shown with "~". */
  bool estimated = false;
  char station[8] = "";  ///< METAR station (ICAO), "" for an estimate
  int64_t obs_epoch = 0;  ///< observation time, UTC seconds (0 = unknown)
  /** The cover that matters: the ceiling layer when there is one, else the most
   *  covering layer, Clear when none was reported, Unknown when the station does not
   *  report clouds at all. */
  Cover cover = Cover::Unknown;
  int32_t ceiling_ft = -1;  ///< ft above the station, lowest BKN / OVC / OVX; -1 = none
  int32_t base_ft = -1;     ///< ft above the station of `cover`'s layer; -1 = none
  float vis_mi = -1.0f;     ///< statute miles; -1 = not reported
  bool vis_plus = false;    ///< "10+" (US) / "6+" (9999 abroad): at least vis_mi
  float elev_ft = 0.0f;     ///< station (or ground) elevation
  float altim_hpa = 0.0f;   ///< altimeter setting; 0 = not reported
};

/** A report older than this counts as unknown (no fading, no alert changes). */
constexpr int64_t kMaxReportAgeS = 2 * 3600;
/** Below this visibility, planes farther away than it count as hidden. */
constexpr float kLowVisMi = 1.5f;
/** Clock readings before this are "not set yet" (no age checks then). */
constexpr int64_t kMinValidEpoch = 1600000000;

/** "FEW", "SCT", "BKN", "OVC", "OVX" / "VV", "CLR" / "SKC" / "NSC" / "NCD" / "CAVOK". */
Cover coverFromCode(const char* code);
/** "Overcast", "Broken", "Few clouds", ... ("" for Unknown). */
const char* coverName(Cover c);

/** METAR `visib`: a number, or a string like "10+", "6+", "1/2", "1 1/2". Returns -1
 *  when absent or unreadable; *plus is set for "N+". */
float parseVisibility(ArduinoJson::JsonVariantConst v, bool* plus);

/** Deserialization filter for the METAR array (only the fields used below). */
void buildMetarFilter(ArduinoJson::JsonDocument& filter);

/** One METAR object into a report. False when it has neither clouds nor visibility. */
bool parseMetarEntry(ArduinoJson::JsonObjectConst e, SkyReport* out);

/**
 * The best report in a METAR array (a bbox or ids query): the nearest station to
 * (lat, lon) whose report is at most kMaxReportAgeS old (when now_epoch is a set
 * clock), preferring one that reports clouds over one that does not. False when the
 * array has no usable report.
 */
bool pickMetar(ArduinoJson::JsonDocument& doc, double lat, double lon, int64_t now_epoch,
               SkyReport* out);

/**
 * Estimate from Open-Meteo current conditions when no METAR station reports nearby.
 * Cover from cloud_cover_low (%, cloud below ~2 km); the base from the temperature -
 * dew point spread (about 400 ft per deg C, the convective cloud-base rule), within
 * 100..6,500 ft. Visibility in metres (-1 = none). fahrenheit: temperatures are deg F.
 * False when the inputs are missing (negative cover).
 */
bool estimateFromOpenMeteo(int cloud_low_pct, float vis_m, float temp, float dew,
                           bool fahrenheit, float elev_m, SkyReport* out);

/** True when the report exists and is not older than kMaxReportAgeS at now_epoch (an
 *  unset clock, or an unknown observation time, counts as fresh). */
bool reportFresh(const SkyReport& r, int64_t now_epoch);

/** Why a plane cannot be seen from the ground. */
enum class Hidden : uint8_t { No, InCloud, BeyondVisibility };

/**
 * Could you see this plane from the ground? InCloud when it flies above the ceiling
 * (barometric altitude, corrected by the altimeter setting, minus the station
 * elevation); BeyondVisibility when visibility is under kLowVisMi and the plane is
 * farther than that (slant range). ground_dist_mi is the plane's distance from home.
 */
Hidden hiddenReason(const SkyReport& r, int baro_alt_ft, float ground_dist_mi);
inline bool planeHidden(const SkyReport& r, int baro_alt_ft, float ground_dist_mi) {
  return hiddenReason(r, baro_alt_ft, ground_dist_mi) != Hidden::No;
}

/**
 * The sky line, in two parts: `main` like "Overcast 1,200 ft" (or "Visibility" with
 * no ceiling) and `vis` like "3 mi" ("" when visibility is good). False when there is
 * nothing to say: no ceiling and visibility of 10 mi or more (or unreported), so a
 * clear day draws nothing. km: visibility in km instead of miles.
 */
bool skyLineParts(const SkyReport& r, bool km, char* main, size_t main_len, char* vis,
                  size_t vis_len);

}  // namespace services::ceiling
