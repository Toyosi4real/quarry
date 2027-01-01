// Hierarchical navigable small world graph (Malkov & Yashunin, 2018).
//
// Nodes are numbered 0..n-1 in insertion order and their vectors live in an
// arena owned by the caller, in full or as 8-bit codes. Deletion is by tombstone: the caller passes an
// "allow" bitmap at query time and dead nodes stay in the graph as bridges.
//
// Nodes with exactly the same vector are kept off the graph proper: the first
// one is linked as usual and the others hang from it in a chain. Linked
// normally, a few dozen copies fill each other's neighbour lists and cut
// themselves, and whatever lay behind them, off from the rest.
#pragma once
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <istream>
#include <limits>
#include <ostream>
#include <random>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "quantise.hpp"
#include "vecmath.hpp"

namespace quarry {

class Hnsw {
 public:
  using Cand = std::pair<float, uint32_t>;  // (distance, node)
  // Fetches the full vector of a node. It need only last until the next call.
  using FullVector = std::function<const float*(uint32_t)>;

  struct Stats {
    uint32_t nodes = 0;
    int maxLevel = -1;
    std::vector<uint32_t> perLevel;      // nodes whose top level is i
    std::vector<uint32_t> degreeHist;    // level-0 degree -> node count
    double avgDegree = 0;                // over the nodes that are linked, not their copies
    uint32_t copies = 0;                 // nodes chained to an earlier one with the same vector
    size_t linkBytes = 0;
  };

  Hnsw(size_t dim, Metric metric, int M, int efConstruction, const std::vector<float>* arena,
       uint64_t seed = 0x5eed5eedULL)
      : dim_(dim), metric_(metric), M_(std::max(2, M)), M0_(std::max(2, M) * 2),
        efc_(std::max(efConstruction, M)), mult_(1.0 / std::log(double(std::max(2, M)))),
        arena_(arena), seed_(seed), rng_(seed) {}
  // A graph over codes: built and walked by the distances between them.
  Hnsw(size_t dim, Metric metric, int M, int efConstruction, const Codes* codes)
      : Hnsw(dim, metric, M, efConstruction, static_cast<const std::vector<float>*>(nullptr)) { codes_ = codes; }

  uint32_t size() const { return uint32_t(levels_.size()); }
  int M() const { return M_; }
  int efConstruction() const { return efc_; }

  void clear() {
    levels_.clear(); links0_.clear(); upper_.clear(); nextTwin_.clear(); sameVector_.clear(); hashed_ = 0;
    entry_ = 0; maxLevel_ = -1; rng_.seed(seed_);
  }

  // Takes over a graph built with the same settings over another arena, whose
  // vectors are now in this one's.
  void take(Hnsw&& other) {
    const std::vector<float>* mine = arena_;
    const Codes* myCodes = codes_;
    *this = std::move(other);
    arena_ = mine;
    codes_ = myCodes;
  }

  // Adds node `id`, which must equal size() and already be in the arena.
  void insert(uint32_t id) {
    int level = randomLevel();
    const uint32_t twin = lastWithSameVector(id);
    if (twin != kNone) level = 0;
    levels_.push_back(uint8_t(level));
    links0_.resize(links0_.size() + size_t(M0_) + 1, 0);
    upper_.emplace_back(size_t(level) * (size_t(M_) + 1), 0u);
    nextTwin_.push_back(kNone);
    if (twin != kNone) { nextTwin_[twin] = id; return; }

    if (maxLevel_ < 0) { entry_ = id; maxLevel_ = level; return; }

    const Point q = point(id);
    Cand cur{dist(q, entry_), entry_};
    for (int l = maxLevel_; l > level; --l) cur = greedy(q, cur, l);

    std::vector<Cand> found;
    std::vector<uint32_t> chosen;
    for (int l = std::min(level, maxLevel_); l >= 0; --l) {
      searchLayer(q, cur, size_t(efc_), l, nullptr, 0, found);
      // The new node must not link to itself; it is not reachable yet, so it cannot appear.
      select(found, size_t(M_), chosen);
      uint32_t* mine = links(id, l);
      mine[0] = uint32_t(chosen.size());
      std::copy(chosen.begin(), chosen.end(), mine + 1);
      for (uint32_t n : chosen) connect(n, id, l);
      if (!found.empty()) cur = found.front();
    }
    if (level > maxLevel_) { entry_ = id; maxLevel_ = level; }
  }

