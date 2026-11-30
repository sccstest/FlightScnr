#include <ArduinoJson.h>
#include <unity.h>

#include <cstring>

#include "services/ceiling_parse.h"

using namespace services::ceiling;

namespace {

constexpr int64_t kNow = 1795995300 + 600;  // 10 min after the sample reports

// Shaped like aviationweather.gov /api/data/metar?bbox=...&format=json (trimmed).
const char* kBbox =
    "[{\"icaoId\":\"K6A2\",\"obsTime\":1795995300,\"visib\":4,\"altim\":1010.2,"
    "\"rawOb\":\"METAR K6A2 292335Z AUTO 17012G19KT 4SM 15/14 A2983\","
    "\"lat\":33.227,\"lon\":-84.275,\"elev\":290},"
    "{\"icaoId\":\"KCCO\",\"obsTime\":1795995300,\"visib\":\"10+\",\"altim\":1009.2,"
    "\"lat\":33.3107,\"lon\":-84.7713,\"elev\":290,\"cover\":\"OVC\","
    "\"clouds\":[{\"cover\":\"OVC\",\"base\":1100}]},"
    "{\"icaoId\":\"KHMP\",\"obsTime\":1795995300,\"visib\":7,\"altim\":1009.6,"
    "\"lat\":33.3916,\"lon\":-84.3312,\"elev\":263,\"cover\":\"OVC\","
    "\"clouds\":[{\"cover\":\"FEW\",\"base\":600},{\"cover\":\"BKN\",\"base\":1000},"
    "{\"cover\":\"OVC\",\"base\":1300}]},"
    "{\"icaoId\":\"KOLD\",\"obsTime\":1795980000,\"visib\":10,\"lat\":33.30,\"lon\":-84.40,"
    "\"elev\":250,\"clouds\":[{\"cover\":\"OVC\",\"base\":200}]}]";

bool parseDoc(const char* json, JsonDocument* doc) {
  JsonDocument filter;
  buildMetarFilter(filter);
  const DeserializationError err =
      deserializeJson(*doc, json, DeserializationOption::Filter(filter));
  TEST_ASSERT_EQUAL_MESSAGE(DeserializationError::Ok, err.code(), err.c_str());
  return true;
}

}  // namespace

void setUp(void) {}
void tearDown(void) {}

void test_cover_codes(void) {
  TEST_ASSERT_EQUAL(static_cast<int>(Cover::Few), static_cast<int>(coverFromCode("FEW")));
  TEST_ASSERT_EQUAL(static_cast<int>(Cover::Overcast), static_cast<int>(coverFromCode("OVC")));
  TEST_ASSERT_EQUAL(static_cast<int>(Cover::Obscured), static_cast<int>(coverFromCode("OVX")));
  TEST_ASSERT_EQUAL(static_cast<int>(Cover::Clear), static_cast<int>(coverFromCode("CAVOK")));
  TEST_ASSERT_EQUAL(static_cast<int>(Cover::Unknown), static_cast<int>(coverFromCode("XYZ")));
  TEST_ASSERT_EQUAL(static_cast<int>(Cover::Unknown), static_cast<int>(coverFromCode(nullptr)));
}

void test_visibility_forms(void) {
  JsonDocument doc;
  deserializeJson(doc, "[7, \"10+\", \"6+\", \"1/2\", \"1 1/2\", 0.25, \"junk\", null]");
  bool plus = false;
  TEST_ASSERT_FLOAT_WITHIN(0.001f, 7.0f, parseVisibility(doc[0], &plus));
  TEST_ASSERT_FALSE(plus);
  TEST_ASSERT_FLOAT_WITHIN(0.001f, 10.0f, parseVisibility(doc[1], &plus));
  TEST_ASSERT_TRUE(plus);
  TEST_ASSERT_FLOAT_WITHIN(0.001f, 6.0f, parseVisibility(doc[2], &plus));
  TEST_ASSERT_TRUE(plus);
  TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.5f, parseVisibility(doc[3], &plus));
  TEST_ASSERT_FALSE(plus);
  TEST_ASSERT_FLOAT_WITHIN(0.001f, 1.5f, parseVisibility(doc[4], &plus));
  TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.25f, parseVisibility(doc[5], &plus));
  TEST_ASSERT_FLOAT_WITHIN(0.001f, -1.0f, parseVisibility(doc[6], &plus));
  TEST_ASSERT_FLOAT_WITHIN(0.001f, -1.0f, parseVisibility(doc[7], &plus));
}

