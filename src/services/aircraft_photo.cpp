#include "services/aircraft_photo.h"

#include <Arduino.h>
#include <HTTPClient.h>
#include <WiFi.h>  // WiFiClient (core 3.x no longer pulls it in via HTTPClient)
#include <WiFiClientSecure.h>

#include "services/secure_client.h"

#include <ArduinoJson.h>
#include <JPEGDEC.h>

#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include <atomic>
#include <cctype>
#include <cstring>

#include "config.h"
#include "data/type_photos.h"
#include "services/aircraft_type_lookup.h"
#include "services/photo_type_match.h"
#include "hardware/plane_gfx.h"
#include "services/adsb_client.h"
#include "services/https_heap.h"
#include "services/https_lock.h"
#include "util/big_static.h"

namespace services::photo {

namespace {

constexpr size_t kMaxThumbUrl = 196;
// "Name / Airport-Data.com" needs room for the site after the photographer.
constexpr size_t kMaxPhotographer = 56;
constexpr size_t kMaxJpegBytes = 96 * 1024;
// Wikimedia thumbnail URLs repeat the file name; escaping adds a little more.
constexpr size_t kMaxSourceUrl = 360;
constexpr size_t kMaxProxyUrl = 480;
constexpr char kTypePhotoCredit[] = "Type photo - Wikipedia";
#if defined(FLIGHTSCNR_BOARD_WAVESHARE_P4_4C)
// 720 px panel: Planespotters' "thumbnail_large" is ~420 px wide, so this is real
// detail (the proxy resizes, it doesn't invent pixels). 360 wide keeps the photo's
// corners inside the round bezel when the detail block is centered.
constexpr int kMaxPhotoW = 360;
constexpr int kMaxPhotoH = 240;
#else
constexpr int kMaxPhotoW = 220;
constexpr int kMaxPhotoH = 180;
#endif
constexpr size_t kMetaCacheSize = 24;
constexpr unsigned long kMetaCacheTtlMs = 24UL * 60UL * 60UL * 1000UL;
constexpr unsigned long kMetaNegativeTtlMs = 10UL * 60UL * 1000UL;
/** Planespotters had nothing but airport-data could not be asked (network, rate
 *  limit, low heap): ask both again soon instead of trusting the miss for 10 min. */
constexpr unsigned long kMetaPartialTtlMs = 60UL * 1000UL;
constexpr unsigned long kFetchRetryCooldownMs = 15000UL;
/** Heap/TLS busy — retry soon; do not apply the hard 15s cooldown. */
constexpr unsigned long kFetchSoftRetryMs = 600UL;
/** Heap still tight after a drain — back off longer to avoid log/CPU spam. */
constexpr unsigned long kFetchHeapRetryMs = 1800UL;
/** Network failures in a row for one selection before it gives up (no internet, or
 *  the photo service is down). It used to retry every 0.6 s for as long as the page
 *  stayed open, and the page never settled ("took too long" text after 30 s). */
constexpr uint8_t kNetFailGiveUp = 3;

/** Where the exact-airframe photo came from (MetaEntry::source). */
enum class Source : uint8_t { None, Planespotters, AirportData };

/**
 * Per-airframe (hex) result of the exact-photo lookups, cached so stepping back to a
 * plane costs no API call. Photo order: Planespotters by hex, then airport-data.com
 * by hex, then a Wikipedia photo of the aircraft TYPE from the flash table
 * (data/type_photos.h; no API call). An image that fails to load or decode moves
 * the plane to the next one.
 */
struct MetaEntry {
  char hex[7] = {};
  bool resolved = false;
  bool has_photo = false;  // exact-airframe photo known (thumb_url)
  bool partial = false;    // airport-data not asked yet (transient failure): short TTL
  Source source = Source::None;
  /** 0 = primary image; 1 = airport-data's own small thumbnail (its large image
   *  failed); 2 = no usable exact image, use the type photo. */
  uint8_t exact_stage = 0;
  bool type_broken = false;  // the type photo failed to load or decode too
  char photographer[kMaxPhotographer] = {};
  char thumb_url[kMaxThumbUrl] = {};
  unsigned long resolved_ms = 0;
};

struct DecodedPhoto {
  char callsign[9] = {};
  char hex[7] = {};
  char photographer[kMaxPhotographer] = {};
  uint16_t* pixels = nullptr;
  int w = 0;
  int h = 0;
  bool valid = false;
};

// Threads: the loop (selection, cancel, draw) and the ADS-B background worker
// (photoJob) share this state. The decoded frame (s_decoded, incl. its PSRAM pixel
// buffer) is only touched with decodedLock() held, so a cancel() on the loop can never
// free the buffer while the worker swaps in a new one or draw() reads it. Flags and
// counters handed between the two are atomics.
char s_wanted_callsign[9] = {};
char s_wanted_hex[7] = {};
char s_wanted_type[5] = {};
std::atomic<uint32_t> s_generation{0};

char s_debounce_callsign[9] = {};
char s_debounce_hex[7] = {};
unsigned long s_debounce_due_ms = 0;
bool s_debounce_pending = false;

std::atomic<bool> s_job_queued{false};
std::atomic<bool> s_job_running{false};
std::atomic<uint32_t> s_job_generation{0};
char s_job_callsign[9] = {};
char s_job_hex[7] = {};
char s_job_type[5] = {};

std::atomic<bool> s_ready{false};
std::atomic<bool> s_ready_ok{false};
char s_ready_callsign[9] = {};
std::atomic<unsigned long> s_retry_after_ms{0};

SemaphoreHandle_t decodedMutex() {
  static SemaphoreHandle_t s_mutex = xSemaphoreCreateMutex();  // thread-safe static init
  return s_mutex;
}

/** RAII lock for s_decoded. Held only for pointer swaps, frees and the ~2 ms blit. */
struct DecodedLock {
  DecodedLock() { xSemaphoreTake(decodedMutex(), portMAX_DELAY); }
  ~DecodedLock() { xSemaphoreGive(decodedMutex()); }
  DecodedLock(const DecodedLock&) = delete;
  DecodedLock& operator=(const DecodedLock&) = delete;
};

using MetaArray = MetaEntry[kMetaCacheSize];
FS_BIG_STATIC(MetaArray, s_meta)
#define s_meta FS_BIG_STATIC_REF(s_meta)
size_t s_meta_next = 0;

DecodedPhoto s_decoded;
FS_BIG_STATIC(JPEGDEC, s_jpeg)
#define s_jpeg FS_BIG_STATIC_REF(s_jpeg)

struct JpegDrawCtx {
  uint16_t* pixels;
  int w;
  int h;
  int crop_top;  // decoded rows above the frame (a too-tall photo is center-cropped)
};

/** Large photo/JPEG buffers must stay in PSRAM — never carve internal heap. */
void* psramAllocOnly(size_t bytes) {
  return heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

void psramFree(void* p) {
  if (p != nullptr) {
    heap_caps_free(p);
  }
}

/** Call with DecodedLock held. */
void clearDecodedLocked() {
  if (s_decoded.pixels != nullptr) {
    psramFree(s_decoded.pixels);
    s_decoded.pixels = nullptr;
  }
  s_decoded = {};
  // Do not touch s_jpeg_ctx — an in-flight decode owns that buffer and frees it.
}

void clearDecoded() {
  DecodedLock lock;
  clearDecodedLocked();
}

/** s_decoded is valid and belongs to `callsign` (and `hex` when given). */
bool decodedMatches(const char* callsign, const char* hex = nullptr) {
  if (callsign == nullptr) {
    return false;
  }
  DecodedLock lock;
  return s_decoded.valid && strcmp(s_decoded.callsign, callsign) == 0 &&
         (hex == nullptr || strcmp(s_decoded.hex, hex) == 0);
}

bool decodedValid() {
  DecodedLock lock;
  return s_decoded.valid;
}

bool selectionMatches(const char* callsign, uint32_t generation) {
  return generation == s_generation.load() && callsign != nullptr && callsign[0] != '\0' &&
         strcmp(callsign, s_wanted_callsign) == 0;
}

void normalizeHex(char* hex, size_t len) {
  if (hex == nullptr || len == 0) {
    return;
  }
  for (size_t i = 0; hex[i] != '\0' && i + 1 < len; ++i) {
    hex[i] = static_cast<char>(toupper(static_cast<unsigned char>(hex[i])));
  }
}

MetaEntry* findMeta(const char* hex) {
  if (hex == nullptr || hex[0] == '\0') {
    return nullptr;
  }
  const unsigned long now = millis();
  for (size_t i = 0; i < kMetaCacheSize; ++i) {
    if (!s_meta[i].resolved || strcmp(s_meta[i].hex, hex) != 0) {
      continue;
    }
    const unsigned long ttl = s_meta[i].has_photo ? kMetaCacheTtlMs
                              : s_meta[i].partial ? kMetaPartialTtlMs
                                                  : kMetaNegativeTtlMs;
    if (now - s_meta[i].resolved_ms > ttl) {
      s_meta[i] = {};
      continue;
    }
    return &s_meta[i];
  }
  return nullptr;
}

MetaEntry* allocMeta(const char* hex) {
  MetaEntry* existing = findMeta(hex);
  if (existing != nullptr) {
    return existing;
  }
  MetaEntry& slot = s_meta[s_meta_next];
  s_meta_next = (s_meta_next + 1) % kMetaCacheSize;
  slot = {};
  strncpy(slot.hex, hex, sizeof(slot.hex) - 1);
  return &slot;
}

/** Flash table lookup: the type photo's Wikimedia path ("+commons/a/ae/X.jpg"), or
 *  nullptr when the type has no checked photo (tools/type_photos_to_header.py). */
const char* typePhotoPath(const char* icao_type) {
  if (icao_type == nullptr || icao_type[0] == '\0') {
    return nullptr;
  }
  size_t lo = 0;
  size_t hi = data::type_photos::kCount;
  while (lo < hi) {
    const size_t mid = (lo + hi) / 2;
    const int c = strncmp(data::type_photos::kTypes[mid].code, icao_type, 4);
    if (c == 0) {
      return data::type_photos::kPaths + data::type_photos::kTypes[mid].path_offset;
    }
    if (c < 0) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  return nullptr;
}

/** Full image URL for a type photo path (mirror of device_url() in the tool). */
bool typePhotoUrl(const char* icao_type, char* out, size_t out_len) {
  const char* path = typePhotoPath(icao_type);
  if (path == nullptr || path[0] == '\0' || path[1] == '\0') {
    return false;
  }
  const char* p = path + 1;
  int n = 0;
  if (path[0] == '=') {
    n = snprintf(out, out_len, "https://upload.wikimedia.org/wikipedia/%s", p);
  } else {
    // "commons/a/ae/X.jpg" -> ".../commons/thumb/a/ae/X.jpg/500px-X.jpg"
    const char* slash = strchr(p, '/');
    const char* file = strrchr(p, '/');
    if (slash == nullptr || file == nullptr) {
      return false;
    }
    n = snprintf(out, out_len, "https://upload.wikimedia.org/wikipedia/%.*s/thumb/%s/%dpx-%s",
                 static_cast<int>(slash - p), p, slash + 1, data::type_photos::kThumbWidth,
                 file + 1);
  }
  return n > 0 && static_cast<size_t>(n) < out_len;
}

bool exactUsable(const MetaEntry* m) {
  return m != nullptr && m->has_photo && m->thumb_url[0] != '\0' && m->exact_stage < 2;
}

/** The exact lookups are done for this airframe and nothing is left to show:
 *  no usable exact photo, and no (working) type photo for its type. */
bool knownNothingToShow(const MetaEntry* m, const char* icao_type) {
  if (m == nullptr || !m->resolved || exactUsable(m)) {
    return false;
  }
  return m->type_broken || typePhotoPath(icao_type) == nullptr;
}

struct PsramPayload {
  uint8_t* data = nullptr;
  size_t len = 0;
  size_t cap = 0;

  ~PsramPayload() { clear(); }

  void clear() {
    if (data != nullptr) {
      psramFree(data);
      data = nullptr;
    }
    len = 0;
    cap = 0;
  }

  bool reserve(size_t want) {
    if (want <= cap) {
      return true;
    }
    size_t next = cap == 0 ? 4096 : cap;
    while (next < want) {
      next *= 2;
    }
    if (next > kMaxJpegBytes + 4096) {
      next = want;
    }
    // JPEG payloads are large — PSRAM only so TLS/UI keep internal DRAM.
    void* p = heap_caps_realloc(data, next, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == nullptr) {
      return false;
    }
    data = static_cast<uint8_t*>(p);
    cap = next;
    return true;
  }

  bool append(const uint8_t* src, size_t n) {
    if (n == 0) {
      return true;
    }
    if (len + n > kMaxJpegBytes) {
      return false;
    }
    if (!reserve(len + n)) {
      return false;
    }
    memcpy(data + len, src, n);
    len += n;
    return true;
  }
};

bool readHttpPayload(HTTPClient& http, PsramPayload* payload, uint32_t timeout_ms) {
  WiFiClient* stream = http.getStreamPtr();
  if (stream == nullptr || payload == nullptr) {
    return false;
  }
  const int content_len = http.getSize();
  if (content_len > 0) {
    if (static_cast<size_t>(content_len) > kMaxJpegBytes) {
      return false;
    }
    if (!payload->reserve(static_cast<size_t>(content_len))) {
      return false;
    }
  }
  const unsigned long start = millis();
  uint8_t buf[1024];
  while (http.connected() || stream->available()) {
    if (!selectionMatches(s_job_callsign, s_job_generation)) {
      return false;
    }
    if (millis() - start > timeout_ms) {
      return false;
    }
    const size_t avail = stream->available();
    if (avail == 0) {
      delay(1);
      continue;
    }
    const size_t n = stream->readBytes(buf, avail > sizeof(buf) ? sizeof(buf) : avail);
    if (n == 0) {
      delay(1);
      continue;
    }
    if (!payload->append(buf, n)) {
      return false;
    }
    if (content_len > 0 && payload->len >= static_cast<size_t>(content_len)) {
      break;
    }
  }
  return payload->len > 0;
}

JpegDrawCtx s_jpeg_ctx = {};

int jpegDrawCallback(JPEGDRAW* draw) {
  JpegDrawCtx* ctx = &s_jpeg_ctx;
  if (ctx->pixels == nullptr || draw == nullptr || draw->pPixels == nullptr) {
    return 0;
  }

  // iWidth is the source stride (MCU-aligned). iWidthUsed is the visible pixel
  // count for this block. Never skip the whole MCU when stride > remaining
  // width — that left the framebuffer empty except a speck of noise.
  const int src_stride = draw->iWidth;
  int copy_w = (draw->iWidthUsed > 0) ? draw->iWidthUsed : draw->iWidth;
  int src_x = 0;
  int dst_x = draw->x;
  if (dst_x < 0) {
    src_x = -dst_x;
    copy_w += dst_x;
    dst_x = 0;
  }
  if (dst_x + copy_w > ctx->w) {
    copy_w = ctx->w - dst_x;
  }
  if (copy_w <= 0 || src_x >= src_stride) {
    return 1;
  }

  for (int row = 0; row < draw->iHeight; ++row) {
    const int dy = draw->y + row - ctx->crop_top;
    if (dy < 0 || dy >= ctx->h) {
      continue;
    }
    const uint16_t* src = draw->pPixels + row * src_stride + src_x;
    uint16_t* dst = ctx->pixels + static_cast<size_t>(dy) * static_cast<size_t>(ctx->w) +
                    static_cast<size_t>(dst_x);
    memcpy(dst, src, static_cast<size_t>(copy_w) * sizeof(uint16_t));
  }
  return 1;
}

bool decodeJpegToFrame(uint8_t* jpeg, size_t jpeg_len, const char* callsign,
                       const char* hex, const char* photographer) {
  if (jpeg == nullptr || jpeg_len == 0) {
    return false;
  }
  clearDecoded();

  if (!s_jpeg.openRAM(jpeg, static_cast<int>(jpeg_len), jpegDrawCallback)) {
    Serial.println("[photo] jpeg open failed");
    return false;
  }
  s_jpeg.setPixelType(RGB565_LITTLE_ENDIAN);

  // Proxied photos arrive sized to fit. Wikimedia's 330 px type photos come direct:
  // halve them where the box is narrower (S3 boards), and center-crop a tall one.
  if (s_jpeg.getJPEGType() == JPEG_MODE_PROGRESSIVE) {
    // Only the DC scan would decode (a blurred speck): treat as unusable.
    Serial.println("[photo] jpeg is progressive");
    s_jpeg.close();
    return false;
  }
  int w = s_jpeg.getWidth();
  int h = s_jpeg.getHeight();
  int options = 0;
  if (w > kMaxPhotoW && w / 2 <= kMaxPhotoW) {
    options = JPEG_SCALE_HALF;
    w /= 2;
    h /= 2;
  }
  int crop_top = 0;
  if (h > kMaxPhotoH && h <= kMaxPhotoH * 3 / 2) {
    crop_top = (h - kMaxPhotoH) / 2;
    h = kMaxPhotoH;
  }
  if (w <= 0 || h <= 0 || w > kMaxPhotoW || h > kMaxPhotoH) {
    Serial.printf("[photo] jpeg size rejected %dx%d\n", w, h);
    s_jpeg.close();
    return false;
  }
  Serial.printf("[photo] jpeg decode %dx%d%s\n", w, h, options != 0 ? " (1/2)" : "");

  const size_t pixels = static_cast<size_t>(w) * static_cast<size_t>(h);
  s_jpeg_ctx.pixels = static_cast<uint16_t*>(psramAllocOnly(pixels * sizeof(uint16_t)));
  if (s_jpeg_ctx.pixels == nullptr) {
    Serial.println("[photo] frame alloc failed (PSRAM)");
    s_jpeg.close();
    return false;
  }
  s_jpeg_ctx.w = w;
  s_jpeg_ctx.h = h;
  s_jpeg_ctx.crop_top = crop_top;
  memset(s_jpeg_ctx.pixels, 0, pixels * sizeof(uint16_t));

  const int ok = s_jpeg.decode(0, 0, options);
  s_jpeg.close();
  uint16_t* frame = s_jpeg_ctx.pixels;
  s_jpeg_ctx = {};
  if (!ok) {
    psramFree(frame);
    return false;
  }
  DecodedLock lock;
  // Checked again under the lock: a cancel() on the loop bumps the generation and
  // then clears s_decoded under this lock, so it either runs before this check
  // (frame dropped here) or after the swap (frame freed there). Never both.
  if (!selectionMatches(callsign, s_job_generation.load())) {
    psramFree(frame);
    return false;
  }
  clearDecodedLocked();
  strncpy(s_decoded.callsign, callsign, sizeof(s_decoded.callsign) - 1);
  strncpy(s_decoded.hex, hex, sizeof(s_decoded.hex) - 1);
  if (photographer != nullptr) {
    strncpy(s_decoded.photographer, photographer, sizeof(s_decoded.photographer) - 1);
  }
  s_decoded.pixels = frame;
  s_decoded.w = w;
  s_decoded.h = h;
  s_decoded.valid = true;
  return true;
}

/** Outcome of one HTTPS request made for the current selection. */
enum class Fetch : uint8_t {
  Found,      // the answer: a photo (meta) or the image bytes
  Miss,       // the service answered and has nothing for this airframe / URL
  NetFail,    // no answer (transport error, timeout, 429, 5xx): worth retrying
  Cancelled,  // the selection changed mid-request
};

bool jobCancelled() { return !selectionMatches(s_job_callsign, s_job_generation); }

/** One TLS connection for the small API requests. With `reuse`, a second GET to the
 *  same host rides the same connection (airport-data's photo + model look-ups), so it
 *  costs no second handshake. */
struct ApiSession {
  services::https::SecureClient client;
  HTTPClient http;

  explicit ApiSession(bool reuse) {
    client.setInsecure();
    client.setTimeout(config::kAircraftPhotoTimeoutMs / 1000U);
    http.setReuse(reuse);
    http.setTimeout(config::kAircraftPhotoTimeoutMs);
    http.setUserAgent(config::kPlanespottersUserAgent);
  }
  ~ApiSession() {
    http.end();
    client.stop();
  }
  ApiSession(const ApiSession&) = delete;
  ApiSession& operator=(const ApiSession&) = delete;
};

/**
 * GET a small JSON document for the current job. Returns Found with the body for
 * HTTP 200, Miss for `miss_code` (airport-data answers "not found" with a 404),
 * else NetFail / Cancelled.
 */
Fetch getSmallJson(ApiSession& s, const char* url, const char* tag, int miss_code,
                   String* body) {
  HTTPClient& http = s.http;
  if (!http.begin(s.client, url)) {
    return Fetch::NetFail;
  }
  if (jobCancelled()) {
    http.end();
    return Fetch::Cancelled;
  }
  const int code = http.GET();
  if (jobCancelled()) {
    http.end();
    return Fetch::Cancelled;
  }
  if (code == miss_code && miss_code != 0) {
    http.getString();  // read the small error body so a reused connection stays in step
    http.end();
    return Fetch::Miss;
  }
  if (code != HTTP_CODE_OK) {
    Serial.printf("[photo] %s HTTP %d for %s\n", tag, code, s_job_hex);
    http.end();
    return Fetch::NetFail;
  }
  // Planespotters serves Transfer-Encoding: chunked. Raw stream reads leave hex
  // chunk sizes in the body (ArduinoJson -> InvalidInput). getString() de-chunks.
  constexpr int kMaxMetaPayloadBytes = 16384;
  const int content_len = http.getSize();
  if (content_len > kMaxMetaPayloadBytes) {
    Serial.printf("[photo] %s too large for %s (Content-Length %d)\n", tag, s_job_hex,
                  content_len);
    http.end();
    return Fetch::NetFail;
  }
  *body = http.getString();
  http.end();
  if (jobCancelled()) {
    return Fetch::Cancelled;
  }
  if (body->isEmpty() || static_cast<int>(body->length()) > kMaxMetaPayloadBytes) {
    Serial.printf("[photo] %s bad body for %s (%u bytes)\n", tag, s_job_hex,
                  static_cast<unsigned>(body->length()));
    return Fetch::NetFail;
  }
  return Fetch::Found;
}

void copyField(char* dst, size_t dst_len, const char* src) {
  snprintf(dst, dst_len, "%s", src != nullptr ? src : "");  // always terminated
}

/** The type table's description of the job's ADS-B type ("" if unknown). */
const char* jobTypeDescription() {
  static char s_desc[64];  // worker task only
  s_desc[0] = '\0';
  if (s_job_type[0] != '\0' &&
      !services::aircraft_type::lookupDescription(s_job_type, s_desc, sizeof(s_desc))) {
    s_desc[0] = '\0';
  }
  return s_desc;
}

/** Planespotters by hex: Found (photo in `out`), Miss (no photo), NetFail, Cancelled. */
Fetch fetchPlanespotters(const char* hex, MetaEntry* out) {
  char url[96];
  snprintf(url, sizeof(url), "https://api.planespotters.net/pub/photos/hex/%s", hex);
  String payload;
  Fetch got;
  {
    ApiSession session(false);
    got = getSmallJson(session, url, "planespotters", 0, &payload);
  }
  if (got != Fetch::Found) {
    return got;
  }
  JsonDocument doc;
  const DeserializationError err = deserializeJson(doc, payload);
  if (err) {
    Serial.printf("[photo] planespotters JSON %s len=%u head=%.16s\n", err.c_str(),
                  static_cast<unsigned>(payload.length()), payload.c_str());
    return Fetch::NetFail;
  }
  JsonArray photos = doc["photos"].as<JsonArray>();
  if (photos.isNull() || photos.size() == 0) {
    return Fetch::Miss;
  }
  JsonObject photo = photos[0].as<JsonObject>();
  // Prefer the larger thumb (capsule-radar does the same); weserv resizes on fetch.
  const char* src = photo["thumbnail_large"]["src"] | "";
  if (src[0] == '\0') {
    src = photo["thumbnail"]["src"] | "";
  }
  if (src[0] == '\0' || strlen(src) >= sizeof(out->thumb_url)) {
    return Fetch::Miss;
  }
  // A reused registration can bring back the earlier aircraft's photo (a 747 for a
  // Piper): the link names what the photo shows. Skip it if that's another type.
  char caption[96];
  planespottersCaption(photo["link"] | "", caption, sizeof(caption));
  const char* desc = jobTypeDescription();
  if (!captionMatchesType(caption, desc)) {
    Serial.printf("[photo] %s planespotters photo is another type (%s; want %s): skipped\n",
                  hex, caption, desc);
    return Fetch::Miss;
  }
  out->has_photo = true;
  out->source = Source::Planespotters;
  copyField(out->thumb_url, sizeof(out->thumb_url), src);
  copyField(out->photographer, sizeof(out->photographer), photo["photographer"] | "");
  return Fetch::Found;
}

/**
 * airport-data.com by hex (free, no key, ~60 requests/min). It answers 404 when it has
 * no photo. Its API gives a 150x110 thumbnail; the photo page's full image is
 * image.airport-data.com/aircraft/<same file name>, which the proxy shrinks to fit.
 * Its record can also be of an earlier aircraft with the same registration, so on a
 * hit the model is checked too (ac_info, same connection). Credit as the site does:
 * "(c) Photographer / Airport-Data.com".
 */
Fetch fetchAirportData(const char* hex, MetaEntry* out) {
  char url[96];
  // Bare host: www.airport-data.com answers 301 and HTTPClient does not follow it.
  snprintf(url, sizeof(url), "https://airport-data.com/api/ac_thumb.json?m=%s&n=1", hex);
  ApiSession session(true);
  String payload;
  const Fetch got = getSmallJson(session, url, "airport-data", 404, &payload);
  if (got != Fetch::Found) {
    return got;
  }
  JsonDocument doc;
  if (deserializeJson(doc, payload)) {
    Serial.printf("[photo] airport-data JSON error for %s\n", hex);
    return Fetch::NetFail;
  }
  if ((doc["status"] | 0) != 200) {
    return Fetch::Miss;
  }
  JsonObject photo = doc["data"][0].as<JsonObject>();
  const char* thumb = photo["image"] | "";
  if (photo.isNull() || thumb[0] == '\0' || strlen(thumb) >= sizeof(out->thumb_url)) {
    return Fetch::Miss;
  }
  char who[40];
  copyField(who, sizeof(who), photo["photographer"] | "");
  char thumb_copy[kMaxThumbUrl];
  copyField(thumb_copy, sizeof(thumb_copy), thumb);

  const char* desc = jobTypeDescription();
  if (desc[0] != '\0') {
    snprintf(url, sizeof(url), "https://airport-data.com/api/ac_info.json?m=%s", hex);
    String info;
    const Fetch got_info = getSmallJson(session, url, "airport-data info", 404, &info);
    if (got_info == Fetch::Cancelled) {
      return Fetch::Cancelled;
    }
    JsonDocument info_doc;
    // No model answer: keep the photo (it is usually right; this only catches reuse).
    if (got_info == Fetch::Found && !deserializeJson(info_doc, info)) {
      const char* model = info_doc["model"] | "";
      // "1969 Boeing 747-121": the year is not part of the model.
      while (isdigit(static_cast<unsigned char>(*model)) || *model == ' ') {
        ++model;
      }
      if (!captionMatchesType(model, desc)) {
        Serial.printf("[photo] %s airport-data photo is another type (%s; want %s): skipped\n",
                      hex, model, desc);
        return Fetch::Miss;
      }
    }
  }
  out->has_photo = true;
  out->source = Source::AirportData;
  copyField(out->thumb_url, sizeof(out->thumb_url), thumb_copy);
  if (who[0] != '\0') {
    snprintf(out->photographer, sizeof(out->photographer), "%.36s / Airport-Data.com", who);
  } else {
    copyField(out->photographer, sizeof(out->photographer), "Airport-Data.com");
  }
  return Fetch::Found;
}

/** The image URL to load for an exact-airframe photo at its current stage. */
bool exactImageUrl(const MetaEntry* m, char* out, size_t out_len) {
  if (!exactUsable(m)) {
    return false;
  }
  if (m->source == Source::AirportData && m->exact_stage == 0) {
    // ".../images/aircraft/thumbnails/001/889/001889444.jpg" -> the full-size file.
    const char* file = strrchr(m->thumb_url, '/');
    if (file != nullptr && file[1] != '\0') {
      const int n = snprintf(out, out_len, "https://image.airport-data.com/aircraft/%s", file + 1);
      return n > 0 && static_cast<size_t>(n) < out_len;
    }
  }
  copyField(out, out_len, m->thumb_url);
  return true;
}

// JPEGDEC (like TJpgDec) only decodes the DC scan of a progressive JPEG — a tiny
// speck — and every Planespotters thumbnail is progressive. Route every photo through
// images.weserv.nl, which re-encodes it as a baseline JPEG sized to our canvas (same
// approach as capsule-radar). The source URL keeps its https:// (image.airport-data.com
// refuses plain http) and is escaped so its own %XX, & and + survive the query string.
bool buildBaselineProxyUrl(const char* src_url, char* out, size_t out_len) {
  if (src_url == nullptr || src_url[0] == '\0' || out == nullptr || out_len == 0) {
    return false;
  }
  int n = snprintf(out, out_len, "https://images.weserv.nl/?url=");
  if (n <= 0 || static_cast<size_t>(n) >= out_len) {
    return false;
  }
  size_t pos = static_cast<size_t>(n);
  for (const char* p = src_url; *p != '\0'; ++p) {
    const unsigned char c = static_cast<unsigned char>(*p);
    const bool escape = c == '%' || c == '&' || c == '+' || c == '#' || c == ' ' || c == '?' ||
                        c == '=' || c >= 0x80;
    if (pos + (escape ? 3 : 1) >= out_len) {
      return false;
    }
    if (escape) {
      snprintf(out + pos, out_len - pos, "%%%02X", c);
      pos += 3;
    } else {
      out[pos++] = static_cast<char>(c);
    }
  }
  n = snprintf(out + pos, out_len - pos, "&w=%d&h=%d&fit=inside&output=jpg", kMaxPhotoW,
               kMaxPhotoH);
  return n > 0 && static_cast<size_t>(n) < out_len - pos;
}

/**
 * Download the JPEG, through the proxy unless `direct`. Miss = a 4xx answer (the image
 * is gone or the source refused it), so this image will not load: try the next one.
 *
 * Type photos go direct: Wikimedia rate-limits images.weserv.nl (shared by many
 * users) with HTTP 429, while its 330 px thumbnails are already baseline JPEGs that
 * fit the photo box, and a single device asking for one now and then is fine.
 */
Fetch fetchJpeg(const char* url, PsramPayload* out, bool direct) {
  char proxied[kMaxProxyUrl];
  if (direct) {
    copyField(proxied, sizeof(proxied), url);
  } else if (!buildBaselineProxyUrl(url, proxied, sizeof(proxied))) {
    Serial.printf("[photo] proxy url too long: %.60s\n", url);
    return Fetch::Miss;
  }

  services::https::SecureClient client;
  client.setInsecure();
  client.setTimeout(config::kAircraftPhotoTimeoutMs / 1000U);

  HTTPClient http;
  http.setReuse(false);
  http.setTimeout(config::kAircraftPhotoTimeoutMs);
  http.setUserAgent(config::kPlanespottersUserAgent);
  if (!http.begin(client, proxied)) {
    return Fetch::NetFail;
  }
  if (jobCancelled()) {
    http.end();
    return Fetch::Cancelled;
  }

  const int code = http.GET();
  if (jobCancelled()) {
    http.end();
    return Fetch::Cancelled;
  }
  if (code != HTTP_CODE_OK) {
    bool gone = code >= 400 && code < 500 && code != 429;
    if (code == 404 && http.getSize() < 1024) {  // -1 = chunked (weserv's errors are)
      // The proxy reports the source's own failure in a small JSON body, e.g.
      // "The requested URL returned error: 429" (Wikimedia rate limit): that one
      // is worth retrying, unlike a real 404 / 403 from the source.
      const String why = http.getString();
      if (why.indexOf("error: 429") >= 0 || why.indexOf("error: 5") >= 0 ||
          why.indexOf("imeout") >= 0) {
        gone = false;
      }
    }
    Serial.printf("[photo] jpeg HTTP %d for %s%s\n", code, s_job_hex,
                  gone ? "" : " (transient)");
    http.end();
    return gone ? Fetch::Miss : Fetch::NetFail;
  }

  const bool ok = readHttpPayload(http, out, config::kAircraftPhotoTimeoutMs);
  http.end();
  if (jobCancelled()) {
    return Fetch::Cancelled;
  }
  return ok ? Fetch::Found : Fetch::NetFail;
}

enum class JobEnd : uint8_t { Ok, SoftFail, HardFail, HeapFail };

// Latched when a job ends HardFail for the current generation (survives consume()).
std::atomic<uint32_t> s_hard_done_generation{0};
// Network failures in a row for s_net_fail_generation (worker task only).
uint32_t s_net_fail_generation = 0;
uint8_t s_net_fail_count = 0;

void finishJob(JobEnd end) {
  s_job_running = false;
  s_job_queued = false;
  const bool still = selectionMatches(s_job_callsign, s_job_generation);
  // Only back off while this selection is still current. Scrollaway must not
  // punish the next aircraft with a 15s photo cooldown.
  if (end != JobEnd::Ok && still) {
    unsigned long delay_ms = kFetchSoftRetryMs;
    if (end == JobEnd::HardFail) {
      delay_ms = kFetchRetryCooldownMs;
      s_hard_done_generation = s_job_generation.load();
    } else if (end == JobEnd::HeapFail) {
      delay_ms = kFetchHeapRetryMs;
    }
    s_retry_after_ms = millis() + delay_ms;
  }
  if (!still) {
    clearDecoded();
    s_ready = false;
    return;
  }
  if (end == JobEnd::SoftFail || end == JobEnd::HeapFail) {
    // Stay pending so tickDebounce requeues after the short cooldown.
    s_ready = false;
    return;
  }
  strncpy(s_ready_callsign, s_job_callsign, sizeof(s_ready_callsign) - 1);
  s_ready_ok = end == JobEnd::Ok && decodedValid();
  s_ready = true;  // last: the loop reads the fields above once it sees this
}

/** A request for this selection failed on the network: retry soon, but after
 *  kNetFailGiveUp in a row settle without a photo (the page keeps its layout without
 *  the image). Choosing another plane, or reopening this one, tries again. */
void finishNetFail() {
  const uint32_t gen = s_job_generation.load();
  if (gen != s_net_fail_generation) {
    s_net_fail_generation = gen;
    s_net_fail_count = 0;
  }
  if (++s_net_fail_count >= kNetFailGiveUp &&
      selectionMatches(s_job_callsign, s_job_generation)) {
    Serial.printf("[photo] %s: no photo after %u network failures\n", s_job_hex,
                  static_cast<unsigned>(s_net_fail_count));
    clearDecoded();
    finishJob(JobEnd::HardFail);
    return;
  }
  finishJob(JobEnd::SoftFail);
}

/** True when one more network failure ends this selection's tries (finishNetFail). */
bool nextNetFailGivesUp() {
  const uint32_t gen = s_job_generation.load();
  const uint8_t count = gen == s_net_fail_generation ? s_net_fail_count : 0;
  return count + 1 >= kNetFailGiveUp;
}

const char* sourceName(Source s) {
  switch (s) {
    case Source::Planespotters:
      return "planespotters";
    case Source::AirportData:
      return "airport-data";
    default:
      return "none";
  }
}

/** One line per finished lookup (what was shown and from where), for the logs. */
void logResult(const char* result, const char* detail) {
  Serial.printf("[photo] result %s %s type=%s: %s %s\n", s_job_callsign, s_job_hex,
                s_job_type[0] != '\0' ? s_job_type : "-", result, detail);
}

/**
 * The exact-airframe lookups for s_job_hex (cached per hex): Planespotters, then
 * airport-data.com when Planespotters has no photo. Returns nullptr when the job has
 * already been finished here (selection changed, or a network failure to retry).
 */
MetaEntry* resolveExact() {
  MetaEntry* meta = findMeta(s_job_hex);
  if (meta != nullptr) {
    return meta;
  }
  MetaEntry local = {};
  copyField(local.hex, sizeof(local.hex), s_job_hex);
  if (s_job_hex[0] == '~') {
    // A non-ICAO (TIS-B) address: there is no airframe to look up anywhere.
    local.resolved = true;
    local.resolved_ms = millis();
    meta = allocMeta(s_job_hex);
    *meta = local;
    return meta;
  }
  Fetch got = fetchPlanespotters(s_job_hex, &local);
  if (got == Fetch::Cancelled) {
    finishJob(JobEnd::SoftFail);
    return nullptr;
  }
  if (got == Fetch::NetFail && !nextNetFailGivesUp()) {
    // Network blip — retry soon. Do not cache a miss, or a blip blanks the photo.
    finishNetFail();
    return nullptr;
  }
  if (got == Fetch::NetFail) {
    // Planespotters keeps failing: go on without it (airport-data, then the type
    // photo) and only trust this result for a minute.
    local.partial = true;
  }
  if (got != Fetch::Found) {
    // Second exact source: a new TLS session, so let the last one's buffers go first.
    services::https::drainTlsHeapAfterSession(400);
    if (jobCancelled()) {
      finishJob(JobEnd::SoftFail);
      return nullptr;
    }
    const Fetch ad =
        services::https::heapReadyForPhoto() ? fetchAirportData(s_job_hex, &local) : Fetch::NetFail;
    if (ad == Fetch::Cancelled) {
      finishJob(JobEnd::SoftFail);
      return nullptr;
    }
    if (ad == Fetch::NetFail) {
      local.partial = true;
    }
  }
  local.resolved = true;
  local.resolved_ms = millis();
  meta = allocMeta(s_job_hex);
  *meta = local;
  return meta;
}

void photoJob() {
  s_job_running = true;
  s_job_queued = false;

  if (!selectionMatches(s_job_callsign, s_job_generation) || s_job_hex[0] == '\0') {
    finishJob(JobEnd::SoftFail);
    return;
  }

  if (!services::https::heapReadyForPhoto()) {
    // Route enrich often holds TLS right when detail opens — wait briefly.
    services::https::drainTlsHeapAfterSession(700);
    if (!selectionMatches(s_job_callsign, s_job_generation)) {
      finishJob(JobEnd::SoftFail);
      return;
    }
    if (!services::https::heapReadyForPhoto()) {
      static unsigned long s_last_heap_log_ms = 0;
      const unsigned long now = millis();
      if (static_cast<long>(now - s_last_heap_log_ms) >= 2000) {
        s_last_heap_log_ms = now;
        Serial.printf("[photo] defer: heap low free=%u max_blk=%u\n", ESP.getFreeHeap(),
                      ESP.getMaxAllocHeap());
      }
      finishJob(JobEnd::HeapFail);
      return;
    }
  }

  services::https::ScopedLock tls(config::kAircraftPhotoTimeoutMs + 1000);
  if (!tls.held()) {
    Serial.println("[photo] defer: https busy");
    finishJob(JobEnd::SoftFail);
    return;
  }
  if (!selectionMatches(s_job_callsign, s_job_generation)) {
    finishJob(JobEnd::SoftFail);
    return;
  }

  MetaEntry* meta = resolveExact();
  if (meta == nullptr) {
    return;  // finished inside
  }
  if (!selectionMatches(s_job_callsign, s_job_generation)) {
    finishJob(JobEnd::SoftFail);
    return;
  }

  // The exact airframe's photo, else the Wikipedia photo of its type (flash table).
  char src_url[kMaxSourceUrl];
  const char* credit = nullptr;
  const bool exact = exactImageUrl(meta, src_url, sizeof(src_url));
  if (exact) {
    credit = meta->photographer;
  } else if (!meta->type_broken && typePhotoUrl(s_job_type, src_url, sizeof(src_url))) {
    credit = kTypePhotoCredit;
  } else {
    logResult("none", meta->partial ? "(lookup incomplete)" : "");
    clearDecoded();
    finishJob(JobEnd::HardFail);
    return;
  }

  // Already decoded for this selection (e.g. redraw) — skip download.
  if (decodedMatches(s_job_callsign, s_job_hex)) {
    finishJob(JobEnd::Ok);
    return;
  }

  PsramPayload jpeg;
  const Fetch got = fetchJpeg(src_url, &jpeg, !exact);
  if (got == Fetch::Cancelled) {
    finishJob(JobEnd::SoftFail);
    return;
  }
  if (got == Fetch::NetFail) {
    // Network/proxy blip or scrollaway mid-download — soft so we retry soon.
    finishNetFail();
    return;
  }
  const bool decoded =
      got == Fetch::Found &&
      decodeJpegToFrame(jpeg.data, jpeg.len, s_job_callsign, s_job_hex, credit);
  if (decoded) {
    logResult(exact ? sourceName(meta->source) : "type-photo", "");
    finishJob(JobEnd::Ok);
    services::https::drainTlsHeapAfterSession(200);
    return;
  }
  if (jobCancelled()) {
    finishJob(JobEnd::SoftFail);
    return;
  }
  // This image will not load or decode: move this airframe on to its next image
  // (airport-data's own thumbnail, then the type photo) and requeue in 0.6 s.
  Serial.printf("[photo] %s image unusable (%s): %.90s\n", s_job_hex,
                got == Fetch::Miss ? "HTTP 4xx" : "decode", src_url);
  if (!exact) {
    meta->type_broken = true;
  } else if (meta->source == Source::AirportData && meta->exact_stage == 0) {
    meta->exact_stage = 1;
  } else {
    meta->exact_stage = 2;
  }
  if (knownNothingToShow(meta, s_job_type)) {
    logResult("none", "(images failed)");
    clearDecoded();
    finishJob(JobEnd::HardFail);
  } else {
    finishJob(JobEnd::SoftFail);
  }
  services::https::drainTlsHeapAfterSession(200);
}

bool queuePhotoJob() {
  if (s_wanted_hex[0] == '\0' || s_wanted_callsign[0] == '\0') {
    return false;
  }
  if (s_job_queued || s_job_running) {
    return true;
  }
  if (static_cast<long>(millis() - s_retry_after_ms) < 0) {
    return false;
  }
  // Skip network if we already know there is nothing to show.
  if (knownNothingToShow(findMeta(s_wanted_hex), s_wanted_type)) {
    return false;
  }
  // Skip if already showing this aircraft's photo.
  if (decodedMatches(s_wanted_callsign, s_wanted_hex)) {
    strncpy(s_ready_callsign, s_wanted_callsign, sizeof(s_ready_callsign) - 1);
    s_ready_ok = true;
    s_ready = true;
    return true;
  }

  s_job_generation = s_generation.load();
  strncpy(s_job_callsign, s_wanted_callsign, sizeof(s_job_callsign) - 1);
  strncpy(s_job_hex, s_wanted_hex, sizeof(s_job_hex) - 1);
  strncpy(s_job_type, s_wanted_type, sizeof(s_job_type) - 1);
  s_job_queued = true;
  if (!services::adsb::queueBackgroundJob(&photoJob)) {
    s_job_queued = false;
    return false;
  }
  return true;
}

}  // namespace

void init() {}

void onFlightDetailSelected(const char* callsign, const char* hex, bool immediate,
                            const char* icao_type) {
  if (icao_type != nullptr) {
    strncpy(s_wanted_type, icao_type, sizeof(s_wanted_type) - 1);
    s_wanted_type[sizeof(s_wanted_type) - 1] = '\0';
  } else {
    s_wanted_type[0] = '\0';
  }
  char norm_hex[7] = {};
  if (hex != nullptr) {
    strncpy(norm_hex, hex, sizeof(norm_hex) - 1);
    normalizeHex(norm_hex, sizeof(norm_hex));
  }

  const bool same = callsign != nullptr && callsign[0] != '\0' &&
                    strcmp(callsign, s_wanted_callsign) == 0 &&
                    strcmp(norm_hex, s_wanted_hex) == 0;

  if (!same) {
    ++s_generation;
    s_ready = false;
    s_ready_ok = false;
    s_ready_callsign[0] = '\0';
    s_retry_after_ms = 0;
    s_hard_done_generation = 0;
    // Drop pixels for a different aircraft so scrollaway never shows a stale frame.
    // Compare the hex too: two planes can share a callsign (flight-school callsigns),
    // and the second one used to show the first one's photo.
    {
      DecodedLock lock;
      if (!(s_decoded.valid && callsign != nullptr &&
            strcmp(s_decoded.callsign, callsign) == 0 &&
            strcmp(s_decoded.hex, norm_hex) == 0)) {
        clearDecodedLocked();
      }
    }
  }

  if (callsign == nullptr || callsign[0] == '\0') {
    s_wanted_callsign[0] = '\0';
    s_wanted_hex[0] = '\0';
    s_debounce_pending = false;
    return;
  }

  strncpy(s_wanted_callsign, callsign, sizeof(s_wanted_callsign) - 1);
  strncpy(s_wanted_hex, norm_hex, sizeof(s_wanted_hex) - 1);

  if (norm_hex[0] == '\0') {
    s_debounce_pending = false;
    return;
  }

  if (immediate) {
    s_debounce_pending = false;
    queuePhotoJob();
    return;
  }

  strncpy(s_debounce_callsign, callsign, sizeof(s_debounce_callsign) - 1);
  strncpy(s_debounce_hex, norm_hex, sizeof(s_debounce_hex) - 1);
  s_debounce_due_ms = millis() + config::kAircraftPhotoDebounceMs;
  s_debounce_pending = true;
}

void tickDebounce(unsigned long now_ms) {
  if (!s_debounce_pending) {
    // Retry queue if a prior attempt failed while ADS-B worker was busy.
    if (!s_job_queued && !s_job_running && s_wanted_hex[0] != '\0' &&
        static_cast<long>(now_ms - s_retry_after_ms.load()) >= 0 &&
        !decodedMatches(s_wanted_callsign, s_wanted_hex)) {
      if (!knownNothingToShow(findMeta(s_wanted_hex), s_wanted_type)) {
        queuePhotoJob();
      }
    }
    return;
  }
  if (static_cast<long>(now_ms - s_debounce_due_ms) < 0) {
    return;
  }
  s_debounce_pending = false;
  if (strcmp(s_debounce_callsign, s_wanted_callsign) != 0) {
    return;
  }
  queuePhotoJob();
}

void cancel() {
  ++s_generation;
  s_wanted_callsign[0] = '\0';
  s_wanted_hex[0] = '\0';
  s_debounce_pending = false;
  s_job_queued = false;
  s_retry_after_ms = 0;
  s_ready = false;
  s_ready_ok = false;
  s_ready_callsign[0] = '\0';
  s_hard_done_generation = 0;
  clearDecoded();
}

bool ready() { return s_ready; }

bool consume(bool* needs_redraw) {
  if (!s_ready) {
    return false;
  }
  s_ready = false;
  const bool match = selectionMatches(s_ready_callsign, s_generation.load()) ||
                     (s_wanted_callsign[0] != '\0' &&
                      strcmp(s_ready_callsign, s_wanted_callsign) == 0);
  if (needs_redraw != nullptr) {
    *needs_redraw = match && s_ready_ok && decodedValid();
  }
  return match;
}

bool inFlight(const char* callsign) {
  if (callsign == nullptr || callsign[0] == '\0') {
    return false;
  }
  if (strcmp(callsign, s_wanted_callsign) != 0) {
    return false;
  }
  return s_debounce_pending || s_job_queued || s_job_running;
}

bool settled(const char* callsign) {
  if (callsign == nullptr || callsign[0] == '\0') {
    return true;
  }
  if (strcmp(callsign, s_wanted_callsign) != 0) {
    return false;
  }
  // Empty hex: nothing to fetch.
  if (s_wanted_hex[0] == '\0') {
    return true;
  }
  if (s_debounce_pending || s_job_queued || s_job_running) {
    return false;
  }
  if (decodedMatches(callsign, s_wanted_hex)) {
    return true;
  }
  if (knownNothingToShow(findMeta(s_wanted_hex), s_wanted_type)) {
    return true;
  }
  const uint32_t hard_done = s_hard_done_generation.load();
  if (hard_done == s_generation.load() && hard_done != 0) {
    return true;
  }
  // Soft/heap retry cooldown still pending, or never finished a terminal outcome.
  return false;
}

int imageHeight(const char* callsign) {
  DecodedLock lock;
  if (callsign == nullptr || !s_decoded.valid ||
      strcmp(s_decoded.callsign, callsign) != 0) {
    return 0;
  }
  return s_decoded.h;
}

const char* photographer(const char* callsign) {
  // Copied under the lock into a loop-owned buffer: the worker may replace the
  // decoded photo (and its credit) at any time.
  static char s_credit[kMaxPhotographer] = {};
  DecodedLock lock;
  if (callsign == nullptr || !s_decoded.valid ||
      strcmp(s_decoded.callsign, callsign) != 0) {
    return "";
  }
  strncpy(s_credit, s_decoded.photographer, sizeof(s_credit) - 1);
  s_credit[sizeof(s_credit) - 1] = '\0';
  return s_credit;
}

bool draw(PlaneGfx& gfx, const char* callsign, int16_t center_x, int16_t y) {
  DecodedLock lock;  // the worker cannot free or swap the pixels mid-blit
  if (callsign == nullptr || !s_decoded.valid || s_decoded.pixels == nullptr ||
      strcmp(s_decoded.callsign, callsign) != 0) {
    return false;
  }
  const int16_t x = static_cast<int16_t>(center_x - s_decoded.w / 2);
  gfx.draw16bitRGBBitmap(x, y, s_decoded.pixels, static_cast<int16_t>(s_decoded.w),
                         static_cast<int16_t>(s_decoded.h));
  return true;
}

void releaseBuffers() {
  clearDecoded();
  s_ready = false;
  s_ready_ok = false;
  s_ready_callsign[0] = '\0';
}

}  // namespace services::photo
