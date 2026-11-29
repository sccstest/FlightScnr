#pragma once

#include <cstdint>

/**
 * Where the sun is, from a position and the UTC time alone (no timezone, no network).
 * Used by the 4C's day / night map: the map goes dark part-way through civil
 * twilight and light again at the same point in the morning.
 *
 * Low-precision solar ephemeris (Astronomical Almanac / NOAA short form): about
 * 0.01 deg in declination for 1950-2050, far finer than a map switch needs.
 */
namespace services::sun {

/** Sun elevation above the horizon in degrees (refraction ignored), -90..90. */
double elevationDeg(double lat_deg, double lon_deg, int64_t utc_epoch_sec);

/**
 * Night with hysteresis: the map goes dark when the sun sinks below
 * kNightBelowDeg (mid civil twilight, ~10-15 min after sunset at mid latitudes) and
 * light again once it rises above kDayAboveDeg. A sun hovering at the threshold (or
 * float noise) cannot flip the map back and forth.
 */
constexpr double kNightBelowDeg = -3.5;
constexpr double kDayAboveDeg = -2.5;
bool nightWithHysteresis(double elevation_deg, bool was_night);

}  // namespace services::sun
