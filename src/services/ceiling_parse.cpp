#include "services/ceiling_parse.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace services::ceiling {

namespace {

using ArduinoJson::JsonArrayConst;
using ArduinoJson::JsonDocument;
using ArduinoJson::JsonObject;
using ArduinoJson::JsonObjectConst;
using ArduinoJson::JsonVariantConst;

constexpr float kFtPerM = 3.28084f;
constexpr float kMiPerM = 1.0f / 1609.344f;
/** Indicated minus pressure altitude per hPa of altimeter setting above standard. */
constexpr float kFtPerHpa = 27.0f;
constexpr float kStdHpa = 1013.25f;
/** Visibility at or above this needs no mention. */
constexpr float kGoodVisMi = 10.0f;

bool isCeilingCover(Cover c) {
  return c == Cover::Broken || c == Cover::Overcast || c == Cover::Obscured;
}

/** "12,300" (thousands separator) into buf. */
void formatThousands(int32_t v, char* buf, size_t len) {
  if (v < 0) {
    v = 0;
  }
  if (v >= 1000) {
    snprintf(buf, len, "%d,%03d", static_cast<int>(v / 1000), static_cast<int>(v % 1000));
  } else {
    snprintf(buf, len, "%d", static_cast<int>(v));
  }
}

void formatVisibility(float mi, bool km, char* buf, size_t len) {
  if (km) {
    const float k = mi * 1.609344f;
    if (k < 9.95f) {
      const int tenths = static_cast<int>(lroundf(k * 10.0f));
      if (tenths % 10 == 0) {
        snprintf(buf, len, "%d km", tenths / 10);
      } else {
        snprintf(buf, len, "%d.%d km", tenths / 10, tenths % 10);
      }
    } else {
      snprintf(buf, len, "%d km", static_cast<int>(lroundf(k)));
    }
    return;
  }
  if (mi < 0.875f) {
    // Quarter miles, as METARs report them.
    const int q = static_cast<int>(lroundf(mi * 4.0f));
    static const char* const kQuarters[] = {"<1/4 mi", "1/4 mi", "1/2 mi", "3/4 mi"};
    snprintf(buf, len, "%s", kQuarters[q < 0 ? 0 : (q > 3 ? 3 : q)]);
  } else if (mi < 2.75f) {
    const int halves = static_cast<int>(lroundf(mi * 2.0f));
    if (halves % 2 == 0) {
      snprintf(buf, len, "%d mi", halves / 2);
    } else {
      snprintf(buf, len, "%d.5 mi", halves / 2);
    }
  } else {
    snprintf(buf, len, "%d mi", static_cast<int>(lroundf(mi)));
  }
}

/** Great-circle-ish distance (equirectangular), km. Fine for station picking. */
double approxKm(double lat0, double lon0, double lat1, double lon1) {
  constexpr double kDeg = 3.14159265358979323846 / 180.0;
  const double x = (lon1 - lon0) * kDeg * cos((lat0 + lat1) * 0.5 * kDeg);
  const double y = (lat1 - lat0) * kDeg;
  return sqrt(x * x + y * y) * 6371.0;
}

}  // namespace

Cover coverFromCode(const char* code) {
  if (code == nullptr || code[0] == '\0') {
    return Cover::Unknown;
  }
  if (strcmp(code, "FEW") == 0) return Cover::Few;
  if (strcmp(code, "SCT") == 0) return Cover::Scattered;
  if (strcmp(code, "BKN") == 0) return Cover::Broken;
  if (strcmp(code, "OVC") == 0) return Cover::Overcast;
  if (strcmp(code, "OVX") == 0 || strcmp(code, "VV") == 0) return Cover::Obscured;
  if (strcmp(code, "CLR") == 0 || strcmp(code, "SKC") == 0 || strcmp(code, "NSC") == 0 ||
      strcmp(code, "NCD") == 0 || strcmp(code, "CAVOK") == 0) {
    return Cover::Clear;
  }
  return Cover::Unknown;
}

const char* coverName(Cover c) {
  switch (c) {
    case Cover::Clear:     return "Clear";
    case Cover::Few:       return "Few clouds";
    case Cover::Scattered: return "Scattered";
    case Cover::Broken:    return "Broken";
    case Cover::Overcast:  return "Overcast";
    case Cover::Obscured:  return "Sky obscured";
    default:               return "";
  }
}

