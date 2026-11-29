#pragma once

#include <cstddef>
#include <cstdint>

/**
 * Position history behind each plane, for the radar's fading trails (4C, Look >
 * Trails).
 *
 * Each plane keeps its last few drawn positions, oldest first, as east / north km
 * from the map center (the frame plane_motion uses), so a change of zoom or facing
 * only changes how they are drawn. A point is added when the plane has moved a given
 * distance since the last one (about a screen step, so the newest segment stays
 * short) or kSampleMs have passed, and points go after kMaxAgeMs or when the history
 * is full. Each point has a sequence number, so a drawing cache can tell which
 * segments it already has.
 *
 * Pure math, no graphics and no Arduino, so it runs under `native`.
 */
namespace ui::plane_trails {

/** Points kept per plane (the oldest goes when a new one does not fit). */
constexpr size_t kMaxPoints = 32;
/** A moving plane gets a point at least this often... */
constexpr uint32_t kSampleMs = 4000;
/** ...and, however fast it moves on screen, no more often than this. */
constexpr uint32_t kMinSampleMs = 400;
/** Points older than this are dropped (with kSampleMs: the full history). */
constexpr uint32_t kMaxAgeMs = kSampleMs * kMaxPoints;
/** A plane not fed for this long is forgotten. */
constexpr uint32_t kStaleMs = 8000;
/** Remembered planes: a bit more than the aircraft list. */
constexpr size_t kMaxPlanes = 80;

struct Point {
  float east_km = 0.0f;
  float north_km = 0.0f;
  uint32_t t_ms = 0;
  uint32_t seq = 0;  ///< per plane, +1 for each point added
};

/** Forget every plane. */
void reset();

/** Start a pass over the aircraft list. `frame_sig` names the frame the points are in
 *  (map center, and anything else that should start the trails over): when it
 *  changes, every trail is cleared. */
void beginPass(uint32_t frame_sig);

/**
 * Feed one plane where it is drawn now. A point is added when it is at least
 * `step_km` from the last one (and kMinSampleMs have passed), or kSampleMs have
 * passed; expired points are dropped. `tracking` false (parked, on the ground, off
 * the scope): its history is cleared. `hint` is the slot from last time (or -1), to
 * skip the search. Returns the plane's slot, or -1 when none was free.
 */
int update(int hint, uint32_t key, float east_km, float north_km, bool tracking,
           float step_km, uint32_t now_ms);

/** End the pass: forget planes not fed for kStaleMs. */
void endPass(uint32_t now_ms);

/** Points in `slot`'s history (0 for a bad slot). */
size_t pointCount(int slot);
/** Point i of `slot`, 0 = oldest. */
Point point(int slot, size_t i);

}  // namespace ui::plane_trails
