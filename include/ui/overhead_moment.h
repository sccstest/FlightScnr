#pragma once

#include <cstdint>

/**
 * "Overhead moment" (4C, look switch OverheadMoment): when a low plane passes nearly
 * over home, its icon grows by about a third with a soft light halo for a few seconds,
 * and a small arrow just inside the scope's edge points the way to look out of the
 * window (relative to where the screen faces), then it all eases back.
 *
 * This is the timing only, no drawing and no aircraft data, so it runs in the native
 * tests. The radar offers each low plane that will pass overhead
 * (services::alert::lowOverheadPass(): the alert zone, config::kAlertMaxMiles and
 * kAlertMaxAltFt, like the "Overhead (any)" alert) on every poll, and asks each plane's
 * level when it draws.
 * A moment is timed so the icon is fully grown at the closest approach, and comes
 * once per pass.
 */
namespace ui::overhead_moment {

/** Steps from no moment (0) to fully grown: the icon side, halo and arrow follow them,
 *  so a moment redraws a plane at most 2 * kLevels times. */
constexpr uint8_t kLevels = 8;
/** Icon size at the full level, percent of its usual size. */
constexpr int kMaxScalePct = 130;

constexpr uint32_t kGrowMs = 700;
constexpr uint32_t kHoldMs = 2800;
constexpr uint32_t kShrinkMs = 900;
constexpr uint32_t kTotalMs = kGrowMs + kHoldMs + kShrinkMs;
/** A plane is scheduled once its closest approach is at most this far ahead, and later
 *  polls refine the start; far enough ahead that a few missed polls (rate limits) do
 *  not lose the moment. */
constexpr int32_t kLeadMs = 30000;
/** A closest approach this far in the past still gets its moment (late fix). */
constexpr int32_t kLateMs = 2000;
/** The same plane gets no second moment within this time (one per pass). */
constexpr uint32_t kRepeatMs = 10UL * 60UL * 1000UL;
/** Moments that can be scheduled or running at once. */
constexpr int kSlots = 6;

/**
 * Plane `key` will be closest to home `closest_in_ms` from now (negative: just was).
 * Schedules its moment (or moves a scheduled one that has not started yet) so the icon
 * is fully grown at that time. `arrow_deg` is the screen direction to look, 0 = up,
 * clockwise; it is kept from the first offer that schedules the moment, so the arrow
 * holds still. Ignored when the plane had its moment this pass, it is too early or
 * too late, or every slot is taken. True when this offer scheduled a new moment.
 */
bool offer(uint32_t key, int32_t closest_in_ms, float arrow_deg, uint32_t now_ms);

/** Level of plane `key`'s moment now, 0 (none) .. kLevels; *arrow_deg (optional) gets
 *  its arrow direction when the level is above 0. Finished moments are retired here. */
uint8_t level(uint32_t key, uint32_t now_ms, float* arrow_deg = nullptr);

/** True while any moment is scheduled or running: the radar keeps ticking frames. */
bool busy(uint32_t now_ms);

/** Icon size for a level, percent of its usual size (100 at level 0). */
int scalePct(uint8_t level);

/** Forget every moment and pass (switch turned off, radar center moved). */
void reset();

}  // namespace ui::overhead_moment
