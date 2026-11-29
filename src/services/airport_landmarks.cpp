#include "services/airport_landmarks.h"

#include <cstring>

#include "geo/flat_earth.h"

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
#include "data/airport_landmarks.h"
#endif

namespace services::landmarks {

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)

static_assert(sizeof(data::landmarks::Entry) == 12, "landmark Entry must be 12 bytes");

namespace {

/** First entry with latitude >= lat_e5 (the table is sorted by latitude). */
size_t lowerBound(int32_t lat_e5) {
  size_t lo = 0;
  size_t hi = data::landmarks::kCount;
  while (lo < hi) {
    const size_t mid = lo + (hi - lo) / 2;
    if (data::landmarks::kAirports[mid].lat_e5 < lat_e5) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  return lo;
}

/** a goes before b: higher rank, then nearer. */
bool before(const Nearby& a, const Nearby& b) {
  if (a.rank != b.rank) {
    return a.rank > b.rank;
  }
  return a.dist_km < b.dist_km;
}

}  // namespace

size_t collect(double lat, double lon, float radius_km, Nearby* out, size_t max_out) {
  if (out == nullptr || max_out == 0 || radius_km <= 0.0f) {
    return 0;
  }
  const double dlat = static_cast<double>(radius_km) / geo::kKmPerDegreeLatitude + 0.01;
  const int32_t lo_e5 = static_cast<int32_t>((lat - dlat) * 1e5);
  const int32_t hi_e5 = static_cast<int32_t>((lat + dlat) * 1e5);
  size_t n = 0;
  for (size_t i = lowerBound(lo_e5);
       i < data::landmarks::kCount && data::landmarks::kAirports[i].lat_e5 <= hi_e5; ++i) {
    const data::landmarks::Entry& e = data::landmarks::kAirports[i];
    Nearby c;
    memcpy(c.code, e.iata, 3);
    c.code[3] = '\0';
    c.rank = e.rank;
    geo::localOffsetKm(lat, lon, static_cast<float>(e.lat_e5 * 1e-5),
                       static_cast<float>(e.lon_e5 * 1e-5), &c.east_km, &c.north_km,
                       &c.dist_km);
    if (!(c.dist_km <= radius_km)) {
      continue;
    }
    // Insertion into the sorted output; a full list drops its last entry.
    size_t pos = n;
    while (pos > 0 && before(c, out[pos - 1])) {
      --pos;
    }
    if (pos >= max_out) {
      continue;
    }
    const size_t last = n < max_out ? n : max_out - 1;
    for (size_t k = last; k > pos; --k) {
      out[k] = out[k - 1];
    }
    out[pos] = c;
    if (n < max_out) {
      ++n;
    }
  }
  return n;
}

#else

size_t collect(double, double, float, Nearby*, size_t) { return 0; }

#endif

}  // namespace services::landmarks