float parseVisibility(JsonVariantConst v, bool* plus) {
  if (plus != nullptr) {
    *plus = false;
  }
  if (v.isNull()) {
    return -1.0f;
  }
  if (v.is<float>() || v.is<int>()) {
    const float f = v.as<float>();
    return f >= 0.0f ? f : -1.0f;
  }
  const char* s = v.as<const char*>();
  if (s == nullptr) {
    return -1.0f;
  }
  while (*s == ' ' || *s == 'P' || *s == 'M') {
    ++s;  // "P6" / "M1/4" spellings: the number is what matters
  }
  // "1 1/2", "1/2", "10+", "6"
  int whole = 0, num = 0, den = 0;
  float value = -1.0f;
  if (sscanf(s, "%d %d/%d", &whole, &num, &den) == 3 && den > 0) {
    value = static_cast<float>(whole) + static_cast<float>(num) / static_cast<float>(den);
  } else if (sscanf(s, "%d/%d", &num, &den) == 2 && den > 0) {
    value = static_cast<float>(num) / static_cast<float>(den);
  } else {
    char* end = nullptr;
    const float f = strtof(s, &end);
    if (end != s) {
      value = f;
    }
  }
  if (value < 0.0f) {
    return -1.0f;
  }
  if (plus != nullptr && strchr(s, '+') != nullptr) {
    *plus = true;
  }
  return value;
}

void buildMetarFilter(JsonDocument& filter) {
  JsonObject e = filter.add<JsonObject>();
  e["icaoId"] = true;
  e["obsTime"] = true;
  e["visib"] = true;
  e["altim"] = true;
  e["elev"] = true;
  e["lat"] = true;
  e["lon"] = true;
  e["cover"] = true;
  JsonObject layer = e["clouds"].add<JsonObject>();
  layer["cover"] = true;
  layer["base"] = true;
}

bool parseMetarEntry(JsonObjectConst e, SkyReport* out) {
  if (e.isNull() || out == nullptr) {
    return false;
  }
  SkyReport r;
  const char* id = e["icaoId"].as<const char*>();
  snprintf(r.station, sizeof(r.station), "%s", id != nullptr ? id : "");
  r.obs_epoch = e["obsTime"].is<int64_t>() ? e["obsTime"].as<int64_t>() : 0;
  r.vis_mi = parseVisibility(e["visib"], &r.vis_plus);
  r.elev_ft = e["elev"].is<float>() ? e["elev"].as<float>() * kFtPerM : 0.0f;
  r.altim_hpa = e["altim"].is<float>() ? e["altim"].as<float>() : 0.0f;

  JsonArrayConst clouds = e["clouds"].as<JsonArrayConst>();
  if (!clouds.isNull()) {
    // Layers come lowest first; the ceiling is the lowest BKN / OVC / OVX.
    r.cover = Cover::Clear;
    Cover most = Cover::Clear;
    int32_t most_base = -1;
    for (JsonObjectConst layer : clouds) {
      const Cover c = coverFromCode(layer["cover"].as<const char*>());
      if (c == Cover::Unknown || c == Cover::Clear) {
        continue;
      }
      const int32_t base = layer["base"].is<int>() ? layer["base"].as<int32_t>() : -1;
      if (isCeilingCover(c) && r.ceiling_ft < 0) {
        // OVX without a base (vertical visibility not given): call it the surface.
        r.ceiling_ft = base >= 0 ? base : 0;
        r.cover = c;
        r.base_ft = r.ceiling_ft;
      }
      if (static_cast<uint8_t>(c) > static_cast<uint8_t>(most)) {
        most = c;
        most_base = base;
      }
    }
    if (r.ceiling_ft < 0) {
      r.cover = most;
      r.base_ft = most_base;
    }
  } else {
    // Some reports give only the summary cover ("CLR", "OVX") and no layers.
    const Cover c = coverFromCode(e["cover"].as<const char*>());
    if (c == Cover::Clear) {
      r.cover = Cover::Clear;
    }
  }
  if (r.cover == Cover::Unknown && r.vis_mi < 0.0f) {
    return false;
  }
  r.valid = true;
  *out = r;
  return true;
}

bool pickMetar(JsonDocument& doc, double lat, double lon, int64_t now_epoch, SkyReport* out) {
  JsonArrayConst arr = doc.as<JsonArrayConst>();
  if (arr.isNull() || out == nullptr) {
    return false;
  }
  const bool clock_ok = now_epoch >= kMinValidEpoch;
  bool found = false;
  bool best_clouds = false;
  double best_km = 0.0;
  for (JsonObjectConst e : arr) {
    SkyReport r;
    if (!parseMetarEntry(e, &r)) {
      continue;
    }
    if (clock_ok && r.obs_epoch > 0 && now_epoch - r.obs_epoch > kMaxReportAgeS) {
      continue;
    }
    const bool clouds = r.cover != Cover::Unknown;
    const double km = (e["lat"].is<float>() && e["lon"].is<float>())
                          ? approxKm(lat, lon, e["lat"].as<double>(), e["lon"].as<double>())
                          : 1e6;
    // A station that reports clouds beats a nearer one that does not.
    if (!found || (clouds && !best_clouds) || (clouds == best_clouds && km < best_km)) {
      *out = r;
      found = true;
      best_clouds = clouds;
      best_km = km;
    }
  }
  return found;
}

