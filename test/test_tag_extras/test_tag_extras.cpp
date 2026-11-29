#include <unity.h>

#include <cstring>

#include "ui/tag_extras.h"

namespace tx = ui::tag_extras;

namespace {

// The 4C's 14 pt tag font: cap height 18 px, space advance 8 px.
tx::Metrics font14() {
  tx::Metrics m;
  m.cap_h = 18;
  m.space_adv = 8;
  return m;
}

struct Collect {
  int n = 0;
  int full = 0;
  int x0 = 1 << 30, y0 = 1 << 30, x1 = -(1 << 30), y1 = -(1 << 30);
  int last_y = -(1 << 30), last_x = -(1 << 30);
  bool ordered = true;
  int sum_y_top = 0;  // pixels in the top half of the box (by weight)
  int sum_y_bottom = 0;
  int mid = 0;
};

void collect(void* ctx, int x, int y, uint8_t a4) {
  Collect* c = static_cast<Collect*>(ctx);
  TEST_ASSERT_TRUE(a4 >= 1 && a4 <= 15);
  if (y < c->last_y || (y == c->last_y && x <= c->last_x)) {
    c->ordered = false;
  }
  c->last_y = y;
  c->last_x = x;
  ++c->n;
  c->full += a4 == 15 ? 1 : 0;
  c->x0 = x < c->x0 ? x : c->x0;
  c->y0 = y < c->y0 ? y : c->y0;
  c->x1 = x + 1 > c->x1 ? x + 1 : c->x1;
  c->y1 = y + 1 > c->y1 ? y + 1 : c->y1;
  if (y < c->mid) {
    c->sum_y_top += a4;
  } else {
    c->sum_y_bottom += a4;
  }
}

/** Pixels stay inside bounds(), come row by row, and some are fully covered. */
void checkShape(const tx::Shape& s, Collect* out) {
  int bx0 = 0, by0 = 0, bx1 = 0, by1 = 0;
  TEST_ASSERT_TRUE(tx::bounds(s, &bx0, &by0, &bx1, &by1));
  out->mid = (by0 + by1) / 2;
  tx::forEachPixel(s, collect, out);
  TEST_ASSERT_TRUE(out->n > 0);
  TEST_ASSERT_TRUE(out->ordered);
  TEST_ASSERT_TRUE(out->full > 0);
  TEST_ASSERT_TRUE(out->x0 >= bx0);
  TEST_ASSERT_TRUE(out->y0 >= by0);
  TEST_ASSERT_TRUE(out->x1 <= bx1);
  TEST_ASSERT_TRUE(out->y1 <= by1);
}

}  // namespace

void setUp() {}
void tearDown() {}

void test_climb_needs_rate_and_air() {
  TEST_ASSERT_EQUAL_INT8(0, tx::climbState(0, 2000, false, false));
  TEST_ASSERT_EQUAL_INT8(0, tx::climbState(1, 2000, true, true));
  TEST_ASSERT_EQUAL_INT8(0, tx::climbState(0, 0, true, false));
}

void test_climb_thresholds() {
  TEST_ASSERT_EQUAL_INT8(0, tx::climbState(0, 448, true, false));
  TEST_ASSERT_EQUAL_INT8(1, tx::climbState(0, 512, true, false));
  TEST_ASSERT_EQUAL_INT8(1, tx::climbState(0, 500, true, false));
  TEST_ASSERT_EQUAL_INT8(-1, tx::climbState(0, -500, true, false));
  TEST_ASSERT_EQUAL_INT8(0, tx::climbState(0, -448, true, false));
}

void test_climb_hysteresis() {
  // Once shown, the arrow stays down to 300 ft/min, then goes.
  TEST_ASSERT_EQUAL_INT8(1, tx::climbState(1, 448, true, false));
  TEST_ASSERT_EQUAL_INT8(1, tx::climbState(1, 320, true, false));
  TEST_ASSERT_EQUAL_INT8(0, tx::climbState(1, 256, true, false));
  TEST_ASSERT_EQUAL_INT8(-1, tx::climbState(-1, -320, true, false));
  TEST_ASSERT_EQUAL_INT8(0, tx::climbState(-1, -256, true, false));
  // A wobble between 448 and 576 (64 ft/min steps) never flickers it off.
  int8_t s = 0;
  const int rates[] = {448, 576, 448, 512, 448, 384, 448, 576};
  s = tx::climbState(s, rates[0], true, false);
  TEST_ASSERT_EQUAL_INT8(0, s);
  for (size_t i = 1; i < sizeof(rates) / sizeof(rates[0]); ++i) {
    s = tx::climbState(s, rates[i], true, false);
    TEST_ASSERT_EQUAL_INT8(1, s);
  }
  // Climbing to a hard descent flips straight over.
  TEST_ASSERT_EQUAL_INT8(-1, tx::climbState(1, -1200, true, false));
  // The opposite direction's hold does not apply across zero.
  TEST_ASSERT_EQUAL_INT8(0, tx::climbState(1, -320, true, false));
}

