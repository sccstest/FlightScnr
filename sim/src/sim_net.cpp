// Wi-Fi and HTTP(S) for the simulator. Requests go out through the PC's network
// with WinHTTP (system TLS), so the firmware's real adsb.fi / weather / route /
// photo code runs against the live services.
// Windows headers first: Arduino.h's INPUT/OUTPUT macros break winuser.h.
// (winsock2 must come before windows.h)
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winhttp.h>
#undef INADDR_NONE

#include <HTTPClient.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>

#include <cmath>
#include <mutex>
#include <string>
#include <vector>

#include "config.h"
#include "services/map_center.h"

WiFiClass WiFi;

// ---------------------------------------------------------------------------
// Fault injection, to exercise the firmware's offline handling:
//   --offline            Wi-Fi down and every HTTP request fails, for the whole run
//   --wifi-down A[:B]    WiFi.status() reports disconnected from A s to B s (B omitted = forever)
//   --feed-down A[:B]    Wi-Fi stays up but every HTTP request fails from A s to B s
//   --slow-net MS[:PCT[:A[:B]]]  every HTTP request first waits MS ms (a slow uplink),
//                        then PCT % of them time out (random), from A s to B s
//   --fail-host TEXT     every HTTP request whose URL contains TEXT fails (repeatable),
//                        e.g. planespotters or adsbdb, to test the flight detail page
// FLIGHTSCNR_SIM_OFFLINE=1 in the environment is the same as --offline.
// Times are seconds since the simulator started (the --tap/--shot clock).
// Read from the process command line here so sim_main.cpp needs no changes.
// ---------------------------------------------------------------------------
namespace {

struct FaultWindow {
  double from_s = -1;  // <0: never
  double to_s = -1;    // <0: until exit
  bool active(double now_s) const {
    return from_s >= 0 && now_s >= from_s && (to_s < 0 || now_s < to_s);
  }
};

struct NetFaults {
  FaultWindow wifi;
  FaultWindow http;
  FaultWindow slow;       // --slow-net window
  int slow_ms = 0;        // stall before each request
  int slow_fail_pct = 0;  // share of slow requests that then time out
  std::vector<std::string> fail_hosts;
};

void parseWindow(const char* v, FaultWindow* w) {
  double a = 0, b = -1;
  const int n = sscanf(v, "%lf:%lf", &a, &b);
  if (n >= 1) {
    w->from_s = a;
    w->to_s = n == 2 ? b : -1;
  }
}

const NetFaults& netFaults() {
  static NetFaults f = [] {
    NetFaults out;
    const char* env = getenv("FLIGHTSCNR_SIM_OFFLINE");
    bool offline = env != nullptr && env[0] != '\0' && env[0] != '0';
    for (int i = 1; i < __argc; ++i) {
      const char* next = i + 1 < __argc ? __argv[i + 1] : nullptr;
      if (strcmp(__argv[i], "--offline") == 0) {
        offline = true;
      } else if (strcmp(__argv[i], "--wifi-down") == 0 && next != nullptr) {
        parseWindow(next, &out.wifi);
      } else if (strcmp(__argv[i], "--feed-down") == 0 && next != nullptr) {
        parseWindow(next, &out.http);
      } else if (strcmp(__argv[i], "--slow-net") == 0 && next != nullptr) {
        int ms = 0, pct = 0;
        double a = 0, b = -1;
        const int n = sscanf(next, "%d:%d:%lf:%lf", &ms, &pct, &a, &b);
        if (n >= 1) {
          out.slow_ms = ms < 0 ? 0 : ms;
          out.slow_fail_pct = n >= 2 ? (pct < 0 ? 0 : pct > 100 ? 100 : pct) : 0;
          out.slow.from_s = n >= 3 ? a : 0;
          out.slow.to_s = n >= 4 ? b : -1;
        }
      } else if (strcmp(__argv[i], "--fail-host") == 0 && next != nullptr) {
        out.fail_hosts.emplace_back(next);
      }
    }
    if (offline) {
      out.wifi.from_s = 0;
      out.wifi.to_s = -1;
    }
    if (out.wifi.from_s >= 0 || out.http.from_s >= 0) {
      printf("[sim] fault injection: wifi-down %.0f..%.0f s, feed-down %.0f..%.0f s (-1 = off/forever)\n",
             out.wifi.from_s, out.wifi.to_s, out.http.from_s, out.http.to_s);
    }
    if (out.slow.from_s >= 0) {
      printf("[sim] slow network: +%d ms per request, %d%% time out, %.0f..%.0f s\n",
             out.slow_ms, out.slow_fail_pct, out.slow.from_s, out.slow.to_s);
    }
    for (const std::string& h : out.fail_hosts) {
      printf("[sim] failing every request to *%s*\n", h.c_str());
    }
    return out;
  }();
  return f;
}

double simNowS() { return static_cast<double>(millis()) / 1000.0; }

}  // namespace

