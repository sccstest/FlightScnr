// Icon rasterizing is per-pixel float work; the framework default is -Os.
#pragma GCC optimize("O2")

#include "ui/aircraft_icon.h"

#include <Arduino.h>
#include <esp_heap_caps.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <vector>

#include "Arduino_TFT.h"
#include "util/big_static.h"

#include "hardware/pin_config.h"
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
// 720 px panel: 64 px masks so icons drawn at ~52 px are downsampled, not upscaled.
#include "data/aircraft_icons_lookup_hires.h"
#else
#include "data/aircraft_icons_lookup.h"
#endif
#include "hardware/aa_raster.h"
#include "hardware/plane_gfx.h"
#include "hardware/row_clip.h"
#include "services/adsb_client.h"
#include "ui/look_prefs.h"

namespace ui::aircraft_icon {
namespace {

constexpr float kDegToRad = 0.01745329252f;
/** Panel targets cannot blend: edge pixels at least this covered are drawn solid. */
constexpr uint8_t kPanelLitAlpha = 96;

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
// Soft drop shadow under each icon on RAM targets, so planes read as floating above
// the map. Built once per cached mask: the coverage is box-blurred twice (close to a
// Gaussian), moved down-right (light from the upper left) and stored as runs of
// per-pixel alpha. Pixels the icon covers solidly are left out.
#define FS_ICON_SHADOW 1
/** Shadow alpha where the blurred mask is solid, before setShadowStrength(). */
constexpr uint32_t kShadowPeak = 92;
/** Blue-black rather than pure black: reads as shade on the warm map tints. */
constexpr uint16_t kShadowColor = (2 << 11) | (4 << 5) | 6;
#else
#define FS_ICON_SHADOW 0
#endif

void normalizeType(const char* in, char* out, size_t out_len) {
  if (out_len == 0) {
    return;
  }
  size_t o = 0;
  if (in != nullptr) {
    for (size_t i = 0; in[i] != '\0' && o + 1 < out_len; ++i) {
      const unsigned char c = static_cast<unsigned char>(in[i]);
      if (c == ' ' || c == '\t') {
        continue;
      }
      out[o++] = static_cast<char>(toupper(c));
    }
  }
  out[o] = '\0';
}

int typeCmpPgm(const char* needle, const char* pgm_type) {
  char buf[5];
  for (int i = 0; i < 4; ++i) {
    buf[i] = static_cast<char>(pgm_read_byte(&pgm_type[i]));
  }
  buf[4] = '\0';
  for (int i = 3; i >= 0; --i) {
    if (buf[i] == ' ' || buf[i] == '\0') {
      buf[i] = '\0';
    } else {
      break;
    }
  }
  return strcmp(needle, buf);
}

bool lookupExactType(const char* type, uint8_t* out_category) {
  if (type == nullptr || type[0] == '\0' || data::aircraft_icons::kTypeMapCount == 0) {
    return false;
  }
  size_t lo = 0;
  size_t hi = data::aircraft_icons::kTypeMapCount;
  while (lo < hi) {
    const size_t mid = lo + (hi - lo) / 2;
    const data::aircraft_icons::TypeEntry* entry = &data::aircraft_icons::kTypeMap[mid];
    const int cmp = typeCmpPgm(type, entry->type);
    if (cmp == 0) {
      *out_category = pgm_read_byte(&entry->category);
      return true;
    }
    if (cmp < 0) {
      hi = mid;
    } else {
      lo = mid + 1;
    }
  }
  return false;
}

bool lookupPrefixType(const char* type, uint8_t* out_category) {
  if (type == nullptr || type[0] == '\0') {
    return false;
  }
  const size_t n = strlen(type);
  for (size_t len = n; len >= 3; --len) {
    char prefix[5] = {};
    memcpy(prefix, type, len);
    prefix[len] = '\0';
    if (lookupExactType(prefix, out_category)) {
      return true;
    }
  }
  return false;
}

bool isHelicopterType(const char* type) {
  uint8_t cat = 0;
  if (lookupExactType(type, &cat) &&
      (cat == static_cast<uint8_t>(data::aircraft_icons::Category::helicopter) ||
       cat == static_cast<uint8_t>(data::aircraft_icons::Category::military_helicopter))) {
    return true;
  }
  static constexpr const char* kPrefixes[] = {"EC", "AS", "AW", "R4", "R6", "MI",
                                              "KA", "BK", "MD5", "UH", "AH", "CH",
                                              "MH", "OH", "TH", "NH"};
  for (const char* p : kPrefixes) {
    if (strncmp(type, p, strlen(p)) == 0) {
      return true;
    }
  }
  return false;
}

bool isFighterType(const char* type) {
  static constexpr const char* kPrefixes[] = {
      "F14", "F15", "F16", "F18", "F22", "F35", "F100", "F104", "F111", "F117",
      "EUFI", "RFAL", "HAWK", "TORN", "SU27", "SU30", "SU35", "MIG29", "MIG31",
      "JAS39", "M2K", "M346"};
  for (const char* p : kPrefixes) {
    if (strncmp(type, p, strlen(p)) == 0) {
      return true;
    }
  }
  return false;
}

uint8_t categoryFromAdsbEmitter(const char* cat) {
  if (cat == nullptr || cat[0] == '\0') {
    return data::aircraft_icons::kDefaultCategory;
  }
  using C = data::aircraft_icons::Category;
  if (strcmp(cat, "A7") == 0) {
    return static_cast<uint8_t>(C::helicopter);
  }
  if (strcmp(cat, "B6") == 0) {
    return static_cast<uint8_t>(C::drone);
  }
  if (strcmp(cat, "B1") == 0) {
    return static_cast<uint8_t>(C::glider);
  }
  if (strcmp(cat, "B2") == 0) {
    return static_cast<uint8_t>(C::balloon);
  }
  if (strcmp(cat, "A5") == 0) {
    return static_cast<uint8_t>(C::large_jet_2);
  }
  if (strcmp(cat, "A1") == 0 || strcmp(cat, "B4") == 0) {
    return static_cast<uint8_t>(C::small_prop_single);
  }
  if (strcmp(cat, "A2") == 0) {
    return static_cast<uint8_t>(C::small_prop_twin);
  }
  if (strcmp(cat, "A3") == 0 || strcmp(cat, "A4") == 0) {
    return static_cast<uint8_t>(C::medium_jet);
  }
  if (strcmp(cat, "A6") == 0) {
    return static_cast<uint8_t>(C::military_fighter);
  }
  if (strcmp(cat, "C1") == 0 || strcmp(cat, "C2") == 0 ||
      strcmp(cat, "c1") == 0 || strcmp(cat, "c2") == 0) {
    return static_cast<uint8_t>(C::ground_veh);
  }
  return data::aircraft_icons::kDefaultCategory;
}

uint8_t militaryFallback(const char* type) {
  using C = data::aircraft_icons::Category;
  if (isFighterType(type)) {
    return static_cast<uint8_t>(C::military_fighter);
  }
  return static_cast<uint8_t>(C::military_transport);
}

}  // namespace

uint8_t resolveCategory(const services::adsb::Aircraft& aircraft) {
  char type[5] = {};
  normalizeType(aircraft.type, type, sizeof(type));

  // Surface vehicles before the ICAO type map (trucks often have no `t` code).
  if (aircraft.classify() == services::adsb::AircraftCategory::GroundVehicle) {
    return static_cast<uint8_t>(data::aircraft_icons::Category::ground_veh);
  }
  const char c0 = static_cast<char>(toupper(static_cast<unsigned char>(aircraft.category[0])));
  const char c1 = aircraft.category[1];
  if (c0 == 'C' && (c1 == '1' || c1 == '2') &&
      (aircraft.category[2] == '\0' || aircraft.category[2] == ' ')) {
    return static_cast<uint8_t>(data::aircraft_icons::Category::ground_veh);
  }
  if (strcmp(aircraft.alt, "GND") == 0) {
    if (strcmp(type, "GRND") == 0 || strcmp(type, "VEH") == 0 ||
        strcmp(type, "GTRK") == 0 || strcmp(type, "FIRE") == 0 ||
        strcmp(type, "TOW") == 0 || strcmp(type, "RIV") == 0 ||
        strcmp(type, "BUS") == 0 || strcmp(type, "VAN") == 0 ||
        // Many airport trucks omit ICAO type entirely.
        type[0] == '\0') {
      return static_cast<uint8_t>(data::aircraft_icons::Category::ground_veh);
    }
  }

  uint8_t mapped = 0;
  const bool have_map = lookupExactType(type, &mapped) || lookupPrefixType(type, &mapped);
  if (have_map) {
    return mapped;
  }
  if (type[0] != '\0' && isHelicopterType(type)) {
    if (aircraft.isMilitary()) {
      return static_cast<uint8_t>(data::aircraft_icons::Category::military_helicopter);
    }
    return static_cast<uint8_t>(data::aircraft_icons::Category::helicopter);
  }
  if (aircraft.isMilitary()) {
    return militaryFallback(type);
  }
  return categoryFromAdsbEmitter(aircraft.category);
}

bool hasIcon(uint8_t category) {
  return category < data::aircraft_icons::kCategoryCount;
}

namespace {

// ---- Rotated-mask cache ----------------------------------------------------------
// Rotating a 64 px mask costs ~55x55 float samples per icon, and a radar rebuild draws
// 30-50 of them. The lit pixels depend only on (category, size, heading), so they are
// built once as horizontal runs and reused until evicted (LRU).

/** One horizontal run relative to the icon center: a solid run (a == 255) or a single
 *  edge pixel blended at coverage a, so outlines stay smooth when rotated. */
struct Span {
  int8_t dy;
  int8_t x0;
  uint8_t len;
  uint8_t a;
};

struct MaskEntry {
  bool used = false;
  uint8_t category = 0;
  uint8_t side = 0;
  uint8_t heading_step = 0;  // heading / kHeadingStepDeg
  uint32_t stamp = 0;
  Span* spans = nullptr;  // PSRAM
  uint16_t count = 0;
  uint16_t capacity = 0;
  /** Every pixel draw() touches for the spans, [x0, x1) x [y0, y1) from the center. */
  int8_t ext_x0 = 0;
  int8_t ext_y0 = 0;
  int8_t ext_x1 = 0;
  int8_t ext_y1 = 0;
#if FS_ICON_SHADOW
  /** Shadow runs, then one alpha byte per run pixel (PSRAM, one allocation). */
  uint8_t* shadow = nullptr;
  uint16_t shadow_runs = 0;
  uint32_t shadow_bytes = 0;
  uint32_t shadow_capacity = 0;
  /** Same for the shadow runs before a band's offset moves them (when shadow_runs). */
  int8_t sh_x0 = 0;
  int8_t sh_y0 = 0;
  int8_t sh_x1 = 0;
  int8_t sh_y1 = 0;
#endif
};

/** Headings are rounded to this many degrees: at most 1 degree off, which moves an
 *  icon tip by under half a pixel, and lets a plane hold its cached mask in turns. */
constexpr int kHeadingStepDeg = 2;
constexpr int kHeadingSteps = 360 / kHeadingStepDeg;
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
// Gliding planes ease their heading through many 2-degree steps, and each smoothed
// icon with its shadow costs ~3 ms to build on the P4: with 64 entries a busy sky
// evicted and rebuilt ~7 icons a second. 256 entries is ~1 MB of PSRAM at most.
constexpr size_t kMaskCacheSize = 256;
#else
constexpr size_t kMaskCacheSize = 64;
#endif
// ~1.5 KB of entries plus ~0.5 KB of runs each: all in PSRAM on the 4C.
using MaskArray = MaskEntry[kMaskCacheSize];
FS_BIG_STATIC(MaskArray, s_masks)
#define s_masks FS_BIG_STATIC_REF(s_masks)
uint32_t s_mask_clock = 0;

/** Scratch for one build, grown on demand. Allocated explicitly in PSRAM: a 3 KB
 *  malloc is below the SPIRAM threshold and would take scarce internal RAM. */
struct SpanBuf {
  Span* data = nullptr;
  size_t count = 0;
  size_t cap = 0;
  bool failed = false;  ///< a push found no memory: the build is incomplete