  // Nearest `k` allowed nodes, closest first. `ef` is the size of the search
  // frontier; larger is more accurate and slower. `maxVisits` (0 = no limit)
  // bounds the work when a filter rejects most of the graph. Over codes the
  // distances are approximate, unless `full` is given to walk by exact ones.
  std::vector<Cand> search(const float* query, size_t k, size_t ef, const std::vector<uint8_t>* allow,
                           size_t maxVisits = 0, const FullVector* full = nullptr) const {
    std::vector<Cand> out;
    if (maxLevel_ < 0 || k == 0) return out;
    Point q{query, {}, full};
    std::vector<int8_t> code;
    if (codes_ && !full) { code.resize(dim_); q.code.scale = quantise(query, code.data(), dim_); q.code.v = code.data(); }
    Cand cur{dist(q, entry_), entry_};
    for (int l = maxLevel_; l > 0; --l) cur = greedy(q, cur, l);
    searchLayer(q, cur, std::max(ef, k), 0, allow, maxVisits, out);
    addTwins(allow, k, out);
    if (out.size() > k) out.resize(k);
    return out;
  }

  Stats stats() const {
    Stats s;
    s.nodes = size();
    s.maxLevel = maxLevel_;
    s.perLevel.assign(size_t(std::max(maxLevel_, 0)) + 1, 0);
    s.degreeHist.assign(size_t(M0_) + 1, 0);
    std::vector<uint8_t> copy(s.nodes, 0);
    for (uint32_t t : nextTwin_) if (t != kNone) { copy[t] = 1; ++s.copies; }
    uint64_t total = 0;
    for (uint32_t i = 0; i < s.nodes; ++i) {
      if (copy[i]) continue;
      if (levels_[i] < s.perLevel.size()) s.perLevel[levels_[i]]++;
      uint32_t deg = links(i, 0)[0];
      s.degreeHist[std::min<uint32_t>(deg, uint32_t(M0_))]++;
      total += deg;
      s.linkBytes += upper_[i].size() * sizeof(uint32_t);
    }
    s.linkBytes += (links0_.size() + nextTwin_.size()) * sizeof(uint32_t);
    s.avgDegree = s.nodes > s.copies ? double(total) / (s.nodes - s.copies) : 0;
    return s;
  }

  // What a walk over every node and link found.
  struct Health {
    bool ok = true;
    std::string problem;     // the first inconsistency, when not ok
    uint64_t links = 0;      // links on all levels
    uint32_t reachable = 0;  // nodes reached from the entry point along base-layer links
  };