void test_entry_ceiling_is_lowest_broken_or_overcast(void) {
  JsonDocument doc;
  parseDoc(kBbox, &doc);
  SkyReport r;
  TEST_ASSERT_TRUE(parseMetarEntry(doc[2].as<JsonObjectConst>(), &r));
  TEST_ASSERT_EQUAL_STRING("KHMP", r.station);
  TEST_ASSERT_EQUAL(1000, r.ceiling_ft);  // BKN010 under OVC013, above FEW006
  TEST_ASSERT_EQUAL(static_cast<int>(Cover::Broken), static_cast<int>(r.cover));
  TEST_ASSERT_FLOAT_WITHIN(0.01f, 7.0f, r.vis_mi);
  TEST_ASSERT_FLOAT_WITHIN(1.0f, 263.0f * 3.28084f, r.elev_ft);
  TEST_ASSERT_FLOAT_WITHIN(0.01f, 1009.6f, r.altim_hpa);
  TEST_ASSERT_EQUAL_INT64(1795995300, r.obs_epoch);
}

void test_entry_without_cloud_field_is_unknown_cover(void) {
  JsonDocument doc;
  parseDoc(kBbox, &doc);
  SkyReport r;
  TEST_ASSERT_TRUE(parseMetarEntry(doc[0].as<JsonObjectConst>(), &r));  // has visibility
  TEST_ASSERT_EQUAL(static_cast<int>(Cover::Unknown), static_cast<int>(r.cover));
  TEST_ASSERT_EQUAL(-1, r.ceiling_ft);
}

void test_clear_and_few_have_no_ceiling(void) {
  JsonDocument doc;
  deserializeJson(doc,
                  "[{\"icaoId\":\"EGLL\",\"visib\":\"6+\",\"clouds\":[],\"elev\":26},"
                  "{\"icaoId\":\"EGKK\",\"visib\":4.97,\"clouds\":[{\"cover\":\"FEW\",\"base\":1400},"
                  "{\"cover\":\"SCT\",\"base\":3000}]}]");
  SkyReport r;
  TEST_ASSERT_TRUE(parseMetarEntry(doc[0].as<JsonObjectConst>(), &r));
  TEST_ASSERT_EQUAL(static_cast<int>(Cover::Clear), static_cast<int>(r.cover));
  TEST_ASSERT_EQUAL(-1, r.ceiling_ft);
  TEST_ASSERT_TRUE(r.vis_plus);
  TEST_ASSERT_TRUE(parseMetarEntry(doc[1].as<JsonObjectConst>(), &r));
  TEST_ASSERT_EQUAL(static_cast<int>(Cover::Scattered), static_cast<int>(r.cover));
  TEST_ASSERT_EQUAL(3000, r.base_ft);
  TEST_ASSERT_EQUAL(-1, r.ceiling_ft);
}

void test_pick_nearest_fresh_station_with_clouds(void) {
  JsonDocument doc;
  parseDoc(kBbox, &doc);
  SkyReport r;
  // Center near K6A2 (no cloud field) and KOLD (4+ h old): KHMP wins.
  TEST_ASSERT_TRUE(pickMetar(doc, 33.25, -84.30, kNow, &r));
  TEST_ASSERT_EQUAL_STRING("KHMP", r.station);
  // Center by KCCO.
  TEST_ASSERT_TRUE(pickMetar(doc, 33.31, -84.77, kNow, &r));
  TEST_ASSERT_EQUAL_STRING("KCCO", r.station);
  TEST_ASSERT_EQUAL(1100, r.ceiling_ft);
}

void test_pick_with_unset_clock_accepts_old_report(void) {
  JsonDocument doc;
  parseDoc(kBbox, &doc);
  SkyReport r;
  TEST_ASSERT_TRUE(pickMetar(doc, 33.30, -84.40, 0, &r));
  TEST_ASSERT_EQUAL_STRING("KOLD", r.station);
}

