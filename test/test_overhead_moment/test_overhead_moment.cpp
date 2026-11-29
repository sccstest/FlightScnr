#include <unity.h>

#include "ui/overhead_moment.h"

namespace om = ui::overhead_moment;

namespace {

void test_fully_grown_at_closest_approach() {
  // Closest approach 5 s after t = 1000.
  om::offer(1, 5000, 90.0f, 1000);
  TEST_ASSERT_TRUE(om::busy(1000));
  TEST_ASSERT_EQUAL_UINT8(0, om::level(1, 1000));
  TEST_ASSERT_EQUAL_UINT8(0, om::level(1, 6000 - om::kGrowMs));
  float deg = -1.0f;
  TEST_ASSERT_EQUAL_UINT8(om::kLevels, om::level(1, 6000, &deg));
  TEST_ASSERT_FLOAT_WITHIN(1e-4f, 90.0f, deg);
  // Holds, then eases back, then is over.
  TEST_ASSERT_EQUAL_UINT8(om::kLevels, om::level(1, 6000 + om::kHoldMs - 1));
  const uint32_t end = 6000 - om::kGrowMs + om::kTotalMs;
  const uint8_t mid_shrink = om::level(1, end - om::kShrinkMs / 2);
  TEST_ASSERT_TRUE(mid_shrink > 0 && mid_shrink < om::kLevels);
  TEST_ASSERT_EQUAL_UINT8(0, om::level(1, end));
  TEST_ASSERT_FALSE(om::busy(end));
}

void test_grow_is_monotonic() {
  om::offer(2, 0, 0.0f, 0);  // overhead now: starts at once
  uint8_t last = 0;
  for (uint32_t t = 0; t <= om::kGrowMs; t += 20) {
    const uint8_t lv = om::level(2, t);
    TEST_ASSERT_TRUE(lv >= last);
    last = lv;
  }
  TEST_ASSERT_EQUAL_UINT8(om::kLevels, last);
}

void test_once_per_pass() {
  om::offer(3, 0, 0.0f, 0);
  TEST_ASSERT_EQUAL_UINT8(0, om::level(3, om::kTotalMs));  // over, retired
  om::offer(3, 0, 0.0f, om::kTotalMs + 100);
  TEST_ASSERT_FALSE(om::busy(om::kTotalMs + 100));
  // A later pass (after kRepeatMs) gets its moment again.
  const uint32_t later = om::kTotalMs + om::kRepeatMs + 1000;
  om::offer(3, 0, 0.0f, later);
  TEST_ASSERT_TRUE(om::busy(later));
}

void test_too_early_or_too_late_is_ignored() {
  om::offer(4, om::kLeadMs + 1, 0.0f, 0);
  om::offer(5, -om::kLateMs - 1, 0.0f, 0);
  TEST_ASSERT_FALSE(om::busy(0));
}

void test_reschedule_until_started_and_arrow_holds() {
  om::offer(6, 8000, 45.0f, 0);   // start at 7300
  om::offer(6, 4000, 300.0f, 2000);  // newer fix: closest at 6000, start at 5300
  float deg = 0.0f;
  TEST_ASSERT_EQUAL_UINT8(om::kLevels, om::level(6, 6000, &deg));
  TEST_ASSERT_FLOAT_WITHIN(1e-4f, 45.0f, deg);  // the arrow keeps its first direction
  // Started: a later offer does not move it.
  om::offer(6, 3000, 0.0f, 6000);
  TEST_ASSERT_EQUAL_UINT8(om::kLevels, om::level(6, 6100));
}

void test_slots_are_limited() {
  for (uint32_t k = 10; k < 10 + om::kSlots + 2; ++k) {
    om::offer(k, 0, 0.0f, 0);
  }
  int running = 0;
  for (uint32_t k = 10; k < 10 + om::kSlots + 2; ++k) {
    running += om::level(k, om::kGrowMs) > 0 ? 1 : 0;
  }
  TEST_ASSERT_EQUAL_INT(om::kSlots, running);
}

void test_scale_and_clock_wrap() {
  TEST_ASSERT_EQUAL_INT(100, om::scalePct(0));
  TEST_ASSERT_EQUAL_INT(om::kMaxScalePct, om::scalePct(om::kLevels));
  const uint32_t near_wrap = 0xFFFFFFFFu - 1000u;
  om::offer(20, 3000, 10.0f, near_wrap);  // closest approach after the clock wraps
  TEST_ASSERT_EQUAL_UINT8(om::kLevels, om::level(20, near_wrap + 3000u));
  TEST_ASSERT_EQUAL_UINT8(0, om::level(20, near_wrap + 3000u - om::kGrowMs + om::kTotalMs));
}

void test_negative_arrow_is_normalized() {
  om::offer(30, 0, -90.0f, 0);
  float deg = 0.0f;
  om::level(30, om::kGrowMs, &deg);
  TEST_ASSERT_FLOAT_WITHIN(1e-3f, 270.0f, deg);
}

}  // namespace

void setUp(void) { om::reset(); }
void tearDown(void) {}

int main(int, char**) {
  UNITY_BEGIN();
  RUN_TEST(test_fully_grown_at_closest_approach);
  RUN_TEST(test_grow_is_monotonic);
  RUN_TEST(test_once_per_pass);
  RUN_TEST(test_too_early_or_too_late_is_ignored);
  RUN_TEST(test_reschedule_until_started_and_arrow_holds);
  RUN_TEST(test_slots_are_limited);
  RUN_TEST(test_scale_and_clock_wrap);
  RUN_TEST(test_negative_arrow_is_normalized);
  return UNITY_END();
}