  // Checks that the graph is one a search can walk safely: every link points
  // at a node that exists on that level, no node links to itself or twice to
  // the same neighbour, and no list is over its limit. Then counts the nodes
  // the entry point can reach.
  Health check() const {
    Health h;
    const uint32_t n = size();
    auto bad = [&h](const std::string& what) { if (h.ok) { h.ok = false; h.problem = what; } };
    if (links0_.size() != size_t(n) * (size_t(M0_) + 1) || upper_.size() != n || nextTwin_.size() != n) { bad("the link tables do not match the number of nodes"); return h; }
    if (n == 0) { if (maxLevel_ != -1) bad("an empty graph has a top level"); return h; }
    if (entry_ >= n || maxLevel_ < 0 || int(levels_[entry_]) != maxLevel_) { bad("the entry point is not a node on the top level"); return h; }
    std::vector<uint32_t> stamp(n, 0);
    uint32_t round = 0;
    for (uint32_t i = 0; i < n && h.ok; ++i) {
      const std::string node = "node " + std::to_string(i);
      if (nextTwin_[i] != kNone) {
        if (nextTwin_[i] >= n || nextTwin_[i] <= i) { bad(node + " is chained to a node that does not exist or is older"); break; }
        if (!sameVector(i, nextTwin_[i])) { bad(node + " is chained to a node with a different vector"); break; }
      }
      if (int(levels_[i]) > maxLevel_) { bad(node + " is above the top level"); break; }
      if (upper_[i].size() != size_t(levels_[i]) * (size_t(M_) + 1)) { bad(node + " has link lists for the wrong number of levels"); break; }
      for (int l = 0; l <= int(levels_[i]) && h.ok; ++l) {
        const uint32_t* list = links(i, l);
        if (list[0] > cap(l)) { bad(node + " has more links than level " + std::to_string(l) + " allows"); break; }
        if (++round == 0) { std::fill(stamp.begin(), stamp.end(), 0u); round = 1; }
        for (uint32_t j = 0; j < list[0]; ++j) {
          const uint32_t to = list[j + 1];
          if (to >= n) { bad(node + " links to a node that does not exist"); break; }
          if (to == i) { bad(node + " links to itself"); break; }
          if (int(levels_[to]) < l) { bad(node + " links on level " + std::to_string(l) + " to a node that is not on it"); break; }
          if (stamp[to] == round) { bad(node + " links twice to the same neighbour"); break; }
          stamp[to] = round;
          ++h.links;
        }
      }
    }
    if (!h.ok) return h;
    std::vector<uint8_t> seen(n, 0);
    std::vector<uint32_t> queue{entry_};
    seen[entry_] = 1;
    for (size_t at = 0; at < queue.size(); ++at) {
      const uint32_t* list = links(queue[at], 0);
      for (uint32_t j = 0; j < list[0]; ++j)
        if (!seen[list[j + 1]]) { seen[list[j + 1]] = 1; queue.push_back(list[j + 1]); }
      const uint32_t twin = nextTwin_[queue[at]];
      if (twin != kNone && !seen[twin]) { seen[twin] = 1; queue.push_back(twin); }
    }
    h.reachable = uint32_t(queue.size());
    return h;
  }

  void save(std::ostream& os) const {
    put(os, uint32_t(M_)); put(os, uint32_t(efc_)); put(os, uint32_t(dim_));
    put(os, size()); put(os, entry_); put(os, int32_t(maxLevel_));
    os.write(reinterpret_cast<const char*>(levels_.data()), std::streamsize(levels_.size()));
    os.write(reinterpret_cast<const char*>(links0_.data()), std::streamsize(links0_.size() * sizeof(uint32_t)));
    for (const auto& u : upper_)
      os.write(reinterpret_cast<const char*>(u.data()), std::streamsize(u.size() * sizeof(uint32_t)));
    os.write(reinterpret_cast<const char*>(nextTwin_.data()), std::streamsize(nextTwin_.size() * sizeof(uint32_t)));
  }