// ---------------------------------------------------------------------------
// Fake aircraft (TEMPORARY test aid for the notable-aircraft alarm; sim only):
//   --fake-plane SEC:TYPE:CALLSIGN:REG[:MIL[:BEARING[:MILES[:HEADING[:KNOTS[:HEX[:SQUAWK[:VRATE[:ROUTE[:TURN[:ALT]]]]]]]]]]]
// From SEC seconds on, every adsb.fi response gets one extra aircraft that starts
// MILES (default 15) from home on BEARING (default 270, i.e. west of home) and flies
// HEADING (default 90) at KNOTS (default 240), offset 1 mi to the right of a direct
// line, at ALT feet (default 6500; GND = on the ground). MIL=1 sets dbFlags military. SQUAWK (default 4512) can be 7700 to
// test the emergency alert. VRATE (default 0) is baro_rate in ft/min (climb arrows on
// tags). ROUTE "KTPA-KJFK" sends orig_icao / dest_icao, as some feeds do (route on
// tags without a lookup). TURN (degrees per second, default 0; negative = left)
// makes it fly a steady circle, so its heading changes over time. Repeat the flag for
// more planes.
// Example: --fake-plane 5:P3:NOAA42:N42RF
// ---------------------------------------------------------------------------
namespace {

struct FakePlane {
  double at_s = 0;
  char type[8] = "";
  char callsign[12] = "";
  char reg[16] = "";
  int mil = 0;
  double bearing = 270, miles = 15, heading = 90, knots = 240;
  double turn_dps = 0;
  char hex[8] = "";
  char squawk[8] = "4512";
  int vrate = 0;
  char orig[8] = "";
  char dest[8] = "";
  char alt[16] = "6500";  ///< alt_baro as JSON: feet, or the string "ground"
};

const std::vector<FakePlane>& fakePlanes() {
  static std::vector<FakePlane> planes = [] {
    std::vector<FakePlane> out;
    for (int i = 1; i + 1 < __argc; ++i) {
      if (strcmp(__argv[i], "--fake-plane") != 0) continue;
      FakePlane p;
      std::string spec = __argv[i + 1];
      std::vector<std::string> f;
      size_t start = 0;
      while (true) {
        const size_t c = spec.find(':', start);
        f.push_back(spec.substr(start, c == std::string::npos ? std::string::npos : c - start));
        if (c == std::string::npos) break;
        start = c + 1;
      }
      if (f.size() < 4) continue;
      p.at_s = atof(f[0].c_str());
      snprintf(p.type, sizeof(p.type), "%s", f[1].c_str());
      snprintf(p.callsign, sizeof(p.callsign), "%s", f[2].c_str());
      snprintf(p.reg, sizeof(p.reg), "%s", f[3].c_str());
      if (f.size() > 4) p.mil = atoi(f[4].c_str());
      if (f.size() > 5) p.bearing = atof(f[5].c_str());
      if (f.size() > 6) p.miles = atof(f[6].c_str());
      if (f.size() > 7) p.heading = atof(f[7].c_str());
      if (f.size() > 8) p.knots = atof(f[8].c_str());
      if (f.size() > 9 && f[9].size() == 6) {
        snprintf(p.hex, sizeof(p.hex), "%s", f[9].c_str());  // real airframe: gets its photo
      } else {
        snprintf(p.hex, sizeof(p.hex), "%06x", 0xfa0000u + static_cast<unsigned>(out.size()));
      }
      if (f.size() > 10 && !f[10].empty()) {
        snprintf(p.squawk, sizeof(p.squawk), "%s", f[10].c_str());
      }
      if (f.size() > 11 && !f[11].empty()) p.vrate = atoi(f[11].c_str());
      if (f.size() > 12) {
        const size_t dash = f[12].find('-');
        if (dash != std::string::npos) {
          snprintf(p.orig, sizeof(p.orig), "%s", f[12].substr(0, dash).c_str());
          snprintf(p.dest, sizeof(p.dest), "%s", f[12].substr(dash + 1).c_str());
        }
      }
      if (f.size() > 13) p.turn_dps = atof(f[13].c_str());
      if (f.size() > 14 && !f[14].empty()) {
        if (f[14] == "GND" || f[14] == "gnd" || f[14] == "ground") {
          snprintf(p.alt, sizeof(p.alt), "\"ground\"");
        } else {
          snprintf(p.alt, sizeof(p.alt), "%d", atoi(f[14].c_str()));
        }
      }
      printf("[sim] fake plane %s %s %s from %.0f s: %.0f mi at %.0f deg, hdg %.0f, %.0f kt\n",
             p.type, p.callsign, p.reg, p.at_s, p.miles, p.bearing, p.heading, p.knots);
      out.push_back(p);
    }
    return out;
  }();
  return planes;
}

void injectFakePlanes(const std::string& url, std::vector<uint8_t>* body) {
  const auto& planes = fakePlanes();
  if (planes.empty() || url.find(FLIGHTSCNR_ADSB_HOST) == std::string::npos) return;
  std::string s(body->begin(), body->end());
  const size_t ac = s.find("\"ac\":[");
  if (ac == std::string::npos) return;
  const double now = static_cast<double>(millis()) / 1000.0;
  const double home_lat = services::map_center::latitude();
  const double home_lon = services::map_center::longitude();
  const double kDeg = 3.14159265358979 / 180.0;
  std::string extra;
  for (const FakePlane& p : planes) {
    if (now < p.at_s) continue;
    const double t = now - p.at_s;
    const double speed_mi_s = p.knots * 1.15078 / 3600.0;
    // Start point, nudged 1 mi to the right of the heading so it passes near, not over.
    double e = p.miles * sin(p.bearing * kDeg) + cos(p.heading * kDeg) * 1.0;
    double n = p.miles * cos(p.bearing * kDeg) - sin(p.heading * kDeg) * 1.0;
    double hdg = p.heading;
    if (fabs(p.turn_dps) < 1e-6) {
      e += speed_mi_s * t * sin(p.heading * kDeg);
      n += speed_mi_s * t * cos(p.heading * kDeg);
    } else {
      // Steady turn: heading h0 + w t, radius v / w.
      const double w = p.turn_dps * kDeg;
      const double r = speed_mi_s / w;
      const double h0 = p.heading * kDeg;
      e += r * (cos(h0) - cos(h0 + w * t));
      n += r * (sin(h0 + w * t) - sin(h0));
      hdg = fmod(p.heading + p.turn_dps * t, 360.0);
      if (hdg < 0) hdg += 360.0;
    }
    const double lat = home_lat + n / 69.0;
    const double lon = home_lon + e / (69.0 * cos(home_lat * kDeg));
    char route[48] = "";
    if (p.orig[0] != '\0' && p.dest[0] != '\0') {
      snprintf(route, sizeof(route), "\"orig_icao\":\"%s\",\"dest_icao\":\"%s\",", p.orig, p.dest);
    }
    char obj[640];
    snprintf(obj, sizeof(obj),
             "{\"hex\":\"%s\",\"flight\":\"%-8s\",\"r\":\"%s\",\"t\":\"%s\",\"dbFlags\":%d,"
             "\"alt_baro\":%s,\"gs\":%.1f,\"track\":%.1f,\"true_heading\":%.1f,"
             "\"category\":\"A5\",\"squawk\":\"%s\",\"lat\":%.6f,\"lon\":%.6f,%s"
             "\"baro_rate\":%d},",
             p.hex, p.callsign, p.reg, p.type, p.mil ? 1 : 0, p.alt, p.knots, hdg, hdg,
             p.squawk, lat, lon, route, p.vrate);
    extra += obj;
  }
  if (extra.empty()) return;
  const size_t at = ac + 6;
  if (at < s.size() && s[at] == ']') extra.pop_back();  // empty list: no trailing comma
  s.insert(at, extra);
  body->assign(s.begin(), s.end());
}

// ---------------------------------------------------------------------------
// --fake-feed: adsb.fi requests never leave the PC; each is answered with an empty
// aircraft list plus the --fake-plane aircraft. For screenshots with only made-up
// traffic, and to stay clear of adsb.fi's rate limit while other simulators run.
// ---------------------------------------------------------------------------
bool fakeFeed() {
  static const bool on = [] {
    for (int i = 1; i < __argc; ++i) {
      if (strcmp(__argv[i], "--fake-feed") == 0) {
        printf("[sim] fake feed: adsb.fi is not contacted, only --fake-plane traffic\n");
        return true;
      }
    }
    return false;
  }();
  return on;
}

// ---------------------------------------------------------------------------
// --metar "SPEC": aviationweather.gov METAR requests (cloud awareness) never leave the
// PC; each is answered with one made-up station at the radar center. SPEC is a few
// METAR-style groups separated by spaces:
//   FEW030 SCT045 BKN012 OVC020 VV002   cloud layers (base in hundreds of ft)
//   CLR / SKC                           no clouds
//   10SM 3SM 1/2SM P6SM 9999            visibility (10SM, P6SM and 9999 mean "or more")
//   ELEV:30                             station elevation in metres (default 10)
//   Q1030                               altimeter setting in hPa (default 1013)
//   OLD                                 observed 3 h ago (too old: the sky is unknown)
//   NONE                                no station in range (Open-Meteo fallback)
// Example: --metar "OVC012 3SM"   --metar "BKN008 OVC015 1/2SM"   --metar "CLR 10SM"
// ---------------------------------------------------------------------------
const char* metarSpec() {
  static const char* spec = []() -> const char* {
    for (int i = 1; i + 1 < __argc; ++i) {
      if (strcmp(__argv[i], "--metar") == 0) {
        printf("[sim] METAR override: \"%s\"\n", __argv[i + 1]);
        return __argv[i + 1];
      }
    }
    return nullptr;
  }();
  return spec;
}

std::string fakeMetarJson() {
  const std::string spec = metarSpec();
  std::string clouds;
  std::string visib = "\"10+\"";
  int elev_m = 10;
  double altim = 1013.0;
  long long obs = static_cast<long long>(time(nullptr)) - 600;
  size_t start = 0;
  while (start < spec.size()) {
    size_t end = spec.find(' ', start);
    if (end == std::string::npos) end = spec.size();
    const std::string t = spec.substr(start, end - start);
    start = end + 1;
    if (t.empty()) continue;
    if (t == "NONE") return "[]";
    if (t == "OLD") {
      obs -= 3 * 3600;
    } else if (t == "CLR" || t == "SKC") {
      clouds.clear();
    } else if (t.rfind("ELEV:", 0) == 0) {
      elev_m = atoi(t.c_str() + 5);
    } else if (t.size() >= 5 && t[0] == 'Q') {
      altim = atof(t.c_str() + 1);
    } else if (t == "9999" || t == "P6SM") {
      visib = "\"6+\"";
    } else if (t.size() > 2 && t.compare(t.size() - 2, 2, "SM") == 0) {
      const std::string v = t.substr(0, t.size() - 2);
      visib = v == "10" ? "\"10+\"" : (v.find('/') != std::string::npos ? "\"" + v + "\"" : v);
    } else if (t.rfind("VV", 0) == 0 || t.size() == 6) {
      const bool vv = t.rfind("VV", 0) == 0;
      const std::string cover = vv ? "OVX" : t.substr(0, 3);
      const int base = atoi(t.c_str() + (vv ? 2 : 3)) * 100;
      char layer[64];
      snprintf(layer, sizeof(layer), "%s{\"cover\":\"%s\",\"base\":%d}",
               clouds.empty() ? "" : ",", cover.c_str(), base);
      clouds += layer;
    }
  }
  char head[256];
  snprintf(head, sizeof(head),
           "[{\"icaoId\":\"KSIM\",\"obsTime\":%lld,\"visib\":%s,\"altim\":%.1f,\"elev\":%d,"
           "\"lat\":%.4f,\"lon\":%.4f,\"name\":\"Simulator\",\"clouds\":[",
           obs, visib.c_str(), altim, elev_m, services::map_center::latitude(),
           services::map_center::longitude());
  return std::string(head) + clouds + "]}]";
}

}  // namespace

