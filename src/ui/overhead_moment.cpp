#include "ui/overhead_moment.h"

#include <cmath>

namespace ui::overhead_moment {
namespace {

struct Slot {
  bool used = false;
  uint32_t key = 0;
  uint32_t start_ms = 0;  ///< the moment begins growing here
  float arrow_deg = 0.0f;
};

/** A plane that had its moment: no second one until `until_ms`. */
struct Done {
  bool used = false;
  uint32_t key = 0;
  uint32_t until_ms = 0;
};

constexpr int kDoneSlots = 16;

Slot s_slots[kSlots];
Done s_done[kDoneSlots];

/** a is at or after b on the wrapping millisecond clock. */
bool reached(uint32_t a, uint32_t b) { return static_cast<int32_t>(a - b) >= 0; }

bool hadMoment(uint32_t key, uint32_t now_ms) {
  for (Done& d : s_done) {
    if (!d.used) {
      continue;
    }
    if (reached(now_ms, d.until_ms)) {
      d.used = false;
      continue;
    }
    if (d.key == key) {
      return true;
    }
  }
  return false;
}

void markDone(uint32_t key, uint32_t now_ms) {
  Done* victim = &s_done[0];
  for (Done& d : s_done) {
    if (!d.used || reached(now_ms, d.until_ms)) {
      victim = &d;
      break;
    }
    // All taken: replace the one that frees up first.
    if (static_cast<int32_t>(d.until_ms - victim->until_ms) < 0) {
      victim = &d;
    }
  }
  victim->used = true;
  victim->key = key;
  victim->until_ms = now_ms + kRepeatMs;
}

/** Retire moments that have run their course (they move to the done list). */
void retire(uint32_t now_ms) {
  for (Slot& s : s_slots) {
    if (s.used && reached(now_ms, s.start_ms + kTotalMs)) {
      markDone(s.key, now_ms);
      s.used = false;
    }
  }
}

float smoothstep(float t) {
  t = t <= 0.0f ? 0.0f : (t >= 1.0f ? 1.0f : t);
  return t * t * (3.0f - 2.0f * t);
}

}  // namespace

bool offer(uint32_t key, int32_t closest_in_ms, float arrow_deg, uint32_t now_ms) {
  retire(now_ms);
  if (closest_in_ms > kLeadMs || closest_in_ms < -kLateMs || hadMoment(key, now_ms)) {
    return false;
  }
  // Fully grown at the closest approach; never in the past.
  int32_t start_in = closest_in_ms - static_cast<int32_t>(kGrowMs);
  if (start_in < 0) {
    start_in = 0;
  }
  const uint32_t start = now_ms + static_cast<uint32_t>(start_in);
  Slot* free_slot = nullptr;
  for (Slot& s : s_slots) {
    if (s.used && s.key == key) {
      if (!reached(now_ms, s.start_ms)) {
        s.start_ms = start;  // not started yet: follow the newer fix
      }
      return false;
    }
    if (!s.used && free_slot == nullptr) {
      free_slot = &s;
    }
  }
  if (free_slot == nullptr) {
    return false;
  }
  float a = std::fmod(arrow_deg, 360.0f);
  if (!(a >= 0.0f)) {  // negative or NaN
    a = std::isfinite(a) ? a + 360.0f : 0.0f;
  }
  free_slot->used = true;
  free_slot->key = key;
  free_slot->start_ms = start;
  free_slot->arrow_deg = a;
  return true;
}

uint8_t level(uint32_t key, uint32_t now_ms, float* arrow_deg) {
  retire(now_ms);
  for (const Slot& s : s_slots) {
    if (!s.used || s.key != key) {
      continue;
    }
    if (!reached(now_ms, s.start_ms)) {
      return 0;
    }
    const uint32_t t = now_ms - s.start_ms;
    float p = 1.0f;
    if (t < kGrowMs) {
      p = smoothstep(static_cast<float>(t) / static_cast<float>(kGrowMs));
    } else if (t >= kGrowMs + kHoldMs) {
      p = 1.0f - smoothstep(static_cast<float>(t - kGrowMs - kHoldMs) /
                            static_cast<float>(kShrinkMs));
    }
    const int lv = static_cast<int>(lroundf(p * static_cast<float>(kLevels)));
    if (lv > 0 && arrow_deg != nullptr) {
      *arrow_deg = s.arrow_deg;
    }
    return static_cast<uint8_t>(lv < 0 ? 0 : (lv > kLevels ? kLevels : lv));
  }
  return 0;
}

bool busy(uint32_t now_ms) {
  retire(now_ms);
  for (const Slot& s : s_slots) {
    if (s.used) {
      return true;
    }
  }
  return false;
}

int scalePct(uint8_t lv) {
  if (lv > kLevels) {
    lv = kLevels;
  }
  return 100 + ((kMaxScalePct - 100) * lv + kLevels / 2) / kLevels;
}

void reset() {
  for (Slot& s : s_slots) {
    s = Slot{};
  }
  for (Done& d : s_done) {
    d = Done{};
  }
}

}  // namespace ui::overhead_moment
