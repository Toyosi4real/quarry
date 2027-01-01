// Vectors kept as one signed byte a number instead of four bytes, each vector
// with a scale of its own: its largest value becomes 127 and the rest are
// rounded to the nearest step. How far that can put a distance out is known,
// which is what lets a search tell when it has looked at enough full vectors.
#pragma once
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <vector>

#include "vecmath.hpp"

namespace quarry {

// A quantised vector: each number is `v[i] * scale`.
struct Code { const int8_t* v = nullptr; float scale = 0; };

// Writes the code of `v` to `out` and returns its scale, 0 for a zero vector.
inline float quantise(const float* v, int8_t* out, size_t n) {
  float top = 0;
  for (size_t i = 0; i < n; ++i) top = std::max(top, std::fabs(v[i]));
  const float scale = top / 127.0f;
  if (!(scale > 0)) { std::fill(out, out + n, int8_t(0)); return 0; }
  for (size_t i = 0; i < n; ++i) out[i] = int8_t(std::clamp(std::nearbyint(v[i] / scale), -127.0f, 127.0f));
  return scale;
}

// At most 4096 * 127 * 127, which fits with room to spare.
inline int32_t dot(const int8_t* a, const int8_t* b, size_t n) {
  int32_t sum = 0;
  for (size_t i = 0; i < n; ++i) sum += int32_t(a[i]) * int32_t(b[i]);
  return sum;
}

// The same distances as vecmath.hpp, between two codes: quick, in whole
// numbers, for walking the graph.
inline float distance(Metric m, Code a, Code b, size_t n) {
  if (m == Metric::L2) {
    const double sa = a.scale, sb = b.scale;
    const double d = sa * sa * dot(a.v, a.v, n) + sb * sb * dot(b.v, b.v, n) - 2 * sa * sb * dot(a.v, b.v, n);
    return float(std::clamp(d, 0.0, double(FLT_MAX)));
  }
  const float p = float(dot(a.v, b.v, n)) * a.scale * b.scale;
  return m == Metric::Cosine ? 1.0f - p : -p;
}

// And between a full vector and a code: only the stored side is rounded.
inline float distance(Metric m, const float* q, Code c, size_t n) {
  if (m == Metric::L2) return sumLanes(n, [q, c](size_t i) { const float d = q[i] - float(c.v[i]) * c.scale; return d * d; });
  const float p = sumLanes(n, [q, c](size_t i) { return q[i] * float(c.v[i]); }) * c.scale;
  return m == Metric::Cosine ? 1.0f - p : -p;
}

// The smallest and largest that the true distance can be.
struct Bounds { float least, most; };

// `d` is the distance from a full vector of length `queryLength` to the code.
// Each number of the code is out by at most half a step, so the whole vector by
// at most `off`; the distance follows from that by the triangle inequality (L2)
// or the Cauchy-Schwarz one. The extra hundredth covers rounding in the sums.
inline Bounds boundsOf(Metric m, float d, float queryLength, Code c, size_t n) {
  const float off = 0.505f * c.scale * std::sqrt(float(n)) + FLT_MIN;
  if (m == Metric::L2) {
    if (!(d < FLT_MAX)) return {0, FLT_MAX};   // rounding took it past the largest float: read it
    const float far = std::sqrt(d), slack = off + 2e-5f * far;
    const float near = std::max(far - slack, 0.0f);
    return {near * near, (far + slack) * (far + slack)};
  }
  const float slack = queryLength * off + 1e-6f * (m == Metric::Cosine ? 1.0f : std::fabs(d));
  return {d - slack, d + slack};
}

// The codes of all vectors of a collection, one after the other.
class Codes {
 public:
  explicit Codes(size_t dim) : dim_(dim) {}

  size_t size() const { return scales_.size(); }
  Code operator[](uint32_t id) const { return {codes_.data() + size_t(id) * dim_, scales_[id]}; }

  void add(const float* v) {
    codes_.resize(codes_.size() + dim_);
    scales_.push_back(quantise(v, codes_.data() + codes_.size() - dim_, dim_));
  }
  void add(Code c) {
    codes_.insert(codes_.end(), c.v, c.v + dim_);
    scales_.push_back(c.scale);
  }
  void reserve(size_t n) { codes_.reserve(n * dim_); scales_.reserve(n); }
  void swap(Codes& other) { codes_.swap(other.codes_); scales_.swap(other.scales_); }
  size_t bytes() const { return codes_.size() + scales_.size() * sizeof(float); }

 private:
  size_t dim_;
  std::vector<int8_t> codes_;
  std::vector<float> scales_;
};

}  // namespace quarry