bool simWifiDown() { return netFaults().wifi.active(simNowS()); }
bool simHttpDown() {
  const double now = simNowS();
  return netFaults().wifi.active(now) || netFaults().http.active(now);
}

// ---------------------------------------------------------------------------
// WiFiClient: a buffer the HTTP response body is served from.
// ---------------------------------------------------------------------------
void WiFiClient::simLoad(std::vector<uint8_t>&& body) {
  buf_ = std::move(body);
  pos_ = 0;
  open_ = true;
}
int WiFiClient::available() { return static_cast<int>(buf_.size() - pos_); }
int WiFiClient::read() { return pos_ < buf_.size() ? buf_[pos_++] : -1; }
int WiFiClient::peek() { return pos_ < buf_.size() ? buf_[pos_] : -1; }
int WiFiClient::read(uint8_t* buf, size_t size) {
  const size_t n = std::min(size, buf_.size() - pos_);
  if (n > 0) memcpy(buf, buf_.data() + pos_, n);
  pos_ += n;
  return static_cast<int>(n);
}
size_t WiFiClient::readBytes(char* buffer, size_t length) {
  return static_cast<size_t>(read(reinterpret_cast<uint8_t*>(buffer), length));
}
void WiFiClient::stop() {
  buf_.clear();
  pos_ = 0;
  open_ = false;
}
uint8_t WiFiClient::connected() { return open_ && pos_ < buf_.size() ? 1 : 0; }

