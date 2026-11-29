#include <unity.h>

#include <cmath>

#include "ui/plane_motion.h"

namespace pm = ui::plane_motion;

namespace {

constexpr float kKmPerMsAt360Kt = 360.0f * 1.852f / 3600000.0f;  // 0.0001852 km/ms

pm::Input plane(uint32_t key, float east_km, float north_km, float track, float knots) {
  pm::Input in;
  in.key = key;
  in.lat = north_km;  // any value that changes with the fix
  in.lon = east_km;
  in.east_km = east_km;
  in.north_km = north_km;
  in.track_deg = track;
  in.gs_knots = knots;
  return in;
}

int feed(const pm::Input& in, uint32_t now) {
  pm::beginPass(now, 1);
  const int slot = pm::update(in, now);
  pm::endPass(now);
  return slot;
}

void test_flies_on_along_track() {
  const int slot = feed(plane(7, 0.0f, 0.0f, 90.0f, 360.0f), 1000);
  TEST_ASSERT_TRUE(slot >= 0);
  pm::Pose p = pm::poseAt(slot, 1000);
  TEST_ASSERT_FLOAT_WITHIN(1e-5f, 0.0f, p.east_km);
  p = pm::poseAt(slot, 3000);  // 2 s due east
  TEST_ASSERT_FLOAT_WITHIN(1e-4f, 2000.0f * kKmPerMsAt360Kt, p.east_km);
  TEST_ASSERT_FLOAT_WITHIN(1e-4f, 0.0f, p.north_km);
  TEST_ASSERT_TRUE(pm::moving(slot, 3000));
}

void test_same_fix_does_not_restart() {
  int slot = feed(plane(7, 0.0f, 0.0f, 0.0f, 360.0f), 1000);
  slot = feed(plane(7, 0.0f, 0.0f, 0.0f, 360.0f), 2000);  // same fix, seen again
  const pm::Pose p = pm::poseAt(slot, 3000);
  TEST_ASSERT_FLOAT_WITHIN(1e-4f, 2000.0f * kKmPerMsAt360Kt, p.north_km);
}

void test_new_fix_eases_without_a_jump() {
  feed(plane(7, 0.0f, 0.0f, 0.0f, 360.0f), 1000);
  // At 3000 the plane is drawn 0.37 km north; the new fix puts it 0.2 km further.
  const float drawn_n = 2000.0f * kKmPerMsAt360Kt;
  const int slot = feed(plane(7, 0.0f, drawn_n + 0.2f, 0.0f, 360.0f), 3000);
  pm::Pose p = pm::poseAt(slot, 3000);
  TEST_ASSERT_FLOAT_WITHIN(1e-4f, drawn_n, p.north_km);  // continuous at the fix
  p = pm::poseAt(slot, 3000 + pm::kBlendMs / 2);  // half way: part of the step taken
  const float pred_mid = drawn_n + 0.2f + (pm::kBlendMs / 2) * kKmPerMsAt360Kt;
  TEST_ASSERT_TRUE(p.north_km < pred_mid);
  TEST_ASSERT_TRUE(p.north_km > drawn_n);
  p = pm::poseAt(slot, 3000 + pm::kBlendMs);  // eased in completely
  TEST_ASSERT_FLOAT_WITHIN(1e-4f, drawn_n + 0.2f + pm::kBlendMs * kKmPerMsAt360Kt,
                           p.north_km);
}

void test_big_correction_snaps() {
  feed(plane(7, 0.0f, 0.0f, 0.0f, 360.0f), 1000);
  const int slot = feed(plane(7, 10.0f, 0.0f, 0.0f, 360.0f), 3000);
  const pm::Pose p = pm::poseAt(slot, 3000);
  TEST_ASSERT_FLOAT_WITHIN(1e-4f, 10.0f, p.east_km);
  TEST_ASSERT_FLOAT_WITHIN(1e-4f, 0.0f, p.north_km);
}

void test_ground_and_slow_traffic_hold() {
  pm::Input ground = plane(8, 1.0f, 1.0f, 90.0f, 300.0f);
  ground.may_glide = false;
  int slot = feed(ground, 1000);
  TEST_ASSERT_FLOAT_WITHIN(1e-6f, 1.0f, pm::poseAt(slot, 5000).east_km);
  TEST_ASSERT_FALSE(pm::moving(slot, 5000));
  slot = feed(plane(9, 2.0f, 2.0f, 90.0f, 10.0f), 1000);
  TEST_ASSERT_FLOAT_WITHIN(1e-6f, 2.0f, pm::poseAt(slot, 5000).east_km);
}

void test_extrapolation_is_capped() {
  const int slot = feed(plane(7, 0.0f, 0.0f, 90.0f, 360.0f), 1000);
  const float cap = pm::kMaxExtrapolateMs * kKmPerMsAt360Kt;
  TEST_ASSERT_FLOAT_WITHIN(1e-3f, cap, pm::poseAt(slot, 1000 + 60000).east_km);
  TEST_ASSERT_FALSE(pm::moving(slot, 1000 + pm::kMaxExtrapolateMs + 1));
}

void test_old_fix_counts_its_age_and_stale_fix_holds() {
  pm::Input in = plane(7, 0.0f, 0.0f, 90.0f, 360.0f);
  in.fix_age_ms = 1500;  // seen_pos 1.5 s: already 1.5 s of flight at arrival
  int slot = feed(in, 10000);
  TEST_ASSERT_FLOAT_WITHIN(1e-4f, 1500.0f * kKmPerMsAt360Kt, pm::poseAt(slot, 10000).east_km);
  pm::Input stale = plane(8, 5.0f, 0.0f, 90.0f, 360.0f);
  stale.fix_age_ms = pm::kMaxExtrapolateMs + 1000;
  slot = feed(stale, 10000);
  TEST_ASSERT_FLOAT_WITHIN(1e-6f, 5.0f, pm::poseAt(slot, 14000).east_km);
}

void test_heading_eases_across_north() {
  feed(plane(7, 0.0f, 0.0f, 350.0f, 360.0f), 1000);
  const float n = 2000.0f * kKmPerMsAt360Kt * cosf(350.0f * 0.01745329252f);
  const float e = 2000.0f * kKmPerMsAt360Kt * sinf(350.0f * 0.01745329252f);
  const int slot = feed(plane(7, e, n, 10.0f, 360.0f), 3000);
  TEST_ASSERT_FLOAT_WITHIN(0.01f, 350.0f, pm::poseAt(slot, 3000).track_deg);
  const float mid = pm::poseAt(slot, 3000 + pm::kBlendMs / 2).track_deg;
  TEST_ASSERT_TRUE(mid > 359.0f || mid < 1.0f);  // half way between 350 and 10
  TEST_ASSERT_FLOAT_WITHIN(0.01f, 10.0f, pm::poseAt(slot, 3000 + pm::kBlendMs).track_deg);
}

void test_new_center_starts_over() {
  feed(plane(7, 0.0f, 0.0f, 0.0f, 360.0f), 1000);
  pm::beginPass(3000, 2);  // the map center moved
  const int slot = pm::update(plane(7, 4.0f, 4.0f, 0.0f, 360.0f), 3000);
  pm::endPass(3000);
  TEST_ASSERT_FLOAT_WITHIN(1e-4f, 4.0f, pm::poseAt(slot, 3000).north_km);
}

void test_gone_plane_is_forgotten() {
  feed(plane(7, 0.0f, 0.0f, 0.0f, 360.0f), 1000);
  // Missing from the list for longer than kStaleMs, then back elsewhere: no easing.
  pm::beginPass(1000 + pm::kStaleMs + 1000, 1);
  pm::endPass(1000 + pm::kStaleMs + 1000);
  const uint32_t t = 1000 + pm::kStaleMs + 2000;
  const int slot = feed(plane(7, 1.0f, 1.0f, 0.0f, 360.0f), t);
  TEST_ASSERT_FLOAT_WITHIN(1e-4f, 1.0f, pm::poseAt(slot, t).east_km);
}

}  // namespace

void setUp(void) { pm::reset(); }
void tearDown(void) {}

int main(int, char**) {
  UNITY_BEGIN();
  RUN_TEST(test_flies_on_along_track);
  RUN_TEST(test_same_fix_does_not_restart);
  RUN_TEST(test_new_fix_eases_without_a_jump);
  RUN_TEST(test_big_correction_snaps);
  RUN_TEST(test_ground_and_slow_traffic_hold);
  RUN_TEST(test_extrapolation_is_capped);
  RUN_TEST(test_old_fix_counts_its_age_and_stale_fix_holds);
  RUN_TEST(test_heading_eases_across_north);
  RUN_TEST(test_new_center_starts_over);
  RUN_TEST(test_gone_plane_is_forgotten);
  return UNITY_END();
}
