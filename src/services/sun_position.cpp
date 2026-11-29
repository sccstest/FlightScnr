#include "services/sun_position.h"

#include <cmath>

namespace services::sun {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kDeg = kPi / 180.0;

double wrap360(double a) {
  a = std::fmod(a, 360.0);
  return a < 0.0 ? a + 360.0 : a;
}

}  // namespace

double elevationDeg(double lat_deg, double lon_deg, int64_t utc_epoch_sec) {
  // Days since J2000.0 (2000-01-01 12:00 UT).
  const double n = static_cast<double>(utc_epoch_sec) / 86400.0 - 10957.5;
  const double mean_lon = wrap360(280.460 + 0.9856474 * n);
  const double anomaly = wrap360(357.528 + 0.9856003 * n) * kDeg;
  const double ecl_lon =
      (mean_lon + 1.915 * std::sin(anomaly) + 0.020 * std::sin(2.0 * anomaly)) * kDeg;
  const double obliquity = (23.439 - 0.0000004 * n) * kDeg;
  const double right_asc =
      std::atan2(std::cos(obliquity) * std::sin(ecl_lon), std::cos(ecl_lon)) / kDeg;
  const double declination = std::asin(std::sin(obliquity) * std::sin(ecl_lon));
  // Greenwich mean sidereal time (degrees), then the local hour angle.
  const double gmst = wrap360(280.46061837 + 360.98564736629 * n);
  const double hour_angle = wrap360(gmst + lon_deg - right_asc) * kDeg;
  const double lat = lat_deg * kDeg;
  double s = std::sin(lat) * std::sin(declination) +
             std::cos(lat) * std::cos(declination) * std::cos(hour_angle);
  s = s > 1.0 ? 1.0 : (s < -1.0 ? -1.0 : s);
  return std::asin(s) / kDeg;
}

bool nightWithHysteresis(double elevation_deg, bool was_night) {
  if (was_night) {
    return !(elevation_deg > kDayAboveDeg);
  }
  return elevation_deg < kNightBelowDeg;
}

}  // namespace services::sun
