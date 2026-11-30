#include "services/ceiling.h"

#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)

#include <Arduino.h>
#include <HTTPClient.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>

#include <ArduinoJson.h>
#include <esp_heap_caps.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "geo/flat_earth.h"
#include "services/adsb_client.h"
#include "services/https_heap.h"
#include "services/https_lock.h"
#include "services/map_center.h"
#include "services/secure_client.h"
#include "services/weather.h"
#include "ui/look_prefs.h"

namespace services::ceiling {
namespace {

constexpr char kMetarBase[] = "https://aviationweather.gov/api/data/metar?format=json&";
/** Half-size of the station search box around the radar center, degrees (~40 mi). */
constexpr double kBoxDeg = 0.6;
/** METARs come hourly (specials in between): a fresh look every 20 minutes. */
constexpr uint32_t kRefreshMs = 20UL * 60UL * 1000UL;
constexpr uint32_t kRetryMs = 3UL * 60UL * 1000UL;
/** No station in the box: look again this rarely (stations do not appear often). */
constexpr uint32_t kNoStationRetryMs = 60UL * 60UL * 1000UL;
/** Remembered station went quiet: search the box again soon. */
constexpr uint32_t kStationLostRetryMs = 30UL * 1000UL;
constexpr uint32_t kMaxAgeMs = static_cast<uint32_t>(kMaxReportAgeS) * 1000UL;
constexpr uint32_t kTimeoutMs = config::kWeatherApiTimeoutMs;
constexpr size_t kMaxPayloadBytes = 64 * 1024;
/** How often the active report is re-derived (ageing, Open-Meteo fallback). */
constexpr uint32_t kResolveMs = 1000;
/** How often the Open-Meteo fallback asks the weather service to stay current. */
constexpr uint32_t kFallbackNudgeMs = 5UL * 60UL * 1000UL;

// --- Worker hand-off (written by the HTTPS worker, read on the loop) ---------
volatile bool s_pending = false;
volatile bool s_ready = false;
bool s_job_ok = false;
bool s_job_none = false;  ///< the reply listed no usable station
SkyReport s_staging;
double s_req_lat = 0.0;
double s_req_lon = 0.0;
char s_req_station[8] = "";  ///< "" = search the box

// --- Loop state ---------------------------------------------------------------
SkyReport s_metar;  ///< last good METAR
unsigned long s_metar_ms = 0;
double s_metar_lat = 0.0;  ///< center it was picked for
double s_metar_lon = 0.0;
char s_station[8] = "";  ///< remembered nearest station
bool s_no_station = false;
bool s_searched = false;  ///< s_search_* hold the center of the last answered request
double s_search_lat = 0.0;
double s_search_lon = 0.0;
unsigned long s_retry_after_ms = 0;
unsigned long s_last_attempt_ms = 0;
unsigned long s_last_resolve_ms = 0;
unsigned long s_last_nudge_ms = 0;
uint32_t s_seen_look_rev = 0;

SkyReport s_active;
bool s_active_valid = false;
uint32_t s_revision = 1;

struct PsramAllocator : ArduinoJson::Allocator {
  void* allocate(size_t size) override {
    return heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  }
  void deallocate(void* ptr) override { heap_caps_free(ptr); }
  void* reallocate(void* ptr, size_t new_size) override {
    return heap_caps_realloc(ptr, new_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  }
};
PsramAllocator s_json_alloc;

bool sameCenter(double a_lat, double a_lon, double b_lat, double b_lon) {
  return std::fabs(a_lat - b_lat) < 1e-4 && std::fabs(a_lon - b_lon) < 1e-4;
}

bool enabled() { return ui::look::enabled(ui::look::Feature::CloudAware); }

int64_t nowEpoch() { return static_cast<int64_t>(time(nullptr)); }

// --- Worker side ----------------------------------------------------------------

/** One HTTPS GET into a PSRAM buffer (HTTP/1.0: never chunked). */
bool httpGet(const String& url, char** out, size_t* out_len) {
  *out = nullptr;
  *out_len = 0;
  services::https::SecureClient client;
  client.setInsecure();
  client.setTimeout(kTimeoutMs / 1000U);
  client.setHandshakeTimeout(kTimeoutMs / 1000U);
  HTTPClient http;
  http.setReuse(false);
  http.useHTTP10(true);
  http.setConnectTimeout(kTimeoutMs);
  http.setTimeout(kTimeoutMs);
  http.setUserAgent(config::kAdsbUserAgent);
  if (!http.begin(client, url)) {
    Serial.println("[ceiling] http.begin failed");
    return false;
  }
  http.addHeader("Accept", "application/json");
  const int code = http.GET();
  if (code != HTTP_CODE_OK) {
    Serial.printf("[ceiling] HTTP %d\n", code);
    http.end();
    client.stop();
    return false;
  }
  WiFiClient* stream = http.getStreamPtr();
  const int content_len = http.getSize();
  if (stream == nullptr || content_len > static_cast<int>(kMaxPayloadBytes)) {
    Serial.printf("[ceiling] no body / too large (%d)\n", content_len);
    http.end();
    client.stop();
    return false;
  }
  size_t cap = content_len > 0 ? static_cast<size_t>(content_len) + 1 : 8192;
  char* buf = static_cast<char*>(heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  size_t len = 0;
  bool ok = buf != nullptr;
  const unsigned long started = millis();
  while (ok && (http.connected() || stream->available() > 0)) {
    if (content_len > 0 && len >= static_cast<size_t>(content_len)) {
      break;
    }
    if (millis() - started > kTimeoutMs) {
      Serial.println("[ceiling] read timeout");
      ok = false;
      break;
    }
    const int avail = stream->available();
    if (avail <= 0) {
      vTaskDelay(1);
      continue;
    }
    if (len + static_cast<size_t>(avail) + 1 > cap) {
      size_t grow = cap * 2;
      while (grow < len + static_cast<size_t>(avail) + 1) {
        grow *= 2;
      }
      if (grow > kMaxPayloadBytes + 1) {
        Serial.println("[ceiling] reply too large");
        ok = false;
        break;
      }
      char* next =
          static_cast<char*>(heap_caps_realloc(buf, grow, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
      if (next == nullptr) {
        ok = false;
        break;
      }
      buf = next;
      cap = grow;
    }
    len += stream->readBytes(buf + len, static_cast<size_t>(avail));
  }
  http.end();
  client.stop();
  if (!ok || len == 0) {
    heap_caps_free(buf);
    return false;
  }
  buf[len] = '\0';
  *out = buf;
  *out_len = len;
  return true;
}

String requestUrl() {
  String url = kMetarBase;
  char tail[96];
  if (s_req_station[0] != '\0') {
    snprintf(tail, sizeof(tail), "ids=%s", s_req_station);
  } else {
    snprintf(tail, sizeof(tail), "bbox=%.3f,%.3f,%.3f,%.3f", s_req_lat - kBoxDeg,
             s_req_lon - kBoxDeg, s_req_lat + kBoxDeg, s_req_lon + kBoxDeg);
  }
  url += tail;
  return url;
}

void metarJob() {
  const unsigned long t0 = millis();
  bool ok = false;
  bool none = false;
  SkyReport r;
  {
    services::https::ScopedLock tls(kTimeoutMs * 2 + 4000);
    if (!tls.held()) {
      Serial.println("[ceiling] HTTPS busy (skipped)");
    } else {
      services::https::drainTlsHeapAfterSession();
      if (ESP.getFreeHeap() < config::kMinFreeHeapForWeather ||
          ESP.getMaxAllocHeap() < config::kMinContiguousHeapForWeather) {
        Serial.printf("[ceiling] defer: heap tight (free=%u max_blk=%u)\n",
                      static_cast<unsigned>(ESP.getFreeHeap()),
                      static_cast<unsigned>(ESP.getMaxAllocHeap()));
      } else {
        char* body = nullptr;
        size_t len = 0;
        if (httpGet(requestUrl(), &body, &len)) {
          JsonDocument filter(&s_json_alloc);
          buildMetarFilter(filter);
          JsonDocument doc(&s_json_alloc);
          const DeserializationError err =
              deserializeJson(doc, body, len, DeserializationOption::Filter(filter));
          if (err) {
            Serial.printf("[ceiling] JSON error: %s\n", err.c_str());
          } else if (pickMetar(doc, s_req_lat, s_req_lon, nowEpoch(), &r)) {
            ok = true;
          } else {
            none = doc.is<JsonArray>();  // a clean empty answer, not a failure
          }
          heap_caps_free(body);
        }
      }
    }
  }
  services::https::drainTlsHeapAfterSession();
  if (ok) {
    const int64_t epoch = nowEpoch();
    const long age_min = epoch >= kMinValidEpoch && r.obs_epoch > 0
                             ? static_cast<long>((epoch - r.obs_epoch) / 60)
                             : -1L;
    Serial.printf("[ceiling] %s cover=%d ceiling=%d ft vis=%.2f%s mi elev=%.0f ft, %ld min old "
                  "(%lu ms)\n",
                  r.station, static_cast<int>(r.cover), static_cast<int>(r.ceiling_ft),
                  static_cast<double>(r.vis_mi), r.vis_plus ? "+" : "",
                  static_cast<double>(r.elev_ft), age_min, millis() - t0);
  } else if (none) {
    Serial.printf("[ceiling] no recent report from %s\n",
                  s_req_station[0] != '\0' ? s_req_station : "any station nearby");
  }
  s_staging = r;
  s_job_ok = ok;
  s_job_none = none;
  s_ready = true;
  s_pending = false;
}

// --- Loop side ------------------------------------------------------------------

/** Apply a finished job. */
void applyJob(unsigned long now) {
  const bool asked_station = s_req_station[0] != '\0';
  if (s_job_ok || s_job_none) {
    s_searched = true;
    s_search_lat = s_req_lat;
    s_search_lon = s_req_lon;
  }
  if (s_job_ok) {
    s_metar = s_staging;
    s_metar_ms = now;
    s_metar_lat = s_req_lat;
    s_metar_lon = s_req_lon;
    snprintf(s_station, sizeof(s_station), "%s", s_staging.station);
    s_no_station = false;
    s_retry_after_ms = 0;
  } else if (s_job_none && asked_station) {
    // The remembered station stopped reporting: search the box again.
    s_station[0] = '\0';
    s_retry_after_ms = now + kStationLostRetryMs;
  } else if (s_job_none) {
    s_no_station = true;
    s_station[0] = '\0';
    s_metar.valid = false;
    s_retry_after_ms = now + kNoStationRetryMs;
  } else {
    s_retry_after_ms = now + kRetryMs;
  }
  s_ready = false;
}

bool metarUsable(unsigned long now) {
  if (!s_metar.valid ||
      !sameCenter(s_metar_lat, s_metar_lon, services::map_center::latitude(),
                  services::map_center::longitude())) {
    return false;
  }
  const int64_t epoch = nowEpoch();
  if (epoch >= kMinValidEpoch && s_metar.obs_epoch > 0) {
    return reportFresh(s_metar, epoch);
  }
  return now - s_metar_ms <= kMaxAgeMs;  // clock not set: age of the fetch
}

bool estimateUsable(SkyReport* out) {
  if (!services::weather::hasData()) {
    return false;
  }
  const services::weather::WeatherData& wx = services::weather::data();
  if (wx.source != services::weather::WeatherData::Source::OpenMeteo ||
      wx.cloud_low_pct < 0 || !wx.dew_point_valid ||
      services::weather::dataAgeMs() > kMaxAgeMs) {
    return false;
  }
  return estimateFromOpenMeteo(wx.cloud_low_pct, wx.visibility_m, wx.current_temp,
                               wx.dew_point, wx.imperial, wx.elevation_m, out);
}

/** Same for everything the radar draws from it (not the observation time). */
bool sameLook(const SkyReport& a, bool a_valid, const SkyReport& b, bool b_valid) {
  if (a_valid != b_valid) {
    return false;
  }
  if (!a_valid) {
    return true;
  }
  return a.estimated == b.estimated && a.cover == b.cover && a.ceiling_ft == b.ceiling_ft &&
         a.base_ft == b.base_ft && lroundf(a.vis_mi * 100.0f) == lroundf(b.vis_mi * 100.0f) &&
         a.vis_plus == b.vis_plus && lroundf(a.elev_ft) == lroundf(b.elev_ft) &&
         lroundf(a.altim_hpa) == lroundf(b.altim_hpa);
}

void resolve(unsigned long now) {
  s_last_resolve_ms = now;  SkyReport next;
  bool next_valid = false;
  if (enabled()) {
    if (metarUsable(now)) {
      next = s_metar;
      next_valid = true;
    } else if (estimateUsable(&next)) {
      next_valid = true;
    }
  }
  if (!sameLook(next, next_valid, s_active, s_active_valid)) {
    ++s_revision;
    if (next_valid) {
      char main[40];
      char vis[16];
      const bool line = skyLineParts(next, false, main, sizeof(main), vis, sizeof(vis));
      Serial.printf("[ceiling] sky now: %s%s%s (%s)\n", line ? main : "nothing to show",
                    vis[0] != '\0' ? ", " : "", vis,
                    next.estimated ? "Open-Meteo estimate" : next.station);
    } else {
      Serial.println("[ceiling] sky unknown (off, stale or no data)");
    }
  }
  s_active = next;
  s_active_valid = next_valid;
}

}  // namespace

void tick(bool radar_visible, bool wifi_up) {
  const unsigned long now = millis();
  bool changed = false;
  if (s_ready) {
    applyJob(now);
    changed = true;
  }
  const uint32_t look_rev = ui::look::revision();
  if (changed || look_rev != s_seen_look_rev || now - s_last_resolve_ms >= kResolveMs) {
    s_seen_look_rev = look_rev;
    resolve(now);
  }

  if (!enabled() || !radar_visible || !wifi_up || s_pending || s_ready) {
    return;
  }
  const double lat = services::map_center::latitude();
  const double lon = services::map_center::longitude();
  const bool usable = metarUsable(now);
  // No METAR here: keep the Open-Meteo estimate current (the weather service only
  // fetches when its own data is stale, and never when Open-Meteo is not its source).
  // The clock and forecast screens apply finished weather fetches; on the radar,
  // this does (only the radar is showing, so no screen needs a redraw for it).
  if (!usable && s_last_attempt_ms != 0 && now - s_last_nudge_ms >= kFallbackNudgeMs) {
    s_last_nudge_ms = now;
    services::weather::requestRefresh(false);
  }
  if (!usable && services::weather::fetchReady()) {
    services::weather::processReady();
  }
  const bool moved = s_searched && !sameCenter(s_search_lat, s_search_lon, lat, lon);
  if (moved) {
    // A new place: forget the station (and a "none here") and search again now.
    s_searched = false;
    s_station[0] = '\0';
    s_no_station = false;
    s_retry_after_ms = 0;
  }
  if (s_retry_after_ms != 0) {
    if (static_cast<long>(now - s_retry_after_ms) < 0) {
      return;
    }
    s_retry_after_ms = 0;
  }
  const bool due = moved || s_last_attempt_ms == 0 || (!usable && !s_no_station) ||
                   now - s_metar_ms >= kRefreshMs;
  if (!due || (s_no_station && !moved && now - s_last_attempt_ms < kNoStationRetryMs)) {
    return;
  }
  if (s_last_attempt_ms != 0 && now - s_last_attempt_ms < 20000UL) {
    return;  // never more than one request per 20 s, whatever happens
  }
  s_req_lat = lat;
  s_req_lon = lon;
  snprintf(s_req_station, sizeof(s_req_station), "%s", s_station);
  s_pending = true;
  if (services::adsb::queueBackgroundJob(&metarJob)) {
    s_last_attempt_ms = now;
  } else {
    s_pending = false;  // worker busy: next loop
  }
}

const SkyReport* active() { return s_active_valid ? &s_active : nullptr; }

Hidden planeHiddenReason(const services::adsb::Aircraft& ac) {
  if (!s_active_valid) {
    return Hidden::No;
  }
  const char c = ac.alt[0];
  if (c == '\0' || c == 'G' || c == 'g') {
    return Hidden::No;  // on the ground or no altitude
  }
  const int alt = atoi(ac.alt);
  float east = 0.0f;
  float north = 0.0f;
  float dist_km = 0.0f;
  geo::localOffsetKm(services::map_center::latitude(), services::map_center::longitude(), ac.lat,
                     ac.lon, &east, &north, &dist_km);
  return hiddenReason(s_active, alt, dist_km / 1.609344f);
}

bool skyLine(bool km, char* main, size_t main_len, char* vis, size_t vis_len) {
  if (!s_active_valid) {
    return false;
  }
  return skyLineParts(s_active, km, main, main_len, vis, vis_len);
}

uint32_t revision() { return s_revision; }

}  // namespace services::ceiling

#endif  // FLIGHTSCNR_BOARD_WAVESHARE_P4_4C
