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

// Four independent accumulators let the compiler vectorise without -ffast-math.
inline float dot(const float* a, const float* b, size_t n) {
  float s0 = 0, s1 = 0, s2 = 0, s3 = 0;
  size_t i = 0;
  for (; i + 4 <= n; i += 4) {
    s0 += a[i] * b[i];
    s1 += a[i + 1] * b[i + 1];
    s2 += a[i + 2] * b[i + 2];
    s3 += a[i + 3] * b[i + 3];
  }
  for (; i < n; ++i) s0 += a[i] * b[i];
  return (s0 + s1) + (s2 + s3);
}

inline float l2sq(const float* a, const float* b, size_t n) {
  float s0 = 0, s1 = 0, s2 = 0, s3 = 0;
  size_t i = 0;
  for (; i + 4 <= n; i += 4) {
    float d0 = a[i] - b[i], d1 = a[i + 1] - b[i + 1];
    float d2 = a[i + 2] - b[i + 2], d3 = a[i + 3] - b[i + 3];
    s0 += d0 * d0; s1 += d1 * d1; s2 += d2 * d2; s3 += d3 * d3;
  }
  for (; i < n; ++i) { float d = a[i] - b[i]; s0 += d * d; }
  return (s0 + s1) + (s2 + s3);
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
