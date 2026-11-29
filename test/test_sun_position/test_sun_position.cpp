#include <unity.h>

#include "services/sun_position.h"

using services::sun::elevationDeg;
using services::sun::nightWithHysteresis;

void setUp(void) {}
void tearDown(void) {}

// Odessa, FL (the gift's home) and a few published sunset / sunrise times.
constexpr double kOdessaLat = 28.1859;
constexpr double kOdessaLon = -82.5902;

// 2026-11-29 22:34 UTC = 5:34 PM EST: published sunset for Tampa Bay that evening.
constexpr int64_t kNov29Sunset = 1795991640;
// 2026-11-29 12:03 UTC = 7:03 AM EST: sunrise.
constexpr int64_t kNov29Sunrise = 1795953780;

void test_sunset_near_horizon(void) {
  // Sunset is the upper limb at the horizon: centre at about -0.83 deg.
  TEST_ASSERT_FLOAT_WITHIN(0.35, -0.83, elevationDeg(kOdessaLat, kOdessaLon, kNov29Sunset));
}

void test_sunrise_near_horizon(void) {
  TEST_ASSERT_FLOAT_WITHIN(0.35, -0.83, elevationDeg(kOdessaLat, kOdessaLon, kNov29Sunrise));
}

void test_noon_and_midnight(void) {
  // Local solar noon (~17:22 UTC): 90 - 28.19 - 21.5 (declination) ~ 40.3 deg.
  TEST_ASSERT_FLOAT_WITHIN(1.0, 40.3, elevationDeg(kOdessaLat, kOdessaLon, 1795973000));
  // Six hours after sunset the sun is far below.
  TEST_ASSERT_TRUE(elevationDeg(kOdessaLat, kOdessaLon, kNov29Sunset + 6 * 3600) < -40.0);
}

void test_equinox_equator_overhead(void) {
  // 2026-03-20 12:07 UTC: March equinox, sun over (0, 0) within half a degree.
  TEST_ASSERT_FLOAT_WITHIN(0.6, 90.0, elevationDeg(0.0, 0.0, 1774008420));
}

void test_london_midsummer_sunset(void) {
  // 2026-06-21 20:21 UTC (9:21 PM BST): Heathrow sunset.
  TEST_ASSERT_FLOAT_WITHIN(0.5, -0.83, elevationDeg(51.4775, -0.4614, 1782073260));
}

void test_twilight_switch_lands_in_civil_twilight(void) {
  // The map goes dark between sunset and the end of civil twilight (-6 deg), i.e.
  // within ~25 min after sunset in Florida.
  bool night = false;
  int64_t switched = 0;
  for (int64_t t = kNov29Sunset - 600; t < kNov29Sunset + 3600; t += 30) {
    const bool now_night = nightWithHysteresis(elevationDeg(kOdessaLat, kOdessaLon, t), night);
    if (now_night && !night) {
      switched = t;
    }
    night = now_night;
  }
  TEST_ASSERT_TRUE(night);
  TEST_ASSERT_TRUE(switched > kNov29Sunset + 5 * 60);
  TEST_ASSERT_TRUE(switched < kNov29Sunset + 25 * 60);
}

void test_hysteresis(void) {
  // Inside the band the previous state holds.
  TEST_ASSERT_FALSE(nightWithHysteresis(-3.0, false));
  TEST_ASSERT_TRUE(nightWithHysteresis(-3.0, true));
  TEST_ASSERT_TRUE(nightWithHysteresis(-3.6, false));
  TEST_ASSERT_FALSE(nightWithHysteresis(-2.4, true));
  TEST_ASSERT_FALSE(nightWithHysteresis(30.0, true));
  TEST_ASSERT_TRUE(nightWithHysteresis(-30.0, false));
}

int main(int, char**) {
  UNITY_BEGIN();
  RUN_TEST(test_sunset_near_horizon);
  RUN_TEST(test_sunrise_near_horizon);
  RUN_TEST(test_noon_and_midnight);
  RUN_TEST(test_equinox_equator_overhead);
  RUN_TEST(test_london_midsummer_sunset);
  RUN_TEST(test_twilight_switch_lands_in_civil_twilight);
  RUN_TEST(test_hysteresis);
  return UNITY_END();
}