  void clear() {
    count = 0;
    failed = false;
  }
  void push(const Span& s) {
    if (count == cap && !grow()) {
      failed = true;
      return;
    }
    data[count++] = s;
  }
  bool grow() {
    const size_t want = cap == 0 ? 1024 : cap * 2;
    void* mem = heap_caps_realloc(data, want * sizeof(Span), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (mem == nullptr) {
      mem = heap_caps_realloc(data, want * sizeof(Span), MALLOC_CAP_8BIT);
    }
    if (mem == nullptr) {
      return false;
    }
    data = static_cast<Span*>(mem);
    cap = want;
    return true;
  }
};
SpanBuf s_build;

struct SpanView {
  const Span* data;
  size_t count;
  const Span* begin() const { return data; }
  const Span* end() const { return data + count; }
};

#if FS_ICON_SHADOW
/** One shadow run relative to the icon center; its alpha bytes follow all runs. */
struct ShadowRun {
  int8_t dy;
  int8_t x0;
  uint8_t len;
  uint8_t pad;
};

/** Box radius of the shadow blur; applied twice, so the shadow spreads 2 * blur. Scales
 *  with the icon: 2 px at the 52 px radar icon. */
int shadowBlur(int base_side_px) { return std::max(1, (base_side_px + 12) / 25); }

struct ShadowOffset {
  int x;
  int y;
};

/** How each ShadowBand draws the one cached shadow: where it sits (offset down-right,
 *  in thousandths of the base side; light from the upper left) and its opacity curve
 *  (peak in percent of kShadowPeak; stored blur alpha lo..hi mapped onto 0..peak, so a
 *  narrow window makes the blurred edge crisper). Default and Mid are the fixed
 *  shadow: offset from shadowOffset()'s rounding, linear curve. Same order as
 *  ShadowBand. */
struct BandLook {
  int16_t off_pm;  ///< < 0: the Default offset; 0: none
  uint8_t peak_pct;
  uint8_t lo;
  uint8_t hi;
};
constexpr BandLook kBandLook[] = {
    {-1, 100, 0, 255},   // Default
    {0, 120, 72, 200},   // Ground: contact shadow, crisp
    {30, 145, 64, 200},  // Low: close, darker, tighter
    {-1, 100, 0, 255},   // Mid
    {100, 70, 0, 255},   // High: further, lighter
    {150, 50, 0, 255},   // Cruise: furthest, faint
};
static_assert(sizeof(kBandLook) / sizeof(kBandLook[0]) == static_cast<size_t>(ShadowBand::Count),
              "one look per shadow band");
constexpr int kBandCount = static_cast<int>(ShadowBand::Count);

const BandLook& bandLook(ShadowBand band) {
  const int i = static_cast<int>(band);
  return kBandLook[i >= 0 && i < kBandCount ? i : 0];
}

/** Where the shadow sits under the icon center in this band. The Default offset is
 *  ~3 px down, 2 px right at the 52 px radar icon. */
ShadowOffset shadowOffset(int base_side_px, ShadowBand band) {
  const int pm = bandLook(band).off_pm;
  int off = 0;
  if (pm < 0) {
    off = std::max(1, (base_side_px * 6 + 50) / 100);
  } else if (pm > 0) {
    off = std::max(1, (base_side_px * pm + 500) / 1000);
  } else {
    return ShadowOffset{0, 0};
  }
  return ShadowOffset{std::max(1, off * 2 / 3), off};
}

/** Largest offset any band uses, per axis. */
ShadowOffset maxShadowOffset(int base_side_px) {
  ShadowOffset m{0, 0};
  for (int b = 0; b < kBandCount; ++b) {
    const ShadowOffset o = shadowOffset(base_side_px, static_cast<ShadowBand>(b));
    m.x = std::max(m.x, o.x);
    m.y = std::max(m.y, o.y);
  }
  return m;
}

int shadowExtraReach(int base_side_px) {
  const ShadowOffset m = maxShadowOffset(base_side_px);
  return std::max(m.x, m.y) + 2 * shadowBlur(base_side_px);
}

/** Grow-only PSRAM scratch. No internal-RAM fallback: the shadow is optional, and
 *  internal (DMA-capable) RAM is scarce on the 4C. */
struct ByteBuf {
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
ByteBuf s_cov;     ///< icon coverage, (2R+1)^2
ByteBuf s_blur;    ///< shadow grid, two planes of (2R+1+4*blur)^2
ByteBuf s_shadow;  ///< runs + alphas being built
uint8_t s_shadow_strength = 255;
/** Shadow alpha as drawn for each stored alpha, per band, for the peak it was filled
 *  for (no divide per pixel). Default / Mid: (a * peak + 127) / 255. */
uint8_t s_shadow_lut[kBandCount][256];
uint32_t s_shadow_lut_peak[kBandCount] = {UINT32_MAX, UINT32_MAX, UINT32_MAX,
                                          UINT32_MAX, UINT32_MAX, UINT32_MAX};

const uint8_t* shadowLut(ShadowBand band, uint32_t peak) {
  const int b = static_cast<int>(band) < kBandCount ? static_cast<int>(band) : 0;
  if (peak != s_shadow_lut_peak[b]) {
    const BandLook& look = kBandLook[b];
    uint8_t* lut = s_shadow_lut[b];
    for (uint32_t a = 0; a < 256; ++a) {
      if (look.lo == 0 && look.hi == 255) {
        lut[a] = static_cast<uint8_t>((a * peak + 127u) / 255u);
        continue;
      }
      // Window lo..hi, smoothstepped so the crisper edge has no kink.
      float t = (static_cast<float>(a) - look.lo) / static_cast<float>(look.hi - look.lo);
      t = t <= 0.0f ? 0.0f : (t >= 1.0f ? 1.0f : t);
      t = t * t * (3.0f - 2.0f * t);
      lut[a] = static_cast<uint8_t>(t * static_cast<float>(peak) + 0.5f);
    }
    s_shadow_lut_peak[b] = peak;
  }
  return s_shadow_lut[b];
}

/** Shadow runs for the coverage in s_cov (radius R) into s_shadow, relative to the icon
 *  center with no offset: draw() moves them by the band's offset. Returns the run
 *  count and sets *bytes, or -1 when out of memory / offsets overflow int8. */
int buildShadow(int radius, int base_side, uint32_t* bytes) {
  const int blur = shadowBlur(base_side);
  const int spread = 2 * blur;
  const int n = 2 * radius + 1;
  const int m = n + 2 * spread;  // grid side: coverage plus room to spread
  const ShadowOffset max_off = maxShadowOffset(base_side);
  const int reach = radius + spread + std::max(max_off.x, max_off.y);
  if (reach > 127) {
    return -1;
  }
  // Every band's offset: a shadow pixel is left out only where the icon covers it
  // solidly in all of them (the icon then paints over it whichever band draws).
  ShadowOffset offs[kBandCount];
  for (int b = 0; b < kBandCount; ++b) {
    offs[b] = shadowOffset(base_side, static_cast<ShadowBand>(b));
  }
  const size_t plane = static_cast<size_t>(m) * static_cast<size_t>(m);
  if (!s_blur.reserve(plane * 2)) {
    return -1;
  }
  uint8_t* a = s_blur.data;
  uint8_t* b = s_blur.data + plane;
  memset(a, 0, plane);
  for (int y = 0; y < n; ++y) {
    memcpy(a + static_cast<size_t>(y + spread) * m + spread, s_cov.data + static_cast<size_t>(y) * n,
           static_cast<size_t>(n));
  }
  hardware::aa::boxBlur8(a, b, m, m, blur, true);
  hardware::aa::boxBlur8(b, a, m, m, blur, false);
  hardware::aa::boxBlur8(a, b, m, m, blur, true);
  hardware::aa::boxBlur8(b, a, m, m, blur, false);

  // Two passes: count, then write runs and alphas into one block.
  constexpr uint8_t kMin = 14;  // below this the drawn alpha rounds to nothing
  auto icon_solid = [&](int sx, int sy) {
    // Icon coverage at screen offset (sx, sy) from the center.
    if (sx < -radius || sx > radius || sy < -radius || sy > radius) {
      return false;
    }
    return s_cov.data[static_cast<size_t>(sy + radius) * n + (sx + radius)] == 255;
  };
  auto hidden_in_every_band = [&](int sx, int sy) {
    for (const ShadowOffset& o : offs) {
      if (!icon_solid(sx + o.x, sy + o.y)) {
        return false;
      }
    }
    return true;
  };
  int runs = 0;
  size_t pixels = 0;
  for (int pass = 0; pass < 2; ++pass) {
    ShadowRun* out_runs = nullptr;
    uint8_t* out_alpha = nullptr;
    if (pass == 1) {
      const size_t total = static_cast<size_t>(runs) * sizeof(ShadowRun) + pixels;
      if (runs > 0xFFFF || !s_shadow.reserve(total == 0 ? 1 : total)) {
        return -1;
      }
      out_runs = reinterpret_cast<ShadowRun*>(s_shadow.data);
      out_alpha = s_shadow.data + static_cast<size_t>(runs) * sizeof(ShadowRun);
      *bytes = static_cast<uint32_t>(total);
      runs = 0;
    }
    for (int gy = 0; gy < m; ++gy) {
      const int sy = gy - radius - spread;
      int run_start = 0;
      int run_len = 0;
      for (int gx = 0; gx <= m; ++gx) {
        const int sx = gx - radius - spread;
        const uint8_t v = gx < m ? a[static_cast<size_t>(gy) * m + gx] : 0;
        const bool keep = v >= kMin && !hidden_in_every_band(sx, sy);
        if (keep && (run_len == 0 || run_len == 255)) {
          if (run_len == 255) {
            if (pass == 1) {
              out_runs[runs] = ShadowRun{static_cast<int8_t>(sy), static_cast<int8_t>(run_start),
                                         255, 0};
            }
            ++runs;
          }
          run_start = sx;
          run_len = 0;
        }
        if (keep) {
          if (pass == 1) {
            *out_alpha++ = v;
          } else {
            ++pixels;
          }
          ++run_len;
        } else if (run_len > 0) {
          if (pass == 1) {
            out_runs[runs] = ShadowRun{static_cast<int8_t>(sy), static_cast<int8_t>(run_start),
                                       static_cast<uint8_t>(run_len), 0};
          }
          ++runs;
          run_len = 0;
        }
      }
    }
  }
  return runs;
}
#endif  // FS_ICON_SHADOW

/** Drawn side for one icon: the base side times the icon's own scale. */
int drawSide(int base_side_px, uint16_t scale_x100) {
  return std::max(8, static_cast<int>((base_side_px * static_cast<int>(scale_x100) + 50) / 100));
}

/** Runs are sampled out to this offset from the center on both axes. */
int sampleRadius(int side) { return (side + 1) / 2 + 1; }

/** Source alpha at a fractional source position, bilinear; 0 outside the mask. */
float sampleAlpha(const uint8_t* alpha, float fx, float fy) {
  const int n = data::aircraft_icons::kIconSide;
  const int ix = static_cast<int>(floorf(fx));
  const int iy = static_cast<int>(floorf(fy));
  const float tx = fx - static_cast<float>(ix);
  const float ty = fy - static_cast<float>(iy);
  auto at = [&](int x, int y) -> float {
    if (x < 0 || y < 0 || x >= n || y >= n) {
      return 0.0f;
    }
    return static_cast<float>(
        pgm_read_byte(&alpha[static_cast<size_t>(y) * static_cast<size_t>(n) +
                             static_cast<size_t>(x)]));
  };
  const float top = at(ix, iy) + (at(ix + 1, iy) - at(ix, iy)) * tx;
  const float bot = at(ix, iy + 1) + (at(ix + 1, iy + 1) - at(ix, iy + 1)) * tx;
  return top + (bot - top) * ty;
}

/** Source alpha mapped to drawn coverage. The ramp starts low and saturates early so
 *  icons keep the weight the old hard threshold gave them (thin rotor blades and
 *  wingtips stay visible), with a soft edge instead of a stair-step. */
constexpr float kCoverLo = 10.0f;
constexpr float kCoverHi = 150.0f;

/** Build the runs for one (category, side, heading). Each screen pixel averages four
 *  bilinear samples of the 64 px mask (a 2x2 supersample), rotated into place. */
void buildSpans(const uint8_t* alpha, int side, float heading_deg, SpanBuf* out,
                uint8_t* cov) {
  out->clear();
  const float src_side = static_cast<float>(data::aircraft_icons::kIconSide);
  const float src_half = (src_side - 1.0f) * 0.5f;
  const float scale = static_cast<float>(side) / src_side;
  const float inv_scale = 1.0f / scale;

  const float rad = heading_deg * kDegToRad;
  const float sin_h = sinf(rad);
  const float cos_h = cosf(rad);
  const int radius = sampleRadius(side);
  static constexpr float kSub[2] = {-0.25f, 0.25f};
  const int n = data::aircraft_icons::kIconSide;
  // How far (in source pixels) a sub-sample lands from the pixel center, any rotation.
  const float sample_reach = 0.25f * 1.41422f * inv_scale;

  for (int dy = -radius; dy <= radius; ++dy) {
    int run_start = 0;
    bool in_run = false;
    for (int dx = -radius; dx <= radius + 1; ++dx) {
      uint8_t a = 0;
      if (dx <= radius) {
        // Every source cell the four samples can read: all empty or all past the ramp
        // settles the pixel exactly, so the 4-sample average runs on edge pixels only.
        const float clx = static_cast<float>(dx) * cos_h + static_cast<float>(dy) * sin_h;
        const float cly = -static_cast<float>(dx) * sin_h + static_cast<float>(dy) * cos_h;
        const float cfx = clx * inv_scale + src_half;
        const float cfy = cly * inv_scale + src_half;
        const int ix0 = static_cast<int>(floorf(cfx - sample_reach));
        const int ix1 = static_cast<int>(floorf(cfx + sample_reach)) + 1;
        const int iy0 = static_cast<int>(floorf(cfy - sample_reach));
        const int iy1 = static_cast<int>(floorf(cfy + sample_reach)) + 1;
        uint8_t lo = 255;
        uint8_t hi = 0;
        for (int iy = iy0; iy <= iy1; ++iy) {
          for (int ix = ix0; ix <= ix1; ++ix) {
            uint8_t v = 0;
            if (ix >= 0 && iy >= 0 && ix < n && iy < n) {
              v = pgm_read_byte(&alpha[static_cast<size_t>(iy) * static_cast<size_t>(n) +
                                       static_cast<size_t>(ix)]);
            }
            lo = std::min(lo, v);
            hi = std::max(hi, v);
          }
        }
        if (static_cast<float>(lo) >= kCoverHi) {
          a = 255;
        } else if (static_cast<float>(hi) > kCoverLo) {
          float sum = 0.0f;
          for (float sy : kSub) {
            for (float sx : kSub) {
              const float px = static_cast<float>(dx) + sx;
              const float py = static_cast<float>(dy) + sy;
              // Inverse of mapLocal (screen offset -> icon-local).
              const float lx = px * cos_h + py * sin_h;
              const float ly = -px * sin_h + py * cos_h;
              sum += sampleAlpha(alpha, lx * inv_scale + src_half, ly * inv_scale + src_half);
            }
          }
          const float c = (sum * 0.25f - kCoverLo) / (kCoverHi - kCoverLo);
          a = c <= 0.0f ? 0 : (c >= 1.0f ? 255 : static_cast<uint8_t>(c * 255.0f + 0.5f));
        }
        if (cov != nullptr) {
          cov[static_cast<size_t>(dy + radius) * static_cast<size_t>(2 * radius + 1) +
              static_cast<size_t>(dx + radius)] = a;
        }
      }
      const bool solid = a == 255;
      if (solid && !in_run) {
        run_start = dx;
        in_run = true;
      } else if (!solid && in_run) {
        out->push(Span{static_cast<int8_t>(dy), static_cast<int8_t>(run_start),
                       static_cast<uint8_t>(dx - run_start), 255});
        in_run = false;
      }
      if (!solid && a >= 8) {
        out->push(Span{static_cast<int8_t>(dy), static_cast<int8_t>(dx), 1, a});
      }
    }
  }
}

struct ShadowView {
  const uint8_t* data = nullptr;  ///< runs, then alphas
  size_t runs = 0;
};

/** What one cache entry covers: the icon spans, and the shadow runs before a band's
 *  offset moves them (has_shadow false when the entry has none). */
struct EntryExtents {
  Extent icon{};
  Extent shadow{};
  bool has_shadow = false;
};

EntryExtents entryExtents(const MaskEntry& e) {
  EntryExtents x;
  x.icon = Extent{e.ext_x0, e.ext_y0, e.ext_x1, e.ext_y1};
#if FS_ICON_SHADOW
  x.has_shadow = e.shadow_runs > 0;
  x.shadow = Extent{e.sh_x0, e.sh_y0, e.sh_x1, e.sh_y1};
#endif
  return x;
}

/** Box [x0, x1) x [y0, y1) around runs given as (x0, dy, len), grown into *e. */
struct BoxGrow {
  Extent* e;
  bool any;
  void add(int x0, int y, int len) {
    if (len <= 0) {
      return;
    }
    if (!any) {
      *e = Extent{static_cast<int16_t>(x0), static_cast<int16_t>(y),
                  static_cast<int16_t>(x0 + len), static_cast<int16_t>(y + 1)};
      any = true;
      return;
    }
    e->x0 = static_cast<int16_t>(std::min<int>(e->x0, x0));
    e->x1 = static_cast<int16_t>(std::max<int>(e->x1, x0 + len));
    e->y0 = static_cast<int16_t>(std::min<int>(e->y0, y));
    e->y1 = static_cast<int16_t>(std::max<int>(e->y1, y + 1));
  }
};

/** Cached runs for this icon (and its shadow on the 4C), building (and evicting the
 *  least recently used) on a miss. False when the size is outside what a Span can
 *  hold or memory ran out. */

bool masksFor(uint8_t category, const uint8_t* alpha, int side, int base_side,
              int heading_step, SpanView* view, ShadowView* shadow, bool* built,
              EntryExtents* ext = nullptr) {
  *built = false;
  // Span offsets are int8: radius = (side + 1) / 2 + 1 must stay below 127.
  if (side > 240) {
    return false;
  }
  ++s_mask_clock;
  MaskEntry* victim = &s_masks[0];
  for (MaskEntry& e : s_masks) {
    if (e.used && e.category == category && e.side == side &&
        e.heading_step == heading_step) {
      e.stamp = s_mask_clock;
      *view = SpanView{e.spans, e.count};
#if FS_ICON_SHADOW
      *shadow = ShadowView{e.shadow, e.shadow_runs};
#endif
      if (ext != nullptr) {
        *ext = entryExtents(e);
      }
      return true;
    }
    if (!e.used) {
      if (victim->used) {
        victim = &e;
      }
    } else if (victim->used && e.stamp < victim->stamp) {
      victim = &e;
    }
  }
#if FS_ICON_SHADOW
  const int radius = sampleRadius(side);
  const size_t cov_bytes = static_cast<size_t>(2 * radius + 1) * static_cast<size_t>(2 * radius + 1);
  uint8_t* cov = s_cov.reserve(cov_bytes) ? s_cov.data : nullptr;
#else
  (void)base_side;
  (void)shadow;
  uint8_t* const cov = nullptr;
#endif
  buildSpans(alpha, side, static_cast<float>(heading_step * kHeadingStepDeg), &s_build, cov);
  const size_t n = s_build.count;
  if (s_build.failed || n > 0xFFFF) {
    return false;
  }
  // What draw() will touch: the spans, then (4C) the shadow runs.
  Extent icon_box{};
  BoxGrow icon_grow{&icon_box, false};
  for (size_t i = 0; i < n; ++i) {
    icon_grow.add(s_build.data[i].x0, s_build.data[i].dy, s_build.data[i].len);
  }
#if FS_ICON_SHADOW
  // A shadow that cannot be built (no memory) is left out; the icon still draws.
  uint32_t shadow_bytes = 0;
  const int shadow_runs = cov != nullptr ? buildShadow(radius, base_side, &shadow_bytes) : -1;
  victim->shadow_runs = 0;
  if (shadow_runs > 0) {
    if (shadow_bytes > victim->shadow_capacity) {
      heap_caps_free(victim->shadow);
      victim->shadow_capacity = 0;
      victim->shadow = static_cast<uint8_t*>(
          heap_caps_malloc(shadow_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
      if (victim->shadow != nullptr) {
        victim->shadow_capacity = shadow_bytes;
      }
    }
    if (victim->shadow != nullptr && shadow_bytes <= victim->shadow_capacity) {
      memcpy(victim->shadow, s_shadow.data, shadow_bytes);
      victim->shadow_runs = static_cast<uint16_t>(shadow_runs);
      victim->shadow_bytes = shadow_bytes;
      const ShadowRun* runs = reinterpret_cast<const ShadowRun*>(victim->shadow);
      Extent sh{};
      BoxGrow sh_grow{&sh, false};
      for (int i = 0; i < shadow_runs; ++i) {
        sh_grow.add(runs[i].x0, runs[i].dy, runs[i].len);
      }
      // Offsets fit int8: buildShadow() checked the reach with the largest offset.
      victim->sh_x0 = static_cast<int8_t>(sh.x0);
      victim->sh_y0 = static_cast<int8_t>(sh.y0);
      victim->sh_x1 = static_cast<int8_t>(std::min<int>(sh.x1, 127));
      victim->sh_y1 = static_cast<int8_t>(std::min<int>(sh.y1, 127));
    }
  }
#endif
  if (n > victim->capacity) {
    heap_caps_free(victim->spans);
    victim->spans = nullptr;
    victim->capacity = 0;
    victim->used = false;
    const size_t bytes = n * sizeof(Span);
    void* mem = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (mem == nullptr) {
      mem = heap_caps_malloc(bytes, MALLOC_CAP_8BIT);
    }
    if (mem == nullptr) {
      return false;
    }
    victim->spans = static_cast<Span*>(mem);
    victim->capacity = static_cast<uint16_t>(n);
  }
  if (n > 0) {
    memcpy(victim->spans, s_build.data, n * sizeof(Span));
  }
  victim->count = static_cast<uint16_t>(n);
  victim->used = true;
  victim->category = category;
  victim->side = static_cast<uint8_t>(side);
  victim->heading_step = static_cast<uint8_t>(heading_step);
  victim->stamp = s_mask_clock;
  // Offsets fit int8 like the spans' (radius < 127).
  victim->ext_x0 = static_cast<int8_t>(icon_box.x0);
  victim->ext_y0 = static_cast<int8_t>(icon_box.y0);
  victim->ext_x1 = static_cast<int8_t>(std::min<int>(icon_box.x1, 127));
  victim->ext_y1 = static_cast<int8_t>(std::min<int>(icon_box.y1, 127));
  if (ext != nullptr) {
    *ext = entryExtents(*victim);
  }
  *built = true;
  *view = SpanView{victim->spans, victim->count};
#if FS_ICON_SHADOW
  *shadow = ShadowView{victim->shadow, victim->shadow_runs};
#endif
  return true;
}

/** The cached mask's heading step for a heading. */
int headingStep(float heading_deg) {
  const float heading = std::isfinite(heading_deg) ? heading_deg : 0.0f;
  int step =
      static_cast<int>(lroundf(heading / static_cast<float>(kHeadingStepDeg))) % kHeadingSteps;
  if (step < 0) {
    step += kHeadingSteps;
  }
  return step;
}

#if FS_ICON_SHADOW
/** Altitude in feet from the tag string ("6500 ft"); -1 when unknown. */
int altitudeFt(const char* alt, bool* ground) {
  *ground = false;
  if (alt == nullptr || alt[0] == '\0') {
    return -1;
  }
  if (alt[0] == 'G' || alt[0] == 'g') {
    *ground = true;  // "GND": on the ground, or a surface vehicle
    return 0;
  }
  if (alt[0] != '-' && (alt[0] < '0' || alt[0] > '9')) {
    return -1;
  }
  return atoi(alt);
}
#endif

}  // namespace

ShadowBand shadowBand(const services::adsb::Aircraft& aircraft) {
#if FS_ICON_SHADOW
  if (!ui::look::enabled(ui::look::Feature::AltitudeShadows) ||
      !ui::look::enabled(ui::look::Feature::PlaneShadows)) {
    return ShadowBand::Default;
  }
  bool ground = false;
  const int ft = altitudeFt(aircraft.alt, &ground);
  if (ground) {
    return ShadowBand::Ground;
  }
  if (ft < 0) {
    return ShadowBand::Default;
  }
  if (ft < kShadowLowFt) {
    return ShadowBand::Low;
  }
  if (ft < kShadowHighFt) {
    return ShadowBand::Mid;
  }
  return ft < kShadowCruiseFt ? ShadowBand::High : ShadowBand::Cruise;
#else
  (void)aircraft;
  return ShadowBand::Default;
#endif
}

bool extent(uint8_t category, int base_side_px, float heading_deg, Extent* out,
            ShadowBand band) {
  if (!hasIcon(category) || base_side_px < 8 || out == nullptr) {
    return false;
  }
  const data::aircraft_icons::IconBlob* blob = &data::aircraft_icons::kIcons[category];
  const uint8_t* alpha = reinterpret_cast<const uint8_t*>(pgm_read_ptr(&blob->alpha));
  const int side = drawSide(base_side_px, pgm_read_word(&blob->scale_x100));
  bool built = false;
  SpanView view{nullptr, 0};
  ShadowView shadow;
  EntryExtents ext;
  const uint32_t t0 = micros();
  if (!masksFor(category, alpha, side, base_side_px, headingStep(heading_deg), &view, &shadow,
                &built, &ext)) {
    return false;
  }
  if (built) {
    gfx_perf::add(gfx_perf::Kind::IconMiss, micros() - t0);
  }
  *out = ext.icon;
#if FS_ICON_SHADOW
  if (ext.has_shadow) {
    const ShadowOffset o = shadowOffset(base_side_px, band);
    const Extent s{static_cast<int16_t>(ext.shadow.x0 + o.x),
                   static_cast<int16_t>(ext.shadow.y0 + o.y),
                   static_cast<int16_t>(ext.shadow.x1 + o.x),
                   static_cast<int16_t>(ext.shadow.y1 + o.y)};
    if (out->x1 <= out->x0 || out->y1 <= out->y0) {
      *out = s;
    } else {
      out->x0 = std::min(out->x0, s.x0);
      out->y0 = std::min(out->y0, s.y0);
      out->x1 = std::max(out->x1, s.x1);
      out->y1 = std::max(out->y1, s.y1);
    }
  }
#else
  (void)band;
#endif
  return true;
}

bool draw(PlaneGfx& gfx, int cx, int cy, float heading_deg, uint16_t color,
          uint8_t category, int base_side_px, const hardware::RowClip* clip, ShadowBand band) {
  if (!hasIcon(category) || base_side_px < 8 ||
      (clip != nullptr && gfx.framebuffer() == nullptr)) {
    return false;
  }
  const uint32_t t0 = micros();

  const data::aircraft_icons::IconBlob* blob = &data::aircraft_icons::kIcons[category];
  const uint8_t* alpha =
      reinterpret_cast<const uint8_t*>(pgm_read_ptr(&blob->alpha));
  const int side = drawSide(base_side_px, pgm_read_word(&blob->scale_x100));
  const int heading_step = headingStep(heading_deg);

  bool built = false;
  SpanView view{nullptr, 0};
  ShadowView shadow;
  if (!masksFor(category, alpha, side, base_side_px, heading_step, &view, &shadow, &built)) {
    return false;  // absurd size or out of memory: caller draws the vector fallback
  }
  const uint32_t t_built = micros();

  uint16_t* fb = gfx.framebuffer();
  if (fb != nullptr) {
    // Sprite / offscreen canvas: write the runs straight into its pixels.
    const int fb_w = gfx.framebufferWidth();
    const int fb_h = gfx.framebufferHeight();
#if FS_ICON_SHADOW
    // Shadow first, under the icon. Darkens what is already there (map, earlier planes).
    // The cached masks keep their shadow runs either way, so the switches (ui/look_prefs)
    // take effect on the next frame without rebuilding the cache: the band only moves
    // the runs and picks their opacity curve.
    const uint32_t base_peak = ui::look::enabled(ui::look::Feature::PlaneShadows)
                                   ? kShadowPeak * s_shadow_strength / 255u
                                   : 0u;
    const uint32_t peak = std::min<uint32_t>(255u, base_peak * bandLook(band).peak_pct / 100u);
    if (shadow.runs > 0 && peak > 0) {
      const uint8_t* lut = shadowLut(band, peak);
      const ShadowOffset off = shadowOffset(base_side_px, band);
      const int scx = cx + off.x;
      const int scy = cy + off.y;
      hardware::ClipCursor cursor(clip);
      const ShadowRun* runs = reinterpret_cast<const ShadowRun*>(shadow.data);
      const uint8_t* a = shadow.data + shadow.runs * sizeof(ShadowRun);
      // The icon's solid runs paint over the shadow, so the shadow skips them: the
      // cache only leaves out what the icon covers in every band, the rest is left out
      // here for this band's offset. Shadow runs and icon spans both come row by row
      // (spans in x order within a row), so one pointer walks the icon alongside.
      size_t si = 0;
      for (size_t i = 0; i < shadow.runs; ++i) {
        const ShadowRun& r = runs[i];
        const uint8_t* ra = a;
        a += r.len;
        const int y = scy + r.dy;
        if (y < 0 || y >= fb_h) {
          continue;
        }
        const int x_first = scx + r.x0;
        const int x_end = std::min(fb_w, x_first + r.len);
        uint16_t* row = fb + static_cast<size_t>(y) * static_cast<size_t>(fb_w);
        auto blend = [&](int x0, int x1) {
          cursor.run(y, std::max(0, x0), std::min(x_end, x1), [&](int b0, int b1) {
            for (int x = b0; x < b1; ++x) {
              row[x] = hardware::aa::blend565(kShadowColor, row[x], lut[ra[x - x_first]]);
            }
          });
        };
        const int icon_dy = y - cy;
        while (si < view.count && view.data[si].dy < icon_dy) {
          ++si;
        }
        int from = x_first;
        for (size_t k = si; k < view.count && view.data[k].dy == icon_dy && from < x_end; ++k) {
          const Span& s = view.data[k];
          if (s.a != 255) {
            continue;
          }
          const int s0 = cx + s.x0;
          const int s1 = s0 + s.len;
          if (s1 <= from) {
            continue;
          }
          if (s0 >= x_end) {
            break;
          }
          if (s0 > from) {
            blend(from, s0);
          }
          from = s1;
        }
        if (from < x_end) {
          blend(from, x_end);
        }
      }
    }
#else
    (void)band;
#endif
    hardware::ClipCursor cursor(clip);
    for (const Span& s : view) {
      const int y = cy + s.dy;
      if (y < 0 || y >= fb_h) {
        continue;
      }
      const int x_first = cx + s.x0;
      uint16_t* row = fb + static_cast<size_t>(y) * static_cast<size_t>(fb_w);
      cursor.run(y, std::max(0, x_first), std::min(fb_w, x_first + s.len), [&](int x0, int x1) {
        if (s.a == 255) {
          std::fill_n(row + x0, static_cast<size_t>(x1 - x0), color);
        } else {
          row[x0] = hardware::aa::blend565(color, row[x0], s.a);
        }
      });
    }
  } else if (Arduino_TFT::pixelAlign2()) {
    // Panels that snap writes to a 2x2 grid (CO5300): keep the old pixel-by-pixel
    // writes so the snapping comes out exactly as before.
    for (const Span& s : view) {
      if (s.a < kPanelLitAlpha) {
        continue;
      }
      for (int i = 0; i < s.len; ++i) {
        gfx.fillRect(static_cast<int16_t>(cx + s.x0 + i), static_cast<int16_t>(cy + s.dy), 1,
                     1, color);
      }
    }
  } else {
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
    gfx.startWrite();  // P4 framebuffer bus: one cache write-back for the whole icon
#endif
    for (const Span& s : view) {
      if (s.a < kPanelLitAlpha) {
        continue;
      }
      gfx.fillRect(static_cast<int16_t>(cx + s.x0), static_cast<int16_t>(cy + s.dy),
                   static_cast<int16_t>(s.len), 1, color);
    }
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
    gfx.endWrite();
#endif
  }

  const uint32_t t1 = micros();
  gfx_perf::add(gfx_perf::Kind::Icon, t1 - t0);
  if (built) {
    gfx_perf::add(gfx_perf::Kind::IconMiss, t_built - t0);
  }
  return true;
}

int maxReachPx(int base_side_px) {
  uint16_t max_scale = 100;
  for (size_t i = 0; i < data::aircraft_icons::kCategoryCount; ++i) {
    max_scale = std::max<uint16_t>(max_scale,
                                   pgm_read_word(&data::aircraft_icons::kIcons[i].scale_x100));
  }
  int reach = sampleRadius(drawSide(base_side_px, max_scale));
#if FS_ICON_SHADOW
  reach += shadowExtraReach(base_side_px);
#endif
  return reach;
}

void setShadowStrength(uint8_t strength) {
#if FS_ICON_SHADOW
  s_shadow_strength = strength;
#else
  (void)strength;
#endif
}

bool isHelicopterIcon(uint8_t category) {
  using data::aircraft_icons::Category;
  return category == static_cast<uint8_t>(Category::helicopter) ||
         category == static_cast<uint8_t>(Category::military_helicopter);
}

bool isGeneralAviationIcon(uint8_t category) {
  using data::aircraft_icons::Category;
  return category == static_cast<uint8_t>(Category::small_prop_single) ||
         category == static_cast<uint8_t>(Category::small_prop_twin) ||
         category == static_cast<uint8_t>(Category::business_jet) ||
         category == static_cast<uint8_t>(Category::glider) ||
         category == static_cast<uint8_t>(Category::balloon);
}

}  // namespace ui::aircraft_icon