  // Loads a graph written by save(). Returns false, leaving the graph empty,
  // if the stream does not describe a graph with these parameters.
  bool load(std::istream& is) {
    clear();
    uint32_t m = 0, efc = 0, dim = 0, n = 0, entry = 0; int32_t maxLevel = -1;
    if (!get(is, m) || !get(is, efc) || !get(is, dim) || !get(is, n) || !get(is, entry) || !get(is, maxLevel))
      return false;
    if (int(m) != M_ || dim != dim_ || (n > 0 && (entry >= n || maxLevel < 0 || maxLevel > 64))) return false;
    std::vector<uint8_t> levels(n);
    std::vector<uint32_t> links0(size_t(n) * (size_t(M0_) + 1));
    if (!is.read(reinterpret_cast<char*>(levels.data()), std::streamsize(n))) return false;
    if (!is.read(reinterpret_cast<char*>(links0.data()), std::streamsize(links0.size() * sizeof(uint32_t)))) return false;
    // A search starts at the entry point on the top level and reads its links
    // there, so the entry point must reach that level and no node may be above it.
    if (n > 0 && int32_t(levels[entry]) != maxLevel) return false;
    std::vector<std::vector<uint32_t>> upper(n);
    for (uint32_t i = 0; i < n; ++i) {
      if (int32_t(levels[i]) > maxLevel) return false;
      upper[i].resize(size_t(levels[i]) * (size_t(M_) + 1));
      if (!upper[i].empty() &&
          !is.read(reinterpret_cast<char*>(upper[i].data()), std::streamsize(upper[i].size() * sizeof(uint32_t))))
        return false;
    }
    // Files written before equal vectors were chained end here.
    std::vector<uint32_t> nextTwin(n, kNone);
    if (n > 0 && is.peek() != std::istream::traits_type::eof()) {
      if (!is.read(reinterpret_cast<char*>(nextTwin.data()), std::streamsize(size_t(n) * sizeof(uint32_t)))) return false;
      // Each copy is newer than the one before it. Were one older, the chain
      // could run in a ring, and a search would follow it for ever.
      for (uint32_t i = 0; i < n; ++i) if (nextTwin[i] != kNone && (nextTwin[i] >= n || nextTwin[i] <= i)) return false;
    }
    // Reject any link that points outside the graph: a corrupt file must not crash a search.
    for (uint32_t i = 0; i < n; ++i) {
      const uint32_t* l0 = links0.data() + size_t(i) * (size_t(M0_) + 1);
      if (l0[0] > uint32_t(M0_)) return false;
      for (uint32_t j = 0; j < l0[0]; ++j) if (l0[j + 1] >= n) return false;
      for (int l = 1; l <= levels[i]; ++l) {
        const uint32_t* lu = upper[i].data() + size_t(l - 1) * (size_t(M_) + 1);
        if (lu[0] > uint32_t(M_)) return false;
        for (uint32_t j = 0; j < lu[0]; ++j) if (lu[j + 1] >= n || levels[lu[j + 1]] < l) return false;
      }
    }
    levels_ = std::move(levels); links0_ = std::move(links0); upper_ = std::move(upper); nextTwin_ = std::move(nextTwin);
    entry_ = entry; maxLevel_ = n ? maxLevel : -1;
    rng_.seed(seed_ ^ (uint64_t(n) * 0x9e3779b97f4a7c15ULL));
    return true;
  }

 private:
  static constexpr uint32_t kNone = UINT32_MAX;

  struct Twins { uint32_t first, last; };

  // The newest node whose vector is byte for byte that of `id`, or kNone. Then
  // `id` is remembered in its place. The table is filled on demand, so a graph
  // that is only loaded and searched has none.
  uint32_t lastWithSameVector(uint32_t id) {
    for (; hashed_ < id; ++hashed_) rememberVector(hashed_);
    hashed_ = id + 1;
    return rememberVector(id);
  }
  uint32_t rememberVector(uint32_t id) {
    const auto [at, isNew] = sameVector_.try_emplace(hashVector(id), Twins{id, id});
    if (isNew || !sameVector(at->second.first, id)) return kNone;
    return std::exchange(at->second.last, id);
  }
  uint64_t hashVector(uint32_t id) const {
    uint64_t h = 14695981039346656037ULL;
    auto mix = [&h](uint32_t bits) { h = (h ^ bits) * 0x9e3779b97f4a7c15ULL; h ^= h >> 32; };
    if (codes_) {
      const Code c = (*codes_)[id];
      mix(std::bit_cast<uint32_t>(c.scale));
      for (size_t j = 0; j < dim_; ++j) mix(uint8_t(c.v[j]));
      return h;
    }
    const float* v = vec(id);
    for (size_t j = 0; j < dim_; ++j) mix(std::bit_cast<uint32_t>(v[j]));
    return h;
  }
  // Whether two nodes have the same vector, as it is stored here.
  bool sameVector(uint32_t a, uint32_t b) const {
    if (!codes_) return std::memcmp(vec(a), vec(b), dim_ * sizeof(float)) == 0;
    const Code x = (*codes_)[a], y = (*codes_)[b];
    return x.scale == y.scale && std::memcmp(x.v, y.v, dim_) == 0;
  }

  template <class T> static void put(std::ostream& os, T v) { os.write(reinterpret_cast<const char*>(&v), sizeof v); }
  template <class T> static bool get(std::istream& is, T& v) { return bool(is.read(reinterpret_cast<char*>(&v), sizeof v)); }

