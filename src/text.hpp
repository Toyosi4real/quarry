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

  void clear() { postings_.clear(); lengths_.clear(); gone_.clear(); goneIn_.clear(); totalLength_ = 0; withText_ = 0; }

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

  // Takes a deleted or replaced document out of the statistics, given the
  // tokens it was added with. Its entries stay in the lists until the index is
  // rebuilt, but it no longer counts towards how common a word is or how long
  // an average text is, so scores are the same before and after compaction.
  void remove(uint32_t doc, const std::vector<std::string>& tokens) {
    if (doc >= lengths_.size() || (doc < gone_.size() && gone_[doc])) return;
    if (gone_.size() <= doc) gone_.resize(size_t(doc) + 1, 0);
    gone_[doc] = 1;
    if (tokens.empty()) return;
    totalLength_ -= lengths_[doc];
    --withText_;
    std::vector<std::string> terms = uniqueTerms(tokens);
    for (const auto& term : terms) ++goneIn_[term];
  }

  std::vector<Hit> search(const std::vector<std::string>& query, size_t k,
                          const std::vector<uint8_t>* allow) const {
    std::vector<Hit> out;
    if (withText_ == 0 || k == 0) return out;
    const double avg = averageLength();
    std::unordered_map<uint32_t, float> scores;
    for (const auto& term : uniqueTerms(query)) {
      auto it = postings_.find(term);
      if (it == postings_.end()) continue;
      const auto& list = it->second;
      const size_t df = documentsWith(term, list.size());
      if (df == 0) continue;
      const double idf = termWeight(df);
      for (const Posting& p : list) {
        if ((allow && !(*allow)[p.doc]) || (p.doc < gone_.size() && gone_[p.doc])) continue;
        scores[p.doc] += float(idf * occurrenceWeight(p.tf, lengths_[p.doc], avg));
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

  // How one document's score for a query is made up, term by term. It runs
  // the same arithmetic as search(), in the same order, so `score` is the
  // number search() ranks by. Only the documents being explained are visited.
  struct TermPart {
    std::string term;
    uint32_t tf = 0;        // times the term occurs in the document
    uint32_t df = 0;        // documents that contain the term
    double idf = 0;         // weight for how rare the term is
    double tfWeight = 0;    // occurrences after saturation and length normalisation
    float score = 0;        // idf * tfWeight, what the term adds
  };
  struct Explanation {
    float score = 0;
    uint32_t length = 0;       // words in the document
    double averageLength = 0;  // words in an average document
    double lengthNorm = 0;     // above 1 for a longer than average document, which lowers its score
    uint32_t documents = 0;    // documents with text
    std::vector<TermPart> terms;
  };
  Explanation explain(const std::vector<std::string>& query, uint32_t doc) const {
    Explanation e;
    e.documents = withText_;
    if (withText_ == 0) return e;
    e.averageLength = averageLength();
    e.length = doc < lengths_.size() ? lengths_[doc] : 0;
    e.lengthNorm = lengthNorm(e.length, e.averageLength);
    for (const auto& term : uniqueTerms(query)) {
      TermPart part;
      part.term = term;
      auto it = postings_.find(term);
      if (it != postings_.end()) {
        const auto& list = it->second;
        part.df = uint32_t(documentsWith(term, list.size()));
        part.idf = part.df ? termWeight(part.df) : 0.0;
        // Documents are added in increasing order, so each list is sorted.
        auto at = std::lower_bound(list.begin(), list.end(), doc, [](const Posting& p, uint32_t d) { return p.doc < d; });
        if (at != list.end() && at->doc == doc && !(doc < gone_.size() && gone_[doc])) {
          part.tf = at->tf;
          part.tfWeight = occurrenceWeight(at->tf, e.length, e.averageLength);
          part.score = float(part.idf * part.tfWeight);
          e.score += part.score;
        }
      }
      e.terms.push_back(std::move(part));
    }
    return e;
  }

  static constexpr double k1 = 1.2, b = 0.75;

  size_t terms() const { return postings_.size(); }
  uint32_t documents() const { return withText_; }      // documents with text, not counting removed ones
  uint64_t totalLength() const { return totalLength_; } // words across those documents

 private:
  struct Posting { uint32_t doc; uint16_t tf; };

  // Each distinct query term once, in a fixed order, so a score is summed the
  // same way every time.
  static std::vector<std::string> uniqueTerms(const std::vector<std::string>& query) {
    std::vector<std::string> terms = query;
    std::sort(terms.begin(), terms.end());
    terms.erase(std::unique(terms.begin(), terms.end()), terms.end());
    return terms;
  }
  // Documents containing the term, leaving out those since removed.
  size_t documentsWith(const std::string& term, size_t listed) const {
    if (goneIn_.empty()) return listed;
    auto it = goneIn_.find(term);
    return it == goneIn_.end() ? listed : listed - std::min<size_t>(listed, it->second);
  }
  double averageLength() const { return double(totalLength_) / double(withText_); }
  double termWeight(size_t df) const {
    return std::log(1.0 + (double(withText_) - double(df) + 0.5) / (double(df) + 0.5));
  }
  static double lengthNorm(uint32_t length, double avg) { return 1.0 - b + b * double(length) / avg; }
  static double occurrenceWeight(uint32_t count, uint32_t length, double avg) {
    const double tf = count;
    return tf * (k1 + 1.0) / (tf + k1 * lengthNorm(length, avg));
  }
  std::unordered_map<std::string, std::vector<Posting>> postings_;
  std::vector<uint32_t> lengths_;
  std::vector<uint8_t> gone_;                          // per document: removed
  std::unordered_map<std::string, uint32_t> goneIn_;   // per term: removed documents that contain it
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
