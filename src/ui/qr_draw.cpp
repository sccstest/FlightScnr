#include "ui/qr_draw.h"

#include <cstdio>
#include <cstring>

#include <qrcode.h>

#include "config.h"
#include "hardware/display.h"

namespace {

/** Version 3 (29x29): enough for WIFI:nopass + FlightScnr-AP-XXXX or a short URL. */
constexpr uint8_t kQrVersion = 3;
constexpr uint8_t kQuietModules = 4;

bool drawQrPayload(int center_x, int center_y, int module_px, const char* payload) {
  if (payload == nullptr || payload[0] == '\0' || module_px < 1) {
    return false;
  }

  QRCode qr;
  // Version 3 -> ((29*29)+7)/8 = 106 bytes; pad for safety.
  uint8_t modules[128];
  if (sizeof(modules) < qrcode_getBufferSize(kQrVersion)) {
    return false;
  }
  if (qrcode_initText(&qr, modules, kQrVersion, ECC_MEDIUM, payload) != 0) {
    return false;
  }

  const int code_px = static_cast<int>(qr.size) * module_px;
  const int quiet_px = static_cast<int>(kQuietModules) * module_px;
  const int box = code_px + 2 * quiet_px;
  const int box_x = center_x - box / 2;
  const int box_y = center_y - box / 2;

  // White card with softly rounded corners. The radius stays inside the 4-module
  // quiet zone, so scanners still see a clean margin round the finder squares.
  const int rad = quiet_px / 2;
  const uint16_t white = config::kTextOnBlack;
  tft.fillRect(static_cast<int16_t>(box_x + rad), static_cast<int16_t>(box_y),
               static_cast<int16_t>(box - 2 * rad), static_cast<int16_t>(box), white);
  tft.fillRect(static_cast<int16_t>(box_x), static_cast<int16_t>(box_y + rad),
               static_cast<int16_t>(box), static_cast<int16_t>(box - 2 * rad), white);
  const int c0x = box_x + rad;
  const int c1x = box_x + box - 1 - rad;
  const int c0y = box_y + rad;
  const int c1y = box_y + box - 1 - rad;
  tft.fillCircle(static_cast<int16_t>(c0x), static_cast<int16_t>(c0y), static_cast<int16_t>(rad), white);
  tft.fillCircle(static_cast<int16_t>(c1x), static_cast<int16_t>(c0y), static_cast<int16_t>(rad), white);
  tft.fillCircle(static_cast<int16_t>(c0x), static_cast<int16_t>(c1y), static_cast<int16_t>(rad), white);
  tft.fillCircle(static_cast<int16_t>(c1x), static_cast<int16_t>(c1y), static_cast<int16_t>(rad), white);

  const int code_x = box_x + quiet_px;
  const int code_y = box_y + quiet_px;
  for (uint8_t y = 0; y < qr.size; ++y) {
    for (uint8_t x = 0; x < qr.size; ++x) {
      if (!qrcode_getModule(&qr, x, y)) {
        continue;
      }
      tft.fillRect(static_cast<int16_t>(code_x + static_cast<int>(x) * module_px),
                   static_cast<int16_t>(code_y + static_cast<int>(y) * module_px),
                   static_cast<int16_t>(module_px), static_cast<int16_t>(module_px),
                   config::kColorBlack);
    }
  }
  return true;
}

}  // namespace

bool drawWifiJoinQr(int center_x, int center_y, int module_px, const char* ssid) {
  if (ssid == nullptr || ssid[0] == '\0') {
    return false;
  }
  char payload[64];
  const int n = snprintf(payload, sizeof(payload), "WIFI:T:nopass;S:%s;;", ssid);
  if (n <= 0 || static_cast<size_t>(n) >= sizeof(payload)) {
    return false;
  }
  return drawQrPayload(center_x, center_y, module_px, payload);
}

bool drawUrlQr(int center_x, int center_y, int module_px, const char* url) {
  // Version 3 at medium error correction holds 42 bytes: plenty for http://<ip>/.
  if (url == nullptr || strlen(url) > 42) {
    return false;
  }
  return drawQrPayload(center_x, center_y, module_px, url);
}