bool estimateFromOpenMeteo(int cloud_low_pct, float vis_m, float temp, float dew,
                           bool fahrenheit, float elev_m, SkyReport* out) {
  if (out == nullptr || cloud_low_pct < 0) {
    return false;
  }
  SkyReport r;
  r.estimated = true;
  // Oktas: 1-2 few, 3-4 scattered, 5-7 broken, 8 overcast (as % of sky).
  r.cover = cloud_low_pct >= 88   ? Cover::Overcast
            : cloud_low_pct >= 63 ? Cover::Broken
            : cloud_low_pct >= 38 ? Cover::Scattered
            : cloud_low_pct >= 13 ? Cover::Few
                                  : Cover::Clear;
  if (r.cover != Cover::Clear) {
    float spread = temp - dew;
    if (fahrenheit) {
      spread *= 5.0f / 9.0f;
    }
    if (spread < 0.0f) {
      spread = 0.0f;
    }
    float base = spread * 400.0f;
    base = base < 100.0f ? 100.0f : (base > 6500.0f ? 6500.0f : base);
    r.base_ft = static_cast<int32_t>(lroundf(base / 100.0f)) * 100;
    if (isCeilingCover(r.cover)) {
      r.ceiling_ft = r.base_ft;
    }
  }
  if (vis_m >= 0.0f) {
    r.vis_mi = vis_m * kMiPerM;
    r.vis_plus = r.vis_mi >= kGoodVisMi;
  }
  r.elev_ft = elev_m * kFtPerM;
  r.valid = true;
  *out = r;
  return true;
}

bool reportFresh(const SkyReport& r, int64_t now_epoch) {
  if (!r.valid) {
    return false;
  }
  if (now_epoch < kMinValidEpoch || r.obs_epoch <= 0) {
    return true;
  }
  return now_epoch - r.obs_epoch <= kMaxReportAgeS;
}

Hidden hiddenReason(const SkyReport& r, int baro_alt_ft, float ground_dist_mi) {
  if (!r.valid) {
    return Hidden::No;
  }
  float alt = static_cast<float>(baro_alt_ft);
  if (r.altim_hpa > 900.0f && r.altim_hpa < 1100.0f) {
    alt += (r.altim_hpa - kStdHpa) * kFtPerHpa;
  }
  const float agl = alt - r.elev_ft;
  if (r.ceiling_ft >= 0 && agl > static_cast<float>(r.ceiling_ft)) {
    return Hidden::InCloud;
  }
  if (r.vis_mi >= 0.0f && !r.vis_plus && r.vis_mi < kLowVisMi) {
    const float up_mi = (agl > 0.0f ? agl : 0.0f) / 5280.0f;
    const float slant = sqrtf(ground_dist_mi * ground_dist_mi + up_mi * up_mi);
    if (slant > r.vis_mi) {
      return Hidden::BeyondVisibility;
    }
  }
  return Hidden::No;
}

bool skyLineParts(const SkyReport& r, bool km, char* main, size_t main_len, char* vis,
                  size_t vis_len) {
  if (main == nullptr || vis == nullptr || main_len == 0 || vis_len == 0) {
    return false;
  }
  main[0] = '\0';
  vis[0] = '\0';
  if (!r.valid) {
    return false;
  }
  const bool poor_vis = r.vis_mi >= 0.0f && !r.vis_plus && r.vis_mi < kGoodVisMi;
  if (r.ceiling_ft >= 0) {
    char n[16];
    formatThousands(r.ceiling_ft, n, sizeof(n));
    snprintf(main, main_len, "%s %s%s ft", coverName(r.cover), r.estimated ? "~" : "", n);
    if (poor_vis) {
      formatVisibility(r.vis_mi, km, vis, vis_len);
    }
    return true;
  }
  if (poor_vis) {
    char v[16];
    formatVisibility(r.vis_mi, km, v, sizeof(v));
    snprintf(main, main_len, "Visibility %s%s", r.estimated ? "~" : "", v);
    return true;
  }
  return false;
}

}  // namespace services::ceiling
