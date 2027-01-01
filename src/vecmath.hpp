// Distance functions over raw float arrays.
#pragma once
#include <cmath>
#include <cstddef>
#include <string>

namespace quarry {

enum class Metric { Cosine, Dot, L2 };

inline const char* metricName(Metric m) {
  switch (m) {
    case Metric::Cosine: return "cosine";
    case Metric::Dot: return "dot";
    default: return "l2";
  }
}

inline bool parseMetric(const std::string& s, Metric& out) {
  if (s == "cosine") { out = Metric::Cosine; return true; }
  if (s == "dot") { out = Metric::Dot; return true; }
  if (s == "l2") { out = Metric::L2; return true; }
  return false;
}

// Sums `term(i)` in sixteen independent lanes. The compiler turns them into
// vector registers without -ffast-math, and with several registers in flight
// one addition does not have to wait for the last to finish.
template <class Term>
inline float sumLanes(size_t n, Term term) {
  constexpr size_t kLanes = 16;
  float lane[kLanes] = {};
  size_t i = 0;
  for (; i + kLanes <= n; i += kLanes)
    for (size_t j = 0; j < kLanes; ++j) lane[j] += term(i + j);
  for (size_t j = 0; i < n; ++i, ++j) lane[j] += term(i);
  for (size_t width = kLanes / 2; width > 0; width /= 2)
    for (size_t j = 0; j < width; ++j) lane[j] += lane[j + width];
  return lane[0];
}

inline float dot(const float* a, const float* b, size_t n) {
  return sumLanes(n, [a, b](size_t i) { return a[i] * b[i]; });
}

inline float l2sq(const float* a, const float* b, size_t n) {
  return sumLanes(n, [a, b](size_t i) { const float d = a[i] - b[i]; return d * d; });
}

// Asks for a vector to be brought into the cache while others are worked on.
inline void prefetch(const float* v, size_t n) {
#if defined(__GNUC__) || defined(__clang__)
  for (size_t i = 0; i < n && i < 256; i += 16) __builtin_prefetch(v + i);
#else
  (void)v; (void)n;
#endif
}

// Returns false for a zero vector, which has no direction to normalise.
inline bool normalize(float* v, size_t n) {
  float s = std::sqrt(dot(v, v, n));
  if (!(s > 1e-15f) || !std::isfinite(s)) {
    // The squares overflowed or vanished. Bring the largest value to 1 first.
    float top = 0;
    for (size_t i = 0; i < n; ++i) top = std::fmax(top, std::fabs(v[i]));
    if (!(top > 0.0f) || !std::isfinite(top)) return false;
    for (size_t i = 0; i < n; ++i) v[i] /= top;
    s = std::sqrt(dot(v, v, n));
  }
  float inv = 1.0f / s;
  for (size_t i = 0; i < n; ++i) v[i] *= inv;
  return true;
}

// Smaller is closer for every metric. Cosine expects unit vectors.
inline float distance(Metric m, const float* a, const float* b, size_t n) {
  switch (m) {
    case Metric::Cosine: return 1.0f - dot(a, b, n);
    case Metric::Dot: return -dot(a, b, n);
    default: return l2sq(a, b, n);
  }
}

// A score where larger is better, for showing to people.
inline float similarity(Metric m, float dist) {
  switch (m) {
    case Metric::Cosine: return 1.0f - dist;
    case Metric::Dot: return -dist;
    default: return 1.0f / (1.0f + dist);
  }
}

}  // namespace quarry