void test_pick_empty_array(void) {
  JsonDocument doc;
  deserializeJson(doc, "[]");
  SkyReport r;
  TEST_ASSERT_FALSE(pickMetar(doc, 0, 0, kNow, &r));
  TEST_ASSERT_FALSE(r.valid);
}

void test_fresh(void) {
  SkyReport r;
  TEST_ASSERT_FALSE(reportFresh(r, kNow));
  r.valid = true;
  r.obs_epoch = kNow - 3600;
  TEST_ASSERT_TRUE(reportFresh(r, kNow));
  r.obs_epoch = kNow - 3 * 3600;
  TEST_ASSERT_FALSE(reportFresh(r, kNow));
  TEST_ASSERT_TRUE(reportFresh(r, 0));  // clock not set: no age check
}

void test_hidden_above_ceiling(void) {
  SkyReport r;
  r.valid = true;
  r.cover = Cover::Overcast;
  r.ceiling_ft = 1200;
  r.elev_ft = 50;
  r.altim_hpa = 1013.25f;
  TEST_ASSERT_FALSE(planeHidden(r, 1000, 2.0f));
  TEST_ASSERT_FALSE(planeHidden(r, 1250, 2.0f));  // 1,200 ft above the field
  TEST_ASSERT_TRUE(planeHidden(r, 1300, 2.0f));
  TEST_ASSERT_TRUE(planeHidden(r, 35000, 20.0f));
}

void test_altimeter_correction(void) {
  SkyReport r;
  r.valid = true;
  r.ceiling_ft = 1000;
  r.elev_ft = 0;
  r.altim_hpa = 1033.25f;  // +20 hPa: indicated is ~540 ft above pressure altitude
  TEST_ASSERT_TRUE(planeHidden(r, 600, 1.0f));
  r.altim_hpa = 0.0f;  // not reported: no correction
  TEST_ASSERT_FALSE(planeHidden(r, 600, 1.0f));
}

void test_hidden_beyond_low_visibility(void) {
  SkyReport r;
  r.valid = true;
  r.cover = Cover::Clear;
  r.vis_mi = 0.5f;
  TEST_ASSERT_FALSE(planeHidden(r, 1000, 0.3f));  // slant ~0.36 mi
  TEST_ASSERT_TRUE(planeHidden(r, 1000, 1.0f));
  r.vis_mi = 3.0f;  // not low: distance does not matter
  TEST_ASSERT_FALSE(planeHidden(r, 1000, 8.0f));
  SkyReport none;
  TEST_ASSERT_FALSE(planeHidden(none, 30000, 10.0f));  // no report: never hidden
}

void test_hidden_reason(void) {
  SkyReport r;
  r.valid = true;
  r.ceiling_ft = 500;
  r.vis_mi = 0.75f;
  TEST_ASSERT_EQUAL(static_cast<int>(Hidden::InCloud),
                    static_cast<int>(hiddenReason(r, 2000, 3.0f)));  // cloud wins
  TEST_ASSERT_EQUAL(static_cast<int>(Hidden::BeyondVisibility),
                    static_cast<int>(hiddenReason(r, 400, 3.0f)));
  TEST_ASSERT_EQUAL(static_cast<int>(Hidden::No), static_cast<int>(hiddenReason(r, 400, 0.5f)));
}

