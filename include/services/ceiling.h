#pragma once

#include <cstddef>
#include <cstdint>

#include "config.h"
#include "services/adsb_client.h"
#include "services/ceiling_parse.h"

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)

/**
 * Cloud awareness (look switch "Cloud awareness", 4C): the cloud base (ceiling) and
 * visibility at home, so the radar can show which planes you could actually see.
 *
 * Source: the METAR of the nearest reporting station, from the US Aviation Weather
 * Center (aviationweather.gov/api/data/metar, free, no key; many stations abroad too).
 * The first fetch asks for every station in a box of +-0.6 deg around the radar
 * center and keeps the nearest with a report under 2 h old; later fetches ask for
 * that station only, until the center moves or its report goes stale. With no
 * station, the cloud base is estimated from Open-Meteo's current conditions (the
 * weather service's request already carries cloud_cover_low, visibility and dew
 * point), marked as estimated.
 *
 * Fetches run on the shared HTTPS worker about every 20 minutes while the radar shows
 * and the switch is on (switch off = no fetches). A report older than 2 h counts as
 * unknown: nothing is faded, no alert changes, no sky line.
 */
namespace services::ceiling {

/** Call every loop: schedules fetches, applies finished ones, ages the report. */
void tick(bool radar_visible, bool wifi_up);

/** The report in use: switch on and a fresh METAR (or estimate). nullptr otherwise. */
const SkyReport* active();

/** Why this plane cannot be seen from the ground (above the cloud base, or beyond a
 *  low visibility), with the switch on and a fresh report; Hidden::No for planes on
 *  the ground or without an altitude, and whenever the sky is unknown. */
Hidden planeHiddenReason(const services::adsb::Aircraft& ac);
inline bool planeHidden(const services::adsb::Aircraft& ac) {
  return planeHiddenReason(ac) != Hidden::No;
}

/** The radar's sky line (see skyLineParts()), from the active report; km: visibility
 *  in km. False when there is nothing to show. */
bool skyLine(bool km, char* main, size_t main_len, char* vis, size_t vis_len);

/** Bumped whenever what active() says changes (new report, gone stale, switch flipped):
 *  the radar compares it to redraw its sky line and plane opacity. */
uint32_t revision();

}  // namespace services::ceiling

#endif  // FLIGHTSCNR_BOARD_WAVESHARE_P4_4C
