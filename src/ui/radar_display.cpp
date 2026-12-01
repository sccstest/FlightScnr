#include "ui/radar_display.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "config.h"
#include "hardware/aa_raster.h"
#include "hardware/display.h"
#include "hardware/display_font.h"
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
#include "hardware/buzzer.h"
#endif
#include "hardware/panel.h"
#include "hardware/row_clip.h"
#include "ui/display_prefs.h"
#include "services/adsb_client.h"
#include "services/aircraft_alert.h"
#include "services/aircraft_type_lookup.h"
#include "services/ceiling.h"
#include "services/airport_landmarks.h"
#include "services/https_lock.h"
#include "services/radar_basemap.h"
#include "services/rain_radar.h"
#include "geo/flat_earth.h"
#include "services/map_center.h"
#include "services/off_hours.h"
#include "ui/aircraft_icon.h"
#include "ui/aircraft_symbol.h"
#include "ui/alert_flash.h"
#include "ui/label_layout.h"
#include "ui/look_prefs.h"
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
#include "ui/overhead_moment.h"
#include "ui/overhead_sign.h"
#endif
#include "ui/plane_motion.h"
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
#include "ui/plane_trails.h"
#endif
#include "ui/radar_accent.h"
#include "ui/radar_scale.h"
#include "ui/radar_theme.h"
#include "ui/screen_fx.h"
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
#include "services/airport_lookup.h"
#include "services/route_info.h"
#include "services/route_lookup.h"
#include "ui/sky_banner.h"
#include "ui/tag_extras.h"
#endif

#include "hardware/gfx_log.h"
#include "ui/ui_scale.h"
#include "util/big_static.h"

#include <esp_heap_caps.h>

namespace ui {
namespace radar {

uint16_t kColorBackground = 0x0000;
uint16_t kColorGrid = 0x0320;
uint16_t kColorSweep = 0x0320;
uint16_t kColorSweepTrail = 0x0320;
uint16_t kColorLabel = 0xFFFF;
uint16_t kColorAircraft = 0x001F;
uint16_t kColorTagType = 0x5DFF;
uint16_t kColorTagAltitudeAscend = 0x07FF;
uint16_t kColorTagAltitudeDescend = 0xF81F;
uint16_t kColorAlertMilitary = 0xFBE0;    // orange
uint16_t kColorAlertEmergency = 0xF800;   // red
uint16_t kColorTypeMilitary = 0xF800;
uint16_t kColorTypeHelicopter = 0x055F;
uint16_t kColorTypePrivate = 0xFFFF;

}  // namespace radar

namespace {

bool s_label_metrics_ready = false;
UiTextStyle s_cardinal_style = displayFontCardinal();
UiTextStyle s_scale_style = displayFontScale();
UiTextStyle s_tag_style = displayFontTag();

int s_scale_label_max_w = 0;
int s_scale_label_h = 0;

PlaneGfx* s_draw = &tft;
PlaneGfxSprite s_bg(&tft);
PlaneGfxSprite s_content(&tft);
bool s_bg_ready = false;
bool s_content_ready = false;
/** True after basemap upload/clear until background is rebuilt with the new map. */
bool s_basemap_bg_stale = false;

struct IntRect {
  int x = 0;
  int y = 0;
  int w = 0;
  int h = 0;

  IntRect() = default;
  IntRect(int x_in, int y_in, int w_in, int h_in) : x(x_in), y(y_in), w(w_in), h(h_in) {}
};

bool s_content_base_valid = false;
float s_display_sweep_deg = 0.0f;
unsigned long s_last_sweep_paint_ms = 0;
bool s_display_sweep_init = false;

/** Rects one plane's drawing is diffed by (see planeDirtyRects()): symbol, tag and
 *  (4C, overhead moment) the look arrow. */
constexpr int kMaxPlaneRects = 3;

struct CachedAircraftMarker {
  services::adsb::Aircraft plane{};
  int x = 0;
  int y = 0;
  bool beyond_dot = false;
  /** Tag box as resolved for this marker; empty when no tag is drawn. Stored
   *  rather than recomputed so a marker saved under an old layout still erases
   *  exactly where its text actually landed. */
  label_layout::Box tag_box{};
  /** How the marker looks, from its view: a plane that sits still but changes color,
   *  icon, highlight or tag text must still be pushed to the panel. */
  uint16_t color = 0;
  /** bit0 highlighted, bit1 notable, bit2 emergency, bits 3-6 overhead moment level */
  uint8_t look = 0;
  uint32_t text_hash = 0;  ///< both tag lines
  float disp_track = 0.0f;  ///< icon heading as drawn (eases between polls on the 4C)
  /** What the plane covered as drawn (planeDirtyRects()): when it changes, these are
   *  repainted, and the new marker's too. */
  IntRect rects[kMaxPlaneRects];
  uint8_t rect_count = 0;
  /** Opacity it was drawn at (4C plane fades; 255 elsewhere), and whether it is a
   *  fading-out ghost rather than a live plane (see "Plane fades"). */
  uint8_t alpha = 255;
  bool ghost = false;
};

static_assert(services::adsb::kMaxAircraft <= label_layout::kMaxTargets,
              "label_layout would silently drop tags for the extra aircraft");

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
/** Planes that left keep being drawn while they fade out (see "Plane fades"). */
constexpr size_t kMaxGhosts = services::adsb::kMaxAircraft;
/** Cloud awareness: opacity of a plane (and its tag) you could not see from the
 *  ground, about half, like a plane seen through thin cloud. */
constexpr uint8_t kCloudAlpha = 120;
#else
constexpr size_t kMaxGhosts = 0;
#endif
/** Markers per frame: every live plane, plus the fading-out ghosts. */
constexpr size_t kMaxMarkers = services::adsb::kMaxAircraft + kMaxGhosts;

using MarkerArray = CachedAircraftMarker[kMaxMarkers];
FS_BIG_STATIC(MarkerArray, s_prev_aircraft_markers)
#define s_prev_aircraft_markers FS_BIG_STATIC_REF(s_prev_aircraft_markers)
size_t s_prev_aircraft_marker_count = 0;
/** Scratch for ADS-B refresh — must not live on loopTask stack (~8 KB). */
FS_BIG_STATIC(MarkerArray, s_current_aircraft_markers)
#define s_current_aircraft_markers FS_BIG_STATIC_REF(s_current_aircraft_markers)
bool s_marker_prev_used[kMaxMarkers] = {};

#if defined(FLIGHTSCNR_SIM)
// --- Simulator self-checks -----------------------------------------------------------
// FLIGHTSCNR_SIM_SELFCHECK=1 (slow, sim only): every region rebuild is compared with a
// full one; in full rebuilds every item is checked to leave the pixels outside its
// rect alone (the bounds contract) and every cached tag against drawing it from
// scratch. A [selfcheck] summary every 10 s, and a line for each failure.
bool simSelfCheck() {
  static const bool on = getenv("FLIGHTSCNR_SIM_SELFCHECK") != nullptr;
  return on;
}
struct SelfCheckStats {
  uint32_t regions = 0;
  uint32_t region_bad = 0;
  uint32_t region_skipped = 0;  ///< alert pulse / ring blink flipped during the check
  uint32_t items = 0;
  uint32_t item_bad = 0;
  uint32_t tags = 0;
  uint32_t tag_bad = 0;
};
SelfCheckStats s_selfcheck;

void selfCheckReport() {
  static unsigned long s_last_ms = 0;
  const unsigned long now = millis();
  if (now - s_last_ms < 10000UL) {
    return;
  }
  s_last_ms = now;
  Serial.printf("[selfcheck] regions=%u bad=%u skipped=%u | items=%u outside_bounds=%u | "
                "tags=%u bad=%u\n",
                static_cast<unsigned>(s_selfcheck.regions),
                static_cast<unsigned>(s_selfcheck.region_bad),
                static_cast<unsigned>(s_selfcheck.region_skipped),
                static_cast<unsigned>(s_selfcheck.items),
                static_cast<unsigned>(s_selfcheck.item_bad),
                static_cast<unsigned>(s_selfcheck.tags),
                static_cast<unsigned>(s_selfcheck.tag_bad));
  s_selfcheck = SelfCheckStats{};
}
#endif

class DrawScope {
 public:
  explicit DrawScope(PlaneGfx& gfx) : prev_(s_draw) { s_draw = &gfx; }
  ~DrawScope() { s_draw = prev_; }