// ---------------------------------------------------------------------------
// WiFi
// ---------------------------------------------------------------------------
wl_status_t WiFiClass::status() { return simWifiDown() ? WL_DISCONNECTED : WL_CONNECTED; }
int8_t WiFiClass::RSSI() { return -52; }
String WiFiClass::SSID() { return String("Simulator (PC network)"); }
IPAddress WiFiClass::localIP() { return simWifiDown() ? IPAddress(0, 0, 0, 0) : IPAddress(127, 0, 0, 1); }
uint8_t* WiFiClass::macAddress(uint8_t* mac) {
  const uint8_t m[6] = {0x02, 0x00, 0x00, 0x51, 0x4D, 0x01};
  memcpy(mac, m, 6);
  return mac;
}

int WiFiClass::hostByName(const char* host, IPAddress& out) {
  if (simHttpDown()) return 0;
  static std::once_flag wsa_once;
  std::call_once(wsa_once, [] {
    WSADATA d;
    WSAStartup(MAKEWORD(2, 2), &d);
  });
  addrinfo hints = {};
  hints.ai_family = AF_INET;
  addrinfo* res = nullptr;
  if (getaddrinfo(host, nullptr, &hints, &res) != 0 || res == nullptr) return 0;
  const auto* sin = reinterpret_cast<const sockaddr_in*>(res->ai_addr);
  out = IPAddress(static_cast<uint32_t>(sin->sin_addr.s_addr));
  freeaddrinfo(res);
  return 1;
}