void test_sky_line(void) {
  char main[40];
  char vis[16];
  SkyReport r;
  r.valid = true;
  r.cover = Cover::Overcast;
  r.ceiling_ft = 1200;
  r.vis_mi = 3.0f;
  TEST_ASSERT_TRUE(skyLineParts(r, false, main, sizeof(main), vis, sizeof(vis)));
  TEST_ASSERT_EQUAL_STRING("Overcast 1,200 ft", main);
  TEST_ASSERT_EQUAL_STRING("3 mi", vis);
  TEST_ASSERT_TRUE(skyLineParts(r, true, main, sizeof(main), vis, sizeof(vis)));
  TEST_ASSERT_EQUAL_STRING("4.8 km", vis);

  r.vis_mi = 10.0f;
  r.vis_plus = true;
  r.estimated = true;
  r.cover = Cover::Broken;
  r.ceiling_ft = 800;
  TEST_ASSERT_TRUE(skyLineParts(r, false, main, sizeof(main), vis, sizeof(vis)));
  TEST_ASSERT_EQUAL_STRING("Broken ~800 ft", main);
  TEST_ASSERT_EQUAL_STRING("", vis);

  // Clear and 10+: nothing to say.
  SkyReport clear;
  clear.valid = true;
  clear.cover = Cover::Few;
  clear.vis_mi = 10.0f;
  clear.vis_plus = true;
  TEST_ASSERT_FALSE(skyLineParts(clear, false, main, sizeof(main), vis, sizeof(vis)));
  // Fog, no ceiling.
  clear.vis_mi = 0.5f;
  clear.vis_plus = false;
  TEST_ASSERT_TRUE(skyLineParts(clear, false, main, sizeof(main), vis, sizeof(vis)));
  TEST_ASSERT_EQUAL_STRING("Visibility 1/2 mi", main);
  clear.vis_mi = 1.4f;
  TEST_ASSERT_TRUE(skyLineParts(clear, false, main, sizeof(main), vis, sizeof(vis)));
  TEST_ASSERT_EQUAL_STRING("Visibility 1.5 mi", main);
  // High overcast still says so (airliners above it are faded).
  r.ceiling_ft = 25000;
  r.estimated = false;
  r.cover = Cover::Overcast;
  TEST_ASSERT_TRUE(skyLineParts(r, false, main, sizeof(main), vis, sizeof(vis)));
  TEST_ASSERT_EQUAL_STRING("Overcast 25,000 ft", main);
  SkyReport invalid;
  TEST_ASSERT_FALSE(skyLineParts(invalid, false, main, sizeof(main), vis, sizeof(vis)));
}

void test_open_meteo_estimate(void) {
  SkyReport r;
  // 100% low cloud, 57.6 F / dew 55.9 F (spread ~0.94 C): base ~400 ft.
  TEST_ASSERT_TRUE(estimateFromOpenMeteo(100, 12700.0f, 57.6f, 55.9f, true, 305.0f, &r));
  TEST_ASSERT_TRUE(r.estimated);
  TEST_ASSERT_EQUAL(static_cast<int>(Cover::Overcast), static_cast<int>(r.cover));
  TEST_ASSERT_EQUAL(400, r.ceiling_ft);
  TEST_ASSERT_FLOAT_WITHIN(0.1f, 7.9f, r.vis_mi);
  TEST_ASSERT_FALSE(r.vis_plus);
  TEST_ASSERT_FLOAT_WITHIN(1.0f, 1000.7f, r.elev_ft);
  // Scattered low cloud: a base but no ceiling. Celsius, big spread clamps to 6,500.
  TEST_ASSERT_TRUE(estimateFromOpenMeteo(45, 24000.0f, 30.0f, 5.0f, false, 0.0f, &r));
  TEST_ASSERT_EQUAL(static_cast<int>(Cover::Scattered), static_cast<int>(r.cover));
  TEST_ASSERT_EQUAL(-1, r.ceiling_ft);
  TEST_ASSERT_EQUAL(6500, r.base_ft);
  TEST_ASSERT_TRUE(r.vis_plus);
  // Missing data.
  TEST_ASSERT_FALSE(estimateFromOpenMeteo(-1, -1.0f, 0, 0, false, 0, &r));
}

int main(int, char**) {
  UNITY_BEGIN();
  RUN_TEST(test_cover_codes);
  RUN_TEST(test_visibility_forms);
  RUN_TEST(test_entry_ceiling_is_lowest_broken_or_overcast);
  RUN_TEST(test_entry_without_cloud_field_is_unknown_cover);
  RUN_TEST(test_clear_and_few_have_no_ceiling);
  RUN_TEST(test_pick_nearest_fresh_station_with_clouds);
  RUN_TEST(test_pick_with_unset_clock_accepts_old_report);
  RUN_TEST(test_pick_empty_array);
  RUN_TEST(test_fresh);
  RUN_TEST(test_hidden_above_ceiling);
  RUN_TEST(test_altimeter_correction);
  RUN_TEST(test_hidden_beyond_low_visibility);
  RUN_TEST(test_hidden_reason);
  RUN_TEST(test_sky_line);
  RUN_TEST(test_open_meteo_estimate);
  return UNITY_END();
}