  const float* vec(uint32_t id) const { return arena_->data() + size_t(id) * dim_; }

  // What distances are measured from: a node of this graph or a query.
  struct Point { const float* v; Code code; const FullVector* full; };
  Point point(uint32_t id) const {
    return codes_ ? Point{nullptr, (*codes_)[id], nullptr} : Point{vec(id), {}, nullptr};
  }
  float dist(const Point& a, uint32_t b) const {
    if (a.full) return distance(metric_, a.v, (*a.full)(b), dim_);
    if (codes_) return distance(metric_, a.code, (*codes_)[b], dim_);
    return distance(metric_, a.v, vec(b), dim_);
  }
  void fetchAhead(uint32_t id) const {
    if (codes_) prefetch(reinterpret_cast<const float*>((*codes_)[id].v), dim_ / sizeof(float));
    else prefetch(vec(id), dim_);
  }
  size_t cap(int level) const { return size_t(level == 0 ? M0_ : M_); }

  uint32_t* links(uint32_t id, int level) {
    return level == 0 ? links0_.data() + size_t(id) * (size_t(M0_) + 1)
                      : upper_[id].data() + size_t(level - 1) * (size_t(M_) + 1);
  }
  const uint32_t* links(uint32_t id, int level) const {
    return level == 0 ? links0_.data() + size_t(id) * (size_t(M0_) + 1)
                      : upper_[id].data() + size_t(level - 1) * (size_t(M_) + 1);
  }

  int randomLevel() {
    double u = std::uniform_real_distribution<double>(std::numeric_limits<double>::min(), 1.0)(rng_);
    return std::min(int(-std::log(u) * mult_), 32);
  }

  // What a walk needs to remember, kept by each thread from one to the next.
  struct Visited {
    std::vector<uint32_t> stamp;
    uint32_t epoch = 0;
    std::vector<Cand> frontier, best;
    std::vector<uint32_t> fresh;
    void begin(size_t n) {
      if (stamp.size() < n) stamp.resize(n + n / 2 + 64, 0);
      if (++epoch == 0) { std::fill(stamp.begin(), stamp.end(), 0); epoch = 1; }
    }
    bool mark(uint32_t id) { if (stamp[id] == epoch) return false; stamp[id] = epoch; return true; }
  };
  static Visited& visited() { static thread_local Visited v; return v; }

  Cand greedy(const Point& q, Cand cur, int level) const {
    for (bool moved = true; moved;) {
      moved = false;
      const uint32_t* l = links(cur.second, level);
      for (uint32_t i = 0; i < l[0]; ++i) {
        float d = dist(q, l[i + 1]);
        if (d < cur.first) { cur = {d, l[i + 1]}; moved = true; }
      }
    }
    return cur;
  }

  // Whether a node, or any other with the same vector, may be returned.
  bool allowed(const std::vector<uint8_t>* allow, uint32_t id) const {
    if (!allow) return true;
    for (; id != kNone; id = nextTwin_[id]) if ((*allow)[id]) return true;
    return false;
  }

  // The walk visits one node for each distinct vector, so copies do not use up
  // its effort. This puts the copies back among the results, lowest number
  // first as an exact scan would, leaving out any that are not allowed.
  void addTwins(const std::vector<uint8_t>* allow, size_t k, std::vector<Cand>& out) const {
    bool plain = true;
    for (const Cand& c : out) plain = plain && nextTwin_[c.second] == kNone;
    if (plain) return;
    std::vector<Cand> all;
    for (const Cand& c : out) {
      if (all.size() >= k && all.back().first < c.first) break;
      size_t taken = 0;
      for (uint32_t id = c.second; id != kNone && taken < k; id = nextTwin_[id])
        if (!allow || (*allow)[id]) { all.push_back({c.first, id}); ++taken; }
    }
    std::sort(all.begin(), all.end());
    out = std::move(all);
  }