void test_climb_idempotent() {
  for (int prev = -1; prev <= 1; ++prev) {
    for (int rate = -1000; rate <= 1000; rate += 32) {
      const int8_t once = tx::climbState(static_cast<int8_t>(prev), rate, true, false);
      TEST_ASSERT_EQUAL_INT8(once, tx::climbState(once, rate, true, false));
    }
  }
}

void test_format_route() {
  char out[32];
  TEST_ASSERT_EQUAL_UINT8(3, tx::formatRoute("TPA", "JFK", out, sizeof(out)));
  TEST_ASSERT_EQUAL_STRING("TPA   JFK", out);
  TEST_ASSERT_EQUAL_UINT8(4, tx::formatRoute("KTPA", "EGLL", out, sizeof(out)));
  TEST_ASSERT_EQUAL_STRING("KTPA   EGLL", out);
  TEST_ASSERT_EQUAL_UINT8(0, tx::formatRoute("TPA", "", out, sizeof(out)));
  TEST_ASSERT_EQUAL_STRING("", out);
  TEST_ASSERT_EQUAL_UINT8(0, tx::formatRoute(nullptr, "JFK", out, sizeof(out)));
  char small[9];
  TEST_ASSERT_EQUAL_UINT8(0, tx::formatRoute("TPA", "JFK", small, sizeof(small)));
  TEST_ASSERT_EQUAL_STRING("", small);
  char exact[10];
  TEST_ASSERT_EQUAL_UINT8(3, tx::formatRoute("TPA", "JFK", exact, sizeof(exact)));
}

void test_climb_arrow_shapes() {
  const tx::Metrics m = font14();
  const int left = 100;
  const int baseline = 50;
  TEST_ASSERT_EQUAL_UINT8(0, tx::climbArrow(0, left, baseline, m).parts);
  Collect up;
  checkShape(tx::climbArrow(1, left, baseline, m), &up);
  Collect down;
  checkShape(tx::climbArrow(-1, left, baseline, m), &down);
  // Within its width, above the baseline and below the cap top.
  TEST_ASSERT_TRUE(up.x0 >= left);
  TEST_ASSERT_TRUE(up.x1 <= left + tx::climbWidthPx(m));
  TEST_ASSERT_TRUE(up.y1 <= baseline + 1);
  TEST_ASSERT_TRUE(up.y0 >= baseline - m.cap_h);
  TEST_ASSERT_TRUE(down.y1 <= baseline + 1);
  TEST_ASSERT_TRUE(down.y0 >= baseline - m.cap_h);
  // Read by shape: an up arrow is heavier at the bottom, a down arrow at the top.
  TEST_ASSERT_TRUE(up.sum_y_bottom > up.sum_y_top);
  TEST_ASSERT_TRUE(down.sum_y_top > down.sum_y_bottom);
  // Scales with the font.
  tx::Metrics small = m;
  small.cap_h = 13;
  small.space_adv = 6;
  TEST_ASSERT_TRUE(tx::climbWidthPx(small) < tx::climbWidthPx(m));
  TEST_ASSERT_TRUE(tx::climbExtraPx(m) == tx::climbGapPx(m) + tx::climbWidthPx(m));
}

void test_route_arrow_shape() {
  const tx::Metrics m = font14();
  const int baseline = 40;
  Collect c;
  checkShape(tx::routeArrow(60, 80, baseline, m), &c);
  TEST_ASSERT_TRUE(c.x0 >= 60);
  TEST_ASSERT_TRUE(c.x1 <= 80);
  TEST_ASSERT_TRUE(c.y0 >= baseline - m.cap_h);
  TEST_ASSERT_TRUE(c.y1 <= baseline);
  // Too narrow a gap: no arrow (the codes are still apart).
  TEST_ASSERT_EQUAL_UINT8(0, tx::routeArrow(60, 64, baseline, m).parts);
}

int main(int, char**) {
  UNITY_BEGIN();
  RUN_TEST(test_climb_needs_rate_and_air);
  RUN_TEST(test_climb_thresholds);
  RUN_TEST(test_climb_hysteresis);
  RUN_TEST(test_climb_idempotent);
  RUN_TEST(test_format_route);
  RUN_TEST(test_climb_arrow_shapes);
  RUN_TEST(test_route_arrow_shape);
  return UNITY_END();
}
