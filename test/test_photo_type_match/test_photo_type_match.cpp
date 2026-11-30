#include <unity.h>

#include <cstring>

#include "services/photo_type_match.h"

using services::photo::captionMatchesType;
using services::photo::planespottersCaption;

void setUp(void) {}
void tearDown(void) {}

static void caption(const char* link, const char* want) {
  char out[96];
  planespottersCaption(link, out, sizeof(out));
  TEST_ASSERT_EQUAL_STRING(want, out);
}

void test_planespotters_caption(void) {
  caption("https://www.planespotters.net/photo/1876807/n742pa-pan-am-boeing-747-121?utm_source=api",
          "pan-am-boeing-747-121");
  caption("https://www.planespotters.net/photo/333087/n545ma-private-eclipse-ea-500",
          "private-eclipse-ea-500");
  caption("https://www.planespotters.net/photo/1/g-eupt-british-airways-airbus-a319-131?x",
          "eupt-british-airways-airbus-a319-131");
  caption("", "");
  caption("https://www.planespotters.net/", "");
}

// Reused registrations: the hex photo is of an earlier, different aircraft.
void test_rejects_other_types(void) {
  const char* pa28 = "Piper PA-28-140/150/160/180";
  TEST_ASSERT_FALSE(captionMatchesType("pan-am-boeing-747-121", pa28));
  TEST_ASSERT_FALSE(captionMatchesType("private-eclipse-ea-500", pa28));
  TEST_ASSERT_FALSE(captionMatchesType("aerolineas-argentinas-airbus-a310-324", pa28));
  TEST_ASSERT_FALSE(captionMatchesType("Boeing 747-121", pa28));
  // An airline's name is not the maker: "American" must not pass an American AA-5.
  TEST_ASSERT_FALSE(captionMatchesType("american-airlines-boeing-737-823", "American AA-5 Tiger"));
}

void test_accepts_same_type(void) {
  TEST_ASSERT_TRUE(captionMatchesType("private-piper-pa-28-181-archer-iii",
                                      "Piper PA-28-140/150/160/180"));
  TEST_ASSERT_TRUE(captionMatchesType("delta-air-lines-boeing-737-932-er", "Boeing 737-900"));
  TEST_ASSERT_TRUE(captionMatchesType("delta-air-lines-airbus-a321-271nx", "Airbus A-321neo"));
  TEST_ASSERT_TRUE(captionMatchesType("envoy-embraer-erj-175lr", "Embraer ERJ-170-200 (long wing)"));
  TEST_ASSERT_TRUE(captionMatchesType("private-beech-a36-bonanza", "Beech 36 Bonanza"));
  TEST_ASSERT_TRUE(captionMatchesType("private-beechcraft-a23-24-musketeer", "Beech 23 Sundowner"));
  // Renamed makers: Aerospatiale -> Eurocopter -> Airbus Helicopters.
  TEST_ASSERT_TRUE(captionMatchesType("airbus-helicopters-h125",
                                      "Aerospatiale AS-350 Ecureuil"));
  TEST_ASSERT_TRUE(captionMatchesType("endeavor-air-bombardier-crj-900lr",
                                      "Canadair Regional Jet CRJ-900"));
  TEST_ASSERT_TRUE(captionMatchesType("private-cessna-172s-skyhawk-sp", "Cessna 172 Skyhawk"));
  TEST_ASSERT_TRUE(captionMatchesType("Cirrus SR22", "Cirrus SR-22"));
  TEST_ASSERT_TRUE(captionMatchesType("Airbus A319-112", "Airbus A-319"));
}

void test_nothing_to_judge(void) {
  TEST_ASSERT_TRUE(captionMatchesType("", "Piper PA-28-140/150/160/180"));
  TEST_ASSERT_TRUE(captionMatchesType("pan-am-boeing-747-121", ""));
  TEST_ASSERT_TRUE(captionMatchesType(nullptr, nullptr));
  TEST_ASSERT_TRUE(captionMatchesType("anything-at-all", "Motorglider"));
}

int main(int, char**) {
  UNITY_BEGIN();
  RUN_TEST(test_planespotters_caption);
  RUN_TEST(test_rejects_other_types);
  RUN_TEST(test_accepts_same_type);
  RUN_TEST(test_nothing_to_judge);
  return UNITY_END();
}
