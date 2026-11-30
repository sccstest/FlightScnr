#pragma once

#include <cstdint>

/**
 * On/off switches for the radar's "premium" look and feel (4C). One place every
 * feature asks "am I on?", saved as one bitmask in NVS ("look" / "bits").
 *
 * Code that draws a feature checks enabled(); code that caches drawn results (the
 * background sprite, icon or tag caches) compares revision() with the value it last
 * built for and rebuilds when a switch has changed. Settings pages and the web page
 * call setEnabled(), which saves and bumps revision().
 *
 * New switches go at the end of Feature (before Count) so saved bitmasks keep their
 * meaning; add a label in look_prefs.cpp.
 */
namespace ui::look {

enum class Feature : uint8_t {
  SmoothMotion = 0,   ///< planes glide between polls (ui/plane_motion)
  PlaneShadows,       ///< soft drop shadow under plane icons
  TagHalos,           ///< soft glow behind tag text
  RimVignette,        ///< darkening toward the round edge
  MapTone,            ///< slightly muted light map
  ScreenTransitions,  ///< crossfades, slides, eased zoom (ui/screen_fx)
  TapRipple,          ///< ring where a tap lands
  PlaneFades,         ///< planes and tags fade in / out instead of popping
  IdleGlow,           ///< slow "you are here" pulse when the sky is empty
  AltitudeShadows,    ///< shadow offset / softness follows altitude
  OverheadMoment,     ///< a plane passing overhead gets a moment (grow, halo, look arrow)
  ClimbArrows,        ///< climb / descent arrow on tags
  RouteOnTags,        ///< "TPA > JFK" on tags when the route is known
  HeadingLines,       ///< short line ahead of each plane (about a minute of travel)
  Trails,             ///< fading track behind each plane
  DayNightMap,        ///< light map by day, dark map after sunset (needs a dark bake)
  Landmarks,          ///< small labels for nearby airports
  CloudAware,         ///< planes above the cloud base / beyond the visibility drawn faded,
                      ///< a sky line, no "go look" alerts for them (services/ceiling)
  Count
};

void bootLoad();

bool enabled(Feature f);
/** Saves to NVS and bumps revision(). No-op if unchanged. */
void setEnabled(Feature f, bool on);
void toggle(Feature f);

/** Short label for settings rows and the web page ("Plane shadows"). */
const char* label(Feature f);
/** Stable lowercase key for web forms ("plane_shadows"). */
const char* key(Feature f);

/** Bumped on every change: compare with the value a cache was built for. */
uint32_t revision();

}  // namespace ui::look
