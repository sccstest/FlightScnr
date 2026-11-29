#include "ui/tag_extras.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace ui::tag_extras {

int8_t climbState(int8_t previous, int rate_fpm, bool rate_known, bool on_ground) {
  if (!rate_known || on_ground) {
    return 0;
  }
  if (rate_fpm >= kClimbOnFpm) {
    return 1;
  }
  if (rate_fpm <= -kClimbOnFpm) {
    return -1;
  }
  if (previous > 0 && rate_fpm >= kClimbOffFpm) {
    return 1;
  }
  if (previous < 0 && rate_fpm <= -kClimbOffFpm) {
    return -1;
  }
  return 0;
}

uint8_t formatRoute(const char* origin, const char* dest, char* out, size_t out_len) {
  if (out == nullptr || out_len == 0) {
    return 0;
  }
  out[0] = '\0';
  if (origin == nullptr || dest == nullptr || origin[0] == '\0' || dest[0] == '\0') {
    return 0;
  }
  const size_t lo = strlen(origin);
  const size_t ld = strlen(dest);
  if (lo > 0xFF || lo + kRouteGapLen + ld + 1 > out_len) {
    return 0;
  }
  snprintf(out, out_len, "%s%s%s", origin, kRouteGap, dest);
  return static_cast<uint8_t>(lo);
}

namespace {

int roundPx(float v) { return static_cast<int>(lroundf(v)); }

void setPart(Shape* s, const float* xs, const float* ys, uint8_t n) {
  const uint8_t p = s->parts++;
  s->n[p] = n;
  for (uint8_t i = 0; i < n; ++i) {
    s->x[p][i] = xs[i];
    s->y[p][i] = ys[i];
  }
}

/** Inside a convex polygon of either winding (edges count as inside). */
bool insidePart(const Shape& s, int p, float px, float py) {
  const int n = s.n[p];
  const float* x = s.x[p];
  const float* y = s.y[p];
  float area = 0.0f;
  for (int i = 0; i < n; ++i) {
    const int j = (i + 1) % n;
    area += x[i] * y[j] - x[j] * y[i];
  }
  const float sign = area >= 0.0f ? 1.0f : -1.0f;
  for (int i = 0; i < n; ++i) {
    const int j = (i + 1) % n;
    const float cross = (x[j] - x[i]) * (py - y[i]) - (y[j] - y[i]) * (px - x[i]);
    if (cross * sign < 0.0f) {
      return false;
    }
  }
  return true;
}

}  // namespace

int climbGapPx(const Metrics& m) { return std::max(2, roundPx(m.space_adv * 0.6f)); }

int climbWidthPx(const Metrics& m) { return std::max(5, roundPx(m.cap_h * 0.78f)); }

Shape climbArrow(int8_t dir, int x_left, int baseline, const Metrics& m) {
  Shape s;
  if (dir == 0) {
    return s;
  }
  const int tw = climbWidthPx(m);
  const int th = std::max(4, roundPx(tw * 0.8f));
  // Centered on the cap height, the flat side on a whole pixel row so it stays crisp.
  const float yc = static_cast<float>(baseline) - m.cap_h * 0.5f;
  const float xl = static_cast<float>(x_left);
  const float xr = xl + static_cast<float>(tw);
  const float xm = xl + tw * 0.5f;
  if (dir > 0) {
    const float yb = static_cast<float>(roundPx(yc + th * 0.5f));
    const float xs[3] = {xm, xr, xl};
    const float ys[3] = {yb - th, yb, yb};
    setPart(&s, xs, ys, 3);
  } else {
    const float yt = static_cast<float>(roundPx(yc - th * 0.5f));
    const float xs[3] = {xl, xr, xm};
    const float ys[3] = {yt, yt, yt + th};
    setPart(&s, xs, ys, 3);
  }
  return s;
}

Shape routeArrow(int x0, int x1, int baseline, const Metrics& m) {
  Shape s;
  const int margin = std::max(1, roundPx(m.space_adv * 0.3f));
  const float ax0 = static_cast<float>(x0 + margin);
  const float ax1 = static_cast<float>(x1 - margin);
  const float len = ax1 - ax0;
  if (len < 5.0f) {
    return s;
  }
  // Shaft about as thick as a bold stem, on whole rows (odd strokes centered on a pixel).
  const int stroke = std::max(2, roundPx(m.cap_h * 0.16f));
  const int yc_row = static_cast<int>(floorf(static_cast<float>(baseline) - m.cap_h * 0.5f));
  const float yc = static_cast<float>(yc_row) + ((stroke & 1) != 0 ? 0.5f : 0.0f);
  const float st = stroke * 0.5f;
  const float hl = std::min(len * 0.55f, std::max(3.0f, m.cap_h * 0.38f));
  const float hh = std::max(stroke * 1.2f, m.cap_h * 0.28f);
  const float hx = ax1 - hl;
  // The shaft runs half a pixel into the head; both parts count as one shape.
  const float sx[4] = {ax0, hx + 0.5f, hx + 0.5f, ax0};
  const float sy[4] = {yc - st, yc - st, yc + st, yc + st};
  setPart(&s, sx, sy, 4);
  const float tx[3] = {hx, ax1, hx};
  const float ty[3] = {yc - hh, yc, yc + hh};
  setPart(&s, tx, ty, 3);
  return s;
}

bool bounds(const Shape& s, int* x0, int* y0, int* x1, int* y1) {
  if (s.parts == 0) {
    return false;
  }
  float minx = s.x[0][0], maxx = s.x[0][0], miny = s.y[0][0], maxy = s.y[0][0];
  for (int p = 0; p < s.parts; ++p) {
    for (int i = 0; i < s.n[p]; ++i) {
      minx = std::min(minx, s.x[p][i]);
      maxx = std::max(maxx, s.x[p][i]);
      miny = std::min(miny, s.y[p][i]);
      maxy = std::max(maxy, s.y[p][i]);
    }
  }
  *x0 = static_cast<int>(floorf(minx));
  *y0 = static_cast<int>(floorf(miny));
  *x1 = static_cast<int>(ceilf(maxx));
  *y1 = static_cast<int>(ceilf(maxy));
  return *x1 > *x0 && *y1 > *y0;
}

void forEachPixel(const Shape& s, PixelFn fn, void* ctx) {
  int bx0 = 0, by0 = 0, bx1 = 0, by1 = 0;
  if (fn == nullptr || !bounds(s, &bx0, &by0, &bx1, &by1)) {
    return;
  }
  for (int y = by0; y < by1; ++y) {
    for (int x = bx0; x < bx1; ++x) {
      int count = 0;
      for (int sy = 0; sy < 4; ++sy) {
        const float py = static_cast<float>(y) + (sy + 0.5f) * 0.25f;
        for (int sx = 0; sx < 4; ++sx) {
          const float px = static_cast<float>(x) + (sx + 0.5f) * 0.25f;
          for (int p = 0; p < s.parts; ++p) {
            if (insidePart(s, p, px, py)) {
              ++count;
              break;
            }
          }
        }
      }
      const uint8_t a4 = static_cast<uint8_t>((count * 15 + 8) / 16);
      if (a4 != 0) {
        fn(ctx, x, y, a4);
      }
    }
  }
}

}  // namespace ui::tag_extras
