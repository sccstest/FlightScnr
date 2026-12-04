#pragma once

#include "services/adsb_client.h"

namespace services::alert {

/**
 * Quick-glance traffic class (radar icon color and per-class alerts).
 *  Military   — adsb.fi database military flag
 *  Helicopter — ADS-B emitter category A7, or a helicopter icon type
 *  Private    — light/small/glider/balloon or a single/twin prop / business-jet type,
 *               unless the callsign is an airline flight number (e.g. AAL576)
 *  Airline    — everything else (airliners, cargo, regional jets, unknown)
 */
enum class TrafficClass : uint8_t { Airline, Military, Helicopter, Private };
TrafficClass trafficClass(const services::adsb::Aircraft& ac);

/** Color radar icons by TrafficClass (default on for the 4C, off on the S3 boards). */
bool typeColorsEnabled();

/**
 * Predicted closest approach to the radar center (home): true when the aircraft will
 * pass within config::kAlertMaxMiles in the next kOverheadLeadSec, or is overhead now and
 * still closing. Straight-line from current track and ground speed; no altitude test.
 * Optional outputs (set whenever it is closing, even outside that distance): seconds
 * until closest approach and the predicted miss distance in miles.
 */
constexpr float kOverheadLeadSec = 180.0f;
bool approachingOverhead(const services::adsb::Aircraft& ac, float* t_sec = nullptr,
                         float* miss_mi = nullptr);

/** Every alert except an emergency squawk needs the alert zone (config::kAlertMaxMiles,
 *  config::kAlertMaxAltFt, airborne). On: class/watch alerts fire as soon as the plane
 *  is predicted to pass within that distance in the next kOverheadLeadSec. Off: when it
 *  is within that distance. Emergency squawks fire anywhere on the radar either way. */
bool alertOnApproachEnabled();
/** Alert for any plane in the alert zone about to pass overhead (yellow ring). */
bool overheadAnyEnabled();
void toggleAlertOnApproach();
void toggleOverheadAny();
void saveApproachFromForm(const char* approach_checkbox, const char* overhead_checkbox);
bool helicopterAlertEnabled();
bool privateAlertEnabled();

/** Hide airliners and cargo jets (TrafficClass::Airline) from the radar, the overhead
 *  sign, the detail list and Overhead (any). Special ones (military, emergency,
 *  notable, watch list) still show. */
bool airlinersHidden();
void toggleHideAirliners();
void saveHideAirlinersFromForm(const char* checkbox);
/** True when this aircraft should not be drawn or listed (hide filters applied). */
bool hiddenOnRadar(const services::adsb::Aircraft& ac);

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
/** A low plane passing overhead by the alert zone, whatever the alert switches:
 *  airborne, below config::kAlertMaxAltFt, and approachingOverhead() (within
 *  config::kAlertMaxMiles). *t_sec gets the seconds from its fix to the closest approach.
 *  For the radar's overhead moment (ui/overhead_moment). */
bool lowOverheadPass(const services::adsb::Aircraft& ac, float* t_sec);

/**
 * "Go outside and look" alarm for notable aircraft (services/notable_aircraft.h):
 * fires once per pass when one is in the alert zone (airborne, below
 * config::kAlertMaxAltFt, within config::kAlertMaxMiles now or predicted to pass that
 * close in the next kNotableLeadSec). Plays the Notable chime (alert sound on/off and
 * volume apply) and the magenta/gold ring.
 */
constexpr float kNotableLeadSec = 300.0f;
bool notableAlertEnabled();
void toggleNotableAlert();
void saveNotableFromForm(const char* checkbox);
/** Short radar-tag label (e.g. "Hurricane Hunter") when the alarm is on and ac is
 *  notable; nullptr otherwise. */
const char* notableTag(const services::adsb::Aircraft& ac);
/** Detail-screen label (e.g. "NOAA Hurricane Hunter"), same rules. */
const char* notableLabel(const services::adsb::Aircraft& ac);
#endif

/** On-device "Alerts" settings page toggles (persisted immediately). */
void toggleTypeColors();
void toggleMilitaryAlert();
void toggleEmergencyAlert();
void toggleHelicopterAlert();
void togglePrivateAlert();
/** Web settings form for the two new class alerts (checkbox "T" = on). */
void saveClassAlertsFromForm(const char* heli_checkbox, const char* private_checkbox,
                             const char* type_colors_checkbox);

void bootLoad();

/** Check aircraft list for new alert-worthy entries; fires buzzer if matched.
 *  Alerts on rising edge: an alert target on the radar enters the alert zone
 *  (config::kAlertMaxMiles / kAlertMaxAltFt; emergencies: the radar ring). Leaving it
 *  (with a little slack) or a range change clears memory so re-entry alerts again. */
void checkNewAircraft(const services::adsb::Aircraft* list, size_t count);

/** Call after the radar range changes so in-range alert aircraft can fire again. */
void notifyRangeChanged();

/** Call when returning to the radar screen so on-screen alert aircraft vibe again. */
void notifyRadarResumed();

/** True if this aircraft should be drawn with alert highlight on radar. */
bool isHighlighted(const services::adsb::Aircraft& ac);

/** Pulse phase for flashing alert icons (true = bright, false = dim). Cycles ~500ms. */
bool pulsePhase();

bool militaryAlertEnabled();
bool emergencyAlertEnabled();
bool hideNonAlertedEnabled();
bool watchCallsignsEnabled();
size_t watchCallsignCount();
bool watchTypesEnabled();
size_t watchTypeCount();
bool watchRegsEnabled();
size_t watchRegCount();

/** Comma-separated watch list for settings form (e.g. ACA739,UAL123). */
void watchCallsignsFormatted(char* out, size_t out_len);

/** Comma-separated ICAO type watch list (e.g. B738,A333). */
void watchTypesFormatted(char* out, size_t out_len);

/** Comma-separated registration / tail watch list (e.g. N2136U,CS-TPQ). */
void watchRegsFormatted(char* out, size_t out_len);

void saveFromForm(const char* mil_checkbox, const char* emrg_checkbox,
                  const char* hide_checkbox, const char* watch_callsigns,
                  bool update_watch_callsigns, const char* watch_types,
                  bool update_watch_types, const char* watch_regs,
                  bool update_watch_regs);

}  // namespace services::alert
