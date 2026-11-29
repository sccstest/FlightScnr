#include "ui/plane_trails.h"

#include <cmath>

#include "util/big_static.h"

namespace ui::plane_trails {
namespace {

struct Entry {
  uint32_t key = 0;  ///< 0 = free
  uint32_t seen_ms = 0;
  /** When the next point is due by time alone. */
  uint32_t due_ms = 0;
  uint32_t next_seq = 0;
  uint8_t head = 0;   ///< ring index of the oldest point
  uint8_t count = 0;
  Point pts[kMaxPoints];
};

using EntryArray = Entry[kMaxPlanes];
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
// ~16 KB: in PSRAM on the 4C (util/big_static.h).
FS_BIG_STATIC(EntryArray, s_entries)
#define s_entries FS_BIG_STATIC_REF(s_entries)
#else
// Only the 4C draws trails: allocate on first use so the table costs the other boards
// nothing.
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

bool validSlot(int slot) {
  return slot >= 0 && static_cast<size_t>(slot) < kMaxPlanes && s_entries[slot].key != 0;
}

const Point& at(const Entry& e, size_t i) { return e.pts[(e.head + i) % kMaxPoints]; }

void clearPoints(Entry* e) {
  e->head = 0;
  e->count = 0;
}

void dropOldest(Entry* e) {
  e->head = static_cast<uint8_t>((e->head + 1) % kMaxPoints);
  --e->count;
}

void addPoint(Entry* e, float east_km, float north_km, uint32_t now_ms) {
  if (e->count == kMaxPoints) {
    dropOldest(e);
  }
  Point& p = e->pts[(e->head + e->count) % kMaxPoints];
  p.east_km = east_km;
  p.north_km = north_km;
  p.t_ms = now_ms;
  p.seq = e->next_seq++;
  ++e->count;
}

Entry* findEntry(uint32_t key) {
  for (size_t i = 0; i < kMaxPlanes; ++i) {
    if (s_entries[i].key == key) {
      return &s_entries[i];
    }
  }
  return nullptr;
}

/** A free entry, else the one fed longest ago (never one fed in this very pass). */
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
  return oldest_age > 0 ? oldest : nullptr;
}

}  // namespace

void reset() {
  for (size_t i = 0; i < kMaxPlanes; ++i) {
    s_entries[i].key = 0;
    clearPoints(&s_entries[i]);
  }
}

void beginPass(uint32_t frame_sig) {
  if (!s_frame_sig_set || frame_sig != s_frame_sig) {
    reset();
    s_frame_sig = frame_sig;
    s_frame_sig_set = true;
  }
}

int update(int hint, uint32_t key, float east_km, float north_km, bool tracking,
           float step_km, uint32_t now_ms) {
  if (key == 0 || !std::isfinite(east_km) || !std::isfinite(north_km)) {
    return -1;
  }
  Entry* e = (hint >= 0 && static_cast<size_t>(hint) < kMaxPlanes &&
              s_entries[hint].key == key)
                 ? &s_entries[hint]
                 : findEntry(key);
  if (e == nullptr) {
    e = allocEntry(now_ms);
    if (e == nullptr) {
      return -1;
    }
    e->key = key;
    e->next_seq = 0;
    clearPoints(e);
  } else if (since(now_ms, e->seen_ms) > static_cast<int32_t>(kStaleMs)) {
    clearPoints(e);  // not seen for a while: no line across the gap
  }
  e->seen_ms = now_ms;
  const int slot = static_cast<int>(e - &s_entries[0]);
  if (!tracking) {
    clearPoints(e);
    return slot;
  }
  while (e->count > 0 && since(now_ms, at(*e, 0).t_ms) > static_cast<int32_t>(kMaxAgeMs)) {
    dropOldest(e);
  }
  if (e->count == 0) {
    addPoint(e, east_km, north_km, now_ms);
    // Planes first seen together would add their points in the same frame from then
    // on; spread their timers over half a sample by key.
    e->due_ms = now_ms + kSampleMs / 2 + key % (kSampleMs / 2);
    return slot;
  }
  const Point& last = at(*e, e->count - 1);
  const int32_t age = since(now_ms, last.t_ms);
  const float de = east_km - last.east_km;
  const float dn = north_km - last.north_km;
  const bool far = step_km > 0.0f && de * de + dn * dn >= step_km * step_km &&
                   age >= static_cast<int32_t>(kMinSampleMs);
  if (far || since(now_ms, e->due_ms) >= 0) {
    addPoint(e, east_km, north_km, now_ms);
    e->due_ms = now_ms + kSampleMs;
  }
  return slot;
}

void endPass(uint32_t now_ms) {
  for (size_t i = 0; i < kMaxPlanes; ++i) {
    Entry& e = s_entries[i];
    if (e.key != 0 && since(now_ms, e.seen_ms) > static_cast<int32_t>(kStaleMs)) {
      e.key = 0;
      clearPoints(&e);
    }
  }
}

size_t pointCount(int slot) { return validSlot(slot) ? s_entries[slot].count : 0; }

Point point(int slot, size_t i) {
  if (!validSlot(slot) || i >= s_entries[slot].count) {
    return Point{};
  }
  return at(s_entries[slot], i);
}

}  // namespace ui::plane_trails
