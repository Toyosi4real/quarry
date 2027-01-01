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

// How many characters a UTF-8 text holds, for limits stated in characters.
inline size_t characters(const std::string& s) {
  return size_t(std::count_if(s.begin(), s.end(), [](char c) { return (static_cast<unsigned char>(c) & 0xC0) != 0x80; }));
}

// Reads one character of UTF-8 at `i` and moves past it. A byte that does not
// belong to a valid sequence is returned as it is, with `raw` set.
inline char32_t nextChar(std::string_view s, size_t& i, bool& raw) {
  const auto byte = [&](size_t at) { return static_cast<unsigned char>(s[at]); };
  const unsigned char c = byte(i++);
  raw = false;
  if (c < 0x80) return c;
  const size_t more = c >= 0xF0 && c < 0xF5 ? 3 : c >= 0xE0 && c < 0xF0 ? 2 : c >= 0xC2 && c < 0xE0 ? 1 : 0;
  char32_t cp = more == 3 ? c & 0x07 : more == 2 ? c & 0x0F : c & 0x1F;
  raw = more == 0 || i + more > s.size();
  for (size_t j = 0; !raw && j < more; ++j) {
    if ((byte(i + j) & 0xC0) != 0x80) raw = true;
    cp = (cp << 6) | (byte(i + j) & 0x3F);
  }
  if (raw) return c;
  i += more;
  return cp;
}

inline void appendChar(std::string& out, char32_t c) {
  if (c < 0x80) out.push_back(char(c));
  else if (c < 0x800) { out.push_back(char(0xC0 | (c >> 6))); out.push_back(char(0x80 | (c & 0x3F))); }
  else if (c < 0x10000) { out.push_back(char(0xE0 | (c >> 12))); out.push_back(char(0x80 | ((c >> 6) & 0x3F))); out.push_back(char(0x80 | (c & 0x3F))); }
  else { out.push_back(char(0xF0 | (c >> 18))); out.push_back(char(0x80 | ((c >> 12) & 0x3F))); out.push_back(char(0x80 | ((c >> 6) & 0x3F))); out.push_back(char(0x80 | (c & 0x3F))); }
}

// The first `limit` bytes of a text, or a few less so as not to end inside a
// character. `cut` is added to show that something is missing.
inline std::string clip(std::string text, size_t limit, std::string_view cut = "...") {
  if (text.size() <= limit) return text;
  while (limit > 0 && (static_cast<unsigned char>(text[limit]) & 0xC0) == 0x80) --limit;
  text.resize(limit);
  return text.append(cut);
}

// Characters outside ASCII that separate words: punctuation, spaces, symbols.
// Keep in step with WORD in ui/app.js.
inline bool separates(char32_t c) {
  return (c >= 0x80 && c < 0xC0 && c != 0xAA && c != 0xB2 && c != 0xB3 && c != 0xB5 && c != 0xB9 && c != 0xBA && !(c >= 0xBC && c <= 0xBE)) ||
         c == 0xD7 || c == 0xF7 || (c >= 0x2000 && c <= 0x206F) || (c >= 0x20A0 && c <= 0x20CF) || (c >= 0x2190 && c <= 0x2BFF) ||
         (c >= 0x3000 && c <= 0x3004) || (c >= 0x3008 && c <= 0x3020) || c == 0x3030 || c == 0x30FB || (c >= 0xFE10 && c <= 0xFE1F) ||
         (c >= 0xFE30 && c <= 0xFE6F) || (c >= 0xFF01 && c <= 0xFF0F) || (c >= 0xFF1A && c <= 0xFF20) || (c >= 0xFF3B && c <= 0xFF40) ||
         (c >= 0xFF5B && c <= 0xFF65) || c == 0xFFFD;
}

// Marks that sit inside a word without being seen: soft hyphens, joiners.
inline bool invisible(char32_t c) { return c == 0xAD || c == 0x200C || c == 0x200D || c == 0x2060 || c == 0xFEFF || (c >= 0xFE00 && c <= 0xFE0F); }

