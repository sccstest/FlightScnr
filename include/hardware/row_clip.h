#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace hardware {

/**
 * Clip for run-based drawing into a RAM target (icon runs, cached tags): which x spans
 * of each row may be painted. Drawing through it lights exactly the pixels, with
 * exactly the values, that drawing unclipped would inside those spans, and leaves
 * every other pixel alone. The radar's region rebuilds use it to repaint only the part
 * of an item that lies in the region.
 *
 * A view of a table the owner fills: rows y0 .. y0 + rows - 1, each with counts[r]
 * spans as [x0, x1) pairs (sorted, disjoint) at spans + r * stride. Rows outside the
 * table have none.
 */
class RowClip {
 public:
  RowClip(int y0, int rows, const uint8_t* counts, const int16_t* spans, int stride)
      : y0_(y0), rows_(rows), counts_(counts), spans_(spans), stride_(stride) {}

  /** Paintable spans of row y as [x0, x1) pairs in *out; returns how many. */
  int spans(int y, const int16_t** out) const {
    const int r = y - y0_;
    if (r < 0 || r >= rows_) {
      return 0;
    }
    *out = spans_ + static_cast<size_t>(r) * static_cast<size_t>(stride_);
    return counts_[r];
  }

 private:
  int y0_;
  int rows_;
  const uint8_t* counts_;
  const int16_t* spans_;
  int stride_;
};

/** fn(a, b) for each part [a, b) of [x0, x1) on row y that `clip` lets through; the
 *  whole of it without a clip. */
template <typename Fn>
inline void forEachClipped(const RowClip* clip, int y, int x0, int x1, Fn&& fn) {
  if (x1 <= x0) {
    return;
  }
  if (clip == nullptr) {
    fn(x0, x1);
    return;
  }
  const int16_t* s = nullptr;
  const int n = clip->spans(y, &s);
  for (int i = 0; i < n; ++i) {
    const int a = std::max<int>(x0, s[2 * i]);
    const int b = std::min<int>(x1, s[2 * i + 1]);
    if (a < b) {
      fn(a, b);
    }
  }
}

/** forEachClipped() for runs that come row by row (icon spans, tag runs): keeps the
 *  current row's spans, so runs on rows the clip leaves out cost one compare. */
class ClipCursor {
 public:
  explicit ClipCursor(const RowClip* clip) : clip_(clip) {}

  template <typename Fn>
  void run(int y, int x0, int x1, Fn&& fn) {
    if (x1 <= x0) {
      return;
    }
    if (clip_ == nullptr) {
      fn(x0, x1);
      return;
    }
    if (y != y_) {
      y_ = y;
      n_ = clip_->spans(y, &s_);
    }
    for (int i = 0; i < n_; ++i) {
      const int a = std::max<int>(x0, s_[2 * i]);
      const int b = std::min<int>(x1, s_[2 * i + 1]);
      if (a < b) {
        fn(a, b);
      }
    }
  }

 private:
  const RowClip* clip_;
  int y_ = -0x7FFFFFFF;
  int n_ = 0;
  const int16_t* s_ = nullptr;
};

}  // namespace hardware
