#pragma once

#include <cstddef>
#include <cstdint>

/**
 * Airports to label on the radar map (4C look switch "Airport labels"). Reads the
 * table made by tools/airport_landmarks_to_cpp.py: every airport with an IATA code,
 * with a rough importance from its name (international > military / regional >
 * other). Empty on the other boards.
 */
namespace services::landmarks {

struct Nearby {
  char code[4] = "";   // IATA, e.g. "TPA"
  uint8_t rank = 0;    // 3 international, 2 military / regional, 1 other
  float east_km = 0;   // offset from the given center (not rotated for facing)
  float north_km = 0;
  float dist_km = 0;
};

/**
 * Airports within radius_km of (lat, lon), most important first and nearest first
 * within a rank. Writes at most max_out; returns how many.
 */
size_t collect(double lat, double lon, float radius_km, Nearby* out, size_t max_out);

}  // namespace services::landmarks
