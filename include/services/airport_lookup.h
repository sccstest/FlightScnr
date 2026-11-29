#pragma once

#include <cstddef>

namespace services::airport {

/** Resolve airport code (ICAO or IATA) to city label from flash table (mwgg/Airports). */
bool lookupName(const char* code, char* out, size_t out_len);

/** Airport position (ICAO or IATA code) from the flash table, 0.01 degree precision. */
bool lookupLatLon(const char* code, float* lat, float* lon);

/** Normalize to 4-letter ICAO when possible (ICAO passthrough or IATA remap). */
bool normalizeRouteCode(const char* code, char* icao_out, size_t icao_len);

/** Code to show for a route end: the IATA code when the airport has one ("TPA"), else
 *  its ICAO code, else `code` as given. Scans the IATA table (~7k rows): cache it. */
bool displayRouteCode(const char* code, char* out, size_t out_len);

}  // namespace services::airport