// ---------------------------------------------------------------------------
// HTTPClient over WinHTTP
// ---------------------------------------------------------------------------
namespace {

std::wstring widen(const String& s) {
  if (s.length() == 0) return std::wstring();
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
  std::wstring w(static_cast<size_t>(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n);
  w.resize(static_cast<size_t>(n - 1));
  return w;
}

String narrow(const wchar_t* w, DWORD chars) {
  const int n = WideCharToMultiByte(CP_UTF8, 0, w, static_cast<int>(chars), nullptr, 0, nullptr,
                                    nullptr);
  std::string s(static_cast<size_t>(n), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w, static_cast<int>(chars), &s[0], n, nullptr, nullptr);
  return String(s.c_str());
}

HINTERNET session() {
  static HINTERNET s = WinHttpOpen(L"FlightScnr-sim", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                   WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
  return s;
}

}  // namespace

bool HTTPClient::begin(WiFiClient& client, const String& url) {
  client_ = &client;
  url_ = url;
  size_ = -1;
  headers_.clear();
  resp_headers_.clear();
  return url.startsWith("http://") || url.startsWith("https://");
}

bool HTTPClient::begin(const String& url) { return begin(own_client_, url); }

bool HTTPClient::begin(WiFiClient& client, const String& host, uint16_t port, const String& uri,
                       bool https) {
  String url = https ? "https://" : "http://";
  url += host;
  url += ":";
  url += String(port);
  url += uri;
  return begin(client, url);
}

void HTTPClient::end() {
  headers_.clear();
  size_ = -1;
}

bool HTTPClient::connected() { return client_ != nullptr && client_->connected(); }

void HTTPClient::addHeader(const String& name, const String& value, bool first, bool replace) {
  (void)first;
  if (replace) {
    for (auto& h : headers_) {
      if (h.first.equalsIgnoreCase(name)) {
        h.second = value;
        return;
      }
    }
  }
  headers_.emplace_back(name, value);
}

void HTTPClient::collectHeaders(const char* keys[], size_t count) {
  collect_.clear();
  for (size_t i = 0; i < count; ++i) collect_.emplace_back(keys[i]);
}

String HTTPClient::header(const char* name) {
  for (const auto& h : resp_headers_) {
    if (h.first.equalsIgnoreCase(name)) return h.second;
  }
  return String();
}

bool HTTPClient::hasHeader(const char* name) { return header(name).length() > 0; }

int HTTPClient::GET() { return sendRequest("GET", nullptr, 0); }
int HTTPClient::POST(const String& payload) {
  return sendRequest("POST", reinterpret_cast<const uint8_t*>(payload.c_str()), payload.length());
}
int HTTPClient::POST(const uint8_t* payload, size_t size) { return sendRequest("POST", payload, size); }
int HTTPClient::sendRequest(const char* type, const String& payload) {
  return sendRequest(type, reinterpret_cast<const uint8_t*>(payload.c_str()), payload.length());
}

int HTTPClient::sendRequest(const char* type, const uint8_t* payload, size_t size) {
  if (client_ == nullptr) return HTTPC_ERROR_NO_STREAM;
  client_->stop();
  size_ = -1;
  resp_headers_.clear();
  if (simHttpDown()) {
    // Like a dead uplink: a short stall, then a refused connection.
    delay(300);
    return HTTPC_ERROR_CONNECTION_REFUSED;
  }
  for (const std::string& h : netFaults().fail_hosts) {
    if (strstr(url_.c_str(), h.c_str()) != nullptr) {
      delay(300);
      return HTTPC_ERROR_CONNECTION_REFUSED;
    }
  }
  if (netFaults().slow.active(simNowS())) {
    // A slow, lossy uplink: every request stalls first; some then time out.
    delay(static_cast<unsigned long>(netFaults().slow_ms));
    if (netFaults().slow_fail_pct > 0 &&
        static_cast<int>(esp_random() % 100U) < netFaults().slow_fail_pct) {
      return HTTPC_ERROR_READ_TIMEOUT;
    }
  }

  // Made-up answers that never touch the network (see --fake-feed and --metar).
  const bool metar_override =
      metarSpec() != nullptr && strstr(url_.c_str(), "aviationweather.gov") != nullptr;
  if (metar_override || (fakeFeed() && strstr(url_.c_str(), FLIGHTSCNR_ADSB_HOST) != nullptr)) {
    const std::string json =
        metar_override ? fakeMetarJson()
                       : "{\"ac\":[],\"total\":0,\"now\":" +
                             std::to_string(static_cast<long long>(time(nullptr)) * 1000) + "}";
    std::vector<uint8_t> body(json.begin(), json.end());
    injectFakePlanes(url_.c_str(), &body);
    size_ = static_cast<int>(body.size());
    client_->simLoad(std::move(body));
    return 200;
  }

  const std::wstring wurl = widen(url_);
  URL_COMPONENTS uc = {};
  uc.dwStructSize = sizeof(uc);
  wchar_t host[256] = {};
  wchar_t path[4096] = {};
  uc.lpszHostName = host;
  uc.dwHostNameLength = 255;
  uc.lpszUrlPath = path;
  uc.dwUrlPathLength = 4095;
  wchar_t extra[4096] = {};
  uc.lpszExtraInfo = extra;
  uc.dwExtraInfoLength = 4095;
  if (!WinHttpCrackUrl(wurl.c_str(), 0, 0, &uc)) return HTTPC_ERROR_CONNECTION_REFUSED;
  std::wstring object = std::wstring(path) + extra;
  if (object.empty()) object = L"/";

  HINTERNET s = session();
  if (s == nullptr) return HTTPC_ERROR_CONNECTION_REFUSED;
  const int connect_ms = connect_timeout_ms_ > 0 ? connect_timeout_ms_ : 5000;
  const int io_ms = timeout_ms_ > 0 ? timeout_ms_ : 5000;
  HINTERNET conn = WinHttpConnect(s, host, uc.nPort, 0);
  if (conn == nullptr) return HTTPC_ERROR_CONNECTION_REFUSED;
  const bool https = uc.nScheme == INTERNET_SCHEME_HTTPS;
  const std::wstring verb = widen(String(type));
  HINTERNET req = WinHttpOpenRequest(conn, verb.c_str(), object.c_str(), nullptr,
                                     WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                     https ? WINHTTP_FLAG_SECURE : 0);
  if (req == nullptr) {
    WinHttpCloseHandle(conn);
    return HTTPC_ERROR_CONNECTION_REFUSED;
  }
  WinHttpSetTimeouts(req, connect_ms, connect_ms, io_ms, io_ms);
  if (follow_ == HTTPC_DISABLE_FOLLOW_REDIRECTS) {
    DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof(policy));
  }
  // Ask for an uncompressed body, like the ESP32 HTTPClient does.
  std::wstring hdrs = L"User-Agent: " + widen(user_agent_) + L"\r\nAccept-Encoding: identity\r\n";
  for (const auto& h : headers_) {
    if (h.first.equalsIgnoreCase("User-Agent")) {
      continue;
    }
    hdrs += widen(h.first) + L": " + widen(h.second) + L"\r\n";
  }
  WinHttpAddRequestHeaders(req, hdrs.c_str(), static_cast<DWORD>(-1L),
                           WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);

  const BOOL sent = WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                       const_cast<uint8_t*>(payload), static_cast<DWORD>(size),
                                       static_cast<DWORD>(size), 0);
  if (!sent || !WinHttpReceiveResponse(req, nullptr)) {
    const DWORD err = GetLastError();
    WinHttpCloseHandle(req);
    WinHttpCloseHandle(conn);
    return err == ERROR_WINHTTP_TIMEOUT ? HTTPC_ERROR_READ_TIMEOUT : HTTPC_ERROR_CONNECTION_REFUSED;
  }

