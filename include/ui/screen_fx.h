#pragma once

#include <cstdint>

/**
 * Motion between screen states (Waveshare 4C only; no-ops on the S3 boards).
 *
 * How it works: while an effect runs, every panel write the app makes is redirected
 * into an off-screen "shadow" copy of the screen (hardware::panelRedirectWrites), and
 * this module alone writes the framebuffer the DSI scans out. A screen change keeps a
 * copy of the old picture, lets the app draw the new one into the shadow as usual,
 * then plays old -> new over a few frames. The last frame is a straight copy of the
 * shadow, so the end state is exactly what the instant switch drew (no leftovers),
 * and anything the app draws meanwhile (sweep, data refresh) shows up live.
 *
 * Everything degrades to the old instant switch: no PSRAM for a buffer, or an effect
 * already running when a new one starts (the old one snaps to its end).
 * Nothing here blocks input: frames are rendered from tick(), one per loop pass, and
 * the touch task keeps sampling meanwhile.
 */
namespace ui::fx {

enum class Transition : uint8_t {
  Crossfade,
  SlideLeft,   ///< old page leaves to the left, new one comes in from the right
  SlideRight,  ///< old page leaves to the right
  SlideUp,     ///< old page leaves upward, new one comes in from below
  SlideDown,   ///< old page leaves downward
};

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)

/** Start a screen change: panel drawing from here on goes off-screen. Nests; only the
 *  outermost begin/end pair acts. */
void beginScreenChange();
/** Finish the change started by beginScreenChange() and animate old -> new. */
void endScreenChange(Transition kind);
/**
 * Finish a range change on the radar (begun with beginScreenChange()): the old view
 * is scaled about the radar center toward the new range, then the sharp new frame
 * takes over. magnification = old range / new range (> 1 zooms in).
 */
void endZoom(float magnification);
/** Finish the change with a slow, eased crossfade of `duration_ms` (the day / night
 *  map). The app keeps drawing meanwhile: moving planes show up live in the new
 *  picture. Switched off with ScreenTransitions like every other effect. */
void endSlowCrossfade(unsigned long duration_ms);
/** Soft expanding ripple at a touch that triggered an action (panel pixels). */
void touchFeedback(int16_t x, int16_t y);
/** Jump any running effect to its final picture and hand the panel back. */
void finishNow();
/** Render the next frame if one is due. Call once per loop pass; ~free when idle. */
void tick();
/** True while an effect owns the panel. */
bool busy();

#else

inline void beginScreenChange() {}
inline void endScreenChange(Transition) {}
inline void endZoom(float) {}
inline void endSlowCrossfade(unsigned long) {}
inline void touchFeedback(int16_t, int16_t) {}
inline void finishNow() {}
inline void tick() {}
inline bool busy() { return false; }

#endif

/** RAII: beginScreenChange() now, endScreenChange(kind) when it goes out of scope. */
class ScreenChange {
 public:
  explicit ScreenChange(Transition kind) : kind_(kind) { beginScreenChange(); }
  ~ScreenChange() { endScreenChange(kind_); }
  void setKind(Transition kind) { kind_ = kind; }

  ScreenChange(const ScreenChange&) = delete;
  ScreenChange& operator=(const ScreenChange&) = delete;

 private:
  Transition kind_;
};

}  // namespace ui::fx
