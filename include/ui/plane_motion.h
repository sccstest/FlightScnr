#pragma once

#include <cstddef>
#include <cstdint>

/**
 * Smooth plane motion between ADS-B polls (dead reckoning + eased corrections).
 *
 * A poll gives each aircraft a position fix every ~2 s. Drawn as-is, every plane
 * jumps once per poll. Here each plane flies on from its last fix along its track at
 * its ground speed, and when the next fix disagrees with where the plane is drawn,
 * the difference is eased out over kBlendMs instead of snapping.
 *
 * Positions are east / north km from the map center (the radar's own frame before the
 * facing rotation). Pure math, no graphics and no Arduino, so it runs under `native`.
 */
namespace ui::plane_motion {

/** How long a correction (new fix vs. drawn position, or a heading change) takes. */
constexpr uint32_t kBlendMs = 800;
/** A plane flies on at most this long past its fix; then it holds (feed outage, stale
 *  aircraft). A fix already older than this when it arrives is not flown on at all. */
constexpr uint32_t kMaxExtrapolateMs = 12000;
/** Slower than this (parked, taxiing slowly, bad speed): no dead reckoning. */
constexpr float kMinGlideKnots = 25.0f;
/** A correction bigger than this is a jump, not a glide (bad fix, plane re-found far
 *  away). */
constexpr float kSnapKm = 3.0f;
/** Heading corrections bigger than this snap (reversal, bad track). */
constexpr float kSnapTrackDeg = 120.0f;
/** A plane not refreshed for this long is drawn from its new fix, without easing in
 *  from where it was (the radar was off screen, or the plane dropped out). Entries are
 *  forgotten after this long too. */
constexpr uint32_t kStaleMs = 6000;
/** Remembered planes, a bit more than the aircraft list so brief dropouts keep theirs. */
constexpr size_t kMaxPlanes = 96;

/** One aircraft as a poll (or a re-run of the views) sees it. */
struct Input {
  uint32_t key = 0;          ///< stable identity, never 0 (label_layout key)
  float lat = 0.0f;          ///< raw fix, only compared to spot a new one
  float lon = 0.0f;
  float east_km = 0.0f;      ///< the fix, from the map center
  float north_km = 0.0f;
  float track_deg = 0.0f;    ///< course over ground
  float gs_knots = 0.0f;
  uint32_t fix_age_ms = 0;   ///< how old the fix already was (ADS-B seen_pos)
  bool may_glide = true;     ///< false for ground vehicles and traffic on the ground
};

/** Where a plane is drawn right now. */
struct Pose {
  float east_km = 0.0f;
  float north_km = 0.0f;
  float track_deg = 0.0f;
};

/** Forget every plane (next pass places them at their fixes). */
void reset();

/**
 * Start a pass over the aircraft list. `frame_sig` names what east / north are
 * measured from (the map center): when it changes, every plane starts over.
 */
void beginPass(uint32_t now_ms, uint32_t frame_sig);

/** Feed one aircraft; returns its slot for poseAt(), or -1 when no slot was free. */
int update(const Input& in, uint32_t now_ms);

/** End the pass: forget planes not seen for kStaleMs. */
void endPass(uint32_t now_ms);

/** Drawn pose of `slot` at `now_ms` (fix + flight since, + what is left of the
 *  correction). */
Pose poseAt(int slot, uint32_t now_ms);

/** True while `slot` still moves on screen by itself: flying on, or easing. */
bool moving(int slot, uint32_t now_ms);

}  // namespace ui::plane_motion