  DWORD status = 0;
  DWORD len = sizeof(status);
  WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                      WINHTTP_HEADER_NAME_BY_INDEX, &status, &len, WINHTTP_NO_HEADER_INDEX);

  for (const auto& key : collect_) {
    wchar_t buf[2048];
    DWORD blen = sizeof(buf);
    const std::wstring wkey = widen(key);
    if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CUSTOM, wkey.c_str(), buf, &blen,
                            WINHTTP_NO_HEADER_INDEX)) {
      resp_headers_.emplace_back(key, narrow(buf, blen / sizeof(wchar_t)));
    }
  }

  std::vector<uint8_t> body;
  for (;;) {
    DWORD avail = 0;
    if (!WinHttpQueryDataAvailable(req, &avail) || avail == 0) break;
    const size_t old = body.size();
    body.resize(old + avail);
    DWORD got = 0;
    if (!WinHttpReadData(req, body.data() + old, avail, &got)) {
      body.resize(old);
      break;
    }
    body.resize(old + got);
  }
  WinHttpCloseHandle(req);
  WinHttpCloseHandle(conn);

  injectFakePlanes(url_.c_str(), &body);
  size_ = static_cast<int>(body.size());
  client_->simLoad(std::move(body));
  return static_cast<int>(status);
}

String HTTPClient::getString() {
  if (client_ == nullptr) return String();
  String s;
  const int n = client_->available();
  if (n <= 0) return s;
  std::string tmp(static_cast<size_t>(n), '\0');
  client_->readBytes(&tmp[0], static_cast<size_t>(n));
  s = tmp.c_str();
  return s;
}

int HTTPClient::writeToStream(Stream* stream) {
  if (client_ == nullptr || stream == nullptr) return HTTPC_ERROR_NO_STREAM;
  int total = 0;
  uint8_t buf[1024];
  for (;;) {
    const int n = client_->available();
    if (n <= 0) break;
    const size_t want = static_cast<size_t>(n) < sizeof(buf) ? static_cast<size_t>(n) : sizeof(buf);
    const size_t got = client_->readBytes(buf, want);
    if (got == 0) break;
    if (stream->write(buf, got) != got) return HTTPC_ERROR_STREAM_WRITE;
    total += static_cast<int>(got);
  }
  return total;
}

String HTTPClient::errorToString(int error) {
  switch (error) {
    case HTTPC_ERROR_CONNECTION_REFUSED: return "connection refused";
    case HTTPC_ERROR_NO_STREAM: return "no stream";
    case HTTPC_ERROR_READ_TIMEOUT: return "read Timeout";
    default: return String("error ") + String(error);
  }
}
