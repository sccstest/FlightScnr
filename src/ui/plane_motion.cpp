#include "ui/plane_motion.h"

#include <cmath>
#include <cstring>

#include "util/big_static.h"

namespace ui::plane_motion {
namespace {

/** Knots to km per millisecond. */
constexpr float kKnotsToKmPerMs = 1.852f / 3600000.0f;
constexpr float kDegToRad = 0.01745329252f;

struct Entry {
  uint32_t key = 0;  ///< 0 = free
  // Inputs of the current fix, to tell a new fix from the same one seen again.
  float lat = 0.0f;
  float lon = 0.0f;
  float in_track = 0.0f;
  float in_gs = 0.0f;
  // The fix and how the plane flies on from it.
  float fix_e = 0.0f;
  float fix_n = 0.0f;
  float ve = 0.0f;  ///< km per ms
  float vn = 0.0f;
  float track = 0.0f;
  uint32_t fix_ms = 0;  ///< when the plane was at (fix_e, fix_n)
  bool glide = false;
  // Correction still being eased out: drawn minus predicted at blend_ms.
  float off_e = 0.0f;
  float off_n = 0.0f;
  float off_track = 0.0f;
  uint32_t blend_ms = 0;
  bool blending = false;
  uint32_t seen_ms = 0;
};

using EntryArray = Entry[kMaxPlanes];
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
// ~7 KB: in PSRAM on the 4C (util/big_static.h).
FS_BIG_STATIC(EntryArray, s_entries)
#define s_entries FS_BIG_STATIC_REF(s_entries)
#else
// Boards without smooth motion never call in here: allocate on first use so the
// table costs them no internal RAM.
EntryArray& entriesLazy() {
  static EntryArray* const p = new EntryArray[1]();
  return *p;
}
#define s_entries entriesLazy()
#endif

uint32_t s_frame_sig = 0;
bool s_frame_sig_set = false;

int32_t since(uint32_t now_ms, uint32_t then_ms) {
  return static_cast<int32_t>(now_ms - then_ms);
}

float wrap360(float deg) {
  if (!std::isfinite(deg)) {
    return 0.0f;
  }
  deg = std::fmod(deg, 360.0f);
  return deg < 0.0f ? deg + 360.0f : deg;
}

/** Signed difference a - b in (-180, 180]. */
float angleDiff(float a, float b) {
  float d = wrap360(a - b);
  return d > 180.0f ? d - 360.0f : d;
}

/** 1 at the start of a correction, 0 at its end, smooth at both ends. */
float correctionWeight(const Entry& e, uint32_t now_ms) {
  if (!e.blending) {
    return 0.0f;
  }
  const int32_t t = since(now_ms, e.blend_ms);
  if (t <= 0) {
    return 1.0f;
  }
  if (t >= static_cast<int32_t>(kBlendMs)) {
    return 0.0f;
  }
  const float s = static_cast<float>(t) / static_cast<float>(kBlendMs);
  return 1.0f - s * s * (3.0f - 2.0f * s);
}

Pose pose(const Entry& e, uint32_t now_ms) {
  Pose p;
  p.east_km = e.fix_e;
  p.north_km = e.fix_n;
  if (e.glide) {
    int32_t age = since(now_ms, e.fix_ms);
    if (age < 0) {
      age = 0;
    } else if (age > static_cast<int32_t>(kMaxExtrapolateMs)) {
      age = static_cast<int32_t>(kMaxExtrapolateMs);
    }
    p.east_km += e.ve * static_cast<float>(age);
    p.north_km += e.vn * static_cast<float>(age);
  }
  const float w = correctionWeight(e, now_ms);
  p.east_km += e.off_e * w;
  p.north_km += e.off_n * w;
  p.track_deg = wrap360(e.track + e.off_track * w);
  return p;
}

void setFix(Entry* e, const Input& in, uint32_t now_ms) {
  e->lat = in.lat;
  e->lon = in.lon;
  e->in_track = in.track_deg;
  e->in_gs = in.gs_knots;
  e->fix_e = in.east_km;
  e->fix_n = in.north_km;
  e->track = wrap360(in.track_deg);
  const uint32_t age = in.fix_age_ms;
  e->fix_ms = now_ms - (age < kMaxExtrapolateMs ? age : kMaxExtrapolateMs);
  // A fix that is already stale is drawn where it was, not flown on from.
  e->glide = in.may_glide && std::isfinite(in.gs_knots) && in.gs_knots >= kMinGlideKnots &&
             std::isfinite(in.track_deg) && age < kMaxExtrapolateMs;
  if (e->glide) {
    const float v = in.gs_knots * kKnotsToKmPerMs;
    const float rad = e->track * kDegToRad;
    e->ve = v * sinf(rad);
    e->vn = v * cosf(rad);
  } else {
    e->ve = 0.0f;
    e->vn = 0.0f;
  }
  e->off_e = 0.0f;
  e->off_n = 0.0f;
  e->off_track = 0.0f;
  e->blending = false;
}

Entry* findEntry(uint32_t key) {
  for (size_t i = 0; i < kMaxPlanes; ++i) {
    if (s_entries[i].key == key) {
      return &s_entries[i];
    }
  }
  return nullptr;
}

/** A free entry, else the one seen longest ago. */
Entry* allocEntry(uint32_t now_ms) {
  Entry* oldest = nullptr;
  int32_t oldest_age = -1;
  for (size_t i = 0; i < kMaxPlanes; ++i) {
    Entry& e = s_entries[i];
    if (e.key == 0) {
      return &e;
    }
    const int32_t age = since(now_ms, e.seen_ms);
    if (age > oldest_age) {
      oldest_age = age;
      oldest = &e;
    }
  }
  // Never take one seen in this very pass: that plane is on screen right now.
  return oldest_age > 0 ? oldest : nullptr;
}

}  // namespace

void reset() {
  for (size_t i = 0; i < kMaxPlanes; ++i) {
    s_entries[i] = Entry{};
  }
}

void beginPass(uint32_t now_ms, uint32_t frame_sig) {
  (void)now_ms;
  if (!s_frame_sig_set || frame_sig != s_frame_sig) {
    reset();
    s_frame_sig = frame_sig;
    s_frame_sig_set = true;
  }
}

int update(const Input& in, uint32_t now_ms) {
  if (in.key == 0) {
    return -1;
  }
  Entry* e = findEntry(in.key);
  if (e == nullptr) {
    e = allocEntry(now_ms);
    if (e == nullptr) {
      return -1;
    }
    *e = Entry{};
    e->key = in.key;
    setFix(e, in, now_ms);
    e->seen_ms = now_ms;
    return static_cast<int>(e - &s_entries[0]);
  }

  const bool stale = since(now_ms, e->seen_ms) > static_cast<int32_t>(kStaleMs);
  const bool same_fix = e->lat == in.lat && e->lon == in.lon && e->in_track == in.track_deg &&
                        e->in_gs == in.gs_knots;
  if (same_fix && !stale) {
    e->seen_ms = now_ms;
    return static_cast<int>(e - &s_entries[0]);
  }

  // A new fix: ease from where the plane is drawn now to where the fix says it is.
  const Pose drawn = pose(*e, now_ms);
  setFix(e, in, now_ms);
  if (!stale) {
    const Pose target = pose(*e, now_ms);
    const float de = drawn.east_km - target.east_km;
    const float dn = drawn.north_km - target.north_km;
    if (std::isfinite(de) && std::isfinite(dn) && de * de + dn * dn <= kSnapKm * kSnapKm) {
      e->off_e = de;
      e->off_n = dn;
    }
    const float dt = angleDiff(drawn.track_deg, target.track_deg);
    if (std::fabs(dt) <= kSnapTrackDeg) {
      e->off_track = dt;
    }
    e->blending = e->off_e != 0.0f || e->off_n != 0.0f || e->off_track != 0.0f;
    e->blend_ms = now_ms;
  }
  e->seen_ms = now_ms;
  return static_cast<int>(e - &s_entries[0]);
}

void endPass(uint32_t now_ms) {
  for (size_t i = 0; i < kMaxPlanes; ++i) {
    Entry& e = s_entries[i];
    if (e.key != 0 && since(now_ms, e.seen_ms) > static_cast<int32_t>(kStaleMs)) {
      e = Entry{};
    }
  }
}

Pose poseAt(int slot, uint32_t now_ms) {
  if (slot < 0 || static_cast<size_t>(slot) >= kMaxPlanes || s_entries[slot].key == 0) {
    return Pose{};
  }
  return pose(s_entries[slot], now_ms);
}

bool moving(int slot, uint32_t now_ms) {
  if (slot < 0 || static_cast<size_t>(slot) >= kMaxPlanes || s_entries[slot].key == 0) {
    return false;
  }
  const Entry& e = s_entries[slot];
  if (e.glide && since(now_ms, e.fix_ms) < static_cast<int32_t>(kMaxExtrapolateMs)) {
    return true;
  }
  return correctionWeight(e, now_ms) > 0.0f;
}

}  // namespace ui::plane_motion
