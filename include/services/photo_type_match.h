#pragma once

#include <cstddef>

namespace services::photo {

/**
 * Does a photo's caption name the aircraft type we expect?
 *
 * The photo sites look photos up by Mode S hex, and a US hex follows the N-number, not
 * the airframe: when a registration is reused, the hex can return a photo of the
 * earlier aircraft (N742PA, now a Piper PA-28, came back as a Pan Am 747). The caption
 * is the Planespotters photo link's slug ("n742pa-pan-am-boeing-747-121") or the
 * airport-data model ("1969 Boeing 747-121").
 *
 * `type_desc` is the type table's description of the ADS-B type, e.g. "Piper
 * PA-28-140/150/160/180". The photo passes when the caption names the maker (or a
 * maker that built or now owns the line: Aerospatiale / Eurocopter / Airbus
 * Helicopters ...), a model number ("pa28", "737", "sr22") or a model name of 5+
 * letters ("bonanza"). When either text is empty there is nothing to judge: pass.
 */
bool captionMatchesType(const char* caption, const char* type_desc);

/** The part of a Planespotters photo link that describes the photo:
 *  ".../photo/1876807/n742pa-pan-am-boeing-747-121?utm_source=api" ->
 *  "pan-am-boeing-747-121" (the registration token is dropped, since its digits could
 *  look like a model number). Empty when the link has no slug. */
void planespottersCaption(const char* link, char* out, size_t out_len);

}  // namespace services::photo
