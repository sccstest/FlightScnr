#include <unity.h>

#include "ui/plane_trails.h"

namespace pt = ui::plane_trails;

namespace {

int feed(uint32_t key, float east, float north, uint32_t now, float step_km = 1.0f,
         bool tracking = true) {
  pt::beginPass(1);
  const int slot = pt::update(-1, key, east, north, tracking, step_km, now);
  pt::endPass(now);
  return slot;
}

void test_first_point_then_by_time() {
  // Key 2: its first timer is kSampleMs / 2 + 2 ms.
  int slot = feed(2, 0.0f, 0.0f, 1000);
  TEST_ASSERT_TRUE(slot >= 0);
  TEST_ASSERT_EQUAL_UINT32(1, pt::pointCount(slot));
  slot = feed(2, 0.01f, 0.0f, 1000 + pt::kSampleMs / 2);
  TEST_ASSERT_EQUAL_UINT32(1, pt::pointCount(slot));  // not due yet, not far
  slot = feed(2, 0.02f, 0.0f, 1000 + pt::kSampleMs / 2 + 2);
  TEST_ASSERT_EQUAL_UINT32(2, pt::pointCount(slot));
  const pt::Point p = pt::point(slot, 1);
  TEST_ASSERT_FLOAT_WITHIN(1e-6f, 0.02f, p.east_km);
  TEST_ASSERT_EQUAL_UINT32(1, p.seq);
  // From then on every kSampleMs.
  slot = feed(2, 0.03f, 0.0f, 1000 + pt::kSampleMs / 2 + 2 + pt::kSampleMs - 1);
  TEST_ASSERT_EQUAL_UINT32(2, pt::pointCount(slot));
  slot = feed(2, 0.03f, 0.0f, 1000 + pt::kSampleMs / 2 + 2 + pt::kSampleMs);
  TEST_ASSERT_EQUAL_UINT32(3, pt::pointCount(slot));
}

void test_point_by_distance() {
  int slot = feed(5, 0.0f, 0.0f, 1000, 0.5f);
  slot = feed(5, 0.4f, 0.0f, 1000 + pt::kMinSampleMs);
  TEST_ASSERT_EQUAL_UINT32(1, pt::pointCount(slot));  // under the step
  slot = feed(5, 0.6f, 0.0f, 1000 + pt::kMinSampleMs - 1, 0.5f);
  TEST_ASSERT_EQUAL_UINT32(1, pt::pointCount(slot));  // far, but too soon
  slot = feed(5, 0.6f, 0.0f, 1000 + pt::kMinSampleMs, 0.5f);
  TEST_ASSERT_EQUAL_UINT32(2, pt::pointCount(slot));
}

void test_full_history_drops_oldest() {
  uint32_t now = 1000;
  int slot = -1;
  for (size_t i = 0; i < pt::kMaxPoints + 5; ++i) {
    slot = feed(9, static_cast<float>(i), 0.0f, now, 0.5f);
    now += pt::kMinSampleMs;
  }
  TEST_ASSERT_EQUAL_UINT32(pt::kMaxPoints, pt::pointCount(slot));
  TEST_ASSERT_EQUAL_UINT32(5, pt::point(slot, 0).seq);
  TEST_ASSERT_FLOAT_WITHIN(1e-6f, 5.0f, pt::point(slot, 0).east_km);
  TEST_ASSERT_EQUAL_UINT32(pt::kMaxPoints + 4, pt::point(slot, pt::kMaxPoints - 1).seq);
}

void test_old_points_expire() {
  int slot = feed(11, 0.0f, 0.0f, 1000, 0.5f);
  slot = feed(11, 1.0f, 0.0f, 1000 + pt::kMinSampleMs, 0.5f);
  TEST_ASSERT_EQUAL_UINT32(2, pt::pointCount(slot));
  // Fed often enough not to go stale, never moving: only the time rule adds points.
  uint32_t now = 1000 + pt::kMinSampleMs;
  while (now < 1000 + pt::kMaxAgeMs + 1) {
    now += 1000;
    slot = feed(11, 1.0f, 0.0f, now, 0.5f);
  }
  TEST_ASSERT_TRUE(pt::pointCount(slot) > 0);
  TEST_ASSERT_TRUE(static_cast<int32_t>(now - pt::point(slot, 0).t_ms) <=
                   static_cast<int32_t>(pt::kMaxAgeMs));
  TEST_ASSERT_TRUE(pt::point(slot, 0).seq >= 2);  // both first points are gone
}

void test_not_tracking_clears() {
  int slot = feed(13, 0.0f, 0.0f, 1000, 0.5f);
  slot = feed(13, 1.0f, 0.0f, 2000, 0.5f);
  TEST_ASSERT_EQUAL_UINT32(2, pt::pointCount(slot));
  slot = feed(13, 1.0f, 0.0f, 2100, 0.5f, false);
  TEST_ASSERT_EQUAL_UINT32(0, pt::pointCount(slot));
}

void test_new_frame_clears_and_stale_planes_go() {
  int slot = feed(17, 0.0f, 0.0f, 1000);
  TEST_ASSERT_EQUAL_UINT32(1, pt::pointCount(slot));
  pt::beginPass(2);  // another map center
  TEST_ASSERT_EQUAL_UINT32(0, pt::pointCount(slot));
  pt::beginPass(1);
  slot = feed(17, 0.0f, 0.0f, 2000);
  TEST_ASSERT_EQUAL_UINT32(1, pt::pointCount(slot));
  pt::beginPass(1);
  pt::endPass(2000 + pt::kStaleMs + 1);
  TEST_ASSERT_EQUAL_UINT32(0, pt::pointCount(slot));
}

void test_back_after_a_gap_starts_over() {
  int slot = feed(19, 0.0f, 0.0f, 1000, 0.5f);
  slot = feed(19, 1.0f, 0.0f, 2000, 0.5f);
  TEST_ASSERT_EQUAL_UINT32(2, pt::pointCount(slot));
  // Fed again after kStaleMs without an endPass in between: no line across the gap.
  pt::beginPass(1);
  slot = pt::update(slot, 19, 5.0f, 0.0f, true, 0.5f, 2000 + pt::kStaleMs + 1);
  TEST_ASSERT_EQUAL_UINT32(1, pt::pointCount(slot));
  TEST_ASSERT_FLOAT_WITHIN(1e-6f, 5.0f, pt::point(slot, 0).east_km);
}

}  // namespace

void setUp(void) { pt::reset(); }
void tearDown(void) {}

int main(int, char**) {
  UNITY_BEGIN();
  RUN_TEST(test_first_point_then_by_time);
  RUN_TEST(test_point_by_distance);
  RUN_TEST(test_full_history_drops_oldest);
  RUN_TEST(test_old_points_expire);
  RUN_TEST(test_not_tracking_clears);
  RUN_TEST(test_new_frame_clears_and_stale_planes_go);
  RUN_TEST(test_back_after_a_gap_starts_over);
  return UNITY_END();
}
