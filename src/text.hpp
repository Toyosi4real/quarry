// Tokeniser, BM25 keyword index and the built-in hashing embedder.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "vecmath.hpp"

namespace quarry {

// Lower-cased runs of ASCII letters and digits. Bytes above 127 are kept as
// letters, so UTF-8 words stay whole (without case folding).
inline std::vector<std::string> tokenize(std::string_view s) {
  std::vector<std::string> out;
  std::string cur;
  for (unsigned char c : s) {
    bool word = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c >= 128;
    if (word) {
      cur.push_back(char((c >= 'A' && c <= 'Z') ? c + 32 : c));
      if (cur.size() >= 64) { out.push_back(std::move(cur)); cur.clear(); }
    } else if (!cur.empty()) {
      out.push_back(std::move(cur)); cur.clear();
    }
  }
  if (!cur.empty()) out.push_back(std::move(cur));
  return out;
}

class Bm25 {
 public:
  using Hit = std::pair<float, uint32_t>;  // (score, doc), larger score is better

  void clear() { postings_.clear(); lengths_.clear(); totalLength_ = 0; withText_ = 0; }

  // Documents are numbered in the order they are added; pass an empty token
  // list for a document with no text.
  void add(uint32_t doc, const std::vector<std::string>& tokens) {
    if (lengths_.size() <= doc) lengths_.resize(size_t(doc) + 1, 0);
    lengths_[doc] = uint32_t(tokens.size());
    if (tokens.empty()) return;
    totalLength_ += tokens.size();
    ++withText_;
    std::unordered_map<std::string_view, uint32_t> tf;
    for (const auto& t : tokens) ++tf[t];
    for (const auto& [term, n] : tf)
      postings_[std::string(term)].push_back({doc, uint16_t(std::min<uint32_t>(n, 65535))});
  }

  std::vector<Hit> search(const std::vector<std::string>& query, size_t k,
                          const std::vector<uint8_t>* allow) const {
    std::vector<Hit> out;
    if (withText_ == 0 || k == 0) return out;
    std::vector<std::string> terms = query;
    std::sort(terms.begin(), terms.end());
    terms.erase(std::unique(terms.begin(), terms.end()), terms.end());
    const double avg = double(totalLength_) / double(withText_);
    const double k1 = 1.2, b = 0.75;
    std::unordered_map<uint32_t, float> scores;
    for (const auto& term : terms) {
      auto it = postings_.find(term);
      if (it == postings_.end()) continue;
      const auto& list = it->second;
      double idf = std::log(1.0 + (double(withText_) - double(list.size()) + 0.5) / (double(list.size()) + 0.5));
      for (const Posting& p : list) {
        if (allow && !(*allow)[p.doc]) continue;
        double tf = p.tf;
        double norm = tf * (k1 + 1.0) / (tf + k1 * (1.0 - b + b * double(lengths_[p.doc]) / avg));
        scores[p.doc] += float(idf * norm);
      }
    }
    out.reserve(scores.size());
    for (const auto& [doc, s] : scores) out.push_back({s, doc});
    auto better = [](const Hit& a, const Hit& c) { return a.first != c.first ? a.first > c.first : a.second < c.second; };
    if (out.size() > k) {
      std::partial_sort(out.begin(), out.begin() + std::ptrdiff_t(k), out.end(), better);
      out.resize(k);
    } else {
      std::sort(out.begin(), out.end(), better);
    }
    return out;
  }

  size_t terms() const { return postings_.size(); }

 private:
  struct Posting { uint32_t doc; uint16_t tf; };
  std::unordered_map<std::string, std::vector<Posting>> postings_;
  std::vector<uint32_t> lengths_;
  uint64_t totalLength_ = 0;
  uint32_t withText_ = 0;
};

inline uint64_t fnv1a(std::string_view s) {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : s) { h ^= c; h *= 1099511628211ULL; }
  // Final mix so the low bits used for the bucket are well spread.
  h ^= h >> 33; h *= 0xff51afd7ed558ccdULL; h ^= h >> 33;
  return h;
}

// Feature hashing over words, adjacent word pairs and character trigrams.
// It needs no model, so text can be searched out of the box, and the trigrams
// make it tolerant of typos and partial words. It measures overlap in wording,
// not meaning: for semantic search, send vectors from an embedding model.
inline bool hashEmbed(std::string_view text, float* out, size_t dim) {
  std::fill(out, out + dim, 0.0f);
  auto add = [&](std::string_view feature, float weight) {
    uint64_t h = fnv1a(feature);
    out[h % dim] += ((h >> 63) ? -1.0f : 1.0f) * weight;
  };
  std::vector<std::string> tokens = tokenize(text);
  std::string buf;
  for (size_t i = 0; i < tokens.size(); ++i) {
    const std::string& t = tokens[i];
    buf = "w:" + t; add(buf, 1.0f);
    if (i > 0) { buf = "b:" + tokens[i - 1] + " " + t; add(buf, 0.5f); }
    if (t.size() >= 3) {
      std::string padded = "^" + t + "$";
      for (size_t j = 0; j + 3 <= padded.size(); ++j) { buf = "t:" + padded.substr(j, 3); add(buf, 0.5f); }
    }
  }
  return normalize(out, dim);
}

}  // namespace quarry
