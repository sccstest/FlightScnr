#include "ui/look_prefs.h"

#include <Preferences.h>

namespace ui::look {
namespace {

constexpr const char* kNvsNamespace = "look";
constexpr const char* kBitsKey = "bits";
constexpr uint8_t kCount = static_cast<uint8_t>(Feature::Count);

struct Info {
  const char* label;
  const char* key;
};

// Same order as Feature.
constexpr Info kInfo[kCount] = {
    {"Smooth motion", "smooth_motion"},
    {"Plane shadows", "plane_shadows"},
    {"Tag glow", "tag_halos"},
    {"Edge shading", "rim_vignette"},
    {"Soft map colours", "map_tone"},
    {"Screen transitions", "screen_transitions"},
    {"Tap ripple", "tap_ripple"},
    {"Plane fades", "plane_fades"},
    {"Idle glow", "idle_glow"},
    {"Height shadows", "altitude_shadows"},
    {"Overhead moment", "overhead_moment"},
    {"Climb arrows", "climb_arrows"},
    {"Route on tags", "route_on_tags"},
    {"Heading lines", "heading_lines"},
    {"Trails", "trails"},
    {"Day / night map", "day_night_map"},
    {"Airport labels", "landmarks"},
    {"Cloud awareness", "cloud_aware"},
};

// Every switch defaults on: the 4C gift ships with the full look.
constexpr uint32_t kDefaultBits = (kCount >= 32) ? 0xFFFFFFFFu : ((1u << kCount) - 1u);

uint32_t s_bits = kDefaultBits;
uint32_t s_revision = 1;

uint32_t featureBit(Feature f) { return 1u << static_cast<uint8_t>(f); }

void save() {
  Preferences prefs;
  if (prefs.begin(kNvsNamespace, false)) {
    prefs.putUInt(kBitsKey, s_bits);
    prefs.end();
  }
}

}  // namespace

void bootLoad() {
  Preferences prefs;
  if (prefs.begin(kNvsNamespace, true)) {
    // Switches added after a unit saved its bits default on: only bits within the
    // saved count carry the saved value.
    const uint32_t saved = prefs.getUInt(kBitsKey, kDefaultBits);
    const uint8_t saved_count = prefs.getUChar("count", 0);
    prefs.end();
    if (saved_count == 0 || saved_count >= kCount) {
      s_bits = saved & kDefaultBits;
    } else {
      const uint32_t known = (1u << saved_count) - 1u;
      s_bits = (saved & known) | (kDefaultBits & ~known);
    }
  }
  Preferences w;
  if (w.begin(kNvsNamespace, false)) {
    if (w.getUChar("count", 0) != kCount) {
      w.putUChar("count", kCount);
    }
    w.end();
  }
  ++s_revision;
}

bool enabled(Feature f) {
  if (f >= Feature::Count) {
    return false;
  }
  return (s_bits & featureBit(f)) != 0;
}

void setEnabled(Feature f, bool on) {
  if (f >= Feature::Count || enabled(f) == on) {
    return;
  }
  s_bits = on ? (s_bits | featureBit(f)) : (s_bits & ~featureBit(f));
  ++s_revision;
  save();
}

void toggle(Feature f) { setEnabled(f, !enabled(f)); }

const char* label(Feature f) {
  return f < Feature::Count ? kInfo[static_cast<uint8_t>(f)].label : "";
}

const char* key(Feature f) {
  return f < Feature::Count ? kInfo[static_cast<uint8_t>(f)].key : "";
}

uint32_t revision() { return s_revision; }

}  // namespace ui::look