 private:
  PlaneGfx* prev_;
};

UiTextStyle pickTextSizeForHeight(int target_px, size_t lo, size_t hi) {
  return displayFontPickForHeight(tft, target_px, lo, hi);
}

void initLabelMetrics() {
  if (s_label_metrics_ready) {
    return;
  }

  s_cardinal_style = pickTextSizeForHeight(radar::kCardinalLabelHeightPx, 2, 5);
  const int cardinal_h = displayFontHeight(tft, s_cardinal_style);
  s_scale_style =
      pickTextSizeForHeight(cardinal_h - radar::kScaleBelowCardinalPx, 0, 3);
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  s_tag_style = displayFontTagLevel(0);
#else
  s_tag_style = pickTextSizeForHeight(radar::kAircraftTagLabelHeightPx, 2, 4);
#endif

  displayFontApply(tft, s_scale_style);
  s_scale_label_h = tft.fontHeight();
  s_scale_label_max_w = 0;
  char label[12];
  for (size_t i = 0; i < radar::kRangeMileOptionCount; ++i) {
    const float label_km =
        static_cast<float>(radar::kRangeMileOptions[i]) * radar::kStatuteMileKm;
    for (int ring = 1; ring <= radar::kRingCount; ++ring) {
      const float ring_km = label_km * static_cast<float>(ring) /
                            static_cast<float>(radar::kRingCount);
      for (int unit = 0; unit <= static_cast<int>(radar::DistanceUnit::NauticalMile);
           ++unit) {
        radar::formatScaleTag(label, sizeof(label), ring_km,
                              static_cast<radar::DistanceUnit>(unit));
        const int w = tft.textWidth(label);
        if (w > s_scale_label_max_w) {
          s_scale_label_max_w = w;
        }
      }
    }
  }

  s_label_metrics_ready = true;
}

void initPalette() {
  const radar::AccentRgb accent = radar::accentPalette();
  // What is shown now: on the 4C the day / night map puts a dark map under a light
  // stored style after sunset, and the dark palette goes with it.
  const bool light_map = services::basemap::lightMapShown();

  if (light_map) {
    // Cream chips for compass/scale text (avoid CRT-green “black” boxes on Positron).
    radar::kColorBackground = tft.color565(245, 245, 238);
    // Darken accent grid/labels for contrast on pale land/water tiles.
    auto darken = [](uint8_t c) -> uint8_t {
      return static_cast<uint8_t>((static_cast<unsigned>(c) * 20u) / 100u);
    };
    radar::kColorGrid =
        tft.color565(darken(accent.grid_r), darken(accent.grid_g), darken(accent.grid_b));
    radar::kColorLabel =
        tft.color565(darken(accent.label_r), darken(accent.label_g), darken(accent.label_b));
    // Warm amber washes out on Positron — use deep crimson for blips.
    radar::kColorAircraft = tft.color565(170, 28, 36);
    radar::kColorTagType = tft.color565(120, 70, 0);
    radar::kColorTagAltitudeAscend = tft.color565(0, 110, 140);
    radar::kColorTagAltitudeDescend = tft.color565(150, 0, 120);
    // Type colors on pale maps: darker versions of the same hues.
    radar::kColorTypeMilitary = tft.color565(205, 0, 0);
    radar::kColorTypeHelicopter = tft.color565(0, 80, 210);
    radar::kColorTypePrivate = tft.color565(25, 25, 25);
    if (services::alert::typeColorsEnabled()) {
      // Crimson is too close to the military red; airliners go deep amber instead.
      radar::kColorAircraft = tft.color565(165, 80, 0);
    }
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
    // Colour-blind-friendly (the owner is red-green colour blind): deep amber and red
    // were the same brown to him. Airliners go a lighter orange, military a much
    // darker red (and get corner brackets, see drawMilitaryBrackets), so they differ
    // by lightness. Checked with a Machado deuteranopia / protanopia simulation: every
    // pair of classes is at least ~21 dE2000 apart (was 1.6 for amber vs red).
    radar::kColorAircraft = tft.color565(195, 110, 0);
    radar::kColorTypeMilitary = tft.color565(135, 30, 0);
#endif
  } else {
    radar::kColorBackground = tft.color565(radar::kBgR, radar::kBgG, radar::kBgB);
    radar::kColorGrid = tft.color565(accent.grid_r, accent.grid_g, accent.grid_b);
    radar::kColorLabel = tft.color565(accent.label_r, accent.label_g, accent.label_b);
    radar::kColorAircraft =
        tft.color565(radar::kAircraftR, radar::kAircraftG, radar::kAircraftB);
    radar::kColorTagType =
        tft.color565(radar::kTagTypeR, radar::kTagTypeG, radar::kTagTypeB);
    radar::kColorTagAltitudeAscend =
        tft.color565(radar::kTagAltAscendR, radar::kTagAltAscendG, radar::kTagAltAscendB);
    radar::kColorTagAltitudeDescend = tft.color565(radar::kTagAltDescendR,
                                                   radar::kTagAltDescendG,
                                                   radar::kTagAltDescendB);
    radar::kColorTypeMilitary = tft.color565(255, 50, 40);
    radar::kColorTypeHelicopter = tft.color565(64, 170, 255);
    radar::kColorTypePrivate = tft.color565(235, 235, 235);
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
    // Colour-blind-friendly: golden yellow airliners against a deeper red military,
    // so the two differ by lightness, not by red vs green.
    radar::kColorAircraft = tft.color565(245, 200, 30);
    radar::kColorTypeMilitary = tft.color565(200, 40, 30);
#endif
  }
  // Sweep matches rings / crosshairs (same accent as the static grid).
  radar::kColorSweep = radar::kColorGrid;
  radar::kColorSweepTrail = radar::kColorGrid;
}

/** Treat small negative rates as level (cyan). */
constexpr int16_t kDescendRateThresholdFpm = -64;

void localOffsetFromCenter(float lat, float lon, float* dx_km, float* dy_km,
                           float* dist_km) {
  geo::localOffsetKm(services::map_center::latitude(), services::map_center::longitude(),
                     lat, lon, dx_km, dy_km, dist_km);
}

/** Rotate east/north so geographic facingDeg() maps to screen-up. */
void rotateEastNorthForFacing(float east_km, float north_km, float* out_east,
                              float* out_north) {
  // Facing rarely changes: keep its sin/cos instead of recomputing them for every
  // plane on every rebuild.
  static int s_cached_facing = -1;
  static float s_cos = 1.0f;
  static float s_sin = 0.0f;
  const int facing = static_cast<int>(radar::facingDeg());
  if (facing != s_cached_facing) {
    const float f = static_cast<float>(facing) * 3.14159265f / 180.0f;
    s_cos = cosf(f);
    s_sin = sinf(f);
    s_cached_facing = facing;
  }
  const float c = s_cos;
  const float s = s_sin;
  *out_east = east_km * c - north_km * s;
  *out_north = east_km * s + north_km * c;
}

/** Track/nose angle for drawing after facing rotation. */
float displayTrackDeg(float track_deg) {
  float t = track_deg - static_cast<float>(radar::facingDeg());
  while (t < 0.0f) {
    t += 360.0f;
  }
  while (t >= 360.0f) {
    t -= 360.0f;
  }
  return t;
}

float innerRingMaxKm() {
  const float outer_km = radar::scaleActive().label_km;
  return outer_km * (static_cast<float>(radar::kGridOuterRadius -
                                       radar::kAircraftInsideRingInsetPx) /
                     static_cast<float>(radar::kGridOuterRadius));
}

bool isInsideOuterRingKm(float dist_km) { return dist_km <= innerRingMaxKm(); }

int distSqFromCenter(int x, int y) {
  const int dx = x - radar::kCenterX;
  const int dy = y - radar::kCenterY;
  return dx * dx + dy * dy;
}

/** Icon color: amber airliners by default; with type colors on, military red,
 *  helicopters blue and private/GA white (darker versions on light maps). */
uint16_t aircraftBaseColor(const services::adsb::Aircraft& ac) {
  if (!services::alert::typeColorsEnabled()) {
    return radar::kColorAircraft;
  }
  switch (services::alert::trafficClass(ac)) {
    case services::alert::TrafficClass::Military:
      return radar::kColorTypeMilitary;
    case services::alert::TrafficClass::Helicopter:
      return radar::kColorTypeHelicopter;
    case services::alert::TrafficClass::Private:
      return radar::kColorTypePrivate;
    default:
      return radar::kColorAircraft;
  }
}

void applyTagStyle() { displayFontApply(*s_draw, s_tag_style); }

int aircraftSymbolHalfPx() {
  return std::max(aircraft_symbol::radiusPx(), radar::kAircraftIconRadiusPx);
}

/**
 * Tag text: maker on top, short model below ("Cessna" / "172 Skyhawk"). No tail
 * number or altitude: those are on the flight detail and the selected-plane banner.
 * Unknown type: the ICAO code, else the callsign, so a plane is never anonymous.
 * Notable aircraft show their friendly name ("Hurricane Hunter") as the second line.
 */
struct TagText {
  char line1[24] = "";
  char line2[32] = "";
  /** 4C extras (see ui/tag_extras.h): a climb (+1) / descent (-1) arrow drawn after
   *  line 1, and, when line 2 is a route ("TPA   JFK"), the origin's length, with the
   *  arrow drawn in the gap after it. Part of the tag cache key like the lines. */
  int8_t climb = 0;
  uint8_t route_split = 0;
};

TagText tagText(const services::adsb::Aircraft& plane, const char* notable_tag) {
  TagText t;
  if (!services::aircraft_type::formatMakeModel(plane.type, t.line1, sizeof(t.line1), t.line2,
                                                sizeof(t.line2))) {
    t.line1[0] = '\0';
    t.line2[0] = '\0';
    if (plane.type[0] != '\0') {
      services::aircraft_type::formatRadarTagLabel(plane.type, t.line1, sizeof(t.line1));
    } else if (plane.callsign[0] != '\0') {
      snprintf(t.line1, sizeof(t.line1), "%s", plane.callsign);
    }
    if (strcmp(plane.alt, "GND") == 0) {
      snprintf(t.line2, sizeof(t.line2), "ground");
    }
  }
  if (notable_tag != nullptr) {
    snprintf(t.line2, sizeof(t.line2), "%s", notable_tag);
  }
  if (t.line1[0] == '\0' && t.line2[0] != '\0') {
    snprintf(t.line1, sizeof(t.line1), "%s", t.line2);
    t.line2[0] = '\0';
  }
  return t;
}

/** FNV-1a of both lines, so a marker can tell its tag text changed. */
uint32_t tagTextHash(const TagText& t) {
  uint32_t h = 2166136261u;
  const char* const lines[] = {t.line1, t.line2};
  for (const char* s : lines) {
    for (; *s != '\0'; ++s) {
      h = (h ^ static_cast<uint8_t>(*s)) * 16777619u;
    }
    h = (h ^ 0xFFu) * 16777619u;  // line break: "AB"+"C" differs from "A"+"BC"
  }
  h = (h ^ static_cast<uint8_t>(t.climb)) * 16777619u;
  h = (h ^ t.route_split) * 16777619u;
  return h;
}

// Layout is measured against the panel, never the sprite currently being drawn
// into: the resolver caches on a signature built from these widths, so metrics
// that differed by target would re-solve (and jitter) on every rebuild.
int tagLineHeight() {
  displayFontApply(tft, s_tag_style);
  return tft.fontHeight();
}

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
// --- Tag extras: climb arrow and route (4C) -------------------------------------------
// What each plane's tag extras need across polls, by label key: the climb arrow's
// hysteresis state, and the route's display codes (the IATA lookup scans ~7k rows, so
// it runs only when the plane's route changes). Twice the most planes at once, so a
// plane that dropped out for a poll usually finds its entry again.

struct TagExtrasMemo {
  uint32_t key = 0;   ///< label key; 0 = free
  uint32_t seen = 0;  ///< refresh pass that last used it
  int8_t climb = 0;
  char origin_raw[5] = "";  ///< route as found (plane fields or RAM route cache)
  char dest_raw[5] = "";
  char origin_code[5] = "";  ///< as shown (IATA, else ICAO)
  char dest_code[5] = "";
};
constexpr size_t kTagExtrasMemoSize = 2 * services::adsb::kMaxAircraft;
using TagExtrasMemoArray = TagExtrasMemo[kTagExtrasMemoSize];
FS_BIG_STATIC(TagExtrasMemoArray, s_tag_extras_memo)
#define s_tag_extras_memo FS_BIG_STATIC_REF(s_tag_extras_memo)
uint32_t s_tag_extras_pass = 0;

TagExtrasMemo& tagExtrasMemoFor(uint32_t key) {
  TagExtrasMemo* victim = &s_tag_extras_memo[0];
  for (TagExtrasMemo& m : s_tag_extras_memo) {
    if (m.key == key && key != 0) {
      m.seen = s_tag_extras_pass;
      return m;
    }
    if (victim->key != 0 && (m.key == 0 || m.seen < victim->seen)) {
      victim = &m;
    }
  }
  *victim = TagExtrasMemo{};
  victim->key = key;
  victim->seen = s_tag_extras_pass;
  return *victim;
}

/** The plane's route ends, from its own fields or else the RAM route cache (what the
 *  flight detail already looked up this session: no network, no flash). */
bool tagRouteEnds(const services::adsb::Aircraft& p, const char** origin, const char** dest,
                  services::route::RouteInfo* scratch) {
  if (p.route_origin[0] != '\0' && p.route_dest[0] != '\0') {
    *origin = p.route_origin;
    *dest = p.route_dest;
    return true;
  }
  // Planes without a flight id carry their hex as the callsign: never in the cache.
  if (p.callsign[0] == '\0' || strcmp(p.callsign, p.hex) == 0 ||
      !services::route::peekRamRoute(p.callsign, scratch) || scratch->origin[0] == '\0' ||
      scratch->dest[0] == '\0') {
    return false;
  }
  *origin = scratch->origin;
  *dest = scratch->dest;
  return true;
}

/** Add the switched-on extras to a plane's tag text. Runs on every view refresh; the
 *  climb state only moves when the rate does (tag_extras::climbState()). */
void applyTagExtras(TagText* t, const services::adsb::Aircraft& p, uint32_t key, bool notable) {
  TagExtrasMemo& m = tagExtrasMemoFor(key);
  m.climb = tag_extras::climbState(m.climb, p.vert_rate_fpm,
                                   p.vert_rate_fpm != services::adsb::kVertRateUnknown,
                                   strcmp(p.alt, "GND") == 0);
  if (t->line1[0] == '\0') {
    return;
  }
  if (ui::look::enabled(ui::look::Feature::ClimbArrows)) {
    t->climb = m.climb;
  }
  // A notable plane keeps its friendly name ("Hurricane Hunter") on line 2.
  if (notable || !ui::look::enabled(ui::look::Feature::RouteOnTags)) {
    return;
  }
  const char* origin = nullptr;
  const char* dest = nullptr;
  services::route::RouteInfo cached;
  if (!tagRouteEnds(p, &origin, &dest, &cached)) {
    return;
  }
  if (strcmp(m.origin_raw, origin) != 0 || strcmp(m.dest_raw, dest) != 0) {
    snprintf(m.origin_raw, sizeof(m.origin_raw), "%s", origin);
    snprintf(m.dest_raw, sizeof(m.dest_raw), "%s", dest);
    services::airport::displayRouteCode(origin, m.origin_code, sizeof(m.origin_code));
    services::airport::displayRouteCode(dest, m.dest_code, sizeof(m.dest_code));
  }
  char line[sizeof(t->line2)];
  const uint8_t split = tag_extras::formatRoute(m.origin_code, m.dest_code, line, sizeof(line));
  if (split != 0) {
    memcpy(t->line2, line, sizeof(line));
    t->route_split = split;
  }
}
#endif

// --- Per-plane view cache --------------------------------------------------------
// Everything a rebuild needs per plane, worked out once per ADS-B poll (and after a
// settings or alert change) instead of on every rebuild: screen position, ring test,
// highlight, color, tag text, its widths and its resolved box. Before this, each
// rebuild parsed the type name 4x per plane, ran the alert match 3-4x and the
// double-precision flat-earth offset 8-10x.

struct PlaneView {
  uint16_t index = 0;        ///< into services::adsb::aircraftList()
  bool in_range = false;     ///< full symbol inside the outer ring
  bool beyond = false;       ///< small icon on the rim
  bool highlighted = false;  ///< blinks (alert classes, watch list, notable...)
  bool notable = false;
  bool emergency = false;
  bool military = false;     ///< type colors on and military: gets corner brackets (4C)
  bool tag_on_right = false;
  uint8_t tag_tier = label_layout::kTierHidden;
  uint8_t lines = 0;
  int16_t x = 0;
  int16_t y = 0;
  int16_t full_w = 0;
  int16_t short_w = 0;
  int32_t dist_sq = 0;
  float disp_track = 0.0f;
  int8_t motion_slot = -1;   ///< plane_motion slot when gliding, else -1
  /** Plane fades (4C): opacity as drawn now, and when it began to fade in. */
  uint8_t alpha = 255;
  /** Cloud awareness (4C): opacity for a plane you could not see from the ground
   *  (above the cloud base / beyond the visibility), 255 otherwise. Set when the view
   *  is built, drawn on top of `alpha` (drawnAlpha()). */
  uint8_t cloud = 255;
  uint32_t fade_start_ms = 0;
  uint32_t key = 0;          ///< identity (label key) this view was built for
  int8_t trail_slot = -1;    ///< plane_trails slot (4C), else -1
  /** Where it is drawn, east / north km from the map center (trails, 4C). */
  float east_km = 0.0f;
  float north_km = 0.0f;
  uint16_t base_color = 0;
  label_layout::Box tag_box{};  ///< empty when no tag is drawn
  TagText text;
  int16_t line_h = 0;  ///< tag line height (tag font)
  /** What the symbol (or rim icon) and the tag cover as drawn, relative to (x, y) and
   *  to the tag box corner; see "Plane parts and their bounds". 4C only. */
  aircraft_icon::Extent sym_ext{};
  aircraft_icon::Extent tag_ext{};
  /** Overhead moment (4C): level 0 (none) .. overhead_moment::kLevels, and the screen
   *  direction its look arrow points (0 = up, clockwise). */
  uint8_t moment = 0;
  float moment_arrow_deg = 0.0f;
};

using ViewArray = PlaneView[services::adsb::kMaxAircraft];
FS_BIG_STATIC(ViewArray, s_views)
#define s_views FS_BIG_STATIC_REF(s_views)
size_t s_view_count = 0;
/** Draw order, farthest from center first (closest lands on top). */
uint8_t s_dot_order[services::adsb::kMaxAircraft];
size_t s_dot_order_count = 0;
uint8_t s_sym_order[services::adsb::kMaxAircraft];
size_t s_sym_order_count = 0;
bool s_views_valid = false;
uint32_t s_views_sig = 0;

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
// --- Plane fades (look switch "Plane fades", 4C) -------------------------------------
// A plane that first shows up (first data, into the fetch radius, from the rim into
// the grid) fades in over kPlaneFadeMs instead of popping; one that goes (out of range,
// lost, hidden, cleared after an outage) fades out. Both kinds of change are found in
// refreshPlaneViews() by comparing the new views with the last ones by identity (label
// key) and kind (rim icon or full symbol): a plane crossing the ring so cross-fades its
// rim icon into its full symbol.
//
// A plane that went is kept as a ghost: its last view and its aircraft as drawn, frozen
// in place, drawn under the live planes until it has faded out. Ghosts are not in
// s_views, so nothing can select them, and the overhead sign and the tag layout never
// see them. If the plane comes back while its ghost fades, it fades in again from the
// ghost's opacity.
//
// Opacity is group opacity: a part (symbol with shadow and brackets, rim icon, tag with
// halo) is drawn as usual and then mixed with what was under it, so a faint plane never
// shows its shadow through its own wings. It applies inside the part's own rect only,
// so the bounds contract holds. The opacity of every view and ghost is set when the
// views are built or moved (refreshPlaneViews(), animatePlaneViews()), never while
// drawing, so a region rebuild draws exactly what a full one does. Fade frames ride the
// glide tick (glideTick()); the marker diff repaints a part whose opacity changed.
constexpr uint32_t kPlaneFadeMs = 450;

/** kPlaneFadeMs; the simulator stretches it with FLIGHTSCNR_SIM_SLOW_FADES=<ms> for
 *  screenshots mid-fade. */
uint32_t planeFadeMs() {
#if defined(FLIGHTSCNR_SIM)
  static const uint32_t ms = [] {
    const char* e = getenv("FLIGHTSCNR_SIM_SLOW_FADES");
    const long v = e != nullptr ? atol(e) : 0;
    return v > 0 ? static_cast<uint32_t>(v) : kPlaneFadeMs;
  }();
  return ms;
#else
  return kPlaneFadeMs;
#endif
}
constexpr uint32_t kFadeVisOne = 1024;  ///< fully visible, in fade "visibility" units

struct Ghost {
  PlaneView v;                     ///< as last drawn; v.alpha is its opacity now
  services::adsb::Aircraft plane;  ///< its aircraft then (the list has moved on)
  uint32_t start_ms = 0;           ///< when it began to fade out
  uint32_t from_vis = 0;           ///< visibility it started from (it may have been fading in)
};
using GhostArray = Ghost[kMaxGhosts];
FS_BIG_STATIC(GhostArray, s_ghosts)
#define s_ghosts FS_BIG_STATIC_REF(s_ghosts)
size_t s_ghost_count = 0;

/** The views and their aircraft as last built, for finding the planes that went. */
FS_BIG_STATIC(ViewArray, s_prev_views)
#define s_prev_views FS_BIG_STATIC_REF(s_prev_views)
using PlaneCopyArray = services::adsb::Aircraft[services::adsb::kMaxAircraft];
FS_BIG_STATIC(PlaneCopyArray, s_view_planes)
#define s_view_planes FS_BIG_STATIC_REF(s_view_planes)
FS_BIG_STATIC(PlaneCopyArray, s_prev_view_planes)
#define s_prev_view_planes FS_BIG_STATIC_REF(s_prev_view_planes)
/** s_view_planes holds the aircraft of this many views (built with fades on). */
size_t s_view_planes_count = 0;
/** Next view refresh shows every plane at once: no fade-ins, no ghosts (radar just
 *  shown, a look switch changed, the map frame changed). */
bool s_fade_seed = true;
uint32_t s_fade_frame_sig = 0;
/** Views still fading in (alpha < 255). */
size_t s_fading_in_count = 0;
/** [perf]: parts drawn faded and the time their save + blend took. */
uint32_t s_fade_parts = 0;
uint32_t s_fade_us = 0;

bool planeFadesOn() { return ui::look::enabled(ui::look::Feature::PlaneFades); }

/** True while a fade still moves: glide frames must keep coming. */
bool planeFadesAnimating() { return s_ghost_count > 0 || s_fading_in_count > 0; }

uint32_t fadeInVis(uint32_t start_ms, uint32_t now_ms) {
  const uint32_t el = now_ms - start_ms;
  return el >= planeFadeMs() ? kFadeVisOne : el * kFadeVisOne / planeFadeMs();
}

uint32_t ghostVis(const Ghost& g, uint32_t now_ms) {
  const uint32_t el = now_ms - g.start_ms;
  const uint32_t gone = el >= planeFadeMs() ? kFadeVisOne : el * kFadeVisOne / planeFadeMs();
  return gone >= g.from_vis ? 0 : g.from_vis - gone;
}

/** Visibility -> opacity, eased (smoothstep) so the start and end are gentle. */
uint8_t fadeAlpha(uint32_t vis) {
  if (vis >= kFadeVisOne) {
    return 255;
  }
  const uint32_t s2 = (vis * vis) >> 10;
  const uint32_t s3 = (s2 * vis) >> 10;
  const uint32_t e = 3 * s2 - 2 * s3;  // 0..1024
  return static_cast<uint8_t>(std::min<uint32_t>(254, (e * 255 + 512) >> 10));
}

/** Grow-only PSRAM scratch: the pixels under a part drawn faded. */
uint16_t* s_fade_under = nullptr;
size_t s_fade_under_cap = 0;

/**
 * Draw one plane part at `alpha` (group opacity) inside `bounds`: the pixels there are
 * kept, draw() paints the part as usual, then every pixel it changed is mixed back
 * toward what was there. draw() returns false having drawn nothing (a clipped draw that
 * cannot clip), and so does this. Straight-to-panel fallbacks draw it unfaded.
 */
template <typename DrawFn>
bool drawAtAlpha(const IntRect& bounds, uint8_t alpha, DrawFn&& draw) {
  if (alpha >= 255) {
    return draw();
  }
  uint16_t* fb = s_draw->framebuffer();
  if (fb == nullptr) {
    return draw();
  }
  if (alpha == 0) {
    return true;
  }
  const int fb_w = s_draw->framebufferWidth();
  const int fb_h = s_draw->framebufferHeight();
  const int x0 = std::max(0, bounds.x);
  const int y0 = std::max(0, bounds.y);
  const int x1 = std::min(fb_w, bounds.x + bounds.w);
  const int y1 = std::min(fb_h, bounds.y + bounds.h);
  if (x1 <= x0 || y1 <= y0) {
    return draw();
  }
  const int w = x1 - x0;
  const size_t n = static_cast<size_t>(w) * static_cast<size_t>(y1 - y0);
  if (n > s_fade_under_cap) {
    heap_caps_free(s_fade_under);
    const size_t want = std::max<size_t>(n, 16 * 1024);
    s_fade_under = static_cast<uint16_t*>(
        heap_caps_malloc(want * sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    s_fade_under_cap = s_fade_under != nullptr ? want : 0;
    if (s_fade_under == nullptr) {
      return draw();  // no memory: unfaded rather than not at all
    }
  }
  const uint32_t t0 = micros();
  for (int y = y0; y < y1; ++y) {
    memcpy(s_fade_under + static_cast<size_t>(y - y0) * w, fb + static_cast<size_t>(y) * fb_w + x0,
           static_cast<size_t>(w) * sizeof(uint16_t));
  }
  const uint32_t t_draw0 = micros();
  if (!draw()) {
    return false;
  }
  const uint32_t t_draw1 = micros();
  for (int y = y0; y < y1; ++y) {
    uint16_t* row = fb + static_cast<size_t>(y) * fb_w + x0;
    const uint16_t* under = s_fade_under + static_cast<size_t>(y - y0) * w;
    for (int x = 0; x < w; ++x) {
      if (row[x] != under[x]) {
        row[x] = hardware::aa::blend565(row[x], under[x], alpha);
      }
    }
  }
  ++s_fade_parts;
  s_fade_us += (t_draw0 - t0) + (micros() - t_draw1);
  return true;
}

/** Fade state follows the map frame: a new range, facing or center starts over. */
uint32_t fadeFrameSignature() {
  uint32_t h = 2166136261u;
  auto mix = [&h](const void* p, size_t len) {
    const uint8_t* b = static_cast<const uint8_t*>(p);
    for (size_t i = 0; i < len; ++i) {
      h = (h ^ b[i]) * 16777619u;
    }
  };
  const uint16_t facing = radar::facingDeg();
  const float label_km = radar::scaleActive().label_km;
  const double c[2] = {services::map_center::latitude(), services::map_center::longitude()};
  mix(&facing, sizeof(facing));
  mix(&label_km, sizeof(label_km));
  mix(c, sizeof(c));
  return h;
}

void removeGhost(size_t i) {
  // Keep the order: ghosts draw in the order they went.
  for (size_t j = i + 1; j < s_ghost_count; ++j) {
    s_ghosts[j - 1] = s_ghosts[j];
  }
  --s_ghost_count;
}

void addGhost(const PlaneView& v, const services::adsb::Aircraft& plane, uint32_t vis,
              uint32_t now_ms) {
  if (vis == 0) {
    return;
  }
  if (s_ghost_count >= kMaxGhosts) {
    removeGhost(0);  // the oldest goes at once (the marker diff erases it)
  }
  Ghost& g = s_ghosts[s_ghost_count++];
  g.v = v;
  g.v.motion_slot = -1;     // frozen where it was last drawn
  g.v.highlighted = false;  // the alert pulse only repaints live planes
  g.v.index = 0xFFFF;
  g.plane = plane;
  g.start_ms = now_ms;
  g.from_vis = vis;
  g.v.alpha = fadeAlpha(vis);
}

/** Ghost tags were measured with the tag font of their time: drop them when it changes. */
void dropGhostTags() {
  for (size_t i = 0; i < s_ghost_count; ++i) {
    s_ghosts[i].v.tag_box = label_layout::Box{};
    s_ghosts[i].v.tag_ext = aircraft_icon::Extent{};
  }
}

bool ghostSymbolsShown() {
  for (size_t i = 0; i < s_ghost_count; ++i) {
    if (!s_ghosts[i].v.beyond) {
      return true;
    }
  }
  return false;
}

/**
 * New views against the last ones (called at the end of refreshPlaneViews(), with the
 * last views in s_prev_views): carry each plane's fade-in on, start one for a plane that
 * is new (or picks up its ghost's), and turn every plane that went into a ghost.
 */
void applyPlaneFades(size_t prev_count, bool seed, uint32_t now_ms) {
  static bool prev_matched[services::adsb::kMaxAircraft];
  memset(prev_matched, 0, sizeof(prev_matched));
  s_fading_in_count = 0;
  for (size_t i = 0; i < s_view_count; ++i) {
    PlaneView& v = s_views[i];
    if (seed) {
      v.fade_start_ms = now_ms - planeFadeMs();
      v.alpha = 255;
      continue;
    }
    int found = -1;
    if (i < prev_count && !prev_matched[i] && s_prev_views[i].key == v.key &&
        s_prev_views[i].beyond == v.beyond) {
      found = static_cast<int>(i);
    }
    for (size_t p = 0; found < 0 && p < prev_count; ++p) {
      if (!prev_matched[p] && s_prev_views[p].key == v.key &&
          s_prev_views[p].beyond == v.beyond) {
        found = static_cast<int>(p);
      }
    }
    if (found >= 0) {
      prev_matched[found] = true;
      v.fade_start_ms = s_prev_views[found].fade_start_ms;
    } else {
      v.fade_start_ms = now_ms;
      for (size_t g = 0; g < s_ghost_count; ++g) {
        if (s_ghosts[g].v.key == v.key && s_ghosts[g].v.beyond == v.beyond) {
          // Back while it faded out: fade in again from where the ghost was.
          const uint32_t vis = ghostVis(s_ghosts[g], now_ms);
          v.fade_start_ms = now_ms - vis * planeFadeMs() / kFadeVisOne;
          removeGhost(g);
          break;
        }
      }
    }
    v.alpha = fadeAlpha(fadeInVis(v.fade_start_ms, now_ms));
    s_fading_in_count += v.alpha < 255 ? 1 : 0;
  }
  if (seed) {
    s_ghost_count = 0;
    return;
  }
  for (size_t p = 0; p < prev_count; ++p) {
    if (!prev_matched[p]) {
      addGhost(s_prev_views[p], s_prev_view_planes[p],
               fadeInVis(s_prev_views[p].fade_start_ms, now_ms), now_ms);
    }
  }
}

/** Glide frame: every fade one step on, finished ghosts dropped. True when anything
 *  drawn changed opacity or went. */
bool stepPlaneFades(uint32_t now_ms) {
  bool changed = false;
  if (s_fading_in_count > 0) {
    s_fading_in_count = 0;
    for (size_t i = 0; i < s_view_count; ++i) {
      PlaneView& v = s_views[i];
      if (v.alpha >= 255) {
        continue;
      }
      const uint8_t a = fadeAlpha(fadeInVis(v.fade_start_ms, now_ms));
      changed |= a != v.alpha;
      v.alpha = a;
      s_fading_in_count += a < 255 ? 1 : 0;
    }
  }
  for (size_t i = 0; i < s_ghost_count;) {
    const uint32_t vis = ghostVis(s_ghosts[i], now_ms);
    const uint8_t a = fadeAlpha(vis);
    if (vis == 0 || a == 0) {
      removeGhost(i);
      changed = true;
      continue;
    }
    changed |= a != s_ghosts[i].v.alpha;
    s_ghosts[i].v.alpha = a;
    ++i;
  }
  return changed;
}
#endif

/** Luma at or above this is a light map; tag ink switches to dark. */
constexpr uint8_t kTagLightBackgroundLuma = 140;

struct TagInk {
  uint16_t label = 0;
  uint16_t type = 0;
  uint16_t ascend = 0;
  uint16_t descend = 0;
};

TagInk tagInkForBackground(bool light_background) {
  TagInk ink;
  if (light_background) {
    ink.label = tft.color565(radar::kTagTextLightR, radar::kTagTextLightG, radar::kTagTextLightB);
    ink.type = tft.color565(radar::kTagTypeLightR, radar::kTagTypeLightG, radar::kTagTypeLightB);
    ink.ascend = tft.color565(radar::kTagAltAscendLightR, radar::kTagAltAscendLightG,
                              radar::kTagAltAscendLightB);
    ink.descend = tft.color565(radar::kTagAltDescendLightR, radar::kTagAltDescendLightG,
                               radar::kTagAltDescendLightB);
  } else {
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
    // Dark maps (night map, Dark Matter): the owner is red-green colour blind, and the
    // classic green name over amber type can read as one colour. Bright white over a
    // softer light blue tells the two lines apart by lightness and by blue vs white.
    ink.label = tft.color565(244, 247, 250);
    ink.type = tft.color565(140, 185, 235);
#else
    ink.label = tft.color565(radar::kTagTextDarkR, radar::kTagTextDarkG, radar::kTagTextDarkB);
    ink.type = tft.color565(radar::kTagTypeR, radar::kTagTypeG, radar::kTagTypeB);
#endif
    ink.ascend =
        tft.color565(radar::kTagAltAscendR, radar::kTagAltAscendG, radar::kTagAltAscendB);
    ink.descend = tft.color565(radar::kTagAltDescendR, radar::kTagAltDescendG,
                               radar::kTagAltDescendB);
  }
  return ink;
}

bool tagSitsOnLightBackground(const label_layout::Box& box) {
  uint8_t luma = 0;
  // Judge the map under the tag (background sprite), not what is already drawn
  // there: a region rebuild still has the old frame around it, and both kinds of
  // rebuild must pick the same ink.
  const PlaneGfx& src = s_bg_ready ? s_bg.gfx() : *s_draw;
  if (src.averageLuma(box.x, box.y, box.w, box.h, &luma)) {
    return luma >= kTagLightBackgroundLuma;
  }
  return services::basemap::lightMapShown();
}

[[maybe_unused]] uint16_t altitudeInk(const TagInk& ink, const services::adsb::Aircraft& plane) {
  if (strcmp(plane.alt, "GND") == 0) {
    return ink.type;
  }
  if (plane.vert_rate_fpm != services::adsb::kVertRateUnknown &&
      plane.vert_rate_fpm < kDescendRateThresholdFpm) {
    return ink.descend;
  }
  return ink.ascend;
}

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
// --- Tag extras: where the arrows go ----------------------------------------------------
// Both are drawn shapes with 4-bit coverage, blended in the tag ink like glyph pixels.
// Every place that draws, caches, halos or bounds a tag places them with
// tagExtrasLayout(), so all of those agree pixel for pixel. Order as drawn: line 1, its
// climb arrow, line 2, the route arrow.

/** Glyph metrics of the tag font the arrows scale with. */
tag_extras::Metrics tagExtrasMetrics(const AaFont* f) {
  tag_extras::Metrics m;
  if (f == nullptr) {
    return m;
  }
  auto glyph = [f](char c) -> const AaGlyph* {
    const uint8_t u = static_cast<uint8_t>(c);
    return u >= f->first && u <= f->last ? &f->glyph[u - f->first] : nullptr;
  };
  if (const AaGlyph* h = glyph('H')) {
    m.cap_h = -h->yOffset;
  }
  if (const AaGlyph* sp = glyph(' ')) {
    m.space_adv = sp->xAdvance;
  }
  return m;
}

/** Px from the top of a line's ink (where TopLeft / TopRight put y) to its baseline. */
int tagLineAscent(const AaFont* f, const char* text) {
  int asc = 0;
  for (const char* p = text; f != nullptr && *p != '\0'; ++p) {
    const uint8_t u = static_cast<uint8_t>(*p);
    if (u < f->first || u > f->last) {
      continue;
    }
    const AaGlyph& g = f->glyph[u - f->first];
    if (g.width > 0 && g.height > 0) {
      asc = std::max(asc, -static_cast<int>(g.yOffset));
    }
  }
  return asc;
}

struct TagExtrasLayout {
  int line1_dx = 0;  ///< added to line 1's anchor: a left tag's arrow takes the anchor side
  tag_extras::Shape climb;
  tag_extras::Shape route;
};

/** The arrows of v's tag with line 1 anchored at (ax, y) as drawTagForView() anchors
 *  it (line 2 at y + line_h). `g` has the tag style applied. */
TagExtrasLayout tagExtrasLayout(const PlaneGfx& g, const PlaneView& v, int ax, int y) {
  TagExtrasLayout out;
  const TagText& t = v.text;
  const AaFont* f = s_tag_style.font;
  if (f == nullptr || (t.climb == 0 && t.route_split == 0)) {
    return out;
  }
  const tag_extras::Metrics m = tagExtrasMetrics(f);
  if (t.climb != 0 && t.line1[0] != '\0') {
    // End of line 1: after the text on a right-hand tag, at the edge facing the plane
    // (text moved over) on a left-hand one.
    const int w1 = g.textWidth(t.line1);
    const int left = v.tag_on_right ? ax + w1 + tag_extras::climbGapPx(m)
                                    : ax - tag_extras::climbWidthPx(m);
    out.line1_dx = v.tag_on_right ? 0 : -tag_extras::climbExtraPx(m);
    out.climb = tag_extras::climbArrow(t.climb, left, y + tagLineAscent(f, t.line1), m);
  }
  if (t.route_split != 0 && v.tag_tier == label_layout::kTierFull && t.line2[0] != '\0') {
    char origin[sizeof(t.line2)];
    memcpy(origin, t.line2, t.route_split);
    origin[t.route_split] = '\0';
    const char* dest = t.line2 + t.route_split + tag_extras::kRouteGapLen;
    const int w2 = g.textWidth(t.line2);
    const int ink_left = v.tag_on_right ? ax : ax - w2;
    out.route = tag_extras::routeArrow(ink_left + g.textWidth(origin),
                                       ink_left + w2 - g.textWidth(dest),
                                       y + v.line_h + tagLineAscent(f, t.line2), m);
  }
  return out;
}

/** Line 1 width as laid out: the text plus its climb arrow. */
int tagLine1Width(const PlaneGfx& g, const TagText& t) {
  if (t.line1[0] == '\0') {
    return 0;
  }
  const int w = g.textWidth(t.line1);
  return t.climb != 0 ? w + tag_extras::climbExtraPx(tagExtrasMetrics(s_tag_style.font)) : w;
}

/** forEachPixel() into an 8-bit halo grid, max-combined like stringCoverage(). */
struct ShapeCoverage {
  uint8_t* mask;
  int w;
  int h;
};
void shapeCoveragePixel(void* ctx, int x, int y, uint8_t a4) {
  const ShapeCoverage* c = static_cast<const ShapeCoverage*>(ctx);
  if (x < 0 || y < 0 || x >= c->w || y >= c->h) {
    return;
  }
  uint8_t& d = c->mask[static_cast<size_t>(y) * c->w + x];
  d = std::max<uint8_t>(d, static_cast<uint8_t>(a4 * 17));
}

/** forEachPixel() blended into a framebuffer in one ink, clipped as drawString() is. */
struct ShapeBlend {
  uint16_t* fb;
  int w;
  int h;
  uint16_t ink;
};
void shapeBlendPixel(void* ctx, int x, int y, uint8_t a4) {
  const ShapeBlend* c = static_cast<const ShapeBlend*>(ctx);
  if (x < 0 || y < 0 || x >= c->w || y >= c->h) {
    return;
  }
  uint16_t& d = c->fb[static_cast<size_t>(y) * c->w + x];
  d = hardware::aa::blend565a4(c->ink, d, a4);
}

// --- Tag halo and cached tag rendering ------------------------------------------------
// A soft glow of the map's paper colour behind tag text (white on light maps, black
// on dark ones), like the labels on Google Maps: the text lifts off roads, water and
// grid lines under it without a boxy backing. The halo is the text coverage grown by
// a pixel and blurred, and stays within kTagHaloPad px around the tag box.
//
// Each tag's finished rendering is cached: the halo's alphas, then the text's 4-bit
// coverage in the order drawString() blends it, both as runs. The key is what those
// pixels depend on (text, tier, side, box size, line height, font); position and ink
// are applied when it is drawn. A gliding tag is so redrawn at its new spot over
// whatever map is under it, pixel for pixel what drawing it from scratch gives,
// without rasterizing glyphs or blurring the halo again.

constexpr int kTagHaloPad = 4;
constexpr uint32_t kTagHaloOpacityLight = 215;
constexpr uint32_t kTagHaloOpacityDark = 170;

/** One horizontal run of a cached tag, in its own pixels (origin: the tag box corner
 *  minus kTagHaloPad on both axes). Its alphas follow all the runs, in run order. */
struct TagRun {
  int16_t y;
  int16_t x0;
  uint16_t len;
  uint8_t line;  ///< text runs: 0 = first line's ink, 1 = second line's
  uint8_t pad;
};

struct TagRender {
  bool used = false;
  uint32_t stamp = 0;
  // Key.
  TagText text;
  uint8_t tier = 0;
  bool on_right = false;
  bool tabular = false;
  int16_t box_w = 0;
  int16_t box_h = 0;
  int16_t line_h = 0;
  const AaFont* font = nullptr;
  // Pixels: halo runs, then text runs, then the halo alphas (8-bit) and the text's
  // 4-bit coverage, one byte each, in one PSRAM block.
  uint16_t halo_runs = 0;
  uint16_t text_runs = 0;
  uint8_t* mem = nullptr;
  size_t cap = 0;
};
/** More than the most tags on screen at once (one per aircraft, plus a few fading-out
 *  ghosts), so a busy sky never evicts a tag it is still drawing. Entries ~100 B (PSRAM)
 *  plus ~5-10 KB of pixels, allocated as used. */
constexpr size_t kTagRenderCacheSize = services::adsb::kMaxAircraft + 24;
using TagRenderArray = TagRender[kTagRenderCacheSize];
FS_BIG_STATIC(TagRenderArray, s_tag_renders)
#define s_tag_renders FS_BIG_STATIC_REF(s_tag_renders)
uint32_t s_tag_render_clock = 0;
/** [perf] counters: tags drawn from the cache, and cache builds (with their cost). */
uint32_t s_tag_hits = 0;
uint32_t s_tag_builds = 0;
uint32_t s_tag_build_us = 0;

/** Grow-only PSRAM scratch for building one tag. */
struct TagScratch {
  uint8_t* data = nullptr;
  size_t cap = 0;
  bool reserve(size_t n) {
    if (n <= cap) {
      return true;
    }
    void* mem = heap_caps_realloc(data, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (mem == nullptr) {
      return false;
    }
    data = static_cast<uint8_t*>(mem);
    cap = n;
    return true;
  }
};
TagScratch s_tag_grid;  ///< halo: two w x h planes
TagScratch s_tag_text;  ///< text pixels as drawString() would blend them

struct TagTextPixel {
  int16_t x;
  int16_t y;
  uint8_t a4;
  uint8_t line;
};

struct TagTextCollect {
  uint8_t line = 0;
  size_t n = 0;
  bool overflow = false;
};

void collectTagTextPixel(void* ctx, int x, int y, uint8_t a4) {
  TagTextCollect* c = static_cast<TagTextCollect*>(ctx);
  const size_t need = (c->n + 1) * sizeof(TagTextPixel);
  if (c->overflow ||
      (need > s_tag_text.cap && !s_tag_text.reserve(std::max<size_t>(2 * need, 8192)))) {
    c->overflow = true;
    return;
  }
  reinterpret_cast<TagTextPixel*>(s_tag_text.data)[c->n++] =
      TagTextPixel{static_cast<int16_t>(x), static_cast<int16_t>(y), a4, c->line};
}

bool tagRenderMatches(const TagRender& e, const PlaneView& v) {
  return e.used && e.tier == v.tag_tier && e.on_right == v.tag_on_right &&
         e.box_w == v.tag_box.w && e.box_h == v.tag_box.h && e.line_h == v.line_h &&
         e.font == s_tag_style.font && e.tabular == s_tag_style.tabular &&
         e.text.climb == v.text.climb && e.text.route_split == v.text.route_split &&
         strcmp(e.text.line1, v.text.line1) == 0 && strcmp(e.text.line2, v.text.line2) == 0;
}

/** The halo's alphas for this view's tag, (box + 2 * kTagHaloPad) square, in
 *  s_tag_grid; s_draw has the tag style applied. Null when out of memory. */
const uint8_t* buildTagHaloGrid(const PlaneView& v) {
  const int w = v.tag_box.w + 2 * kTagHaloPad;
  const int h = v.tag_box.h + 2 * kTagHaloPad;
  if (w <= 0 || h <= 0 || w > 4096 || h > 4096) {
    return nullptr;
  }
  const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
  if (!s_tag_grid.reserve(2 * n)) {
    return nullptr;
  }
  uint8_t* a = s_tag_grid.data;
  uint8_t* b = s_tag_grid.data + n;
  memset(a, 0, n);
  // Same lines, datum and anchor as drawing the tag, in tag-render pixels.
  const TextDatum datum = v.tag_on_right ? TextDatum::TopLeft : TextDatum::TopRight;
  s_draw->setTextDatum(datum);
  const int ax = (v.tag_on_right ? 0 : v.tag_box.w) + kTagHaloPad;
  const TagText& text = v.text;
  const bool line2 = v.tag_tier == label_layout::kTierFull && text.line2[0] != '\0';
  const TagExtrasLayout extras = tagExtrasLayout(*s_draw, v, ax, kTagHaloPad);
  if (text.line1[0] != '\0') {
    s_draw->stringCoverage(text.line1, ax + extras.line1_dx, kTagHaloPad, a, w, h);
  }
  if (line2) {
    s_draw->stringCoverage(text.line2, ax, kTagHaloPad + v.line_h, a, w, h);
  }
  ShapeCoverage cover{a, w, h};
  tag_extras::forEachPixel(extras.climb, shapeCoveragePixel, &cover);
  tag_extras::forEachPixel(extras.route, shapeCoveragePixel, &cover);
  // Grow by one pixel (3x3 max), then blur twice: a solid rim right at the glyphs
  // that fades out over ~3 px.
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      uint8_t m = 0;
      for (int yy = std::max(0, y - 1); yy <= std::min(h - 1, y + 1); ++yy) {
        const uint8_t* row = a + static_cast<size_t>(yy) * w;
        for (int xx = std::max(0, x - 1); xx <= std::min(w - 1, x + 1); ++xx) {
          m = std::max(m, row[xx]);
        }
      }
      b[static_cast<size_t>(y) * w + x] = m;
    }
  }
  hardware::aa::boxBlur8(b, a, w, h, 1, true);
  hardware::aa::boxBlur8(a, b, w, h, 1, false);
  hardware::aa::boxBlur8(b, a, w, h, 1, true);
  hardware::aa::boxBlur8(a, b, w, h, 1, false);
  // Firm up the inner part so thin strokes get a full backing: alpha = 1.6 x blur.
  for (size_t i = 0; i < n; ++i) {
    a[i] = static_cast<uint8_t>(std::min<uint32_t>(255, (b[i] * 13u) >> 3));
  }
  return a;
}

/** Build `e` for this view's tag; s_draw has the tag style applied. False when out of
 *  memory (or a size beyond what a run can hold). */
bool buildTagRender(TagRender* e, const PlaneView& v) {
  const uint8_t* a = buildTagHaloGrid(v);
  if (a == nullptr) {
    return false;
  }
  const int w = v.tag_box.w + 2 * kTagHaloPad;
  const int h = v.tag_box.h + 2 * kTagHaloPad;
  const TextDatum datum = v.tag_on_right ? TextDatum::TopLeft : TextDatum::TopRight;
  const int ax = (v.tag_on_right ? 0 : v.tag_box.w) + kTagHaloPad;
  const TagText& text = v.text;
  const bool line2 = v.tag_tier == label_layout::kTierFull && text.line2[0] != '\0';

  // The text, pixel by pixel in drawString()'s order, and the arrows in the order
  // drawTagTextUncached() blends them.
  const TagExtrasLayout extras = tagExtrasLayout(*s_draw, v, ax, kTagHaloPad);
  TagTextCollect collect;
  if (text.line1[0] != '\0') {
    collect.line = 0;
    s_draw->forEachStringPixel(text.line1, ax + extras.line1_dx, kTagHaloPad, datum,
                               collectTagTextPixel, &collect);
    tag_extras::forEachPixel(extras.climb, collectTagTextPixel, &collect);
  }
  if (line2) {
    collect.line = 1;
    s_draw->forEachStringPixel(text.line2, ax, kTagHaloPad + v.line_h, datum,
                               collectTagTextPixel, &collect);
    tag_extras::forEachPixel(extras.route, collectTagTextPixel, &collect);
  }
  if (collect.overflow) {
    return false;
  }
  const TagTextPixel* tp = reinterpret_cast<const TagTextPixel*>(s_tag_text.data);

  // Count the runs, then write them and their alphas into one block.
  size_t halo_runs = 0;
  size_t halo_px = 0;
  for (int y = 0; y < h; ++y) {
    const uint8_t* row = a + static_cast<size_t>(y) * w;
    for (int x = 0; x < w; ++x) {
      if (row[x] != 0) {
        halo_runs += (x == 0 || row[x - 1] == 0) ? 1 : 0;
        ++halo_px;
      }
    }
  }
  auto continues = [&](size_t i) {
    return i > 0 && tp[i].y == tp[i - 1].y && tp[i].x == tp[i - 1].x + 1 &&
           tp[i].line == tp[i - 1].line;
  };
  size_t text_runs = 0;
  for (size_t i = 0; i < collect.n; ++i) {
    text_runs += continues(i) ? 0 : 1;
  }
  if (halo_runs > 0xFFFF || text_runs > 0xFFFF) {
    return false;
  }
  const size_t bytes = (halo_runs + text_runs) * sizeof(TagRun) + halo_px + collect.n;
  if (bytes > e->cap) {
    heap_caps_free(e->mem);
    e->mem = static_cast<uint8_t*>(
        heap_caps_malloc(bytes == 0 ? 1 : bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    e->cap = e->mem != nullptr ? bytes : 0;
    if (e->mem == nullptr) {
      return false;
    }
  }
  TagRun* runs = reinterpret_cast<TagRun*>(e->mem);
  uint8_t* alpha = e->mem + (halo_runs + text_runs) * sizeof(TagRun);
  size_t r = 0;
  for (int y = 0; y < h; ++y) {
    const uint8_t* row = a + static_cast<size_t>(y) * w;
    for (int x = 0; x < w; ++x) {
      if (row[x] == 0) {
        continue;
      }
      if (x == 0 || row[x - 1] == 0) {
        runs[r++] = TagRun{static_cast<int16_t>(y), static_cast<int16_t>(x), 0, 0, 0};
      }
      ++runs[r - 1].len;
      *alpha++ = row[x];
    }
  }
  for (size_t i = 0; i < collect.n; ++i) {
    if (!continues(i)) {
      runs[r++] = TagRun{tp[i].y, tp[i].x, 0, tp[i].line, 0};
    }
    ++runs[r - 1].len;
    *alpha++ = tp[i].a4;
  }
  e->text = v.text;
  e->tier = v.tag_tier;
  e->on_right = v.tag_on_right;
  e->tabular = s_tag_style.tabular;
  e->box_w = v.tag_box.w;
  e->box_h = v.tag_box.h;
  e->line_h = static_cast<int16_t>(v.line_h);
  e->font = s_tag_style.font;
  e->halo_runs = static_cast<uint16_t>(halo_runs);
  e->text_runs = static_cast<uint16_t>(text_runs);
  return true;
}

/** This view's cached tag, built on a miss (evicting the least recently used); null
 *  when it cannot be built. */
const TagRender* tagRenderFor(const PlaneView& v) {
  ++s_tag_render_clock;
  TagRender* victim = &s_tag_renders[0];
  for (TagRender& e : s_tag_renders) {
    if (tagRenderMatches(e, v)) {
      e.stamp = s_tag_render_clock;
      ++s_tag_hits;
      return &e;
    }
    if (!e.used) {
      if (victim->used) {
        victim = &e;
      }
    } else if (victim->used && e.stamp < victim->stamp) {
      victim = &e;
    }
  }
  const uint32_t t0 = micros();
  applyTagStyle();
  victim->used = false;
  // Line spacing as drawn must match the layout's (both come from the tag font).
  if (s_draw->fontHeight() != v.line_h || !buildTagRender(victim, v)) {
    return nullptr;
  }
  victim->used = true;
  victim->stamp = s_tag_render_clock;
  ++s_tag_builds;
  s_tag_build_us += micros() - t0;
  return victim;
}

/** Blend a cached tag into s_draw's framebuffer with its top-left run origin at
 *  (ox, oy): the halo, then the text, clipped to the framebuffer as drawString() is. */
void drawTagRender(const TagRender& e, int ox, int oy, uint16_t halo_color,
                   uint32_t halo_opacity, uint16_t ink1, uint16_t ink2,
                   const hardware::RowClip* clip) {
  uint16_t* fb = s_draw->framebuffer();
  const int fb_w = s_draw->framebufferWidth();
  const int fb_h = s_draw->framebufferHeight();
  const TagRun* runs = reinterpret_cast<const TagRun*>(e.mem);
  const uint8_t* alpha = e.mem + (e.halo_runs + e.text_runs) * sizeof(TagRun);
  const size_t total = static_cast<size_t>(e.halo_runs) + e.text_runs;
  hardware::ClipCursor cursor(clip);
  for (size_t i = 0; i < total; ++i) {
    const TagRun& r = runs[i];
    const uint8_t* ra = alpha;
    alpha += r.len;
    const int y = oy + r.y;
    if (y < 0 || y >= fb_h) {
      continue;
    }
    const int x_first = ox + r.x0;
    uint16_t* row = fb + static_cast<size_t>(y) * static_cast<size_t>(fb_w);
    const int x0 = std::max(0, x_first);
    const int x1 = std::min(fb_w, x_first + static_cast<int>(r.len));
    if (i < e.halo_runs) {
      cursor.run(y, x0, x1, [&](int a, int b) {
        for (int x = a; x < b; ++x) {
          row[x] =
              hardware::aa::blend565(halo_color, row[x], (ra[x - x_first] * halo_opacity) >> 8);
        }
      });
    } else {
      const uint16_t ink = r.line == 0 ? ink1 : ink2;
      cursor.run(y, x0, x1, [&](int a, int b) {
        for (int x = a; x < b; ++x) {
          row[x] = hardware::aa::blend565a4(ink, row[x], ra[x - x_first]);
        }
      });
    }
  }
}
#endif

/** The tag text, straight onto s_draw (no cache, no halo). */
void drawTagTextUncached(const PlaneView& v, uint16_t ink1, uint16_t ink2) {
  applyTagStyle();
  const int line_h = s_draw->fontHeight();
  // Text stays flush against the edge facing the symbol, so the ragged edge is
  // the one pointing away from the traffic it belongs to.
  const int anchor_x = v.tag_on_right ? v.tag_box.x : v.tag_box.x + v.tag_box.w;
  s_draw->setTextDatum(v.tag_on_right ? TextDatum::TopLeft : TextDatum::TopRight);
  const TagText& text = v.text;
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  // The arrows blend into the framebuffer (every 4C radar target has one).
  const TagExtrasLayout extras = tagExtrasLayout(*s_draw, v, anchor_x, v.tag_box.y);
  ShapeBlend blend{s_draw->framebuffer(), s_draw->framebufferWidth(),
                   s_draw->framebufferHeight(), ink1};
  const int line1_x = anchor_x + extras.line1_dx;
#else
  const int line1_x = anchor_x;
#endif
  if (text.line1[0] != '\0') {
    s_draw->setTextColor(ink1);
    s_draw->drawString(text.line1, line1_x, v.tag_box.y);
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
    if (blend.fb != nullptr) {
      tag_extras::forEachPixel(extras.climb, shapeBlendPixel, &blend);
    }
#endif
  }
  if (v.tag_tier != label_layout::kTierFull || text.line2[0] == '\0') {
    return;
  }
  s_draw->setTextColor(ink2);
  s_draw->drawString(text.line2, anchor_x, v.tag_box.y + line_h);
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  if (blend.fb != nullptr) {
    blend.ink = ink2;
    tag_extras::forEachPixel(extras.route, shapeBlendPixel, &blend);
  }
#endif
}

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C) && defined(FLIGHTSCNR_SIM)
/** Self-check reference: the tag as it was drawn before the cache (halo blended from
 *  its grid, then drawString()). */
void drawTagReference(const PlaneView& v, uint16_t halo_color, uint32_t opacity, uint16_t ink1,
                      uint16_t ink2) {
  applyTagStyle();
  s_draw->setTextDatum(v.tag_on_right ? TextDatum::TopLeft : TextDatum::TopRight);
  const uint8_t* halo = buildTagHaloGrid(v);
  if (halo != nullptr) {
    uint16_t* fb = s_draw->framebuffer();
    const int fb_w = s_draw->framebufferWidth();
    const int fb_h = s_draw->framebufferHeight();
    const int hw = v.tag_box.w + 2 * kTagHaloPad;
    const int hh = v.tag_box.h + 2 * kTagHaloPad;
    const int ox = v.tag_box.x - kTagHaloPad;
    const int oy = v.tag_box.y - kTagHaloPad;
    for (int y = std::max(0, -oy); y < std::min(hh, fb_h - oy); ++y) {
      const uint8_t* src = halo + static_cast<size_t>(y) * hw;
      uint16_t* dst = fb + static_cast<size_t>(oy + y) * fb_w + ox;
      for (int x = std::max(0, -ox); x < std::min(hw, fb_w - ox); ++x) {
        if (src[x] != 0) {
          dst[x] = hardware::aa::blend565(halo_color, dst[x], (src[x] * opacity) >> 8);
        }
      }
    }
  }
  drawTagTextUncached(v, ink1, ink2);
}

IntRect tagBounds(const PlaneView& v);

/** Self-check: draw the cached tag, and count the pixels that differ from drawing it
 *  from scratch (drawTagReference()) over the same background. */
void selfCheckCachedTag(const PlaneView& v, uint16_t halo_color, uint32_t opacity,
                        uint16_t ink1, uint16_t ink2) {
  const int fb_w = s_draw->framebufferWidth();
  const int fb_h = s_draw->framebufferHeight();
  const IntRect b = tagBounds(v);
  const int x0 = std::max(0, b.x - 16);
  const int y0 = std::max(0, b.y - 16);
  const int x1 = std::min(fb_w, b.x + b.w + 16);
  const int y1 = std::min(fb_h, b.y + b.h + 16);
  const int aw = x1 - x0;
  static uint16_t* saved = nullptr;
  static uint16_t* ref = nullptr;
  static size_t cap = 0;
  const size_t n = aw > 0 && y1 > y0 ? static_cast<size_t>(aw) * (y1 - y0) : 0;
  if (n > cap) {
    free(saved);
    free(ref);
    saved = static_cast<uint16_t*>(malloc(n * sizeof(uint16_t)));
    ref = static_cast<uint16_t*>(malloc(n * sizeof(uint16_t)));
    cap = n;
  }
  uint16_t* fb = s_draw->framebuffer();
  auto copy = [&](uint16_t* to, bool out) {
    for (int y = y0; y < y1; ++y) {
      uint16_t* area = to + static_cast<size_t>(y - y0) * aw;
      uint16_t* screen = fb + static_cast<size_t>(y) * fb_w + x0;
      memcpy(out ? area : screen, out ? screen : area, static_cast<size_t>(aw) * sizeof(uint16_t));
    }
  };
  copy(saved, true);
  drawTagReference(v, halo_color, opacity, ink1, ink2);
  copy(ref, true);
  copy(saved, false);
  const TagRender* r = tagRenderFor(v);
  if (r == nullptr) {
    return;
  }
  drawTagRender(*r, v.tag_box.x - kTagHaloPad, v.tag_box.y - kTagHaloPad, halo_color, opacity,
                ink1, ink2, nullptr);
  int bad = 0;
  for (int y = y0; y < y1; ++y) {
    for (int x = x0; x < x1; ++x) {
      const uint16_t want = ref[static_cast<size_t>(y - y0) * aw + (x - x0)];
      bad += want != fb[static_cast<size_t>(y) * fb_w + x] ? 1 : 0;
    }
  }
  ++s_selfcheck.tags;
  if (bad != 0) {
    ++s_selfcheck.tag_bad;
    Serial.printf("[selfcheck] tag '%s' / '%s': %d px differ from drawing it\n", v.text.line1,
                  v.text.line2, bad);
  }
}
#endif

/** Draw the tag; with a clip (region rebuilds) only what it lets through. False, having
 *  drawn nothing, when it cannot clip (no cached rendering): draw it unclipped then. */
bool drawTagForView(const PlaneView& v, const hardware::RowClip* clip = nullptr) {
  // Ink follows the map under the tag. A single color (no background) keeps
  // the glyph transparent so the basemap shows through instead of a solid chip.
  const bool light_bg = tagSitsOnLightBackground(v.tag_box);
  const TagInk ink = tagInkForBackground(light_bg);
  uint16_t type_ink = ink.type;
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  if (v.notable) {
    // Notable name in an ink no other tag line uses: gold on dark maps, crimson on
    // light maps.
    // (Dark maps: gold, since plain tag names are white there.)
    type_ink = light_bg ? tft.color565(190, 0, 60) : tft.color565(255, 205, 60);
  }
  if (s_draw->framebuffer() != nullptr) {
    const TagRender* r = tagRenderFor(v);
    if (r != nullptr) {
      const uint16_t halo_color = light_bg ? 0xFFFF : 0x0000;
      // "Tag glow" switch off: same cached runs, halo drawn at zero opacity (skipped).
      const uint32_t opacity = !ui::look::enabled(ui::look::Feature::TagHalos) ? 0u
                               : light_bg                                      ? kTagHaloOpacityLight
                                                                               : kTagHaloOpacityDark;
#if defined(FLIGHTSCNR_SIM)
      if (simSelfCheck() && clip == nullptr) {
        selfCheckCachedTag(v, halo_color, opacity, ink.label, type_ink);  // draws it too
        return true;
      }
#endif
      drawTagRender(*r, v.tag_box.x - kTagHaloPad, v.tag_box.y - kTagHaloPad, halo_color,
                    opacity, ink.label, type_ink, clip);
      return true;
    }
  }
#endif
  if (clip != nullptr) {
    return false;
  }
  drawTagTextUncached(v, ink.label, type_ink);
  return true;
}

/** Per aircraft-list index, filled by fillAircraftLabelKeys(). */
uint32_t s_aircraft_label_keys[services::adsb::kMaxAircraft];

/** Identity that survives the aircraft array being rebuilt on every poll. */
uint32_t aircraftLabelBaseKey(const services::adsb::Aircraft& plane) {
  char id[64];
  if (plane.hex[0] != '\0') {
    snprintf(id, sizeof(id), "h:%s", plane.hex);
  } else if (plane.registration[0] != '\0') {
    snprintf(id, sizeof(id), "r:%s", plane.registration);
  } else if (plane.callsign[0] != '\0') {
    snprintf(id, sizeof(id), "c:%s", plane.callsign);
  } else {
    // Coarse bucket so a tag stays put while an unidentified aircraft creeps.
    // Shared buckets are split in fillAircraftLabelKeys().
    snprintf(id, sizeof(id), "p:%.3f,%.3f", static_cast<double>(plane.lat),
             static_cast<double>(plane.lon));
  }
  return label_layout::hashKey(id);
}

void fillAircraftLabelKeys(const services::adsb::Aircraft* planes, size_t n) {
  if (planes == nullptr || n == 0) {
    return;
  }
  if (n > services::adsb::kMaxAircraft) {
    n = services::adsb::kMaxAircraft;
  }
  static int32_t sort_lat[services::adsb::kMaxAircraft];
  static int32_t sort_lon[services::adsb::kMaxAircraft];
  for (size_t i = 0; i < n; ++i) {
    s_aircraft_label_keys[i] = aircraftLabelBaseKey(planes[i]);
    sort_lat[i] = static_cast<int32_t>(lroundf(planes[i].lat * 100000.0f));
    sort_lon[i] = static_cast<int32_t>(lroundf(planes[i].lon * 100000.0f));
  }
  label_layout::uniquifyKeys(s_aircraft_label_keys, sort_lat, sort_lon, n);
}

bool linkBadgeBox(IntRect* out);
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
bool rainLabelRect(IntRect* out);
bool skyLineRect(IntRect* out);
bool muteIconShown();
IntRect muteIconRect();
#endif

void addBlocked(label_layout::Geometry* geom, int x, int y, int w, int h) {
  if (geom->blocked_count >= label_layout::kMaxBlocked || w <= 0 || h <= 0) {
    return;
  }
  // Field by field: Box has default member initializers, so it is not an
  // aggregate under the S3 toolchain's C++11 and `Box{x, y, w, h}` fails there.
  label_layout::Box& box = geom->blocked[geom->blocked_count++];
  box.x = static_cast<int16_t>(x);
  box.y = static_cast<int16_t>(y);
  box.w = static_cast<int16_t>(w);
  box.h = static_cast<int16_t>(h);
}

label_layout::Geometry labelGeometry() {
  label_layout::Geometry geom;
  geom.center_x = radar::kCenterX;
  geom.center_y = radar::kCenterY;
  geom.visible_radius = radar::kAircraftLabelVisibleRadiusPx;
  geom.symbol_half = static_cast<int16_t>(aircraftSymbolHalfPx());
  geom.gap = radar::kAircraftLabelGapPx;
  // Fixed overlays and labels no tag may cover: tags move off them, shrink or hide
  // rather than print over them or show through them.
  IntRect r;
  if (linkBadgeBox(&r)) {
    addBlocked(&geom, r.x, r.y, r.w, r.h);
  }
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  int bx = 0, by = 0, bw = 0, bh = 0;
  if (ui::sky::bannerBounds(&bx, &by, &bw, &bh)) {
    addBlocked(&geom, bx, by, bw, bh);
  }
  if (overheadSignBounds(&bx, &by, &bw, &bh)) {
    addBlocked(&geom, bx, by, bw, bh);
  }
  if (rainLabelRect(&r)) {
    addBlocked(&geom, r.x, r.y, r.w, r.h);
  }
  if (skyLineRect(&r)) {
    addBlocked(&geom, r.x, r.y, r.w, r.h);
  }
  if (muteIconShown()) {
    r = muteIconRect();
    addBlocked(&geom, r.x, r.y, r.w, r.h);
  }
#endif
  return geom;
}

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
// Busy sky: smaller tag text so more tags fit before the layout starts hiding them.
// Level 0 = normal, 1 = smaller, 2 = smallest. Hysteresis keeps a count hovering
// at a threshold from flipping the size every poll.
constexpr size_t kTagDenserAbove[] = {8, 14};  // go to level 1 / 2 above these
constexpr size_t kTagRoomierAt[] = {6, 11};    // back to level 0 / 1 at or below these
UiTextStyle s_tag_styles[3];
bool s_tag_styles_ready = false;
uint8_t s_tag_level = 0;

void updateTagDensity(size_t n) {
  if (!s_tag_styles_ready) {
    s_tag_styles[0] = displayFontTagLevel(0);  // 14 pt
    s_tag_styles[1] = displayFontTagLevel(1);  // 12 pt
    s_tag_styles[2] = displayFontTagLevel(2);  // 10 pt
    s_tag_styles_ready = true;
    Serial.printf("[radar] tag text heights: %d / %d / %d px\n",
                  displayFontHeight(tft, s_tag_styles[0]), displayFontHeight(tft, s_tag_styles[1]),
                  displayFontHeight(tft, s_tag_styles[2]));
  }
  uint8_t level = s_tag_level;
  while (level < 2 && n > kTagDenserAbove[level]) {
    ++level;
  }
  while (level > 0 && n <= kTagRoomierAt[level - 1]) {
    --level;
  }
  if (level == s_tag_level) {
    return;
  }
  Serial.printf("[radar] %u planes: tag text level %u -> %u\n", static_cast<unsigned>(n),
                static_cast<unsigned>(s_tag_level), static_cast<unsigned>(level));
  s_tag_level = level;
  s_tag_style = s_tag_styles[level];
  dropGhostTags();  // measured with the old font: they could not be drawn as measured
  // Every tag changes size: repaint the whole aircraft layer, not just moved markers.
  radarDisplayInvalidateAircraft();
}
#endif

/** Cheap fingerprint of everything the views are built from. A mismatch means the
 *  aircraft list or a setting changed without a full rebuild noticing. */
uint32_t viewsSignature() {
  uint32_t h = 2166136261u;
  auto mix = [&h](const void* p, size_t len) {
    const uint8_t* b = static_cast<const uint8_t*>(p);
    for (size_t i = 0; i < len; ++i) {
      h ^= b[i];
      h *= 16777619u;
    }
  };
  const size_t n = services::adsb::aircraftCount();
  const services::adsb::Aircraft* planes = services::adsb::aircraftList();
  mix(&n, sizeof(n));
  for (size_t i = 0; i < n && planes != nullptr; ++i) {
    const services::adsb::Aircraft& a = planes[i];
    mix(&a.lat, sizeof(a.lat));
    mix(&a.lon, sizeof(a.lon));
    mix(&a.track_deg, sizeof(a.track_deg));
    mix(a.hex, sizeof(a.hex));
    mix(a.type, sizeof(a.type));
    mix(a.alt, sizeof(a.alt));
    mix(a.callsign, sizeof(a.callsign));
    mix(a.squawk, sizeof(a.squawk));
    mix(a.category, sizeof(a.category));
    mix(&a.db_flags, sizeof(a.db_flags));
  }
  const uint16_t facing = radar::facingDeg();
  mix(&facing, sizeof(facing));
  const float label_km = radar::scaleActive().label_km;
  mix(&label_km, sizeof(label_km));
  const double clat = services::map_center::latitude();
  const double clon = services::map_center::longitude();
  mix(&clat, sizeof(clat));
  mix(&clon, sizeof(clon));
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  const uint32_t sky = services::ceiling::revision();  // which planes are in cloud
  mix(&sky, sizeof(sky));
#endif
  const uint8_t flags = (ui::displayPrefsHideBlipDetails() ? 1 : 0) |
                        (services::alert::typeColorsEnabled() ? 2 : 0);
  mix(&flags, sizeof(flags));
  // Areas no tag may cover (banner, sign, link badge, rain label, mute icon): when
  // one appears or goes, the tags must be placed again before anything is drawn.
  const label_layout::Geometry geom = labelGeometry();
  mix(&geom.blocked_count, sizeof(geom.blocked_count));
  for (uint8_t i = 0; i < geom.blocked_count; ++i) {
    const label_layout::Box& b = geom.blocked[i];
    const int16_t box[4] = {b.x, b.y, b.w, b.h};
    mix(box, sizeof(box));
  }
  return h;
}

void sortOrderFarFirst(uint8_t* order, size_t count) {
  for (size_t i = 1; i < count; ++i) {
    const uint8_t key = order[i];
    const int32_t key_d = s_views[key].dist_sq;
    size_t j = i;
    while (j > 0 && s_views[order[j - 1]].dist_sq < key_d) {
      order[j] = order[j - 1];
      --j;
    }
    order[j] = key;
  }
}

/** Radius of the ring the beyond-range rim icons sit on. */
int rimRadiusPx() {
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  return radar::kCenterX - aircraft_symbol::compactHalfPx() - ui::sc(3);
#else
  return radar::kCenterX - radar::kBeyondRingScreenMarginPx;
#endif
}

/** Screen position of a plane at east / north km from the map center: on the grid when
 *  `inside`, else on the rim along its bearing. The one formula for polls and glide
 *  frames, so both land on the same pixels. */
void planeScreenPos(float east_km, float north_km, bool inside, float px_per_km, int rim_r,
                    int16_t* x, int16_t* y) {
  float ex = 0.0f;
  float ny = 0.0f;
  rotateEastNorthForFacing(east_km, north_km, &ex, &ny);
  if (inside) {
    *x = static_cast<int16_t>(radar::kCenterX + static_cast<int>(lroundf(ex * px_per_km)));
    *y = static_cast<int16_t>(radar::kCenterY - static_cast<int>(lroundf(ny * px_per_km)));
    return;
  }
  // The whole small icon stays on the glass, on the rim along its bearing.
  const float angle_rad = atan2f(ex, ny);
  *x = static_cast<int16_t>(radar::kCenterX + static_cast<int>(lroundf(sinf(angle_rad) * rim_r)));
  *y = static_cast<int16_t>(radar::kCenterY - static_cast<int>(lroundf(cosf(angle_rad) * rim_r)));
}

/** Planes glide between polls (4C, unless switched off under Look): else each one
 *  jumps to its new fix once per poll, as on the S3 boards. */
bool smoothMotionOn() {
  return config::kRadarSmoothMotion && ui::look::enabled(ui::look::Feature::SmoothMotion);
}

/** Icon heading as drawn. Gliding planes snap it to the icon cache's 2-degree steps, so
 *  a heading that eases between polls only redraws when the icon really turns. */
float viewTrackDeg(float track_deg) {
  const float t = displayTrackDeg(track_deg);
  if (!smoothMotionOn()) {
    return t;
  }
  const float q = 2.0f * static_cast<float>(lroundf(t * 0.5f));
  return q >= 360.0f ? q - 360.0f : q;
}

/** What plane_motion's east / north are measured from: the map center. */
uint32_t motionFrameSignature() {
  const double c[2] = {services::map_center::latitude(), services::map_center::longitude()};
  uint32_t h = 2166136261u;
  const uint8_t* b = reinterpret_cast<const uint8_t*>(c);
  for (size_t i = 0; i < sizeof(c); ++i) {
    h = (h ^ b[i]) * 16777619u;
  }
  return h;
}

/** Ground vehicles and traffic on the ground hold still between polls. */
bool mayGlide(const services::adsb::Aircraft& p) {
  if (strcmp(p.alt, "GND") == 0) {
    return false;
  }
  const char* c = p.category;
  return !((c[0] == 'C' || c[0] == 'c') && (c[1] == '1' || c[1] == '2') && c[2] == '\0');
}

// Precise repaint on the 4C: exact bounds per plane part, a dirty rect per part, and
// partly covered parts drawn clipped (see "Plane parts and their bounds"). The S3
// boards keep their conservative boxes and save / restore clipping.
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
constexpr bool kPreciseRepaint = true;
#else
constexpr bool kPreciseRepaint = false;
#endif

int symbolBoundHalfPx();

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
/** drawMilitaryBrackets() geometry: corners at +-half from the center, strokes of half
 *  width hw and length leg. scale_pct follows an icon grown by its overhead moment. */
struct BracketGeom {
  float hw;
  int half;
  int leg;
};

BracketGeom militaryBracketGeom(int scale_pct = 100) {
  const float hw = ui::scf(1.1f);
  const int stroke = static_cast<int>(ceilf(hw)) + 1;
  const int half = std::min(aircraftSymbolHalfPx() + ui::sc(3), symbolBoundHalfPx() - stroke);
  return BracketGeom{hw, scale_pct == 100 ? half : (half * scale_pct + 50) / 100, ui::sc(8)};
}

// --- Overhead moment (ui/overhead_moment) ---------------------------------------------
// A low plane passing nearly over home grows, gets a soft light halo, and a small arrow
// just inside the scope's edge (inside the alert ring's band, which stays as it is)
// points the way to look. The grown icon and its halo are the symbol part (inside
// sym_ext; the halos are painted in a pass of their own before any plane, so they
// light the map, not the neighbours); the arrow is a third plane part
// (momentArrowRect()). All of it steps with the moment's level (marker look bits).

IntRect clampRectToScreen(IntRect r);

bool momentOn() { return ui::look::enabled(ui::look::Feature::OverheadMoment); }

/** Halo radius at a moment level: the grown icon's half side plus a soft margin. */
int momentHaloRadius(uint8_t level) {
  const int side =
      (aircraft_symbol::fullSidePx() * overhead_moment::scalePct(level) + 50) / 100;
  return side / 2 + ui::sc(16);
}

/** Look arrow: a slim triangle pointing out from the center, its tip just inside the
 *  alert ring's band (or pulled in clear of the overhead sign and the sky banner).
 *  Vertices, incenter and inradius, for one direction. */
struct ArrowGeom {
  float x[3];
  float y[3];
  float ix;
  float iy;
  float r_in;
};

/** Dark outline around the arrow's light core, px (reads on light and dark maps). */
constexpr float kArrowOutlinePx = 2.5f;

ArrowGeom arrowGeomAt(float deg, float tip_r) {
  const float len = static_cast<float>(ui::sc(12));
  const float half_w = ui::scf(6.0f);
  const float rad = deg * 0.01745329252f;
  const float dx = sinf(rad);  // out from the center
  const float dy = -cosf(rad);
  const float px = -dy;  // across
  const float py = dx;
  const float cx = static_cast<float>(radar::kCenterX);
  const float cy = static_cast<float>(radar::kCenterY);
  ArrowGeom g{};
  g.x[0] = cx + dx * tip_r;
  g.y[0] = cy + dy * tip_r;
  const float bx = cx + dx * (tip_r - len);
  const float by = cy + dy * (tip_r - len);
  g.x[1] = bx + px * half_w;
  g.y[1] = by + py * half_w;
  g.x[2] = bx - px * half_w;
  g.y[2] = by - py * half_w;
  // Incenter: vertices weighted by the opposite sides' lengths.
  const float a = hypotf(g.x[1] - g.x[2], g.y[1] - g.y[2]);
  const float b = hypotf(g.x[0] - g.x[2], g.y[0] - g.y[2]);
  const float c = hypotf(g.x[0] - g.x[1], g.y[0] - g.y[1]);
  const float per = a + b + c;
  g.ix = (a * g.x[0] + b * g.x[1] + c * g.x[2]) / per;
  g.iy = (a * g.y[0] + b * g.y[1] + c * g.y[2]) / per;
  const float s = per * 0.5f;
  g.r_in = sqrtf((s - a) * (s - b) * (s - c) / s);
  return g;
}

/** Every pixel the arrow can touch: the triangle grown by its outline and the half
 *  pixel of smoothing (growing a triangle by d scales it about its incenter by
 *  (r_in + d) / r_in), plus a pixel. */
IntRect arrowRectOf(const ArrowGeom& g) {
  const float k = (g.r_in + kArrowOutlinePx + 0.5f) / g.r_in;
  float x0 = 1e9f;
  float y0 = 1e9f;
  float x1 = -1e9f;
  float y1 = -1e9f;
  for (int i = 0; i < 3; ++i) {
    const float x = g.ix + (g.x[i] - g.ix) * k;
    const float y = g.iy + (g.y[i] - g.iy) * k;
    x0 = std::min(x0, x);
    y0 = std::min(y0, y);
    x1 = std::max(x1, x);
    y1 = std::max(y1, y);
  }
  const int l = static_cast<int>(floorf(x0)) - 1;
  const int t = static_cast<int>(floorf(y0)) - 1;
  const int r = static_cast<int>(ceilf(x1)) + 2;
  const int b = static_cast<int>(ceilf(y1)) + 2;
  return IntRect(l, t, r - l, b - t);
}

/** The arrow for a direction as drawn now: at the edge, unless that lands on the
 *  overhead sign's band or the sky banner; then moved in along its direction until it
 *  is clear of them (the sign already names the plane, and an arrow on its bar would
 *  read as a "more" mark). */
ArrowGeom momentArrowGeom(float deg) {
  int ro = 0;
  int ri = 0;
  alertFlashRingRadii(&ro, &ri);
  IntRect avoid[2];
  int n_avoid = 0;
  IntRect band;
  if (overheadSignBounds(&band.x, &band.y, &band.w, &band.h)) {
    avoid[n_avoid++] = band;
  }
  IntRect banner;
  IntRect marker;
  if (ui::sky::overlayDrawBounds(&banner.x, &banner.y, &banner.w, &banner.h, &marker.x,
                                 &marker.y, &marker.w, &marker.h) &&
      banner.w > 0 && banner.h > 0) {
    avoid[n_avoid++] = banner;
  }
  const int gap = ui::sc(4);
  const float min_r = static_cast<float>(ui::sc(60));
  float tip_r = static_cast<float>(ri - ui::sc(5));
  for (;;) {
    const ArrowGeom g = arrowGeomAt(deg, tip_r);
    const IntRect r = arrowRectOf(g);
    bool clear = true;
    for (int i = 0; i < n_avoid && clear; ++i) {
      const IntRect& a = avoid[i];
      clear = r.x + r.w + gap <= a.x || a.x + a.w + gap <= r.x || r.y + r.h + gap <= a.y ||
              a.y + a.h + gap <= r.y;
    }
    if (clear || tip_r <= min_r) {
      return g;
    }
    tip_r -= 2.0f;
  }
}

IntRect momentArrowRect(float deg) { return arrowRectOf(momentArrowGeom(deg)); }

/** The look arrow at a moment level (fades in and out with it). Coverage per pixel from
 *  the distance to the triangle's edges, so it clips like the icons. False (nothing
 *  drawn) without a RAM target. */
bool drawMomentArrow(float deg, uint8_t level, const hardware::RowClip* clip) {
  uint16_t* fb = s_draw->framebuffer();
  if (fb == nullptr || level == 0) {
    return fb != nullptr || clip == nullptr;
  }
  const int fb_w = s_draw->framebufferWidth();
  const int fb_h = s_draw->framebufferHeight();
  const ArrowGeom g = momentArrowGeom(deg);
  // Inward unit normal and offset of each edge: d = nx * x + ny * y + c >= 0 inside.
  float nx[3];
  float ny[3];
  float nc[3];
  for (int i = 0; i < 3; ++i) {
    const int j = (i + 1) % 3;
    float ex = g.x[j] - g.x[i];
    float ey = g.y[j] - g.y[i];
    const float len = hypotf(ex, ey);
    ex /= len;
    ey /= len;
    nx[i] = -ey;
    ny[i] = ex;
    if (nx[i] * (g.ix - g.x[i]) + ny[i] * (g.iy - g.y[i]) < 0.0f) {
      nx[i] = -nx[i];
      ny[i] = -ny[i];
    }
    nc[i] = -(nx[i] * g.x[i] + ny[i] * g.y[i]);
  }
  static const uint16_t kLight = tft.color565(250, 250, 246);
  static const uint16_t kDark = tft.color565(22, 28, 38);
  const float fade = static_cast<float>(level) / static_cast<float>(overhead_moment::kLevels);
  const float dark_a = 230.0f * fade;
  const float light_a = 255.0f * fade;
  const IntRect r = clampRectToScreen(momentArrowRect(deg));
  hardware::ClipCursor cursor(clip);
  for (int y = r.y; y < r.y + r.h && y < fb_h; ++y) {
    if (y < 0) {
      continue;
    }
    uint16_t* row = fb + static_cast<size_t>(y) * static_cast<size_t>(fb_w);
    const float fy = static_cast<float>(y);
    cursor.run(y, std::max(0, r.x), std::min(fb_w, r.x + r.w), [&](int x0, int x1) {
      for (int x = x0; x < x1; ++x) {
        const float fx = static_cast<float>(x);
        float m = nx[0] * fx + ny[0] * fy + nc[0];
        m = std::min(m, nx[1] * fx + ny[1] * fy + nc[1]);
        m = std::min(m, nx[2] * fx + ny[2] * fy + nc[2]);
        const float outer = m + kArrowOutlinePx + 0.5f;
        if (outer <= 0.0f) {
          continue;
        }
        const float inner = std::min(1.0f, std::max(0.0f, m + 0.5f));
        const float cover = std::min(1.0f, outer);
        uint16_t px = hardware::aa::blend565(kDark, row[x], static_cast<uint32_t>(cover * dark_a));
        if (inner > 0.0f) {
          px = hardware::aa::blend565(kLight, px, static_cast<uint32_t>(inner * light_a));
        }
        row[x] = px;
      }
    });
  }
  return true;
}

/** Soft light halo under a plane's icon during its moment: brightest at the center,
 *  fading to nothing at momentHaloRadius(). Clips like the icons. False (nothing drawn)
 *  without a RAM target. */
bool drawMomentHalo(int cx, int cy, uint8_t level, const hardware::RowClip* clip) {
  uint16_t* fb = s_draw->framebuffer();
  if (fb == nullptr || level == 0) {
    return fb != nullptr || clip == nullptr;
  }
  const int fb_w = s_draw->framebufferWidth();
  const int fb_h = s_draw->framebufferHeight();
  const int rad = momentHaloRadius(level);
  const float r2 = static_cast<float>(rad * rad);
  const float inv_r2 = 1.0f / r2;
  static const uint16_t kHalo = tft.color565(255, 251, 240);
  // Peak opacity at the center (under the icon), rising with the level.
  const float peak =
      200.0f * static_cast<float>(level) / static_cast<float>(overhead_moment::kLevels);
  hardware::ClipCursor cursor(clip);
  for (int dy = -rad; dy <= rad; ++dy) {
    const int y = cy + dy;
    if (y < 0 || y >= fb_h) {
      continue;
    }
    const float dy2 = static_cast<float>(dy * dy);
    const int half = static_cast<int>(sqrtf(std::max(0.0f, r2 - dy2)));
    uint16_t* row = fb + static_cast<size_t>(y) * static_cast<size_t>(fb_w);
    cursor.run(y, std::max(0, cx - half), std::min(fb_w, cx + half + 1), [&](int x0, int x1) {
      for (int x = x0; x < x1; ++x) {
        const float dx = static_cast<float>(x - cx);
        const float q = 1.0f - (dx * dx + dy2) * inv_r2;
        if (q <= 0.0f) {
          continue;
        }
        // q^1.5: soft toward the rim, still bright where it shows around the icon.
        row[x] = hardware::aa::blend565(kHalo, row[x], static_cast<uint32_t>(peak * q * sqrtf(q)));
      }
    });
  }
  return true;
}
#endif

aircraft_icon::Extent unionExtent(const aircraft_icon::Extent& a, const aircraft_icon::Extent& b) {
  return aircraft_icon::Extent{std::min(a.x0, b.x0), std::min(a.y0, b.y0), std::max(a.x1, b.x1),
                               std::max(a.y1, b.y1)};
}

/** v.sym_ext for the symbol as drawn now: the rim icon, or the full icon plus (4C) the
 *  military brackets. Runs when the view is built and whenever its icon turns. */
void setSymbolExtent(PlaneView& v, const services::adsb::Aircraft& p) {
  if (!kPreciseRepaint) {
    return;
  }
  if (v.beyond) {
    v.sym_ext = aircraft_symbol::compactExtent(v.disp_track, &p);
    return;
  }
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  v.sym_ext =
      aircraft_symbol::fullExtent(v.disp_track, &p, overhead_moment::scalePct(v.moment));
  if (v.moment > 0) {
    const int16_t r = static_cast<int16_t>(momentHaloRadius(v.moment) + 1);
    v.sym_ext = unionExtent(v.sym_ext, aircraft_icon::Extent{static_cast<int16_t>(-r),
                                                             static_cast<int16_t>(-r),
                                                             static_cast<int16_t>(r + 1),
                                                             static_cast<int16_t>(r + 1)});
  }
#else
  v.sym_ext = aircraft_symbol::fullExtent(v.disp_track, &p);
#endif
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  if (v.military) {
    // Strokes reach hw (plus a smoothed edge pixel) past the corners.
    const BracketGeom g = militaryBracketGeom(overhead_moment::scalePct(v.moment));
    const int16_t r = static_cast<int16_t>(g.half + static_cast<int>(ceilf(g.hw)) + 2);
    v.sym_ext = unionExtent(v.sym_ext, aircraft_icon::Extent{static_cast<int16_t>(-r),
                                                             static_cast<int16_t>(-r),
                                                             static_cast<int16_t>(r + 1),
                                                             static_cast<int16_t>(r + 1)});
  }
#endif
}

/** v.tag_ext for its placed tag: the halo's grid (4C) and every glyph cell of the
 *  lines drawn, measured with the tag font as drawTagForView() places them. */
void setTagExtent(PlaneView& v) {
  v.tag_ext = aircraft_icon::Extent{};
  if (!kPreciseRepaint || v.tag_box.empty()) {
    return;
  }
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  const int pad = kTagHaloPad;
#else
  const int pad = 0;
#endif
  aircraft_icon::Extent e{static_cast<int16_t>(-pad), static_cast<int16_t>(-pad),
                          static_cast<int16_t>(v.tag_box.w + pad),
                          static_cast<int16_t>(v.tag_box.h + pad)};
  displayFontApply(tft, s_tag_style);
  const TextDatum datum = v.tag_on_right ? TextDatum::TopLeft : TextDatum::TopRight;
  const int ax = v.tag_on_right ? 0 : v.tag_box.w;
  auto add = [&](const char* text, int dx, int y) {
    aircraft_icon::Extent ink{};
    if (tft.stringInkBounds(text, static_cast<int16_t>(ax + dx), static_cast<int16_t>(y), datum,
                            &ink.x0, &ink.y0, &ink.x1, &ink.y1)) {
      e = unionExtent(e, ink);
    }
  };
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  const TagExtrasLayout extras = tagExtrasLayout(tft, v, ax, 0);
  const int line1_dx = extras.line1_dx;
  auto addShape = [&](const tag_extras::Shape& s) {
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    if (tag_extras::bounds(s, &x0, &y0, &x1, &y1)) {
      e = unionExtent(e, aircraft_icon::Extent{static_cast<int16_t>(x0), static_cast<int16_t>(y0),
                                               static_cast<int16_t>(x1), static_cast<int16_t>(y1)});
    }
  };
#else
  const int line1_dx = 0;
#endif
  if (v.text.line1[0] != '\0') {
    add(v.text.line1, line1_dx, 0);
  }
  if (v.tag_tier == label_layout::kTierFull && v.text.line2[0] != '\0') {
    add(v.text.line2, 0, v.line_h);
  }
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  addShape(extras.climb);
  if (v.tag_tier == label_layout::kTierFull) {
    addShape(extras.route);
  }
#endif
  v.tag_ext = e;
}

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
void idleGlowViewsChanged();
void buildPlaneVectors(uint32_t now_ms, bool reuse);
/** Milliseconds from now to a low pass's closest approach, from lowOverheadPass()'s
 *  seconds after the fix and the fix's age. */
int32_t momentClosestInMs(const services::adsb::Aircraft& p, float t_after_fix_sec) {
  const float age = std::min(std::max(p.seen_pos_s, 0.0f), 600.0f);
  return static_cast<int32_t>(lroundf((t_after_fix_sec - age) * 1000.0f));
}

/** Screen direction (0 = up, clockwise) from home to where the plane passes closest:
 *  the way to look out of the window, relative to where the screen faces. A plane
 *  passing right over home: the way it is heading. */
float momentArrowDeg(const services::adsb::Aircraft& p, float fix_east_km, float fix_north_km,
                     float t_after_fix_sec) {
  const float v = p.gs_knots * 1.852f / 3600.0f;  // km/s
  const float rad = p.track_deg * 0.01745329252f;
  const float ce = fix_east_km + sinf(rad) * v * t_after_fix_sec;
  const float cn = fix_north_km + cosf(rad) * v * t_after_fix_sec;
  if (ce * ce + cn * cn < 0.25f * 0.25f) {
    return displayTrackDeg(p.track_deg);
  }
  float ex = 0.0f;
  float ny = 0.0f;
  rotateEastNorthForFacing(ce, cn, &ex, &ny);
  float deg = atan2f(ex, ny) * 57.2957795f;
  return deg < 0.0f ? deg + 360.0f : deg;
}
#endif

/**
 * Rebuild the per-plane views and place every visible tag as a set. Runs once per
 * ADS-B poll and on full rebuilds; region rebuilds (alert pulse, banner, toast)
 * reuse the result so their pixels match the rest of the frame exactly. With smooth
 * motion, positions are where each plane is drawn right now (plane_motion), and glide
 * frames in between move planes and their tags rigidly without re-placing tags.
 */
void refreshPlaneViews() {
  initLabelMetrics();
  const size_t n = std::min(services::adsb::aircraftCount(), services::adsb::kMaxAircraft);
  const services::adsb::Aircraft* planes = services::adsb::aircraftList();

  const float outer_km = radar::scaleActive().label_km;
  const float px_per_km = static_cast<float>(radar::kGridOuterRadius) / outer_km;
  const float inner_max_km = innerRingMaxKm();
  const int rim_r = rimRadiusPx();

  // Identity per plane: label slots and motion both follow it across polls.
  fillAircraftLabelKeys(planes, n);
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  ++s_tag_extras_pass;
#endif
  const uint32_t now_ms = millis();
  const bool smooth = smoothMotionOn();
  if (smooth) {
    plane_motion::beginPass(now_ms, motionFrameSignature());
  }

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  // Plane fades: keep the last views (and their aircraft, which the list no longer
  // has) to find the planes that came and went.
  const bool fades = planeFadesOn();
  const uint32_t fade_frame = fadeFrameSignature();
  const bool fade_seed = s_fade_seed || !fades || fade_frame != s_fade_frame_sig ||
                         s_view_planes_count != s_view_count;
  s_fade_seed = false;
  s_fade_frame_sig = fade_frame;
  const size_t fade_prev_count = fade_seed ? 0 : s_view_count;
  if (fade_prev_count > 0) {
    memcpy(&s_prev_views[0], &s_views[0], fade_prev_count * sizeof(PlaneView));
    memcpy(&s_prev_view_planes[0], &s_view_planes[0],
           fade_prev_count * sizeof(services::adsb::Aircraft));
  }
#endif

  s_view_count = 0;
  s_dot_order_count = 0;
  s_sym_order_count = 0;
  size_t visible = 0;
  for (size_t i = 0; i < n && planes != nullptr; ++i) {
    const services::adsb::Aircraft& p = planes[i];
    if (services::alert::hiddenOnRadar(p)) {
      continue;
    }
    float dx_km = 0.0f;
    float dy_km = 0.0f;
    float dist_km = 0.0f;
    localOffsetFromCenter(p.lat, p.lon, &dx_km, &dy_km, &dist_km);
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
    const float fix_east_km = dx_km;  // the fix, before gliding moves the plane on
    const float fix_north_km = dy_km;
#endif
    float track_deg = p.track_deg;
    int motion_slot = -1;
    if (smooth) {
      plane_motion::Input in;
      in.key = s_aircraft_label_keys[i];
      in.lat = p.lat;
      in.lon = p.lon;
      in.east_km = dx_km;
      in.north_km = dy_km;
      in.track_deg = p.track_deg;
      in.gs_knots = p.gs_knots;
      in.fix_age_ms = static_cast<uint32_t>(std::min(p.seen_pos_s, 600.0f) * 1000.0f);
      in.may_glide = mayGlide(p);
      motion_slot = plane_motion::update(in, now_ms);
      if (motion_slot >= 0) {
        const plane_motion::Pose pose = plane_motion::poseAt(motion_slot, now_ms);
        dx_km = pose.east_km;
        dy_km = pose.north_km;
        dist_km = sqrtf(dx_km * dx_km + dy_km * dy_km);
        track_deg = pose.track_deg;
      }
    }
    const bool inside = dist_km <= inner_max_km;
    if (!inside && dist_km < 0.01f) {
      continue;
    }

    PlaneView& v = s_views[s_view_count];
    v = PlaneView{};
    v.index = static_cast<uint16_t>(i);
    v.key = s_aircraft_label_keys[i];
    v.in_range = inside;
    v.beyond = !inside;
    v.motion_slot = static_cast<int8_t>(motion_slot);
    v.east_km = dx_km;
    v.north_km = dy_km;
    planeScreenPos(dx_km, dy_km, inside, px_per_km, rim_r, &v.x, &v.y);
    if (inside) {
      ++visible;
    }
    v.dist_sq = distSqFromCenter(v.x, v.y);
    v.disp_track = viewTrackDeg(track_deg);
    v.base_color = aircraftBaseColor(p);
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
    v.military = services::alert::typeColorsEnabled() &&
                 services::alert::trafficClass(p) == services::alert::TrafficClass::Military;
#endif
    v.emergency = p.isEmergencySquawk();
    v.highlighted = inside && services::alert::isHighlighted(p);
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
    // Cloud awareness: behind cloud, like the sky would show it. Decided here, not
    // while drawing, so region rebuilds draw exactly what a full one does.
    if (services::ceiling::planeHidden(p)) {
      v.cloud = kCloudAlpha;
    }
#endif
    const char* notable_tag = nullptr;
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
    if (inside) {
      notable_tag = services::alert::notableTag(p);
    }
#endif
    v.notable = notable_tag != nullptr;
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
    if (inside && momentOn()) {
      const uint32_t key = s_aircraft_label_keys[i];
      float t_sec = 0.0f;
      // Cloud awareness: no "go look" moment for a plane hidden in cloud or haze.
      if (v.cloud == 255 && services::alert::lowOverheadPass(p, &t_sec)) {
        const int32_t in_ms = momentClosestInMs(p, t_sec);
        const float arrow = momentArrowDeg(p, fix_east_km, fix_north_km, t_sec);
        if (overhead_moment::offer(key, in_ms, arrow, now_ms)) {
          Serial.printf("[radar] overhead moment for %s (%s) in %ld ms, look %.0f deg\n",
                        p.callsign, p.alt, static_cast<long>(in_ms), static_cast<double>(arrow));
        }
      }
      v.moment = overhead_moment::level(key, now_ms, &v.moment_arrow_deg);
    }
#endif
    setSymbolExtent(v, p);
    if (inside) {
      v.text = tagText(p, notable_tag);
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
      applyTagExtras(&v.text, p, s_aircraft_label_keys[i], v.notable);
#endif
      s_sym_order[s_sym_order_count++] = static_cast<uint8_t>(s_view_count);
    } else {
      s_dot_order[s_dot_order_count++] = static_cast<uint8_t>(s_view_count);
    }
    ++s_view_count;
  }
  if (smooth) {
    plane_motion::endPass(now_ms);
  }

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  applyPlaneFades(fade_prev_count, fade_seed, now_ms);
  s_view_planes_count = 0;
  if (fades) {
    for (size_t vi = 0; vi < s_view_count; ++vi) {
      s_view_planes[vi] = planes[s_views[vi].index];
    }
    s_view_planes_count = s_view_count;
  }
  // May change the tag font (and invalidate the layer) before anything is measured.
  updateTagDensity(visible);
#endif

  // Measure every tag once, against the panel (see tagLineHeight()).
  const int line_h = tagLineHeight();
  for (size_t s = 0; s < s_sym_order_count; ++s) {
    PlaneView& v = s_views[s_sym_order[s]];
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
    const int w1 = tagLine1Width(tft, v.text);  // with its climb arrow
#else
    const int w1 = v.text.line1[0] != '\0' ? tft.textWidth(v.text.line1) : 0;
#endif
    const int w2 = v.text.line2[0] != '\0' ? tft.textWidth(v.text.line2) : 0;
    v.full_w = static_cast<int16_t>(std::max(w1, w2));
    v.short_w = static_cast<int16_t>(w1);
    v.line_h = static_cast<int16_t>(line_h);
    v.lines = static_cast<uint8_t>((w1 > 0 ? 1 : 0) + (w2 > 0 ? 1 : 0));
  }

  const label_layout::Geometry geom = labelGeometry();
  if (ui::displayPrefsHideBlipDetails()) {
    label_layout::resolve(nullptr, 0, geom);
  } else {
    // Static: keeps 64 targets off the loop task's stack.
    static label_layout::Target targets[services::adsb::kMaxAircraft];
    size_t target_count = 0;
    for (size_t s = 0; s < s_sym_order_count; ++s) {
      const PlaneView& v = s_views[s_sym_order[s]];
      if (v.full_w <= 0) {
        continue;
      }
      label_layout::Target& t = targets[target_count++];
      t.key = s_aircraft_label_keys[v.index];
      t.x = v.x;
      t.y = v.y;
      t.full_w = v.full_w;
      t.full_h = static_cast<int16_t>(line_h * v.lines);
      t.short_w = v.short_w;
      t.short_h = v.short_w > 0 ? static_cast<int16_t>(line_h) : 0;
      // Closest to center places first, so nearby traffic keeps the good slots.
      t.priority = v.dist_sq;
    }
    label_layout::resolve(targets, target_count, geom);
    for (size_t s = 0; s < s_sym_order_count; ++s) {
      PlaneView& v = s_views[s_sym_order[s]];
      if (v.full_w <= 0) {
        continue;
      }
      const label_layout::Placement* placement = label_layout::find(s_aircraft_label_keys[v.index]);
      if (placement == nullptr || placement->tier == label_layout::kTierHidden) {
        continue;
      }
      v.tag_box = placement->box;
      v.tag_tier = placement->tier;
      v.tag_on_right = placement->on_right;
      setTagExtent(v);
    }
  }

  sortOrderFarFirst(s_dot_order, s_dot_order_count);
  sortOrderFarFirst(s_sym_order, s_sym_order_count);
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  buildPlaneVectors(now_ms, false);
#endif
  s_views_sig = viewsSignature();
  s_views_valid = true;
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  idleGlowViewsChanged();
#endif
}

/** Views for a region rebuild: false when they no longer match the aircraft list or
 *  settings (caller then does a full rebuild, which refreshes them). */
bool planeViewsCurrent() { return s_views_valid && viewsSignature() == s_views_sig; }

/**
 * Glide frame: move every gliding plane to where it is right now, its tag rigidly
 * with it (the layout is only re-solved per poll, so tags do not jitter). Inside /
 * beyond, highlight, text and draw order stay as the last refresh decided them. True
 * when any plane moved a pixel or its icon turned a step, or (4C) a fade stepped.
 */
bool animatePlaneViews(uint32_t now_ms) {
  const float px_per_km =
      static_cast<float>(radar::kGridOuterRadius) / radar::scaleActive().label_km;
  const int rim_r = rimRadiusPx();
  const services::adsb::Aircraft* planes = services::adsb::aircraftList();
  bool changed = false;
  for (size_t i = 0; i < s_view_count; ++i) {
    PlaneView& v = s_views[i];
    if (v.motion_slot < 0) {
      continue;
    }
    const plane_motion::Pose pose = plane_motion::poseAt(v.motion_slot, now_ms);
    v.east_km = pose.east_km;
    v.north_km = pose.north_km;
    int16_t x = 0;
    int16_t y = 0;
    planeScreenPos(pose.east_km, pose.north_km, v.in_range, px_per_km, rim_r, &x, &y);
    if (x != v.x || y != v.y) {
      if (!v.tag_box.empty()) {
        v.tag_box.x = static_cast<int16_t>(v.tag_box.x + (x - v.x));
        v.tag_box.y = static_cast<int16_t>(v.tag_box.y + (y - v.y));
      }
      v.x = x;
      v.y = y;
      changed = true;
    }
    const float track = viewTrackDeg(pose.track_deg);
    if (track != v.disp_track) {
      v.disp_track = track;
      if (planes != nullptr) {
        setSymbolExtent(v, planes[v.index]);
      }
      changed = true;
    }
  }
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  if (stepPlaneFades(now_ms)) {
    changed = true;
  }
  buildPlaneVectors(now_ms, true);
#endif
  return changed;
}

bool isAircraftInRange(const services::adsb::Aircraft& ac) {
  float dx_km = 0.0f;
  float dy_km = 0.0f;
  float dist_km = 0.0f;
  localOffsetFromCenter(ac.lat, ac.lon, &dx_km, &dy_km, &dist_km);
  return isInsideOuterRingKm(dist_km);
}

size_t inRangeAircraftCount() {
  const size_t n = services::adsb::aircraftCount();
  const services::adsb::Aircraft* planes = services::adsb::aircraftList();
  size_t in_range = 0;
  for (size_t i = 0; i < n; ++i) {
    if (isAircraftInRange(planes[i])) {
      ++in_range;
    }
  }
  return in_range;
}

/** Aircraft drawn as full planes inside the outer ring (hide filter applied).
 *  Beyond-ring edge blips are excluded — idle clock only returns to radar for
 *  in-scope traffic, not off-screen dots. */
size_t visibleAircraftCount() {
  const size_t n = services::adsb::aircraftCount();
  const services::adsb::Aircraft* planes = services::adsb::aircraftList();
  size_t visible = 0;
  for (size_t i = 0; i < n; ++i) {
    if (services::alert::hiddenOnRadar(planes[i])) {
      continue;
    }
    if (isAircraftInRange(planes[i])) {
      ++visible;
    }
  }
  return visible;
}

// --- Status pill ("No Wi-Fi", "Flight data offline", waiting, empty sky) ----------
// One small rounded pill low in the scope: an icon and one short line on the deep
// slate of the flight detail page, drawn over the aircraft layer so it is part of
// every composed frame. The connection problems keep their old wording and timing
// (see main.cpp tickLinkStatus); they get an amber icon and white text, the calm
// notes ("Looking for aircraft" before the first data, "No aircraft in range" when
// the scope is empty) a muted icon and soft text. Lightness, not hue, tells them apart.

RadarLinkStatus s_link_status = RadarLinkStatus::Ok;

enum class StatusPill : uint8_t { None, Waiting, Empty, NoWifi, FeedDown };
/** The pill the aircraft layer draws and lays tags around (see syncStatusPill). */
StatusPill s_pill = StatusPill::None;

StatusPill wantedStatusPill() {
  switch (s_link_status) {
    case RadarLinkStatus::NoWifi:
      return StatusPill::NoWifi;
    case RadarLinkStatus::FeedDown:
      return StatusPill::FeedDown;
    default:
      break;
  }
  const uint32_t data_age_ms = services::adsb::lastFetchOkAgeMs();
  if (data_age_ms == UINT32_MAX) {
    return StatusPill::Waiting;
  }
  if (visibleAircraftCount() != 0) {
    return StatusPill::None;
  }
  // Empty scope on old data (an outage just ended and cleared the stale planes, or
  // the radar was off screen without polls): the sky is not known to be empty yet.
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  return data_age_ms >= config::kOutageClearAircraftMs ? StatusPill::Waiting
                                                       : StatusPill::Empty;
#else
  return StatusPill::Empty;
#endif
}

/** Whether the overhead sign's band is up (the pill then sits just above it). */
bool pillSignShown() {
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  int sx = 0, sy = 0, sw = 0, sh = 0;
  return overheadSignBounds(&sx, &sy, &sw, &sh);
#else
  return false;
#endif
}
bool s_pill_sign = false;  // pillSignShown() when the pill was last placed

/** Vertical center of a pill `h` tall: well inside the outer ring, above the "S",
 *  and clear of the overhead sign's band when that is up. */
int linkBadgeCenterY(int h) {
  int cy = radar::kCenterY + (radar::kGridOuterRadius * 58) / 100;
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  int sx = 0, sy = 0, sw = 0, sh = 0;
  if (overheadSignBounds(&sx, &sy, &sw, &sh)) {
    cy = std::min(cy, sy - h / 2 - ui::sc(6));
  }
#endif
  (void)h;
  return cy;
}

const char* statusPillText(StatusPill pill) {
  switch (pill) {
    case StatusPill::Waiting:
      return "Looking for aircraft";
    case StatusPill::Empty:
      return "No aircraft in range";
    case StatusPill::NoWifi:
      return "No Wi-Fi";
    case StatusPill::FeedDown:
      return "Flight data offline";
    default:
      return nullptr;
  }
}

struct PillMetrics {
  int text_w;
  int text_h;
  int h;
  int icon;  ///< icon box (square), left of the text
  int gap;
  int w;
};

PillMetrics statusPillMetrics(PlaneGfx& g, const char* text) {
  const UiTextStyle style = displayFontDetail();
  PillMetrics m;
  m.text_h = displayFontHeight(g, style);
  m.text_w = g.textWidth(text);  // displayFontHeight applied the style
  m.h = m.text_h + ui::sc(12);
  m.icon = m.text_h + ui::sc(5);
  m.gap = ui::sc(7);
  // Round caps hold the padding: half the height on each side, a bit less on the
  // icon side so the icon sits close to the cap like a chip.
  m.w = m.h / 2 + m.icon + m.gap + m.text_w + m.h / 2;
  return m;
}

/** The pill including its outline, while one is shown. */
bool linkBadgeBox(IntRect* out) {
  const char* text = statusPillText(s_pill);
  if (text == nullptr) {
    return false;
  }
  const PillMetrics m = statusPillMetrics(tft, text);
  const int o = ui::sc(1) + 1;
  *out = IntRect{radar::kCenterX - m.w / 2 - o, linkBadgeCenterY(m.h) - m.h / 2 - o, m.w + 2 * o,
                 m.h + 2 * o};
  return true;
}

/** The pill's glyph in a size x size box centered at (cx, cy). */
void drawStatusPillIcon(StatusPill pill, int cx, int cy, int size, uint16_t ink,
                        uint16_t fill) {
  const int r = size / 2;
  const int t = std::max(3, ui::sc(2));  // stroke
  switch (pill) {
    case StatusPill::Waiting: {
      // A dot sending two arcs out to the right: listening.
      const int x0 = cx - r / 2;
      s_draw->fillCircle(x0, cy, t, ink);
      for (int i = 1; i <= 2; ++i) {
        const int ro = t + i * (r * 11 / 20) + t / 2;
        s_draw->fillArc(x0, cy, ro, ro - t, 305.0f, 55.0f, ink);
      }
      break;
    }
    case StatusPill::Empty:
      // A small scope: ring and center dot.
      s_draw->fillArc(cx, cy, r - 1, r - 1 - t, 0.0f, 360.0f, ink);
      s_draw->fillCircle(cx, cy, t, ink);
      break;
    case StatusPill::NoWifi: {
      // Wi-Fi fan (dot and two arcs opening up) with a slash through it.
      const int base = cy + r * 2 / 3;
      s_draw->fillCircle(cx, base - 1, t, ink);
      for (int i = 1; i <= 2; ++i) {
        const int ro = t + i * (r * 11 / 20) + t / 2;
        s_draw->fillArc(cx, base, ro, ro - t, 225.0f, 315.0f, ink);
      }
      // The slash: a fill-coloured cut, then the ink line, so it reads over the arcs.
      const float hw = static_cast<float>(t) * 0.55f;
      s_draw->drawWideLine(cx - r + 1, cy - r + 2, cx + r - 1, cy + r - 2, hw + 1.5f, fill);
      s_draw->drawWideLine(cx - r + 1, cy - r + 2, cx + r - 1, cy + r - 2, hw, ink);
      break;
    }
    case StatusPill::FeedDown: {
      // Exclamation mark in a ring.
      s_draw->fillArc(cx, cy, r - 1, r - 1 - t, 0.0f, 360.0f, ink);
      const int bar_w = t;
      const int bar_h = r * 9 / 10;
      s_draw->fillRect(cx - bar_w / 2, cy - bar_h * 6 / 10, bar_w, bar_h * 7 / 10, ink);
      s_draw->fillRect(cx - bar_w / 2, cy + bar_h * 3 / 10, bar_w, bar_w, ink);
      break;
    }
    default:
      break;
  }
}

void drawLinkBadge() {
  const StatusPill pill = s_pill;
  const char* text = statusPillText(pill);
  if (text == nullptr) {
    return;
  }
  displayFontApply(*s_draw, displayFontDetail());
  const PillMetrics m = statusPillMetrics(*s_draw, text);
  const int x = radar::kCenterX - m.w / 2;
  const int y = linkBadgeCenterY(m.h) - m.h / 2;
  const int r = m.h / 2;

  label_layout::Box box;
  box.x = static_cast<int16_t>(x);
  box.y = static_cast<int16_t>(y);
  box.w = static_cast<int16_t>(m.w);
  box.h = static_cast<int16_t>(m.h);
  const bool light = tagSitsOnLightBackground(box);
  const bool alert = pill == StatusPill::NoWifi || pill == StatusPill::FeedDown;
  // Same slate as the flight detail page. A hairline rim: lighter on the dark
  // radar, darker on the light map styles.
  const uint16_t fill = s_draw->color565(16, 44, 52);
  const uint16_t rim = light ? s_draw->color565(8, 24, 28) : s_draw->color565(70, 112, 122);
  const uint16_t ink = alert ? s_draw->color565(255, 255, 255) : s_draw->color565(206, 224, 228);
  const uint16_t icon_ink =
      alert ? s_draw->color565(255, 204, 64) : s_draw->color565(138, 176, 184);

  const int o = ui::sc(1);
  s_draw->fillCircle(x + r, y + r, r + o, rim);
  s_draw->fillCircle(x + m.w - r - 1, y + r, r + o, rim);
  s_draw->fillRect(x + r, y - o, m.w - 2 * r, m.h + 2 * o, rim);
  s_draw->fillCircle(x + r, y + r, r, fill);
  s_draw->fillCircle(x + m.w - r - 1, y + r, r, fill);
  s_draw->fillRect(x + r, y, m.w - 2 * r, m.h, fill);

  const int icon_cx = x + r + m.icon / 2 - ui::sc(3);
  drawStatusPillIcon(pill, icon_cx, y + r, m.icon, icon_ink, fill);
  displayFontApply(*s_draw, displayFontDetail());
  s_draw->setTextColor(ink);
  s_draw->setTextDatum(TextDatum::MiddleLeft);
  s_draw->drawString(text, icon_cx + m.icon / 2 + m.gap, y + r);
}

/** Pick the pill for the current state; a change re-lays the tags around it. */
void syncStatusPill() {
  const StatusPill want = wantedStatusPill();
  const bool sign = pillSignShown();
  // The pill moves up when the overhead sign comes, so that also repaints.
  if (want == s_pill && (want == StatusPill::None || sign == s_pill_sign)) {
    return;
  }
  s_pill = want;
  s_pill_sign = sign;
  radarDisplayInvalidateAircraft();
}

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
// --- Radar toasts and edge badges (4C) ---------------------------------------
// Long-press on the radar shows or hides airliners: a brief centered "Airliners
// hidden" / "Airliners shown" toast, and a small crossed-out plane at the left edge
// while they are hidden. A small speaker-with-slash sits at the left edge while Alert
// Sound is off. All are drawn over the aircraft layer, like the link badge, so every
// frame keeps them.

enum class ToastKind : uint8_t { Sound, Airliners };

constexpr unsigned long kSoundToastMs = 1500;
unsigned long s_sound_toast_until_ms = 0;
ToastKind s_toast_kind = ToastKind::Sound;
bool s_sound_toast_on = false;  // Sound: sound on. Airliners: airliners shown.
bool s_sound_toast_drawn = false;
bool s_mute_icon_drawn = false;
bool s_airliner_badge_drawn = false;

int muteIconCenterX() { return ui::sc(20); }
int muteIconRadius() { return ui::sc(12); }

IntRect muteIconRect() {
  const int r = muteIconRadius() + ui::sc(2);
  return IntRect{muteIconCenterX() - r, radar::kCenterY - r, 2 * r + 1, 2 * r + 1};
}

bool muteIconShown() { return !hardware::buzzerEnabled(); }

// The airliners-hidden badge sits just above the mute icon's spot, so both fit.
int airlinerBadgeCenterY() { return radar::kCenterY - ui::sc(30); }

IntRect airlinerBadgeRect() {
  const int r = muteIconRadius() + ui::sc(2);
  return IntRect{muteIconCenterX() - r, airlinerBadgeCenterY() - r, 2 * r + 1, 2 * r + 1};
}

bool airlinerBadgeShown() { return services::alert::airlinersHidden(); }

IntRect soundToastRect() {
  // Wide enough for the glyph, the gap and the text plus the rounded ends; text that
  // ran past the pill would be left behind when the toast clears.
  const int w = ui::sc(s_toast_kind == ToastKind::Airliners ? 252 : 150);
  const int h = ui::sc(40);
  return IntRect{radar::kCenterX - w / 2, radar::kCenterY - h / 2, w, h};
}

/** Solid thick segment as a quad (two triangles); crisp at any angle. */
void fillThickSegment(int x0, int y0, int x1, int y1, float half_w, uint16_t color) {
  const float dx = static_cast<float>(x1 - x0);
  const float dy = static_cast<float>(y1 - y0);
  const float len = sqrtf(dx * dx + dy * dy);
  if (len < 1.0f) {
    return;
  }
  const int nx = static_cast<int>(lroundf(-dy / len * half_w));
  const int ny = static_cast<int>(lroundf(dx / len * half_w));
  s_draw->fillQuad(x0 + nx, y0 + ny, x1 + nx, y1 + ny, x1 - nx, y1 - ny, x0 - nx, y0 - ny,
                   color);
}

/** Speaker (box + flared cone) about 2.4 * s wide, centered at (cx, cy).
 *  muted: a small x right of the cone; otherwise two sound waves. */
void drawSpeakerGlyph(int cx, int cy, int s, uint16_t ink, bool muted) {
  const int body_w = s * 5 / 8;
  const int body_h = s * 7 / 8;
  const int cone_w = s * 6 / 8;
  const int cone_h = s * 15 / 8;
  // Centered as a whole; with waves the speaker sits a bit left to make room.
  const int total_w = body_w + cone_w + s;
  const int left = cx - total_w / 2;
  const int bx1 = left + body_w;
  const int cx1 = bx1 + cone_w;
  s_draw->fillRect(left, cy - body_h / 2, body_w, body_h, ink);
  s_draw->fillQuad(bx1 - 1, cy - body_h / 2, cx1, cy - cone_h / 2, cx1, cy + cone_h / 2,
                   bx1 - 1, cy + body_h / 2, ink);
  if (muted) {
    const int d = s / 2;
    const int xc = cx1 + s / 2 + ui::sc(1);
    const float hw = static_cast<float>(ui::sc(1)) + 0.3f;
    fillThickSegment(xc - d, cy - d, xc + d, cy + d, hw, ink);
    fillThickSegment(xc - d, cy + d, xc + d, cy - d, hw, ink);
  } else {
    // Two sound waves right of the cone (0 deg = 3 o'clock; one arc wrapping past 360,
    // so the smoothed edge has no seam at 3 o'clock).
    const int ax = cx1 - ui::sc(1);
    const int t = ui::sc(2);
    const int radii[] = {s / 2 + t, s + t};
    for (int ro : radii) {
      s_draw->fillArc(ax, cy, ro, ro - t, 315.0f, 45.0f, ink);
    }
  }
}

void drawMuteIcon() {
  if (hardware::buzzerEnabled()) {
    return;
  }
  const int cx = muteIconCenterX();
  const int cy = radar::kCenterY;
  const int r = muteIconRadius();
  // Dim dark disc so the glyph reads on the radar and on light map styles alike.
  const uint16_t disc = s_draw->color565(25, 25, 25);
  const uint16_t ink = s_draw->color565(200, 200, 200);
  s_draw->fillCircle(cx, cy, r + ui::sc(1), s_draw->color565(90, 90, 90));
  s_draw->fillCircle(cx, cy, r, disc);
  drawSpeakerGlyph(cx, cy, ui::sc(7), ink, true);
}

/** Top-down airliner, nose up, about 2 * s tall and wide, centered at (cx, cy).
 *  crossed: a slash over it (with a dark edge so it reads on the plane). */
void drawAirlinerGlyph(int cx, int cy, int s, uint16_t ink, uint16_t under, bool crossed) {
  const int fw = std::max(1, s / 7);  // fuselage half-width
  // Fuselage with a pointed nose.
  s_draw->fillRect(cx - fw, cy - s * 3 / 5, 2 * fw + 1, s * 3 / 2, ink);
  s_draw->fillTriangle(cx - fw, cy - s * 3 / 5, cx + fw, cy - s * 3 / 5, cx, cy - s, ink);
  // Swept wings.
  s_draw->fillQuad(cx - fw, cy - s / 5, cx - s, cy + s / 4, cx - s, cy + s * 5 / 12, cx - fw,
                   cy + s / 8, ink);
  s_draw->fillQuad(cx + fw, cy - s / 5, cx + s, cy + s / 4, cx + s, cy + s * 5 / 12, cx + fw,
                   cy + s / 8, ink);
  // Tail planes.
  s_draw->fillQuad(cx - fw, cy + s * 11 / 20, cx - s * 2 / 5, cy + s * 17 / 20, cx - s * 2 / 5,
                   cy + s * 19 / 20, cx - fw, cy + s * 4 / 5, ink);
  s_draw->fillQuad(cx + fw, cy + s * 11 / 20, cx + s * 2 / 5, cy + s * 17 / 20, cx + s * 2 / 5,
                   cy + s * 19 / 20, cx + fw, cy + s * 4 / 5, ink);
  if (crossed) {
    const float hw = static_cast<float>(ui::sc(1)) + 0.3f;
    fillThickSegment(cx + s, cy - s, cx - s, cy + s, hw + static_cast<float>(ui::sc(1)), under);
    fillThickSegment(cx + s, cy - s, cx - s, cy + s, hw, ink);
  }
}

void drawAirlinerBadge() {
  if (!airlinerBadgeShown()) {
    return;
  }
  const int cx = muteIconCenterX();
  const int cy = airlinerBadgeCenterY();
  const int r = muteIconRadius();
  const uint16_t disc = s_draw->color565(25, 25, 25);
  const uint16_t ink = s_draw->color565(200, 200, 200);
  s_draw->fillCircle(cx, cy, r + ui::sc(1), s_draw->color565(90, 90, 90));
  s_draw->fillCircle(cx, cy, r, disc);
  drawAirlinerGlyph(cx, cy, ui::sc(7), ink, disc, true);
}

void drawSoundToast() {
  if (s_sound_toast_until_ms == 0) {
    return;
  }
  const IntRect rect = soundToastRect();
  const int r = rect.h / 2;
  const uint16_t fill = s_draw->color565(20, 20, 20);
  const uint16_t edge = s_draw->color565(120, 120, 120);
  const uint16_t ink = s_draw->color565(255, 255, 255);
  const int o = ui::sc(1);
  s_draw->fillCircle(rect.x + r, rect.y + r, r, edge);
  s_draw->fillCircle(rect.x + rect.w - r - 1, rect.y + r, r, edge);
  s_draw->fillRect(rect.x + r, rect.y, rect.w - 2 * r, rect.h, edge);
  s_draw->fillCircle(rect.x + r, rect.y + r, r - o, fill);
  s_draw->fillCircle(rect.x + rect.w - r - 1, rect.y + r, r - o, fill);
  s_draw->fillRect(rect.x + r, rect.y + o, rect.w - 2 * r, rect.h - 2 * o, fill);

  const bool airliners = s_toast_kind == ToastKind::Airliners;
  const char* text = airliners ? (s_sound_toast_on ? "Airliners shown" : "Airliners hidden")
                               : (s_sound_toast_on ? "Sound on" : "Sound off");
  const UiTextStyle style = displayFontBody();
  displayFontApply(*s_draw, style);
  const int glyph = ui::sc(9);
  const int gap = ui::sc(8);
  const int text_w = s_draw->textWidth(text);
  const int total = glyph * 2 + gap + text_w;
  const int x0 = radar::kCenterX - total / 2;
  const int cy = rect.y + r;
  if (airliners) {
    drawAirlinerGlyph(x0 + glyph, cy, glyph, ink, fill, !s_sound_toast_on);
  } else {
    drawSpeakerGlyph(x0 + glyph, cy, glyph * 2 / 3, ink, !s_sound_toast_on);
  }
  s_draw->setTextColor(ink);
  s_draw->setTextDatum(TextDatum::MiddleLeft);
  s_draw->drawString(text, x0 + glyph * 2 + gap, cy);
}

#endif  // FLIGHTSCNR_BOARD_WAVESHARE_P4_4C

// --- Rect helpers ------------------------------------------------------------------

bool rectEmpty(const IntRect& r) { return r.w <= 0 || r.h <= 0; }

IntRect clampRectToScreen(IntRect r) {
  if (r.x < 0) {
    r.w += r.x;
    r.x = 0;
  }
  if (r.y < 0) {
    r.h += r.y;
    r.y = 0;
  }
  if (r.x + r.w > radar::kSize) {
    r.w = radar::kSize - r.x;
  }
  if (r.y + r.h > radar::kSize) {
    r.h = radar::kSize - r.y;
  }
  return r;
}

IntRect unionRect(const IntRect& a, const IntRect& b) {
  if (rectEmpty(a)) {
    return b;
  }
  if (rectEmpty(b)) {
    return a;
  }
  const int x0 = std::min(a.x, b.x);
  const int y0 = std::min(a.y, b.y);
  const int x1 = std::max(a.x + a.w, b.x + b.w);
  const int y1 = std::max(a.y + a.h, b.y + b.h);
  return IntRect{x0, y0, x1 - x0, y1 - y0};
}

bool rectsOverlap(const IntRect& a, const IntRect& b) {
  return a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h;
}

bool rectContains(const IntRect& outer, const IntRect& inner) {
  return inner.x >= outer.x && inner.y >= outer.y && inner.x + inner.w <= outer.x + outer.w &&
         inner.y + inner.h <= outer.y + outer.h;
}

IntRect grownRect(const IntRect& r, int by) {
  return IntRect{r.x - by, r.y - by, r.w + 2 * by, r.h + 2 * by};
}

int rectArea(const IntRect& r) { return rectEmpty(r) ? 0 : r.w * r.h; }

// --- Dirty regions -------------------------------------------------------------------
// A list of screen rects to rebuild and blit, so an alert pulse on two planes at
// opposite edges costs two small patches instead of one rect spanning the screen.

constexpr int kMaxRegionRects = 64;

struct RegionList {
  IntRect rects[kMaxRegionRects];
  int count = 0;
  bool full = false;  ///< the whole screen

  bool empty() const { return !full && count == 0; }
  void clear() {
    count = 0;
    full = false;
  }
  int area() const {
    int a = 0;
    for (int i = 0; i < count; ++i) {
      a += rectArea(rects[i]);
    }
    return a;
  }
};

/** Merge `r` into the list. Overlapping rects fuse when their union wastes little. */
void regionAdd(RegionList* list, IntRect r) {
  r = clampRectToScreen(r);
  if (rectEmpty(r) || list->full) {
    return;
  }
  bool merged = true;
  while (merged) {
    merged = false;
    for (int i = 0; i < list->count; ++i) {
      const IntRect& o = list->rects[i];
      if (rectContains(o, r)) {
        return;
      }
      if (!rectsOverlap(grownRect(o, ui::sc(4)), r)) {
        continue;
      }
      const IntRect u = unionRect(o, r);
      // Pixels the union would add beyond the two pieces. Judged against the smaller
      // piece so a growing rect cannot swallow a curved band piece by piece.
      const int ix0 = std::max(o.x, r.x);
      const int iy0 = std::max(o.y, r.y);
      const int ix1 = std::min(o.x + o.w, r.x + r.w);
      const int iy1 = std::min(o.y + o.h, r.y + r.h);
      const int overlap = (ix1 > ix0 && iy1 > iy0) ? (ix1 - ix0) * (iy1 - iy0) : 0;
      const int waste = rectArea(u) - rectArea(o) - rectArea(r) + overlap;
      if (waste * 4 > std::min(rectArea(o), rectArea(r))) {
        continue;
      }
      r = u;
      list->rects[i] = list->rects[--list->count];
      merged = true;
      break;
    }
  }
  if (list->count < kMaxRegionRects) {
    list->rects[list->count++] = r;
    return;
  }
  // Full: grow the rect that grows least.
  int best = 0;
  int best_growth = INT_MAX;
  for (int i = 0; i < list->count; ++i) {
    const int growth = rectArea(unionRect(list->rects[i], r)) - rectArea(list->rects[i]);
    if (growth < best_growth) {
      best_growth = growth;
      best = i;
    }
  }
  list->rects[best] = unionRect(list->rects[best], r);
}

bool regionTouches(const RegionList& list, const IntRect& r) {
  if (list.full) {
    return true;
  }
  for (int i = 0; i < list.count; ++i) {
    if (rectsOverlap(list.rects[i], r)) {
      return true;
    }
  }
  return false;
}

/** Pending repaint, consumed by the next radar frame (~1 KB: kept out of internal RAM). */
FS_BIG_STATIC(RegionList, s_dirty)
#define s_dirty FS_BIG_STATIC_REF(s_dirty)

// --- Region rebuild: clip by save / restore ---------------------------------------
// Every item is drawn whole, then the pixels it touched outside the region are put
// back as they were. That clips all writers alike (canvas primitives, AA text that
// reads the buffer, the sign's in-place darkening, direct buffer writes) without a
// clip rect in the drawing layer, and nothing outside the region is blended twice.

uint16_t* s_save_buf = nullptr;
size_t s_save_cap = 0;

bool ensureSaveBuf(size_t pixels) {
  if (s_save_buf != nullptr && s_save_cap >= pixels) {
    return true;
  }
  if (s_save_buf != nullptr) {
    heap_caps_free(s_save_buf);
    s_save_buf = nullptr;
    s_save_cap = 0;
  }
  // Round up so a slightly bigger item does not reallocate.
  const size_t want = std::max<size_t>(pixels, 64 * 1024);
  s_save_buf = static_cast<uint16_t*>(
      heap_caps_malloc(want * sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (s_save_buf == nullptr) {
    return false;
  }
  s_save_cap = want;
  return true;
}

/** Non-null while a region rebuild draws: items outside it are skipped or clipped. */
const RegionList* s_paint_region = nullptr;
bool s_paint_failed = false;
/** [perf]: items a region rebuild drew clipped / with save and restore. */
uint32_t s_clipped_items = 0;
uint32_t s_saved_items = 0;

bool saveContentRect(const IntRect& b) {
  if (!ensureSaveBuf(static_cast<size_t>(b.w) * static_cast<size_t>(b.h))) {
    return false;
  }
  const uint16_t* content = s_content.buffer();
  const int stride = s_content.width();
  for (int row = 0; row < b.h; ++row) {
    memcpy(s_save_buf + static_cast<size_t>(row) * b.w,
           content + static_cast<size_t>(b.y + row) * stride + b.x,
           static_cast<size_t>(b.w) * sizeof(uint16_t));
  }
  return true;
}

/** Put back every pixel of `b` that lies outside the region. */
void restoreContentOutside(const IntRect& b, const RegionList& region) {
  uint16_t* content = s_content.bufferMut();
  const int stride = s_content.width();
  int16_t spans[kMaxRegionRects][2];
  for (int row = 0; row < b.h; ++row) {
    const int y = b.y + row;
    // Region coverage on this row, clipped to b, sorted and merged.
    int n = 0;
    for (int i = 0; i < region.count; ++i) {
      const IntRect& r = region.rects[i];
      if (y < r.y || y >= r.y + r.h) {
        continue;
      }
      const int x0 = std::max(r.x, b.x);
      const int x1 = std::min(r.x + r.w, b.x + b.w);
      if (x1 <= x0) {
        continue;
      }
      int k = n++;
      while (k > 0 && spans[k - 1][0] > x0) {
        spans[k][0] = spans[k - 1][0];
        spans[k][1] = spans[k - 1][1];
        --k;
      }
      spans[k][0] = static_cast<int16_t>(x0);
      spans[k][1] = static_cast<int16_t>(x1);
    }
    uint16_t* dst = content + static_cast<size_t>(y) * stride;
    const uint16_t* src = s_save_buf + static_cast<size_t>(row) * b.w;
    auto put_back = [&](int from, int to) {
      if (to > from) {
        memcpy(dst + from, src + (from - b.x), static_cast<size_t>(to - from) * sizeof(uint16_t));
      }
    };
    int x = b.x;
    for (int i = 0; i < n; ++i) {
      put_back(x, spans[i][0]);
      x = std::max<int>(x, spans[i][1]);
    }
    put_back(x, b.x + b.w);
  }
}

#if defined(FLIGHTSCNR_SIM)
/** Self-check: draw an item and count the pixels it changed outside its bounds. */
template <typename DrawFn>
void selfCheckItemBounds(const IntRect& bounds, DrawFn&& draw) {
  const int fb_w = s_draw->framebufferWidth();
  const int fb_h = s_draw->framebufferHeight();
  const int m = 48;
  const int x0 = std::max(0, bounds.x - m);
  const int y0 = std::max(0, bounds.y - m);
  const int x1 = std::min(fb_w, bounds.x + bounds.w + m);
  const int y1 = std::min(fb_h, bounds.y + bounds.h + m);
  const int aw = x1 - x0;
  static uint16_t* before = nullptr;
  static size_t before_cap = 0;
  const size_t n = aw > 0 && y1 > y0 ? static_cast<size_t>(aw) * (y1 - y0) : 0;
  if (n > before_cap) {
    free(before);
    before = static_cast<uint16_t*>(malloc(n * sizeof(uint16_t)));
    before_cap = n;
  }
  const uint16_t* fb = s_draw->framebuffer();
  for (int y = y0; y < y1; ++y) {
    memcpy(before + static_cast<size_t>(y - y0) * aw, fb + static_cast<size_t>(y) * fb_w + x0,
           static_cast<size_t>(aw) * sizeof(uint16_t));
  }
  draw();
  int bad = 0;
  for (int y = y0; y < y1; ++y) {
    for (int x = x0; x < x1; ++x) {
      const bool inside =
          x >= bounds.x && x < bounds.x + bounds.w && y >= bounds.y && y < bounds.y + bounds.h;
      const uint16_t was = before[static_cast<size_t>(y - y0) * aw + (x - x0)];
      bad += !inside && was != fb[static_cast<size_t>(y) * fb_w + x] ? 1 : 0;
    }
  }
  ++s_selfcheck.items;
  if (bad != 0) {
    ++s_selfcheck.item_bad;
    Serial.printf("[selfcheck] item rect %d,%d %dx%d: %d px changed outside it\n", bounds.x,
                  bounds.y, bounds.w, bounds.h, bad);
  }
}
#endif

/** Draw one item. Full rebuild: just draw. Region rebuild: skip it when it misses the
 *  region; otherwise draw it and undo whatever it painted outside the region. */
template <typename DrawFn>
void paintItem(const IntRect& bounds, DrawFn&& draw) {
  if (s_paint_region == nullptr) {
#if defined(FLIGHTSCNR_SIM)
    if (simSelfCheck() && s_draw->framebuffer() != nullptr) {
      selfCheckItemBounds(bounds, draw);
      return;
    }
#endif
    draw();
    return;
  }
  const IntRect b = clampRectToScreen(bounds);
  if (rectEmpty(b) || !regionTouches(*s_paint_region, b)) {
    return;
  }
  for (int i = 0; i < s_paint_region->count; ++i) {
    if (rectContains(s_paint_region->rects[i], b)) {
      draw();  // nothing of it lands outside
      return;
    }
  }
  if (!saveContentRect(b)) {
    s_paint_failed = true;
    return;
  }
  ++s_saved_items;
  draw();
  restoreContentOutside(b, *s_paint_region);
}

// Row table behind the clip of the item being drawn (one item at a time).
uint8_t* s_clip_counts = nullptr;
int16_t* s_clip_spans = nullptr;
size_t s_clip_rows_cap = 0;
size_t s_clip_spans_cap = 0;

/** The region's spans over item rect `b` (on screen), row by row, as a clip for
 *  drawing just that part of the item. False when out of memory. */
bool regionClipFor(const RegionList& region, const IntRect& b, hardware::RowClip* out) {
  IntRect rects[kMaxRegionRects];
  int n = 0;
  for (int i = 0; i < region.count; ++i) {
    if (rectsOverlap(region.rects[i], b)) {
      rects[n++] = region.rects[i];
    }
  }
  const size_t rows = static_cast<size_t>(b.h);
  const size_t stride = static_cast<size_t>(2 * std::max(n, 1));
  if (rows > s_clip_rows_cap) {
    heap_caps_free(s_clip_counts);
    s_clip_counts =
        static_cast<uint8_t*>(heap_caps_malloc(rows, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    s_clip_rows_cap = s_clip_counts != nullptr ? rows : 0;
  }
  if (rows * stride > s_clip_spans_cap) {
    heap_caps_free(s_clip_spans);
    s_clip_spans = static_cast<int16_t*>(
        heap_caps_malloc(rows * stride * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    s_clip_spans_cap = s_clip_spans != nullptr ? rows * stride : 0;
  }
  if (s_clip_counts == nullptr || s_clip_spans == nullptr) {
    return false;
  }
  for (size_t r = 0; r < rows; ++r) {
    const int y = b.y + static_cast<int>(r);
    int16_t* sp = s_clip_spans + r * stride;
    int count = 0;
    for (int i = 0; i < n; ++i) {
      const IntRect& rc = rects[i];
      if (y < rc.y || y >= rc.y + rc.h) {
        continue;
      }
      // Insert [x, x + w) sorted by start.
      int k = count++;
      while (k > 0 && sp[2 * (k - 1)] > rc.x) {
        sp[2 * k] = sp[2 * (k - 1)];
        sp[2 * k + 1] = sp[2 * (k - 1) + 1];
        --k;
      }
      sp[2 * k] = static_cast<int16_t>(rc.x);
      sp[2 * k + 1] = static_cast<int16_t>(rc.x + rc.w);
    }
    // Merge overlapping or touching spans.
    int m = 0;
    for (int i = 0; i < count; ++i) {
      if (m > 0 && sp[2 * i] <= sp[2 * (m - 1) + 1]) {
        sp[2 * (m - 1) + 1] = std::max(sp[2 * (m - 1) + 1], sp[2 * i + 1]);
      } else {
        sp[2 * m] = sp[2 * i];
        sp[2 * m + 1] = sp[2 * i + 1];
        ++m;
      }
    }
    s_clip_counts[r] = static_cast<uint8_t>(m);
  }
  *out = hardware::RowClip(b.y, b.h, s_clip_counts, s_clip_spans, static_cast<int>(stride));
  return true;
}

/** paintItem() for an item that can draw clipped (run-based: icons, cached tags):
 *  draw(clip) paints only what the clip lets through and returns true, or returns
 *  false having drawn nothing (then it is drawn unclipped, with save / restore). A
 *  partly covered item costs only the part inside the region, and nothing is saved
 *  or put back. */
template <typename DrawFn>
void paintClippedItem(const IntRect& bounds, DrawFn&& draw) {
  if (kPreciseRepaint && s_paint_region != nullptr) {
    const IntRect b = clampRectToScreen(bounds);
    if (rectEmpty(b) || !regionTouches(*s_paint_region, b)) {
      return;
    }
    bool inside = false;
    for (int i = 0; i < s_paint_region->count && !inside; ++i) {
      inside = rectContains(s_paint_region->rects[i], b);
    }
    hardware::RowClip clip(0, 0, nullptr, nullptr, 0);
    if (!inside && regionClipFor(*s_paint_region, b, &clip)) {
      if (draw(&clip)) {
        ++s_clipped_items;
        return;
      }
    }
  }
  paintItem(bounds, [&] { draw(nullptr); });
}

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
// --- Idle glow (look switch "Idle glow", 4C) -----------------------------------------
// While the scope is empty ("No aircraft in range", "Looking for aircraft"), a soft blue
// halo breathes around the "you are here" dot (one breath per kIdleGlowPeriodMs), so the
// screen visibly lives. Only its small square is repainted, at most ~10 times a second,
// and only when the breath has moved a step. Never with a plane (or a fading-out plane)
// on the grid, and not during off-hours (night mode dims the panel or turns it off).
// The step drawn is held in s_glow_level and only changed here, between frames, so a
// region rebuild draws exactly what a full one does.

constexpr unsigned long kIdleGlowPeriodMs = 4000;
constexpr unsigned long kIdleGlowFrameMs = 100;
constexpr int kIdleGlowLevels = 16;
/** 0 = no glow; 1..kIdleGlowLevels = breath from in to out. */
uint8_t s_glow_level = 0;
/** [perf]: glow repaints and the time drawing it took. */
uint32_t s_glow_frames = 0;
uint32_t s_glow_us = 0;

/** Just outside the dot's thin dark edge (drawGridForMode: radius sc(7) + 1). */
int idleGlowInnerR() { return ui::sc(7) + 2; }
int idleGlowMaxR() { return idleGlowInnerR() + ui::sc(16); }

IntRect idleGlowRect() {
  const int r = idleGlowMaxR() + 1;
  return IntRect{radar::kCenterX - r, radar::kCenterY - r, 2 * r + 1, 2 * r + 1};
}

/** The scope is empty and the switch is on (off-hours is checked in tickIdleGlow()). */
bool idleGlowAllowed() {
  return ui::look::enabled(ui::look::Feature::IdleGlow) &&
         (s_pill == StatusPill::Empty || s_pill == StatusPill::Waiting) &&
         s_sym_order_count == 0 && !ghostSymbolsShown();
}

void setIdleGlowLevel(uint8_t level) {
  if (level == s_glow_level) {
    return;
  }
  s_glow_level = level;
  regionAdd(&s_dirty, idleGlowRect());
  ++s_glow_frames;
}

/** After the views changed: a plane on the grid ends the glow in the same frame. */
void idleGlowViewsChanged() {
  if (s_glow_level != 0 && !idleGlowAllowed()) {
    setIdleGlowLevel(0);
  }
}

/** Once per radar frame: the breath's next step, or off. */
void tickIdleGlow(unsigned long now) {
  if (!idleGlowAllowed()) {
    setIdleGlowLevel(0);
    return;
  }
  static unsigned long s_last_ms = 0;
  if (s_glow_level != 0 && now - s_last_ms < kIdleGlowFrameMs) {
    return;
  }
  s_last_ms = now;
  if (services::offhours::active()) {
    setIdleGlowLevel(0);
    return;
  }
  const float phase =
      static_cast<float>(now % kIdleGlowPeriodMs) / static_cast<float>(kIdleGlowPeriodMs);
  const float breath = 0.5f - 0.5f * cosf(phase * 6.2831853f);  // 0 (in) .. 1 (out)
  setIdleGlowLevel(static_cast<uint8_t>(
      1 + lroundf(breath * static_cast<float>(kIdleGlowLevels - 1))));
}

/** The halo for s_glow_level: brightest right at the dot, fading out to its radius, which
 *  (and its strength) breathes. Only into a RAM target; inside idleGlowRect(). */
void drawIdleGlow() {
  uint16_t* fb = s_draw->framebuffer();
  if (s_glow_level == 0 || fb == nullptr) {
    return;
  }
  const uint32_t t0 = micros();
  const int fb_w = s_draw->framebufferWidth();
  const int fb_h = s_draw->framebufferHeight();
  const float breath =
      static_cast<float>(s_glow_level - 1) / static_cast<float>(kIdleGlowLevels - 1);
  const float r0 = static_cast<float>(idleGlowInnerR());
  const float r1 = r0 + ui::scf(6.0f) + ui::scf(10.0f) * breath;  // <= idleGlowMaxR()
  const float peak = 70.0f + 80.0f * breath;                       // of 255
  // The dot's blue, lighter: it shows on the dark map as well as on the light one.
  const uint16_t color = s_draw->color565(80, 160, 255);
  const int cx = radar::kCenterX;
  const int cy = radar::kCenterY;
  const int reach = static_cast<int>(ceilf(r1));
  const float r0_sq = r0 * r0;
  const float r1_sq = r1 * r1;
  for (int y = std::max(0, cy - reach); y <= std::min(fb_h - 1, cy + reach); ++y) {
    const float dy = static_cast<float>(y - cy);
    uint16_t* row = fb + static_cast<size_t>(y) * fb_w;
    for (int x = std::max(0, cx - reach); x <= std::min(fb_w - 1, cx + reach); ++x) {
      const float dx = static_cast<float>(x - cx);
      const float d_sq = dx * dx + dy * dy;
      if (d_sq < r0_sq || d_sq >= r1_sq) {
        continue;
      }
      const float d = sqrtf(d_sq);
      const float t = (d - r0) / (r1 - r0);             // 0 at the dot .. 1 at the rim
      const float in = std::min(1.0f, (d - r0) * 0.5f + 0.5f);  // a soft inner edge
      const float a = peak * (1.0f - t) * (1.0f - t) * in;
      row[x] = hardware::aa::blend565(color, row[x], static_cast<uint32_t>(a));
    }
  }
  s_glow_us += micros() - t0;
}
#endif

// --- Plane parts and their bounds ----------------------------------------------------
// Bounds contract. A plane is drawn as separate parts, each by its own paint call
// (paintClippedItem() / paintItem()) with its own rect from the functions below: the
// symbol (icon, drop shadow, military brackets; on the 4C an overhead moment's halo) or
// the rim icon, the tag (halo and text), an overhead moment's look arrow (4C), and on
// the 4C the pieces of its trail and heading line (they keep their own diff: see
// "Heading lines and trails"). Every pixel a part's draw code can change must lie
// inside its rect, for the
// view as it is drawn: region rebuilds clip each part by its rect, and the glide and
// poll diffs repaint a changed plane through its parts' old and new rects
// (planeDirtyRects()), so a pixel drawn outside them stays behind on the panel as a
// trail or ghost. On the 4C the rects are exact (icon extents from the icon cache, tag
// ink from the font, cached in the view as sym_ext / tag_ext); elsewhere they are
// conservative boxes. The simulator checks the contract with FLIGHTSCNR_SIM_SELFCHECK.
//
// A new per-plane extra (fade, trail, heading line, climb arrow on the tag) either
// stays inside an existing part's rect (then widen that part's extent where it is
// set: setSymbolExtent() / setTagExtent()), or becomes a part of its own: a rect
// function here (cached in PlaneView when costly, and kept current where the view
// moves, animatePlaneViews()), its own paint call in drawAircraftLayer() (clippable
// when it draws runs into the buffer: see paintClippedItem()), a slot in
// planeDirtyRects() (raise kMaxPlaneRects), and in markerLookChanged() whatever
// changes its pixels without moving any rect.
//
// Plane fades (4C) change no rect: a faded part is mixed back toward what was under it
// inside its own rect (drawAtAlpha()), and its opacity is in markerLookChanged().
// Fading-out ghosts are drawn through the same parts and rects as live planes.

/** Half-side of a box that holds the full symbol at any heading. The icon is sc(28)
 *  square and rotates, so its corners reach ~sc(20); half + pad covers that. Some
 *  icons are drawn larger (the glider at 150%): never less than the farthest pixel
 *  the icon rasterizer can light for the largest of them. */
int symbolBoundHalfPx() {
  static const int half =
      std::max(aircraftSymbolHalfPx() + ui::sc(6), aircraft_symbol::fullReachPx());
  return half;
}

/** Same for the compact rim icon (its corners reach ~1.4x the half-side). */
int dotBoundRadiusPx() {
  static const int r = std::max({aircraft_symbol::radiusPx() / 2 + 4,
                                 aircraft_symbol::compactHalfPx() * 3 / 2 + 2,
                                 aircraft_symbol::compactReachPx()});
  return r;
}

IntRect extentRect(int x, int y, const aircraft_icon::Extent& e) {
  return IntRect(x + e.x0, y + e.y0, e.x1 - e.x0, e.y1 - e.y0);
}

/** Full symbol on the grid. */
IntRect symbolBounds(const PlaneView& v) {
  if (kPreciseRepaint) {
    return extentRect(v.x, v.y, v.sym_ext);
  }
  const int half = symbolBoundHalfPx();
  return IntRect(v.x - half, v.y - half, 2 * half + 1, 2 * half + 1);
}

/** Rim icon of a plane beyond the range. */
IntRect dotBounds(const PlaneView& v) {
  if (kPreciseRepaint) {
    return extentRect(v.x, v.y, v.sym_ext);
  }
  const int r = dotBoundRadiusPx();
  return IntRect(v.x - r, v.y - r, 2 * r + 1, 2 * r + 1);
}

/** Tag (only for a placed tag). */
IntRect tagBounds(const PlaneView& v) {
  if (kPreciseRepaint) {
    return extentRect(v.tag_box.x, v.tag_box.y, v.tag_ext);
  }
  const int pad = ui::sc(6);
  return IntRect(v.tag_box.x - pad, v.tag_box.y - pad, v.tag_box.w + 2 * pad,
                 v.tag_box.h + 2 * pad);
}

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
// --- Heading lines and trails (4C) ---------------------------------------------------
// Two more plane parts, under every symbol and tag (Look > Heading lines, Trails):
//  - Heading line: a faint line ahead of a moving plane's nose, as far as it flies in
//    about a minute (kHeadingLeadS), from kHeadingMinPx to kHeadingMaxPx past the nose.
//  - Trail: the plane's last positions (ui/plane_trails), as a thin line that fades
//    toward its oldest end. Its newest segment runs from the last point to where the
//    plane is drawn now.
// Both are strokes (drawStroke()): butt-ended, anti-aliased, the plane's base colour at
// a set opacity, cut in pieces of at most kPiecePx so a diagonal does not get a big
// dirty box. Every piece is an item of its own with its exact rect (strokeRect()).
//
// The geometry as drawn is kept per view in s_vec_cur (1/8 px fixed point, so it
// compares exactly), and as on the panel in s_vec_prev; the diff
// (addChangedVectorBounds()) repaints only the pieces that changed. A trail segment
// keeps its pixels until a point is added or dropped next to it or its fade steps
// (kTrailLevels steps over the whole history), so a gliding plane repaints its newest
// segment and its heading line, not its whole trail.

constexpr float kVecQ = 8.0f;  ///< fixed point: 1/8 px
constexpr size_t kTrailPts = plane_trails::kMaxPoints;
constexpr int kTrailLevels = 8;
constexpr float kTrailHalfW = 0.8f;
constexpr float kHeadingHalfW = 0.7f;
constexpr uint32_t kTrailAlphaMax = 215;
constexpr float kHeadingAlpha = 170.0f;
constexpr float kHeadingAlphaTip = 40.0f;
constexpr float kPiecePx = 16.0f;
constexpr float kHeadingLeadS = 60.0f;
/** Heading line length past the nose, in panel px. */
constexpr float kHeadingMinPx = 10.0f;
constexpr float kHeadingMaxPx = 60.0f;
/** A new trail point once the plane is this far from the last one (panel px). */
constexpr float kTrailStepPx = 24.0f;

/** What one plane's heading line and trail look like as drawn. */
struct PlaneVectors {
  uint32_t key = 0;  ///< label key; 0 = nothing drawn
  uint16_t color = 0;
  bool heading = false;
  int16_t h[4] = {};  ///< heading line: nose x, y, tip x, y (1/8 px)
  uint8_t n = 0;      ///< trail points; with any, the newest segment ends at (cx, cy)
  uint32_t seq0 = 0;  ///< plane_trails seq of point 0
  int16_t cx = 0;     ///< plane center (whole px)
  int16_t cy = 0;
  IntRect trail_box;  ///< every trail piece's rect lies inside it
  int16_t tx[kTrailPts] = {};
  int16_t ty[kTrailPts] = {};
};

using VectorArray = PlaneVectors[services::adsb::kMaxAircraft];
/** Per view (same index as s_views). */
FS_BIG_STATIC(VectorArray, s_vec_cur)
#define s_vec_cur FS_BIG_STATIC_REF(s_vec_cur)
/** As on the panel (saved with the markers, savePrevAircraftMarkers()). */
FS_BIG_STATIC(VectorArray, s_vec_prev)
#define s_vec_prev FS_BIG_STATIC_REF(s_vec_prev)
size_t s_vec_prev_count = 0;
bool s_vec_prev_used[services::adsb::kMaxAircraft] = {};

/** One straight stroke: ends in px, half width, colour at an opacity (0..255) that
 *  runs from alpha at the start to alpha_end at the end. */
struct Stroke {
  float x0;
  float y0;
  float x1;
  float y1;
  float hw;
  uint16_t color;
  float alpha;
  float alpha_end;
};

/** Every pixel drawStroke() can change. Coverage reaches zero hw + 0.5 px across the
 *  line and 0.5 px past each end, so hw + 1 all round holds it. */
IntRect strokeRect(const Stroke& s) {
  const float pad = s.hw + 1.0f;
  const int x0 = static_cast<int>(floorf(std::min(s.x0, s.x1) - pad));
  const int y0 = static_cast<int>(floorf(std::min(s.y0, s.y1) - pad));
  const int x1 = static_cast<int>(ceilf(std::max(s.x0, s.x1) + pad));
  const int y1 = static_cast<int>(ceilf(std::max(s.y0, s.y1) + pad));
  return IntRect(x0, y0, x1 - x0 + 1, y1 - y0 + 1);
}

/** Anti-aliased stroke with butt ends into s_draw's framebuffer, through `clip` when
 *  given. Pieces of one line meet without a seam: at a shared end each covers its half
 *  of the pixel. False (nothing drawn) without a framebuffer. */
bool drawStroke(const Stroke& s, const hardware::RowClip* clip) {
  uint16_t* fb = s_draw->framebuffer();
  if (fb == nullptr) {
    return false;
  }
  const float dx = s.x1 - s.x0;
  const float dy = s.y1 - s.y0;
  const float len = sqrtf(dx * dx + dy * dy);
  if (!(len > 1e-3f) || (s.alpha <= 0.0f && s.alpha_end <= 0.0f)) {
    return true;
  }
  const int fw = s_draw->framebufferWidth();
  const int fh = s_draw->framebufferHeight();
  const IntRect r = strokeRect(s);
  const int bx0 = std::max(0, r.x);
  const int by0 = std::max(0, r.y);
  const int bx1 = std::min(fw - 1, r.x + r.w - 1);
  const int by1 = std::min(fh - 1, r.y + r.h - 1);
  const float ux = dx / len;
  const float uy = dy / len;
  const float reach = s.hw + 0.5f;
  const float alpha_per_px = (s.alpha_end - s.alpha) / len;
  for (int y = by0; y <= by1; ++y) {
    const float py = static_cast<float>(y) - s.y0;
    // Columns (from x0) where |across| < reach and -0.5 < along < len + 0.5.
    float lo = static_cast<float>(bx0) - s.x0;
    float hi = static_cast<float>(bx1) - s.x0;
    if (fabsf(uy) > 1e-4f) {
      float a = (py * ux - reach) / uy;
      float b = (py * ux + reach) / uy;
      if (a > b) {
        std::swap(a, b);
      }
      lo = std::max(lo, a);
      hi = std::min(hi, b);
    } else if (fabsf(py) >= reach) {
      continue;
    }
    if (fabsf(ux) > 1e-4f) {
      float a = (-0.5f - py * uy) / ux;
      float b = (len + 0.5f - py * uy) / ux;
      if (a > b) {
        std::swap(a, b);
      }
      lo = std::max(lo, a);
      hi = std::min(hi, b);
    } else if (py * uy < -0.5f || py * uy > len + 0.5f) {
      continue;
    }
    if (lo > hi) {
      continue;
    }
    const int xa = std::max(bx0, static_cast<int>(floorf(s.x0 + lo)));
    const int xb = std::min(bx1, static_cast<int>(ceilf(s.x0 + hi)));
    uint16_t* row = fb + static_cast<size_t>(y) * static_cast<size_t>(fw);
    hardware::forEachClipped(clip, y, xa, xb + 1, [&](int a, int b) {
      for (int x = a; x < b; ++x) {
        const float px = static_cast<float>(x) - s.x0;
        const float u = px * ux + py * uy;
        const float v = fabsf(px * uy - py * ux);
        const float across = std::min(1.0f, reach - v);
        const float along = std::min({1.0f, u + 0.5f, len + 0.5f - u});
        if (across <= 0.0f || along <= 0.0f) {
          continue;
        }
        const float alpha = s.alpha + alpha_per_px * std::min(std::max(u, 0.0f), len);
        const uint32_t a8 = static_cast<uint32_t>(across * along * alpha + 0.5f);
        if (a8 >= 8) {
          row[x] = hardware::aa::blend565(s.color, row[x], a8);
        }
      }
    });
  }
  return true;
}

/** fn(piece) for each piece of `s`, at most kPiecePx long, in order. */
template <typename Fn>
void forEachPiece(const Stroke& s, Fn&& fn) {
  const float dx = s.x1 - s.x0;
  const float dy = s.y1 - s.y0;
  const float len = sqrtf(dx * dx + dy * dy);
  const int n = std::max(1, static_cast<int>(ceilf(len / kPiecePx)));
  for (int k = 0; k < n; ++k) {
    const float t0 = static_cast<float>(k) / static_cast<float>(n);
    const float t1 = static_cast<float>(k + 1) / static_cast<float>(n);
    Stroke p = s;
    p.x0 = s.x0 + dx * t0;
    p.y0 = s.y0 + dy * t0;
    p.alpha = s.alpha + (s.alpha_end - s.alpha) * t0;
    if (k + 1 < n) {
      p.x1 = s.x0 + dx * t1;
      p.y1 = s.y0 + dy * t1;
      p.alpha_end = s.alpha + (s.alpha_end - s.alpha) * t1;
    }
    fn(p);
  }
}

/** Opacity of the trail segment `idx` segments back from the plane (0 = newest): in
 *  kTrailLevels steps over the whole history, so a segment's fade steps a few times
 *  while it ages, not on every new point. */
uint32_t trailAlpha(int idx) {
  const int level =
      std::min(kTrailLevels - 1, idx * kTrailLevels / static_cast<int>(kTrailPts));
  return kTrailAlphaMax * static_cast<uint32_t>(kTrailLevels - level) /
         static_cast<uint32_t>(kTrailLevels);
}

/** A trail segment as drawn: ends in 1/8 px, its fade. */
struct TrailSeg {
  int16_t x0;
  int16_t y0;
  int16_t x1;
  int16_t y1;
  uint32_t alpha;

  bool operator==(const TrailSeg& o) const {
    return x0 == o.x0 && y0 == o.y0 && x1 == o.x1 && y1 == o.y1 && alpha == o.alpha;
  }
};

/** Segment j of pv's trail, 0 = oldest; j = n - 1 is the newest (to the plane). */
TrailSeg trailSeg(const PlaneVectors& pv, int j) {
  const int n = pv.n;
  TrailSeg s{pv.tx[j], pv.ty[j], 0, 0, trailAlpha(n - 1 - j)};
  if (j == n - 1) {
    s.x1 = static_cast<int16_t>(pv.cx * static_cast<int>(kVecQ));
    s.y1 = static_cast<int16_t>(pv.cy * static_cast<int>(kVecQ));
  } else {
    s.x1 = pv.tx[j + 1];
    s.y1 = pv.ty[j + 1];
  }
  return s;
}

Stroke trailStroke(const TrailSeg& t, uint16_t color) {
  const float a = static_cast<float>(t.alpha);
  return Stroke{t.x0 / kVecQ, t.y0 / kVecQ, t.x1 / kVecQ, t.y1 / kVecQ, kTrailHalfW, color, a, a};
}

/** Fades out toward its tip, so it reads as "ahead" and differs from a trail. */
Stroke headingStroke(const PlaneVectors& pv) {
  return Stroke{pv.h[0] / kVecQ, pv.h[1] / kVecQ, pv.h[2] / kVecQ, pv.h[3] / kVecQ,
                kHeadingHalfW, pv.color, kHeadingAlpha, kHeadingAlphaTip};
}

int16_t toVecQ(float px) { return static_cast<int16_t>(lroundf(px * kVecQ)); }

bool headingLinesOn() { return ui::look::enabled(ui::look::Feature::HeadingLines); }
bool trailsOn() { return ui::look::enabled(ui::look::Feature::Trails); }

/** What trail points belong to: the map center and the range (a new range starts the
 *  trails over). */
uint32_t trailFrameSignature() {
  const float label_km = radar::scaleActive().label_km;
  uint32_t h = motionFrameSignature();
  const uint8_t* b = reinterpret_cast<const uint8_t*>(&label_km);
  for (size_t i = 0; i < sizeof(label_km); ++i) {
    h = (h ^ b[i]) * 16777619u;
  }
  return h;
}

/**
 * s_vec_cur from the views as they are now: feeds each plane's drawn position to its
 * trail (which adds a point when one is due), then works out the heading line and the
 * trail in screen px. `reuse` (glide frames: same views, scale and facing): trail
 * points already projected last time are copied, not projected again.
 */
void buildPlaneVectors(uint32_t now_ms, bool reuse) {
  const bool heading_on = headingLinesOn();
  const bool trails_on = trailsOn();
  const services::adsb::Aircraft* planes = services::adsb::aircraftList();
  const float px_per_km =
      static_cast<float>(radar::kGridOuterRadius) / radar::scaleActive().label_km;
  if (trails_on && !reuse) {
    plane_trails::beginPass(trailFrameSignature());
  }
  for (size_t i = 0; i < s_view_count; ++i) {
    PlaneView& v = s_views[i];
    PlaneVectors& pv = s_vec_cur[i];
    if (planes == nullptr || (!heading_on && !trails_on)) {
      pv.key = 0;
      pv.n = 0;
      pv.heading = false;
      continue;
    }
    const services::adsb::Aircraft& p = planes[v.index];
    const uint32_t key = s_aircraft_label_keys[v.index];
    const bool moving = mayGlide(p) && std::isfinite(p.gs_knots) &&
                        p.gs_knots >= plane_motion::kMinGlideKnots;
    // What the projected points were made for, before pv is rewritten.
    const bool can_reuse = reuse && pv.key == key && v.in_range;
    const uint32_t old_seq0 = pv.seq0;
    const uint8_t old_n = pv.n;
    pv.key = v.in_range ? key : 0;
    pv.color = v.base_color;
    pv.cx = v.x;
    pv.cy = v.y;
    pv.heading = false;
    pv.n = 0;

    if (trails_on) {
      const int slot =
          plane_trails::update(v.trail_slot, key, v.east_km, v.north_km, v.in_range && moving,
                               kTrailStepPx / px_per_km, now_ms);
      v.trail_slot = static_cast<int8_t>(slot);
      const size_t n = v.in_range ? plane_trails::pointCount(slot) : 0;
      if (n > 0) {
        const uint32_t seq0 = plane_trails::point(slot, 0).seq;
        int min_x = pv.cx * static_cast<int>(kVecQ);
        int max_x = min_x;
        int min_y = pv.cy * static_cast<int>(kVecQ);
        int max_y = min_y;
        for (size_t j = 0; j < n; ++j) {
          const uint32_t seq = seq0 + static_cast<uint32_t>(j);
          // Points only ever go at the old end, so the copy reads at or after j.
          if (can_reuse && seq >= old_seq0 && seq - old_seq0 < old_n) {
            const size_t from = seq - old_seq0;
            pv.tx[j] = pv.tx[from];
            pv.ty[j] = pv.ty[from];
          } else {
            const plane_trails::Point pt = plane_trails::point(slot, j);
            float ex = 0.0f;
            float ny = 0.0f;
            rotateEastNorthForFacing(pt.east_km, pt.north_km, &ex, &ny);
            pv.tx[j] = toVecQ(static_cast<float>(radar::kCenterX) + ex * px_per_km);
            pv.ty[j] = toVecQ(static_cast<float>(radar::kCenterY) - ny * px_per_km);
          }
          min_x = std::min<int>(min_x, pv.tx[j]);
          max_x = std::max<int>(max_x, pv.tx[j]);
          min_y = std::min<int>(min_y, pv.ty[j]);
          max_y = std::max<int>(max_y, pv.ty[j]);
        }
        pv.n = static_cast<uint8_t>(n);
        pv.seq0 = seq0;
        pv.trail_box = strokeRect(Stroke{min_x / kVecQ, min_y / kVecQ, max_x / kVecQ,
                                         max_y / kVecQ, kTrailHalfW, 0, 0.0f, 0.0f});
      }
    }

    if (heading_on && v.in_range && moving) {
      const float lead_px =
          p.gs_knots * (radar::kNauticalMileKm / 3600.0f) * kHeadingLeadS * px_per_km;
      // From just inside the nose (the icon covers the start) to where the plane will
      // be, but always a little past the nose and never far across the scope.
      const float r0 = static_cast<float>(aircraftSymbolHalfPx()) * 0.75f;
      const float r1 = std::min(std::max(lead_px, r0 + kHeadingMinPx), r0 + kHeadingMaxPx);
      const float rad = v.disp_track * 0.01745329252f;
      const float sx = sinf(rad);
      const float sy = -cosf(rad);
      pv.h[0] = toVecQ(static_cast<float>(v.x) + sx * r0);
      pv.h[1] = toVecQ(static_cast<float>(v.y) + sy * r0);
      pv.h[2] = toVecQ(static_cast<float>(v.x) + sx * r1);
      pv.h[3] = toVecQ(static_cast<float>(v.y) + sy * r1);
      pv.heading = true;
    }
  }
  if (trails_on && !reuse) {
    plane_trails::endPass(now_ms);
  }
}

/** Trails of every plane on the grid, then their heading lines: under every symbol. */
void drawPlaneVectors() {
  for (size_t d = 0; d < s_sym_order_count; ++d) {
    const PlaneVectors& pv = s_vec_cur[s_sym_order[d]];
    if (pv.key == 0 || pv.n == 0) {
      continue;
    }
    if (s_paint_region != nullptr && !regionTouches(*s_paint_region, pv.trail_box)) {
      continue;
    }
    // Region rebuilds: skip runs of kGroup segments whose box misses the region (a
    // trail can loop across the scope; most of it is usually nowhere near the
    // region), before testing each piece.
    constexpr int kGroup = 8;
    for (int j0 = 0; j0 < pv.n; j0 += kGroup) {
      const int j1 = std::min<int>(j0 + kGroup, pv.n);  // segments [j0, j1)
      if (s_paint_region != nullptr) {
        int x0 = pv.tx[j0];
        int x1 = x0;
        int y0 = pv.ty[j0];
        int y1 = y0;
        auto grow = [&](int x, int y) {
          x0 = std::min(x0, x);
          x1 = std::max(x1, x);
          y0 = std::min(y0, y);
          y1 = std::max(y1, y);
        };
        for (int j = j0 + 1; j < j1; ++j) {
          grow(pv.tx[j], pv.ty[j]);
        }
        if (j1 < pv.n) {
          grow(pv.tx[j1], pv.ty[j1]);
        } else {
          grow(pv.cx * static_cast<int>(kVecQ), pv.cy * static_cast<int>(kVecQ));
        }
        const IntRect box = strokeRect(
            Stroke{x0 / kVecQ, y0 / kVecQ, x1 / kVecQ, y1 / kVecQ, kTrailHalfW, 0, 0.0f, 0.0f});
        if (!regionTouches(*s_paint_region, box)) {
          continue;
        }
      }
      for (int j = j0; j < j1; ++j) {
        forEachPiece(trailStroke(trailSeg(pv, j), pv.color), [&](const Stroke& piece) {
          paintClippedItem(strokeRect(piece), [&](const hardware::RowClip* clip) {
            return drawStroke(piece, clip);
          });
        });
      }
    }
  }
  for (size_t d = 0; d < s_sym_order_count; ++d) {
    const PlaneVectors& pv = s_vec_cur[s_sym_order[d]];
    if (pv.key == 0 || !pv.heading) {
      continue;
    }
    const Stroke line = headingStroke(pv);
    if (s_paint_region != nullptr && !regionTouches(*s_paint_region, strokeRect(line))) {
      continue;
    }
    forEachPiece(line, [&](const Stroke& piece) {
      paintClippedItem(strokeRect(piece),
                       [&](const hardware::RowClip* clip) { return drawStroke(piece, clip); });
    });
  }
}

void addStrokeRects(const Stroke& s, RegionList* out) {
  forEachPiece(s, [&](const Stroke& piece) { regionAdd(out, strokeRect(piece)); });
}

/** Every piece of pv, for a plane that came or went. */
void addAllVectorRects(const PlaneVectors& pv, RegionList* out) {
  if (pv.heading) {
    addStrokeRects(headingStroke(pv), out);
  }
  for (int j = 0; j < pv.n; ++j) {
    addStrokeRects(trailStroke(trailSeg(pv, j), pv.color), out);
  }
}

/** One plane as on the panel (p) and now (c): add the pieces that differ. True when
 *  any did. */
bool addVectorChange(const PlaneVectors& p, const PlaneVectors& c, RegionList* out) {
  if (p.color != c.color) {
    addAllVectorRects(p, out);
    addAllVectorRects(c, out);
    return true;
  }
  bool changed = false;
  if (p.heading != c.heading || (c.heading && memcmp(p.h, c.h, sizeof(c.h)) != 0)) {
    changed = true;
    if (p.heading) {
      addStrokeRects(headingStroke(p), out);
    }
    if (c.heading) {
      addStrokeRects(headingStroke(c), out);
    }
  }
  // Trail segments match by the seq of their older point; the newest (to the plane)
  // matches the newest.
  uint64_t prev_same = 0;  // bit j: p's segment j is drawn unchanged now
  for (int j = 0; j < c.n; ++j) {
    int pj = -1;
    if (j == c.n - 1) {
      pj = p.n > 0 ? p.n - 1 : -1;
    } else {
      const int64_t k = static_cast<int64_t>(c.seq0) + j - static_cast<int64_t>(p.seq0);
      pj = (k >= 0 && k < p.n - 1) ? static_cast<int>(k) : -1;
    }
    const TrailSeg cs = trailSeg(c, j);
    if (pj >= 0 && trailSeg(p, pj) == cs) {
      prev_same |= uint64_t{1} << pj;
      continue;
    }
    addStrokeRects(trailStroke(cs, c.color), out);
    changed = true;
  }
  for (int j = 0; j < p.n; ++j) {
    if ((prev_same & (uint64_t{1} << j)) == 0) {
      addStrokeRects(trailStroke(trailSeg(p, j), p.color), out);
      changed = true;
    }
  }
  return changed;
}

/** Heading lines and trail segments that changed since the panel was last brought up
 *  to date (s_vec_prev), old and new. True when there were any. */
bool addChangedVectorBounds(RegionList* out) {
  bool any = false;
  memset(s_vec_prev_used, 0, sizeof(s_vec_prev_used));
  for (size_t c = 0; c < s_view_count; ++c) {
    const PlaneVectors& cur = s_vec_cur[c];
    if (cur.key == 0) {
      continue;
    }
    int prev_i = -1;
    if (c < s_vec_prev_count && !s_vec_prev_used[c] && s_vec_prev[c].key == cur.key) {
      prev_i = static_cast<int>(c);
    }
    for (size_t p = 0; prev_i < 0 && p < s_vec_prev_count; ++p) {
      if (!s_vec_prev_used[p] && s_vec_prev[p].key == cur.key) {
        prev_i = static_cast<int>(p);
      }
    }
    if (prev_i < 0) {
      addAllVectorRects(cur, out);
      any = any || cur.heading || cur.n > 0;
      continue;
    }
    s_vec_prev_used[prev_i] = true;
    any = addVectorChange(s_vec_prev[prev_i], cur, out) || any;
  }
  for (size_t p = 0; p < s_vec_prev_count; ++p) {
    if (!s_vec_prev_used[p] && s_vec_prev[p].key != 0) {
      addAllVectorRects(s_vec_prev[p], out);
      any = any || s_vec_prev[p].heading || s_vec_prev[p].n > 0;
    }
  }
  return any;
}

void saveVectorsAsDrawn() {
  for (size_t i = 0; i < s_view_count; ++i) {
    s_vec_prev[i] = s_vec_cur[i];
  }
  s_vec_prev_count = s_view_count;
}
#endif  // FLIGHTSCNR_BOARD_WAVESHARE_P4_4C

uint16_t viewColor(const PlaneView& v, bool pulse_on) {
  if (!v.highlighted) {
    return v.base_color;
  }
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  if (v.moment > 0 && !v.emergency) {
    pulse_on = true;  // its overhead moment holds the highlight steady (emergencies blink)
  }
#endif
  if (!pulse_on) {
    return radar::kColorGrid;
  }
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  if (v.notable && !v.emergency) {
    return tft.color565(255, 60, 220);  // notable aircraft pulse magenta
  }
#endif
  // With type colors the pulse keeps the class color so it stays recognizable.
  return v.emergency                            ? radar::kColorAlertEmergency
         : services::alert::typeColorsEnabled() ? v.base_color
                                                : radar::kColorAlertMilitary;
}

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
/**
 * Military marker that does not depend on color: four corner brackets ("target box")
 * around the icon, in the icon's color. The owner is red-green colour blind, so the
 * red military icon alone could pass for an airliner. Inside symbolBounds():
 * setSymbolExtent() adds it.
 */
void drawMilitaryBrackets(int cx, int cy, uint16_t color, int scale_pct) {
  const BracketGeom g = militaryBracketGeom(scale_pct);
  const float hw = g.hw;
  const int half = g.half;
  const int leg = g.leg;
  for (int sx = -1; sx <= 1; sx += 2) {
    for (int sy = -1; sy <= 1; sy += 2) {
      const int x = cx + sx * half;
      const int y = cy + sy * half;
      s_draw->drawWideLine(x, y, x - sx * leg, y, hw, color);
      s_draw->drawWideLine(x, y, x, y - sy * leg, hw, color);
    }
  }
}
#endif

/** Opacity a view's parts are drawn at: its fade, times its cloud opacity. */
uint8_t drawnAlpha(const PlaneView& v) {
  if (v.cloud >= 255) {
    return v.alpha;
  }
  return static_cast<uint8_t>((static_cast<uint32_t>(v.alpha) * v.cloud + 127) / 255);
}

/** One plane part at opacity `alpha` (see drawAtAlpha()); elsewhere than the 4C, as is. */
template <typename DrawFn>
bool faded(const IntRect& bounds, uint8_t alpha, DrawFn&& draw) {
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  return drawAtAlpha(bounds, alpha, draw);
#else
  (void)bounds;
  (void)alpha;
  return draw();
#endif
}

/**
 * Planes, tags and overlays from the cached views, in their fixed stacking order.
 * The overhead sign is drawn as it stands: it picks its plane in
 * refreshViewsAndSign(), before the tags are placed around it.
 */
void drawAircraftLayer() {
  const services::adsb::Aircraft* planes = services::adsb::aircraftList();
  if (planes == nullptr) {
    return;
  }

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  // Under everything: the empty scope's slow glow around the "you are here" dot.
  if (s_glow_level != 0) {
    paintItem(idleGlowRect(), [&] { drawIdleGlow(); });
  }
  // Then trails and heading lines, under every plane and tag.
  drawPlaneVectors();
  // Overhead moment halos first, under every plane: they light the map, not the
  // neighbours. Part of their plane's symbol (inside sym_ext), painted ahead of it.
  for (size_t d = 0; d < s_sym_order_count; ++d) {
    const PlaneView& v = s_views[s_sym_order[d]];
    if (v.moment == 0) {
      continue;
    }
    const int r = momentHaloRadius(v.moment);
    paintClippedItem(IntRect(v.x - r, v.y - r, 2 * r + 1, 2 * r + 1),
                     [&](const hardware::RowClip* clip) {
                       return drawMomentHalo(v.x, v.y, v.moment, clip);
                     });
  }
#endif

  // Each part at its view's opacity (faded(): plane fades, 4C; always 255 elsewhere).
  auto paintDot = [&](const PlaneView& v, const services::adsb::Aircraft& plane) {
    const IntRect b = dotBounds(v);
    paintClippedItem(b, [&](const hardware::RowClip* clip) {
      return faded(b, drawnAlpha(v), [&] {
        return aircraft_symbol::drawCompact(*s_draw, v.x, v.y, v.disp_track, v.base_color,
                                            &plane, clip);
      });
    });
  };
  const bool pulse_on = services::alert::pulsePhase();
  auto paintSymbol = [&](const PlaneView& v, const services::adsb::Aircraft& plane) {
    const IntRect b = symbolBounds(v);
    paintClippedItem(b, [&](const hardware::RowClip* clip) {
      if (clip != nullptr && v.military) {
        return false;  // the brackets are strokes: they do not clip
      }
      return faded(b, drawnAlpha(v), [&] {
        const uint16_t color = viewColor(v, pulse_on);
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
        const int scale_pct = overhead_moment::scalePct(v.moment);
#else
        const int scale_pct = 100;
#endif
        if (!aircraft_symbol::draw(*s_draw, v.x, v.y, v.disp_track, color, &plane, clip,
                                   scale_pct)) {
          return false;
        }
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
        if (v.military) {
          drawMilitaryBrackets(v.x, v.y, color, scale_pct);
        }
#endif
        return true;
      });
    });
  };
  auto paintTag = [&](const PlaneView& v) {
    if (v.tag_box.empty()) {
      return;
    }
    const IntRect b = tagBounds(v);
    paintClippedItem(b, [&](const hardware::RowClip* clip) {
      return faded(b, drawnAlpha(v), [&] { return drawTagForView(v, clip); });
    });
  };
  const bool tags_shown = !ui::displayPrefsHideBlipDetails();

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  // Fading-out ghosts under the live planes, each kind under its live kind.
  for (size_t g = 0; g < s_ghost_count; ++g) {
    if (s_ghosts[g].v.beyond) {
      paintDot(s_ghosts[g].v, s_ghosts[g].plane);
    }
  }
#endif
  for (size_t d = 0; d < s_dot_order_count; ++d) {
    const PlaneView& v = s_views[s_dot_order[d]];
    paintDot(v, planes[v.index]);
  }
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  for (size_t g = 0; g < s_ghost_count; ++g) {
    if (!s_ghosts[g].v.beyond) {
      paintSymbol(s_ghosts[g].v, s_ghosts[g].plane);
    }
  }
#endif
  for (size_t d = 0; d < s_sym_order_count; ++d) {
    const PlaneView& v = s_views[s_sym_order[d]];
    paintSymbol(v, planes[v.index]);
  }
  if (tags_shown) {
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
    for (size_t g = 0; g < s_ghost_count; ++g) {
      if (!s_ghosts[g].v.beyond) {
        paintTag(s_ghosts[g].v);
      }
    }
#endif
    // Sorted farthest-first, so the closest tags draw last and land on top of
    // whatever residual overlap the resolver could not avoid.
    for (size_t d = 0; d < s_sym_order_count; ++d) {
      paintTag(s_views[s_sym_order[d]]);
    }
  }
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  // Over the planes and tags, under the link badge. The sign needs the target
  // buffer for its see-through backing; direct-to-panel fallbacks get a solid one.
  {
    IntRect band;
    if (overheadSignBounds(&band.x, &band.y, &band.w, &band.h)) {
      paintItem(grownRect(band, 2), [&] {
        if (s_draw == &s_content.gfx()) {
          overheadSignDraw(*s_draw, s_content.bufferMut(), s_content.width(),
                           s_content.height());
        } else {
          overheadSignDraw(*s_draw, nullptr, 0, 0);
        }
      });
    }
  }
  // Overhead moment look arrows, over the sign (one may point down through it).
  for (size_t d = 0; d < s_sym_order_count; ++d) {
    const PlaneView& v = s_views[s_sym_order[d]];
    if (v.moment == 0) {
      continue;
    }
    paintClippedItem(momentArrowRect(v.moment_arrow_deg), [&](const hardware::RowClip* clip) {
      return drawMomentArrow(v.moment_arrow_deg, v.moment, clip);
    });
  }
#endif
  {
    IntRect badge;
    if (linkBadgeBox(&badge)) {
      paintItem(grownRect(badge, 2), [&] { drawLinkBadge(); });
    }
  }
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  {
    const IntRect mute = muteIconRect();
    if (s_paint_region == nullptr || regionTouches(*s_paint_region, mute)) {
      s_mute_icon_drawn = muteIconShown();
    }
    if (muteIconShown()) {
      paintItem(mute, [&] { drawMuteIcon(); });
    }
    const IntRect air_badge = airlinerBadgeRect();
    if (s_paint_region == nullptr || regionTouches(*s_paint_region, air_badge)) {
      s_airliner_badge_drawn = airlinerBadgeShown();
    }
    if (airlinerBadgeShown()) {
      paintItem(air_badge, [&] { drawAirlinerBadge(); });
    }
    const IntRect toast = soundToastRect();
    if (s_paint_region == nullptr || regionTouches(*s_paint_region, toast)) {
      s_sound_toast_drawn = s_sound_toast_until_ms != 0;
    }
    if (s_sound_toast_until_ms != 0) {
      paintItem(grownRect(toast, 1), [&] { drawSoundToast(); });
    }
  }
  {
    // Sky events: ISS marker, then the banner (top band).
    IntRect banner;
    IntRect marker;
    if (ui::sky::overlayDrawBounds(&banner.x, &banner.y, &banner.w, &banner.h, &marker.x,
                                   &marker.y, &marker.w, &marker.h)) {
      if (!rectEmpty(marker)) {
        paintItem(marker, [&] { ui::sky::drawRadarMarker(*s_draw); });
      }
      if (!rectEmpty(banner)) {
        paintItem(banner, [&] { ui::sky::drawRadarBanner(*s_draw); });
      }
    }
  }
#endif
  s_draw->setTextDatum(TextDatum::TopLeft);
}

/**
 * Let the overhead sign pick its plane, then rebuild the views. In that order: the
 * sign's band is a blocked area for the tag layout. True when the sign changed.
 */
bool refreshViewsAndSign() {
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  const bool sign_changed = overheadSignUpdate();
#else
  const bool sign_changed = false;
#endif
  refreshPlaneViews();
  return sign_changed;
}

/** Full aircraft layer onto the current target (refreshes the views first). */
void drawAircraft() {
  refreshViewsAndSign();
  drawAircraftLayer();
}

// --- Background label mask -------------------------------------------------------
// One bit per pixel, set where a background label (compass letters, range labels,
// rain time) changed the background. The alert ring skips those pixels, so the
// labels stay on top of it.

constexpr size_t kLabelMaskStride = (static_cast<size_t>(radar::kSize) + 7) / 8;
uint8_t* s_label_mask = nullptr;
/** True while rebuildBackgroundSprite() draws its labels into the mask. */
bool s_label_mask_capture = false;

void clearLabelMask() {
  if (s_label_mask == nullptr) {
    s_label_mask = static_cast<uint8_t*>(heap_caps_malloc(
        kLabelMaskStride * radar::kSize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  }
  if (s_label_mask != nullptr) {
    memset(s_label_mask, 0, kLabelMaskStride * radar::kSize);
  }
}

/** Text box for a datum, from advance width and font height. */
IntRect textBoxForDatum(const char* text, int x, int y, TextDatum datum) {
  const int w = s_draw->textWidth(text);
  const int h = s_draw->fontHeight();
  int left = x;
  int top = y;
  switch (datum) {
    case TextDatum::TopCenter:
    case TextDatum::MiddleCenter:
    case TextDatum::BottomCenter:
      left = x - w / 2;
      break;
    case TextDatum::TopRight:
    case TextDatum::MiddleRight:
    case TextDatum::BottomRight:
      left = x - w;
      break;
    default:
      break;
  }
  switch (datum) {
    case TextDatum::MiddleLeft:
    case TextDatum::MiddleCenter:
    case TextDatum::MiddleRight:
      top = y - h / 2;
      break;
    case TextDatum::BottomLeft:
    case TextDatum::BottomCenter:
    case TextDatum::BottomRight:
      top = y - h;
      break;
    default:
      break;
  }
  return IntRect{left, top, w, h};
}

/** drawString for background labels; records the pixels it changed in the mask. */
void drawGridLabelString(const char* text, int x, int y, TextDatum datum) {
  s_draw->setTextDatum(datum);
  if (!s_label_mask_capture || s_label_mask == nullptr || !s_bg_ready ||
      s_draw != &s_bg.gfx()) {
    s_draw->drawString(text, x, y);
    return;
  }
  // Generous margin: the drawn glyphs follow their own bounds, not the advance box.
  const IntRect box = clampRectToScreen(grownRect(textBoxForDatum(text, x, y, datum), ui::sc(6)));
  if (rectEmpty(box) || !ensureSaveBuf(static_cast<size_t>(box.w) * box.h)) {
    s_draw->drawString(text, x, y);
    return;
  }
  const uint16_t* bg = s_bg.buffer();
  const int stride = s_bg.width();
  for (int row = 0; row < box.h; ++row) {
    memcpy(s_save_buf + static_cast<size_t>(row) * box.w,
           bg + static_cast<size_t>(box.y + row) * stride + box.x,
           static_cast<size_t>(box.w) * sizeof(uint16_t));
  }
  s_draw->drawString(text, x, y);
  for (int row = 0; row < box.h; ++row) {
    const int py = box.y + row;
    const uint16_t* now = bg + static_cast<size_t>(py) * stride;
    const uint16_t* was = s_save_buf + static_cast<size_t>(row) * box.w;
    uint8_t* mask = s_label_mask + static_cast<size_t>(py) * kLabelMaskStride;
    for (int col = 0; col < box.w; ++col) {
      const int px = box.x + col;
      if (now[px] != was[col]) {
        mask[px >> 3] = static_cast<uint8_t>(mask[px >> 3] | (1u << (px & 7)));
      }
    }
  }
}

void drawCardinalLabel(const char* text, int x, int y, TextDatum datum) {
  displayFontApply(*s_draw, s_cardinal_style);
  s_draw->setTextColor(radar::kColorGrid);
  drawGridLabelString(text, x, y, datum);
}

void drawScaleLabelWithBackground(const char* text, int x, int y) {
  displayFontApply(*s_draw, s_scale_style);
  // Keep the label's left end inside the round panel. Only moves labels that would
  // be clipped (e.g. the outer ring's "9.7km" on the 720 px panel); others are untouched.
  {
    const int w = s_draw->textWidth(text);
    const int h = s_scale_label_h;
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
    // 4C: test the text edge farther from the center (the bottom on the usual
    // W-SW bearing) and keep ~15 px of glass free, so the outer "8 mi" is not
    // half under the round bezel.
    const int dy_top = y - h - radar::kCenterY;
    const int dy_bottom = y - radar::kCenterY;
    const int dy = std::abs(dy_top) > std::abs(dy_bottom) ? dy_top : dy_bottom;
    const int r = radar::kSize / 2 - ui::sc(10);
#else
    const int dy = y - h / 2 - radar::kCenterY;
    const int r = radar::kSize / 2 - ui::sc(4);
#endif
    if (dy * dy < r * r) {
      const int half_chord = static_cast<int>(sqrtf(static_cast<float>(r * r - dy * dy)));
      const int left_limit = radar::kCenterX - half_chord;
      if (x - w < left_limit) {
        x = left_limit + w;
      }
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
      // A Facing setting can swing the labels to the right side: keep that end in too.
      if (x > radar::kCenterX + half_chord) {
        x = radar::kCenterX + half_chord;
      }
#endif
    }
  }
  // Bottom-right anchor: text grows up/left into the W–SW wedge (not toward S).
  s_draw->setTextColor(radar::kColorGrid);
  drawGridLabelString(text, x, y, TextDatum::BottomRight);
}

/** Convert degrees CW-from-top (12 o'clock) to Arduino_GFX fillArc degrees
 *  (0° = 3 o'clock, clockwise). */
float radarArcToGfxDeg(float deg_cw_from_top) {
  float a = deg_cw_from_top + 270.0f;
  while (a >= 360.0f) {
    a -= 360.0f;
  }
  while (a < 0.0f) {
    a += 360.0f;
  }
  return a;
}

void fillRadarArcDeg(int cx, int cy, int r_outer, int r_inner, float start_cw_from_top,
                     float end_cw_from_top, uint16_t color) {
  if (end_cw_from_top <= start_cw_from_top + 0.05f || r_outer <= 0) {
    return;
  }
  if (r_inner < 0) {
    r_inner = 0;
  }
  if (r_inner >= r_outer) {
    r_inner = r_outer - 1;
  }
  const float gs = radarArcToGfxDeg(start_cw_from_top);
  const float ge = radarArcToGfxDeg(end_cw_from_top);
  // One call even when the sector crosses 3 o'clock (end < start wraps): two calls
  // would leave a faint seam where their smoothed ends meet.
  s_draw->fillArc(static_cast<int16_t>(cx), static_cast<int16_t>(cy),
                  static_cast<int16_t>(r_outer), static_cast<int16_t>(r_inner), gs, ge, color);
}

void drawDashedWideLine(int x0, int y0, int x1, int y1, float half_width, uint16_t color) {
  const float dx = static_cast<float>(x1 - x0);
  const float dy = static_cast<float>(y1 - y0);
  const float len = sqrtf(dx * dx + dy * dy);
  if (len < 1.0f) {
    return;
  }

  const float ux = dx / len;
  const float uy = dy / len;
  const float dash = static_cast<float>(radar::kGridDashLenPx);
  const float gap = static_cast<float>(radar::kGridDashGapPx);
  const float period = dash + gap;

  for (float pos = 0.0f; pos + dash <= len; pos += period) {
    const float end = pos + dash;
    const int sx = x0 + static_cast<int>(lroundf(ux * pos));
    const int sy = y0 + static_cast<int>(lroundf(uy * pos));
    const int ex = x0 + static_cast<int>(lroundf(ux * end));
    const int ey = y0 + static_cast<int>(lroundf(uy * end));
    s_draw->drawWideLine(sx, sy, ex, ey, half_width, color);
  }
}

void drawDashedCircle(int cx, int cy, int r, uint16_t color) {
  if (r <= 0) {
    return;
  }

  const int thickness =
      std::max(1, static_cast<int>(radar::kGridStrokeHalfWidth * 2.0f));
  const int r_outer = r;
  const int r_inner = std::max(0, r - thickness);

  constexpr float kRadToDeg = 180.0f / 3.14159265f;
  const float circumference = 2.0f * 3.14159265f * static_cast<float>(r);
  const float dash = static_cast<float>(radar::kGridDashLenPx);
  const float gap = static_cast<float>(radar::kGridDashGapPx);
  const float period = dash + gap;

  for (float arc_pos = 0.0f; arc_pos + dash <= circumference; arc_pos += period) {
    const float start_deg = (arc_pos / static_cast<float>(r)) * kRadToDeg;
    const float end_deg = ((arc_pos + dash) / static_cast<float>(r)) * kRadToDeg;
    fillRadarArcDeg(cx, cy, r_outer, r_inner, start_deg, end_deg, color);
  }
}

void drawGridRing(int cx, int cy, int r, uint16_t color) {
  if (r <= 0) {
    return;
  }
  drawDashedCircle(cx, cy, r, color);
}

void drawRings(int cx, int cy, int outer_radius) {
  for (int i = 1; i <= radar::kRingCount; ++i) {
    const int r = (outer_radius * i) / radar::kRingCount;
    drawGridRing(cx, cy, r, radar::kColorGrid);
  }
}

void drawGridSpokes(int cx, int cy, int radius, uint16_t color) {
  const float hw = radar::kGridStrokeHalfWidth;
  const float facing = static_cast<float>(radar::facingDeg());
  auto spoke = [&](float angle_deg_from_up) {
    const float rad = angle_deg_from_up * 3.14159265f / 180.0f;
    const int dx = static_cast<int>(lroundf(sinf(rad) * static_cast<float>(radius)));
    const int dy = static_cast<int>(lroundf(-cosf(rad) * static_cast<float>(radius)));
    drawDashedWideLine(cx - dx, cy - dy, cx + dx, cy + dy, hw, color);
  };
  // Geographic N-S / E-W / diagonals, rotated so facing is at screen-up.
  spoke(-facing);
  spoke(-facing + 90.0f);
  spoke(-facing + 45.0f);
  spoke(-facing + 135.0f);
}

void drawIntercardinalLabel(const char* text, int cx, int cy, int radius,
                            float angle_deg_from_north) {
  const float rad = angle_deg_from_north * 3.14159265f / 180.0f;
  int r = radius - radar::kCardinalDiagonalInsetPx;
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  // 4C: a two-letter label on a diagonal reached within a few px of the round
  // glass. Pull it in until its box corners keep ~15 px of glass free.
  {
    displayFontApply(*s_draw, s_cardinal_style);
    const float hw = 0.5f * static_cast<float>(s_draw->textWidth(text));
    const float hh = 0.5f * static_cast<float>(displayFontHeight(*s_draw, s_cardinal_style));
    const float s = fabsf(sinf(rad));
    const float c = fabsf(cosf(rad));
    const float radial = s * hw + c * hh;      // box reach along the radius
    const float tangential = c * hw + s * hh;  // and across it
    const float safe = static_cast<float>(radar::kSize / 2 - ui::sc(10));
    if (tangential < safe) {
      const int max_r = static_cast<int>(sqrtf(safe * safe - tangential * tangential) - radial);
      if (r > max_r) {
        r = max_r;
      }
    }
  }
#endif
  const int x = cx + static_cast<int>(lroundf(sinf(rad) * static_cast<float>(r)));
  const int y = cy - static_cast<int>(lroundf(cosf(rad) * static_cast<float>(r)));
  drawCardinalLabel(text, x, y, TextDatum::MiddleCenter);
}

bool s_force_cardinals = false;

void drawCardinalLabels() {
  // Orientation preview always shows cardinals; otherwise respect compass rose.
  if (!s_force_cardinals) {
    if (!radar::showCompassRose()) {
      return;
    }
  }
  const int cx = radar::kCenterX;
  const int cy = radar::kCenterY;
  const int rim_r = radar::kGridOuterRadius;
  const float facing = static_cast<float>(radar::facingDeg());

  // Geographic bearings → screen angle from up = bearing - facing.
  drawIntercardinalLabel("N", cx, cy, rim_r, 0.0f - facing);
  drawIntercardinalLabel("NE", cx, cy, rim_r, 45.0f - facing);
  drawIntercardinalLabel("E", cx, cy, rim_r, 90.0f - facing);
  drawIntercardinalLabel("SE", cx, cy, rim_r, 135.0f - facing);
  drawIntercardinalLabel("S", cx, cy, rim_r, 180.0f - facing);
  drawIntercardinalLabel("SW", cx, cy, rim_r, 225.0f - facing);
  drawIntercardinalLabel("W", cx, cy, rim_r, 270.0f - facing);
  drawIntercardinalLabel("NW", cx, cy, rim_r, 315.0f - facing);
}

/** Anchor scale text on the ring along kScaleLabelBearingDeg (between W and SW). */
void scaleLabelAnchorOnRing(int cx, int cy, int ring_radius, int gap_px, int* x,
                            int* y) {
  const float bearing =
      radar::kScaleLabelBearingDeg - static_cast<float>(radar::facingDeg());
  const float rad = bearing * 3.14159265f / 180.0f;
  const float r = static_cast<float>(ring_radius - gap_px);
  *x = cx + static_cast<int>(lroundf(sinf(rad) * r));
  *y = cy - static_cast<int>(lroundf(cosf(rad) * r));
}

void drawRingScaleLabels(int cx, int cy, int outer_radius) {
  const float label_km = radar::scaleActive().label_km;
  const radar::DistanceUnit unit = radar::distanceUnit();

  for (int ring = radar::kRingCount; ring >= 1; --ring) {
    const int ring_radius = (outer_radius * ring) / radar::kRingCount;
    const float ring_km =
        label_km * static_cast<float>(ring) / static_cast<float>(radar::kRingCount);

    char scale_label[12];
    radar::formatScaleTag(scale_label, sizeof(scale_label), ring_km, unit);

    int gap_px = radar::kScaleGapFromOuterRing;
    if (ring == radar::kRingCount && unit == radar::DistanceUnit::Km) {
      gap_px = radar::kScaleGapOuterRingKm;
    }

    int ax = 0;
    int ay = 0;
    scaleLabelAnchorOnRing(cx, cy, ring_radius, gap_px, &ax, &ay);
    drawScaleLabelWithBackground(scale_label, ax, ay);
  }
}

/** Rings / spokes / labels per the Rings setting; "off" leaves only a home marker. */
void drawGridForMode(int cx, int cy, int grid_r) {
  const radar::GridMode mode = radar::gridMode();
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  if (mode != radar::GridMode::Off) {
    drawRings(cx, cy, grid_r);
    drawGridSpokes(cx, cy, grid_r, radar::kColorGrid);
  }
  // "You are here" dot like a phone map: blue with a white rim, and a thin dark
  // edge so the rim still reads on white map areas.
  {
    const int r = ui::sc(7);
    const int rim = ui::sc(2);
    s_draw->fillCircle(cx, cy, r + 1, s_draw->color565(70, 70, 70));
    s_draw->fillCircle(cx, cy, r, s_draw->color565(255, 255, 255));
    s_draw->fillCircle(cx, cy, r - rim, s_draw->color565(26, 115, 232));
  }
#else
  if (mode != radar::GridMode::Off) {
    drawRings(cx, cy, grid_r);
    drawGridSpokes(cx, cy, grid_r, radar::kColorGrid);
  } else {
    // Small + at the radar center (home), two strokes thick.
    const int arm = ui::sc(9);
    const int t = ui::sc(2);
    s_draw->fillRect(cx - arm, cy - t / 2, 2 * arm + 1, t, radar::kColorGrid);
    s_draw->fillRect(cx - t / 2, cy - arm, t, 2 * arm + 1, radar::kColorGrid);
  }
#endif
  drawCardinalLabels();
  if (mode == radar::GridMode::Full) {
    drawRingScaleLabels(cx, cy, grid_r);
  }
}

template <typename GfxRef>
void drawStaticGrid(GfxRef& gfx) {
  initLabelMetrics();
  const DrawScope scope(gfx);
  const int cx = radar::kCenterX;
  const int cy = radar::kCenterY;
  const int grid_r = radar::kGridOuterRadius;

  gfx.fillScreen(radar::kColorBackground);
  drawGridForMode(cx, cy, grid_r);
  gfx.setTextDatum(TextDatum::TopLeft);
}

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
UiTextStyle rainLabelStyle() {
  static const UiTextStyle s_rain_style = pickTextSizeForHeight(ui::sc(6), 0, 2);
  return s_rain_style;
}

int rainLabelRightX() { return radar::kSize - ui::sc(10); }
int rainLabelMidY() { return radar::kCenterY + ui::sc(22); }

/** Small "Rain 9:05 AM" at the right edge, just below the E cardinal's spot. */
void drawRainTimestamp() {
  char label[24];
  if (!services::rain::labelText(label, sizeof(label))) {
    return;
  }
  displayFontApply(*s_draw, rainLabelStyle());
  s_draw->setTextColor(radar::kColorGrid);
  drawGridLabelString(label, rainLabelRightX(), rainLabelMidY(), TextDatum::MiddleRight);
}

/** Where the rain time sits (plus a margin), so tags keep off it. */
bool rainLabelRect(IntRect* out) {
  char label[24];
  if (!services::rain::labelText(label, sizeof(label))) {
    return false;
  }
  displayFontApply(tft, rainLabelStyle());
  const int w = tft.textWidth(label);
  const int h = tft.fontHeight();
  *out = grownRect(IntRect{rainLabelRightX() - w, rainLabelMidY() - h / 2, w, h}, ui::sc(3));
  return true;
}

// --- Sky line (look switch "Cloud awareness", 4C) -------------------------------------
// "Overcast 1,200 ft · 3 mi" at the right edge, just above the E cardinal's spot (the
// rain time sits just below it): weather notes share that edge, clear of the status
// pill and overhead sign (bottom), the range labels (W-SW), the mute icon (left) and
// the launch / ISS banner (top). Drawn into the background sprite with the grid labels,
// so it costs nothing per frame; airport labels and tags keep off it. Nothing is drawn
// on a clear day (no ceiling, visibility 10 mi or more) or when the sky is unknown:
// the line is there to explain faded planes, and a gift on a desk should stay quiet.

int skyLineRightX() { return rainLabelRightX(); }
/** The smallest tag text: quieter than the rain time and the airport labels. */
UiTextStyle skyLineStyle() { return displayFontTagLevel(2); }
int skyLineMidY() { return radar::kCenterY - ui::sc(22); }

bool skyLineText(char* main, size_t main_len, char* vis, size_t vis_len) {
  return services::ceiling::skyLine(radar::distanceUnit() == radar::DistanceUnit::Km, main,
                                    main_len, vis, vis_len);
}

/** Width of the dot separator between the parts. */
int skyLineDotW() { return ui::sc(9); }

/** Text box of the line (no margin); false when there is none. */
bool skyLineBox(PlaneGfx& gfx, IntRect* out, int* main_w) {
  char main[40];
  char vis[16];
  if (!skyLineText(main, sizeof(main), vis, sizeof(vis))) {
    return false;
  }
  displayFontApply(gfx, skyLineStyle());
  const int mw = gfx.textWidth(main);
  const int w = mw + (vis[0] != '\0' ? skyLineDotW() + gfx.textWidth(vis) : 0);
  const int h = gfx.fontHeight();
  *out = IntRect{skyLineRightX() - w, skyLineMidY() - h / 2, w, h};
  if (main_w != nullptr) {
    *main_w = mw;
  }
  return true;
}

void drawSkyLine() {
  char main[40];
  char vis[16];
  IntRect box;
  int main_w = 0;
  if (!skyLineText(main, sizeof(main), vis, sizeof(vis)) ||
      !skyLineBox(*s_draw, &box, &main_w)) {
    return;
  }
  // Ink by the map under it, like the airport labels: dark grey on light maps, light
  // grey on dark ones, with a one-pixel rim of the opposite tone so it reads on a
  // busy chart. Lightness only (the owner is red-green colour blind).
  uint8_t luma = 0;
  const IntRect under = clampRectToScreen(box);
  const bool light = s_bg.gfx().averageLuma(under.x, under.y, under.w, under.h, &luma)
                         ? luma >= kTagLightBackgroundLuma
                         : services::basemap::lightMapShown();
  const uint16_t ink = light ? s_draw->color565(55, 57, 64) : s_draw->color565(215, 217, 225);
  const uint16_t rim = light ? s_draw->color565(250, 250, 250) : s_draw->color565(20, 22, 28);
  const int mid = box.y + box.h / 2;
  const int vis_x = box.x + main_w + skyLineDotW();
  displayFontApply(*s_draw, skyLineStyle());
  s_draw->setTextColor(rim);
  s_draw->setTextDatum(TextDatum::MiddleLeft);
  static const int8_t kRim[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
  for (const auto& d : kRim) {
    s_draw->drawString(main, box.x + d[0], mid + d[1]);
    if (vis[0] != '\0') {
      s_draw->drawString(vis, vis_x + d[0], mid + d[1]);
    }
  }
  s_draw->setTextColor(ink);
  drawGridLabelString(main, box.x, mid, TextDatum::MiddleLeft);
  if (vis[0] != '\0') {
    const int r = std::max(1, ui::sc(3) / 2);
    const int dot_x = box.x + main_w + skyLineDotW() / 2;
    s_draw->fillCircle(dot_x, mid, r + 1, rim);
    s_draw->fillCircle(dot_x, mid, r, ink);
    drawGridLabelString(vis, vis_x, mid, TextDatum::MiddleLeft);
  }
}

/** Where the sky line sits (plus a margin), so tags keep off it. */
bool skyLineRect(IntRect* out) {
  IntRect box;
  if (!skyLineBox(tft, &box, nullptr)) {
    return false;
  }
  *out = grownRect(box, ui::sc(3));
  return true;
}
#endif

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
/**
 * Rim vignette: darken the outer ~12% of the radius toward the round edge, so the map
 * looks like it sits under curved glass. Baked into the background once per build,
 * under the grid and labels (they stay crisp, like markings on the glass) and under
 * the rim icons, which are drawn on top in the content sprite.
 */
constexpr int kVignetteStartPct = 88;
constexpr uint32_t kVignetteMaxAlpha = 78;  // ~30% darker at the very edge

void applyRimVignette(uint16_t* px, int size) {
  const int cx = radar::kCenterX;
  const int cy = radar::kCenterY;
  const int r_out = cx + 1;
  const int r_in = cx * kVignetteStartPct / 100;
  const int r_in_sq = r_in * r_in;
  const int r_out_sq = r_out * r_out;
  constexpr int kShift = 6;  // LUT step in squared-distance units
  static constexpr uint8_t kBayer4[16] = {8,   136, 40,  168, 200, 72,  232, 104,
                                          56,  184, 24,  152, 248, 120, 216, 88};
  constexpr int kLutSize = 1024;
  static uint8_t lut[kLutSize];
  static bool lut_ready = false;
  const int lut_n = std::min(kLutSize, ((r_out_sq - r_in_sq) >> kShift) + 1);
  if (!lut_ready) {
    for (int i = 0; i < lut_n; ++i) {
      const float d = sqrtf(static_cast<float>(r_in_sq + (i << kShift)));
      float t = (d - static_cast<float>(r_in)) / static_cast<float>(cx - r_in);
      t = std::min(1.0f, std::max(0.0f, t));
      // Ease in: barely there at the start, steepest at the glass edge.
      lut[i] = static_cast<uint8_t>(static_cast<float>(kVignetteMaxAlpha) * t * t + 0.5f);
    }
    lut_ready = true;
  }
  for (int y = std::max(0, cy - r_out); y <= std::min(size - 1, cy + r_out); ++y) {
    const int dy = y - cy;
    const int dy_sq = dy * dy;
    if (dy_sq > r_out_sq) {
      continue;
    }
    const int x_out = static_cast<int>(sqrtf(static_cast<float>(r_out_sq - dy_sq)));
    const int x_in = dy_sq < r_in_sq
                         ? static_cast<int>(sqrtf(static_cast<float>(r_in_sq - dy_sq)))
                         : -1;
    uint16_t* row = px + static_cast<size_t>(y) * static_cast<size_t>(size);
    auto shade = [&](int dx_from, int dx_to) {
      for (int dx = dx_from; dx <= dx_to; ++dx) {
        const int x = cx + dx;
        if (x < 0 || x >= size) {
          continue;
        }
        const int d_sq = dx * dx + dy_sq;
        if (d_sq < r_in_sq) {
          continue;
        }
        const uint32_t k = 256u - lut[std::min(lut_n - 1, (d_sq - r_in_sq) >> kShift)];
        // Scale each channel with 8-bit precision plus an ordered dither: a 565
        // blend has 32 alpha steps, which shows as rings across a gradient this wide.
        const uint32_t dith = kBayer4[((y & 3) << 2) | (x & 3)];
        const uint32_t c = row[x];
        const uint32_t r = (((c >> 11) & 0x1Fu) * k + dith) >> 8;
        const uint32_t g = (((c >> 5) & 0x3Fu) * k + dith) >> 8;
        const uint32_t b = ((c & 0x1Fu) * k + dith) >> 8;
        row[x] = static_cast<uint16_t>((r << 11) | (g << 5) | b);
      }
    };
    if (x_in < 0) {
      shade(-x_out, x_out);
    } else {
      shade(-x_out, -x_in);
      shade(x_in, x_out);
    }
  }
}

/** Mean luma of the background inside the grid circle (sparse sample). */
uint8_t backgroundMeanLuma(const uint16_t* px, int size) {
  const int cx = radar::kCenterX;
  const int cy = radar::kCenterY;
  const int r = radar::kGridOuterRadius;
  uint32_t sum = 0;
  uint32_t n = 0;
  for (int y = cy - r; y <= cy + r; y += 9) {
    for (int x = cx - r; x <= cx + r; x += 9) {
      if (x < 0 || y < 0 || x >= size || y >= size) {
        continue;
      }
      const int dx = x - cx;
      const int dy = y - cy;
      if (dx * dx + dy * dy > r * r) {
        continue;
      }
      const uint16_t c = px[static_cast<size_t>(y) * static_cast<size_t>(size) + x];
      const uint32_t r8 = ((c >> 11) & 0x1F) * 255u / 31u;
      const uint32_t g8 = ((c >> 5) & 0x3F) * 255u / 63u;
      const uint32_t b8 = (c & 0x1F) * 255u / 31u;
      sum += (r8 * 77u + g8 * 150u + b8 * 29u) >> 8;
      ++n;
    }
  }
  return n == 0 ? 0 : static_cast<uint8_t>(sum / n);
}

/** Plane drop shadows at full strength on light maps, fading out on dark ones (a
 *  shadow on near-black reads as nothing, or as a muddy smudge on dark grey). */
uint8_t shadowStrengthForLuma(uint8_t luma) {
  constexpr int kNone = 80;
  constexpr int kFull = 170;
  if (luma <= kNone) {
    return 0;
  }
  if (luma >= kFull) {
    return 255;
  }
  return static_cast<uint8_t>((luma - kNone) * 255 / (kFull - kNone));
}
#endif

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
// --- Airport labels (look switch Landmarks) ----------------------------------------
// Small, quiet "TPA" labels with a chart-style ring for the airports in range, drawn
// into the background sprite with the grid: they cost nothing per frame, sit under
// the planes and tags, and move with every zoom / center / facing change (each one
// rebuilds the background). International airports first, then military / regional,
// nearest first within a rank; at most kMaxLandmarks, none on the rim, the "you are
// here" dot, the grid labels (cardinals, ring distances, rain time) or each other.

constexpr size_t kMaxLandmarks = 5;
constexpr size_t kLandmarkCandidates = 16;

UiTextStyle landmarkStyle(bool major) {
  static const UiTextStyle s_major = pickTextSizeForHeight(ui::sc(8), 0, 3);
  static const UiTextStyle s_minor = pickTextSizeForHeight(ui::sc(7), 0, 2);
  return major ? s_major : s_minor;
}

/** Any grid-label pixel (recorded in s_label_mask) inside r. */
bool labelMaskTouches(IntRect r) {
  if (s_label_mask == nullptr) {
    return false;
  }
  r = clampRectToScreen(r);
  for (int y = r.y; y < r.y + r.h; ++y) {
    const uint8_t* row = s_label_mask + static_cast<size_t>(y) * kLabelMaskStride;
    for (int x = r.x; x < r.x + r.w; ++x) {
      if ((row[x >> 3] & (1u << (x & 7))) != 0) {
        return true;
      }
    }
  }
  return false;
}

/** r lies inside the circle of radius `rad` about the radar center. */
bool rectInsideRadius(const IntRect& r, int rad) {
  const int xs[2] = {r.x, r.x + r.w};
  const int ys[2] = {r.y, r.y + r.h};
  for (int x : xs) {
    for (int y : ys) {
      if (distSqFromCenter(x, y) > rad * rad) {
        return false;
      }
    }
  }
  return true;
}

/** r keeps at least `rad` px from the radar center (closest point of the box). */
bool rectClearOfCenter(const IntRect& r, int rad) {
  const int nx = std::max(r.x, std::min(radar::kCenterX, r.x + r.w));
  const int ny = std::max(r.y, std::min(radar::kCenterY, r.y + r.h));
  return distSqFromCenter(nx, ny) > rad * rad;
}

void drawLandmarks() {
  initLabelMetrics();
  const float outer_km = radar::scaleActive().label_km;
  if (!(outer_km > 0.0f)) {
    return;
  }
  const float px_per_km = static_cast<float>(radar::kGridOuterRadius) / outer_km;
  // Labels stay well inside the ring (the cardinals and the round glass are out there).
  const int safe_r = radar::kGridOuterRadius - ui::sc(12);
  const int center_keep = ui::sc(15);
  const int ring_r = ui::sc(3);
  const int gap = ui::sc(3);
  services::landmarks::Nearby cands[kLandmarkCandidates];
  const size_t n = services::landmarks::collect(
      services::map_center::latitude(), services::map_center::longitude(),
      static_cast<float>(safe_r) / px_per_km, cands, kLandmarkCandidates);
  IntRect placed[kMaxLandmarks];
  size_t placed_n = 0;
  const uint16_t* bg = s_bg.buffer();
  for (size_t i = 0; i < n && placed_n < kMaxLandmarks; ++i) {
    float e = 0;
    float nn = 0;
    rotateEastNorthForFacing(cands[i].east_km, cands[i].north_km, &e, &nn);
    const int mx = radar::kCenterX + static_cast<int>(lroundf(e * px_per_km));
    const int my = radar::kCenterY - static_cast<int>(lroundf(nn * px_per_km));
    const IntRect marker{mx - ring_r - 1, my - ring_r - 1, 2 * ring_r + 3, 2 * ring_r + 3};
    if (!rectInsideRadius(marker, safe_r) || !rectClearOfCenter(marker, center_keep)) {
      continue;
    }
    const bool major = cands[i].rank >= 3;
    displayFontApply(*s_draw, landmarkStyle(major));
    const int tw = s_draw->textWidth(cands[i].code);
    const int th = s_draw->fontHeight();
    // Right of the ring, then left, above, below.
    const IntRect boxes[4] = {
        IntRect{mx + ring_r + gap, my - th / 2, tw, th},
        IntRect{mx - ring_r - gap - tw, my - th / 2, tw, th},
        IntRect{mx - tw / 2, my - ring_r - gap - th, tw, th},
        IntRect{mx - tw / 2, my + ring_r + gap, tw, th},
    };
    int pick = -1;
    for (int k = 0; k < 4 && pick < 0; ++k) {
      const IntRect& b = boxes[k];
      if (!rectInsideRadius(b, safe_r) || !rectClearOfCenter(b, center_keep) ||
          labelMaskTouches(grownRect(b, ui::sc(3))) ||
          labelMaskTouches(grownRect(marker, ui::sc(2)))) {
        continue;
      }
      bool clear = true;
      for (size_t p = 0; p < placed_n && clear; ++p) {
        clear = !rectsOverlap(grownRect(b, ui::sc(4)), placed[p]) &&
                !rectsOverlap(grownRect(marker, ui::sc(2)), placed[p]);
      }
      if (clear) {
        pick = k;
      }
    }
    if (pick < 0) {
      continue;
    }
    const IntRect& box = boxes[pick];
    // Ink by the map under the label: dark grey on light maps, light grey on dark
    // ones. Quieter than the tags (no halo, mid contrast), lightness only.
    uint8_t luma = 0;
    const IntRect both = clampRectToScreen(IntRect{
        std::min(box.x, marker.x), std::min(box.y, marker.y),
        std::max(box.x + box.w, marker.x + marker.w) - std::min(box.x, marker.x),
        std::max(box.y + box.h, marker.y + marker.h) - std::min(box.y, marker.y)});
    const bool light = bg != nullptr &&
                       s_bg.gfx().averageLuma(both.x, both.y, both.w, both.h, &luma)
                           ? luma >= kTagLightBackgroundLuma
                           : services::basemap::lightMapShown();
    const uint16_t ink = light ? s_draw->color565(70, 72, 80) : s_draw->color565(200, 202, 210);
    s_draw->fillArc(static_cast<int16_t>(mx), static_cast<int16_t>(my),
                    static_cast<int16_t>(ring_r), static_cast<int16_t>(ring_r - ui::sc(1) - 1),
                    0.0f, 360.0f, ink);
    s_draw->setTextColor(ink);
    drawGridLabelString(cands[i].code, box.x, box.y + box.h / 2, TextDatum::MiddleLeft);
    // Each label claims its text and ring (with a margin) from the next ones.
    placed[placed_n++] = both;
  }
  Serial.printf("[landmarks] %u of %u airports in range labelled\n",
                static_cast<unsigned>(placed_n), static_cast<unsigned>(n));
}
#endif

bool rebuildBackgroundSprite() {
  const unsigned long t0 = millis();
  if (!s_bg_ready) {
    if (!s_bg.createSprite(radar::kSize, radar::kSize)) {
      Serial.println("radar: background sprite alloc failed");
      return false;
    }
    s_bg_ready = true;
  }

  // The labels drawn below record their pixels for the alert ring to keep clear of.
  clearLabelMask();
  s_label_mask_capture = true;

  // Optional Carto/OSM bake under the CRT grid (LittleFS JPEG → PSRAM cache).
  uint16_t* pixels = s_bg.bufferMut();
  const bool painted_map =
      pixels != nullptr &&
      services::basemap::blitRgb565(pixels, radar::kSize, radar::kSize);
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  // Live rain sits between the map (or plain background) and the grid/planes.
  if (!painted_map && pixels != nullptr) {
    s_bg.gfx().fillScreen(radar::kColorBackground);
  }
  const bool painted_rain =
      pixels != nullptr && services::rain::blendInto(pixels, radar::kSize, radar::kSize);
  if (pixels != nullptr && (painted_map || painted_rain) &&
      ui::look::enabled(ui::look::Feature::RimVignette)) {
    applyRimVignette(pixels, radar::kSize);
  }
#else
  const bool painted_rain = false;
#endif
  if (painted_map || painted_rain) {
    initLabelMetrics();
    const DrawScope scope(s_bg.gfx());
    const int cx = radar::kCenterX;
    const int cy = radar::kCenterY;
    const int grid_r = radar::kGridOuterRadius;
    drawGridForMode(cx, cy, grid_r);
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
    drawRainTimestamp();
#endif
    s_bg.gfx().setTextDatum(TextDatum::TopLeft);
  }
  if (painted_map) {
    s_basemap_bg_stale = false;
  } else {
    if (!painted_rain) {
      drawStaticGrid(s_bg.gfx());
    }
    // Keep stale if a map is expected but decode was deferred (HTTPS/heap).
    if (!services::basemap::wantsDisplay()) {
      s_basemap_bg_stale = false;
    }
  }
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  if (pixels != nullptr) {
    const DrawScope scope(s_bg.gfx());
    drawSkyLine();  // before the airport labels, so they keep off it
    s_bg.gfx().setTextDatum(TextDatum::TopLeft);
  }
  // Last, so they keep off every grid label already in the mask.
  if (pixels != nullptr && ui::look::enabled(ui::look::Feature::Landmarks)) {
    const DrawScope scope(s_bg.gfx());
    drawLandmarks();
    s_bg.gfx().setTextDatum(TextDatum::TopLeft);
  }
#endif
  s_label_mask_capture = false;
  s_content_base_valid = false;
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  if (pixels != nullptr) {
    ui::aircraft_icon::setShadowStrength(
        shadowStrengthForLuma(backgroundMeanLuma(pixels, radar::kSize)));
  }
#endif
  Serial.printf("[basemap] rebuild_bg painted=%d stale=%d cache=%d ms=%lu heap=%u\n",
                painted_map ? 1 : 0, s_basemap_bg_stale ? 1 : 0,
                services::basemap::cacheReady() ? 1 : 0, millis() - t0, ESP.getFreeHeap());
  return true;
}

bool ensureContentSprite() {
  if (s_content_ready) {
    return true;
  }
  if (!s_content.createSprite(radar::kSize, radar::kSize)) {
    Serial.println("radar: content sprite alloc failed");
    return false;
  }
  s_content_ready = true;
  return true;
}

void drawSweepAtOn(PlaneGfx& gfx, float lead_deg);
float currentSweepAngleDeg();
void resetDisplaySweepAngle(unsigned long now);
float advanceDisplaySweepAngle(unsigned long now);
void recoverSweepAfterGap(unsigned long gap_ms);
void savePrevAircraftMarkers();

void sweepSpokeEndpoint(float angle_deg, int* ex, int* ey) {
  constexpr float kDegToRad = 0.01745329252f;
  const float rad = angle_deg * kDegToRad;
  const int cx = radar::kCenterX;
  const int cy = radar::kCenterY;
  const int r = radar::kSweepRadiusPx;
  *ex = cx + static_cast<int>(lroundf(sinf(rad) * static_cast<float>(r)));
  *ey = cy - static_cast<int>(lroundf(cosf(rad) * static_cast<float>(r)));
}

void copyBgRegionToContent(const IntRect& rect) {
  const IntRect clipped = clampRectToScreen(rect);
  if (rectEmpty(clipped)) {
    return;
  }

  const uint16_t* bg = s_bg.buffer();
  uint16_t* content = s_content.bufferMut();
  const int stride = s_bg.width();
  for (int y = clipped.y; y < clipped.y + clipped.h; ++y) {
    memcpy(content + static_cast<size_t>(y) * static_cast<size_t>(stride) +
               static_cast<size_t>(clipped.x),
           bg + static_cast<size_t>(y) * static_cast<size_t>(stride) +
               static_cast<size_t>(clipped.x),
           static_cast<size_t>(clipped.w) * sizeof(uint16_t));
  }
}

int collectSweepAngles(float lead_deg, float* angles, int max_angles) {
  if (max_angles <= 0) {
    return 0;
  }
  if (radar::kSweepTrailLines <= 1) {
    angles[0] = lead_deg;
    return 1;
  }

  int count = 0;
  for (int i = radar::kSweepTrailLines - 1; i >= 1; --i) {
    if (count >= max_angles - 1) {
      break;
    }
    const float t = static_cast<float>(i) / static_cast<float>(radar::kSweepTrailLines - 1);
    angles[count++] = lead_deg - t * radar::kSweepTrailSpanDeg;
  }
  if (count < max_angles) {
    angles[count++] = lead_deg;
  }
  return count;
}

// --- [perf] once a minute: rebuild / blit / sweep cost on the device --------------

struct PerfStat {
  uint32_t n = 0;
  uint64_t total_us = 0;
  uint32_t max_us = 0;

  void add(uint32_t us) {
    ++n;
    total_us += us;
    if (us > max_us) {
      max_us = us;
    }
  }
  double avgMs() const { return n == 0 ? 0.0 : static_cast<double>(total_us) / n / 1000.0; }
  double maxMs() const { return static_cast<double>(max_us) / 1000.0; }
};

PerfStat s_perf_full;
PerfStat s_perf_region;
PerfStat s_perf_blit;
PerfStat s_perf_sweep;
/** Glide frames that moved something: views, rebuild and blit together. */
PerfStat s_perf_glide;
/** Dirty pixels of those glide frames (what was rebuilt and blitted). */
uint64_t s_perf_glide_px = 0;
uint64_t s_perf_blit_px = 0;
/** Current glide frame interval (ms): stretched when frames get expensive. */
unsigned long s_glide_interval_ms = config::kRadarGlideFrameMs;
unsigned long s_perf_window_ms = 0;
constexpr unsigned long kPerfLogMs = 60000;

void perfTick() {
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  const uint32_t tag_hits = s_tag_hits;
  const uint32_t tag_builds = s_tag_builds;
  const uint32_t tag_build_us = s_tag_build_us;
#else
  constexpr uint32_t tag_hits = 0;
  constexpr uint32_t tag_builds = 0;
  constexpr uint32_t tag_build_us = 0;
#endif
  const unsigned long now = millis();
  if (s_perf_window_ms == 0) {
    s_perf_window_ms = now;
    return;
  }
  if (now - s_perf_window_ms < kPerfLogMs) {
    return;
  }
  Serial.printf(
      "[perf] radar %lus: full n=%u avg=%.1f max=%.1f ms | region n=%u avg=%.1f max=%.1f ms | "
      "blit n=%u avg=%.1f max=%.1f ms %luk px | sweep n=%u avg=%.2f max=%.1f ms | "
      "glide n=%u avg=%.2f max=%.1f ms ivl=%lums %luk px | parts clipped=%lu saved=%lu | "
      "tags cached=%lu built=%lu (%.1f ms)\n",
      (now - s_perf_window_ms) / 1000UL, static_cast<unsigned>(s_perf_full.n),
      s_perf_full.avgMs(), s_perf_full.maxMs(), static_cast<unsigned>(s_perf_region.n),
      s_perf_region.avgMs(), s_perf_region.maxMs(), static_cast<unsigned>(s_perf_blit.n),
      s_perf_blit.avgMs(), s_perf_blit.maxMs(),
      static_cast<unsigned long>(s_perf_blit_px / 1000ULL), static_cast<unsigned>(s_perf_sweep.n),
      s_perf_sweep.avgMs(), s_perf_sweep.maxMs(), static_cast<unsigned>(s_perf_glide.n),
      s_perf_glide.avgMs(), s_perf_glide.maxMs(), s_glide_interval_ms,
      static_cast<unsigned long>(s_perf_glide_px / 1000ULL),
      static_cast<unsigned long>(s_clipped_items), static_cast<unsigned long>(s_saved_items),
      static_cast<unsigned long>(tag_hits), static_cast<unsigned long>(tag_builds),
      static_cast<double>(tag_build_us) / 1000.0);
  s_perf_full = PerfStat{};
  s_perf_glide = PerfStat{};
  s_perf_region = PerfStat{};
  s_perf_blit = PerfStat{};
  s_perf_sweep = PerfStat{};
  s_perf_blit_px = 0;
  s_perf_glide_px = 0;
  s_clipped_items = 0;
  s_saved_items = 0;
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  s_tag_hits = 0;
  s_tag_builds = 0;
  s_tag_build_us = 0;
#endif
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  if (s_fade_parts != 0 || s_glow_frames != 0) {
    Serial.printf("[perf] fades: parts=%lu blend=%.1f ms (avg %.0f us) ghosts=%u | idle glow "
                  "frames=%lu (%.1f ms)\n",
                  static_cast<unsigned long>(s_fade_parts), static_cast<double>(s_fade_us) / 1000.0,
                  s_fade_parts != 0 ? static_cast<double>(s_fade_us) / s_fade_parts : 0.0,
                  static_cast<unsigned>(s_ghost_count), static_cast<unsigned long>(s_glow_frames),
                  static_cast<double>(s_glow_us) / 1000.0);
  }
  s_fade_parts = 0;
  s_fade_us = 0;
  s_glow_frames = 0;
  s_glow_us = 0;
#endif
  s_perf_window_ms = now;
}

// --- Content rebuilds ---------------------------------------------------------------

void paintAlertRing(const IntRect& r) {
  if (alertFlashActive()) {
    alertFlashPaintBufferRect(s_content.bufferMut(), s_content.width(), s_content.height(), r.x,
                              r.y, r.w, r.h, s_label_mask);
  }
}

/** Background, alert ring, then every plane, tag and overlay; whole screen. */
bool rebuildContentBase(bool refresh_views) {
  if (!s_bg_ready || !ensureContentSprite()) {
    return false;
  }
  const uint32_t t0 = micros();

  const int w = s_bg.width();
  const int h = s_bg.height();
  const size_t pixels = static_cast<size_t>(w) * static_cast<size_t>(h);
  memcpy(s_content.bufferMut(), s_bg.buffer(), pixels * sizeof(uint16_t));
  // Under everything else, so tags, the banner, the sign and the edge labels stay
  // readable on top of it.
  paintAlertRing(IntRect{0, 0, w, h});

  {
    const DrawScope scope(s_content.gfx());
    if (refresh_views) {
      refreshViewsAndSign();
    }
    drawAircraftLayer();
  }

  s_content_base_valid = true;
  s_perf_full.add(micros() - t0);
  return true;
}

/** Larger than this, a region rebuild costs about what a full one does. */
constexpr int kRegionMaxPixels = radar::kSize * radar::kSize * 45 / 100;

/**
 * Rebuild only `region` of the content sprite from the cached views. False when it
 * cannot (no valid content, stale views, no save buffer); the caller then does a
 * full rebuild.
 */
bool rebuildContentRegion(const RegionList& region) {
  if (!s_bg_ready || !s_content_ready || !s_content_base_valid || region.full ||
      region.count == 0 || region.area() > kRegionMaxPixels || !planeViewsCurrent()) {
    return false;
  }
  const uint32_t t0 = micros();
#if defined(FLIGHTSCNR_SIM)
  // What the self-check's full rebuild must see unchanged to be comparable.
  const bool check_pulse = services::alert::pulsePhase();
  const uint32_t check_ring = alertFlashPhase();
  const unsigned long check_ms = millis();
#endif
  for (int i = 0; i < region.count; ++i) {
    copyBgRegionToContent(region.rects[i]);
    paintAlertRing(region.rects[i]);
  }
  s_paint_region = &region;
  s_paint_failed = false;
  {
    const DrawScope scope(s_content.gfx());
    drawAircraftLayer();
  }
  s_paint_region = nullptr;
  if (s_paint_failed) {
    s_content_base_valid = false;  // partly drawn: only a full rebuild can fix it
    return false;
  }
  s_perf_region.add(micros() - t0);
#if defined(FLIGHTSCNR_SIM)
  if (simSelfCheck()) {
    // A region rebuild must match a full rebuild pixel for pixel.
    static uint16_t* region_px = nullptr;
    const size_t px = static_cast<size_t>(radar::kSize) * radar::kSize;
    if (region_px == nullptr) {
      region_px = static_cast<uint16_t*>(malloc(px * sizeof(uint16_t)));
    }
    memcpy(region_px, s_content.buffer(), px * sizeof(uint16_t));
    rebuildContentBase(false);
    size_t diff = 0;
    int dx0 = radar::kSize;
    int dy0 = radar::kSize;
    int dx1 = -1;
    int dy1 = -1;
    for (size_t i = 0; i < px; ++i) {
      if (region_px[i] != s_content.buffer()[i]) {
        ++diff;
        const int x = static_cast<int>(i % radar::kSize);
        const int y = static_cast<int>(i / radar::kSize);
        dx0 = std::min(dx0, x);
        dy0 = std::min(dy0, y);
        dx1 = std::max(dx1, x);
        dy1 = std::max(dy1, y);
      }
    }
    // The alert pulse or ring blink flipping meanwhile (the checked full rebuild is
    // slow) changes highlighted planes or the ring by design: not comparable. Both step
    // every 500 ms, so a check that took that long may have seen two flips and the
    // same phase again: not comparable either.
    const bool comparable = services::alert::pulsePhase() == check_pulse &&
                            alertFlashPhase() == check_ring && millis() - check_ms < 500UL;
    s_selfcheck.regions += comparable ? 1 : 0;
    s_selfcheck.region_skipped += comparable ? 0 : 1;
    if (diff != 0 && comparable) {
      ++s_selfcheck.region_bad;
      Serial.printf("[selfcheck] region rects=%d px=%d diff=%u in %d,%d..%d,%d\n", region.count,
                    region.area(), static_cast<unsigned>(diff), dx0, dy0, dx1, dy1);
    }
    selfCheckReport();
  }
#endif
  return true;
}

void blitRegionToPanel(const IntRect& rect) {
  if (rectEmpty(rect) || !s_content_ready) {
    return;
  }
  const IntRect clipped = clampRectToScreen(rect);
  if (rectEmpty(clipped)) {
    return;
  }

  const uint16_t* content = s_content.buffer();
  const int stride = s_content.width();
  tft.blitRegionFromBuffer(static_cast<int16_t>(clipped.x),
                           static_cast<int16_t>(clipped.y),
                           static_cast<int16_t>(clipped.w),
                           static_cast<int16_t>(clipped.h),
                           content + static_cast<size_t>(clipped.y) * static_cast<size_t>(stride) +
                               static_cast<size_t>(clipped.x),
                           static_cast<int16_t>(stride));
  s_perf_blit_px += static_cast<uint64_t>(clipped.w) * static_cast<uint64_t>(clipped.h);
}

/** Copy the region (or the whole frame) from the content sprite to the panel. */
void blitRegionsToPanel(const RegionList& region) {
  const uint32_t t0 = micros();
  const IntRect kFull{0, 0, radar::kSize, radar::kSize};
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  // The P4 framebuffer takes any rect at memory speed: always just the patches.
  const bool push_full = region.full;
#else
  // QSPI panels: past about a third of the screen one full push beats many windows.
  const bool push_full = region.full || region.area() >= radar::kSize * radar::kSize / 3;
#endif
  if (push_full) {
    blitRegionToPanel(kFull);
  } else {
    for (int i = 0; i < region.count; ++i) {
      blitRegionToPanel(region.rects[i]);
    }
  }
  tft.setTextDatum(TextDatum::TopLeft);
  s_perf_blit.add(micros() - t0);
}

/** Highlighted planes' symbols: what the alert pulse changes. */
void markHighlightedSymbolsDirty() {
  if (!s_views_valid) {
    return;
  }
  for (size_t s = 0; s < s_sym_order_count; ++s) {
    const PlaneView& v = s_views[s_sym_order[s]];
    if (v.highlighted) {
      regionAdd(&s_dirty, symbolBounds(v));
    }
  }
}

/** The alert ring's annulus as horizontal bands (two short rects per band at the
 *  sides, one wide rect at the top and bottom). */
void markAlertRingDirty() {
  int ro = 0;
  int ri = 0;
  alertFlashRingRadii(&ro, &ri);
  ro += 1;
  ri = std::max(0, ri - 1);
  const int cx = radar::kCenterX;
  const int cy = radar::kCenterY;
  const int band = ui::sc(13);
  for (int y0 = cy - ro; y0 <= cy + ro; y0 += band) {
    const int y1 = std::min(y0 + band, cy + ro + 1);  // exclusive
    const int da = y0 - cy;
    const int db = y1 - 1 - cy;
    const int dmin = (da <= 0 && db >= 0) ? 0 : std::min(std::abs(da), std::abs(db));
    const int dmax = std::max(std::abs(da), std::abs(db));
    if (dmin > ro) {
      continue;
    }
    const int xo = static_cast<int>(sqrtf(static_cast<float>(ro * ro - dmin * dmin))) + 2;
    if (dmax >= ri) {
      regionAdd(&s_dirty, IntRect{cx - xo, y0, 2 * xo + 1, y1 - y0});
      continue;
    }
    const int xi = std::max(0, static_cast<int>(sqrtf(static_cast<float>(ri * ri - dmax * dmax))) - 2);
    regionAdd(&s_dirty, IntRect{cx - xo, y0, xo - xi + 1, y1 - y0});
    regionAdd(&s_dirty, IntRect{cx + xi, y0, xo - xi + 1, y1 - y0});
  }
}

// --- Sweep line ----------------------------------------------------------------------
// Each frame composes the new spoke in a spare full-size buffer and blits only thin
// per-row spans that cover the old and the new spoke. Every panel pixel goes
// straight from its old value to its new one (no erase-then-draw flicker on the
// scanned DSI framebuffer), a few thousand pixels move per frame instead of the
// spoke's bounding box, and the spoke is cut where the bottom sign and the top
// banner sit so it never runs through their text.

PlaneGfxSprite s_sweep_buf(&tft);
bool s_sweep_buf_ready = false;
bool s_sweep_buf_failed = false;

constexpr int kMaxSpokes = 8;
float s_prev_spoke_deg[kMaxSpokes];
/** Spokes on the panel right now (0 = none drawn, nothing to erase). */
int s_prev_spoke_count = 0;

int sweepSpanMargin() {
  return static_cast<int>(radar::kSweepLineHalfWidth) + 3 +
         (hardware::panelUsesCo5300() ? 2 : 0);
}

bool ensureSweepBuf() {
  if (s_sweep_buf_ready) {
    return true;
  }
  if (s_sweep_buf_failed) {
    return false;
  }
  if (!s_sweep_buf.createSprite(radar::kSize, radar::kSize)) {
    Serial.println("radar: sweep buffer alloc failed (direct sweep drawing)");
    s_sweep_buf_failed = true;
    return false;
  }
  s_sweep_buf_ready = true;
  return true;
}

/** x-range [*x0, *x1) of row y within `m` px of the spoke center->(ex, ey). */
bool spokeRowSpan(int ex, int ey, int m, int y, int* x0, int* x1) {
  const float sx = static_cast<float>(radar::kCenterX);
  const float sy = static_cast<float>(radar::kCenterY);
  const float dx = static_cast<float>(ex) - sx;
  const float dy = static_cast<float>(ey) - sy;
  const float ylo = std::min(sy, static_cast<float>(ey)) - m;
  const float yhi = std::max(sy, static_cast<float>(ey)) + m;
  const float fy = static_cast<float>(y);
  if (fy < ylo || fy > yhi) {
    return false;
  }
  float ta = 0.0f;
  float tb = 1.0f;
  if (std::fabs(dy) >= 0.5f) {
    ta = (fy - m - sy) / dy;
    tb = (fy + m - sy) / dy;
    if (ta > tb) {
      std::swap(ta, tb);
    }
    ta = std::max(ta, 0.0f);
    tb = std::min(tb, 1.0f);
    if (ta > tb) {
      ta = tb = std::min(std::max(ta, 0.0f), 1.0f);
    }
  }
  const float xa = sx + ta * dx;
  const float xb = sx + tb * dx;
  int lo = static_cast<int>(floorf(std::min(xa, xb))) - m;
  int hi = static_cast<int>(ceilf(std::max(xa, xb))) + m + 1;
  lo = std::max(lo, 0);
  hi = std::min(hi, static_cast<int>(radar::kSize));
  if (hi <= lo) {
    return false;
  }
  *x0 = lo;
  *x1 = hi;
  return true;
}

/** Visit each row's merged spans covering the given spokes. */
template <typename Fn>
void forEachSpokeSpan(const int* ex, const int* ey, int n, Fn&& fn) {
  if (n <= 0) {
    return;
  }
  const int m = sweepSpanMargin();
  int ymin = radar::kCenterY;
  int ymax = radar::kCenterY;
  for (int i = 0; i < n; ++i) {
    ymin = std::min(ymin, ey[i]);
    ymax = std::max(ymax, ey[i]);
  }
  ymin = std::max(0, ymin - m);
  ymax = std::min(static_cast<int>(radar::kSize) - 1, ymax + m);
  int spans[2 * kMaxSpokes][2];
  for (int y = ymin; y <= ymax; ++y) {
    int count = 0;
    for (int i = 0; i < n; ++i) {
      int a = 0;
      int b = 0;
      if (!spokeRowSpan(ex[i], ey[i], m, y, &a, &b)) {
        continue;
      }
      int k = count++;
      while (k > 0 && spans[k - 1][0] > a) {
        spans[k][0] = spans[k - 1][0];
        spans[k][1] = spans[k - 1][1];
        --k;
      }
      spans[k][0] = a;
      spans[k][1] = b;
    }
    int cur0 = -1;
    int cur1 = -1;
    for (int i = 0; i < count; ++i) {
      if (cur0 >= 0 && spans[i][0] <= cur1) {
        cur1 = std::max(cur1, spans[i][1]);
        continue;
      }
      if (cur0 >= 0) {
        fn(y, cur0, cur1);
      }
      cur0 = spans[i][0];
      cur1 = spans[i][1];
    }
    if (cur0 >= 0) {
      fn(y, cur0, cur1);
    }
  }
}

/** Liang-Barsky: the part [*tin, *tout] of P0->P1 inside r, if any. */
bool segmentInRect(float x0, float y0, float x1, float y1, const IntRect& r, float* tin,
                   float* tout) {
  float t0 = 0.0f;
  float t1 = 1.0f;
  const float dx = x1 - x0;
  const float dy = y1 - y0;
  auto clip = [&](float p, float q) {
    if (std::fabs(p) < 1e-6f) {
      return q >= 0.0f;
    }
    const float t = q / p;
    if (p < 0.0f) {
      if (t > t1) return false;
      if (t > t0) t0 = t;
    } else {
      if (t < t0) return false;
      if (t < t1) t1 = t;
    }
    return true;
  };
  if (clip(-dx, x0 - static_cast<float>(r.x)) &&
      clip(dx, static_cast<float>(r.x + r.w) - x0) &&
      clip(-dy, y0 - static_cast<float>(r.y)) &&
      clip(dy, static_cast<float>(r.y + r.h) - y0)) {
    *tin = t0;
    *tout = t1;
    return true;
  }
  return false;
}

/**
 * How far along center->end (t in [0, 1]) the spoke may run: it stops short of the
 * bottom sign and of the top banner, so it never cuts through their text.
 */
float spokeVisibleEnd(int ex, int ey) {
  float end = 1.0f;
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  const float x0 = static_cast<float>(radar::kCenterX);
  const float y0 = static_cast<float>(radar::kCenterY);
  const float x1 = static_cast<float>(ex);
  const float y1 = static_cast<float>(ey);
  const int keep_off = static_cast<int>(radar::kSweepLineHalfWidth) + 3;
  IntRect band;
  if (overheadSignBounds(&band.x, &band.y, &band.w, &band.h)) {
    const float cut_y = static_cast<float>(band.y - keep_off);
    if (y1 > cut_y && cut_y > y0) {
      end = std::min(end, (cut_y - y0) / (y1 - y0));
    }
  }
  IntRect banner;
  if (ui::sky::bannerBounds(&banner.x, &banner.y, &banner.w, &banner.h)) {
    float tin = 0.0f;
    float tout = 0.0f;
    if (segmentInRect(x0, y0, x1, y1, grownRect(banner, keep_off), &tin, &tout)) {
      end = std::min(end, tin);
    }
  }
#else
  (void)ex;
  (void)ey;
#endif
  return end;
}

/** Spoke straight onto the panel (no compose buffer), cut like the composed one. */
void drawClippedSpoke(PlaneGfx& gfx, float angle_deg, uint16_t color) {
  int ex = 0;
  int ey = 0;
  sweepSpokeEndpoint(angle_deg, &ex, &ey);
  const float t = spokeVisibleEnd(ex, ey);
  if (t * static_cast<float>(radar::kSweepRadiusPx) < 2.0f) {
    return;
  }
  const float x0 = static_cast<float>(radar::kCenterX);
  const float y0 = static_cast<float>(radar::kCenterY);
  gfx.drawWideLine(radar::kCenterX, radar::kCenterY,
                   static_cast<int16_t>(lroundf(x0 + t * (static_cast<float>(ex) - x0))),
                   static_cast<int16_t>(lroundf(y0 + t * (static_cast<float>(ey) - y0))),
                   radar::kSweepLineHalfWidth, color);
}

void drawClippedSweep(PlaneGfx& gfx, const float* angles, int count) {
  // Trail first (older, dimmer), lead last.
  for (int i = 0; i < count; ++i) {
    const bool lead = i == count - 1;
    drawClippedSpoke(gfx, angles[i], lead ? radar::kColorSweep : radar::kColorSweepTrail);
  }
}

/**
 * Rasterize one spoke into `buf` by distance to its center line: an even width at
 * every angle (the generic wide line leaves a checkerboard on 45-degree diagonals).
 * Writes only inside the spoke's own spans, which the caller has just refreshed.
 */
void rasterSpoke(uint16_t* buf, int stride, float angle_deg, uint16_t color) {
  int ex = 0;
  int ey = 0;
  sweepSpokeEndpoint(angle_deg, &ex, &ey);
  const float t_end = spokeVisibleEnd(ex, ey);
  if (t_end * static_cast<float>(radar::kSweepRadiusPx) < 2.0f) {
    return;
  }
  const float ax = static_cast<float>(radar::kCenterX);
  const float ay = static_cast<float>(radar::kCenterY);
  const float dx = static_cast<float>(ex) - ax;
  const float dy = static_cast<float>(ey) - ay;
  const float len2 = dx * dx + dy * dy;
  // Ink out to hw from the center line, then a one-pixel soft edge: smooth at every
  // angle. The edge stays inside sweepSpanMargin(), so erasing still covers it.
  const float hw = radar::kSweepLineHalfWidth + 0.3f;
  const float reach = hw + 0.5f;
  const float reach2 = reach * reach;
  const float solid = std::max(0.0f, hw - 0.5f);
  const float solid2 = solid * solid;
  const int one_ex[1] = {ex};
  const int one_ey[1] = {ey};
  forEachSpokeSpan(one_ex, one_ey, 1, [&](int y, int a, int b) {
    const float py = static_cast<float>(y) - ay;
    uint16_t* row = buf + static_cast<size_t>(y) * stride;
    for (int x = a; x < b; ++x) {
      const float px = static_cast<float>(x) - ax;
      float u = (px * dx + py * dy) / len2;
      u = std::min(std::max(u, 0.0f), t_end);
      const float qx = px - u * dx;
      const float qy = py - u * dy;
      const float d2 = qx * qx + qy * qy;
      if (d2 >= reach2) {
        continue;
      }
      if (d2 <= solid2) {
        row[x] = color;
        continue;
      }
      const float cov = reach - sqrtf(d2);
      row[x] = hardware::aa::blend565(color, row[x], static_cast<uint32_t>(cov * 255.0f));
    }
  });
}

/** Put the content sprite back under the spokes now on the panel. */
void eraseSweepFromPanel() {
  if (s_prev_spoke_count == 0 || !s_content_ready || !s_content_base_valid) {
    s_prev_spoke_count = 0;
    return;
  }
  int ex[kMaxSpokes];
  int ey[kMaxSpokes];
  for (int i = 0; i < s_prev_spoke_count; ++i) {
    sweepSpokeEndpoint(s_prev_spoke_deg[i], &ex[i], &ey[i]);
  }
  const uint16_t* content = s_content.buffer();
  const int stride = s_content.width();
  forEachSpokeSpan(ex, ey, s_prev_spoke_count, [&](int y, int a, int b) {
    tft.blitRegionFromBuffer(static_cast<int16_t>(a), static_cast<int16_t>(y),
                             static_cast<int16_t>(b - a), 1,
                             content + static_cast<size_t>(y) * stride + a,
                             static_cast<int16_t>(stride));
  });
  s_prev_spoke_count = 0;
}

void updateSweepOnPanel(float lead_deg) {
  const uint32_t t0 = micros();
  float angles[kMaxSpokes] = {};
  const int count = collectSweepAngles(lead_deg, angles, kMaxSpokes);

  if (!ensureSweepBuf() || !s_content_base_valid) {
    // No spare buffer: erase the old spoke from the content sprite, draw on the panel.
    eraseSweepFromPanel();
    drawClippedSweep(tft, angles, count);
  } else {
    // Old and new spokes together: content -> compose buffer -> new spoke -> panel.
    int ex[2 * kMaxSpokes];
    int ey[2 * kMaxSpokes];
    int n = 0;
    for (int i = 0; i < s_prev_spoke_count; ++i, ++n) {
      sweepSpokeEndpoint(s_prev_spoke_deg[i], &ex[n], &ey[n]);
    }
    for (int i = 0; i < count; ++i, ++n) {
      sweepSpokeEndpoint(angles[i], &ex[n], &ey[n]);
    }
    const uint16_t* content = s_content.buffer();
    uint16_t* compose = s_sweep_buf.bufferMut();
    const int stride = s_content.width();
    forEachSpokeSpan(ex, ey, n, [&](int y, int a, int b) {
      const size_t o = static_cast<size_t>(y) * stride + a;
      memcpy(compose + o, content + o, static_cast<size_t>(b - a) * sizeof(uint16_t));
    });
    for (int i = 0; i < count; ++i) {  // trail first, lead last
      rasterSpoke(compose, stride, angles[i],
                  i == count - 1 ? radar::kColorSweep : radar::kColorSweepTrail);
    }
    forEachSpokeSpan(ex, ey, n, [&](int y, int a, int b) {
      tft.blitRegionFromBuffer(static_cast<int16_t>(a), static_cast<int16_t>(y),
                               static_cast<int16_t>(b - a), 1,
                               compose + static_cast<size_t>(y) * stride + a,
                               static_cast<int16_t>(stride));
    });
  }
  tft.setTextDatum(TextDatum::TopLeft);

  for (int i = 0; i < count; ++i) {
    s_prev_spoke_deg[i] = angles[i];
  }
  s_prev_spoke_count = count;
  const uint32_t us = micros() - t0;
  s_perf_sweep.add(us);
  if (config::kRadarSweepTraceDebug && us >= 8000) {
    Serial.printf("[sweep] panel ang=%.1f us=%lu\n", lead_deg, static_cast<unsigned long>(us));
  }
}

void drawSweepSpokeOn(PlaneGfx& gfx, float angle_deg, uint16_t color) {
  int ex = 0;
  int ey = 0;
  sweepSpokeEndpoint(angle_deg, &ex, &ey);
  gfx.drawWideLine(radar::kCenterX, radar::kCenterY, ex, ey, radar::kSweepLineHalfWidth,
                   color);
}

/** Unclipped spoke straight onto a target (no-sprite fallbacks only). */
void drawSweepAtOn(PlaneGfx& gfx, float lead_deg) {
  if (radar::kSweepTrailLines <= 1) {
    drawSweepSpokeOn(gfx, lead_deg, radar::kColorSweep);
    return;
  }

  for (int i = radar::kSweepTrailLines - 1; i >= 1; --i) {
    const float t = static_cast<float>(i) / static_cast<float>(radar::kSweepTrailLines - 1);
    const float angle = lead_deg - t * radar::kSweepTrailSpanDeg;
    drawSweepSpokeOn(gfx, angle, radar::kColorSweepTrail);
  }
  drawSweepSpokeOn(gfx, lead_deg, radar::kColorSweep);
}

float currentSweepAngleDeg() {
  const unsigned long t = millis() % radar::kSweepPeriodMs;
  return 360.0f * static_cast<float>(t) / static_cast<float>(radar::kSweepPeriodMs);
}

void resetDisplaySweepAngle(unsigned long now) {
  s_display_sweep_deg = currentSweepAngleDeg();
  s_last_sweep_paint_ms = now;
  s_display_sweep_init = true;
}

float advanceDisplaySweepAngle(unsigned long now) {
  if (!s_display_sweep_init) {
    resetDisplaySweepAngle(now);
    return s_display_sweep_deg;
  }

  unsigned long dt = now - s_last_sweep_paint_ms;
  s_last_sweep_paint_ms = now;
  if (dt == 0) {
    return s_display_sweep_deg;
  }

  if (dt > radar::kSweepGapPauseMs) {
    dt = radar::kSweepFrameMs;
  } else if (dt > radar::kSweepMaxStepMs) {
    dt = radar::kSweepMaxStepMs;
  }

  const float rate = 360.0f / static_cast<float>(radar::kSweepPeriodMs);
  s_display_sweep_deg += rate * static_cast<float>(dt);
  if (s_display_sweep_deg >= 360.0f) {
    s_display_sweep_deg = std::fmod(s_display_sweep_deg, 360.0f);
  }
  return s_display_sweep_deg;
}

void recoverSweepAfterGap(unsigned long gap_ms) {
  if (gap_ms <= radar::kSweepGapPauseMs) {
    return;
  }
  if (s_prev_spoke_count > 0) {
    eraseSweepFromPanel();
    if (config::kRadarSweepTraceDebug) {
      Serial.printf("[sweep] gap_recover gap=%lums\n", gap_ms);
    }
  }
}

/** Symbol plus the tag box it was drawn with; the box MUST be the resolved one
 *  rather than a re-derived guess, or old text ghosts on the panel. */
IntRect aircraftMarkerBounds(int x, int y, const label_layout::Box& tag) {
  const int symbol_half = symbolBoundHalfPx();
  constexpr int kPad = ui::sc(6);

  int min_x = x - symbol_half;
  int max_x = x + symbol_half;
  int min_y = y - symbol_half;
  int max_y = y + symbol_half;

  if (!tag.empty()) {
    min_x = std::min(min_x, tag.x - kPad);
    max_x = std::max(max_x, tag.x + tag.w + kPad);
    min_y = std::min(min_y, tag.y - kPad);
    max_y = std::max(max_y, tag.y + tag.h + kPad);
  }

  return clampRectToScreen(
      IntRect(min_x, min_y, max_x - min_x + 1, max_y - min_y + 1));
}

/** The rects a plane's drawing covers, for the dirty diff: on the 4C one per part
 *  (symbol or rim icon, then the tag, then an overhead moment's look arrow), elsewhere
 *  one box around both. */
int planeDirtyRects(const PlaneView& v, IntRect* out) {
  if (v.beyond) {
    out[0] = clampRectToScreen(dotBounds(v));
    return 1;
  }
  if (!kPreciseRepaint) {
    out[0] = aircraftMarkerBounds(v.x, v.y, v.tag_box);
    return 1;
  }
  out[0] = clampRectToScreen(symbolBounds(v));
  int n = 1;
  if (!v.tag_box.empty()) {
    out[n++] = clampRectToScreen(tagBounds(v));
  }
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  if (v.moment > 0) {
    out[n++] = clampRectToScreen(momentArrowRect(v.moment_arrow_deg));
  }
#endif
  return n;
}

/** Markers from the current views (hidden planes have none). */
size_t collectAircraftMarkers(CachedAircraftMarker* markers, size_t max_markers) {
  if (markers == nullptr || max_markers == 0) {
    return 0;
  }
  const services::adsb::Aircraft* planes = services::adsb::aircraftList();
  auto fill = [](CachedAircraftMarker& marker, const PlaneView& v,
                 const services::adsb::Aircraft& plane, bool ghost) {
    marker.plane = plane;
    marker.x = v.x;
    marker.y = v.y;
    marker.beyond_dot = v.beyond;
    marker.tag_box = v.beyond ? label_layout::Box{} : v.tag_box;
    marker.color = v.base_color;
    marker.look = static_cast<uint8_t>((v.highlighted ? 1 : 0) | (v.notable ? 2 : 0) |
                                       (v.emergency ? 4 : 0) | ((v.moment & 0x0F) << 3));
    marker.text_hash = tagTextHash(v.text);
    marker.disp_track = v.disp_track;
    marker.rect_count = static_cast<uint8_t>(planeDirtyRects(v, marker.rects));
    marker.alpha = drawnAlpha(v);
    marker.ghost = ghost;
  };
  size_t count = 0;
  for (size_t i = 0; i < s_view_count && count < max_markers && planes != nullptr; ++i) {
    const PlaneView& v = s_views[i];
    fill(markers[count++], v, planes[v.index], false);
  }
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  for (size_t g = 0; g < s_ghost_count && count < max_markers; ++g) {
    fill(markers[count++], s_ghosts[g].v, s_ghosts[g].plane, true);
  }
#endif
  return count;
}

void addMarkerRects(const CachedAircraftMarker& marker, RegionList* out) {
  for (int i = 0; i < marker.rect_count; ++i) {
    regionAdd(out, marker.rects[i]);
  }
}

bool sameRect(const IntRect& a, const IntRect& b) {
  return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h;
}

bool aircraftIdentityMatch(const services::adsb::Aircraft& a,
                           const services::adsb::Aircraft& b) {
  if (a.callsign[0] != '\0' && b.callsign[0] != '\0') {
    return strcmp(a.callsign, b.callsign) == 0;
  }
  constexpr float kPosEps = 0.001f;
  return fabsf(a.lat - b.lat) < kPosEps && fabsf(a.lon - b.lon) < kPosEps;
}

/** Same plane, and both live or both a fading-out ghost (a plane that leaves becomes a
 *  ghost at the same spot: that is a new item, not the old one unchanged). */
bool sameMarkerKind(const CachedAircraftMarker& a, const CachedAircraftMarker& b) {
  return a.ghost == b.ghost && aircraftIdentityMatch(a.plane, b.plane);
}

/** Anything about the plane's look that can change its pixels without moving any of
 *  its rects. */
bool markerLookChanged(const CachedAircraftMarker& prev, const CachedAircraftMarker& curr) {
  if (strcmp(prev.plane.callsign, curr.plane.callsign) != 0) {
    return true;
  }
  if (strcmp(prev.plane.type, curr.plane.type) != 0) {
    return true;
  }
  if (strcmp(prev.plane.alt, curr.plane.alt) != 0) {
    return true;
  }
  if (prev.plane.vert_rate_fpm != curr.plane.vert_rate_fpm) {
    return true;
  }
  if (prev.plane.db_flags != curr.plane.db_flags ||
      strcmp(prev.plane.squawk, curr.plane.squawk) != 0) {
    return true;  // highlight / color can follow these
  }
  // The icon follows the emitter category (often only on a later poll); watch-list
  // and notable matches can follow the registration or the hex.
  if (strcmp(prev.plane.category, curr.plane.category) != 0 ||
      strcmp(prev.plane.registration, curr.plane.registration) != 0 ||
      strcmp(prev.plane.hex, curr.plane.hex) != 0) {
    return true;
  }
  // What the views made of it all: color, highlight, notable, emergency, tag text.
  if (prev.color != curr.color || prev.look != curr.look || prev.text_hash != curr.text_hash) {
    return true;
  }
  // Plane fades and cloud awareness: the same parts at another opacity.
  return prev.alpha != curr.alpha;
}

/** One plane, last frame and now: repaint everything it covered and covers when its look
 *  or layout changed, else only the parts that moved or (the symbol) turned. */
void addMarkerChange(const CachedAircraftMarker& prev, const CachedAircraftMarker& curr,
                     RegionList* out) {
  // A tag can change slot or tier while its own aircraft sits still, when traffic
  // around it moves: its part rects then differ in number or place.
  if (prev.beyond_dot != curr.beyond_dot || prev.rect_count != curr.rect_count ||
      !prev.tag_box.sameAs(curr.tag_box) || markerLookChanged(prev, curr)) {
    addMarkerRects(prev, out);
    addMarkerRects(curr, out);
    return;
  }
  for (int i = 0; i < curr.rect_count; ++i) {
    // Part 0 is the symbol: it also changes when the plane moves or its icon turns
    // (the icon eases between polls in the icon cache's steps on the 4C).
    const bool symbol_changed = i == 0 && (prev.x != curr.x || prev.y != curr.y ||
                                           fabsf(prev.disp_track - curr.disp_track) > 0.5f);
    if (symbol_changed || !sameRect(prev.rects[i], curr.rects[i])) {
      regionAdd(out, prev.rects[i]);
      regionAdd(out, curr.rects[i]);
    }
  }
}

/** Add the old and new rects of every marker that moved or changed look. */
void addChangedMarkerBounds(const CachedAircraftMarker* current, size_t curr_count,
                            RegionList* out) {
  memset(s_marker_prev_used, 0, sizeof(s_marker_prev_used));

  for (size_t c = 0; c < curr_count; ++c) {
    int prev_i = -1;
    // Same slot first: glide frames (and most polls) list the planes in the same
    // order, so the search below is the exception.
    if (c < s_prev_aircraft_marker_count && !s_marker_prev_used[c] &&
        sameMarkerKind(s_prev_aircraft_markers[c], current[c])) {
      prev_i = static_cast<int>(c);
    }
    for (size_t p = 0; prev_i < 0 && p < s_prev_aircraft_marker_count; ++p) {
      if (s_marker_prev_used[p]) {
        continue;
      }
      if (sameMarkerKind(s_prev_aircraft_markers[p], current[c])) {
        prev_i = static_cast<int>(p);
      }
    }

    if (prev_i >= 0) {
      s_marker_prev_used[static_cast<size_t>(prev_i)] = true;
      addMarkerChange(s_prev_aircraft_markers[static_cast<size_t>(prev_i)], current[c], out);
    } else {
      addMarkerRects(current[c], out);
    }
  }

  for (size_t p = 0; p < s_prev_aircraft_marker_count; ++p) {
    if (!s_marker_prev_used[p]) {
      addMarkerRects(s_prev_aircraft_markers[p], out);
    }
  }
}

void savePrevAircraftMarkers() {
  s_prev_aircraft_marker_count = collectAircraftMarkers(s_prev_aircraft_markers, kMaxMarkers);
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  saveVectorsAsDrawn();
#endif
}

/**
 * Bring the content sprite and the panel up to date with s_dirty: a region rebuild
 * when only some rects changed (alert pulse, ring blink, banner, toast, gliding
 * planes), else a full one. False when nothing could be rebuilt (no sprites).
 *
 * `glided`: s_dirty holds a glide frame (planes moved since the last poll, views
 * current). A full rebuild then keeps those views (re-placing the tags here would make
 * them jump between polls) and still pushes only the dirty rects.
 */
bool rebuildAndBlitDirty(bool glided = false) {
  bool full = s_dirty.full || !s_content_base_valid;
  if (!full && !rebuildContentRegion(s_dirty)) {
    full = true;
  }
  if (full) {
    const bool keep_views = glided && !s_dirty.full && planeViewsCurrent();
    if (!rebuildContentBase(!keep_views)) {
      return false;
    }
    // Views and the sign were refreshed: anything on screen may have moved.
    if (!keep_views) {
      s_dirty.full = true;
    }
  }
  blitRegionsToPanel(s_dirty);
  if (full || glided) {
    savePrevAircraftMarkers();
  }
  s_dirty.clear();
  return true;
}

/** ui::look::revision() the radar's sprites, views and motion state were made for. */
uint32_t s_look_revision = 0;

/**
 * A look switch changed (settings page on the device, or the web page while the radar
 * shows): rebuild everything drawn with the old set. The background carries the rim
 * shading and the map tone (the basemap keeps toned and plain decodes apart), the
 * content carries plane shadows and tag halos, and the views carry the glide state.
 * One compare per frame when nothing changed.
 */
void syncLookSwitches() {
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  // Cloud awareness: a new report (or one going stale) changes the sky line in the
  // background and which planes are drawn faded.
  static uint32_t s_sky_revision = 0;
  const uint32_t sky = services::ceiling::revision();
  if (sky != s_sky_revision) {
    s_sky_revision = sky;
    s_basemap_bg_stale = true;
    s_dirty.full = true;
    s_content_base_valid = false;
    s_views_valid = false;
  }
#endif
  const uint32_t rev = ui::look::revision();
  if (rev == s_look_revision) {
    return;
  }
  s_look_revision = rev;
  // Turned off and on again later, planes must start from their fixes, not glide in
  // from wherever they were drawn when it went off.
  plane_motion::reset();
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  s_fade_seed = true;  // a switch flipped is not traffic arriving
  plane_trails::reset();  // switched off and on again: start the trails afresh
  if (!momentOn()) {
    overhead_moment::reset();
  }
#endif
  s_basemap_bg_stale = true;
  s_dirty.full = true;
  s_content_base_valid = false;
  s_views_valid = false;
}

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
/**
 * Overhead moments: step each plane's moment level (icon size, halo, arrow) between
 * polls, gliding or not. Only updates the views; true when a level changed, and the
 * caller then diffs the markers like a glide frame. Nothing to do (one call) while no
 * moment is scheduled.
 */
bool momentTick(unsigned long now) {
  if (!momentOn() || !s_views_valid) {
    return false;
  }
  if (!overhead_moment::busy(static_cast<uint32_t>(now))) {
    // The last moment may have just retired: its plane still has to step back to 0.
    bool shown = false;
    for (size_t s = 0; s < s_sym_order_count && !shown; ++s) {
      shown = s_views[s_sym_order[s]].moment > 0;
    }
    if (!shown) {
      return false;
    }
  }
  static unsigned long s_last_ms = 0;
  if (now - s_last_ms < 30UL) {
    return false;
  }
  s_last_ms = now;
  const services::adsb::Aircraft* planes = services::adsb::aircraftList();
  if (planes == nullptr) {
    return false;
  }
  bool changed = false;
  for (size_t s = 0; s < s_sym_order_count; ++s) {
    PlaneView& v = s_views[s_sym_order[s]];
    float deg = v.moment_arrow_deg;
    const uint8_t lv =
        overhead_moment::level(s_aircraft_label_keys[v.index], static_cast<uint32_t>(now), &deg);
    if (lv != v.moment) {
      v.moment = lv;
      v.moment_arrow_deg = deg;
      setSymbolExtent(v, planes[v.index]);
      changed = true;
    }
  }
  return changed;
}
#endif

/**
 * Smooth motion: every glide interval, move the planes to where they are now and
 * mark each one that moved (old and new symbol + tag) dirty. True when something
 * moved; the caller then rebuilds and blits with rebuildAndBlitDirty(true).
 */
bool glideTick(unsigned long now) {
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  // Plane fades step on the same frames (also with smooth motion off).
  if (!smoothMotionOn() && !planeFadesAnimating()) {
    return false;
  }
#else
  if (!smoothMotionOn()) {
    return false;
  }
#endif
  static unsigned long s_last_glide_ms = 0;
  if (now - s_last_glide_ms < s_glide_interval_ms) {
    return false;
  }
  // Only on top of a valid frame whose views match the aircraft list; anything else
  // is a full rebuild first, which places the planes at their current spots anyway.
  if (!s_views_valid || !s_content_ready || !s_content_base_valid || s_dirty.full ||
      !planeViewsCurrent()) {
    return false;
  }
  s_last_glide_ms = now;
  const bool moved = animatePlaneViews(static_cast<uint32_t>(now));
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  // Heading lines move with their planes; a trail also changes when it gains or
  // loses a point while its plane has not moved a whole pixel.
  const bool vectors_changed = addChangedVectorBounds(&s_dirty);
#else
  const bool vectors_changed = false;
#endif
  if (!moved && !vectors_changed) {
    return false;
  }
  if (moved) {
    const size_t curr_count = collectAircraftMarkers(s_current_aircraft_markers, kMaxMarkers);
    addChangedMarkerBounds(s_current_aircraft_markers, curr_count, &s_dirty);
  }
  return true;
}

/** Stretch the glide interval so glide frames stay a small share of the loop: about
 *  1/6 of the time (cost x 6), between kRadarGlideFrameMs and kRadarGlideFrameMaxMs. */
void noteGlideCost(uint32_t us, int dirty_px) {
  s_perf_glide.add(us);
  s_perf_glide_px += static_cast<uint64_t>(dirty_px);
  const unsigned long want = static_cast<unsigned long>(us) * 6UL / 1000UL;
  unsigned long ivl = (s_glide_interval_ms + want) / 2;  // settle over a few frames
  ivl = std::max(ivl, config::kRadarGlideFrameMs);
  ivl = std::min(ivl, config::kRadarGlideFrameMaxMs);
  s_glide_interval_ms = ivl;
}

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
/** Day <-> night map crossfade: long enough to read as dusk falling, not a cut. */
constexpr unsigned long kDayNightFadeMs = 2500;

/**
 * The day / night map flipped while the radar shows: rebuild the background (the
 * other bake, the matching palette and inks) and the frame inside a screen change,
 * then let screen_fx fade old -> new slowly. The radar keeps drawing into the new
 * picture meanwhile, so planes and the sweep keep moving through the fade. If the
 * map cannot be decoded right now, the stale flag retries it on a later frame
 * (without the fade).
 */
void dayNightFlip() {
  s_basemap_bg_stale = true;
  s_content_base_valid = false;
  if (!s_bg_ready || !s_content_ready) {
    return;  // no frame yet: the next full draw shows the right map
  }
  ui::fx::beginScreenChange();
  initPalette();
  if (rebuildBackgroundSprite()) {
    s_dirty.full = true;
    rebuildAndBlitDirty();
  }
  ui::fx::endSlowCrossfade(kDayNightFadeMs);
}
#endif

}  // namespace

static void blitStatic() {
  initPalette();

  if (!s_bg_ready) {
    const DrawScope scope(tft);
    drawStaticGrid(tft);
    drawAircraft();
    tft.setTextDatum(TextDatum::TopLeft);
    return;
  }

  if (!rebuildContentBase(true)) {
    s_bg.pushSprite(0, 0);
    drawAircraft();
    tft.setTextDatum(TextDatum::TopLeft);
    return;
  }

  s_content.pushSprite(0, 0);
  s_prev_spoke_count = 0;  // the full push replaced any spoke on the panel
  tft.setTextDatum(TextDatum::TopLeft);
  if (displayPrefsSweepLineEnabled()) {
    resetDisplaySweepAngle(millis());
    updateSweepOnPanel(s_display_sweep_deg);
  }
  savePrevAircraftMarkers();
}

void radarDisplayRefreshSweep() {
  radar::scaleTick();
  perfTick();
  initPalette();
  syncLookSwitches();
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  if (services::basemap::tickDayNight()) {
    dayNightFlip();
  }
#endif
  {
    // The pill also follows the clock (first data arriving, planes leaving range);
    // a few checks a second is plenty.
    static unsigned long s_last_pill_check_ms = 0;
    const unsigned long now_ms = millis();
    if (now_ms - s_last_pill_check_ms >= 250UL) {
      s_last_pill_check_ms = now_ms;
      syncStatusPill();
    }
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
    tickIdleGlow(now_ms);
#endif
  }

  if (s_basemap_bg_stale) {
    const bool can_try =
        !services::basemap::wantsDisplay() || services::basemap::cacheReady() ||
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
        (ESP.getFreeHeap() >= 22000 &&  // 4C decodes into PSRAM; no HTTPS wait
#else
        (!services::https::busy() && ESP.getFreeHeap() >= 22000 &&
#endif
         ESP.getMaxAllocHeap() >= 10000);
    if (can_try) {
      Serial.printf("[basemap] applying stale bg https=%d heap=%u max_blk=%u\n",
                    services::https::busy() ? 1 : 0, ESP.getFreeHeap(),
                    ESP.getMaxAllocHeap());
      rebuildBackgroundSprite();
    } else {
      static unsigned long s_last_stale_log_ms = 0;
      const unsigned long now_ms = millis();
      if (now_ms - s_last_stale_log_ms >= 2000UL) {
        Serial.printf("[basemap] wait apply https=%d heap=%u max_blk=%u\n",
                      services::https::busy() ? 1 : 0, ESP.getFreeHeap(),
                      ESP.getMaxAllocHeap());
        s_last_stale_log_ms = now_ms;
      }
    }
  } else if (!s_bg_ready) {
    rebuildBackgroundSprite();
  }

  const unsigned long now = millis();
  const bool draw_sweep = displayPrefsSweepLineEnabled();

  if (!s_content_ready) {
    if (!ensureContentSprite()) {
      if (config::kRadarResumeDebug) {
        static unsigned long s_last_no_sprite_log_ms = 0;
        const unsigned long now_ms = millis();
        if (now_ms - s_last_no_sprite_log_ms >= 2000UL) {
          Serial.printf("[radar] sweep_no_sprite bg=%d content=%d base=%d heap=%u max_blk=%u\n",
                        s_bg_ready ? 1 : 0, s_content_ready ? 1 : 0,
                        s_content_base_valid ? 1 : 0, ESP.getFreeHeap(), ESP.getMaxAllocHeap());
          s_last_no_sprite_log_ms = now_ms;
        }
      }
      const DrawScope scope(tft);
      if (draw_sweep) {
        unsigned long paint_gap = 0;
        if (s_display_sweep_init && s_last_sweep_paint_ms > 0) {
          paint_gap = now - s_last_sweep_paint_ms;
        }
        recoverSweepAfterGap(paint_gap);
        const float angle = advanceDisplaySweepAngle(now);
        drawSweepAtOn(tft, angle);
      }
      drawAircraft();
      tft.setTextDatum(TextDatum::TopLeft);
      if (!s_dirty.empty()) {
        savePrevAircraftMarkers();
        s_dirty.clear();
      }
      return;
    }
  }

  // Alert pulse: only the highlighted symbols change color.
  {
    static bool s_last_pulse = false;
    const bool cur_pulse = services::alert::pulsePhase();
    if (cur_pulse != s_last_pulse) {
      s_last_pulse = cur_pulse;
      markHighlightedSymbolsDirty();
    }
  }
  // Alert ring blink (and its end): only the ring's band changes.
  {
    static uint32_t s_last_ring_phase = 0;
    const uint32_t phase = alertFlashPhase();
    if (phase != s_last_ring_phase) {
      s_last_ring_phase = phase;
      markAlertRingDirty();
    }
  }

  // Gliding planes: their old and new spots join the dirty rects of this frame.
  const uint32_t glide_t0 = micros();
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  // Overhead moments step on their own clock (also with smooth motion off); a glide
  // frame's diff covers them, else they get one of their own.
  const bool moment_changed = momentTick(now);
  bool glided = glideTick(now);
  if (moment_changed && !glided && s_content_ready && s_content_base_valid && !s_dirty.full &&
      planeViewsCurrent()) {
    const size_t curr_count =
        collectAircraftMarkers(s_current_aircraft_markers, services::adsb::kMaxAircraft);
    addChangedMarkerBounds(s_current_aircraft_markers, curr_count, &s_dirty);
    glided = true;
  }
#else
  const bool glided = glideTick(now);
#endif
  const int glide_px = !glided ? 0 : s_dirty.full ? radar::kSize * radar::kSize : s_dirty.area();

  if (!s_dirty.empty() || !s_content_base_valid) {
    if (!rebuildAndBlitDirty(glided)) {
      if (config::kRadarResumeDebug) {
        static unsigned long s_last_rebuild_fail_ms = 0;
        const unsigned long now_ms = millis();
        if (now_ms - s_last_rebuild_fail_ms >= 2000UL) {
          Serial.printf("[radar] sweep_rebuild_fail bg=%d content=%d base=%d dirty=%d heap=%u "
                        "max_blk=%u\n",
                        s_bg_ready ? 1 : 0, s_content_ready ? 1 : 0,
                        s_content_base_valid ? 1 : 0, s_dirty.empty() ? 0 : 1,
                        ESP.getFreeHeap(), ESP.getMaxAllocHeap());
          s_last_rebuild_fail_ms = now_ms;
        }
      }
      return;
    }
  }
  if (glided) {
    noteGlideCost(micros() - glide_t0, glide_px);
  }

  if (draw_sweep) {
    unsigned long paint_gap = 0;
    if (s_display_sweep_init && s_last_sweep_paint_ms > 0) {
      paint_gap = now - s_last_sweep_paint_ms;
    }
    recoverSweepAfterGap(paint_gap);
    const float angle = advanceDisplaySweepAngle(now);
    updateSweepOnPanel(angle);
  } else if (s_prev_spoke_count > 0) {
    eraseSweepFromPanel();
    tft.setTextDatum(TextDatum::TopLeft);
  }
}

void radarDisplayDraw() {
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  // Coming back to the radar after sunset (or sunrise): the full draw below shows
  // the right map at once, no fade.
  services::basemap::tickDayNight();
#endif
  initPalette();
  initLabelMetrics();
  syncLookSwitches();  // the rebuild below then draws with the current switches
  syncStatusPill();
  s_dirty.clear();
  s_content_base_valid = false;
  s_prev_spoke_count = 0;
  s_display_sweep_init = false;
  s_prev_aircraft_marker_count = 0;
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  // The radar coming on screen shows its planes at once; nothing left over fades.
  s_fade_seed = true;
  s_ghost_count = 0;
  s_vec_prev_count = 0;
#endif

  if (rebuildBackgroundSprite() && ensureContentSprite()) {
    blitStatic();
    return;
  }

  const DrawScope scope(tft);
  drawStaticGrid(tft);
  if (displayPrefsSweepLineEnabled()) {
    resetDisplaySweepAngle(millis());
    drawSweepAtOn(tft, s_display_sweep_deg);
  }
  drawAircraft();
  tft.setTextDatum(TextDatum::TopLeft);
  savePrevAircraftMarkers();
}

void radarDisplayRefreshAircraft() {
  initPalette();
  // First data / empty scope / planes back: the status pill may come or go.
  syncStatusPill();
  // One pass per poll: the sign first (whether it shows decides where tags may go),
  // then positions, highlights, tag text and the new tag layout. The dirty rects must
  // cover where the labels are about to land, not where they were. The rebuild below
  // reuses these views and leaves the sign alone, so nothing changes after this.
  const bool sign_changed = refreshViewsAndSign();

  const size_t curr_count = collectAircraftMarkers(s_current_aircraft_markers, kMaxMarkers);
  // Pending rects (banner, toast...) ride along with this rebuild.
  addChangedMarkerBounds(s_current_aircraft_markers, curr_count, &s_dirty);
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  addChangedVectorBounds(&s_dirty);
#endif
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  // Repaint the sign's band only when its text, logo or visibility changed.
  if (sign_changed) {
    IntRect band;
    overheadSignBounds(&band.x, &band.y, &band.w, &band.h);
    regionAdd(&s_dirty, band);
  }
#else
  (void)sign_changed;
#endif
  if (s_dirty.empty()) {
    return;
  }

  hardware::gfxLogf("[radar] adsb dirty rects=%d px=%d full=%d", s_dirty.count, s_dirty.area(),
                    s_dirty.full ? 1 : 0);
  if (config::kSerialTraceDebug) {
    Serial.printf("[radar] adsb dirty rects=%d px=%d full=%d\n", s_dirty.count, s_dirty.area(),
                  s_dirty.full ? 1 : 0);
  }

  if (!s_bg_ready) {
    rebuildBackgroundSprite();
  }

  // Apply the aircraft change to the panel immediately so blips track the ADS-B
  // poll (~2s) instead of waiting for a later frame. If the offscreen content sprite
  // is unavailable (low heap), the sweep path retries with a full rebuild.
  if (!ensureContentSprite() || !rebuildContentBase(false)) {
    s_content_base_valid = false;
    if (config::kRadarResumeDebug) {
      static unsigned long s_last_defer_ms = 0;
      const unsigned long now_ms = millis();
      if (now_ms - s_last_defer_ms >= 2000UL) {
        Serial.printf("[radar] ac_refresh_defer bg=%d content=%d base=%d heap=%u max_blk=%u\n",
                      s_bg_ready ? 1 : 0, s_content_ready ? 1 : 0,
                      s_content_base_valid ? 1 : 0, ESP.getFreeHeap(), ESP.getMaxAllocHeap());
        s_last_defer_ms = now_ms;
      }
    }
    if (config::kRadarSweepTraceDebug) {
      Serial.println("[sweep] aircraft_refresh deferred (no content sprite)");
    }
    return;
  }

  PanelSession panel(tft);
  // A spoke cut by these blits is put right by the next sweep frame (it restores
  // the old spoke's pixels from the new content).
  blitRegionsToPanel(s_dirty);
  savePrevAircraftMarkers();
  s_dirty.clear();
}

void radarDisplaySetLinkStatus(RadarLinkStatus status) {
  if (status == s_link_status) {
    return;
  }
  s_link_status = status;
  // The badge blocks tags, so re-place them around it: repaint the whole layer.
  radarDisplayInvalidateAircraft();
  syncStatusPill();
}

RadarLinkStatus radarDisplayLinkStatus() { return s_link_status; }

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
namespace {
void markRadarRectDirty(const IntRect& r) { regionAdd(&s_dirty, r); }
}  // namespace

namespace {
void showToast(ToastKind kind, bool on) {
  // The two kinds differ in width: repaint the old toast's area too.
  markRadarRectDirty(grownRect(soundToastRect(), 1));
  s_toast_kind = kind;
  s_sound_toast_on = on;
  s_sound_toast_until_ms = millis() + kSoundToastMs;
  if (s_sound_toast_until_ms == 0) {
    s_sound_toast_until_ms = 1;
  }
  markRadarRectDirty(grownRect(soundToastRect(), 1));
  markRadarRectDirty(muteIconRect());
  markRadarRectDirty(airlinerBadgeRect());
}
}  // namespace

void radarDisplayShowSoundToast(bool sound_on) { showToast(ToastKind::Sound, sound_on); }

void radarDisplayShowAirlinersToast(bool shown) { showToast(ToastKind::Airliners, shown); }

void radarDisplayTickSoundOverlay() {
  if (s_sound_toast_until_ms != 0 &&
      static_cast<long>(millis() - s_sound_toast_until_ms) >= 0) {
    s_sound_toast_until_ms = 0;
  }
  if (s_sound_toast_drawn != (s_sound_toast_until_ms != 0)) {
    markRadarRectDirty(grownRect(soundToastRect(), 1));
  }
  // Alert Sound can also change on settings page 3 or the web page.
  if (s_mute_icon_drawn != muteIconShown()) {
    markRadarRectDirty(muteIconRect());
  }
  if (s_airliner_badge_drawn != airlinerBadgeShown()) {
    markRadarRectDirty(airlinerBadgeRect());
  }
}
#endif
void radarDisplayInvalidateRect(int x, int y, int w, int h) {
  if (w <= 0 || h <= 0) {
    return;
  }
  regionAdd(&s_dirty, IntRect{x, y, w, h});
}

size_t radarDisplayInRangeAircraftCount() { return inRangeAircraftCount(); }

size_t radarDisplayVisibleAircraftCount() { return visibleAircraftCount(); }

bool radarDisplayIsInRange(const services::adsb::Aircraft& ac) { return isAircraftInRange(ac); }

bool radarDisplayDrawnPosition(const services::adsb::Aircraft& ac, int* x, int* y) {
  const services::adsb::Aircraft* planes = services::adsb::aircraftList();
  const size_t n = services::adsb::aircraftCount();
  if (!s_views_valid || planes == nullptr || x == nullptr || y == nullptr) {
    return false;
  }
  for (size_t i = 0; i < s_sym_order_count; ++i) {
    const PlaneView& v = s_views[s_sym_order[i]];
    if (v.index >= n) {
      continue;
    }
    const services::adsb::Aircraft& p = planes[v.index];
    const bool same = (ac.hex[0] != '\0' && p.hex[0] != '\0')
                          ? strcmp(ac.hex, p.hex) == 0
                          : (ac.callsign[0] != '\0' ? strcmp(ac.callsign, p.callsign) == 0
                                                    : ac.lat == p.lat && ac.lon == p.lon);
    if (same) {
      *x = v.x;
      *y = v.y;
      return true;
    }
  }
  return false;
}

void radarDisplayInvalidateAircraft() {
  s_dirty.full = true;
  s_content_base_valid = false;
  s_views_valid = false;
}

void radarDisplayInvalidateBasemap() {
  s_basemap_bg_stale = true;
  s_content_base_valid = false;
  Serial.println("[basemap] bg marked stale (will apply when HTTPS idle)");
}

void radarDisplayReleasePressureSprites() {
  s_prev_spoke_count = 0;
  if (s_sweep_buf_ready) {
    s_sweep_buf.deleteSprite();
    s_sweep_buf_ready = false;
  }
  if (s_save_buf != nullptr) {
    heap_caps_free(s_save_buf);
    s_save_buf = nullptr;
    s_save_cap = 0;
  }
  if (s_content_ready) {
    s_content.deleteSprite();
    s_content_ready = false;
    s_content_base_valid = false;
  }
  if (s_bg_ready) {
    s_bg.deleteSprite();
    s_bg_ready = false;
    s_content_base_valid = false;
  }
}

void drawOrientationHints(PlaneGfx& gfx) {
  char facing_buf[16];
  radar::facingLabel(facing_buf, sizeof(facing_buf));
  char line[40];
#if FLIGHTSCNR_HAS_ENCODER
  snprintf(line, sizeof(line), "Facing %s", facing_buf);
  const char* hint = "Tap to save";
#else
  // Touch only (4C): tap the left/right third to turn, the middle to save.
  snprintf(line, sizeof(line), "<  Facing %s  >", facing_buf);
  const char* hint = "Tap middle to save";
#endif

  // Body size matches settings rows; draw into a sprite/offscreen buffer so
  // CO5300 2x2 pixelAlign does not chunk the glyphs.
  displayFontApply(gfx, displayFontBody());
  gfx.setTextDatum(TextDatum::TopCenter);
  gfx.setTextColor(radar::kColorLabel, radar::kColorBackground);
  int line_y = ui::sc(28);
  int hint_y = radar::kSize - (FLIGHTSCNR_HAS_ENCODER ? ui::sc(48) : ui::sc(72));
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
  // 4C: at sc(28) the "<" and ">" of the title sat under the round bezel. Put each
  // line where its whole width fits the glass with ~15 px to spare.
  {
    const int r_safe = radar::kSize / 2 - ui::sc(10);
    const int h = displayFontHeight(gfx, displayFontBody());
    auto fit_dy = [&](const char* s) {
      const int half = gfx.textWidth(s) / 2;
      return half < r_safe ? static_cast<int>(sqrtf(static_cast<float>(r_safe * r_safe -
                                                                        half * half)))
                           : 0;
    };
    line_y = std::max(line_y, radar::kCenterY - fit_dy(line));
    hint_y = std::min(hint_y, radar::kCenterY + fit_dy(hint) - h);
  }
#endif
  gfx.drawString(line, radar::kCenterX, line_y);
  // The touch hint is wider than "Tap to save"; keep it inside the round edge.
  gfx.drawString(hint, radar::kCenterX, hint_y);
  gfx.setTextDatum(TextDatum::TopLeft);
}

void radarDisplayDrawOrientationPreview() {
  initPalette();
  initLabelMetrics();
  s_force_cardinals = true;

  // Rebuild offscreen and push once — avoids the live fillScreen blank between
  // each 5° dial step that direct-to-panel redraw caused.
  if (rebuildBackgroundSprite()) {
    drawOrientationHints(s_bg.gfx());
    s_bg.pushSprite(0, 0);
  } else if (tft.beginOffscreen()) {
    {
      const DrawScope scope(tft);
      drawStaticGrid(tft);
      drawOrientationHints(tft);
    }
    tft.endOffscreen();
  } else {
    const DrawScope scope(tft);
    drawStaticGrid(tft);
    drawOrientationHints(tft);
  }

  s_force_cardinals = false;
}

bool radarDisplayDebugBgReady() { return s_bg_ready; }

bool radarDisplayDebugContentReady() { return s_content_ready; }

bool radarDisplayDebugContentBaseValid() { return s_content_base_valid; }

}  // namespace ui