  void searchLayer(const Point& q, Cand ep, size_t ef, int level, const std::vector<uint8_t>* allow,
                   size_t maxVisits, std::vector<Cand>& out) const {
    Visited& vis = visited();
    vis.begin(levels_.size());
    std::vector<Cand>& frontier = vis.frontier;   // a heap with the closest on top
    std::vector<Cand>& best = vis.best;           // a heap with the furthest on top
    std::vector<uint32_t>& fresh = vis.fresh;
    const std::greater<Cand> further;
    frontier.assign(1, ep);
    best.clear();
    vis.mark(ep.second);
    if (allowed(allow, ep.second)) best.push_back(ep);
    size_t visits = 1;
    while (!frontier.empty()) {
      const Cand c = frontier.front();
      if (best.size() >= ef && c.first > best.front().first) break;
      if (maxVisits && visits >= maxVisits) break;
      std::pop_heap(frontier.begin(), frontier.end(), further);
      frontier.pop_back();
      // The neighbours lie all over memory, so all that are new are asked for
      // before the first is compared.
      const uint32_t* l = links(c.second, level);
      fresh.clear();
      for (uint32_t i = 1; i <= l[0]; ++i)
        if (vis.mark(l[i])) { fresh.push_back(l[i]); fetchAhead(l[i]); }
      visits += fresh.size();
      for (const uint32_t n : fresh) {
        const float d = dist(q, n);
        if (best.size() < ef || d < best.front().first) {
          frontier.push_back({d, n});
          std::push_heap(frontier.begin(), frontier.end(), further);
          if (allowed(allow, n)) {
            best.push_back({d, n});
            std::push_heap(best.begin(), best.end());
            if (best.size() > ef) { std::pop_heap(best.begin(), best.end()); best.pop_back(); }
          }
        }
      }
    }
    std::sort_heap(best.begin(), best.end());
    out.assign(best.begin(), best.end());
  }

  // Keeps a candidate only if it is closer to the new node than to every
  // neighbour already kept, which spreads links across directions. Rejected
  // candidates fill any room left so sparse regions stay connected.
  void select(const std::vector<Cand>& sortedCands, size_t m, std::vector<uint32_t>& out) const {
    out.clear();
    std::vector<uint32_t> rejected;
    for (const Cand& c : sortedCands) {
      if (out.size() >= m) break;
      bool keep = true;
      const Point p = point(c.second);
      for (uint32_t s : out) {
        if (dist(p, s) < c.first) { keep = false; break; }
      }
      if (keep) out.push_back(c.second); else rejected.push_back(c.second);
    }
    for (uint32_t r : rejected) { if (out.size() >= m) break; out.push_back(r); }
  }

  // Adds the edge n -> id, re-selecting n's neighbours if it is already full.
  void connect(uint32_t n, uint32_t id, int level) {
    uint32_t* l = links(n, level);
    size_t limit = cap(level);
    if (l[0] < limit) { l[++l[0]] = id; return; }
    const Point nv = point(n);
    std::vector<Cand> cands;
    cands.reserve(size_t(l[0]) + 1);
    cands.push_back({dist(nv, id), id});
    for (uint32_t i = 0; i < l[0]; ++i) cands.push_back({dist(nv, l[i + 1]), l[i + 1]});
    std::sort(cands.begin(), cands.end());
    std::vector<uint32_t> chosen;
    select(cands, limit, chosen);
    l[0] = uint32_t(chosen.size());
    std::copy(chosen.begin(), chosen.end(), l + 1);
  }

  size_t dim_;
  Metric metric_;
  int M_, M0_, efc_;
  double mult_;
  const std::vector<float>* arena_;
  const Codes* codes_ = nullptr;                 // used instead of arena_ when set
  uint64_t seed_;
  std::mt19937_64 rng_;

  std::vector<uint8_t> levels_;
  std::vector<uint32_t> links0_;                 // per node: count, then up to M0 neighbours
  std::vector<std::vector<uint32_t>> upper_;     // per node: one (count + M) block per level above 0
  std::vector<uint32_t> nextTwin_;               // per node: the next node with the same vector, or kNone
  std::unordered_map<uint64_t, Twins> sameVector_;  // hash of a vector -> the first and last nodes that have it
  uint32_t hashed_ = 0;                          // nodes entered in sameVector_ so far
  uint32_t entry_ = 0;
  int maxLevel_ = -1;
};

}  // namespace quarry