// Lower case for Latin, Greek and Cyrillic letters, and plain forms for the
// full-width letters and digits of East Asian text.
inline char32_t foldCase(char32_t c) {
  if (c < 0x80) return c >= 'A' && c <= 'Z' ? c + 32 : c;
  if (c >= 0xC0 && c <= 0xDE) return c == 0xD7 ? c : c + 32;
  if (c >= 0x100 && c <= 0x17F) {
    if (c == 0x130) return 'i';
    if (c == 0x178) return 0xFF;
    if (c == 0x17F) return 's';
    if (c == 0x131 || c == 0x138 || c == 0x149) return c;
    const bool oddUpper = (c >= 0x139 && c <= 0x148) || c >= 0x179;
    return (c & 1) == (oddUpper ? 1u : 0u) ? c + 1 : c;
  }
  if (c >= 0x391 && c <= 0x3AB && c != 0x3A2) return c + 32;
  if (c == 0x386) return 0x3AC;
  if (c >= 0x388 && c <= 0x38A) return c + 37;
  if (c == 0x38C) return 0x3CC;
  if (c == 0x38E || c == 0x38F) return c + 63;
  if (c == 0x3C2) return 0x3C3;   // a sigma that ends a word
  if (c >= 0x410 && c <= 0x42F) return c + 32;
  if (c >= 0x400 && c <= 0x40F) return c + 80;
  if ((c >= 0x460 && c <= 0x481) || (c >= 0x48A && c <= 0x4BF) || (c >= 0x4D0 && c <= 0x52F) || (c >= 0x1E00 && c <= 0x1E95) ||
      (c >= 0x1EA0 && c <= 0x1EFF)) return c | 1;
  if (c >= 0xFF21 && c <= 0xFF3A) return c - 0xFF21 + 'a';
  if (c >= 0xFF41 && c <= 0xFF5A) return c - 0xFF41 + 'a';
  if (c >= 0xFF10 && c <= 0xFF19) return c - 0xFF10 + '0';
  return c;
}

// Chinese characters and Japanese kana, which are written without spaces.
inline bool unspaced(char32_t c) {
  return (c >= 0x3040 && c <= 0x30FF && c != 0x30FB) || (c >= 0x3400 && c <= 0x4DBF) || (c >= 0x4E00 && c <= 0x9FFF) ||
         (c >= 0xF900 && c <= 0xFAFF) || (c >= 0x20000 && c <= 0x3134F);
}

// The words of a text, for the keyword index: runs of letters and digits in
// lower case. Text written without spaces is cut into overlapping pairs of
// characters, so a word is found inside a sentence.
inline std::vector<std::string> tokenize(std::string_view s) {
  std::vector<std::string> out;
  std::string cur, previous;   // the word being read; the last unspaced character
  bool paired = false;         // whether `previous` is already part of a pair
  auto endWord = [&] { if (!cur.empty()) { out.push_back(std::move(cur)); cur.clear(); } };
  auto endRun = [&] {
    if (!previous.empty() && !paired) out.push_back(previous);
    previous.clear(); paired = false;
  };
  for (size_t i = 0; i < s.size();) {
    bool raw = false;
    const char32_t c = nextChar(s, i, raw);
    if (raw) { endRun(); cur.push_back(char(c)); }
    else if (c >= 0x80 && invisible(c)) continue;
    else if (c < 0x80 ? !((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) : separates(c)) { endWord(); endRun(); continue; }
    else if (unspaced(c)) {
      endWord();
      std::string one;
      appendChar(one, c);
      if (!previous.empty()) { out.push_back(previous + one); paired = true; }
      previous = std::move(one);
      continue;
    } else {
      endRun();
      if (cur.size() > 60 && c >= 0x80) endWord();   // never cut a character in two
      appendChar(cur, foldCase(c));
    }
    if (cur.size() >= 64) endWord();
  }
  endWord();
  endRun();
  return out;
}

// The words the built-in embedder hashes: runs of ASCII letters and digits in
// lower case, with every byte above 127 counted as a letter. It is simpler than
// tokenize() and must stay as it is: vectors made with it are already stored,
// and a query is only comparable with them if it is split the same way.
inline std::vector<std::string> embedderWords(std::string_view s) {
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
    // Scores are added up in a table with a slot per document, kept from one
    // search to the next by each thread. Every score is above zero, so a slot
    // that reads zero is a document not seen yet.
    static thread_local std::vector<float> scores;
    static thread_local std::vector<uint32_t> seen;
    if (scores.size() < lengths_.size()) scores.resize(lengths_.size(), 0.0f);
    seen.clear();
    for (const auto& term : uniqueTerms(query)) {
      auto it = postings_.find(term);
      if (it == postings_.end()) continue;
      const auto& list = it->second;
      const size_t df = documentsWith(term, list.size());
      if (df == 0) continue;
      const double idf = termWeight(df);
      for (const Posting& p : list) {
        if ((allow && !(*allow)[p.doc]) || (p.doc < gone_.size() && gone_[p.doc])) continue;
        float& score = scores[p.doc];
        if (score == 0.0f) seen.push_back(p.doc);
        score += float(idf * occurrenceWeight(p.tf, lengths_[p.doc], avg));
      }
    }
    out.reserve(seen.size());
    for (const uint32_t doc : seen) { out.push_back({scores[doc], doc}); scores[doc] = 0.0f; }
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
  std::vector<std::string> tokens = embedderWords(text);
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
