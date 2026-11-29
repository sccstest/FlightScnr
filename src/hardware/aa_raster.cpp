// Per-pixel coverage math on every edge pixel; the framework default is -Os.
#pragma GCC optimize("O2")

#include "hardware/aa_raster.h"

#include <algorithm>
#include <cmath>

namespace hardware::aa {
namespace {

constexpr float kDegToRad = 0.01745329252f;

inline float clamp01(float v) { return v <= 0.0f ? 0.0f : (v >= 1.0f ? 1.0f : v); }

inline void plot(const Target& t, int x, int y, uint16_t color, float cov) {
  if (cov <= 0.0f) {
    return;
  }
  uint16_t* p = t.px + static_cast<size_t>(y) * static_cast<size_t>(t.stride) +
                static_cast<size_t>(x);
  *p = blend565(color, *p, static_cast<uint32_t>(cov * 255.0f + 0.5f));
}

inline void fillRun(const Target& t, int x0, int x1, int y, uint16_t color) {
  // [x0, x1] inclusive, already clipped.
  if (x0 > x1) {
    return;
  }
  std::fill_n(t.px + static_cast<size_t>(y) * static_cast<size_t>(t.stride) +
                  static_cast<size_t>(x0),
              static_cast<size_t>(x1 - x0 + 1), color);
}

bool usable(const Target& t) { return t.px != nullptr && t.w > 0 && t.h > 0; }

/** Rows [*y0, *y1] and columns [*x0, *x1] clipped to the target; false if empty. */
bool clipBox(const Target& t, int* x0, int* y0, int* x1, int* y1) {
  *x0 = std::max(*x0, 0);
  *y0 = std::max(*y0, 0);
  *x1 = std::min(*x1, t.w - 1);
  *y1 = std::min(*y1, t.h - 1);
  return *x0 <= *x1 && *y0 <= *y1;
}

/** Angle (deg) a lies in [start, start + span] going clockwise. */
bool angleInSpan(float a, float start, float span) {
  float rel = fmodf(a - start, 360.0f);
  if (rel < 0.0f) {
    rel += 360.0f;
  }
  return rel <= span;
}

}  // namespace

void fillCircle(const Target& t, int cx, int cy, int r, uint16_t color) {
  if (!usable(t) || r < 0) {
    return;
  }
  // Arduino_GFX lights d^2 <= r^2 + r, i.e. d up to about r + 0.5: the edge goes there.
  const float edge = static_cast<float>(r) + 0.5f;
  const float reach2 = edge * edge;
  const float full = edge - 1.0f;  // fully covered inside this radius
  const float full2 = full > 0.0f ? full * full : -1.0f;
  int x0 = cx - r - 1;
  int y0 = cy - r - 1;
  int x1 = cx + r + 1;
  int y1 = cy + r + 1;
  if (!clipBox(t, &x0, &y0, &x1, &y1)) {
    return;
  }
  for (int y = y0; y <= y1; ++y) {
    const float dy = static_cast<float>(y - cy);
    const float dy2 = dy * dy;
    if (dy2 >= reach2) {
      continue;
    }
    const float xo = sqrtf(reach2 - dy2);
    int a = std::max(x0, cx - static_cast<int>(xo) - 1);
    int b = std::min(x1, cx + static_cast<int>(xo) + 1);
    int fa = b + 1;
    int fb = b;
    if (dy2 < full2) {
      const int xf = static_cast<int>(sqrtf(full2 - dy2));
      fa = std::max(a, cx - xf);
      fb = std::min(b, cx + xf);
      fillRun(t, fa, fb, y, color);
    }
    for (int x = a; x <= b; ++x) {
      if (x == fa && fa <= fb) {
        x = fb;
        continue;
      }
      const float dx = static_cast<float>(x - cx);
      const float d = sqrtf(dx * dx + dy2);
      plot(t, x, y, color, clamp01(edge - d));
    }
  }
}

void drawCircle(const Target& t, int cx, int cy, int r, uint16_t color) {
  if (!usable(t) || r < 0) {
    return;
  }
  const float rf = static_cast<float>(r);
  const float out2 = (rf + 1.0f) * (rf + 1.0f);
  const float in = rf - 1.0f;
  const float in2 = in > 0.0f ? in * in : -1.0f;
  int x0 = cx - r - 1;
  int y0 = cy - r - 1;
  int x1 = cx + r + 1;
  int y1 = cy + r + 1;
  if (!clipBox(t, &x0, &y0, &x1, &y1)) {
    return;
  }
  for (int y = y0; y <= y1; ++y) {
    const float dy = static_cast<float>(y - cy);
    const float dy2 = dy * dy;
    if (dy2 >= out2) {
      continue;
    }
    const int xo = static_cast<int>(sqrtf(out2 - dy2)) + 1;
    const int xh = dy2 < in2 ? static_cast<int>(sqrtf(in2 - dy2)) : -1;
    for (int side = 0; side < 2; ++side) {
      int a = side == 0 ? cx - xo : cx + std::max(xh, 0);
      int b = side == 0 ? cx - std::max(xh, 0) : cx + xo;
      if (xh < 0) {  // no hole on this row: one span
        if (side == 1) {
          break;
        }
        b = cx + xo;
      }
      a = std::max(a, x0);
      b = std::min(b, x1);
      for (int x = a; x <= b; ++x) {
        const float dx = static_cast<float>(x - cx);
        const float d = sqrtf(dx * dx + dy2);
        plot(t, x, y, color, clamp01(1.0f - fabsf(d - rf)));
      }
    }
  }
}

void fillArc(const Target& t, int cx, int cy, int r_outer, int r_inner, float start_deg,
             float span_deg, uint16_t color) {
  if (!usable(t) || r_outer <= 0 || !(span_deg > 0.0f)) {
    return;
  }
  if (r_inner > r_outer) {
    std::swap(r_inner, r_outer);
  }
  // Arduino_GFX lights (ri - 1) * ri < d^2 <= ro * (ro + 1): edges at ri - 0.5, ro + 0.5.
  const float e_out = static_cast<float>(r_outer) + 0.5f;
  const float e_in = r_inner > 0 ? static_cast<float>(r_inner) - 0.5f : 0.0f;
  const bool has_hole = e_in > 0.0f;
  const bool full = span_deg >= 359.99f;

  // Bounding box: whole disc, or the sector's end points and the axis extremes it spans.
  int x0 = cx - r_outer - 1;
  int y0 = cy - r_outer - 1;
  int x1 = cx + r_outer + 1;
  int y1 = cy + r_outer + 1;
  float sx = 1.0f;
  float sy = 0.0f;
  float ex = 1.0f;
  float ey = 0.0f;
  if (!full) {
    const float a0 = start_deg * kDegToRad;
    const float a1 = (start_deg + span_deg) * kDegToRad;
    sx = cosf(a0);
    sy = sinf(a0);
    ex = cosf(a1);
    ey = sinf(a1);
    const float ro = e_out + 1.0f;
    const float ri = std::max(0.0f, e_in - 1.0f);
    float minx = std::min({sx * ro, sx * ri, ex * ro, ex * ri});
    float maxx = std::max({sx * ro, sx * ri, ex * ro, ex * ri});
    float miny = std::min({sy * ro, sy * ri, ey * ro, ey * ri});
    float maxy = std::max({sy * ro, sy * ri, ey * ro, ey * ri});
    if (ri < 2.0f) {  // apex near the center
      minx = std::min(minx, -2.0f);
      maxx = std::max(maxx, 2.0f);
      miny = std::min(miny, -2.0f);
      maxy = std::max(maxy, 2.0f);
    }
    if (angleInSpan(0.0f, start_deg, span_deg)) {
      maxx = ro;
    }
    if (angleInSpan(90.0f, start_deg, span_deg)) {
      maxy = ro;
    }
    if (angleInSpan(180.0f, start_deg, span_deg)) {
      minx = -ro;
    }
    if (angleInSpan(270.0f, start_deg, span_deg)) {
      miny = -ro;
    }
    x0 = std::max(x0, cx + static_cast<int>(floorf(minx)) - 1);
    x1 = std::min(x1, cx + static_cast<int>(ceilf(maxx)) + 1);
    y0 = std::max(y0, cy + static_cast<int>(floorf(miny)) - 1);
    y1 = std::min(y1, cy + static_cast<int>(ceilf(maxy)) + 1);
  }
  if (!clipBox(t, &x0, &y0, &x1, &y1)) {
    return;
  }
  const bool wide = span_deg > 180.0f;
  const float out2 = e_out * e_out;
  const float hole2 = has_hole ? e_in * e_in : -1.0f;

  for (int y = y0; y <= y1; ++y) {
    const float dy = static_cast<float>(y - cy);
    const float dy2 = dy * dy;
    if (dy2 >= out2) {
      continue;
    }
    const int xo = static_cast<int>(sqrtf(out2 - dy2)) + 1;
    // Pixels strictly inside the hole (d <= e_in) have zero coverage: skip them.
    const int xh = dy2 < hole2 ? static_cast<int>(sqrtf(hole2 - dy2)) - 1 : -1;
    for (int side = 0; side < 2; ++side) {
      int a = 0;
      int b = 0;
      if (xh < 0) {
        if (side == 1) {
          break;
        }
        a = cx - xo;
        b = cx + xo;
      } else if (side == 0) {
        a = cx - xo;
        b = cx - xh;
      } else {
        a = cx + xh;
        b = cx + xo;
      }
      a = std::max(a, x0);
      b = std::min(b, x1);
      for (int x = a; x <= b; ++x) {
        const float dx = static_cast<float>(x - cx);
        const float d = sqrtf(dx * dx + dy2);
        float cov = clamp01(e_out - d);
        if (has_hole) {
          cov *= clamp01(d - e_in);
        }
        if (cov <= 0.0f) {
          continue;
        }
        if (!full) {
          // Signed distances to the start and end rays (positive = inside).
          const float ds = sx * dy - sy * dx;
          const float de = dx * ey - dy * ex;
          cov *= clamp01(0.5f + (wide ? std::max(ds, de) : std::min(ds, de)));
        }
        plot(t, x, y, color, cov);
      }
    }
  }
}

void wideLine(const Target& t, float x0, float y0, float x1, float y1, float half_width,
              uint16_t color) {
  if (!usable(t) || !(half_width > 0.0f)) {
    return;
  }
  float dx = x1 - x0;
  float dy = y1 - y0;
  const float len = sqrtf(dx * dx + dy * dy);
  float ux = 1.0f;
  float uy = 0.0f;
  if (len > 1e-3f) {
    ux = dx / len;
    uy = dy / len;
  }
  // Across: ink out to half_width from the center line. Along: the old line covered
  // both end pixels, so the ends sit half a pixel past the endpoints.
  const float across = half_width;
  const float along_end = len + 0.5f;
  const float pad = half_width + 1.5f;
  int bx0 = static_cast<int>(floorf(std::min(x0, x1) - pad));
  int bx1 = static_cast<int>(ceilf(std::max(x0, x1) + pad));
  int by0 = static_cast<int>(floorf(std::min(y0, y1) - pad));
  int by1 = static_cast<int>(ceilf(std::max(y0, y1) + pad));
  if (!clipBox(t, &bx0, &by0, &bx1, &by1)) {
    return;
  }
  const float reach = across + 0.5f;
  for (int y = by0; y <= by1; ++y) {
    const float py = static_cast<float>(y) - y0;
    // Columns where |v| <= reach and -1 <= u <= along_end + 0.5 (solved per row).
    float lo = static_cast<float>(bx0) - x0;
    float hi = static_cast<float>(bx1) - x0;
    if (fabsf(uy) > 1e-4f) {
      float a = (ux * py - reach) / uy;
      float b = (ux * py + reach) / uy;
      if (a > b) {
        std::swap(a, b);
      }
      lo = std::max(lo, a);
      hi = std::min(hi, b);
    } else if (fabsf(py) > reach) {
      continue;
    }
    if (fabsf(ux) > 1e-4f) {
      float a = (-1.0f - uy * py) / ux;
      float b = (along_end + 0.5f - uy * py) / ux;
      if (a > b) {
        std::swap(a, b);
      }
      lo = std::max(lo, a);
      hi = std::min(hi, b);
    }
    if (lo > hi) {
      continue;
    }
    const int xa = std::max(bx0, static_cast<int>(floorf(x0 + lo)));
    const int xb = std::min(bx1, static_cast<int>(ceilf(x0 + hi)));
    for (int x = xa; x <= xb; ++x) {
      const float px = static_cast<float>(x) - x0;
      const float u = px * ux + py * uy;
      const float v = fabsf(ux * py - uy * px);
      const float cov = clamp01(across + 0.5f - v) * clamp01(u + 1.0f) *
                        clamp01(along_end + 0.5f - u);
      plot(t, x, y, color, cov);
    }
  }
}

void fillTriangle(const Target& t, float x0, float y0, float x1, float y1, float x2,
                  float y2, uint16_t color) {
  if (!usable(t)) {
    return;
  }
  const float area2 = (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0);
  if (fabsf(area2) < 0.5f) {
    // Degenerate: a sliver the old fill drew as a 1 px line.
    const float ax = std::min({x0, x1, x2});
    const float bx = std::max({x0, x1, x2});
    if (bx - ax >= std::max({y0, y1, y2}) - std::min({y0, y1, y2})) {
      const float lx = (x0 == ax) ? x0 : (x1 == ax ? x1 : x2);
      const float ly = (x0 == ax) ? y0 : (x1 == ax ? y1 : y2);
      const float rx = (x0 == bx) ? x0 : (x1 == bx ? x1 : x2);
      const float ry = (x0 == bx) ? y0 : (x1 == bx ? y1 : y2);
      wideLine(t, lx, ly, rx, ry, 0.5f, color);
    } else {
      const float ay = std::min({y0, y1, y2});
      const float by = std::max({y0, y1, y2});
      const float tx = (y0 == ay) ? x0 : (y1 == ay ? x1 : x2);
      const float bxx = (y0 == by) ? x0 : (y1 == by ? x1 : x2);
      wideLine(t, tx, ay, bxx, by, 0.5f, color);
    }
    return;
  }
  const float vx[3] = {x0, x1, x2};
  const float vy[3] = {y0, y1, y2};
  fillConvex(t, vx, vy, 3, color);
}

void fillConvex(const Target& t, const float* vx, const float* vy, int n, uint16_t color) {
  constexpr int kMaxVerts = 8;
  if (!usable(t) || n < 3 || n > kMaxVerts) {
    return;
  }
  float area2 = 0.0f;
  for (int i = 0; i < n; ++i) {
    const int j = (i + 1) % n;
    area2 += vx[i] * vy[j] - vx[j] * vy[i];
  }
  if (fabsf(area2) < 0.5f) {
    return;
  }
  // Inward unit normals: n . p + c >= 0 inside, for each edge i -> i + 1.
  float nx[kMaxVerts];
  float ny[kMaxVerts];
  float nc[kMaxVerts];
  const float sign = area2 > 0.0f ? 1.0f : -1.0f;
  float minx = vx[0];
  float maxx = vx[0];
  float miny = vy[0];
  float maxy = vy[0];
  for (int i = 0; i < n; ++i) {
    const int j = (i + 1) % n;
    const float ex = vx[j] - vx[i];
    const float ey = vy[j] - vy[i];
    const float el = sqrtf(ex * ex + ey * ey);
    nx[i] = el > 0.0f ? -ey / el * sign : 0.0f;
    ny[i] = el > 0.0f ? ex / el * sign : 0.0f;
    nc[i] = el > 0.0f ? -(nx[i] * vx[i] + ny[i] * vy[i]) : 1e9f;
    minx = std::min(minx, vx[i]);
    maxx = std::max(maxx, vx[i]);
    miny = std::min(miny, vy[i]);
    maxy = std::max(maxy, vy[i]);
  }
  int bx0 = static_cast<int>(floorf(minx)) - 1;
  int bx1 = static_cast<int>(ceilf(maxx)) + 1;
  int by0 = static_cast<int>(floorf(miny)) - 1;
  int by1 = static_cast<int>(ceilf(maxy)) + 1;
  if (!clipBox(t, &bx0, &by0, &bx1, &by1)) {
    return;
  }
  for (int y = by0; y <= by1; ++y) {
    const float fy = static_cast<float>(y);
    for (int x = bx0; x <= bx1; ++x) {
      const float fx = static_cast<float>(x);
      float dmin = 1e9f;
      for (int i = 0; i < n; ++i) {
        dmin = std::min(dmin, nx[i] * fx + ny[i] * fy + nc[i]);
      }
      // The old fill lit pixels whose centers touch an edge: edge half a pixel out.
      plot(t, x, y, color, clamp01(dmin + 0.5f));
    }
  }
}

void boxBlur8(const uint8_t* src, uint8_t* dst, int w, int h, int r, bool horizontal) {
  const int lines = horizontal ? h : w;
  const int len = horizontal ? w : h;
  const int step = horizontal ? 1 : w;
  const int line_step = horizontal ? w : 1;
  const int div = 2 * r + 1;
  for (int l = 0; l < lines; ++l) {
    const uint8_t* in = src + static_cast<size_t>(l) * static_cast<size_t>(line_step);
    uint8_t* out = dst + static_cast<size_t>(l) * static_cast<size_t>(line_step);
    int sum = 0;
    for (int i = 0; i <= r && i < len; ++i) {
      sum += in[i * step];
    }
    for (int i = 0; i < len; ++i) {
      out[i * step] = static_cast<uint8_t>((sum + div / 2) / div);
      const int add = i + r + 1;
      const int sub = i - r;
      if (add < len) {
        sum += in[add * step];
      }
      if (sub >= 0) {
        sum -= in[sub * step];
      }
    }
  }
}

}  // namespace hardware::aa
