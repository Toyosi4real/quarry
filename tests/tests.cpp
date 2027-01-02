// Tests for every layer, from distance functions to the HTTP API.
// No framework: each test is a function, CHECK records failures and carries on.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <functional>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <csignal>
#include <netinet/in.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>

#include <map>
#include "demo.hpp"
#include "server.hpp"

using namespace quarry;

namespace {

int failures = 0, checks = 0;
#define CHECK(cond) do { ++checks; if (!(cond)) { ++failures; std::printf("    FAILED %s:%d  %s\n", __FILE__, __LINE__, #cond); } } while (0)
#define CHECK_THROWS(expr) do { ++checks; bool threw = false; try { (void)(expr); } catch (const std::exception&) { threw = true; } \
  if (!threw) { ++failures; std::printf("    FAILED %s:%d  expected an error from %s\n", __FILE__, __LINE__, #expr); } } while (0)

std::string tempDir(const std::string& tag) {
  static int n = 0;
  auto p = fs::temp_directory_path() / ("quarry-test-" + std::to_string(::getpid()) + "-" + tag + "-" + std::to_string(n++));
  fs::remove_all(p);
  return p.string();
}

std::vector<float> randomVectors(size_t n, size_t dim, uint64_t seed, bool unit) {
  std::mt19937_64 rng(seed);
  std::normal_distribution<float> nd;
  std::vector<float> v(n * dim);
  for (float& x : v) x = nd(rng);
  if (unit) for (size_t i = 0; i < n; ++i) normalize(v.data() + i * dim, dim);
  return v;
}

std::vector<uint32_t> bruteForce(const std::vector<float>& arena, size_t dim, const float* q, size_t k,
                                 const std::vector<uint8_t>* allow = nullptr) {
  std::vector<std::pair<float, uint32_t>> all;
  for (uint32_t i = 0; i < arena.size() / dim; ++i)
    if (!allow || (*allow)[i]) all.push_back({distance(Metric::Cosine, q, arena.data() + i * dim, dim), i});
  std::sort(all.begin(), all.end());
  std::vector<uint32_t> out;
  for (size_t i = 0; i < k && i < all.size(); ++i) out.push_back(all[i].second);
  return out;
}

void testVecmath() {
  float a[] = {1, 2, 3, 4, 5}, b[] = {5, 4, 3, 2, 1};
  CHECK(dot(a, b, 5) == 35.0f);
  CHECK(l2sq(a, b, 5) == 40.0f);
  float v[] = {3, 4};
  CHECK(normalize(v, 2));
  CHECK(std::fabs(v[0] - 0.6f) < 1e-6f && std::fabs(v[1] - 0.8f) < 1e-6f);
  float zero[] = {0, 0, 0};
  CHECK(!normalize(zero, 3));
  CHECK(std::fabs(distance(Metric::Cosine, v, v, 2)) < 1e-6f);
  Metric m;
  CHECK(parseMetric("l2", m) && m == Metric::L2);
  CHECK(!parseMetric("manhattan", m));
}

void testHnswRecall() {
  const size_t n = 4000, dim = 32, k = 10;
  std::vector<float> arena = randomVectors(n, dim, 1, true);
  Hnsw g(dim, Metric::Cosine, 16, 200, &arena);
  for (uint32_t i = 0; i < n; ++i) g.insert(i);
  CHECK(g.size() == n);
  std::vector<float> qs = randomVectors(200, dim, 2, true);
  size_t found = 0;
  for (size_t i = 0; i < 200; ++i) {
    auto truth = bruteForce(arena, dim, qs.data() + i * dim, k);
    auto got = g.search(qs.data() + i * dim, k, 100, nullptr);
    CHECK(got.size() == k);
    for (size_t j = 1; j < got.size(); ++j) CHECK(got[j - 1].first <= got[j].first);
    for (auto& h : got) found += std::count(truth.begin(), truth.end(), h.second);
  }
  double recall = double(found) / (200.0 * k);
  std::printf("    recall@10 on 4,000 uniform random vectors, ef 100: %.4f\n", recall);
  CHECK(recall > 0.95);
  auto s = g.stats();
  CHECK(s.nodes == n && s.avgDegree > 4 && s.maxLevel >= 1);
}

void testHnswFilterAndSave() {
  const size_t n = 1500, dim = 16;
  std::vector<float> arena = randomVectors(n, dim, 3, true);
  Hnsw g(dim, Metric::Cosine, 12, 100, &arena);
  for (uint32_t i = 0; i < n; ++i) g.insert(i);
  std::vector<uint8_t> allow(n, 0);
  for (size_t i = 0; i < n; i += 3) allow[i] = 1;
  std::vector<float> q = randomVectors(1, dim, 4, true);
  auto got = g.search(q.data(), 10, 200, &allow);
  CHECK(got.size() == 10);
  for (auto& h : got) CHECK(h.second % 3 == 0);
  auto truth = bruteForce(arena, dim, q.data(), 10, &allow);
  size_t same = 0;
  for (auto& h : got) same += std::count(truth.begin(), truth.end(), h.second);
  CHECK(same >= 9);

  std::ostringstream os;
  g.save(os);
  std::string blob = os.str();
  Hnsw g2(dim, Metric::Cosine, 12, 100, &arena);
  std::istringstream is(blob);
  CHECK(g2.load(is));
  CHECK(g2.search(q.data(), 10, 200, nullptr) == g.search(q.data(), 10, 200, nullptr));

  // A graph saved with other settings, a cut-off file and a link past the end are all refused.
  Hnsw other(dim, Metric::Cosine, 8, 100, &arena);
  std::istringstream is2(blob);
  CHECK(!other.load(is2));
  std::istringstream cut(blob.substr(0, blob.size() / 2));
  CHECK(!g2.load(cut) && g2.size() == 0);
  std::string bad = blob;
  uint32_t huge = 0x7fffffff;
  std::memcpy(bad.data() + 24 + n + 4, &huge, 4);  // first neighbour of node 0
  std::istringstream is3(bad);
  CHECK(!g2.load(is3));
  // A top level the entry point does not reach would send the first step of
  // a search past the end of that node's links; so would an entry point moved
  // to a node on a lower level.
  int32_t top = 0;
  std::memcpy(&top, blob.data() + 20, 4);
  CHECK(top >= 1);
  bad = blob;
  const int32_t higher = top + 3;
  std::memcpy(bad.data() + 20, &higher, 4);
  std::istringstream is4(bad);
  CHECK(!g2.load(is4) && g2.size() == 0);
  uint32_t low = 0;
  while (low < n && blob[24 + low] != 0) ++low;   // a node on the base level only
  CHECK(low < n);
  bad = blob;
  std::memcpy(bad.data() + 16, &low, 4);
  std::istringstream is5(bad);
  CHECK(!g2.load(is5) && g2.size() == 0);
  std::istringstream again(blob);
  CHECK(g2.load(again) && g2.search(q.data(), 10, 200, nullptr) == g.search(q.data(), 10, 200, nullptr));
}

void testText() {
  auto t = tokenize("Hello, World! USB-C 4K caf\xc3\xa9");
  CHECK((t == std::vector<std::string>{"hello", "world", "usb", "c", "4k", "caf\xc3\xa9"}));
  CHECK(tokenize("  ...  ").empty());

  Bm25 idx;
  idx.add(0, tokenize("red apple pie"));
  idx.add(1, tokenize("green apple"));
  idx.add(2, tokenize("blue sky over the sea"));
  idx.add(3, {});
  auto hits = idx.search(tokenize("apple pie"), 10, nullptr);
  CHECK(hits.size() == 2 && hits[0].second == 0 && hits[1].second == 1);
  CHECK(idx.search(tokenize("zebra"), 10, nullptr).empty());
  std::vector<uint8_t> allow = {0, 1, 1, 1};
  hits = idx.search(tokenize("apple"), 10, &allow);
  CHECK(hits.size() == 1 && hits[0].second == 1);
  // Shorter documents score higher for the same term.
  hits = idx.search(tokenize("apple"), 10, nullptr);
  CHECK(hits.size() == 2 && hits[0].second == 1);

  // An explanation breaks a score into what each query word added, and the
  // parts add up to the score the search ranked by.
  hits = idx.search(tokenize("apple pie apple zebra"), 10, nullptr);
  for (const auto& hit : hits) {
    Bm25::Explanation e = idx.explain(tokenize("apple pie apple zebra"), hit.second);
    CHECK(e.terms.size() == 3 && e.terms[0].term == "apple" && e.terms[1].term == "pie" && e.terms[2].term == "zebra");
    float sum = 0;
    for (const auto& t : e.terms) sum += t.score;
    CHECK(sum == e.score && std::fabs(e.score - hit.first) <= 1e-6f * hit.first);
    CHECK(e.terms[0].tf == 1 && e.terms[0].df == 2 && e.terms[0].idf > 0);
    CHECK(e.terms[2].tf == 0 && e.terms[2].df == 0 && e.terms[2].score == 0);
    CHECK(std::fabs(e.terms[0].score - e.terms[0].idf * e.terms[0].tfWeight) < 1e-6);
  }
  Bm25::Explanation pie = idx.explain(tokenize("apple pie"), 0), green = idx.explain(tokenize("apple pie"), 1);
  CHECK(pie.length == 3 && green.length == 2 && pie.documents == 3);
  CHECK(std::fabs(pie.averageLength - 10.0 / 3.0) < 1e-12);
  CHECK(green.lengthNorm < pie.lengthNorm && pie.lengthNorm < 1.0);        // both shorter than average
  CHECK(green.terms[0].tfWeight > pie.terms[0].tfWeight);                    // so the shorter one gets more for "apple"
  CHECK(pie.terms[1].tf == 1 && pie.terms[1].df == 1 && green.terms[1].tf == 0 && green.terms[1].df == 1);
  CHECK(pie.terms[1].idf > pie.terms[0].idf);                                // the rarer word weighs more
  CHECK(idx.explain(tokenize("apple"), 3).score == 0 && idx.explain(tokenize("apple"), 99).score == 0);
  CHECK(Bm25().explain(tokenize("apple"), 0).terms.empty());

  // A removed document stops counting towards how common a word is, so the
  // index scores exactly as one that never held it.
  Bm25 kept, never;
  const char* texts[] = {"red apple pie", "green apple", "blue sky over the sea", "apple orchard in the long green valley"};
  for (uint32_t i = 0; i < 4; ++i) kept.add(i, tokenize(texts[i]));
  kept.remove(3, tokenize(texts[3]));
  kept.remove(3, tokenize(texts[3]));   // a second removal changes nothing
  for (uint32_t i = 0; i < 3; ++i) never.add(i, tokenize(texts[i]));
  auto withGone = kept.search(tokenize("green apple valley"), 10, nullptr), without = never.search(tokenize("green apple valley"), 10, nullptr);
  CHECK(withGone == without && withGone.size() == 2);
  Bm25::Explanation eg = kept.explain(tokenize("green apple valley"), 1), en = never.explain(tokenize("green apple valley"), 1);
  CHECK(eg.score == en.score && eg.documents == 3 && eg.averageLength == en.averageLength);
  CHECK(eg.terms[0].df == 2 && eg.terms[2].term == "valley" && eg.terms[2].df == 0 && eg.terms[2].score == 0);
  CHECK(kept.explain(tokenize("apple"), 3).score == 0);

  const size_t dim = 256;
  std::vector<float> a(dim), b(dim), c(dim), d(dim);
  CHECK(hashEmbed("wireless noise cancelling headphones", a.data(), dim));
  CHECK(hashEmbed("wireless noise cancelling headphones", b.data(), dim));
  CHECK(a == b);
  CHECK(std::fabs(dot(a.data(), a.data(), dim) - 1.0f) < 1e-5f);
  CHECK(hashEmbed("wireles noise canceling headphone", c.data(), dim));   // typos
  CHECK(hashEmbed("standing desk with bamboo top", d.data(), dim));
  std::printf("    similarity to the same phrase with three typos: %.3f, to an unrelated phrase: %.3f\n", dot(a.data(), c.data(), dim), dot(a.data(), d.data(), dim));
  CHECK(dot(a.data(), c.data(), dim) > 0.5f);
  CHECK(dot(a.data(), c.data(), dim) > dot(a.data(), d.data(), dim) + 0.3f);
  CHECK(!hashEmbed("...", a.data(), dim));
}

void testFilter() {
  json meta = {{"category", "audio"}, {"price", 49.5}, {"stock", true}, {"year", 2024}};
  auto ok = [&](const json& f) { return Filter::parse(f).matches(meta); };
  CHECK(ok(json::object()));
  CHECK(Filter::parse(json()).empty());
  CHECK(ok({{"category", "audio"}}));
  CHECK(!ok({{"category", "video"}}));
  CHECK(ok({{"stock", true}}));
  CHECK(ok({{"year", 2024.0}}));
  CHECK(ok({{"price", {{"lt", 50}, {"gte", 49.5}}}}));
  CHECK(!ok({{"price", {{"gt", 49.5}}}}));
  CHECK(ok({{"price", {{"lte", 49.5}}}}));
  CHECK(ok({{"category", {{"in", {"video", "audio"}}}}}));
  CHECK(!ok({{"category", {{"in", json::array()}}}}));
  CHECK(ok({{"category", {{"ne", "video"}}}}));
  CHECK(ok({{"missing", {{"ne", 1}}}}));
  CHECK(!ok({{"missing", 1}}));
  CHECK(!ok({{"category", {{"lt", 5}}}}));   // comparing text with a number never matches
  CHECK(ok({{"category", {{"gte", "audio"}}}}));
  CHECK(!ok({{"category", "audio"}, {"price", {{"gt", 100}}}}));
  // A field holding a list matches a value the list contains.
  meta["tags"] = {"wireless", "sale"};
  CHECK(ok({{"tags", "sale"}}));
  CHECK(!ok({{"tags", "new"}}));
  CHECK(ok({{"tags", {{"in", {"new", "wireless"}}}}}));
  CHECK(!ok({{"tags", {{"in", {"new", "used"}}}}}));
  CHECK(ok({{"tags", {{"ne", "new"}}}}));
  CHECK(!ok({{"tags", {{"ne", "sale"}}}}));
  CHECK(ok({{"tags", {{"eq", {"wireless", "sale"}}}}}));
  CHECK(!ok({{"tags", {{"eq", {"sale"}}}}}));
  CHECK(!ok({{"tags", {{"gt", "a"}}}}));
  CHECK_THROWS(Filter::parse(json::array()));
  CHECK_THROWS(Filter::parse({{"price", {{"near", 5}}}}));
  CHECK_THROWS(Filter::parse({{"price", {{"in", 5}}}}));
  CHECK_THROWS(Filter::parse({{"price", {{"lt", true}}}}));
  CHECK_THROWS(Filter::parse({{"price", json::object()}}));
  CHECK_THROWS(Filter::parse({{"price", json::array({1, 2})}}));
}

void testWal() {
  std::string dir = tempDir("wal");
  fs::create_directories(dir);
  std::string path = dir + "/a.log";
  {
    Wal w;
    CHECK(w.open(path, [](std::string_view, uint64_t) {}) == 0);
    w.append("first"); w.append("2"); w.append(std::string(5000, 'x'));
    CHECK_THROWS(w.append(""));
    w.sync();
    CHECK(w.size() == 8 + 5 + 8 + 1 + 8 + 5000);
  }
  {
    // A flush that cannot be done is reported, not passed over: a write is
    // only acknowledged after it.
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    CHECK(fd >= 0 && flushToDisk(fd));
    ::close(fd);
    CHECK(!flushToDisk(fd) && !flushToDisk(-1));
    CHECK(syncFile(path) && !syncFile(dir + "/no-such-file"));
  }
  std::vector<std::string> seen;
  std::vector<uint64_t> ends;
  auto collect = [&](std::string_view p, uint64_t end) { seen.emplace_back(p); ends.push_back(end); };
  { Wal w; CHECK(w.open(path, collect) == 0); }
  CHECK(seen.size() == 3 && seen[0] == "first" && seen[1] == "2" && seen[2].size() == 5000);
  CHECK(ends.size() == 3 && ends[0] == 13 && ends[2] == 5030);

  // A write cut short: the last record loses its tail.
  fs::resize_file(path, 5030 - 100);
  seen.clear();
  { Wal w; CHECK(w.open(path, collect) == 4908 && w.setAside().empty()); w.append("after"); w.sync(); }
  CHECK(seen.size() == 2);
  CHECK(fs::file_size(path) == 22 + 13);
  seen.clear();
  { Wal w; CHECK(w.open(path, collect) == 0); }
  CHECK(seen.size() == 3 && seen[2] == "after");
  // Zeros after the last record, as some file systems leave after a power cut.
  fs::resize_file(path, 35 + 4096);
  seen.clear();
  { Wal w; CHECK(w.open(path, collect) == 4096); }
  CHECK(seen.size() == 3 && fs::file_size(path) == 35);

  // A flipped byte fails the checksum; that record and everything after it go.
  { std::fstream f(path, std::ios::in | std::ios::out | std::ios::binary); f.seekp(10); f.put('X'); }
  seen.clear();
  { Wal w; CHECK(w.open(path, collect) == 35 && w.setAside() == path + ".damaged"); }
  CHECK(seen.empty());
  // Whole records came after it, so they are kept beside the log, and a later
  // copy does not replace an earlier one.
  CHECK(fs::file_size(path + ".damaged") == 35);
  {
    Wal w;
    w.open(path, collect);
    CHECK(w.setAside().empty());
    w.append("one"); w.append("two"); w.sync();
    std::fstream f(path, std::ios::in | std::ios::out | std::ios::binary); f.seekp(3); f.put('\x7f');   // the length itself
  }
  { Wal w; CHECK(w.open(path, collect) == 22 && w.setAside() == path + ".damaged-2"); }
  fs::remove_all(dir);
}

json sampleDocs() {
  return json::array({
    {{"id", "a"}, {"text", "wireless noise cancelling headphones"}, {"meta", {{"category", "audio"}, {"price", 199}}}},
    {{"id", "b"}, {"text", "wired studio headphones"}, {"meta", {{"category", "audio"}, {"price", 89}}}},
    {{"id", "c"}, {"text", "mechanical keyboard with brown switches"}, {"meta", {{"category", "keyboards"}, {"price", 120}}}},
    {{"id", "d"}, {"text", "standing desk with bamboo top"}, {"meta", {{"category", "furniture"}, {"price", 450}}}},
    {{"id", "e"}, {"text", "portable bluetooth speaker"}, {"meta", {{"category", "audio"}, {"price", 59}}}},
  });
}

std::vector<std::string> ids(const json& result) {
  std::vector<std::string> out;
  for (auto& h : result["hits"]) out.push_back(h["id"]);
  return out;
}

// Makes writes past `bytes` fail with "file too large" for as long as it
// lives, which stands in for a disk that fills up.
struct FileSizeLimit {
  rlimit old{};
  explicit FileSizeLimit(uint64_t bytes) {
    std::signal(SIGXFSZ, SIG_IGN);
    ::getrlimit(RLIMIT_FSIZE, &old);
    rlimit lim = old;
    lim.rlim_cur = rlim_t(bytes);
    ::setrlimit(RLIMIT_FSIZE, &lim);
  }
  ~FileSizeLimit() { ::setrlimit(RLIMIT_FSIZE, &old); }
};

void testFailedWrites() {
  std::string dir = tempDir("full");
  fs::create_directories(dir);
  std::string path = dir + "/a.log";
  {
    Wal w;
    w.open(path, [](std::string_view, uint64_t) {});
    w.append("kept"); w.sync();
    {
      // Room for the first of these records and part of the second.
      FileSizeLimit limit(w.size() + 8 + 5 + 20);
      w.append("small"); w.append(std::string(4000, 'x'));
      CHECK_THROWS(w.sync());
    }
    CHECK(w.size() == 12 && fs::file_size(path) == 12);
    w.append("later"); w.sync();
  }
  std::vector<std::string> seen;
  { Wal w; CHECK(w.open(path, [&](std::string_view p, uint64_t) { seen.emplace_back(p); }) == 0); }
  CHECK((seen == std::vector<std::string>{"kept", "later"}));

  // The same through a collection: a batch that cannot be logged is not
  // searchable either, and the collection carries on afterwards.
  Config cfg;
  cfg.name = "w"; cfg.dim = 32;
  {
    Collection c(cfg, dir + "/w");
    c.upsert(sampleDocs());
    json big = json::array();
    for (uint64_t i = 0; i < 200; ++i) big.push_back(demo::product(i));
    {
      FileSizeLimit limit(fs::file_size(dir + "/w/docs.log") + 1000);
      CHECK_THROWS(c.upsert(big));
    }
    CHECK(c.count() == 5 && !c.get("sku-000001"));
    CHECK(c.search({{"text", "ergonomic office chair"}, {"mode", "keyword"}})["total"] == 5);
    c.upsert(json::array({demo::product(7)}));
    CHECK(c.count() == 6);
  }
  {
    Collection c(cfg, dir + "/w");
    CHECK(c.tornBytes() == 0 && c.count() == 6 && c.get("sku-000008") && !c.get("sku-000001"));
  }
  fs::remove_all(dir);
}

void testCollectionSearch() {
  Config cfg;
  cfg.name = "t"; cfg.dim = 128;
  Collection c(cfg, "");
  CHECK(c.upsert(sampleDocs()) == 5);
  CHECK(c.count() == 5);

  json r = c.search({{"text", "noise cancelling headphones"}});
  CHECK(r["mode"] == "hybrid" && r["total"] == 5);
  CHECK(ids(r).front() == "a");
  CHECK(r["hits"][0]["vector"]["rank"] == 1 && r["hits"][0]["keyword"]["rank"] == 1);
  CHECK(std::fabs(r["hits"][0]["score"].get<double>() - 1.0) < 1e-9);

  // Keyword search needs the exact word; vector search forgives the typo.
  r = c.search({{"text", "keybord"}, {"mode", "keyword"}});
  CHECK(r["hits"].empty() && r["plan"] == "keyword");
  r = c.search({{"text", "keybord"}, {"mode", "vector"}, {"k", 1}});
  CHECK(ids(r) == std::vector<std::string>{"c"} && r["plan"] == "graph");

  r = c.search({{"text", "headphones"}, {"filter", {{"price", {{"lt", 100}}}}}});
  CHECK(r["matched"] == 2 && r["plan"] == "exact");
  CHECK(ids(r).front() == "b");
  for (auto& h : r["hits"]) CHECK(h["meta"]["price"].get<double>() < 100);

  r = c.search({{"text", "headphones"}, {"filter", {{"category", "garden"}}}});
  CHECK(r["hits"].empty() && r["matched"] == 0);

  CHECK(c.search({{"text", "speaker"}, {"k", 2}})["hits"].size() == 2);
  CHECK_THROWS(c.search(json::object()));
  CHECK_THROWS(c.search({{"text", "x"}, {"mode", "fuzzy"}}));
  CHECK_THROWS(c.search({{"vector", {1, 2, 3}}}));
  // The reported effort is the one used: never less than the candidates fetched.
  CHECK(c.search({{"text", "headphones"}, {"mode", "vector"}, {"k", 3}, {"ef", 1}})["ef"] == 3);
  CHECK(c.search({{"text", "headphones"}, {"mode", "hybrid"}, {"k", 3}, {"ef", 1}})["ef"] == 50);
  CHECK(c.search({{"text", "headphones"}, {"mode", "vector"}, {"k", 3}, {"ef", 200}})["ef"] == 200);
  CHECK(!c.search({{"text", "headphones"}, {"mode", "keyword"}}).contains("ef"));

  // "exact" skips the graph on request, and anything but a boolean is refused.
  CHECK(c.search({{"text", "keybord"}, {"mode", "vector"}, {"exact", true}})["plan"] == "exact");
  CHECK_THROWS(c.search({{"text", "x"}, {"exact", "yes"}}));
  CHECK_THROWS(c.search({{"text", "x"}, {"k", "ten"}}));
  CHECK_THROWS(c.search({{"text", "..."}, {"mode", "vector"}}));
  CHECK_THROWS(c.search({{"text", "x"}, {"filter", {{"price", {{"about", 5}}}}}}));

  // Replacing a document keeps one copy; deleting removes it from results.
  c.upsert(json::array({{{"id", "a"}, {"text", "garden hose reel"}, {"meta", {{"category", "garden"}}}}}));
  CHECK(c.count() == 5);
  CHECK((*c.get("a"))["text"] == "garden hose reel");
  r = c.search({{"text", "noise cancelling headphones"}, {"mode", "keyword"}});
  CHECK(std::count_if(r["hits"].begin(), r["hits"].end(), [](const json& h) { return h["id"] == "a"; }) == 0);
  CHECK(c.remove("b") && !c.remove("b") && c.count() == 4);
  CHECK(!c.get("b"));
  r = c.search({{"text", "headphones"}});
  for (auto& id : ids(r)) CHECK(id != "b");

  // A bad document anywhere in a batch means none of the batch is applied.
  CHECK_THROWS(c.upsert(json::array({{{"id", "ok"}, {"text", "fine"}}, {{"id", "bad"}}})));
  CHECK(c.count() == 4 && !c.get("ok"));
  CHECK_THROWS(c.upsert(json::array({{{"text", "no id"}}})));
  CHECK_THROWS(c.upsert(json::array({{{"id", ""}, {"text", "empty id"}}})));
  CHECK_THROWS(c.upsert(json::array({{{"id", "v"}, {"vector", {1, 2}}}})));
  CHECK_THROWS(c.upsert(json{{"id", "x"}}));

  json f = c.facets();
  CHECK(f["category"]["type"] == "string" && f["price"]["type"] == "number");
  CHECK(f["price"]["min"] == 59 && f["price"]["max"] == 450);
  json m = c.map(100);
  CHECK(m["points"].size() == 4 && m["group_field"] == "category");
  r = c.search({{"text", "speaker"}});
  CHECK(r.contains("query_xy") && r["hits"][0].contains("xy"));
  CHECK(c.stats()["deleted"] == 2);
}

// The explanation of a hit must be the ranker's own arithmetic: its parts add
// up to the reported score, in every mode and under every plan.
// A query made only of a product's name points at no category, and the walk
// through the graph finds far fewer of its true neighbours than it does for an
// ordinary query. Fusion reads a document missing from the vector list as one
// that is far away, so a product with the very name asked for could be left out.
// The names are taken from the catalogue, which differs between compilers.
void testHybridAfterGraphMiss() {
  Config cfg;
  cfg.name = "catalogue"; cfg.dim = 256;
  Collection c(cfg, "");
  for (uint64_t from = 0; from < 12000; from += 2000) {
    json docs = json::array();
    for (uint64_t i = from; i < from + 2000; ++i) docs.push_back(demo::product(i));
    c.upsert(docs);
  }
  auto byId = [](const json& r) { std::map<std::string, json> m; for (auto& h : r["hits"]) m[h["id"].get<std::string>()] = h; return m; };
  size_t rescued = 0, reported = 0;
  std::string someName;
  for (uint64_t n = 0; n < 12000; n += 97) {
    // "Brand Series Number": the first three words of a product's text.
    const std::string text = demo::product(n)["text"];
    size_t end = 0;
    for (int word = 0; word < 3; ++word) end = text.find(' ', end + 1);
    const std::string name = text.substr(0, end);
    if (someName.empty()) someName = name;

    // Asked for forty, hybrid search takes 200 from each list, at an effort of 200.
    const auto words = byId(c.search({{"text", name}, {"mode", "keyword"}, {"k", 200}}));
    const auto nearest = byId(c.search({{"text", name}, {"mode", "vector"}, {"k", 200}, {"exact", true}}));
    const auto walked = byId(c.search({{"text", name}, {"mode", "vector"}, {"k", 200}}));
    CHECK(words.count(demo::product(n)["id"].get<std::string>()) == 1);

    // With alpha 0 the keyword hits lead, so the best forty of them come back.
    json r = c.search({{"text", name}, {"k", 40}, {"alpha", 0.0}, {"explain", true}});
    CHECK(r["mode"] == "hybrid" && r["plan"] == "graph" && r["explain"]["candidates"] == 200 && r["ef"] == 200 && r["hits"].size() == 40);
    const auto fused = byId(r);
    size_t missed = 0;
    for (const auto& [id, hit] : fused) {
      CHECK(words.count(id) == 1);
      const auto truly = nearest.find(id);
      if (truly == nearest.end()) continue;
      // Among the 200 nearest of all documents, and found by its words: it is
      // in the vector list whether or not the walk came across it.
      const auto mine = fused.find(id);
      CHECK(mine->second["vector"].is_object());
      if (!mine->second["vector"].is_object()) continue;
      // The same distance, to within what an optimiser may do to the order of a sum.
      CHECK(std::fabs(mine->second["vector"]["similarity"].get<double>() - truly->second["vector"]["similarity"].get<double>()) <= 1e-5);
      // Its rank is among the candidates there are, so never worse than among all documents.
      CHECK(mine->second["vector"]["rank"].get<int>() <= truly->second["vector"]["rank"].get<int>());
      missed += walked.count(id) == 0;
    }
    rescued += missed;
    CHECK(r["explain"]["measured_from_keywords"].get<size_t>() >= missed);
    reported += r["explain"]["measured_from_keywords"].get<size_t>();
    // The vector list is no longer than it was, and still in order of similarity.
    std::vector<std::pair<int, double>> listed;
    for (auto& h : r["hits"]) if (h["vector"].is_object()) listed.push_back({h["vector"]["rank"].get<int>(), h["vector"]["similarity"].get<double>()});
    std::sort(listed.begin(), listed.end());
    for (size_t i = 0; i < listed.size(); ++i)
      CHECK(listed[i].first >= 1 && listed[i].first <= 200 && (i == 0 || (listed[i - 1].first < listed[i].first && listed[i - 1].second >= listed[i].second)));
  }
  // The walk did miss some, or none of the above was put to the test.
  CHECK(rescued > 0 && reported >= rescued);

  // An exact scan misses nothing, so there is nothing to measure and nothing is said.
  CHECK(!c.search({{"text", someName}, {"k", 10}, {"exact", true}, {"explain", true}})["explain"].contains("measured_from_keywords"));
  CHECK(!c.search({{"text", someName}, {"k", 10}, {"mode", "vector"}, {"explain", true}})["explain"].contains("measured_from_keywords"));
  // Pages are still cut from one ranking: none of the first page is on the second.
  std::vector<std::string> first = ids(c.search({{"text", someName}, {"k", 10}, {"offset", 0}})), second = ids(c.search({{"text", someName}, {"k", 10}, {"offset", 10}}));
  CHECK(first.size() == 10 && second.size() == 10);
  for (const std::string& id : first) CHECK(std::count(second.begin(), second.end(), id) == 0);
  // Asked for a document's neighbours, the document itself is left out, measured or not.
  std::vector<std::string> like = ids(c.search({{"like", first[0]}, {"text", someName}, {"mode", "hybrid"}, {"k", 50}, {"alpha", 0.0}}));
  CHECK(like.size() == 50 && std::count(like.begin(), like.end(), first[0]) == 0);
}

void testExplain() {
  Config cfg;
  cfg.name = "t"; cfg.dim = 128;
  Collection c(cfg, "");
  json docs = json::array();
  for (uint64_t i = 0; i < 3000; ++i) docs.push_back(demo::product(i));
  c.upsert(docs);
  auto near = [](double a, double b) { return std::fabs(a - b) <= 1e-5 * std::max(1.0, std::fabs(b)); };
  auto termSum = [](const json& kw) { double s = 0; for (auto& t : kw["terms"]) s += t["score"].get<double>(); return s; };

  // Nothing is added to the response unless it is asked for.
  json plain = c.search({{"text", "quiet mechanical keyboard"}, {"k", 20}});
  CHECK(!plain.contains("explain"));
  for (auto& h : plain["hits"]) CHECK(!h.contains("explain"));
  CHECK(!c.search({{"text", "quiet mechanical keyboard"}, {"explain", false}}).contains("explain"));
  CHECK_THROWS(c.search({{"text", "keyboard"}, {"explain", "yes"}}));

  for (double alpha : {0.0, 0.25, 0.5, 0.8, 1.0}) {
    json r = c.search({{"text", "quiet mechanical keyboard with silent switches"}, {"k", 30}, {"alpha", alpha}, {"explain", true}});
    CHECK(r["mode"] == "hybrid" && r["hits"].size() == 30);
    // Asking for the explanation does not change what is returned or its order.
    json same = c.search({{"text", "quiet mechanical keyboard with silent switches"}, {"k", 30}, {"alpha", alpha}});
    CHECK(ids(r) == ids(same));
    CHECK(r["explain"]["plan"] == "graph" && r["explain"]["filtered"] == false && r["explain"]["candidates"] == 150);
    CHECK(r["explain"]["reason"].get<std::string>().find("no filter") == 0);
    for (size_t i = 0; i < r["hits"].size(); ++i) {
      const json& h = r["hits"][i];
      const json& e = h["explain"];
      const json& f = e["fusion"];
      CHECK(h["score"] == same["hits"][i]["score"] && e["score"] == h["score"]);
      // The two contributions are the score, exactly, not approximately.
      CHECK(f["vector"]["contribution"].get<double>() + f["keyword"]["contribution"].get<double>() == h["score"].get<double>());
      CHECK(f["alpha"] == alpha && f["vector"]["weight"] == alpha && f["keyword"]["weight"] == 1.0 - alpha);
      for (const char* side : {"vector", "keyword"}) {
        const json& part = f[side];
        CHECK(part["rank"] == (h[side].is_null() ? json() : h[side]["rank"]));
        CHECK(part["rank"] == e[side]["rank"]);
        double expected = part["rank"].is_null() ? 0.0 : 61.0 / (60.0 + part["rank"].get<int>());
        CHECK(part["reciprocal"].get<double>() == expected);
        CHECK(part["contribution"].get<double>() == part["weight"].get<double>() * expected);
      }
      if (!h["vector"].is_null()) CHECK(e["vector"]["similarity"] == h["vector"]["similarity"]);
      CHECK(near(1.0 - e["vector"]["distance"].get<double>(), e["vector"]["similarity"].get<double>()));
      CHECK(e["vector"]["metric"] == "cosine" && e["vector"]["candidates"] == 150);
      const json& kw = e["keyword"];
      if (!h["keyword"].is_null()) CHECK(kw["score"] == h["keyword"]["score"]);
      // The words add up to the keyword score, and each is weight times occurrences.
      CHECK(near(termSum(kw), kw["score"].get<double>()));
      CHECK(kw["terms"].size() == 6);
      size_t found = 0;
      for (auto& t : kw["terms"]) {
        CHECK(near(t["idf"].get<double>() * t["tf_weight"].get<double>(), t["score"].get<double>()));
        CHECK((t["tf"].get<int>() > 0) == (t["score"].get<double>() > 0));
        if (t["tf"].get<int>() > 0) { ++found; CHECK(t["df"].get<int>() > 0); }
      }
      CHECK(kw["matched_terms"] == found && kw["documents"] == 3000);
      CHECK(near(0.25 + 0.75 * kw["length"].get<double>() / kw["average_length"].get<double>(), kw["length_norm"].get<double>()));
      CHECK(e["summary"].is_string() && !e["summary"].get<std::string>().empty());
    }
  }

  // A hit found by one list only gets nothing from the other, and says why.
  json lone = c.search({{"text", "wireles hedphones"}, {"mode", "hybrid"}, {"k", 5}, {"explain", true}});
  CHECK(lone["hits"].size() == 5);
  for (auto& h : lone["hits"]) {
    const json& e = h["explain"];
    CHECK(h["keyword"].is_null() && e["keyword"]["rank"].is_null() && e["keyword"]["score"] == 0.0 && e["keyword"]["matched_terms"] == 0);
    CHECK(e["fusion"]["keyword"]["contribution"] == 0.0 && e["fusion"]["vector"]["contribution"] == h["score"]);
    CHECK(e["summary"].get<std::string>().find(", contains none of the query words") != std::string::npos);
  }
  std::vector<float> elsewhere(cfg.dim);
  CHECK(hashEmbed("robot vacuum with automatic room mapping", elsewhere.data(), cfg.dim));
  lone = c.search({{"text", "bamboo standing desk"}, {"vector", elsewhere}, {"k", 40}, {"alpha", 0.2}, {"explain", true}});
  size_t keywordOnly = 0;
  for (auto& h : lone["hits"]) {
    if (!h["vector"].is_null()) continue;
    ++keywordOnly;
    const json& e = h["explain"];
    CHECK(e["vector"]["rank"].is_null() && e["fusion"]["vector"]["contribution"] == 0.0);
    CHECK(e["fusion"]["keyword"]["contribution"] == h["score"]);
    // It is still measured against the query, to show how far outside the list it fell.
    CHECK(near(1.0 - e["vector"]["distance"].get<double>(), e["vector"]["similarity"].get<double>()));
    CHECK(e["summary"].get<std::string>().find("outside the top 200 by vector similarity, ") == 0);
  }
  CHECK(keywordOnly > 0);

  // The summary reads the ranks back in plain words.
  json r = c.search({{"text", "quiet mechanical keyboard"}, {"k", 3}, {"explain", true}});
  {
    const json& h = r["hits"][0];
    auto place = [](int n) { return std::to_string(n) + (n == 1 ? "st" : n == 2 ? "nd" : n == 3 ? "rd" : "th"); };
    if (!h["vector"].is_null() && !h["keyword"].is_null() && h["vector"]["rank"].get<int>() <= 10 && h["keyword"]["rank"].get<int>() <= 10)
      CHECK(h["explain"]["summary"] == "ranked " + place(h["vector"]["rank"].get<int>()) + " by vector similarity, " + place(h["keyword"]["rank"].get<int>()) + " by keywords");
  }

  // Vector mode: the score is the similarity, with the distance it came from.
  r = c.search({{"text", "wireles hedphones"}, {"mode", "vector"}, {"k", 15}, {"explain", true}});
  CHECK(r["hits"].size() == 15 && r["explain"]["plan"] == "graph" && !r["explain"].contains("bm25"));
  for (size_t i = 0; i < r["hits"].size(); ++i) {
    const json& h = r["hits"][i];
    const json& e = h["explain"];
    CHECK(!e.contains("fusion") && !e.contains("keyword"));
    CHECK(e["vector"]["rank"] == int(i) + 1 && e["vector"]["similarity"] == h["score"]);
    CHECK(near(1.0 - e["vector"]["distance"].get<double>(), h["score"].get<double>()));
  }
  CHECK(r["hits"][0]["explain"]["summary"] == "ranked 1st by vector similarity");
  CHECK(r["hits"][10]["explain"]["summary"] == "ranked 11th by vector similarity");

  // Keyword mode: the score is the sum over the query's words.
  r = c.search({{"text", "bamboo standing desk zebra"}, {"mode", "keyword"}, {"k", 25}, {"explain", true}});
  CHECK(r["hits"].size() == 25 && r["explain"]["plan"] == "keyword");
  CHECK(r["explain"]["bm25"]["k1"] == 1.2 && r["explain"]["bm25"]["b"] == 0.75);
  for (size_t i = 0; i < r["hits"].size(); ++i) {
    const json& h = r["hits"][i];
    const json& e = h["explain"];
    CHECK(!e.contains("fusion") && !e.contains("vector"));
    CHECK(e["keyword"]["rank"] == int(i) + 1 && e["keyword"]["score"] == h["score"]);
    CHECK(near(termSum(e["keyword"]), h["score"].get<double>()));
    for (auto& t : e["keyword"]["terms"]) if (t["term"] == "zebra") CHECK(t["df"] == 0 && t["tf"] == 0 && t["score"] == 0.0);
  }
  CHECK(r["hits"][0]["explain"]["summary"].get<std::string>().find("ranked 1st by keywords, containing 3 of 4 query words") == 0);

  // The plan is reported with the reason it was chosen.
  r = c.search({{"text", "headphones"}, {"filter", {{"category", "headphones"}}}, {"explain", true}});
  CHECK(r["plan"] == "exact" && r["explain"]["plan"] == "exact" && r["explain"]["filtered"] == true);
  CHECK(r["explain"]["matched"] == 300 && r["explain"]["total"] == 3000 && r["explain"]["exact_limit"] == 2000);
  CHECK(r["explain"]["reason"].get<std::string>().find("the filter keeps 300 of 3000 documents, within the 2000 an exact scan is used for") == 0);
  for (auto& h : r["hits"])
    CHECK(h["explain"]["fusion"]["vector"]["contribution"].get<double>() + h["explain"]["fusion"]["keyword"]["contribution"].get<double>() == h["score"].get<double>());
  r = c.search({{"text", "headphones"}, {"filter", {{"price", {{"gt", 0}}}}}, {"explain", true}});
  CHECK(r["plan"] == "graph" && r["explain"]["reason"].get<std::string>().find("inside the graph search") != std::string::npos);
  r = c.search({{"text", "headphones"}, {"mode", "vector"}, {"exact", true}, {"explain", true}});
  CHECK(r["plan"] == "exact" && r["explain"]["reason"].get<std::string>().find("'exact' was set") == 0);
  r = c.search({{"text", "headphones"}, {"filter", {{"category", "garden"}}}, {"explain", true}});
  CHECK(r["hits"].empty() && r["explain"]["plan"] == "none" && r["explain"]["matched"] == 0);

  // Other distances: the similarity shown is still the one ranked by.
  for (const char* metric : {"dot", "l2"}) {
    Config other;
    other.name = "m"; other.dim = 64;
    CHECK(parseMetric(metric, other.metric));
    Collection m(other, "");
    json some = json::array();
    for (uint64_t i = 0; i < 300; ++i) some.push_back(demo::product(i));
    m.upsert(some);
    json mr = m.search({{"text", "robot vacuum"}, {"k", 20}, {"explain", true}});
    for (auto& h : mr["hits"]) {
      const json& e = h["explain"];
      CHECK(e["vector"]["metric"] == metric);
      double d = e["vector"]["distance"].get<double>(), sim = e["vector"]["similarity"].get<double>();
      CHECK(near(std::string(metric) == "dot" ? -d : 1.0 / (1.0 + d), sim));
      CHECK(e["fusion"]["vector"]["contribution"].get<double>() + e["fusion"]["keyword"]["contribution"].get<double>() == h["score"].get<double>());
    }
  }
}

void testFacetsAndMap() {
  Config cfg;
  cfg.name = "f"; cfg.dim = 32;
  Collection c(cfg, "");
  // Too few documents to project: an empty map, not an error.
  c.upsert(json::array({{{"id", "x"}, {"text", "one lonely document"}}}));
  CHECK(c.map(100)["points"].empty() && c.map(100)["group_field"].is_null());
  c.remove("x");

  c.upsert(sampleDocs());
  c.upsert(json::array({
    {{"id", "f"}, {"text", "usb microphone"}, {"meta", {{"category", "audio"}, {"price", 75.5}, {"in_stock", true}, {"brand", "Marlowe"}, {"tags", {"usb", "sale"}}}}},
    {{"id", "g"}, {"text", "monitor arm"}, {"meta", {{"category", "furniture"}, {"in_stock", false}, {"brand", "Osprey"}, {"tags", {"sale"}}}}},
    {{"id", "gone"}, {"text", "discontinued widget"}, {"meta", {{"category", "widgets"}, {"price", 9999}}}},
  }));
  c.remove("gone");

  json f = c.facets();
  // Numbers report their range; deleted documents do not count.
  CHECK(f["price"]["type"] == "number" && f["price"]["min"] == 59 && f["price"]["max"] == 450);
  // Text values are listed most common first, ties in alphabetical order.
  CHECK(f["category"]["type"] == "string" && f["category"]["distinct"] == 3 && f["category"]["more"] == false);
  CHECK(f["category"]["values"][0] == (json{{"value", "audio"}, {"count", 4}}));
  CHECK(f["category"]["values"][1] == (json{{"value", "furniture"}, {"count", 2}}));
  CHECK(f["category"]["values"][2] == (json{{"value", "keyboards"}, {"count", 1}}));
  CHECK(f["in_stock"]["type"] == "boolean" && f["in_stock"]["distinct"] == 2);
  // A list of tags contributes each tag, and each listed value works as a filter.
  CHECK(f["tags"]["type"] == "string" && f["tags"]["values"][0] == (json{{"value", "sale"}, {"count", 2}}));
  CHECK(f["tags"]["values"][1] == (json{{"value", "usb"}, {"count", 1}}));
  // A document that lists a tag twice is one document, as it is to a filter.
  c.upsert(json::parse(R"([{"id": "twice", "text": "cable", "meta": {"tags": ["loop", "loop"]}}])"));
  CHECK(c.facets()["tags"]["values"][1] == (json{{"value", "loop"}, {"count", 1}}));
  c.remove("twice");
  CHECK(c.search({{"text", "microphone arm"}, {"filter", {{"tags", "sale"}}}})["matched"] == 2);

  // The map colours points by the text field with the fewest distinct values.
  json m = c.map(100);
  CHECK(m["points"].size() == 7);
  CHECK(m["group_field"] == "brand" && m["groups"] == (json::array({"Marlowe", "Osprey"})));
  size_t grouped = 0;
  for (const json& pt : m["points"]) {
    CHECK(pt["id"] != "gone" && pt["x"].is_number() && pt["y"].is_number());
    if (pt["id"] == "f") CHECK(pt["g"] == 0);
    if (pt["id"] == "g") CHECK(pt["g"] == 1);
    if (pt["g"] != -1) ++grouped;
  }
  CHECK(grouped == 2);
  // The sample size is honoured, with a floor of ten.
  json docs = json::array();
  for (uint64_t i = 0; i < 60; ++i) docs.push_back(demo::product(i));
  c.upsert(docs);
  CHECK(c.map(25)["points"].size() == 25 && c.map(1)["points"].size() == 10);
  // Once a map exists, search results carry their position on it.
  json r = c.search({{"text", "headphones"}, {"k", 2}});
  CHECK(r["query_xy"].size() == 2 && r["hits"][0]["xy"].size() == 2);
}

void testCollectionVectorsOnly() {
  Config cfg;
  cfg.name = "v"; cfg.dim = 3; cfg.embedder = "none"; cfg.metric = Metric::L2;
  Collection c(cfg, "");
  c.upsert(json::array({{{"id", 1}, {"vector", {0, 0, 0}}}, {{"id", 2}, {"vector", {1, 0, 0}}},
                        {{"id", 3}, {"vector", {5, 5, 5}}, {"text", "far away"}}}));
  json r = c.search({{"vector", {0.9, 0, 0}}, {"k", 2}});
  CHECK(r["mode"] == "vector");
  CHECK((ids(r) == std::vector<std::string>{"2", "1"}));
  CHECK(c.search({{"text", "far"}})["mode"] == "keyword");
  CHECK_THROWS(c.search({{"text", "far"}, {"mode", "vector"}}));
  CHECK_THROWS(c.upsert(json::array({{{"id", 4}, {"text", "no vector"}}})));
  CHECK_THROWS(c.upsert(json::array({{{"id", 4}, {"vector", {1, "x", 3}}}})));

  Config cos;
  cos.name = "c"; cos.dim = 2; cos.embedder = "none";
  Collection cc(cos, "");
  CHECK_THROWS(cc.upsert(json::array({{{"id", 1}, {"vector", {0, 0}}}})));
  cc.upsert(json::array({{{"id", "up"}, {"vector", {0, 10}}}, {{"id", "right"}, {"vector", {3, 0}}}}));
  r = cc.search({{"vector", {0.1, 5}}, {"k", 1}});
  CHECK(ids(r) == std::vector<std::string>{"up"});
  CHECK(std::fabs(r["hits"][0]["vector"]["similarity"].get<double>() - 0.9998) < 1e-3);

  // The same id twice in one batch keeps only the later copy.
  cc.upsert(json::array({{{"id", "twin"}, {"vector", {1, 0}}, {"text", "first"}},
                         {{"id", "twin"}, {"vector", {0, 1}}, {"text", "second"}}}));
  CHECK(cc.count() == 3 && cc.stats()["deleted"] == 1);
  CHECK((*cc.get("twin"))["text"] == "second");
  r = cc.search({{"vector", {1, 0.1}}, {"k", 3}});
  auto found = ids(r);
  CHECK(found.size() == 3 && std::count(found.begin(), found.end(), "twin") == 1);

  // Nothing is saved for a collection that lives in memory, and it says so.
  CHECK(!cc.snapshot());

  // Whole-number ids keep their value across the full 64-bit range.
  cc.upsert(json::array({{{"id", 18446744073709551615ull}, {"vector", {1, 1}}}, {{"id", -1}, {"vector", {1, 2}}}}));
  CHECK(cc.count() == 5);
  CHECK(cc.get("18446744073709551615") && cc.get("-1"));
}

void testPersistence() {
  std::string dir = tempDir("col");
  Config cfg;
  cfg.name = "p"; cfg.dim = 64;
  json before;
  {
    Collection c(cfg, dir);
    json docs = json::array();
    for (uint64_t i = 0; i < 600; ++i) docs.push_back(demo::product(i));
    c.upsert(docs);
    c.remove("sku-000010");
    c.upsert(json::array({{{"id", "sku-000020"}, {"text", "replacement garden hose"}, {"meta", {{"category", "garden"}}}}}));
    before = c.search({{"text", "ergonomic office chair with lumbar support"}, {"k", 5}});
    // A snapshot that cannot be written is an error, not a silent success.
    fs::create_directory(dir + "/graph.snap.tmp");
    CHECK_THROWS(c.snapshot());
    fs::remove(dir + "/graph.snap.tmp");
    CHECK(c.snapshot());
    c.upsert(json::array({demo::product(700), demo::product(701)}));   // written after the snapshot
  }
  {
    Collection c(cfg, dir);
    CHECK(c.loadedFromSnapshot());
    CHECK(c.count() == 601);
    CHECK(!c.get("sku-000010"));
    CHECK((*c.get("sku-000020"))["text"] == "replacement garden hose");
    CHECK(c.get("sku-000701").has_value());
    json after = c.search({{"text", "ergonomic office chair with lumbar support"}, {"k", 5}});
    CHECK(ids(after) == ids(before));
    CHECK(c.search({{"text", (*c.get("sku-000702"))["text"]}, {"k", 1}})["hits"][0]["id"] == "sku-000702");
  }
  // Without the snapshot the graph is rebuilt from the log and answers the same.
  fs::remove(dir + "/graph.snap");
  {
    Collection c(cfg, dir);
    CHECK(!c.loadedFromSnapshot() && c.count() == 601);
    CHECK(ids(c.search({{"text", "ergonomic office chair with lumbar support"}, {"k", 5}})) == ids(before));
  }
  // A crash mid-write: cut the log inside its last record.
  auto size = fs::file_size(dir + "/docs.log");
  fs::resize_file(dir + "/docs.log", size - 40);
  {
    Collection c(cfg, dir);
    CHECK(c.tornBytes() > 0 && c.count() == 600);
    CHECK(!c.get("sku-000702") && c.get("sku-000701").has_value());
    c.upsert(json::array({demo::product(702)}));
  }
  {
    Collection c(cfg, dir);
    CHECK(c.tornBytes() == 0 && c.count() == 601);
    // Compaction drops the two dead copies, shrinks the log and survives a restart.
    auto logBefore = fs::file_size(dir + "/docs.log");
    CHECK(c.stats()["deleted"] == 2);
    // A compaction that cannot write its new log fails and changes nothing.
    const json kept = *c.get("sku-000701");
    fs::create_directory(dir + "/docs.log.compact");
    { std::ofstream f(dir + "/docs.log.compact/in-the-way"); }
    CHECK_THROWS(c.compact());
    fs::remove_all(dir + "/docs.log.compact");
    CHECK(c.count() == 601 && c.stats()["deleted"] == 2 && fs::file_size(dir + "/docs.log") == logBefore);
    CHECK(*c.get("sku-000701") == kept && !kept["text"].get<std::string>().empty());
    CHECK(ids(c.search({{"text", "ergonomic office chair with lumbar support"}, {"k", 5}})) == ids(before));
    CHECK(c.compact() == 2 && c.compact() == 0);
    CHECK(c.stats()["deleted"] == 0 && c.count() == 601);
    CHECK(fs::file_size(dir + "/docs.log") < logBefore);
    CHECK(ids(c.search({{"text", "ergonomic office chair with lumbar support"}, {"k", 5}})) == ids(before));
  }
  {
    Collection c(cfg, dir);
    CHECK(c.loadedFromSnapshot() && c.count() == 601 && c.stats()["deleted"] == 0);
    CHECK(ids(c.search({{"text", "ergonomic office chair with lumbar support"}, {"k", 5}})) == ids(before));
  }
  // A snapshot that does not match the log is ignored, not trusted.
  { std::ofstream f(dir + "/graph.snap", std::ios::binary | std::ios::trunc); f << "QRYSNAP1 this is not a graph"; }
  {
    Collection c(cfg, dir);
    CHECK(!c.loadedFromSnapshot() && c.count() == 601);
    CHECK(ids(c.search({{"text", "ergonomic office chair with lumbar support"}, {"k", 5}})) == ids(before));
  }
  fs::remove_all(dir);
}

// Everything in a response except how long it took.
json answer(json r) { r.erase("took_us"); return r; }

void testCompactionKeepsResults() {
  std::string dir = tempDir("compact");
  Config cfg;
  cfg.name = "c"; cfg.dim = 96;
  const std::vector<json> queries = {
    {{"text", "ergonomic office chair with lumbar support"}, {"k", 10}, {"mode", "keyword"}, {"explain", true}},
    {{"text", "wireless noise cancelling headphones"}, {"k", 10}, {"mode", "vector"}, {"exact", true}, {"explain", true}},
    {{"text", "quiet mechanical keyboard"}, {"k", 10}, {"mode", "hybrid"}, {"alpha", 0.3}, {"exact", true}, {"explain", true}},
    {{"text", "stainless steel water bottle"}, {"k", 20}, {"mode", "hybrid"}, {"exact", true}, {"filter", {{"in_stock", true}}}},
    {{"text", "robot vacuum"}, {"k", 5}, {"mode", "keyword"}, {"filter", {{"price", {{"lte", 200}}}}}, {"explain", true}},
    {{"text", "standing desk bamboo"}, {"k", 10}, {"mode", "hybrid"}, {"ef", 2000}},
    {{"text", "4K monitor with USB-C"}, {"k", 10}, {"mode", "vector"}, {"ef", 2000}},
  };
  std::vector<json> before;
  {
    Collection c(cfg, dir);
    json docs = json::array();
    for (uint64_t i = 0; i < 900; ++i) docs.push_back(demo::product(i));
    c.upsert(docs);
    // Delete a third, and replace some of the rest with different text.
    for (uint64_t i = 0; i < 900; i += 3) CHECK(c.remove((*c.get(demo::product(i)["id"]))["id"]));
    json changed = json::array();
    for (uint64_t i = 1; i < 900; i += 45) { json d = demo::product(i + 5000); d["id"] = demo::product(i)["id"]; changed.push_back(d); }
    c.upsert(changed);
    const json stats = c.stats();
    CHECK(stats["count"] == 600 && stats["deleted"] == 320);
    for (const json& q : queries) before.push_back(answer(c.search(q)));
    CHECK(before[0]["hits"].size() == 10 && before[0]["hits"][0]["explain"]["keyword"]["documents"] == 600);
    CHECK(c.compact() == 320);
    CHECK(c.stats()["deleted"] == 0 && c.count() == 600);
    // The same hits, scores and explanations, number for number.
    for (size_t i = 0; i < queries.size(); ++i) CHECK(answer(c.search(queries[i])) == before[i]);
  }
  {
    Collection c(cfg, dir);
    CHECK(c.count() == 600 && c.stats()["deleted"] == 0);
    for (size_t i = 0; i < queries.size(); ++i) CHECK(answer(c.search(queries[i])) == before[i]);
  }
  fs::remove_all(dir);
}

void testBenchAndRecallOnText() {
  Config cfg;
  cfg.name = "b"; cfg.dim = 128;
  Collection c(cfg, "");
  json docs = json::array();
  for (uint64_t i = 0; i < 3000; ++i) docs.push_back(demo::product(i));
  c.upsert(docs);
  json r = c.bench({{"queries", 100}, {"k", 10}, {"efs", {16, 128}}});
  CHECK(r["runs"].size() == 2);
  double low = r["runs"][0]["recall"], high = r["runs"][1]["recall"];
  std::printf("    recall@10 on 3,000 catalogue items: ef 16 = %.3f, ef 128 = %.3f\n", low, high);
  CHECK(high >= low && high > 0.95);
  CHECK(r["exact"]["p50_us"].get<double>() > 0);
  CHECK_THROWS(c.bench({{"efs", "fast"}}));

  // A broad filter still goes through the graph and returns only matching documents.
  json s = c.search({{"text", "laptop with oled display"}, {"filter", {{"in_stock", true}}}, {"mode", "vector"}});
  CHECK(s["plan"] == "graph" && s["hits"].size() == 10);
  for (auto& h : s["hits"]) CHECK(h["meta"]["in_stock"] == true);
  s = c.search({{"text", "laptop with oled display"}, {"filter", {{"category", "laptops"}, {"price", {{"lt", 600}}}}}});
  CHECK(s["plan"] == "exact");
  for (auto& h : s["hits"]) CHECK(h["meta"]["category"] == "laptops" && h["meta"]["price"].get<double>() < 600);
  CHECK(demo::product(5) == demo::product(5));
  CHECK(demo::product(5) != demo::product(6));
}

void testDatabase() {
  std::string dir = tempDir("db");
  {
    Database db(dir);
    CHECK(db.list().empty());
    Config cfg = Database::parseConfig({{"name", "docs"}, {"dim", 32}, {"metric", "dot"}});
    CHECK(cfg.dim == 32 && cfg.metric == Metric::Dot && cfg.embedder == "hash");
    db.create(cfg)->upsert(sampleDocs());
    CHECK_THROWS(db.create(cfg));
    CHECK_THROWS(db.get("nope"));
    CHECK(db.find("nope") == nullptr);
    db.create(Database::parseConfig({{"name", "tmp"}}));
    CHECK(db.drop("tmp") && !db.drop("tmp"));
    db.flushAll();
  }
  {
    Database db(dir);
    CHECK(db.list().size() == 1);
    auto c = db.get("docs");
    CHECK(c->count() == 5 && c->config().dim == 32 && c->config().metric == Metric::Dot);
    CHECK(c->loadedFromSnapshot());
  }
  // A collection whose settings cannot be read is reported and left alone:
  // it is neither loaded nor overwritten by a new collection of the same name.
  { std::ofstream f(dir + "/docs/config.json", std::ios::trunc); f << "{ this is not json"; }
  fs::create_directory(dir + "/unrelated");
  {
    Database db(dir);
    CHECK(db.list().empty());
    CHECK(db.skipped().size() == 1 && db.skipped()[0].first == "docs" && db.skipped()[0].second == "config.json is not valid JSON");
    auto logSize = fs::file_size(dir + "/docs/docs.log");
    CHECK_THROWS(db.create(Database::parseConfig({{"name", "docs"}, {"dim", 8}})));
    CHECK(db.find("docs") == nullptr && fs::file_size(dir + "/docs/docs.log") == logSize);
    CHECK(db.create(Database::parseConfig({{"name", "unrelated"}}))->count() == 0);
  }
  CHECK_THROWS(Database::parseConfig({{"name", "Has Spaces"}}));
  CHECK_THROWS(Database::parseConfig({{"name", "../escape"}}));
  CHECK_THROWS(Database::parseConfig({{"name", "x"}, {"dim", 1}}));
  CHECK_THROWS(Database::parseConfig({{"name", "x"}, {"metric", "hamming"}}));
  CHECK_THROWS(Database::parseConfig({{"name", "x"}, {"embedder", "gpt"}}));
  CHECK_THROWS(Database::parseConfig({{"dim", 8}}));
  CHECK_THROWS(Database::parseConfig(json::array()));
  fs::remove_all(dir);
}

void testHttp() {
  std::string dir = tempDir("http");
  Database db(dir);
  ServerOptions opt;
  opt.key = "s3cret";
  opt.version = "test";
  httplib::Server svr;
  buildServer(svr, db, opt);
  int port = svr.bind_to_any_port("127.0.0.1");
  CHECK(port > 0);
  std::thread t([&] { svr.listen_after_bind(); });
  svr.wait_until_ready();
  {
    httplib::Client anon("127.0.0.1", port);
    auto r = anon.Get("/");
    CHECK(r && r->status == 200 && r->get_header_value("Content-Type").rfind("text/html", 0) == 0);
    r = anon.Get("/api/meta");
    CHECK(r && r->status == 200 && json::parse(r->body)["needs_key"] == true);
    r = anon.Get("/api/collections");
    CHECK(r && r->status == 401 && json::parse(r->body).contains("error"));

    // A wrong key is refused, including one of the right length.
    r = anon.Get("/api/collections", httplib::Headers{{"Authorization", "Bearer s3creT"}});
    CHECK(r && r->status == 401);
    r = anon.Get("/api/collections", httplib::Headers{{"Authorization", "Bearer s3cret-and-more"}});
    CHECK(r && r->status == 401);
    CHECK(sameSecret("abc", "abc") && !sameSecret("abc", "abd") && !sameSecret("abc", "ab") && sameSecret("", ""));

    httplib::Client cli("127.0.0.1", port);
    cli.set_default_headers({{"Authorization", "Bearer s3cret"}});
    auto post = [&](const std::string& path, const json& b) { return cli.Post(path, b.dump(), "application/json"); };
    r = post("/api/collections", {{"name", "shop"}, {"dim", 64}});
    CHECK(r && r->status == 201 && json::parse(r->body)["count"] == 0);
    r = post("/api/collections", {{"name", "shop"}});
    CHECK(r && r->status == 409);
    r = post("/api/collections", {{"name", "Bad Name"}});
    CHECK(r && r->status == 400);
    r = cli.Post("/api/collections", "{not json", "application/json");
    CHECK(r && r->status == 400 && json::parse(r->body)["error"].get<std::string>().find("the request body is not valid JSON: line 1, column") == 0);

    r = post("/api/collections/shop/docs", {{"docs", sampleDocs()}});
    CHECK(r && r->status == 200 && json::parse(r->body)["count"] == 5);
    // A large batch sent the way plain `curl -d` sends it, labelled as a form.
    json many = json::array();
    for (uint64_t i = 0; i < 300; ++i) many.push_back(demo::product(i));
    r = cli.Post("/api/collections/shop/docs", json{{"docs", many}}.dump(), "application/x-www-form-urlencoded");
    CHECK(r && r->status == 200 && json::parse(r->body)["count"] == 305);
    for (uint64_t i = 0; i < 300; ++i) db.get("shop")->remove(demo::product(i)["id"]);
    db.get("shop")->compact();
    r = post("/api/collections/shop/docs", {{"docs", json::array({{{"id", "x"}}})}});
    CHECK(r && r->status == 400);
    r = post("/api/collections/missing/docs", {{"docs", sampleDocs()}});
    CHECK(r && r->status == 404);

    r = post("/api/collections/shop/search", {{"text", "bluetooth speaker"}, {"k", 3}});
    CHECK(r && r->status == 200);
    json s = json::parse(r->body);
    CHECK(s["hits"].size() == 3 && s["hits"][0]["id"] == "e" && s["took_us"].get<long>() >= 0);
    // Explanations survive the trip through JSON with their parts still adding up.
    r = post("/api/collections/shop/search", {{"text", "bluetooth speaker"}, {"k", 3}, {"explain", true}});
    CHECK(r && r->status == 200);
    if (r && r->status == 200) {
      json found = json::parse(r->body);
      CHECK(found["explain"]["plan"] == found["plan"] && found["hits"].size() == 3);
      for (auto& h : found["hits"]) {
        const json& f = h["explain"]["fusion"];
        CHECK(f["vector"]["contribution"].get<double>() + f["keyword"]["contribution"].get<double>() == h["score"].get<double>());
        double words = 0;
        for (auto& t : h["explain"]["keyword"]["terms"]) words += t["score"].get<double>();
        CHECK(std::fabs(words - h["explain"]["keyword"]["score"].get<double>()) < 1e-5);
      }
      CHECK(found["hits"][0]["explain"]["summary"] == "ranked 1st by vector similarity, 1st by keywords");
    }
    r = post("/api/collections/shop/search", {{"text", "bluetooth speaker"}, {"explain", 1}});
    CHECK(r && r->status == 400);
    r = post("/api/collections/shop/search", {{"text", "desk"}, {"filter", {{"price", {{"oops", 1}}}}}});
    CHECK(r && r->status == 400);

    r = cli.Get("/api/collections/shop/docs/c");
    CHECK(r && r->status == 200 && json::parse(r->body)["meta"]["category"] == "keyboards");
    r = cli.Delete("/api/collections/shop/docs/c");
    CHECK(r && r->status == 200);
    r = cli.Get("/api/collections/shop/docs/c");
    CHECK(r && r->status == 404);
    r = cli.Get("/api/collections/shop");
    CHECK(r && r->status == 200 && json::parse(r->body)["count"] == 4);
    r = cli.Get("/api/collections/shop/facets");
    CHECK(r && r->status == 200 && json::parse(r->body).contains("category"));
    r = cli.Get("/api/collections/shop/map?n=50");
    CHECK(r && r->status == 200 && json::parse(r->body)["points"].size() == 4);
    r = cli.Get("/api/collections/shop/map?n=lots");
    CHECK(r && r->status == 400);
    r = cli.Get("/api/collections/shop/map?n=-5");
    CHECK(r && r->status == 400);
    r = cli.Get("/api/collections/shop/map?n=50x");
    CHECK(r && r->status == 400);
    r = post("/api/collections/shop/compact", json::object());
    CHECK(r && r->status == 200 && json::parse(r->body)["dropped"] == 1);
    fs::remove(dir + "/shop/graph.snap");
    r = post("/api/collections/shop/snapshot", json::object());
    CHECK(r && r->status == 200 && json::parse(r->body)["saved"] == true && fs::exists(dir + "/shop/graph.snap"));
    r = post("/api/collections/shop/bench", {{"k", 50}});
    CHECK(r && r->status == 400);
    r = cli.Get("/api/collections");
    CHECK(r && r->status == 200 && json::parse(r->body)["collections"].size() == 1);
    r = cli.Get("/api/nothing-here");
    CHECK(r && r->status == 404 && json::parse(r->body).contains("error"));
    r = cli.Delete("/api/collections/shop");
    CHECK(r && r->status == 200);
    r = cli.Get("/api/collections/shop");
    CHECK(r && r->status == 404);
    CHECK(!fs::exists(dir + "/shop"));
  }
  svr.stop();
  t.join();
  fs::remove_all(dir);
}

// A server on a free port for the life of the object.
struct Running {
  httplib::Server svr;
  std::thread thread;
  int port = 0;
  Running(Database& db, const ServerOptions& opt) {
    buildServer(svr, db, opt);
    port = svr.bind_to_any_port("127.0.0.1");
    thread = std::thread([this] { svr.listen_after_bind(); });
    svr.wait_until_ready();
  }
  ~Running() { svr.stop(); thread.join(); }
};

std::string slurp(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  std::ostringstream os;
  os << f.rdbuf();
  return os.str();
}

void testKeyStore() {
  // Published SHA-256 test vectors.
  CHECK(sha256Hex("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  CHECK(sha256Hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  CHECK(sha256Hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") == "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
  CHECK(sha256Hex(std::string(1000000, 'a')) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
  // Lengths either side of the padding boundary.
  CHECK(sha256Hex(std::string(55, 'x')) == "d5e285683cd4efc02d021a5c62014694958901005d6f71e89e0989fac77e4072");
  CHECK(sha256Hex(std::string(56, 'x')) == "04c26261370ee7541549d16dee320c723e3fd14671e66a099afe0a377c16888e");
  CHECK(sha256Hex(std::string(64, 'x')) == "7ce100971f64e7001e8fe5a51973ecdfe1ced42befe7ee8d5fd6219506b5393c");
  CHECK(sameSecret("abc", "abc") && !sameSecret("abc", "abd") && !sameSecret("abc", "ab") && sameSecret("", ""));

  std::string dir = tempDir("keys");
  fs::create_directories(dir);
  const std::string file = dir + "/keys.json";
  std::string readSecret, writeSecret, writeId;
  {
    KeyStore keys(file);
    CHECK(keys.size() == 0 && keys.persistent());
    CHECK_THROWS(keys.create("", Role::Read));
    CHECK_THROWS(keys.create(std::string(65, 'n'), Role::Read));
    CHECK_THROWS(keys.create("line\nbreak", Role::Read));
    CHECK_THROWS(keys.create("no role", Role::None));
    CHECK(keys.size() == 0 && !fs::exists(file));
    auto [w, ws] = keys.create("indexer", Role::Write);
    auto [r, rs] = keys.create("website search", Role::Read);
    writeSecret = ws; readSecret = rs; writeId = w.id;
    CHECK(ws.rfind("qk_", 0) == 0 && ws.size() == 51 && ws != rs && w.id != r.id);
    CHECK(w.prefix == ws.substr(0, 9) && w.hash == sha256Hex(ws) && w.hash.size() == 64 && w.created > 0);
    // Only the hash is kept: the secret is nowhere in the file or the listing.
    const std::string onDisk = slurp(file);
    CHECK(onDisk.find(w.hash) != std::string::npos && onDisk.find(r.hash) != std::string::npos);
    CHECK(onDisk.find(ws) == std::string::npos && onDisk.find(ws.substr(12)) == std::string::npos);
    CHECK(onDisk.find(rs) == std::string::npos && onDisk.find(rs.substr(12)) == std::string::npos);
    const std::string listed = keys.list().dump();
    CHECK(listed.find(ws.substr(12)) == std::string::npos && listed.find(w.hash) == std::string::npos);
    CHECK(keys.list().size() == 2 && keys.list()[0]["name"] == "indexer" && keys.list()[0]["role"] == "write" && keys.list()[0]["last_used"].is_null());

    auto m = keys.match(ws);
    CHECK(m && m->id == w.id && m->role == Role::Write);
    m = keys.match(rs);
    CHECK(m && m->id == r.id && m->role == Role::Read && m->name == "website search");
    CHECK(keys.list()[1]["last_used"].is_number());
    // Near misses: one character off, cut short, extended, the hash itself.
    std::string off = ws; off.back() = off.back() == '0' ? '1' : '0';
    CHECK(!keys.match(off) && !keys.match(ws.substr(0, 50)) && !keys.match(ws + "0") && !keys.match(w.hash) && !keys.match("") && !keys.match(w.prefix));
    CHECK(keys.count(Role::Write) == 1 && keys.count(Role::Read) == 1);
  }
  {
    // Keys survive a restart, and still match.
    KeyStore keys(file);
    CHECK(keys.size() == 2);
    auto m = keys.match(writeSecret);
    CHECK(m && m->id == writeId && m->role == Role::Write && m->name == "indexer");
    CHECK(keys.match(readSecret) && keys.match(readSecret)->role == Role::Read);
    CHECK(!keys.revoke("ffffffffff"));
    auto gone = keys.revoke(writeId);
    CHECK(gone && gone->name == "indexer" && keys.size() == 1);
    CHECK(!keys.match(writeSecret) && keys.match(readSecret));
    CHECK(slurp(file).find(sha256Hex(writeSecret)) == std::string::npos);
  }
  {
    KeyStore keys(file);
    CHECK(keys.size() == 1 && !keys.match(writeSecret) && keys.match(readSecret));
  }
  // A key file that cannot be read stops the start rather than opening the server.
  { std::ofstream f(file, std::ios::trunc); f << "{\"keys\": [{\"id\": \"1\"}]}"; }
  CHECK_THROWS(KeyStore(file));
  { std::ofstream f(file, std::ios::trunc); f << "not json"; }
  CHECK_THROWS(KeyStore(file));
  // In memory: works, writes nothing.
  KeyStore mem("");
  auto [k, secret] = mem.create("temp", Role::Read);
  CHECK(!mem.persistent() && mem.match(secret) && mem.match(secret)->id == k.id);
  fs::remove_all(dir);
}

void testAccess() {
  std::string dir = tempDir("access");
  Database db(dir);
  Admin admin(dir);
  ServerOptions opt;
  opt.version = "test";
  opt.admin = &admin;
  Running server(db, opt);
  auto client = [&](const std::string& secret) {
    auto c = std::make_unique<httplib::Client>("127.0.0.1", server.port);
    if (!secret.empty()) c->set_default_headers({{"Authorization", "Bearer " + secret}});
    return c;
  };
  auto post = [](httplib::Client& c, const std::string& path, const json& b) { return c.Post(path, b.dump(), "application/json"); };
  auto anon = client("");

  // No keys yet: the API is open, as it is without --key.
  auto r = anon->Get("/api/meta");
  CHECK(r && r->status == 200 && json::parse(r->body)["needs_key"] == false && json::parse(r->body)["role"] == "write");
  r = post(*anon, "/api/collections", {{"name", "shop"}, {"dim", 64}});
  CHECK(r && r->status == 201);
  r = post(*anon, "/api/collections/shop/docs", {{"docs", sampleDocs()}});
  CHECK(r && r->status == 200);
  r = anon->Get("/api/admin/keys");
  CHECK(r && r->status == 200 && json::parse(r->body)["enforced"] == false && json::parse(r->body)["keys"].empty());

  // The first key must be able to manage the others.
  r = post(*anon, "/api/admin/keys", {{"name", "reader"}, {"role", "read"}});
  CHECK(r && r->status == 400 && admin.keys.size() == 0);
  r = post(*anon, "/api/admin/keys", {{"name", "reader"}, {"role", "owner"}});
  CHECK(r && r->status == 400);
  r = post(*anon, "/api/admin/keys", {{"role", "write"}});
  CHECK(r && r->status == 400);
  r = post(*anon, "/api/admin/keys", {{"name", "ops"}, {"role", "write"}});
  CHECK(r && r->status == 201);
  const json made = json::parse(r->body);
  const std::string writeKey = made["secret"], writeId = made["id"];
  CHECK(made["role"] == "write" && made["name"] == "ops" && !made.contains("hash") && writeKey.rfind("qk_", 0) == 0);

  // From here on every call needs a key.
  r = anon->Get("/api/meta");
  CHECK(r && r->status == 200 && json::parse(r->body)["needs_key"] == true && json::parse(r->body)["role"].is_null());
  r = anon->Get("/");
  CHECK(r && r->status == 200);
  r = anon->Get("/api/collections");
  CHECK(r && r->status == 401 && json::parse(r->body).contains("error"));
  r = post(*anon, "/api/collections/shop/search", {{"text", "headphones"}});
  CHECK(r && r->status == 401);
  r = anon->Get("/api/admin/keys");
  CHECK(r && r->status == 401);
  r = post(*anon, "/api/admin/keys", {{"name", "sneak"}, {"role", "write"}});
  CHECK(r && r->status == 401 && admin.keys.size() == 1);
  std::string wrong = writeKey; wrong.back() = wrong.back() == 'a' ? 'b' : 'a';
  r = client(wrong)->Get("/api/collections");
  CHECK(r && r->status == 401);
  r = client(sha256Hex(writeKey))->Get("/api/collections");   // the stored hash is not a key
  CHECK(r && r->status == 401);
  r = anon->Get("/api/collections", httplib::Headers{{"Authorization", writeKey}});   // no 'Bearer'
  CHECK(r && r->status == 401);
  r = anon->Get("/api/collections", httplib::Headers{{"Authorization", "Basic " + writeKey}});
  CHECK(r && r->status == 401);

  auto ops = client(writeKey);
  r = ops->Get("/api/meta");
  CHECK(r && json::parse(r->body)["role"] == "write" && json::parse(r->body)["key"]["name"] == "ops");
  r = post(*ops, "/api/admin/keys", {{"name", "storefront"}, {"role", "read"}});
  CHECK(r && r->status == 201);
  const std::string readKey = json::parse(r->body)["secret"], readId = json::parse(r->body)["id"];
  r = ops->Get("/api/admin/keys");
  CHECK(r && r->status == 200 && json::parse(r->body)["keys"].size() == 2 && json::parse(r->body)["enforced"] == true);
  CHECK(r->body.find(readKey.substr(12)) == std::string::npos && r->body.find(sha256Hex(readKey)) == std::string::npos);

  // A read-only key can look and search...
  auto reader = client(readKey);
  r = reader->Get("/api/meta");
  CHECK(r && json::parse(r->body)["role"] == "read" && json::parse(r->body)["key"]["id"] == readId);
  r = reader->Get("/api/collections");
  CHECK(r && r->status == 200 && json::parse(r->body)["collections"].size() == 1);
  r = reader->Get("/api/collections/shop");
  CHECK(r && r->status == 200);
  r = post(*reader, "/api/collections/shop/search", {{"text", "headphones"}, {"k", 2}});
  CHECK(r && r->status == 200 && json::parse(r->body)["hits"].size() == 2);
  r = reader->Get("/api/collections/shop/docs/a");
  CHECK(r && r->status == 200);
  r = reader->Get("/api/collections/shop/facets");
  CHECK(r && r->status == 200);
  r = reader->Get("/api/collections/shop/map");
  CHECK(r && r->status == 200);
  r = post(*reader, "/api/collections/shop/bench", {{"k", 50}});
  CHECK(r && r->status == 400);   // allowed, and refused only for asking too much of five documents
  // ...but every route that changes or manages something answers 403.
  auto forbidden = [&](const httplib::Result& res) { return res && res->status == 403 && json::parse(res->body).contains("error"); };
  CHECK(forbidden(post(*reader, "/api/collections", {{"name", "mine"}})));
  CHECK(forbidden(post(*reader, "/api/collections/shop/docs", {{"docs", sampleDocs()}})));
  CHECK(forbidden(reader->Delete("/api/collections/shop/docs/a")));
  CHECK(forbidden(reader->Delete("/api/collections/shop")));
  CHECK(forbidden(post(*reader, "/api/collections/shop/compact", json::object())));
  CHECK(forbidden(post(*reader, "/api/collections/shop/snapshot", json::object())));
  CHECK(forbidden(post(*reader, "/api/collections/shop/docs/x/search", json::object())));   // not the search route
  CHECK(post(*reader, "/api/collections/Shop/search", json::object())->status == 404);   // a search, of a collection there cannot be
  CHECK(forbidden(reader->Get("/api/admin/keys")));
  CHECK(forbidden(reader->Get("/api/admin/audit")));
  CHECK(forbidden(post(*reader, "/api/admin/keys", {{"name", "more"}, {"role", "write"}})));
  CHECK(forbidden(reader->Delete("/api/admin/keys/" + writeId)));
  CHECK(forbidden(reader->Delete("/api/admin/keys/" + readId)));
  CHECK(forbidden(reader->Put("/api/collections/shop", "{}", "application/json")));
  CHECK(db.get("shop")->count() == 5 && !db.find("mine") && admin.keys.size() == 2);

  // A read-write key can do all of it.
  r = post(*ops, "/api/collections/shop/docs", {{"docs", json::array({{{"id", "f"}, {"text", "espresso machine"}}})}});
  CHECK(r && r->status == 200 && json::parse(r->body)["count"] == 6);
  r = ops->Delete("/api/collections/shop/docs/f");
  CHECK(r && r->status == 200);
  r = post(*ops, "/api/collections/shop/compact", json::object());
  CHECK(r && r->status == 200 && json::parse(r->body)["dropped"] == 1);

  // The last read-write key cannot go while read-only keys would be left stranded.
  r = ops->Delete("/api/admin/keys/" + writeId);
  CHECK(r && r->status == 409 && admin.keys.size() == 2);
  r = ops->Delete("/api/admin/keys/0000");
  CHECK(r && r->status == 404);
  r = ops->Delete("/api/admin/keys/" + readId);
  CHECK(r && r->status == 200 && json::parse(r->body)["keys"] == 1);
  r = reader->Get("/api/collections");
  CHECK(r && r->status == 401);   // revoked keys stop working at once
  r = ops->Delete("/api/admin/keys/" + writeId);
  CHECK(r && r->status == 200);
  // No keys left: open again.
  r = anon->Get("/api/collections");
  CHECK(r && r->status == 200);
  r = ops->Get("/api/collections");
  CHECK(r && r->status == 200);

  // The key given at start is a read-write key that stored keys sit beside.
  {
    ServerOptions withKey;
    withKey.key = "s3cret";
    withKey.admin = &admin;
    Running second(db, withKey);
    httplib::Client boss("127.0.0.1", second.port);
    boss.set_default_headers({{"Authorization", "Bearer s3cret"}});
    r = post(boss, "/api/admin/keys", {{"name", "first is read-only"}, {"role", "read"}});
    CHECK(r && r->status == 201);   // allowed: the start key can still manage
    const std::string viewer = json::parse(r->body)["secret"];
    httplib::Client v("127.0.0.1", second.port);
    v.set_default_headers({{"Authorization", "Bearer " + viewer}});
    r = v.Get("/api/collections");
    CHECK(r && r->status == 200);
    r = v.Delete("/api/collections/shop");
    CHECK(r && r->status == 403);
    r = boss.Get("/api/meta");
    CHECK(r && json::parse(r->body)["role"] == "write" && json::parse(r->body)["key"].is_null());
    r = boss.Get("/api/admin/keys");
    CHECK(r && r->status == 200 && json::parse(r->body)["server_key"] == true && json::parse(r->body)["keys"].size() == 1);
    httplib::Client nobody("127.0.0.1", second.port);
    r = nobody.Get("/api/collections");
    CHECK(r && r->status == 401);
  }
  fs::remove_all(dir);
}

void testAudit() {
  std::string dir = tempDir("audit");
  std::string writeKey;
  {
    Database db(dir);
    Admin admin(dir);
    ServerOptions opt;
    opt.admin = &admin;
    Running server(db, opt);
    httplib::Client cli("127.0.0.1", server.port);
    auto post = [&](const std::string& path, const json& b) { return cli.Post(path, b.dump(), "application/json"); };
    auto r = cli.Get("/api/admin/audit");
    CHECK(r && r->status == 200 && json::parse(r->body)["entries"].empty() && json::parse(r->body)["persistent"] == true);
    r = post("/api/collections", {{"name", "shop"}, {"dim", 64}});
    CHECK(r && r->status == 201);
    r = post("/api/collections", {{"name", "shop"}});   // refused, and noted as refused
    CHECK(r && r->status == 409);
    r = post("/api/collections/shop/docs", {{"docs", sampleDocs()}});
    CHECK(r && r->status == 200);
    r = post("/api/admin/keys", {{"name", "ops"}, {"role", "write"}});
    CHECK(r && r->status == 201);
    writeKey = json::parse(r->body)["secret"];
    cli.set_default_headers({{"Authorization", "Bearer " + writeKey}});
    r = post("/api/collections/shop/compact", json::object());
    CHECK(r && r->status == 200);
    r = cli.Get("/api/admin/audit");
    CHECK(r && r->status == 200);
    const json a = json::parse(r->body);
    CHECK(a["total"] == 4 && a["entries"].size() == 4);
    // Newest first; searches and document writes are not admin actions.
    CHECK(a["entries"][0]["action"] == "collection.compact" && a["entries"][0]["target"] == "shop" && a["entries"][0]["ok"] == true);
    CHECK(a["entries"][0]["actor"]["kind"] == "key" && a["entries"][0]["actor"]["name"] == "ops");
    CHECK(a["entries"][1]["action"] == "key.create" && a["entries"][1]["target"] == "ops" && a["entries"][1]["detail"]["role"] == "write");
    CHECK(a["entries"][1]["actor"]["kind"] == "open");
    CHECK(a["entries"][2]["action"] == "collection.create" && a["entries"][2]["ok"] == false && a["entries"][2]["detail"].contains("error"));
    CHECK(a["entries"][3]["action"] == "collection.create" && a["entries"][3]["ok"] == true && a["entries"][3]["at"].get<long long>() > 1600000000000LL);
    CHECK(r->body.find(writeKey.substr(12)) == std::string::npos);   // the trail never holds a secret
    r = cli.Get("/api/admin/audit?limit=2");
    CHECK(r && json::parse(r->body)["entries"].size() == 2 && json::parse(r->body)["total"] == 4);
    r = cli.Get("/api/admin/audit?limit=all");
    CHECK(r && r->status == 400);
  }
  CHECK(fs::exists(dir + "/.quarry/audit.log") && slurp(dir + "/.quarry/audit.log").find(writeKey.substr(12)) == std::string::npos);
  {
    // A restart keeps the trail, the keys, and goes on adding to both.
    Database db(dir);
    CHECK(db.list().size() == 1 && db.skipped().empty());   // the admin folder is not mistaken for a collection
    Admin admin(dir);
    CHECK(admin.audit.total() == 4 && admin.keys.size() == 1);
    json entries = admin.audit.recent(10);
    CHECK(entries.size() == 4 && entries[0]["action"] == "collection.compact" && entries[3]["action"] == "collection.create");
    ServerOptions opt;
    opt.admin = &admin;
    Running server(db, opt);
    httplib::Client cli("127.0.0.1", server.port);
    auto r = cli.Get("/api/admin/audit");
    CHECK(r && r->status == 401);
    cli.set_default_headers({{"Authorization", "Bearer " + writeKey}});
    r = cli.Delete("/api/collections/shop");
    CHECK(r && r->status == 200);
    r = cli.Get("/api/admin/audit");
    CHECK(r && r->status == 200 && json::parse(r->body)["total"] == 5 && json::parse(r->body)["entries"][0]["action"] == "collection.delete");
    CHECK(json::parse(r->body)["entries"][0]["detail"]["documents"] == 5);
  }
  // A crash in the middle of writing an entry loses that entry only.
  const auto whole = fs::file_size(dir + "/.quarry/audit.log");
  fs::resize_file(dir + "/.quarry/audit.log", whole - 7);
  {
    Admin admin(dir);
    CHECK(admin.audit.total() == 4 && admin.audit.recent(1)[0]["action"] == "collection.compact");
    admin.audit.record(Caller{}, "127.0.0.1", "test.entry", "x", json::object(), true);
  }
  {
    Admin admin(dir);
    CHECK(admin.audit.total() == 5 && admin.audit.recent(1)[0]["action"] == "test.entry");
  }
  // Without a data directory the trail lives in memory.
  Admin mem("");
  mem.audit.record(Caller{}, "", "test.entry", "x", json::object(), true);
  CHECK(!mem.persistent() && !mem.audit.persistent() && mem.audit.total() == 1);
  fs::remove_all(dir);
}

// Flips one byte of a file in place.
void flipByte(const std::string& path, std::uintmax_t at) {
  std::fstream f(path, std::ios::in | std::ios::out | std::ios::binary);
  f.seekg(std::streamoff(at));
  char c = 0;
  f.get(c);
  f.seekp(std::streamoff(at));
  f.put(char(c ^ 0x5a));
}

std::string checkStatus(const json& report, const std::string& name) {
  for (const json& c : report["checks"]) if (c["name"] == name) return c["status"];
  return "missing";
}

// Every file of the audit trail: how many there are and the space they take.
std::pair<size_t, uint64_t> auditFiles(const std::string& dir) {
  size_t files = 0;
  uint64_t total = 0;
  for (const auto& e : fs::directory_iterator(dir + "/.quarry"))
    if (e.path().filename().string().rfind("audit.log", 0) == 0 && e.is_regular_file()) { ++files; total += e.file_size(); }
  return {files, total};
}

// The server program, run as a user runs it.
struct Program {
  pid_t pid = -1;
  int port = 0;
  explicit Program(const std::string& dir, const std::vector<std::string>& more = {}, int wanted = 0,
                   const std::vector<std::pair<std::string, std::string>>& environment = {}) {
    std::vector<std::string> args = {"quarry", "serve", "--port", std::to_string(wanted), "--data", dir};
    args.insert(args.end(), more.begin(), more.end());
    std::vector<char*> argv;
    for (std::string& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);
    int out[2];
    if (::pipe(out) != 0) throw std::runtime_error("no pipe");
    pid = ::fork();
    if (pid == 0) {
      ::dup2(out[1], 1);
      ::close(out[0]); ::close(out[1]);
      ::unsetenv("QUARRY_KEY");
      if (!environment.empty()) ::dup2(1, 2);   // a replica says on its error output that the primary is away
      for (const auto& [name, value] : environment) ::setenv(name.c_str(), value.c_str(), 1);
      ::execv(QUARRY_BINARY, argv.data());
      ::_exit(127);
    }
    ::close(out[1]);
    std::string said;
    const std::string before = "://127.0.0.1:";
    char buf[512];
    while (said.find("(data in") == std::string::npos) {
      const ssize_t n = ::read(out[0], buf, sizeof buf);
      if (n <= 0) break;
      said.append(buf, size_t(n));
    }
    output_ = out[0];
    if (const size_t at = said.find(before); at != std::string::npos) port = std::atoi(said.c_str() + at + before.size());
  }
  // Ends it with a signal and returns the status waitpid gives.
  int stop(int signal) {
    int status = -1;
    if (pid > 0) { ::kill(pid, signal); ::waitpid(pid, &status, 0); }
    pid = -1;
    return status;
  }
  ~Program() { stop(SIGKILL); ::close(output_); }

 private:
  int output_ = -1;
};

void testStatsAcrossRestarts() {
  const std::string dir = tempDir("stats"), file = dir + "/.quarry/stats.json";
  auto read = [](httplib::Client& cli, const char* path) { auto r = cli.Get(path); return r && r->status == 200 ? json::parse(r->body) : json::object(); };
  auto routeNamed = [](const json& status, const std::string& name) {
    for (const json& r : status["requests"]["routes"]) if (r["route"] == name) return r;
    return json(json::object());
  };
  const std::string searches = "POST /api/collections/{name}/search";
  json slow, status;
  {
    Program server(dir);
    CHECK(server.port > 0);
    httplib::Client cli("127.0.0.1", server.port);
    auto post = [&](const std::string& path, const json& b) { auto r = cli.Post(path, b.dump(), "application/json"); return r ? r->status : 0; };
    CHECK(post("/api/collections", {{"name", "shop"}, {"dim", 64}}) == 201);
    CHECK(post("/api/collections/shop/docs", {{"docs", sampleDocs()}}) == 200);
    CHECK(post("/api/admin/settings", {{"slow_query_ms", 0}}) == 200);
    for (const char* text : {"headphones", "coffee", "quiet keyboard"}) CHECK(post("/api/collections/shop/search", {{"text", text}, {"filter", {{"price", {{"gte", 1}}}}}}) == 200);
    CHECK(post("/api/collections/shop/search", {{"k", 3}}) == 400);
    slow = read(cli, "/api/admin/slow");
    status = read(cli, "/api/admin/status");
    CHECK(slow["entries"].size() == 3 && slow["persistent"] == true && routeNamed(status, searches)["count"] == 4);
    const int ended = server.stop(SIGTERM);
    CHECK(WIFEXITED(ended) && WEXITSTATUS(ended) == 0);
  }
  CHECK(fs::exists(file) && (fs::status(file).permissions() & (fs::perms::group_all | fs::perms::others_all)) == fs::perms::none);
  {
    // What the console asks for after the restart is what it got before.
    Program server(dir);
    httplib::Client cli("127.0.0.1", server.port);
    CHECK(read(cli, "/api/admin/slow") == slow);
    const json now = read(cli, "/api/admin/status");
    CHECK(routeNamed(now, searches) == routeNamed(status, searches));
    CHECK(now["requests"]["since"] == status["requests"]["since"] && now["requests"]["total"].get<uint64_t>() > status["requests"]["total"].get<uint64_t>());
    CHECK(now["started_at"].get<long long>() > status["started_at"].get<long long>());
    // And it goes on from there.
    CHECK(cli.Post("/api/collections/shop/search", json{{"text", "lamp"}}.dump(), "application/json"));
    CHECK(read(cli, "/api/admin/slow")["seen"] == 4 && routeNamed(read(cli, "/api/admin/status"), searches)["count"] == 5);
    // Cleared stays cleared, even when the server is then killed.
    auto r = cli.Delete("/api/admin/slow");
    CHECK(r && r->status == 200);
    server.stop(SIGKILL);
  }
  {
    Program server(dir);
    httplib::Client cli("127.0.0.1", server.port);
    const json after = read(cli, "/api/admin/slow");
    CHECK(after["entries"].empty() && after["seen"] == 4 && routeNamed(read(cli, "/api/admin/status"), searches)["count"] == 5);
  }

  // However many searches and routes there are, the file stays small.
  {
    Admin admin(dir);
    const std::string wide(200, '\x01');
    for (size_t i = 0; i < 5000; ++i)
      admin.slow.add({{"at", 1}, {"collection", std::string(48, 'c')}, {"total_us", i}, {"engine_us", i}, {"mode", "hybrid"}, {"plan", "graph"},
                      {"k", 10}, {"matched", 5}, {"total", 5}, {"text", wide}, {"filter", wide + wide.substr(0, 100)}});
    for (int route = 0; route < 40; ++route)
      for (int shift = 0; shift < 64; ++shift) for (uint64_t part = 0; part < 8; ++part) admin.metrics.route("GET /" + std::to_string(route)).add((8 + part) << shift >> 3, false);
    admin.saveStats();
    CHECK(fs::file_size(file) < (2u << 20));
    Admin again(dir);
    CHECK(again.slow.toJson(SlowLog::kKept) == admin.slow.toJson(SlowLog::kKept) && again.slow.toJson(1)["kept"] == SlowLog::kKept);
    CHECK(again.metrics.route("GET /7").toJson() == admin.metrics.route("GET /7").toJson());
  }
  // A file that is damaged, or holds something else, costs its contents only.
  const json entry = {{"at", 1}, {"collection", "c"}, {"total_us", 9}, {"engine_us", 8}, {"mode", "vector"}, {"plan", "graph"}, {"k", 1}, {"matched", 1}, {"total", 1}};
  json noTime = entry, badMode = entry;
  noTime.erase("total_us");
  badMode["mode"] = 7;
  const json counts = {{"route", "GET /x"}, {"count", 2}, {"errors", 0}, {"total_us", 6}, {"max_us", 3}, {"buckets", {{3, 2}}}};
  json outside = counts;
  outside["route"] = "GET /y";
  outside["buckets"] = {{100000, 2}};
  for (const std::string& text : {std::string("not json"), std::string(), std::string("[]"), std::string("{\"requests\": 5, \"slow\": []}"),
                                  json{{"requests", {{"since", 5}, {"routes", {counts, outside, 3}}}}, {"slow", {{"seen", "x"}, {"entries", {entry, noTime, badMode, 4}}}}}.dump()}) {
    { std::ofstream f(file, std::ios::trunc); f << text; }
    Admin admin(dir);
    const bool good = text.find("total_us") != std::string::npos;
    CHECK(admin.slow.toJson(10)["entries"].size() == (good ? 1 : 0) && admin.slow.toJson(10)["seen"] == (good ? 1 : 0));
    CHECK(admin.metrics.route("GET /x").count == (good ? 2 : 0) && admin.metrics.route("GET /y").count == 0);
    CHECK(good ? admin.metrics.since() == 5 : admin.metrics.since() > 1600000000000LL);
  }
  // In memory there is no file.
  Admin mem("");
  mem.saveStats();
  CHECK(!fs::exists("/stats.json"));
  fs::remove_all(dir);
}

void testAuditRotation() {
  const std::string dir = tempDir("auditrotation"), log = dir + "/.quarry/audit.log";
  const AuditLimits limits{100000, 5};
  auto write = [](AuditLog& a, int i) { a.record(Caller{}, "127.0.0.1", "test.entry", "shop", {{"n", i}}, true); };
  // The entries kept are the newest ones, with none missing between them.
  auto unbroken = [](const AuditLog& a, int newest) {
    const json kept = a.recent(AuditLog::kKept);
    if (kept.size() != a.total()) return false;
    for (size_t i = 0; i < kept.size(); ++i) if (kept[i]["detail"]["n"] != newest - int(i)) return false;
    return true;
  };
  const int n = 4000;
  uint64_t kept = 0;
  {
    Admin admin(dir, limits);
    uint64_t largest = 0, written = 0;
    size_t most = 0;
    for (int i = 0; i < n; ++i) {
      write(admin.audit, i);
      const auto [files, total] = auditFiles(dir);
      largest = std::max(largest, total);
      most = std::max(most, files);
      if (i == 0) written = total;
    }
    CHECK(written * n > 4 * limits.bytes);          // it was filled several times over
    CHECK(largest <= limits.bytes && most == limits.files);
    CHECK(largest > limits.bytes * 3 / 4);          // and the room it has is used
    kept = admin.audit.total();
    CHECK(kept > 100 && kept < uint64_t(n) && unbroken(admin.audit, n - 1));
    const json r = admin.audit.retained();
    CHECK(r["bytes"] == auditFiles(dir).second && r["max_bytes"] == limits.bytes && r["files"] == auditFiles(dir).first && r["max_files"] == 5);
    CHECK(r["oldest"] == admin.audit.recent(AuditLog::kKept).back()["at"] && r["newest"] == admin.audit.recent(1)[0]["at"]);
  }
  {
    // A restart reads every file back, in order, and the range with them.
    Database db(dir);
    Admin admin(dir, limits);
    CHECK(admin.audit.total() == kept && unbroken(admin.audit, n - 1));
    ServerOptions opt;
    opt.admin = &admin;
    Running server(db, opt);
    httplib::Client cli("127.0.0.1", server.port);
    auto r = cli.Get("/api/admin/audit?limit=5");
    const json a = r ? json::parse(r->body) : json::object();
    CHECK(a["entries"].size() == 5 && a["total"] == kept && a["retained"]["oldest"].get<long long>() <= a["retained"]["newest"].get<long long>());
    CHECK(a["retained"]["max_bytes"] == limits.bytes);
    // A refused request with an enormous name does not fill the log with it.
    r = cli.Post("/api/admin/keys", json{{"name", std::string(1u << 20, 'x')}, {"role", "write"}}.dump(), "application/json");
    CHECK(r && r->status == 400 && admin.audit.recent(1)[0]["target"].get<std::string>().size() < 400);
    admin.audit.record(Caller{}, "", "test.long", std::string(5000, '\x01'), {{"error", std::string(50000, '\x01')}, {"other", std::string(50000, 'y')}}, false);
    CHECK(admin.audit.recent(1)[0].dump().size() <= AuditLog::kMaxEntry && admin.audit.recent(1)[0]["detail"]["shortened"] == true);
    CHECK(auditFiles(dir).second <= limits.bytes);
  }
  {
    // Lower limits apply from the next start, and the newest entries stay.
    Admin admin(dir, AuditLimits{40000, 2});
    CHECK(auditFiles(dir).first <= 2 && auditFiles(dir).second <= 40000);
    CHECK(admin.audit.recent(1)[0]["action"] == "test.long");
  }
  fs::remove_all(dir);

  // The log of a version without a limit: one file, far over it.
  fs::create_directories(dir + "/.quarry");
  {
    Wal w;
    w.open(log, [](std::string_view, uint64_t) {});
    for (int i = 0; i < 3000; ++i) w.append(json{{"at", 1000 + i}, {"action", "test.entry"}, {"detail", {{"n", i}}}}.dump());
    w.sync();
    CHECK(w.size() > limits.bytes);
  }
  {
    AuditLog a(log, limits);
    CHECK(auditFiles(dir).second <= limits.bytes && auditFiles(dir).first == 1 && a.total() > 500 && unbroken(a, 2999));
    CHECK(a.retained()["oldest"] == 1000 + 3000 - (long long)(a.total()));
    for (int i = 3000; i < 3400; ++i) { write(a, i); CHECK(auditFiles(dir).second <= limits.bytes); }
    CHECK(unbroken(a, 3399));
  }

  // A crash between two renames leaves a number out; nothing is lost by it.
  {
    uint64_t before = 0;
    { AuditLog a(log, limits); before = a.total(); }
    CHECK(fs::exists(log + ".1") && fs::exists(log + ".2"));
    for (int i = 5; i >= 2; --i) if (fs::exists(log + "." + std::to_string(i))) fs::rename(log + "." + std::to_string(i), log + "." + std::to_string(i + 1));
    AuditLog a(log, limits);
    CHECK(a.total() == before && unbroken(a, 3399));
    for (int i = 3400; i < 4200; ++i) write(a, i);
    CHECK(unbroken(a, 4199) && auditFiles(dir).second <= limits.bytes && auditFiles(dir).first <= 5);
  }
  {
    // A file that cannot be renamed: entries stay in memory, the log does not
    // grow past its share, and writing resumes once the way is clear.
    for (int i = 1; i <= 6; ++i) fs::remove(log + "." + std::to_string(i));
    fs::create_directories(log + ".1/in-the-way");
    AuditLog a(log, limits);
    int next = 4200;
    for (int held = 0; held < 3 && next < 5000; ++next) {
      const auto before = fs::file_size(log);
      write(a, next);
      if (fs::file_size(log) == before) ++held;
    }
    CHECK(next < 5000 && unbroken(a, next - 1) && fs::file_size(log) <= limits.bytes / limits.files);
    fs::remove_all(log + ".1");
    write(a, next);
    CHECK(fs::is_regular_file(log + ".1") && unbroken(a, next));
    AuditLog again(log, limits);
    CHECK(again.recent(1)[0]["detail"]["n"] == next);
  }
  CHECK_THROWS(AuditLog(log, AuditLimits{100000, 1}));
  CHECK_THROWS(AuditLog(log, AuditLimits{10000, 5}));

  // In memory there is a limit too, and the count says what is kept.
  AuditLog mem("");
  for (int i = 0; i < int(AuditLog::kKept) + 10; ++i) write(mem, i);
  CHECK(mem.total() == AuditLog::kKept && unbroken(mem, int(AuditLog::kKept) + 9) && !mem.retained().contains("max_bytes"));
  fs::remove_all(dir);
}

void testVerify() {
  const std::string root = tempDir("verify"), dir = root + "/v";
  Config cfg;
  cfg.name = "v"; cfg.dim = 64;
  {
    Database db(root);
    auto held = db.create(cfg);
    Collection& c = *held;
    json docs = json::array();
    for (uint64_t i = 0; i < 400; ++i) docs.push_back(demo::product(i));
    c.upsert(docs);
    for (uint64_t i = 0; i < 400; i += 7) c.remove(demo::product(i)["id"]);
    json r = c.verify();
    CHECK(r["status"] == "ok" && r["ok"] == true && r["checks"].size() == 7 && r["took_ms"].get<double>() >= 0);
    for (const json& check : r["checks"]) CHECK(check["status"] == "ok" && !check["detail"].get<std::string>().empty());
    CHECK(checkStatus(r, "Graph file") == "ok");   // none saved yet is not a fault
    CHECK(c.snapshot());
    r = c.verify();
    CHECK(r["status"] == "ok" && checkStatus(r, "Graph file") == "ok");
    const json stats = c.stats();
    CHECK(stats["graph_nodes"] == 400 && stats["deleted"] == 58 && stats["graph_file_bytes"].get<uint64_t>() == fs::file_size(dir + "/graph.snap"));
    CHECK(stats["disk_bytes"].get<uint64_t>() == fs::file_size(dir + "/docs.log") + fs::file_size(dir + "/graph.snap") + fs::file_size(dir + "/config.json"));

    // One changed byte in the middle of the log is found, and nothing else is blamed.
    const auto logSize = fs::file_size(dir + "/docs.log");
    flipByte(dir + "/docs.log", logSize / 2);
    r = c.verify();
    CHECK(r["status"] == "fail" && r["ok"] == false && checkStatus(r, "Log file") == "fail");
    CHECK(checkStatus(r, "Documents") == "ok" && checkStatus(r, "Graph") == "ok" && checkStatus(r, "Graph file") == "ok");
    flipByte(dir + "/docs.log", logSize / 2);
    CHECK(c.verify()["status"] == "ok");
    // A log that lost its tail.
    fs::resize_file(dir + "/docs.log", logSize - 11);
    r = c.verify();
    CHECK(r["status"] == "fail" && checkStatus(r, "Log file") == "fail");
    // The same for the saved graph.
    c.compact();   // rewrites the log, so the files are whole again
    CHECK(c.verify()["status"] == "ok" && c.stats()["graph_nodes"] == 342);
    flipByte(dir + "/graph.snap", fs::file_size(dir + "/graph.snap") - 9);
    r = c.verify();
    CHECK(r["status"] == "fail" && checkStatus(r, "Graph file") == "fail" && checkStatus(r, "Log file") == "ok");
    CHECK(c.snapshot() && c.verify()["status"] == "ok");
    { std::ofstream f(dir + "/config.json", std::ios::trunc); f << "{\"name\": \"other\"}"; }
    r = c.verify();
    CHECK(r["status"] == "fail" && checkStatus(r, "Settings file") == "fail");
    // Checking changes nothing.
    CHECK(c.count() == 342 && c.search({{"text", "office chair"}, {"k", 3}})["hits"].size() == 3);
  }
  Config mem;
  mem.name = "m"; mem.dim = 32;
  Collection inMemory(mem, "");
  CHECK(inMemory.verify()["status"] == "ok");   // empty
  inMemory.upsert(sampleDocs());
  json r = inMemory.verify();
  CHECK(r["status"] == "ok" && r["checks"].size() == 5 && checkStatus(r, "Files") == "ok");

  // The graph walk on its own: every node of a freshly built graph is reached.
  const size_t n = 300, dim = 16;
  std::vector<float> arena = randomVectors(n, dim, 9, true);
  Hnsw g(dim, Metric::Cosine, 8, 100, &arena);
  CHECK(g.check().ok && g.check().reachable == 0);
  for (uint32_t i = 0; i < n; ++i) g.insert(i);
  const Hnsw::Health h = g.check();
  CHECK(h.ok && h.problem.empty() && h.reachable == n && h.links >= n);
  fs::remove_all(root);
}

// What followed a damaged record is kept in a file. It can be read back, into a
// collection of its own and never over the one it came from.
void testRecoverDamagedLog() {
  const std::string dir = tempDir("recover");
  Config cfg;
  cfg.name = "articles"; cfg.dim = 32;
  auto doc = [](int n) { return json{{"id", "a" + std::to_string(n)}, {"text", "article number " + std::to_string(n) + " about storage engines"}, {"meta", {{"n", n}}}}; };
  {
    Database db(dir);
    auto c = db.create(cfg);
    for (int n = 1; n <= 6; ++n) c->upsert(json::array({doc(n)}));
    CHECK(c->remove("a2"));
    c->upsert(json::array({doc(7)}));
    CHECK(c->stats()["damaged_log_copies"].empty());
  }
  const std::string log = dir + "/articles/docs.log";
  std::vector<uint64_t> ends;
  Wal::scan(log, [&](std::string_view, uint64_t end) { ends.push_back(end); });
  CHECK(ends.size() == 8);
  // One byte inside the second record: the write of a2.
  { std::fstream f(log, std::ios::in | std::ios::out | std::ios::binary); f.seekp(std::streamoff(ends[0] + 20)); f.put('\x7f'); }
  const uint64_t lost = ends[1] - ends[0];
  for (int start = 0; start < 2; ++start) {
    // The second time round the server has been restarted since the damage was found, and the file is still offered.
    Database db(dir);
    Admin admin(dir);
    auto c = db.get("articles");
    CHECK(c->count() == 1 && c->get("a1") && !c->get("a3"));
    CHECK((start == 0) == !c->setAside().empty());
    CHECK(c->stats()["damaged_log_copies"] == json::array({"docs.log.damaged"}));
    const std::string as = start == 0 ? "rescued" : "rescued-again";
    json report;
    auto r = admin.snapshots.recover(db, "articles", as, report);
    // Six of the seven records in the copy can be read: four writes, the deletion of a2, and a7.
    CHECK(report["recovered_from"] == "articles" && report["records"] == 6 && report["skipped_bytes"] == lost && report["records_not_understood"] == 0);
    CHECK(report["bytes"] == ends[7] - ends[0] && report["files"].size() == 1 && report["files"][0]["name"] == "docs.log.damaged");
    CHECK(report["documents"] == 5 && r->count() == 5 && r->config().name == as && r->config().dim == 32);
    for (int n = 3; n <= 7; ++n) CHECK(r->get("a" + std::to_string(n)) && (*r->get("a" + std::to_string(n)))["meta"]["n"] == n);
    CHECK(!r->get("a1") && !r->get("a2"));
    // The copy deletes a2 and does not hold it: said, so that nobody takes its absence for a loss.
    CHECK(report["deletions_of_other_documents"]["count"] == 1 && report["deletions_of_other_documents"]["ids"] == json::array({"a2"}));
    CHECK(r->search({{"text", "article number 5"}, {"k", 1}})["hits"][0]["id"] == "a5");
    CHECK(r->verify()["ok"] == true);
    // The collection it came from is as it was, and so is the file.
    CHECK(c->count() == 1 && fs::file_size(dir + "/articles/docs.log.damaged") == ends[7] - ends[0]);
    CHECK_THROWS(admin.snapshots.recover(db, "articles", as, report));          // the name is taken
    CHECK_THROWS(admin.snapshots.recover(db, "articles", "../elsewhere", report));
    CHECK_THROWS(admin.snapshots.recover(db, "nowhere", "x", report));
    CHECK_THROWS(admin.snapshots.recover(db, as, "y", report));                 // nothing was ever cut from this one
    CHECK(!db.find("x") && !db.find("y") && !fs::exists(dir + "/.quarry/snapshots/.staging/x"));
  }
  {
    // It opens again as any collection does.
    Database db(dir);
    CHECK(db.get("rescued")->count() == 5 && db.get("rescued-again")->count() == 5 && db.get("articles")->count() == 1);
  }

  // A copy that is rubbish from end to end gives an empty collection and says how much it passed over.
  const std::string noise = dir + "/noise.bin";
  { std::ofstream f(noise, std::ios::binary); for (int i = 0; i < 5000; ++i) f.put(char(i * 131 + 7)); }
  size_t seen = 0;
  const Wal::Salvage nothing = Wal::salvage(noise, [&](std::string_view) { ++seen; });
  CHECK(seen == 0 && nothing.records == 0 && nothing.skipped == 5000 && nothing.bytes == 5000);
  // Records with rubbish before, between and after them are all found, in order.
  const std::string mixed = dir + "/mixed.log";
  { Wal w; w.open(mixed, [](std::string_view, uint64_t) {}); w.append("first"); w.append("second"); w.sync(); }
  std::string whole;
  { std::ifstream f(mixed, std::ios::binary); whole.assign(std::istreambuf_iterator<char>(f), {}); }
  { std::ofstream f(mixed, std::ios::binary); f << "junk" << whole.substr(0, 13) << "more junk" << whole.substr(13) << "\x01\x02"; }
  std::vector<std::string> got;
  const Wal::Salvage found = Wal::salvage(mixed, [&](std::string_view p) { got.emplace_back(p); });
  CHECK(got == (std::vector<std::string>{"first", "second"}) && found.records == 2 && found.skipped == 4 + 9 + 2);
  CHECK_THROWS(Wal::salvage(dir + "/no-such-file", [](std::string_view) {}));
  fs::remove_all(dir);
}

// Deleted entries keep their space until a compaction. One is started when they
// are at least half of what a collection holds, and not for a handful.
void testCompactsWhenMostlyDeleted() {
  Config cfg;
  cfg.name = "churn"; cfg.dim = 32;
  Database db("");
  auto c = db.create(cfg);
  json docs = json::array();
  for (int n = 0; n < 2400; ++n) docs.push_back({{"id", "d" + std::to_string(n)}, {"text", "note " + std::to_string(n) + " on a subject " + std::to_string(n % 37)}});
  c->upsert(docs);
  std::vector<std::string> told;
  auto due = [&] { told.clear(); db.compactDue([&](const std::string& name, size_t dropped, size_t left) { told.push_back(name + " " + std::to_string(dropped) + " " + std::to_string(left)); }); return told; };
  for (int n = 0; n < 999; ++n) c->remove("d" + std::to_string(n));
  CHECK(c->compactIfDue() == 0 && due().empty());
  // A thousand deleted, and still fewer than the documents that are left.
  for (int n = 999; n < 1199; ++n) c->remove("d" + std::to_string(n));
  CHECK(c->compactIfDue() == 0 && due().empty() && c->stats()["deleted"] == 1199);
  c->remove("d1199");
  const json before = c->search({{"text", "note 2000 on a subject"}, {"k", 10}, {"mode", "keyword"}});
  CHECK(due() == (std::vector<std::string>{"churn 1200 1200"}));
  CHECK(c->count() == 1200 && c->stats()["deleted"] == 0 && c->stats()["graph_nodes"] == 1200);
  CHECK(ids(c->search({{"text", "note 2000 on a subject"}, {"k", 10}, {"mode", "keyword"}})) == ids(before));
  CHECK(due().empty() && c->compactIfDue() == 0);
  // A small collection is left alone however much of it is deleted.
  Config small = cfg;
  small.name = "small";
  auto s = db.create(small);
  s->upsert(json::array({{{"id", "x"}, {"text", "one"}}, {{"id", "y"}, {"text", "two"}}}));
  s->remove("x"); s->remove("y");
  CHECK(due().empty() && s->stats()["deleted"] == 2);
  // Updating a document leaves its old entry behind as a delete does, so a collection that is only ever updated is compacted too.
  for (int round = 0; round < 2; ++round)
    for (int n = 1200; n < 2400; ++n) c->upsert(json::array({{{"id", "d" + std::to_string(n)}, {"text", "rewritten " + std::to_string(round) + " note " + std::to_string(n)}}}));
  CHECK(c->stats()["deleted"] == 2400 && due() == (std::vector<std::string>{"churn 2400 1200"}) && c->count() == 1200);
}

void testSnapshots() {
  // Names that could reach outside the snapshots folder are never accepted.
  for (const char* bad : {"", ".", "..", "../x", "..\\x", "a/b", "/etc/passwd", "a..b", "x.y", "~", "UPPER", "a b", "a%2fb", "caf\xc3\xa9", "a\nb"})
    CHECK(!validSnapshotName(bad));
  CHECK(!validSnapshotName(std::string("a\0b", 3)) && !validSnapshotName(std::string(81, 'a')));
  CHECK(validSnapshotName("catalogue-20261229-101500") && validSnapshotName(std::string(80, 'a')) && validSnapshotName("a_b-1"));

  std::string dir = tempDir("snap");
  const std::string outside = dir + "-outside";
  fs::remove_all(outside);
  const std::vector<json> queries = {
    {{"text", "ergonomic office chair with lumbar support"}, {"k", 10}, {"explain", true}},
    {{"text", "wireless noise cancelling headphones"}, {"k", 10}, {"mode", "vector"}, {"ef", 32}, {"explain", true}},
    {{"text", "quiet mechanical keyboard"}, {"k", 10}, {"mode", "keyword"}, {"explain", true}},
    {{"text", "stainless steel water bottle"}, {"k", 20}, {"mode", "hybrid"}, {"alpha", 0.8}, {"filter", {{"in_stock", true}}}},
    {{"text", "robot vacuum"}, {"k", 5}, {"exact", true}},
  };
  std::vector<json> atSnapshot;
  {
    Database db(dir);
    Admin admin(dir);
    Config cfg;
    cfg.name = "shop"; cfg.dim = 96; cfg.M = 12;
    auto shop = db.create(cfg);
    json docs = json::array();
    for (uint64_t i = 0; i < 800; ++i) docs.push_back(demo::product(i));
    shop->upsert(docs);
    for (uint64_t i = 0; i < 800; i += 9) shop->remove(demo::product(i)["id"]);   // deleted entries travel with the snapshot
    for (const json& q : queries) atSnapshot.push_back(answer(shop->search(q)));

    CHECK(admin.snapshots.available() && admin.snapshots.list().empty());
    // Searches keep being answered while the snapshot is written.
    std::atomic<bool> stop{false};
    std::atomic<size_t> answered{0}, wrong{0};
    std::thread searcher([&] {
      while (!stop) { if (answer(shop->search(queries[0])) != atSnapshot[0]) ++wrong; ++answered; }
    });
    while (answered == 0) std::this_thread::yield();
    json made = admin.snapshots.create(*shop, "before-sale");
    const size_t afterSnap = answered;
    while (answered == afterSnap) std::this_thread::yield();   // and after it
    stop = true;
    searcher.join();
    CHECK(wrong == 0 && answered > afterSnap);
    CHECK(made["name"] == "before-sale" && made["collection"] == "shop" && made["documents"] == 711 && made["deleted"] == 89);
    CHECK(made["bytes"].get<uint64_t>() > fs::file_size(dir + "/shop/docs.log") && made["created"].get<long long>() > 1600000000000LL);
    const std::string folder = dir + "/.quarry/snapshots/before-sale";
    CHECK(fs::exists(folder + "/manifest.json") && fs::exists(folder + "/docs.log") && fs::exists(folder + "/graph.snap") && fs::exists(folder + "/config.json"));
    CHECK(fs::file_size(folder + "/docs.log") == fs::file_size(dir + "/shop/docs.log"));
    CHECK_THROWS(admin.snapshots.create(*shop, "before-sale"));   // taken
    json unnamed = admin.snapshots.create(*shop, "");
    CHECK(unnamed["name"].get<std::string>().rfind("shop-20", 0) == 0 && validSnapshotName(unnamed["name"]));
    CHECK(admin.snapshots.list().size() == 2);

    // Unsafe names are refused by every operation, and nothing is written outside.
    for (const char* bad : {"..", "../../" , "../shop", "a/b", ".", "/tmp/x", "x/../../y"}) {
      CHECK_THROWS(admin.snapshots.create(*shop, bad));
      CHECK_THROWS(admin.snapshots.restore(db, bad, "copy"));
      CHECK_THROWS(admin.snapshots.restore(db, "before-sale", bad));
      CHECK_THROWS(admin.snapshots.remove(bad));
    }
    CHECK_THROWS(admin.snapshots.create(*shop, "../../../" + fs::path(outside).filename().string()));
    CHECK(!fs::exists(outside) && admin.snapshots.list().size() == 2 && db.list().size() == 1);
    CHECK(fs::exists(dir + "/shop/docs.log") && fs::exists(dir + "/.quarry/keys.json") == false);

    // The collection moves on after the snapshot.
    json later = json::array();
    for (uint64_t i = 2000; i < 2100; ++i) later.push_back(demo::product(i));
    shop->upsert(later);
    for (uint64_t i = 1; i < 800; i += 4) shop->remove(demo::product(i)["id"]);
    shop->compact();
    CHECK(answer(shop->search(queries[0])) != atSnapshot[0]);

    // Restoring gives back exactly what was there: same hits, scores and
    // explanations, through the graph as well as by exact scan.
    CHECK_THROWS(admin.snapshots.restore(db, "before-sale", "shop"));       // would overwrite
    CHECK_THROWS(admin.snapshots.restore(db, "no-such-snapshot", "copy"));
    auto copy = admin.snapshots.restore(db, "before-sale", "shop-restored");
    CHECK(copy->config().name == "shop-restored" && copy->config().dim == 96 && copy->config().M == 12);
    CHECK(copy->count() == 711 && copy->stats()["deleted"] == 89 && copy->loadedFromSnapshot());
    for (size_t i = 0; i < queries.size(); ++i) CHECK(answer(copy->search(queries[i])) == atSnapshot[i]);
    CHECK(copy->verify()["status"] == "ok" && db.find("shop-restored") == copy);
    CHECK_THROWS(admin.snapshots.restore(db, "before-sale", "shop-restored"));
    // The copy is its own collection: writing to it leaves the snapshot alone.
    copy->upsert(json::array({demo::product(5000)}));
    CHECK(copy->count() == 712);
    auto again = admin.snapshots.restore(db, "before-sale", "second");
    CHECK(again->count() == 711);
    for (size_t i = 0; i < queries.size(); ++i) CHECK(answer(again->search(queries[i])) == atSnapshot[i]);
    CHECK(!fs::exists(dir + "/.quarry/snapshots/.staging/second"));

    // A snapshot whose files no longer match its manifest is refused whole.
    flipByte(folder + "/docs.log", fs::file_size(folder + "/docs.log") / 3);
    CHECK_THROWS(admin.snapshots.restore(db, "before-sale", "from-damaged"));
    CHECK(!db.find("from-damaged") && !fs::exists(dir + "/from-damaged"));
    flipByte(folder + "/docs.log", fs::file_size(folder + "/docs.log") / 3);

    CHECK(!admin.snapshots.remove("no-such-snapshot"));
    auto gone = admin.snapshots.remove(unnamed["name"]);
    CHECK(gone && (*gone)["collection"] == "shop" && admin.snapshots.list().size() == 1 && !fs::exists(dir + "/.quarry/snapshots/" + unnamed["name"].get<std::string>()));
  }
  {
    // After a restart: the snapshot is still listed, the restored collections
    // load like any other, and the snapshot folder is not taken for one.
    Database db(dir);
    Admin admin(dir);
    CHECK(db.skipped().empty() && db.list().size() == 3);
    CHECK(admin.snapshots.list().size() == 1 && admin.snapshots.list()[0]["name"] == "before-sale" && admin.snapshots.list()[0]["documents"] == 711);
    auto second = db.get("second");
    CHECK(second->count() == 711);
    for (size_t i = 0; i < queries.size(); ++i) CHECK(answer(second->search(queries[i])) == atSnapshot[i]);
    // A snapshot of the restored copy restores to the same answers again.
    admin.snapshots.create(*second, "second-generation");
    auto third = admin.snapshots.restore(db, "second-generation", "third");
    for (size_t i = 0; i < queries.size(); ++i) CHECK(answer(third->search(queries[i])) == atSnapshot[i]);

    // The same over HTTP, including the names a URL could smuggle in.
    ServerOptions opt;
    opt.admin = &admin;
    Running server(db, opt);
    httplib::Client cli("127.0.0.1", server.port);
    auto post = [&](const std::string& path, const json& b) { return cli.Post(path, b.dump(), "application/json"); };
    auto r = cli.Get("/api/admin/snapshots");
    CHECK(r && r->status == 200 && json::parse(r->body)["snapshots"].size() == 2 && json::parse(r->body)["available"] == true);
    r = post("/api/admin/snapshots", {{"collection", "third"}, {"name", "over-http"}});
    CHECK(r && r->status == 201 && json::parse(r->body)["documents"] == 711 && json::parse(r->body)["name"] == "over-http");
    r = post("/api/admin/snapshots", {{"collection", "third"}, {"name", "over-http"}});
    CHECK(r && r->status == 409);
    r = post("/api/admin/snapshots", {{"collection", "nothing"}});
    CHECK(r && r->status == 404);
    r = post("/api/admin/snapshots", json::object());
    CHECK(r && r->status == 400);
    for (const char* bad : {"..", "../escape", "a/b", "x.y", "Bad"}) {
      r = post("/api/admin/snapshots", {{"collection", "third"}, {"name", bad}});
      CHECK(r && r->status == 400);
      r = post("/api/admin/snapshots/over-http/restore", {{"as", bad}});
      CHECK(r && r->status == 400);
    }
    for (const char* bad : {"..", "%2e%2e", "..%2f..%2fshop", "x.y", "Bad", "a%20b"}) {
      r = cli.Delete(std::string("/api/admin/snapshots/") + bad);
      CHECK(r && (r->status == 400 || r->status == 404));
      r = post(std::string("/api/admin/snapshots/") + bad + "/restore", {{"as", "escaped"}});
      CHECK(r && (r->status == 400 || r->status == 404));
    }
    CHECK(!db.find("escaped") && fs::exists(dir + "/shop/docs.log") && fs::exists(dir + "/.quarry/snapshots/before-sale/manifest.json") && !fs::exists(outside));
    r = post("/api/admin/snapshots/over-http/restore", {{"as", "fourth"}});
    CHECK(r && r->status == 201 && json::parse(r->body)["count"] == 711 && json::parse(r->body)["name"] == "fourth");
    r = post("/api/admin/snapshots/over-http/restore", {{"as", "fourth"}});
    CHECK(r && r->status == 409);
    r = post("/api/admin/snapshots/missing/restore", {{"as", "fifth"}});
    CHECK(r && r->status == 404);
    r = post("/api/admin/snapshots/over-http/restore", json::object());
    CHECK(r && r->status == 400);
    r = post("/api/collections/fourth/search", queries[1]);
    CHECK(r && r->status == 200 && answer(json::parse(r->body)) == atSnapshot[1]);
    r = cli.Delete("/api/admin/snapshots/over-http");
    CHECK(r && r->status == 200);
    r = cli.Delete("/api/admin/snapshots/over-http");
    CHECK(r && r->status == 404);

    // Compaction reports the figures either side, and verification its checks.
    r = post("/api/collections/fourth/compact", json::object());
    CHECK(r && r->status == 200);
    json c = json::parse(r->body);
    CHECK(c["dropped"] == 89 && c["before"]["deleted"] == 89 && c["after"]["deleted"] == 0 && c["before"]["count"] == 711 && c["after"]["count"] == 711);
    CHECK(c["before"]["graph_nodes"] == 800 && c["after"]["graph_nodes"] == 711 && c["after"]["log_bytes"].get<uint64_t>() < c["before"]["log_bytes"].get<uint64_t>());
    CHECK(c["after"]["vector_bytes"].get<uint64_t>() < c["before"]["vector_bytes"].get<uint64_t>() && c["took_ms"].get<double>() > 0);
    r = post("/api/collections/fourth/verify", json::object());
    CHECK(r && r->status == 200 && json::parse(r->body)["status"] == "ok" && json::parse(r->body)["checks"].size() == 7);
    r = post("/api/collections/nothing/verify", json::object());
    CHECK(r && r->status == 404);
    // Every one of those admin actions is in the trail.
    size_t creates = 0, restores = 0, refused = 0;
    for (const json& e : admin.audit.recent(200)) {
      creates += e["action"] == "snapshot.create" ? 1 : 0;
      restores += e["action"] == "snapshot.restore" && e["ok"] == true ? 1 : 0;
      refused += e["ok"] == false ? 1 : 0;
    }
    CHECK(creates >= 2 && restores == 1 && refused > 5 && admin.audit.recent(1)[0]["action"] == "collection.verify");
  }
  // Without a data directory there is nowhere to keep snapshots, and it says so.
  Database memDb("");
  Admin memAdmin("");
  Config m;
  m.name = "m"; m.dim = 32;
  auto mc = memDb.create(m);
  CHECK(!memAdmin.snapshots.available() && memAdmin.snapshots.list().empty());
  CHECK_THROWS(memAdmin.snapshots.create(*mc, "x"));
  CHECK_THROWS(memAdmin.snapshots.restore(memDb, "x", "y"));
  fs::remove_all(dir);
}

void testStatusAndSlowQueries() {
  // Buckets: exact for short times, within an eighth for long ones, never out of order.
  size_t last = 0;
  for (uint64_t us : {0ull, 1ull, 15ull, 16ull, 17ull, 31ull, 32ull, 1000ull, 123456ull, 60000000ull, ~0ull}) {
    const size_t b = RouteStats::bucketOf(us);
    CHECK(b >= last && b < RouteStats::kBuckets);
    last = b;
    const double mid = double(RouteStats::bucketValue(b));
    CHECK(us < 16 ? RouteStats::bucketValue(b) == us : std::fabs(mid - double(us)) <= double(us) / 8.0 + 1.0);
  }
  RouteStats rs("GET /x");
  CHECK(rs.percentile(0.5) == 0 && rs.toJson()["count"] == 0);
  for (uint64_t i = 1; i <= 1000; ++i) rs.add(i * 10, i % 100 == 0);   // 10 us to 10 ms, evenly
  const json j = rs.toJson();
  CHECK(j["count"] == 1000 && j["errors"] == 10 && j["max_us"] == 10000 && std::fabs(j["mean_us"].get<double>() - 5005.0) < 0.01);
  CHECK(std::fabs(j["p50_us"].get<double>() - 5000) < 5000 / 8.0 && std::fabs(j["p95_us"].get<double>() - 9500) < 9500 / 8.0);
  CHECK(j["p50_us"].get<uint64_t>() <= j["p95_us"].get<uint64_t>() && j["p95_us"].get<uint64_t>() <= j["p99_us"].get<uint64_t>() && j["p99_us"].get<uint64_t>() <= 10000);
  CHECK(peakResidentBytes() > (1u << 20));
  const uint64_t resident = residentBytes();
  CHECK(resident == 0 || resident > (1u << 20));   // 0 only where the system does not report it

  std::string dir = tempDir("status");
  std::string readKey, writeKey;
  {
    Database db(dir);
    Admin admin(dir);
    CHECK(admin.slow.thresholdMs() == SlowLog::kDefaultMs);
    ServerOptions opt;
    opt.version = "9.9.9";
    opt.admin = &admin;
    Running server(db, opt);
    httplib::Client cli("127.0.0.1", server.port);
    auto post = [&](const std::string& path, const json& b) { return cli.Post(path, b.dump(), "application/json"); };
    auto r = post("/api/collections", {{"name", "shop"}, {"dim", 64}});
    CHECK(r && r->status == 201);
    r = post("/api/collections/shop/docs", {{"docs", sampleDocs()}});
    CHECK(r && r->status == 200);
    for (int i = 0; i < 7; ++i) { r = post("/api/collections/shop/search", {{"text", "headphones"}}); CHECK(r && r->status == 200); }
    r = post("/api/collections/shop/search", {{"k", 3}});   // nothing to search for
    CHECK(r && r->status == 400);
    r = cli.Get("/api/collections/nothing");
    CHECK(r && r->status == 404);

    r = cli.Get("/api/admin/status");
    CHECK(r && r->status == 200);
    json st = json::parse(r->body);
    CHECK(st["version"] == "9.9.9" && st["uptime_s"].get<long long>() >= 0 && st["started_at"].get<long long>() > 1600000000000LL);
    CHECK(st["memory"]["peak_resident_bytes"].get<uint64_t>() > (1u << 20) && st["memory"]["engine_bytes"].get<uint64_t>() > 5 * 64 * 4);
    CHECK(st["memory"]["resident_bytes"].is_null() || st["memory"]["resident_bytes"].get<uint64_t>() > (1u << 20));
    CHECK(st["data"]["persistent"] == true && st["data"]["dir"] == dir && st["data"]["bytes"].get<uint64_t>() >= fs::file_size(dir + "/shop/docs.log"));
    CHECK(st["collections"]["count"] == 1 && st["collections"]["documents"] == 5 && st["access"]["enforced"] == false && st["access"]["keys"] == 0);
    auto routeOf = [](const json& status, const std::string& name) {
      for (const json& x : status["requests"]["routes"]) if (x["route"] == name) return x;
      return json();
    };
    const json search = routeOf(st, "POST /api/collections/{name}/search");
    CHECK(search["count"] == 8 && search["errors"] == 1 && search["p50_us"].get<uint64_t>() > 0);
    CHECK(search["p50_us"].get<uint64_t>() <= search["p95_us"].get<uint64_t>() && search["p99_us"].get<uint64_t>() <= search["max_us"].get<uint64_t>());
    CHECK(routeOf(st, "POST /api/collections")["count"] == 1 && routeOf(st, "POST /api/collections/{name}/docs")["count"] == 1);
    CHECK(routeOf(st, "GET /api/collections/{name}")["errors"] == 1 && routeOf(st, "GET /api/collections/{name}/facets").is_null());
    CHECK(st["requests"]["total"] == 11 && st["requests"]["errors"] == 2 && st["requests"]["unauthorised"] == 0);
    CHECK(st["requests"]["routes"][0]["route"] == "POST /api/collections/{name}/search");   // busiest first

    // Nothing here took 20 ms, so nothing is in the slow log yet.
    r = cli.Get("/api/admin/slow");
    CHECK(r && r->status == 200 && json::parse(r->body)["entries"].empty() && json::parse(r->body)["threshold_ms"] == 20.0);
    for (const json& bad : {json{{"slow_query_ms", -1}}, json{{"slow_query_ms", "fast"}}, json{{"slow_query_ms", 1e9}}, json::object()}) {
      r = post("/api/admin/settings", bad);
      CHECK(r && r->status == 400);
    }
    r = post("/api/admin/settings", {{"slow_query_ms", 0}});
    CHECK(r && r->status == 200 && json::parse(r->body)["slow_query_ms"] == 0.0);
    r = post("/api/collections/shop/search", {{"text", "wireless noise cancelling headphones"}, {"k", 2}, {"mode", "hybrid"}, {"filter", {{"price", {{"lt", 500}}}}}});
    CHECK(r && r->status == 200);
    r = post("/api/collections/shop/search", {{"text", "coffee"}, {"mode", "keyword"}});
    CHECK(r && r->status == 200);
    r = post("/api/collections/shop/search", {{"text", std::string(500, 'x')}, {"mode", "vector"}, {"exact", true}});
    CHECK(r && r->status == 200);
    r = post("/api/collections/shop/search", json::object());   // a refused search is not a slow one
    CHECK(r && r->status == 400);
    r = cli.Get("/api/admin/slow");
    CHECK(r && r->status == 200);
    json slow = json::parse(r->body);
    CHECK(slow["entries"].size() == 3 && slow["seen"] == 3 && slow["kept"] == 3 && slow["threshold_ms"] == 0.0);
    for (size_t i = 1; i < slow["entries"].size(); ++i) CHECK(slow["entries"][i - 1]["total_us"].get<uint64_t>() >= slow["entries"][i]["total_us"].get<uint64_t>());
    json hybrid, keyword, vector;
    for (const json& e : slow["entries"]) (e["mode"] == "hybrid" ? hybrid : e["mode"] == "keyword" ? keyword : vector) = e;
    CHECK(hybrid["collection"] == "shop" && hybrid["text"] == "wireless noise cancelling headphones" && hybrid["plan"] == "exact" && hybrid["k"] == 2);
    CHECK(hybrid["filter"] == "{\"price\":{\"lt\":500}}" && hybrid["total"] == 5 && hybrid["matched"].get<int>() <= 5 && hybrid["ef"].is_number());
    CHECK(hybrid["total_us"].get<uint64_t>() >= hybrid["engine_us"].get<uint64_t>() && hybrid["at"].get<long long>() > 1600000000000LL);
    CHECK(keyword["plan"] == "keyword" && keyword["ef"].is_null() && keyword["filter"].is_null() && keyword["exact"] == false);
    CHECK(vector["plan"] == "exact" && vector["exact"] == true && vector["text"].get<std::string>().size() == 203);   // long text is cut
    CHECK(!r->body.empty() && r->body.find("\"hits\":[") == std::string::npos);
    r = cli.Get("/api/admin/slow?limit=1");
    CHECK(r && json::parse(r->body)["entries"].size() == 1 && json::parse(r->body)["kept"] == 3);
    r = post("/api/admin/settings", {{"slow_query_ms", 250.5}});
    CHECK(r && r->status == 200);
    r = post("/api/collections/shop/search", {{"text", "coffee"}});
    r = cli.Get("/api/admin/slow");
    CHECK(r && json::parse(r->body)["seen"] == 3 && json::parse(r->body)["threshold_ms"] == 250.5);
    r = cli.Delete("/api/admin/slow");
    CHECK(r && r->status == 200 && json::parse(r->body)["cleared"] == 3);
    r = cli.Get("/api/admin/slow");
    CHECK(r && json::parse(r->body)["entries"].empty());
    CHECK(admin.audit.recent(1)[0]["action"] == "slow-log.clear" && admin.audit.recent(2)[1]["action"] == "settings.change" && admin.audit.recent(2)[1]["detail"]["to"] == 250.5);

    // Calls turned away for want of a key, or of the right one, are counted.
    r = post("/api/admin/keys", {{"name", "ops"}, {"role", "write"}});
    writeKey = json::parse(r->body)["secret"];
    cli.set_default_headers({{"Authorization", "Bearer " + writeKey}});
    r = post("/api/admin/keys", {{"name", "viewer"}, {"role", "read"}});
    readKey = json::parse(r->body)["secret"];
    httplib::Client anon("127.0.0.1", server.port), viewer("127.0.0.1", server.port);
    viewer.set_default_headers({{"Authorization", "Bearer " + readKey}});
    r = anon.Get("/api/admin/status");
    CHECK(r && r->status == 401);
    for (const char* path : {"/api/admin/status", "/api/admin/slow", "/api/admin/settings", "/api/admin/snapshots"}) {
      r = viewer.Get(path);
      CHECK(r && r->status == 403);
    }
    r = viewer.Post("/api/admin/settings", "{\"slow_query_ms\": 0}", "application/json");
    CHECK(r && r->status == 403 && admin.slow.thresholdMs() == 250.5);
    r = cli.Get("/api/admin/status");
    st = json::parse(r->body);
    CHECK(st["requests"]["unauthorised"] == 1 && st["requests"]["forbidden"] == 5 && st["access"]["enforced"] == true);
    CHECK(st["access"]["keys"] == 2 && st["access"]["read_keys"] == 1 && st["access"]["write_keys"] == 1 && st["slow_queries"]["threshold_ms"] == 250.5);
  }
  {
    // The threshold is a setting, kept as soon as it is changed.
    Admin admin(dir);
    CHECK(admin.slow.thresholdMs() == 250.5 && admin.slow.toJson(10)["entries"].empty());
    { std::ofstream f(dir + "/.quarry/settings.json", std::ios::trunc); f << "not json"; }
    Admin again(dir);
    CHECK(again.slow.thresholdMs() == SlowLog::kDefaultMs);
  }
  // The slow log keeps the most recent entries only.
  SlowLog log;
  for (uint64_t i = 0; i < SlowLog::kKept + 50; ++i) log.add({{"total_us", i}});
  const json kept = log.toJson(SlowLog::kKept);
  CHECK(kept["kept"] == SlowLog::kKept && kept["seen"] == SlowLog::kKept + 50 && kept["entries"][0]["total_us"] == SlowLog::kKept + 49 && kept["entries"].back()["total_us"] == 50);
  fs::remove_all(dir);
}

}  // namespace

// Requests built to hurt the server rather than to use it.
void testHostileRequests() {
  CHECK(jsonDepth("") == 0 && jsonDepth("7") == 0 && jsonDepth("{}") == 1 && jsonDepth(R"({"a":[1,[2]],"b":{}})") == 3);
  // Brackets inside strings are text, including after an escaped quote.
  CHECK(jsonDepth(R"(["[[[[", "\"[[[", "\\", [1]])") == 2);

  Database db("");
  ServerOptions opt;
  opt.version = "test";
  Running server(db, opt);
  httplib::Client cli("127.0.0.1", server.port);
  auto send = [&](const std::string& path, const std::string& b) { return cli.Post(path, b, "application/json"); };
  auto r = send("/api/collections", R"({"name": "h", "dim": 16})");
  CHECK(r && r->status == 201);
  r = send("/api/collections/h/docs", R"({"docs": [{"id": 1, "text": "hello world", "meta": {"a": [[1]]}}]})");
  CHECK(r && r->status == 200);

  // A value nested a hundred thousand deep used to overflow the stack of the
  // thread that handled it, taking the whole server down with one request.
  const size_t n = 100000;
  const std::string deep = std::string(n, '[') + std::string(n, ']');
  r = send("/api/collections/h/search", R"({"text": "hello", "filter": {"a": {"eq": )" + deep + "}}}");
  CHECK(r && r->status == 400 && json::parse(r->body)["error"].get<std::string>().find("more than 64 deep") != std::string::npos);
  r = send("/api/collections/h/docs", R"({"docs": [{"id": 2, "text": "deep", "meta": {"a": )" + deep + "}}]}");
  CHECK(r && r->status == 400);
  r = send("/api/collections", deep);
  CHECK(r && r->status == 400);
  // The limit itself is generous, and the server is still answering.
  const std::string fine = std::string(60, '[') + std::string(60, ']');
  r = send("/api/collections/h/docs", R"({"docs": [{"id": 3, "text": "nested", "meta": {"a": )" + fine + "}}]}");
  CHECK(r && r->status == 200 && json::parse(r->body)["count"] == 2);
  r = send("/api/collections/h/search", R"({"text": "hello world", "k": 1})");
  CHECK(r && r->status == 200 && json::parse(r->body)["hits"][0]["id"] == "1");
}

// Real collections repeat themselves: the same boilerplate, the same product
// text. A thousand copies of one vector used to leave most of a graph
// unreachable, so documents could not be found by searching for themselves.
void testHnswDuplicates() {
  const size_t n = 4000, dim = 16;
  std::vector<float> arena = randomVectors(n, dim, 21, true);
  for (size_t i = 0; i < n; i += 4) std::copy_n(arena.data(), dim, arena.data() + i * dim);
  Hnsw g(dim, Metric::Cosine, 16, 200, &arena);
  for (uint32_t i = 0; i < n; ++i) g.insert(i);
  const Hnsw::Health h = g.check();
  CHECK(h.ok && h.reachable == n);
  size_t found = 0;
  for (uint32_t i = 1; i < n; i += 4) {
    const auto got = g.search(arena.data() + i * dim, 1, 64, nullptr);
    found += !got.empty() && got[0].second == i ? 1 : 0;
  }
  CHECK(found == 1000);
  // The figures describe the nodes that carry links, and count the copies apart.
  const Hnsw::Stats figures = g.stats();
  CHECK(figures.nodes == n && figures.copies == 999 && figures.degreeHist[0] == 0 && figures.avgDegree > 10);
  // The copies come back in the order an exact scan gives them, and one kept
  // by a filter is found even when the first of them is not.
  auto got = g.search(arena.data(), 100, 100, nullptr);
  CHECK(got.size() == 100);
  for (size_t i = 0; i < got.size(); ++i) CHECK(got[i].second == i * 4);
  std::vector<uint8_t> allow(n, 0);
  allow[2000] = allow[3996] = allow[7] = 1;
  got = g.search(arena.data(), 2, 10, &allow);
  CHECK(got.size() == 2 && got[0].second == 2000 && got[1].second == 3996);

  // Copies survive saving, and one added after loading joins the others.
  std::ostringstream os;
  g.save(os);
  Hnsw loaded(dim, Metric::Cosine, 16, 200, &arena);
  std::istringstream is(os.str());
  CHECK(loaded.load(is) && loaded.check().ok && loaded.check().reachable == n);
  arena.insert(arena.end(), arena.begin(), arena.begin() + dim);
  loaded.insert(uint32_t(n));
  got = loaded.search(arena.data(), 1001, 1001, nullptr);
  CHECK(got.size() == 1001 && got.back().second == n && loaded.check().reachable == n + 1);
  // A file from before copies were chained, which ends after the links, still loads.
  std::vector<float> plain = randomVectors(50, dim, 22, true);
  Hnsw small(dim, Metric::Cosine, 16, 200, &plain);
  for (uint32_t i = 0; i < 50; ++i) small.insert(i);
  std::ostringstream full;
  small.save(full);
  std::istringstream old(full.str().substr(0, full.str().size() - 50 * sizeof(uint32_t)));
  Hnsw from(dim, Metric::Cosine, 16, 200, &plain);
  CHECK(from.load(old) && from.check().reachable == 50);
}

void testExtremeVectors() {
  float big[] = {3e30f, 4e30f}, tiny[] = {3e-30f, 4e-30f}, denormal[] = {0, 1e-45f};
  for (float* v : {big, tiny}) {
    CHECK(normalize(v, 2));
    CHECK(std::fabs(v[0] - 0.6f) < 1e-6f && std::fabs(v[1] - 0.8f) < 1e-6f);
  }
  CHECK(normalize(denormal, 2) && denormal[1] == 1.0f);
  // Under dot product and distance, lengths whose squares overflow are refused:
  // they used to give scores that were not numbers.
  for (Metric m : {Metric::Dot, Metric::L2}) {
    Config cfg;
    cfg.name = "x"; cfg.dim = 2; cfg.metric = m; cfg.embedder = "none";
    Collection c(cfg, "");
    CHECK_THROWS(c.upsert(json::parse(R"([{"id": "a", "vector": [3e38, 3e38]}])")));
    c.upsert(json::parse(R"([{"id": "a", "vector": [5e18, 5e18]}, {"id": "b", "vector": [-5e18, -5e18]}])"));
    CHECK_THROWS(c.search(json::parse(R"({"vector": [3e38, -3e38]})")));
    const json hits = c.search(json::parse(R"({"vector": [5e18, 5e18]})"))["hits"];
    CHECK(hits.size() == 2 && hits[0]["id"] == "a");
    for (const json& h : hits) CHECK(std::isfinite(h["score"].get<double>()));
  }
}

void testLargeWholeNumbers() {
  Config cfg;
  cfg.name = "n"; cfg.dim = 32;
  Collection c(cfg, "");
  json docs = json::array();
  for (uint64_t i = 0; i < 260; ++i) docs.push_back(demo::product(i));
  c.upsert(docs);
  const json r = c.search(json::parse(R"({"text": "keyboard", "mode": "vector", "k": 18446744073709551615, "ef": 18446744073709551615})"));
  CHECK(r["k"] == 200 && r["hits"].size() == 200 && r["ef"] == 4000);
  CHECK(c.search(json::parse(R"({"text": "keyboard", "k": -9223372036854775808})"))["k"] == 1);
  CHECK(c.bench(json::parse(R"({"queries": 10, "k": 1, "efs": [18446744073709551615]})"))["runs"][0]["ef"] == 4000);
}

void testRankOrder() {
  Config cfg;
  cfg.name = "o"; cfg.dim = 2; cfg.metric = Metric::L2; cfg.embedder = "none";
  Collection c(cfg, "");
  // Distances of 9e-10, 4e-10 and 1e-10 all give a similarity of exactly 1.
  c.upsert(json::parse(R"([{"id": "far", "vector": [3e-5, 0]}, {"id": "mid", "vector": [2e-5, 0]}, {"id": "near", "vector": [1e-5, 0]}])"));
  for (bool exact : {false, true}) {
    const json r = c.search({{"vector", {0, 0}}, {"exact", exact}});
    CHECK(r["hits"][0]["score"] == r["hits"][2]["score"]);
    CHECK((ids(r) == std::vector<std::string>{"near", "mid", "far"}));
    CHECK(r["hits"][0]["vector"]["rank"] == 1 && r["hits"][2]["vector"]["rank"] == 3);
  }
}

void testUnknownFields() {
  Config cfg;
  cfg.name = "u"; cfg.dim = 64;
  Collection c(cfg, "");
  auto reason = [](const std::function<void()>& fn) -> std::string {
    try { fn(); } catch (const std::invalid_argument& e) { return e.what(); }
    return "";
  };
  CHECK(reason([&] { c.upsert(json::parse(R"([{"id": 1, "text": "hello", "metadata": {"a": 1}}])")); })
          .find("unknown field 'metadata' in docs[0] (it takes id, text, vector, meta)") == 0);
  c.upsert(json::parse(R"([{"id": 1, "text": "hello", "meta": {"a": 1}}])"));
  // Answering this without the filter would return documents it should keep out.
  CHECK(reason([&] { c.search(json::parse(R"({"text": "hello", "filters": {"a": 2}})")); }).find("unknown field 'filters'") == 0);
  CHECK(!reason([&] { c.bench(json::parse(R"({"ef": [8]})")); }).empty());
  const json r = c.search(json::parse(R"({"text": "hello", "vector": null, "k": null, "mode": null, "alpha": null, "ef": null, "filter": null, "exact": null, "explain": null})"));
  CHECK(r["hits"].size() == 1 && r["mode"] == "hybrid" && r["k"] == 10);
}

void testFilterNumbers() {
  auto matches = [](const char* filter, const char* meta) { return Filter::parse(json::parse(filter)).matches(json::parse(meta)); };
  // 2^53 and 2^53 + 1 are the same number as doubles.
  CHECK(matches(R"({"n": {"gt": 9007199254740992}})", R"({"n": 9007199254740993})"));
  CHECK(!matches(R"({"n": {"lte": 9007199254740992}})", R"({"n": 9007199254740993})"));
  CHECK(!matches(R"({"n": 9007199254740992})", R"({"n": 9007199254740993})"));
  // The largest unsigned number and -1 have the same bits.
  CHECK(!matches(R"({"n": -1})", R"({"n": 18446744073709551615})"));
  CHECK(!matches(R"({"n": {"in": [18446744073709551615]}})", R"({"n": [-1]})"));
  CHECK(matches(R"({"n": {"gt": -1}})", R"({"n": 18446744073709551615})"));
  CHECK(matches(R"({"n": {"lt": 0}})", R"({"n": -5})") && !matches(R"({"n": {"lt": -5}})", R"({"n": -5})"));
  // Whole numbers and fractions still compare by value.
  CHECK(matches(R"({"n": 2.0})", R"({"n": 2})") && matches(R"({"n": {"gte": 1.5, "lt": 2.5}})", R"({"n": 2})"));
}

void testFilterAbsence() {
  auto matches = [](const char* filter, const char* meta) { return Filter::parse(json::parse(filter)).matches(json::parse(meta)); };
  CHECK(matches(R"({"team": {"nin": ["ops", "sales"]}})", R"({"team": "legal"})"));
  CHECK(!matches(R"({"team": {"nin": ["ops", "sales"]}})", R"({"team": "ops"})"));
  CHECK(!matches(R"({"team": {"nin": ["ops"]}})", R"({"team": ["legal", "ops"]})"));   // one of the list is excluded
  CHECK(matches(R"({"team": {"nin": ["ops"]}})", "{}") && matches(R"({"team": {"nin": []}})", R"({"team": "ops"})"));
  CHECK(matches(R"({"team": {"exists": true}})", R"({"team": null})") && !matches(R"({"team": {"exists": true}})", "{}"));
  CHECK(matches(R"({"team": {"exists": false}})", "{}") && !matches(R"({"team": {"exists": false}})", R"({"team": "ops"})"));
  CHECK_THROWS(Filter::parse(json::parse(R"({"team": {"nin": "ops"}})")));
  CHECK_THROWS(Filter::parse(json::parse(R"({"team": {"exists": 1}})")));
}

void testFilterOr() {
  auto matches = [](const char* filter, const char* meta) { return Filter::parse(json::parse(filter)).matches(json::parse(meta)); };
  const char* cheapOrSale = R"({"stock": true, "$or": [{"price": {"lt": 50}}, {"tags": "sale", "price": {"lt": 100}}]})";
  CHECK(matches(cheapOrSale, R"({"stock": true, "price": 40})"));
  CHECK(matches(cheapOrSale, R"({"stock": true, "price": 90, "tags": ["sale"]})"));
  CHECK(!matches(cheapOrSale, R"({"stock": true, "price": 90})"));
  CHECK(!matches(cheapOrSale, R"({"stock": true, "price": 120, "tags": ["sale"]})"));
  CHECK(!matches(cheapOrSale, R"({"stock": false, "price": 40})"));   // the rest must still hold
  CHECK(matches(R"({"$or": [{"$or": [{"a": 1}, {"a": 2}]}, {"b": 1}]})", R"({"a": 2})"));
  CHECK(!Filter::parse(json::parse(R"({"$or": [{"a": 1}]})")).empty());
  for (const char* bad : {R"({"$or": {}})", R"({"$or": []})", R"({"$or": [{}]})", R"({"$or": [1]})", R"({"$or": [{"a": {"near": 1}}]})"})
    CHECK_THROWS(Filter::parse(json::parse(bad)));
}

void testTokenizeUnicode() {
  using Words = std::vector<std::string>;
  // Typographic punctuation separates words as its plain form does.
  CHECK((tokenize("a “quiet” keyboard—don’t… 5 µm") == Words{"a", "quiet", "keyboard", "don", "t", "5", "µm"}));
  CHECK((tokenize("one\u00a0two\u3000three") == Words{"one", "two", "three"}));
  // Capitals fold in Latin, Greek and Cyrillic, and full-width forms become plain.
  CHECK((tokenize("CAFÉ Šárka ŻÓŁĆ") == Words{"café", "šárka", "żółć"}));
  CHECK((tokenize("ΟΔΟΣ οδος Ёлка МОСКВА") == Words{"οδοσ", "οδοσ", "ёлка", "москва"}));
  CHECK((tokenize("ＵＳＢ－Ｃ４") == Words{"usb", "c4"}));
  CHECK(tokenize("co\u00adoperate") == Words{"cooperate"});   // a soft hyphen is not seen
  // Text without spaces becomes pairs, and a lone character stands for itself.
  CHECK((tokenize("東京都、駅 4K画質") == Words{"東京", "京都", "駅", "4k", "画質"}));
  // Bytes that are not UTF-8 neither stop it nor swallow what follows.
  CHECK((tokenize("abc\xff\xfe def \xe6\x9d") == Words{"abc\xff\xfe", "def", "\xe6\x9d"}));
  // Long words are cut between characters, not inside one.
  std::string accents;
  for (int i = 0; i < 80; ++i) accents += "é";
  for (const std::string& w : tokenize("x" + accents)) CHECK(json(w).dump().size() == w.size() + 2);
  CHECK(tokenize(std::string(130, 'a')).size() == 3);

  Config cfg;
  cfg.name = "u"; cfg.dim = 64;
  Collection c(cfg, "");
  c.upsert(json::parse(R"([{"id": "1", "text": "a “quiet” keyboard"}, {"id": "2", "text": "静かなキーボードです"}, {"id": "3", "text": "CAFÉ"}])"));
  auto found = [&](const char* q) { return ids(c.search({{"text", q}, {"mode", "keyword"}})); };
  CHECK(found("quiet") == Words{"1"} && found("キーボード") == Words{"2"} && found("café") == Words{"3"});
}

void testRepeatedFilter() {
  Config cfg;
  cfg.name = "f"; cfg.dim = 32;
  Collection c(cfg, "");
  auto doc = [](int id, const char* team) { return json{{"id", id}, {"text", "note"}, {"meta", {{"team", team}}}}; };
  auto matched = [&](const char* team) { return c.search({{"text", "note"}, {"filter", {{"team", team}}}})["matched"].get<int>(); };
  c.upsert({doc(1, "ops"), doc(2, "ops"), doc(3, "legal")});
  CHECK(matched("ops") == 2 && matched("ops") == 2 && matched("legal") == 1);
  c.upsert(json::array({doc(4, "ops")}));
  CHECK(matched("ops") == 3);
  c.upsert(json::array({doc(1, "legal")}));
  CHECK(matched("ops") == 2 && matched("legal") == 2);
  c.remove("2");
  CHECK(matched("ops") == 1);
  c.compact();
  CHECK(matched("ops") == 1 && matched("legal") == 2);
  // More filters than are remembered, used from several threads at once.
  std::vector<std::thread> threads;
  std::atomic<int> wrong{0};
  for (int t = 0; t < 4; ++t) threads.emplace_back([&, t] {
    for (int i = 0; i < 200; ++i) {
      const json r = c.search({{"text", "note"}, {"filter", {{"team", {{"nin", {"legal", std::to_string((i + t) % 40)}}}}}}});
      if (r["matched"] != 1) ++wrong;
    }
  });
  for (auto& t : threads) t.join();
  CHECK(wrong == 0);
}

void testCrc32() {
  CHECK(crc32("123456789", 9) == 0xCBF43926u);   // the published check value
  std::string data;
  for (int i = 0; i < 100; ++i) data.push_back(char(i * 37 + 11));
  // Bit by bit, straight from the definition.
  auto plain = [](const char* p, size_t n) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) {
      c ^= static_cast<unsigned char>(p[i]);
      for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
    }
    return c ^ 0xFFFFFFFFu;
  };
  for (size_t from = 0; from < 9; ++from)
    for (size_t n = 0; from + n <= data.size(); ++n) CHECK(crc32(data.data() + from, n) == plain(data.data() + from, n));
  // In pieces of any size, as files are read.
  for (size_t cut = 0; cut <= data.size(); ++cut)
    CHECK(crc32(data.data() + cut, data.size() - cut, crc32(data.data(), cut)) == crc32(data.data(), data.size()));
}

void testOversizedMeta() {
  const std::string dir = tempDir("meta");
  Config cfg;
  cfg.name = "m"; cfg.dim = 32;
  {
    Collection c(cfg, dir);
    // 20 MB in a request, but over 64 MB once each number is written in full.
    // It used to be accepted, and the next start dropped it and what followed.
    json numbers = json::array();
    for (int i = 0; i < 4000000; ++i) numbers.push_back(1e15);
    CHECK_THROWS(c.upsert(json::array({{{"id", "big"}, {"text", "big"}, {"meta", {{"n", std::move(numbers)}}}}})));
    c.upsert(json::array({{{"id", "ok"}, {"text", "fine"}, {"meta", {{"note", std::string(1000000, 'x')}}}}}));
    CHECK(c.count() == 1);
  }
  { Collection c(cfg, dir); CHECK(c.tornBytes() == 0 && c.count() == 1); }
  Wal w;
  w.open(dir + "/other.log", [](std::string_view, uint64_t) {});
  CHECK_THROWS(w.append(std::string(size_t(Wal::kMaxRecord) + 1, 'x')));
  CHECK(w.size() == 0);
  w.close();
  fs::remove_all(dir);
}

void testCaughtUpGraphIsSaved() {
  const std::string dir = tempDir("catchup");
  Config cfg;
  cfg.name = "c"; cfg.dim = 32;
  {
    Collection c(cfg, dir);
    c.upsert(json::array({demo::product(0)}));
    c.snapshot();
    c.upsert(json::array({demo::product(1), demo::product(2)}));   // then the server is killed
  }
  const auto stale = fs::file_size(dir + "/graph.snap");
  { Collection c(cfg, dir); CHECK(c.loadedFromSnapshot() && c.count() == 3); c.flush(); }
  CHECK(fs::file_size(dir + "/graph.snap") > stale);
  // Nothing to add this time, so nothing is written.
  const auto saved = fs::last_write_time(dir + "/graph.snap");
  { Collection c(cfg, dir); c.flush(); }
  CHECK(fs::last_write_time(dir + "/graph.snap") == saved);
  fs::remove_all(dir);
}

void testSearchDuringWrites() {
  const std::string dir = tempDir("busy");
  Config cfg;
  cfg.name = "b"; cfg.dim = 64;
  Database db(dir);
  auto held = db.create(cfg);
  Collection& c = *held;
  json first = json::array(), second = json::array();
  for (uint64_t i = 0; i < 1000; ++i) first.push_back(demo::product(i));
  for (uint64_t i = 500; i < 3500; ++i) second.push_back(demo::product(i));
  c.upsert(first);
  std::atomic<bool> writing{true};
  size_t during = 0, wrong = 0;
  std::thread searcher([&] {
    while (writing) {
      const json r = c.search({{"text", "standing desk"}, {"k", 20}, {"filter", {{"category", "office furniture"}}}});
      const size_t total = r["total"].get<size_t>();
      if (total > 1000 && total < 3500) ++during;   // part of the batch was in
      for (const json& h : r["hits"]) if (h["meta"]["category"] != "office furniture") ++wrong;
      if (r["hits"].size() != 20 || total < 1000 || total > 3500) ++wrong;
      if (c.stats()["count"].get<size_t>() < total) ++wrong;
    }
  });
  c.upsert(second);
  writing = false;
  searcher.join();
  CHECK(during > 0 && wrong == 0);
  CHECK(c.count() == 3500 && c.verify()["status"] == "ok");
  fs::remove_all(dir);
}

void testSearchDuringCompaction() {
  const std::string dir = tempDir("compacting");
  Config cfg;
  cfg.name = "k"; cfg.dim = 64;
  Database db(dir);
  auto held = db.create(cfg);
  Collection& c = *held;
  json docs = json::array();
  for (uint64_t i = 0; i < 3000; ++i) docs.push_back(demo::product(i));
  c.upsert(docs);
  for (uint64_t i = 0; i < 3000; i += 3) c.remove(demo::product(i)["id"]);
  const json query = {{"text", "ergonomic office chair"}, {"k", 20}, {"exact", true}};
  const json before = c.search(query);
  std::atomic<bool> busy{true};
  std::atomic<size_t> during{0}, wrong{0};
  std::thread searcher([&] {
    while (busy) { ++during; if (c.search(query)["hits"] != before["hits"]) ++wrong; }
  });
  while (during == 0) std::this_thread::yield();
  const size_t first = during;
  CHECK(c.compact() == 1000);
  busy = false;
  searcher.join();
  CHECK(during > first + 5 && wrong == 0);   // compaction takes a few hundred searches' time
  CHECK(c.stats()["deleted"] == 0 && c.count() == 2000 && c.verify()["status"] == "ok");
  fs::remove_all(dir);
}

void testDirectoryLock() {
  const std::string dir = tempDir("lock");
  {
    Database first(dir);
    std::string reason;
    try { Database second(dir); } catch (const std::exception& e) { reason = e.what(); }
    CHECK(reason.find("another quarry server is using this data directory") == 0);
    Database elsewhere(dir + "/nested"), a(""), b("");
  }
  Database again(dir);   // let go when the first one closed
  CHECK(again.list().empty() && again.skipped().empty());
  fs::remove_all(dir);
}

void testDropWhileBusy() {
  const std::string dir = tempDir("drop");
  const Config cfg = Database::parseConfig({{"name", "d"}, {"dim", 32}});
  {
    Database db(dir);
    auto old = db.create(cfg);
    old->upsert(sampleDocs());
    CHECK(db.drop("d") && !fs::exists(dir + "/d"));
    // Someone who held the old one can read it, but not write into the folder
    // of a new collection with its name.
    auto fresh = db.create(cfg);
    fresh->upsert(json::array({demo::product(1)}));
    CHECK(old->count() == 5);
    CHECK_THROWS(old->upsert(sampleDocs()));
    CHECK_THROWS(old->remove("a"));
    CHECK_THROWS(old->compact());
    CHECK_THROWS(old->snapshot());
    old->flush();
    CHECK(!fs::exists(dir + "/d/graph.snap") && fresh->verify()["status"] == "ok");

    // Created, filled and dropped from several threads at once.
    std::vector<std::thread> threads;
    std::atomic<int> unexpected{0};
    for (int t = 0; t < 4; ++t) threads.emplace_back([&] {
      const Config busy = Database::parseConfig({{"name", "busy"}, {"dim", 16}});
      for (int i = 0; i < 25; ++i) {
        try { db.create(busy)->upsert(sampleDocs()); } catch (const Conflict&) {} catch (const NotFound&) {} catch (...) { ++unexpected; }
        try { db.drop("busy"); } catch (...) { ++unexpected; }
      }
    });
    for (auto& t : threads) t.join();
    CHECK(unexpected == 0 && !db.find("busy") && !fs::exists(dir + "/busy"));
  }
  // A deletion cut short by a crash is finished at the next start.
  fs::create_directories(dir + "/.quarry/dropped-x");
  { std::ofstream f(dir + "/.quarry/dropped-x/docs.log"); f << "left over"; }
  Database db(dir);
  CHECK(!fs::exists(dir + "/.quarry/dropped-x") && db.list().size() == 1 && db.get("d")->count() == 1);
  fs::remove_all(dir);
}

void testUnreadableCollection() {
  const std::string dir = tempDir("unreadable");
  {
    Database db(dir);
    for (const char* name : {"good", "bad"}) db.create(Database::parseConfig({{"name", name}, {"dim", 32}}))->upsert(sampleDocs());
  }
  fs::remove(dir + "/bad/docs.log");
  fs::create_directory(dir + "/bad/docs.log");   // cannot be opened as a file, whoever runs the test
  Database db(dir);
  CHECK(db.list().size() == 1 && db.get("good")->count() == 5);
  CHECK(db.skipped().size() == 1 && db.skipped()[0].first == "bad" && db.skipped()[0].second.find("cannot read log") == 0);
  CHECK_THROWS(db.create(Database::parseConfig({{"name", "bad"}})));
  fs::remove_all(dir);
}

void testAtomicFiles() {
  const std::string dir = tempDir("atomic"), path = dir + "/f.json";
  fs::create_directories(dir);
  auto text = [&] { std::ifstream f(path); std::ostringstream s; s << f.rdbuf(); return s.str(); };
  writeFileAtomically(path, "one");
  CHECK(text() == "one");
  {
    FileSizeLimit limit(1000);
    CHECK_THROWS(writeFileAtomically(path, std::string(5000, 'x')));   // as on a full disk
  }
  CHECK(text() == "one" && !fs::exists(path + ".tmp"));
  // Left by a crash with open permissions: the new file does not inherit them.
  { std::ofstream f(path + ".tmp"); f << "half"; }
  fs::permissions(path + ".tmp", fs::perms::all);
  writeFileAtomically(path, "secret", true);
  CHECK(text() == "secret" && !fs::exists(path + ".tmp"));
  CHECK(fs::status(path).permissions() == (fs::perms::owner_read | fs::perms::owner_write));
  CHECK_THROWS(writeFileAtomically(dir + "/missing/f.json", "x"));
  CHECK(parentOf("a") == "." && parentOf("/a") == "/" && parentOf("/a/b") == "/a");
  fs::remove_all(dir);
}

void testUnchangedDocuments() {
  const std::string dir = tempDir("again");
  Config cfg;
  cfg.name = "a"; cfg.dim = 32;
  Collection c(cfg, dir);
  json docs = json::array();
  for (uint64_t i = 0; i < 100; ++i) docs.push_back(demo::product(i));
  size_t unchanged = 7;
  CHECK(c.upsert(docs, &unchanged) == 100 && unchanged == 0);
  const auto size = fs::file_size(dir + "/docs.log");
  CHECK(c.upsert(docs, &unchanged) == 100 && unchanged == 100);
  CHECK(fs::file_size(dir + "/docs.log") == size && c.stats()["deleted"] == 0);
  // A change to any part counts, down to 1 becoming 1.0.
  docs[3]["text"] = "something else";
  docs[4]["meta"]["year"] = docs[4]["meta"]["year"].get<double>();
  docs[5]["vector"] = json::array();
  for (int j = 0; j < 32; ++j) docs[5]["vector"].push_back(j);
  CHECK(c.upsert(docs, &unchanged) == 100 && unchanged == 97);
  CHECK((*c.get("sku-000004"))["text"] == "something else" && c.stats()["deleted"] == 3);
  // Within one batch the last copy wins, even if it is what was stored before.
  json other = demo::product(9), stored = demo::product(9);
  other["text"] = "for a moment";
  c.upsert({other, stored});
  CHECK((*c.get("sku-000010"))["text"] == stored["text"]);
  CHECK(c.count() == 100);
  fs::remove_all(dir);
}

void testUnusualIds() {
  Database db("");
  ServerOptions opt;
  Running server(db, opt);
  httplib::Client cli("127.0.0.1", server.port);
  db.create(Database::parseConfig({{"name", "ids"}, {"dim", 16}}));
  const std::vector<std::string> strange = {"line\nbreak\r\n", "a+b", "c/d e", "50%", "naïve", "?q=1#x", "..", "\"quoted\""};
  json docs = json::array();
  for (const auto& id : strange) docs.push_back({{"id", id}, {"text", "hello"}});
  CHECK(cli.Post("/api/collections/ids/docs", json{{"docs", docs}}.dump(), "application/json")->status == 200);
  auto escaped = [](const std::string& id) {
    std::string out;
    for (unsigned char c : id) { char hex[4]; std::snprintf(hex, sizeof hex, "%%%02X", c); out += hex; }
    return out;
  };
  for (const auto& id : strange) {
    const std::string path = "/api/collections/ids/docs/" + escaped(id);
    auto r = cli.Get(path);
    CHECK(r && r->status == 200 && json::parse(r->body)["id"] == id);
    r = cli.Delete(path);
    CHECK(r && r->status == 200);
  }
  CHECK(db.get("ids")->count() == 0);
  // Bytes that are not UTF-8 get a proper answer too.
  auto r = cli.Get("/api/collections/ids/docs/%FF%FE");
  CHECK(r && r->status == 404 && json::parse(r->body)["error"].get<std::string>().find("no document with id") == 0);
}

void testJsonErrors() {
  Database db("");
  ServerOptions opt;
  Running server(db, opt);
  httplib::Client cli("127.0.0.1", server.port);
  db.create(Database::parseConfig({{"name", "j"}, {"dim", 16}}));
  auto error = [&](const std::string& body) {
    auto r = cli.Post("/api/collections/j/search", body, "application/json");
    return r && r->status == 400 ? json::parse(r->body)["error"].get<std::string>() : std::string("no answer");
  };
  std::string e = error("{\n  \"text\": \"desk\",\n  \"k\": 5,\n}");
  CHECK(e.find("not valid JSON: line 4, column 1:") != std::string::npos && e.find("json.exception") == std::string::npos);
  CHECK(error("{\"text\": \"desk\"").find("unexpected end of input") != std::string::npos);
  CHECK(error("{\"text\": \"\xff\"}").find("line 1, column") != std::string::npos);
  CHECK(error("[\"" + std::string(100000, 'x')).size() < 400);
}

void testCrossSite() {
  Database db("");
  ServerOptions opt;
  Running server(db, opt);
  httplib::Client cli("127.0.0.1", server.port);
  const std::string self = "127.0.0.1:" + std::to_string(server.port);
  int n = 0;
  auto create = [&](const httplib::Headers& headers) {
    // Labelled as plain text, which a browser sends without asking first.
    auto r = cli.Post("/api/collections", headers, json{{"name", "c" + std::to_string(n++)}, {"dim", 16}}.dump(), "text/plain");
    return r ? r->status : 0;
  };
  CHECK(create({}) == 201);                                   // not a browser
  CHECK(create({{"Origin", "http://" + self}}) == 201);       // the console
  CHECK(create({{"Origin", "http://evil.example"}}) == 403);
  CHECK(create({{"Origin", "null"}}) == 403);                 // a sandboxed frame
  CHECK(create({{"Origin", "http://127.0.0.1:1"}}) == 403);   // another program on this machine
  // Behind a proxy that rewrites the Host header.
  CHECK(create({{"Origin", "https://search.example"}, {"X-Forwarded-Host", "search.example"}}) == 201);
  CHECK(create({{"Origin", "https://search.example"}, {"Sec-Fetch-Site", "same-origin"}}) == 201);
  CHECK(db.list().size() == 4);
  auto r = cli.Get("/api/collections", httplib::Headers{{"Origin", "http://evil.example"}});
  CHECK(r && r->status == 200);   // a browser does not let the page read this
}

void testBearerScheme() {
  Database db("");
  ServerOptions opt;
  opt.key = "s3cret";
  Running server(db, opt);
  httplib::Client cli("127.0.0.1", server.port);
  auto status = [&](const std::string& value) {
    auto r = cli.Get("/api/collections", httplib::Headers{{"Authorization", value}});
    if (r && r->status == 401) CHECK(r->get_header_value("WWW-Authenticate") == "Bearer");
    return r ? r->status : 0;
  };
  for (const char* good : {"Bearer s3cret", "bearer s3cret", "BEARER  s3cret"}) CHECK(status(good) == 200);
  for (const char* bad : {"", "Bearer", "Bearer S3CRET", "Basic s3cret", "s3cret", "Bearer s3cret2"}) CHECK(status(bad) == 401);
}

void testPageHeaders() {
  Database db("");
  ServerOptions opt;
  Running server(db, opt);
  httplib::Client cli("127.0.0.1", server.port);
  auto r = cli.Get("/");
  CHECK(r && r->status == 200 && r->get_header_value("X-Frame-Options") == "DENY");
  const std::string policy = r->get_header_value("Content-Security-Policy");
  CHECK(policy.find("frame-ancestors 'none'") != std::string::npos && policy.find("script-src 'self' 'sha256-") != std::string::npos);
  // The policy names the page's one inline script; a second would be blocked.
  size_t inlineScripts = 0;
  for (size_t at = 0; (at = r->body.find("<script>", at)) != std::string::npos; ++at) ++inlineScripts;
  CHECK(inlineScripts == 1);
  r = cli.Get("/api/collections");
  CHECK(r && r->get_header_value("Cache-Control") == "no-store");
}

void testListDocuments() {
  Database db("");
  ServerOptions opt;
  Running server(db, opt);
  httplib::Client cli("127.0.0.1", server.port);
  auto c = db.create(Database::parseConfig({{"name", "all"}, {"dim", 32}}));
  const std::string base = "/api/collections/all/docs";
  auto page = [&](const std::string& query) { auto r = cli.Get(base + query); return r && r->status == 200 ? json::parse(r->body) : json(); };
  CHECK(page("")["docs"].empty() && page("")["next"].is_null());
  json docs = json::array();
  for (uint64_t i = 0; i < 250; ++i) docs.push_back(demo::product(i));
  c->upsert(docs);
  std::vector<std::string> seen;
  std::string after;
  for (int pages = 0; pages < 10; ++pages) {
    const json p = page("?limit=100&after=" + after);
    CHECK(p["total"] == 250);
    for (const json& d : p["docs"]) seen.push_back(d["id"]);
    // Writing meanwhile does not make the walk skip or repeat documents.
    json changed = demo::product(30);
    changed["text"] = "changed on page " + std::to_string(pages);
    c->upsert(json::array({changed}));
    if (p["next"].is_null()) break;
    after = p["next"];
  }
  CHECK(seen.size() == 250 && std::is_sorted(seen.begin(), seen.end()) && std::set<std::string>(seen.begin(), seen.end()).size() == 250);
  CHECK(page("?limit=250")["next"].is_null() && page("?limit=249")["next"] == "sku-000249");
  CHECK(page("?after=sku-000250")["docs"].empty());

  // What it lists with vectors can be sent to another collection as it is.
  const json full = page("?limit=1000&vector=true");
  CHECK(full["docs"].size() == 250 && full["docs"][0]["vector"].size() == 32);
  auto copy = db.create(Database::parseConfig({{"name", "copy"}, {"dim", 32}, {"embedder", "none"}}));
  copy->upsert(full["docs"]);
  const json query = {{"vector", full["docs"][7]["vector"]}, {"k", 5}};
  CHECK(ids(copy->search(query)) == ids(c->search(query)));
  auto r = cli.Get(base + "/sku-000001?vector=true");
  CHECK(r && json::parse(r->body)["vector"] == full["docs"][0]["vector"]);
  CHECK(!page("?limit=1")["docs"][0].contains("vector"));
  for (const char* bad : {"?limit=ten", "?limit=-1", "?vector=yes"}) CHECK(cli.Get(base + bad)->status == 400);
}

void testDeleteMany() {
  const std::string dir = tempDir("many");
  {
    Database db(dir);
    ServerOptions opt;
    Running server(db, opt);
    httplib::Client cli("127.0.0.1", server.port);
    auto c = db.create(Database::parseConfig({{"name", "m"}, {"dim", 32}}));
    json docs = json::array();
    for (uint64_t i = 0; i < 200; ++i) docs.push_back(demo::product(i));
    docs.push_back({{"id", 7}, {"text", "a whole number for an id"}});
    c->upsert(docs);
    auto remove = [&](const json& b) {
      auto r = cli.Post("/api/collections/m/docs/delete", b.dump(), "application/json");
      return r && r->status == 200 ? json::parse(r->body)["deleted"].get<int>() : -(r ? r->status : 1);
    };
    // Ids that are not there, or are given twice, are not counted.
    CHECK(remove({{"ids", {"sku-000001", "sku-000001", "nope", 7}}}) == 2 && c->count() == 199 && !c->get("7"));
    CHECK(remove({{"filter", {{"category", "laptops"}}}}) == 20 && c->count() == 179);
    CHECK(remove({{"filter", {{"category", "laptops"}}}}) == 0);
    CHECK(c->search({{"text", "laptop"}, {"filter", {{"category", "laptops"}}}})["matched"] == 0);
    // Nothing that could be read as "all of them" is accepted.
    for (const json& bad : {json::object(), json{{"filter", json::object()}}, json{{"ids", "a"}}, json{{"ids", {1.5}}},
                            json{{"ids", {"a"}}, {"filter", {{"a", 1}}}}, json{{"id", "a"}}, json::array()})
      CHECK(remove(bad) == -400);
    CHECK(c->count() == 179 && c->verify()["status"] == "ok");
  }
  Database db(dir);
  CHECK(db.get("m")->count() == 179 && !db.get("m")->get("sku-000002"));
  fs::remove_all(dir);
}

void testSearchPages() {
  Config cfg;
  cfg.name = "p"; cfg.dim = 64;
  Collection c(cfg, "");
  json docs = json::array();
  for (uint64_t i = 0; i < 3000; ++i) docs.push_back(demo::product(i));
  c.upsert(docs);
  for (const char* mode : {"hybrid", "vector", "keyword"}) {
    json query = {{"text", "quiet mechanical keyboard with wireless"}, {"mode", mode}, {"k", 200}, {"offset", 0}};
    const std::vector<std::string> whole = ids(c.search(query));
    CHECK(whole.size() == 200);
    std::vector<std::string> pages;
    query["k"] = 40;
    for (int offset = 0; offset < 200; offset += 40) {
      query["offset"] = offset;
      const json r = c.search(query);
      CHECK(r["offset"] == offset);
      for (const auto& id : ids(r)) pages.push_back(id);
    }
    CHECK(pages == whole);
  }
  CHECK(c.search({{"text", "robot vacuum"}, {"filter", {{"price", {{"lt", 20}}}}}, {"offset", 900}})["hits"].empty());   // past the end
  CHECK(!c.search({{"text", "robot vacuum"}}).contains("offset"));
  for (int bad : {-1, 991}) CHECK_THROWS(c.search({{"text", "robot vacuum"}, {"offset", bad}}));
}

void testSearchLike() {
  Config cfg;
  cfg.name = "l"; cfg.dim = 64; cfg.embedder = "none";
  Collection c(cfg, "");
  const std::vector<float> vs = randomVectors(500, 64, 31, true);
  json docs = json::array();
  for (int i = 0; i < 500; ++i)
    docs.push_back({{"id", i}, {"text", i % 2 ? "odd one" : "even one"}, {"vector", std::vector<float>(vs.begin() + i * 64, vs.begin() + (i + 1) * 64)}, {"meta", {{"half", i < 250}}}});
  c.upsert(docs);
  for (bool exact : {false, true}) {
    // The same as searching with its vector, without the document itself.
    const json r = c.search({{"like", 42}, {"k", 5}, {"ef", 200}, {"exact", exact}});
    const auto withItself = ids(c.search({{"vector", docs[42]["vector"]}, {"k", 6}, {"ef", 200}, {"exact", exact}}));
    CHECK(r["mode"] == "vector" && withItself[0] == "42");
    CHECK(ids(r) == std::vector<std::string>(withItself.begin() + 1, withItself.end()));
    CHECK(r["hits"][0]["vector"]["rank"] == 1);
  }
  // With a filter it does not have to pass itself, and with text both lists leave it out.
  json r = c.search({{"like", "42"}, {"filter", {{"half", false}}}, {"k", 5}});
  CHECK(r["hits"].size() == 5 && r["matched"] == 250);
  r = c.search({{"like", 42}, {"text", "even"}, {"k", 200}});
  const auto found = ids(r);
  CHECK(r["mode"] == "hybrid" && found.size() == 200 && std::count(found.begin(), found.end(), "42") == 0);
  bool missing = false;
  try { c.search({{"like", "nope"}}); } catch (const NotFound&) { missing = true; }
  CHECK(missing);
  CHECK_THROWS(c.search({{"like", 1}, {"vector", docs[1]["vector"]}}));
  CHECK_THROWS(c.search({{"like", 1.5}}));
}

void testMapFollowsReplacements() {
  Config cfg;
  cfg.name = "m"; cfg.dim = 2; cfg.metric = Metric::L2; cfg.embedder = "none";
  Collection c(cfg, "");
  auto fill = [&](bool alongX) {
    json docs = json::array();
    for (int i = 0; i < 100; ++i) docs.push_back({{"id", i}, {"vector", alongX ? json{i, 0.01 * (i % 7)} : json{0.01 * (i % 7), i}}});
    c.upsert(docs);
  };
  // However the documents lie, they are spread along the first axis of the map.
  auto width = [&] {
    double lo = 1e9, hi = -1e9;
    const json m = c.map(100);
    for (const json& p : m["points"]) { lo = std::min(lo, p["x"].get<double>()); hi = std::max(hi, p["x"].get<double>()); }
    return hi - lo;
  };
  fill(true);
  CHECK(width() > 95);
  fill(false);
  CHECK(width() > 95);
}

void testLongLists() {
  Config cfg;
  cfg.name = "l"; cfg.dim = 16;
  Collection c(cfg, "");
  json tags = json::array();
  for (int i = 0; i < 60000; ++i) tags.push_back("tag-" + std::to_string(i));
  c.upsert(json::array({{{"id", "a"}, {"text", "one"}, {"meta", {{"tags", tags}}}}}));
  const auto t0 = std::chrono::steady_clock::now();
  CHECK(c.facets()["tags"]["more"] == true);
  // Comparing each value with all before it took close to a minute.
  CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(5));
}

void testUnreadableLog() {
  const std::string dir = tempDir("noread"), path = dir + "/a.log";
  fs::create_directories(dir);
  auto ignore = [](std::string_view, uint64_t) {};
  { Wal w; w.open(path, ignore); w.append("precious"); w.sync(); }
  if (::geteuid() != 0) {   // the superuser can read everything
    fs::permissions(path, fs::perms::owner_write);
    const Wal::Scan s = Wal::scan(path, ignore);
    CHECK(s.exists && s.error == EACCES);
    Wal w;
    CHECK_THROWS(w.open(path, ignore));   // it used to start again from an empty log
    fs::permissions(path, fs::perms::owner_read | fs::perms::owner_write);
  }
  Wal w;
  std::string seen;
  CHECK(w.open(path, [&](std::string_view p, uint64_t) { seen = p; }) == 0 && seen == "precious");
  CHECK(!Wal::scan(dir + "/none.log", ignore).exists && Wal::scan(dir + "/none.log", ignore).error == 0);
  CHECK(Wal::scan(dir, ignore).error != 0);   // a folder
  fs::remove_all(dir);
}

void testSettingsMismatch() {
  const std::string dir = tempDir("mismatch"), config = dir + "/m/config.json";
  const json settings = {{"name", "m"}, {"dim", 32}};
  {
    Database db(dir);
    db.create(Database::parseConfig(settings))->upsert(sampleDocs());
  }
  const std::string original = slurp(config);
  for (const int dim : {16, 64}) {
    writeFileAtomically(config, json{{"name", "m"}, {"dim", dim}}.dump());
    Database db(dir);
    CHECK(db.list().empty() && db.skipped().size() == 1 && db.skipped()[0].second.find("do not fit the settings") != std::string::npos);
  }
  writeFileAtomically(config, original);
  Database db(dir);
  CHECK(db.get("m")->count() == 5 && db.get("m")->verify()["status"] == "ok");
  fs::remove_all(dir);
}

void testSearchDuringBench() {
  Config cfg;
  cfg.name = "b"; cfg.dim = 64;
  Collection c(cfg, "");
  json docs = json::array();
  for (uint64_t i = 0; i < 3000; ++i) docs.push_back(demo::product(i));
  c.upsert(docs);
  std::atomic<bool> measuring{true};
  std::atomic<size_t> during{0};
  std::thread bench([&] { c.bench({{"queries", 1000}, {"efs", {256, 256, 256}}}); measuring = false; });
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  std::thread writer([&] { c.upsert(json::array({demo::product(3000)})); });
  while (measuring) { c.search({{"text", "standing desk"}}); ++during; }
  bench.join();
  writer.join();
  CHECK(during > 20);   // it was one or two: the waiting write shut searches out
  CHECK(c.count() == 3001);
}

void testListLargeMetadata() {
  Config cfg;
  cfg.name = "p"; cfg.dim = 16;
  Collection c(cfg, "");
  const std::string note(1000000, 'n');
  json docs = json::array();
  for (int i = 0; i < 30; ++i) docs.push_back({{"id", "d" + std::to_string(100 + i)}, {"text", "short"}, {"meta", {{"note", note}}}});
  c.upsert(docs);
  size_t seen = 0, pages = 0;
  for (json after = ""; !after.is_null(); ++pages) {
    const json page = c.list(after.get<std::string>(), 1000, false);
    CHECK(page["docs"].size() <= 18);   // about 16 MB, where all 30 used to come at once
    seen += page["docs"].size();
    after = page["next"];
  }
  CHECK(seen == 30 && pages == 2);
}

void testFilterLongList() {
  // The same values, alone and among enough others to be looked up by hash.
  const json wanted = json::array({"red", 7, true, json::array({"a", "b"}), nullptr});
  json longer = wanted;
  for (int i = 0; i < 50; ++i) longer.push_back("other-" + std::to_string(i));
  const Filter few = Filter::parse({{"f", {{"in", wanted}}}}), many = Filter::parse({{"f", {{"in", longer}}}});
  const Filter none = Filter::parse({{"f", {{"nin", longer}}}});
  size_t passed = 0;
  for (const json& value : {json("red"), json("blue"), json(7), json(7.0), json(8), json("7"), json(true), json(false), json(nullptr),
                            json::array({"a", "b"}), json::array({"blue", "red"}), json::array({"blue", 7}), json::array({"blue"}), json::object()}) {
    const json meta = {{"f", value}};
    CHECK(few.matches(meta) == many.matches(meta) && many.matches(meta) != none.matches(meta));
    passed += many.matches(meta) ? 1 : 0;
  }
  CHECK(passed == 8);
  CHECK(many.matches({{"f", "other-31"}}) && !many.matches({{"g", "red"}}) && none.matches({{"g", "red"}}));
}

void testKeyRace() {
  for (int round = 0; round < 50; ++round) {
    KeyStore keys("");
    CHECK_THROWS(keys.create("reader", Role::Read, false));
    const std::string a = keys.create("a", Role::Write, false).first.id, b = keys.create("b", Role::Write, false).first.id;
    keys.create("reader", Role::Read, false);
    std::atomic<int> ready{0}, refused{0};
    auto revoke = [&](const std::string& id) {
      ++ready;
      while (ready < 2) {}
      try { keys.revoke(id, false); } catch (const Conflict&) { ++refused; }
    };
    std::thread one(revoke, a), two(revoke, b);
    one.join(); two.join();
    CHECK(refused == 1 && keys.count(Role::Write) == 1 && keys.size() == 2);
  }
}

void testAdminUnknownFields() {
  const std::string dir = tempDir("adminfields");
  {
    Database db(dir);
    Admin admin(dir);
    ServerOptions opt;
    opt.admin = &admin;
    Running server(db, opt);
    httplib::Client cli("127.0.0.1", server.port);
    db.create(Database::parseConfig({{"name", "shop"}, {"dim", 16}}));
    auto refused = [&](const std::string& path, const json& b, const std::string& field) {
      auto r = cli.Post(path, b.dump(), "application/json");
      return r && r->status == 400 && json::parse(r->body)["error"].get<std::string>().find("unknown field '" + field + "'") == 0;
    };
    CHECK(refused("/api/admin/snapshots", {{"collection", "shop"}, {"nmae", "before"}}, "nmae"));
    CHECK(refused("/api/admin/snapshots/x/restore", {{"as", "y"}, {"overwrite", true}}, "overwrite"));
    CHECK(refused("/api/admin/keys", {{"name", "ops"}, {"role", "write"}, {"expires", "soon"}}, "expires"));
    CHECK(refused("/api/admin/settings", {{"slow_query_ms", 5}, {"audit", false}}, "audit"));
    CHECK(admin.snapshots.list().empty() && admin.keys.size() == 0 && admin.slow.thresholdMs() == 20.0);
  }
  fs::remove_all(dir);
}

void testUnknownParameters() {
  Database db("");
  ServerOptions opt;
  Running server(db, opt);
  httplib::Client cli("127.0.0.1", server.port);
  db.create(Database::parseConfig({{"name", "j"}, {"dim", 16}}))->upsert(sampleDocs());
  auto status = [&](const std::string& path) { auto r = cli.Get(path); return r ? r->status : 0; };
  const std::string c = "/api/collections/j";
  for (const std::string& good : {c + "/docs?limit=2&after=a&vector=true", c + "/docs/a?vector=true", c + "/map?n=50", std::string("/api/admin/slow?limit=5"), std::string("/api/admin/audit?limit=5")})
    CHECK(status(good) == 200);
  for (const std::string& bad : {c + "/docs?afer=a", c + "/docs/a?vectors=true", c + "/map?limit=50", std::string("/api/admin/slow?n=5"), std::string("/api/admin/audit?page=2")})
    CHECK(status(bad) == 400);
  auto r = cli.Get(c + "/docs?afer=a");
  CHECK(r && json::parse(r->body)["error"] == "unknown parameter 'afer' in the address (it takes limit, after, vector)");
}

void testImpossibleNames() {
  Database db("");
  ServerOptions opt;
  Running server(db, opt);
  httplib::Client cli("127.0.0.1", server.port);
  for (const std::string& path : {std::string("/api/collections/Articles"), std::string("/api/collections/my%20notes/docs/a"), std::string("/api/collections/" + std::string(60, 'a') + "/facets")}) {
    auto r = cli.Get(path);
    CHECK(r && r->status == 404 && json::parse(r->body)["error"].get<std::string>().find("no collection named '") == 0);
  }
  auto r = cli.Post("/api/collections/Articles/search", R"({"text": "x"})", "application/json");
  CHECK(r && r->status == 404 && json::parse(r->body)["error"] == "no collection named 'Articles'");
  CHECK(cli.Get("/api/nothing")->status == 404 && json::parse(cli.Get("/api/nothing")->body)["error"] == "no such endpoint");
}

void testWrongMethod() {
  Database db("");
  ServerOptions opt;
  Running server(db, opt);
  httplib::Client cli("127.0.0.1", server.port);
  db.create(Database::parseConfig({{"name", "j"}, {"dim", 16}}))->upsert(sampleDocs());
  auto check = [&](const httplib::Result& r, const std::string& allow) {
    CHECK(r && r->status == 405 && r->get_header_value("Allow") == allow);
    CHECK(r && json::parse(r->body)["error"].get<std::string>().find("only " + allow) != std::string::npos);
  };
  check(cli.Get("/api/collections/j/search"), "POST");
  check(cli.Get("/api/collections/j/compact"), "POST");
  check(cli.Put("/api/collections/j/docs", "{}", "application/json"), "POST, GET");
  check(cli.Put("/api/collections/j/docs/a/b", "{}", "application/json"), "GET, PATCH, DELETE");
  check(cli.Patch("/api/collections/j", "{}", "application/json"), "GET, DELETE");
  check(cli.Delete("/api/admin/status"), "GET");
  CHECK(cli.Get("/api/collections/j/serach")->status == 404 && cli.Get("/api/collections/")->status == 404);
  CHECK(cli.Get("/api/collections/j/docs/none")->status == 404);   // the path is right, the document is not there
}

void testConsoleCaching() {
  Database db("");
  ServerOptions opt;
  Running server(db, opt);
  httplib::Client cli("127.0.0.1", server.port);
  std::vector<std::string> tags;
  for (const char* path : {"/", "/app.js", "/style.css"}) {
    auto r = cli.Get(path);
    CHECK(r && r->status == 200 && r->has_header("ETag"));
    const std::string tag = r->get_header_value("ETag");
    tags.push_back(tag);
    r = cli.Get(path, httplib::Headers{{"If-None-Match", "W/" + tag}});
    CHECK(r && r->status == 304 && r->body.empty() && r->get_header_value("ETag") == tag);
    r = cli.Get(path, httplib::Headers{{"If-None-Match", "\"older\""}});
    CHECK(r && r->status == 200 && !r->body.empty());
  }
  CHECK(tags[0] != tags[1] && tags[1] != tags[2]);
}

void testDemoResumes() {
  Config cfg;
  cfg.name = "catalogue"; cfg.dim = 32;
  Collection c(cfg, "");
  CHECK(demo::resumeAt(c, 50) == 0);
  json docs = json::array();
  for (uint64_t i = 0; i < 30; ++i) docs.push_back(demo::product(i));
  c.upsert(docs);
  CHECK(demo::resumeAt(c, 50) == 30);
  CHECK(demo::resumeAt(c, 30) == 30 && demo::resumeAt(c, 20) == 20);   // nothing to do
  c.remove(demo::product(4)["id"]);
  CHECK(demo::resumeAt(c, 50) == 50);   // somebody deleted one
}

void testClip() {
  CHECK(clip("short", 10) == "short" && clip("exactly", 7) == "exactly" && clip("longer text", 6) == "longer...");
  const std::string word = "caf\xc3\xa9s";   // the accented letter is bytes 3 and 4
  CHECK(clip(word, 3) == "caf..." && clip(word, 4) == "caf..." && clip(word, 5) == "caf\xc3\xa9...");
  CHECK(clip("\xf0\x9f\x94\x8d", 3) == "..." && clip("\xbf\xbf\xbf", 2) == "...");
}

void testSnapshotDeletion() {
  const std::string dir = tempDir("snapdel"), snaps = dir + "/.quarry/snapshots";
  {
    Database db(dir);
    Admin admin(dir);
    auto c = db.create(Database::parseConfig({{"name", "shop"}, {"dim", 16}}));
    c->upsert(sampleDocs());
    admin.snapshots.create(*c, "one");
    admin.snapshots.create(*c, "two");
    CHECK(admin.snapshots.remove("one") && !admin.snapshots.remove("one"));
    CHECK(!fs::exists(snaps + "/one") && !fs::exists(snaps + "/.partial-deleted-one"));
    CHECK(admin.snapshots.list().size() == 1 && admin.snapshots.create(*c, "one")["name"] == "one");
  }
  // As a crash in the middle would leave it.
  fs::rename(snaps + "/two", snaps + "/.partial-deleted-two");
  fs::remove(snaps + "/.partial-deleted-two/docs.log");
  Admin admin(dir);
  CHECK(admin.snapshots.list().size() == 1 && !fs::exists(snaps + "/.partial-deleted-two"));
  fs::remove_all(dir);
}

void testRebinding() {
  Database db("");
  ServerOptions opt;
  opt.localOnly = true;
  auto status = [](int port, const std::string& host, const httplib::Headers& more = {}) {
    httplib::Client cli("127.0.0.1", port);
    httplib::Headers headers = more;
    headers.emplace("Host", host);
    auto r = cli.Get("/api/collections", headers);
    return r ? r->status : 0;
  };
  {
    Running server(db, opt);
    for (const char* host : {"127.0.0.1:7700", "localhost:7700", "LocalHost", "[::1]:7700", "192.168.1.20", "workstation", "app.localhost:80", "host.docker.internal:7700", "mac.local", "localhost."})
      CHECK(status(server.port, host) == 200);
    for (const char* host : {"evil.example", "evil.example:7700", "127.0.0.1.evil.com", "localhost.evil.com:80", "evil.com."})
      CHECK(status(server.port, host) == 403);
  }
  {
    opt.key = "s3cret";   // with a key, the name does not matter: the page does not have it
    Running server(db, opt);
    CHECK(status(server.port, "search.example.com", {{"Authorization", "Bearer s3cret"}}) == 200);
  }
  opt.key.clear();
  opt.localOnly = false;
  Running server(db, opt);
  CHECK(status(server.port, "search.example.com") == 200);
}

void testBenchRequest() {
  Config cfg;
  cfg.name = "b"; cfg.dim = 16;
  Collection c(cfg, "");
  json docs = json::array();
  for (uint64_t i = 0; i < 50; ++i) docs.push_back(demo::product(i));
  c.upsert(docs);
  CHECK(c.bench(json::object())["runs"].size() == 6);
  CHECK(c.bench({{"queries", nullptr}, {"k", nullptr}, {"efs", nullptr}})["runs"].size() == 6);
  CHECK(c.bench({{"queries", 10}, {"efs", {20, 40}}})["runs"][1]["ef"] == 40);
  CHECK_THROWS(c.bench(json::array()));
  CHECK_THROWS(c.bench(json(nullptr)));
  CHECK_THROWS(c.bench({{"efs", json::array()}}));
  CHECK_THROWS(c.bench({{"efs", {1.5}}}));
  CHECK_THROWS(c.bench({{"k", 50}}));   // needs more documents than neighbours
}

void testVerifyContents() {
  const std::string dir = tempDir("contents");
  Config cfg;
  cfg.name = "v"; cfg.dim = 32;
  {
    Collection c(cfg, dir + "/v");
    writeFileAtomically(dir + "/v/config.json", cfg.toJson().dump());
    json docs = sampleDocs();
    docs.push_back({{"id", "odd"}, {"text", "caf\xc3\xa9 \n"}, {"meta", {{"n", 1e15}, {"x", 0.1}, {"u", 18446744073709551615ULL}, {"list", {1, 2.0, nullptr}}}}});
    c.upsert(docs);
    CHECK(c.verify()["status"] == "ok");
    // The same document in every way but one word, in a record that is itself sound.
    fs::create_directories(dir + "/other");
    Collection other(cfg, dir + "/other");
    docs[2]["text"] = "mechanical keyboard with black switches";
    other.upsert(docs);
    fs::copy_file(dir + "/other/docs.log", dir + "/v/docs.log", fs::copy_options::overwrite_existing);
    const json v = c.verify();
    CHECK(v["status"] == "fail");
    bool named = false;
    for (const json& check : v["checks"]) named = named || check["detail"] == "document 'c' in memory is not the one in the log";
    CHECK(named);
  }
  { Collection c(cfg, dir + "/v"); CHECK(c.verify()["status"] == "ok"); }   // reread from disk, numbers and all
  fs::remove_all(dir);
}

void testTwinRing() {
  const std::vector<float> arena = {1, 0, 1, 0, 0, 1};   // the second is a copy of the first
  Hnsw g(2, Metric::Cosine, 4, 20, &arena);
  for (uint32_t i = 0; i < 3; ++i) g.insert(i);
  std::ostringstream os;
  g.save(os);
  const std::string good = os.str();
  { std::istringstream is(good); Hnsw h(2, Metric::Cosine, 4, 20, &arena); CHECK(h.load(is) && h.check().ok && h.stats().copies == 1); }
  std::string ring = good;
  const uint32_t first = 0;   // the chain table comes last, one entry a node
  std::memcpy(ring.data() + ring.size() - 2 * sizeof(uint32_t), &first, sizeof first);
  std::istringstream is(ring);
  Hnsw h(2, Metric::Cosine, 4, 20, &arena);
  CHECK(!h.load(is) && h.size() == 0);
}

void testCheckpoint() {
  const std::string dir = tempDir("checkpoint");
  Config cfg;
  cfg.name = "c"; cfg.dim = 16;
  auto products = [](uint64_t from, uint64_t to) { json docs = json::array(); for (; from < to; ++from) docs.push_back(demo::product(from)); return docs; };
  {
    Collection c(cfg, dir + "/c");
    c.upsert(products(0, 999));
    CHECK(!c.checkpoint());
    c.upsert(products(999, 1100));
    CHECK(c.checkpoint() && fs::exists(dir + "/c/graph.snap"));
    CHECK(!c.checkpoint());
    c.upsert(products(1100, 1200));
    CHECK(!c.checkpoint());
    // As a crash leaves it: the log goes on past what the graph covers.
    fs::create_directories(dir + "/crashed");
    for (const char* f : {"docs.log", "graph.snap"}) fs::copy_file(dir + "/c/" + std::string(f), dir + "/crashed/" + f);
  }
  Collection c(cfg, dir + "/crashed");
  CHECK(c.loadedFromSnapshot() && c.count() == 1200 && c.stats()["graph_nodes"] == 1200 && !c.checkpoint());
  // With no graph to start from, the one it had to build is saved soon.
  fs::create_directories(dir + "/bare");
  fs::copy_file(dir + "/crashed/docs.log", dir + "/bare/docs.log");
  Collection bare(cfg, dir + "/bare");
  CHECK(!bare.loadedFromSnapshot() && bare.checkpoint() && !bare.checkpoint());
  Collection memory(cfg, "");
  memory.upsert(products(0, 1100));
  CHECK(!memory.checkpoint());
  fs::remove_all(dir);
}

void testUnsavedGraph() {
  const std::string dir = tempDir("unsaved");
  {
    Database db(dir);
    db.create(Database::parseConfig({{"name", "a"}, {"dim", 16}}))->upsert(sampleDocs());
    db.create(Database::parseConfig({{"name", "b"}, {"dim", 16}}));
    {
      FileSizeLimit limit(100);
      CHECK((db.flushAll() == std::vector<std::string>{"a"}));
    }
    CHECK(!fs::exists(dir + "/a/graph.snap") && !fs::exists(dir + "/a/graph.snap.tmp"));
    CHECK(db.flushAll().empty() && fs::exists(dir + "/a/graph.snap"));
  }
  fs::remove_all(dir);
}

void testPrivateDirectory() {
  const std::string dir = tempDir("private");
  { Database db(dir + "/new/data"); }
  CHECK(fs::status(dir + "/new/data").permissions() == fs::perms::owner_all);
  const fs::perms shared = fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec;
  fs::create_directories(dir + "/old");
  fs::permissions(dir + "/old", shared);
  { Database db(dir + "/old"); }
  CHECK(fs::status(dir + "/old").permissions() == shared);
  fs::remove_all(dir);
}

void testPatchMeta() {
  const std::string dir = tempDir("patch");
  {
    Database db(dir);
    ServerOptions opt;
    Running server(db, opt);
    httplib::Client cli("127.0.0.1", server.port);
    auto c = db.create(Database::parseConfig({{"name", "p"}, {"dim", 3}, {"embedder", "none"}}));
    c->upsert(json::array({{{"id", "a/1"}, {"vector", {1, 2, 2}}, {"text", "oak desk"}, {"meta", {{"price", 120}, {"sale", true}, {"size", {{"w", 80}, {"d", 60}}}}}}}));
    const json vector = (*c->get("a/1", true))["vector"];
    auto patch = [&](const std::string& id, const std::string& b) { return cli.Patch("/api/collections/p/docs/" + id, b, "application/json"); };
    auto r = patch("a/1", R"({"meta": {"price": 99, "sale": null, "size": {"d": 70}, "tags": ["new"]}})");
    const json want = {{"price", 99}, {"size", {{"w", 80}, {"d", 70}}}, {"tags", {"new"}}};
    CHECK(r && r->status == 200 && json::parse(r->body)["meta"] == want && json::parse(r->body)["text"] == "oak desk");
    CHECK((*c->get("a/1", true))["vector"] == vector && c->count() == 1);
    CHECK(c->search({{"text", "oak"}, {"mode", "keyword"}, {"filter", {{"price", {{"lt", 100}}}}}})["hits"].size() == 1);
    const json before = c->stats();
    CHECK(patch("a/1", R"({"meta": {"price": 99, "absent": null}})")->status == 200 && c->stats()["log_bytes"] == before["log_bytes"]);   // nothing to change
    CHECK(patch("none", R"({"meta": {}})")->status == 404);
    for (const char* bad : {"{}", R"({"meta": 5})", R"({"meta": null})", R"({"meta": {}, "text": "x"})", "[]"}) CHECK(patch("a/1", bad)->status == 400);
    CHECK(patch("a/1", json{{"meta", {{"note", std::string(1100000, 'n')}}}}.dump())->status == 400);
    // Changes made at once to different fields all last.
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) threads.emplace_back([&c, t] { for (int i = 0; i < 25; ++i) c->patchMeta("a/1", {{"f" + std::to_string(t), i}}); });
    for (auto& t : threads) t.join();
    for (int t = 0; t < 4; ++t) CHECK((*c->get("a/1"))["meta"]["f" + std::to_string(t)] == 24);
    CHECK(c->verify()["status"] == "ok");
  }
  Database db(dir);
  CHECK((*db.get("p")->get("a/1"))["meta"]["f3"] == 24 && (*db.get("p")->get("a/1"))["meta"]["price"] == 99);
  fs::remove_all(dir);
}

void testSearchFields() {
  Config cfg;
  cfg.name = "f"; cfg.dim = 16;
  Collection c(cfg, "");
  c.upsert(sampleDocs());
  auto hit = [&](const json& fields) { return c.search({{"text", "bamboo desk"}, {"k", 1}, {"fields", fields}})["hits"][0]; };
  for (const json& usual : {json(nullptr), json::array({"text", "meta"})}) CHECK(hit(usual).contains("text") && hit(usual).contains("meta") && !hit(usual).contains("values"));
  const json bare = hit(json::array());
  CHECK(bare["id"] == "d" && !bare.contains("text") && !bare.contains("meta") && bare["vector"]["rank"] == 1 && bare["keyword"]["rank"] == 1);
  CHECK(!hit({"meta"}).contains("text") && hit({"meta"})["meta"]["price"] == 450);
  CHECK(hit({"vector"})["values"] == (*c.get("d", true))["vector"]);
  CHECK_THROWS(hit("text"));
  CHECK_THROWS(hit({"texts"}));
  CHECK_THROWS(hit({1}));
}

void testCharacterLimits() {
  auto times = [](size_t n, const std::string& s) { std::string out; while (n--) out += s; return out; };
  CHECK(characters("") == 0 && characters("abc") == 3 && characters("\xC3\xA9\xE6\xA1\x8C\xF0\x9F\x9A\x80") == 3);
  Config cfg;
  cfg.name = "c"; cfg.dim = 16;
  Collection c(cfg, "");
  const std::string desk = "\xE6\xA1\x8C";
  c.upsert(json::array({{{"id", times(256, desk)}, {"text", "desk"}}}));
  CHECK(c.get(times(256, desk)).has_value());
  CHECK_THROWS(c.upsert(json::array({{{"id", times(257, desk)}, {"text", "desk"}}})));
  CHECK_THROWS(c.upsert(json::array({{{"id", times(257, "a")}, {"text", "desk"}}})));
}

// Every true distance lies between the bounds that its code gives.
void testQuantiseBounds() {
  std::mt19937_64 rng(11);
  std::normal_distribution<float> nd;
  size_t outside = 0;
  for (const size_t dim : {2, 3, 16, 31, 128, 1000}) {
    for (const float size : {1.0f, 1e-30f, 1e-40f, 1e5f, 1e16f}) {
      for (int round = 0; round < 40; ++round) {
        std::vector<float> q(dim), v(dim);
        // Sometimes the query is right beside the vector, sometimes far from it.
        for (size_t j = 0; j < dim; ++j) { v[j] = nd(rng) * size; q[j] = round % 2 ? v[j] * 1.001f : nd(rng) * size * float(round + 1); }
        if (round == 0) std::fill(v.begin(), v.end(), 0.0f);
        for (const Metric m : {Metric::Cosine, Metric::Dot, Metric::L2}) {
          if (m == Metric::Cosine && (!normalize(q.data(), dim) || !normalize(v.data(), dim))) continue;
          std::vector<int8_t> code(dim), other(dim);
          const Code c{code.data(), quantise(v.data(), code.data(), dim)};
          const Bounds b = boundsOf(m, distance(m, q.data(), c, dim), std::sqrt(dot(q.data(), q.data(), dim)), c, dim);
          const float d = distance(m, q.data(), v.data(), dim);
          outside += d >= b.least && d <= b.most ? 0 : 1;
          if (m != Metric::Cosine) continue;
          const Code p{other.data(), quantise(q.data(), other.data(), dim)};
          outside += std::fabs(distance(m, p, c, dim) - d) <= 0.02f * std::sqrt(float(dim)) / 2 ? 0 : 1;
        }
      }
    }
  }
  CHECK(outside == 0);
  // The longest vectors a collection takes.
  std::vector<float> big(4, 4.5e18f), back(4, -4.5e18f);
  std::vector<int8_t> a(4), z(4);
  const Code ca{a.data(), quantise(big.data(), a.data(), 4)}, cz{z.data(), quantise(back.data(), z.data(), 4)};
  CHECK(std::isfinite(distance(Metric::L2, ca, cz, 4)));
  const Bounds far = boundsOf(Metric::L2, distance(Metric::L2, big.data(), cz, 4), 9e18f, cz, 4);
  CHECK(far.least <= far.most && far.least >= 0);
}

// Whether verification passes everything but the settings file, which only a
// database writes.
bool sound(const Collection& c) {
  const json r = c.verify();
  return std::all_of(r["checks"].begin(), r["checks"].end(), [](const json& x) { return x["status"] == "ok" || x["name"] == "Settings file"; });
}

// A quantised collection beside one with the same documents that is not.
void testQuantisedSearch() {
  const std::string dir = tempDir("quantised");
  const size_t n = 2500, dim = 48;
  for (const char* metric : {"cosine", "dot", "l2"}) {
    const std::string where = dir + "/" + metric;
    Config plainCfg = Database::parseConfig({{"name", "plain"}, {"dim", dim}, {"metric", metric}, {"embedder", "none"}});
    Config codedCfg = plainCfg;
    codedCfg.quantisation = "int8";
    Collection plain(plainCfg, where + "-plain");
    auto coded = std::make_unique<Collection>(codedCfg, where + "-coded");
    const std::vector<float> data = randomVectors(n, dim, 21, false), queries = randomVectors(30, dim, 22, false);
    auto slice = [](const std::vector<float>& from, size_t i) { return std::vector<float>(from.begin() + long(i * dim), from.begin() + long((i + 1) * dim)); };
    json docs = json::array();
    for (size_t i = 0; i < n; ++i)   // every 50th is a copy of the one before, and some share a code but not a vector
      docs.push_back({{"id", i}, {"vector", slice(data, i % 50 == 1 ? i - 1 : i)}, {"text", i % 3 ? "lamp" : "oak desk"}, {"meta", {{"n", i % 7}}}});
    for (size_t i = 2; i < n; i += 50) { docs[i]["vector"] = docs[i - 2]["vector"]; docs[i]["vector"][0] = docs[i]["vector"][0].get<float>() * 1.000001f; }
    auto same = [&] {
      bool all = true;
      for (size_t i = 0; i < 30; ++i) {
        const json q = slice(queries, i);
        // An exact scan, filtered or not, gives the same hits and scores to the
        // last digit; so does the graph when it looks widely enough.
        for (json ask : {json{{"exact", true}, {"k", 20}}, json{{"filter", {{"n", 3}}}, {"k", 7}}, json{{"ef", 2500}, {"k", 10}, {"explain", true}},
                         json{{"ef", 2500}, {"k", 5}, {"filter", {{"n", {{"ne", 3}}}}}, {"text", "desk"}, {"explain", true}}, json{{"like", i * 5}, {"exact", true}, {"fields", {"vector"}}}}) {
          if (!ask.contains("like")) ask["vector"] = q;
          const json a = answer(plain.search(ask)), b = answer(coded->search(ask));
          if (a == b) continue;
          all = false;
          std::printf("    %s differs for %s\n", metric, ask.dump().substr(0, 80).c_str());
        }
      }
      return all;
    };
    for (Collection* c : {&plain, coded.get()}) c->upsert(docs);
    CHECK(same());
    CHECK(coded->get("7", true) == plain.get("7", true) && coded->list("", 50, true) == plain.list("", 50, true));
    const json s = coded->stats(), p = plain.stats();
    CHECK(s["quantisation"] == "int8" && p["quantisation"] == "none" && s["full_vector_bytes"] == p["vector_bytes"]);
    CHECK(s["vector_bytes"] == n * (dim + 12) && p["vector_bytes"] == n * dim * 4);   // the code, its scale and where the vector is on disk
    CHECK(sound(*coded));

    // Sent again nothing is written; changed by the last digit it is, though the code may be the same.
    size_t unchanged = 0;
    CHECK(coded->upsert(docs, &unchanged) == n && unchanged == n && coded->stats()["log_bytes"] == s["log_bytes"]);
    json nudged = docs[9];
    nudged["vector"][0] = std::nextafter(nudged["vector"][0].get<float>(), 100.0f);
    nudged["vector"][1] = nudged["vector"][1].get<float>() * 1.00001f;
    for (Collection* c : {&plain, coded.get()}) {
      c->upsert(json::array({nudged}), &unchanged);
      CHECK(unchanged == 0);
      c->patchMeta("12", {{"n", 3}});
      for (size_t i = 0; i < n; i += 5) c->remove(std::to_string(i + 1));
    }
    CHECK(same());
    CHECK(coded->compact() == plain.compact() && same() && sound(*coded));
    for (Collection* c : {&plain, coded.get()}) c->upsert(json::array({docs[1], docs[6]}));   // written after the new log took over
    CHECK(same() && coded->snapshot());
    for (const bool withGraph : {true, false}) {
      coded.reset();
      if (!withGraph) fs::remove(where + "-coded/graph.snap");
      coded = std::make_unique<Collection>(codedCfg, where + "-coded");
      CHECK(coded->loadedFromSnapshot() == withGraph && same() && sound(*coded));
    }
    CHECK(coded->map(100)["points"].size() == 100 && coded->search({{"vector", slice(queries, 0)}})["hits"][0].contains("xy"));
  }
  fs::remove_all(dir);
}

void testQuantisedFiles() {
  const std::string root = tempDir("quantised-files");
  {
    Database db(root);
    Admin admin(root);
    ServerOptions opt;
    opt.admin = &admin;
    Running server(db, opt);
    httplib::Client cli("127.0.0.1", server.port);
    auto post = [&](const std::string& path, const json& b) { return cli.Post(path, b.dump(), "application/json"); };
    CHECK(post("/api/collections", {{"name", "q"}, {"quantisation", "int4"}})->status == 400);
    CHECK(post("/api/collections", {{"name", "q"}, {"quantisation", true}})->status == 400);
    CHECK(post("/api/collections", {{"name", "plain"}, {"dim", 64}, {"quantisation", "none"}})->status == 201);
    CHECK(slurp(root + "/plain/config.json").find("quantisation") == std::string::npos);   // as older versions wrote it
    auto r = post("/api/collections", {{"name", "q"}, {"dim", 64}, {"quantisation", "int8"}});
    CHECK(r && r->status == 201 && json::parse(r->body)["quantisation"] == "int8");
    auto c = db.get("q");
    json docs = json::array();
    for (uint64_t i = 0; i < 1200; ++i) docs.push_back(demo::product(i));
    c->upsert(docs);
    db.get("plain")->upsert(docs);
    for (uint64_t i = 0; i < 1200; i += 9) c->remove(demo::product(i)["id"]);

    // The benchmark gives accuracy beside that of the same graph with full vectors.
    r = post("/api/collections/q/bench", {{"queries", 100}, {"efs", {16, 200}}});
    const json bench = json::parse(r->body);
    CHECK(r->status == 200 && bench["quantisation"] == "int8" && bench["vector_bytes"].get<double>() * 3 < bench["full_vector_bytes"].get<double>());
    for (const json& run : bench["runs"]) CHECK(run["recall_unquantised"].get<double>() > 0.9 && std::fabs(run["recall"].get<double>() - run["recall_unquantised"].get<double>()) < 0.05);
    CHECK(bench["runs"][1]["recall"] > 0.99);
    CHECK(!json::parse(post("/api/collections/plain/bench", {{"queries", 10}, {"efs", {16}}})->body)["runs"][0].contains("recall_unquantised"));

    // A snapshot is restored quantised, and answers the same.
    const json ask = {{"text", "wireless headphones"}, {"k", 10}, {"explain", true}};
    CHECK(post("/api/admin/snapshots", {{"collection", "q"}, {"name", "s"}})->status == 201);
    CHECK(post("/api/admin/snapshots/s/restore", {{"as", "again"}})->status == 201);
    CHECK(db.get("again")->config().quantised() && answer(db.get("again")->search(ask)) == answer(c->search(ask)));

    // A full vector that changed on disk is found, and one that is gone is an
    // error that says so rather than a wrong answer.
    const std::string log = root + "/q/docs.log";
    const auto size = fs::file_size(log);
    c->upsert(json::array({{{"id", "last"}, {"text", "zebra crossing"}}}));
    const auto grown = fs::file_size(log);
    flipByte(log, grown - 2);
    json v = c->verify();
    CHECK(checkStatus(v, "Vectors") == "fail" && checkStatus(v, "Log file") == "fail" && checkStatus(v, "Graph") == "ok");
    flipByte(log, grown - 2);
    CHECK(c->verify()["status"] == "ok");
    fs::resize_file(log, size);
    v = c->verify();
    CHECK(checkStatus(v, "Vectors") == "fail" && checkStatus(v, "Log file") == "fail");
    r = post("/api/collections/q/search", {{"text", "zebra crossing"}});
    CHECK(r && r->status == 500 && r->body.find("cannot read a vector back from docs.log") != std::string::npos);
  }
  // Without a data directory there is nowhere for the full vectors to be.
  Database memory("");
  bool said = false;
  try { memory.create(Database::parseConfig({{"name", "q"}, {"quantisation", "int8"}})); }
  catch (const std::invalid_argument& e) { said = std::string(e.what()).find("needs a server with a data directory") != std::string::npos; }
  CHECK(said && memory.list().empty());
  fs::remove_all(root);
}

// Searches read full vectors from the log while it is replaced by another.
void testQuantisedDuringCompaction() {
  const std::string dir = tempDir("quantised-busy");
  Config cfg;
  cfg.name = "q"; cfg.dim = 32; cfg.quantisation = "int8";
  {
    Collection c(cfg, dir);
    json docs = json::array();
    for (uint64_t i = 0; i < 1500; ++i) docs.push_back(demo::product(i));
    c.upsert(docs);
    std::atomic<bool> stop{false};
    std::atomic<size_t> wrong{0}, done{0};
    std::vector<std::thread> readers;
    for (uint64_t t = 0; t < 3; ++t) readers.emplace_back([&, t] {
      for (uint64_t i = t; !stop; i = (i + 7) % 500) {
        // These documents stay, so each is always the one nearest to itself.
        const json d = demo::product(i * 3);
        try {
          const json got = c.search({{"vector", (*c.get(d["id"], true))["vector"]}, {"exact", true}, {"k", 1}});
          if (!(got["hits"][0]["score"].get<double>() > 0.99999)) ++wrong;
        } catch (const std::exception&) { ++wrong; }
        ++done;
      }
    });
    for (uint64_t round = 1; round < 3; ++round) {
      for (uint64_t i = round; i < 1500; i += 3) c.remove(demo::product(i)["id"]);
      CHECK(c.compact() > 0);
      c.upsert(docs);
    }
    while (done < 30) std::this_thread::yield();
    stop = true;
    for (auto& t : readers) t.join();
    CHECK(wrong == 0 && sound(c));
  }
  fs::remove_all(dir);
}

// A stand-in for an embedding model, on this machine. It knows which words
// mean the same thing, and can be told to misbehave.
struct StandInModel {
  static constexpr size_t kDim = 8;
  httplib::Server svr;
  std::thread thread;
  int port = 0;
  std::mutex mu;
  std::vector<size_t> batches;       // texts in each call that was answered
  std::vector<std::string> keys;     // the Authorization header of every call
  std::string model;                 // the name asked for last
  std::function<bool(size_t call, httplib::Response&)> misbehave;   // true when it has answered itself
  size_t calls = 0;

  static std::vector<float> meaning(const std::string& text) {
    static const std::unordered_map<std::string, size_t> topics = {
      {"laptop", 0}, {"notebook", 0}, {"sofa", 1}, {"couch", 1}, {"espresso", 2}, {"coffee", 2}, {"automobile", 3}, {"car", 3}};
    std::vector<float> v(kDim, 0.0f);
    v[kDim - 1] = 0.2f;
    for (const std::string& w : tokenize(text)) {
      const auto at = topics.find(w);
      if (at != topics.end()) v[at->second] += 1.0f;
      else v[4 + w.size() % 3] += 0.1f;
    }
    return v;
  }

  StandInModel() {
    svr.Post("/v1/embeddings", [this](const httplib::Request& req, httplib::Response& res) {
      std::lock_guard lk(mu);
      keys.push_back(req.get_header_value("Authorization"));
      if (misbehave && misbehave(calls++, res)) return;
      const json b = json::parse(req.body);
      model = b["model"];
      batches.push_back(b["input"].size());
      // Last text first, as "index" allows.
      json data = json::array();
      for (size_t i = b["input"].size(); i-- > 0;) data.push_back({{"index", i}, {"embedding", meaning(b["input"][i])}});
      res.set_content(json{{"data", data}}.dump(), "application/json");
    });
    port = svr.bind_to_any_port("127.0.0.1");
    thread = std::thread([this] { svr.listen_after_bind(); });
    svr.wait_until_ready();
  }
  ~StandInModel() { svr.stop(); thread.join(); }

  std::string url() const { return "http://127.0.0.1:" + std::to_string(port) + "/v1/embeddings"; }
  json settings(const std::string& name) const {
    return {{"name", name}, {"dim", kDim}, {"embedder", "http"}, {"endpoint", url()}, {"model", "stand-in"}};
  }
  std::vector<size_t> takeBatches() { std::lock_guard lk(mu); return std::exchange(batches, {}); }
  std::vector<std::string> takeKeys() { std::lock_guard lk(mu); return std::exchange(keys, {}); }
  std::string lastModel() { std::lock_guard lk(mu); return model; }
  size_t called() { std::lock_guard lk(mu); return calls; }
  void act(std::function<bool(size_t, httplib::Response&)> how) { std::lock_guard lk(mu); calls = 0; misbehave = std::move(how); }
};

// A client that sends nothing but text finds documents by what they mean.
void testSemanticSearch() {
  StandInModel model;
  const std::string dir = tempDir("semantic");
  const json docs = json::array({{{"id", "laptop"}, {"text", "Slim laptop with a bright screen"}}, {{"id", "couch"}, {"text", "Velvet couch for small rooms"}},
                                 {{"id", "espresso"}, {"text", "Espresso machine in steel"}}, {{"id", "automobile"}, {"text", "Used automobile, low mileage"}}});
  const std::vector<std::pair<std::string, std::string>> asked = {{"notebook", "laptop"}, {"comfortable sofa", "couch"}, {"coffee", "espresso"}, {"second-hand car", "automobile"}};
  for (const char* quantisation : {"none", "int8"}) {
    Database db(dir);
    ServerOptions opt;
    Running server(db, opt);
    httplib::Client cli("127.0.0.1", server.port);
    auto post = [&](const std::string& path, const json& b) { return cli.Post(path, b.dump(), "application/json"); };
    json settings = model.settings(std::string("s-") + quantisation);
    settings["quantisation"] = quantisation;
    const std::string at = "/api/collections/" + settings["name"].get<std::string>();
    auto r = post("/api/collections", settings);
    CHECK(r && r->status == 201 && json::parse(r->body)["model"] == "stand-in" && json::parse(r->body)["endpoint"] == model.url());
    r = post(at + "/docs", {{"docs", docs}});
    CHECK(r && r->status == 200 && model.lastModel() == "stand-in");
    for (const auto& [query, want] : asked) {
      // No document holds a word of the query, so keywords find nothing.
      CHECK(json::parse(post(at + "/search", {{"text", query}, {"mode", "keyword"}})->body)["hits"].empty());
      for (const char* mode : {"vector", "hybrid", "auto"}) {
        r = post(at + "/search", {{"text", query}, {"mode", mode}});
        const json got = json::parse(r->body);
        CHECK(r->status == 200 && got["hits"].size() == 4 && got["hits"][0]["id"] == want && got["embed_us"].is_number());
      }
    }
  }
  // After a restart the vectors come from the log and only the query is sent.
  model.takeBatches();
  Database db(dir);
  CHECK(db.skipped().empty() && db.get("s-none")->search({{"text", "notebook"}})["hits"][0]["id"] == "laptop");
  CHECK((model.takeBatches() == std::vector<size_t>{1}) && db.get("s-none")->verify()["status"] == "ok");
  fs::remove_all(dir);
}

void testEmbeddingBatches() {
  StandInModel model;
  json settings = model.settings("b");
  settings["embed_batch"] = 32;
  Database db("");
  auto c = db.create(Database::parseConfig(settings));
  json docs = json::array();
  for (int i = 0; i < 150; ++i) docs.push_back({{"id", i}, {"text", "coffee number " + std::to_string(i % 100)}});   // the last 50 repeat the first
  size_t unchanged = 0;
  c->upsert(docs);
  CHECK((model.takeBatches() == std::vector<size_t>{32, 32, 32, 4}) && c->count() == 150);
  // Every document got the vector of its own text.
  bool right = true;
  for (int i = 0; i < 150; ++i) {
    std::vector<float> want = StandInModel::meaning(docs[size_t(i)]["text"]);
    normalize(want.data(), want.size());
    right = right && (*c->get(std::to_string(i), true))["vector"].get<std::vector<float>>() == want;
  }
  CHECK(right);
  // Sent again, or asked as a query, a text the model has seen is not sent to it.
  c->upsert(docs, &unchanged);
  CHECK(unchanged == 150);
  for (int i = 0; i < 3; ++i) c->search({{"text", "coffee number 7"}});
  CHECK(model.takeBatches().empty());
  for (int i = 0; i < 3; ++i) c->search({{"text", "strong coffee"}});
  CHECK((model.takeBatches() == std::vector<size_t>{1}));
  const json s = c->stats()["embedding"];
  CHECK(s["calls"] == 5 && s["texts_sent"] == 101 && s["from_cache"] == 155 && s["cache_entries"] == 101 && s["cache_bytes"].get<size_t>() > 0);
  // Nothing is sent for a document that brings its vector, a search that does,
  // one by keyword, a change of metadata, or a batch that is refused.
  c->upsert(json::array({{{"id", "own"}, {"text", "brings its own"}, {"vector", {1, 0, 0, 0, 0, 0, 0, 0}}}}));
  c->search({{"vector", {1, 0, 0, 0, 0, 0, 0, 0}}});
  c->search({{"text", "unseen words"}, {"mode", "keyword"}});
  c->patchMeta("1", {{"seen", true}});
  CHECK_THROWS(c->upsert(json::array({{{"id", "new"}, {"text", "something new"}}, {{"id", "blank"}, {"text", " \n"}}})));
  CHECK_THROWS(c->upsert(json::array({{{"id", "new"}, {"text", "something new"}}, {{"id", "none"}}})));
  CHECK_THROWS(c->search({{"text", "  "}, {"mode", "vector"}}));
  CHECK(model.takeBatches().empty() && !c->get("new"));

  // The cache has a limit, and lets go of what was used longest ago.
  RemoteEmbedder small(model.url(), "m", 1, {}, [](const json& v) { return v.get<std::vector<float>>(); });
  const std::string first(1000, 'a');
  small.embed({first});
  for (int i = 0; i < 40; ++i) { small.embed({std::string(1u << 20, char('b' + i % 20)) + std::to_string(i)}); small.embed({first}); }
  CHECK(small.stats()["cache_bytes"].get<size_t>() <= RemoteEmbedder::kCacheBytes && small.stats()["cache_entries"].get<size_t>() < 35);
  CHECK(small.stats()["texts_sent"] == 41 && small.stats()["from_cache"] == 40);

  // Searches and writes that need the model at the same time.
  std::vector<std::thread> threads;
  std::atomic<int> wrong{0};
  for (int t = 0; t < 4; ++t) threads.emplace_back([&, t] {
    for (int i = 0; i < 20; ++i) {
      c->upsert(json::array({{{"id", "t" + std::to_string(t) + "-" + std::to_string(i)}, {"text", "sofa " + std::to_string(i)}}}));
      if (c->search({{"text", "couch " + std::to_string(i)}, {"k", 1}, {"mode", "vector"}})["hits"][0]["text"].get<std::string>().rfind("sofa", 0) != 0) ++wrong;
    }
  });
  for (auto& t : threads) t.join();
  CHECK(wrong == 0 && c->count() == 231);
}

void testEmbeddingFailures() {
  StandInModel model;
  Database db("");
  ServerOptions opt;
  Running server(db, opt);
  httplib::Client cli("127.0.0.1", server.port);
  auto post = [&](const std::string& path, const json& b) { return cli.Post(path, b.dump(), "application/json"); };
  json settings = model.settings("f");
  settings["embed_batch"] = 2;
  CHECK(post("/api/collections", settings)->status == 201);
  auto c = db.get("f");
  int n = 0;
  auto says = [&](const std::string& what) {   // the status is 502 and the message names the endpoint and the fault
    const auto r = post("/api/collections/f/search", {{"text", "query " + std::to_string(n++)}});
    const bool ok = r && r->status == 502 && r->body.find(model.url()) != std::string::npos && r->body.find(what) != std::string::npos;
    if (!ok) std::printf("    wanted \"%s\", got %d %s\n", what.c_str(), r ? r->status : 0, r ? r->body.c_str() : "");
    return ok;
  };
  auto answers = [&](int status, const std::string& body) { model.act([=](size_t, httplib::Response& res) { res.status = status; res.set_content(body, "application/json"); return true; }); };
  answers(401, R"({"error": {"message": "wrong key"}})");
  CHECK(says("answered 401: wrong key"));
  answers(404, R"({"error": "no such model"})");
  CHECK(says("answered 404: no such model"));
  answers(500, "<html>");
  CHECK(says("answered 500"));
  answers(302, "");
  CHECK(says("answered 302"));
  answers(200, "hello");
  CHECK(says("did not answer in the OpenAI embeddings format"));
  answers(200, R"({"data": []})");
  CHECK(says("0 vectors for 1 texts"));
  answers(200, R"({"data": [{"index": 1, "embedding": [1]}]})");
  CHECK(says("numbered its vectors wrongly"));
  answers(200, R"({"data": [{"index": 0}]})");
  CHECK(says("left out an 'embedding'"));
  answers(200, R"({"data": [{"embedding": [1, 2, 3]}]})");
  CHECK(says("must be a list of 8 numbers"));
  answers(200, R"({"data": [{"embedding": [0, 0, 0, 0, 0, 0, 0, 0]}]})");
  CHECK(says("all zeros"));
  answers(200, R"({"data": [{"embedding": [1, 0, 0, null, 0, 0, 0, 0]}]})");
  CHECK(says("only numbers"));
  answers(503, "");
  CHECK(says("answered 503") && model.called() == 3);   // asked three times in all
  model.act([](size_t call, httplib::Response& res) { if (call) return false; res.status = 429; res.set_header("Retry-After", "0"); return true; });
  CHECK(post("/api/collections/f/search", {{"text", "once more"}})->status == 200);

  // An import that fails part-way stores nothing, and carries on where it was
  // when it is sent again.
  json docs = json::array();
  for (int i = 0; i < 6; ++i) docs.push_back({{"id", i}, {"text", "car " + std::to_string(i)}});
  model.takeBatches();
  model.act([](size_t call, httplib::Response& res) { if (call < 2) return false; res.status = 500; return true; });
  CHECK(post("/api/collections/f/docs", {{"docs", docs}})->status == 502 && c->count() == 0);
  CHECK((model.takeBatches() == std::vector<size_t>{2, 2}));
  model.act(nullptr);
  CHECK(post("/api/collections/f/docs", {{"docs", docs}})->status == 200 && c->count() == 6 && (model.takeBatches() == std::vector<size_t>{2}));

  // With nobody at the address, keyword search still works.
  json gone = model.settings("gone");
  { StandInModel other; gone["endpoint"] = other.url(); }
  auto g = db.create(Database::parseConfig(gone));
  g->upsert(json::array({{{"id", "a"}, {"text", "oak desk"}, {"vector", {1, 0, 0, 0, 0, 0, 0, 0}}}}));
  const auto r = post("/api/collections/gone/search", {{"text", "oak"}});
  CHECK(r && r->status == 502 && r->body.find("cannot be reached") != std::string::npos);
  CHECK(post("/api/collections/gone/search", {{"text", "oak"}, {"mode", "keyword"}})->status == 200);
}

// Who may be called, and who is given the key.
void testEmbeddingPolicy() {
  const Endpoint e = Endpoint::parse("http://GPU-box.local:8080/v1/embeddings");
  CHECK(e.host == "gpu-box.local" && e.port == 8080 && e.path == "/v1/embeddings" && e.place() == "gpu-box.local:8080");
  CHECK(Endpoint::parse("http://localhost").path == "/" && Endpoint::parse("http://localhost").port == 80);
  CHECK(Endpoint::parse("http://[::1]:99/x").host == "::1" && Endpoint::parse("http://[::1]:99/x").place() == "[::1]:99");
  for (const char* bad : {"", "localhost:80", "ftp://x/", "https://api.example.com/v1/embeddings", "http://", "http:///x", "http://h:0/", "http://h:99999/", "http://h:/", "http://h:8x/",
                          "http://user:secret@h/", "http://h/?key=1", "http://h/#a", "http://h/a b", "http://h/a\r\nX: y", "http://[::1/", "http://[h]/", "http://h\\x/", "http://127.0.0.1@h/"})
    CHECK_THROWS(Endpoint::parse(bad));
  auto with = [](json more) { json j = {{"name", "p"}, {"dim", 8}, {"embedder", "http"}, {"endpoint", "http://10.0.0.5:8080/v1"}, {"model", "m"}}; j.update(more); return Database::parseConfig(j); };
  CHECK(with(json::object()).embedBatch == 64 && with({{"embed_batch", 10}}).toJson()["embed_batch"] == 10);
  for (const json& bad : {json{{"model", nullptr}}, json{{"model", ""}}, json{{"endpoint", nullptr}}, json{{"endpoint", 5}}, json{{"embed_batch", 0}}, json{{"embedder", "hash"}}, json{{"model", std::string(201, 'm')}}})
    CHECK_THROWS(with(bad));
  CHECK_THROWS(Database::parseConfig({{"name", "p"}, {"embed_batch", 5}}));
  CHECK(!Database::parseConfig({{"name", "p"}}).toJson().contains("embed_batch"));

  Database closed(""), open("", EmbedPolicy{{"10.0.0.5:8080"}, ""});
  CHECK_THROWS(closed.create(with(json::object())));
  CHECK_THROWS(open.create(with({{"endpoint", "http://10.0.0.5:8081/v1"}})));
  CHECK(closed.list().empty() && open.create(with(json::object())));
  // One that was allowed when it was made is not called once it no longer is.
  Collection later(with(json::object()), "");
  bool refused = false;
  try { later.search({{"text", "x"}}); } catch (const EmbedFailed& err) { refused = std::string(err.what()).find("--embed-host 10.0.0.5:8080") != std::string::npos; }
  CHECK(refused);

  // The key goes to an endpoint that was named, and to no other.
  StandInModel model;
  const std::string place = "127.0.0.1:" + std::to_string(model.port);
  Database named("", EmbedPolicy{{place}, "secret"}), unnamed("", EmbedPolicy{{"10.0.0.5:8080"}, "secret"});
  for (Database* db : {&named, &unnamed}) db->create(Database::parseConfig(model.settings("k")))->search({{"text", "coffee"}});
  CHECK((model.takeKeys() == std::vector<std::string>{"Bearer secret", ""}));
  CHECK(named.get("k")->stats().dump().find("secret") == std::string::npos);
}

// Waits for something that happens in its own time. Generous, as a sanitizer
// makes everything many times slower; it returns as soon as it is so.
bool eventually(const std::function<bool()>& so, int seconds = 60) {
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
  while (std::chrono::steady_clock::now() < end) {
    if (so()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return so();
}

// Calls a server with a key and keeps the answer as JSON.
struct Api {
  httplib::Client cli;
  int status = 0;
  Api(int port, const std::string& key) : cli("127.0.0.1", port) {
    cli.set_read_timeout(60);
    if (!key.empty()) cli.set_bearer_token_auth(key);
  }
  json take(const httplib::Result& r) {
    status = r ? r->status : 0;
    return r ? json::parse(r->body, nullptr, false) : json();
  }
  json get(const std::string& path) { return take(cli.Get(path)); }
  json post(const std::string& path, const json& b) { return take(cli.Post(path, b.dump(), "application/json")); }
  json patch(const std::string& path, const json& b) { return take(cli.Patch(path, b.dump(), "application/json")); }
  json del(const std::string& path) { return take(cli.Delete(path)); }
  // Every document with its vector, in order of id.
  json everything(const std::string& name) {
    json all = json::array();
    std::string after;
    for (;;) {
      json page = get("/api/collections/" + name + "/docs?limit=1000&vector=true&after=" + after);
      if (status != 200) return json();
      for (json& d : page["docs"]) all.push_back(std::move(d));
      if (page["next"].is_null()) return all;
      after = page["next"];
    }
  }
};

json products(size_t from, size_t to) {
  json docs = json::array();
  for (size_t i = from; i < to; ++i) docs.push_back(demo::product(i));
  return docs;
}

const std::vector<std::string> kPrimaryArgs = {"--key", "primary-key"};
std::vector<std::string> replicaArgs(int port) { return {"--replica-of", "127.0.0.1:" + std::to_string(port), "--key", "replica-key"}; }
const std::vector<std::pair<std::string, std::string>> kReplicaEnv = {{"QUARRY_PRIMARY_KEY", "primary-key"}};

// Whether the replica holds exactly what the primary holds, as far as a client can tell.
bool sameContents(Api& a, Api& b, const std::string& name) {
  const json x = a.everything(name), y = b.everything(name);
  return !x.is_null() && x == y;
}

// Two servers with data directories and ports of their own.
void testReplicaFollows() {
  const std::string dir = tempDir("primary"), copy = tempDir("replica");
  Program primary(dir, kPrimaryArgs);
  Api p(primary.port, "primary-key");
  p.post("/api/collections", {{"name", "before"}, {"dim", 64}});
  p.post("/api/collections/before/docs", {{"docs", products(0, 1500)}});
  p.post("/api/collections", {{"name", "small"}, {"dim", 32}, {"quantisation", "int8"}});
  p.post("/api/collections/small/docs", {{"docs", sampleDocs()}});
  p.post("/api/collections", {{"name", "empty"}, {"dim", 8}, {"embedder", "none"}});
  CHECK(p.status == 201);

  Program replica(copy, replicaArgs(primary.port), 0, kReplicaEnv);
  CHECK(replica.port > 0);
  Api r(replica.port, "replica-key");
  CHECK(eventually([&] { return r.get("/api/replication")["behind_ms"].is_number(); }));
  CHECK(sameContents(p, r, "before") && sameContents(p, r, "small") && r.get("/api/collections/empty")["count"] == 0);

  // The same questions get the same answers, to the last digit of each score.
  auto sameAnswers = [&](const std::string& name) {
    for (json q : {json{{"text", "quiet mechanical keyboard"}}, json{{"text", "wireless headphones"}, {"mode", "keyword"}}, json{{"text", "walnut desk"}, {"mode", "vector"}},
                   json{{"text", "lamp"}, {"exact", true}, {"k", 50}}, json{{"text", "speaker"}, {"filter", {{"price", {{"lt", 200}}}}}}}) {
      const json x = p.post("/api/collections/" + name + "/search", q), y = r.post("/api/collections/" + name + "/search", q);
      if (!x.contains("hits") || x["hits"].empty() || x["hits"] != y["hits"] || x["total"] != y["total"]) return false;
    }
    return true;
  };
  CHECK(sameAnswers("before") && sameAnswers("small"));

  // Every kind of write arrives.
  p.post("/api/collections/before/docs", {{"docs", products(1500, 1700)}});
  p.patch("/api/collections/before/docs/sku-000010", {{"meta", {{"price", 1.25}, {"sale", true}}}});
  p.del("/api/collections/before/docs/sku-000011");
  p.post("/api/collections/before/docs/delete", {{"ids", {"sku-000012", "sku-000013"}}});
  p.post("/api/collections", {{"name", "after"}, {"dim", 48}, {"metric", "l2"}});
  p.post("/api/collections/after/docs", {{"docs", sampleDocs()}});
  p.del("/api/collections/empty");
  CHECK(p.status == 200);
  CHECK(eventually([&] { return sameContents(p, r, "before") && sameContents(p, r, "after") && (r.get("/api/collections/empty"), r.status == 404); }));
  CHECK(r.get("/api/collections/before")["count"] == 1697 && sameAnswers("before") && sameAnswers("after"));
  CHECK(r.get("/api/collections/before/docs/sku-000010")["meta"]["price"] == 1.25);
  // Deleted and made again with other settings, between two looks or not.
  p.del("/api/collections/after");
  p.post("/api/collections", {{"name", "after"}, {"dim", 16}});
  p.post("/api/collections/after/docs", {{"docs", products(0, 3)}});
  CHECK(eventually([&] { return r.get("/api/collections/after")["dim"] == 16 && sameContents(p, r, "after"); }));

  // Writes are refused, with the address to send them to, and nothing changes.
  const json held = r.everything("before");
  const std::string where = "http://127.0.0.1:" + std::to_string(primary.port);
  auto refused = [&](const json& answer) { return r.status == 403 && answer["error"].get<std::string>().find("read replica") != std::string::npos && answer["error"].get<std::string>().find(where) != std::string::npos; };
  CHECK(refused(r.post("/api/collections", {{"name", "mine"}})));
  CHECK(refused(r.del("/api/collections/before")));
  CHECK(refused(r.post("/api/collections/before/docs", {{"docs", sampleDocs()}})));
  CHECK(refused(r.post("/api/collections/before/docs/delete", {{"ids", {"sku-000001"}}})));
  CHECK(refused(r.patch("/api/collections/before/docs/sku-000001", {{"meta", {{"price", 1}}}})));
  CHECK(refused(r.del("/api/collections/before/docs/sku-000001")));
  CHECK(refused(r.post("/api/collections/before/compact", json::object())));
  CHECK(r.post("/api/admin/snapshots", {{"collection", "before"}, {"name", "s"}})["name"] == "s");
  CHECK(refused(r.post("/api/admin/snapshots/s/restore", {{"as", "other"}})));
  CHECK(r.everything("before") == held && r.get("/api/collections")["collections"].size() == 3);
  // What changes no documents works as on any server.
  CHECK(r.post("/api/collections/before/verify", json::object())["status"] == "ok" && r.post("/api/collections/small/verify", json::object())["status"] == "ok");
  CHECK(r.post("/api/collections/before/bench", {{"queries", 20}})["runs"].size() == 6);

  // The replica has keys of its own; the primary's is not one of them.
  Api stranger(replica.port, ""), wrong(replica.port, "primary-key");
  CHECK((stranger.post("/api/collections", {{"name", "x"}}), stranger.status == 401) && (wrong.get("/api/collections"), wrong.status == 401));
  CHECK(stranger.get("/api/meta")["replica"] == true && p.get("/api/meta")["replica"] == false);
  const json status = r.get("/api/admin/status")["replication"];
  CHECK(status["role"] == "replica" && status["primary"] == where && status["connected"] == true && status["error"].is_null() && status["collections"].size() == 3);
  CHECK(status.dump().find("primary-key") == std::string::npos && p.get("/api/replication") == (json{{"role", "primary"}}));

  // With the primary gone it goes on answering, and says that it is cut off.
  primary.stop(SIGKILL);
  CHECK(eventually([&] { const json s = r.get("/api/replication"); return s["connected"] == false && s["error"].is_string() && s["behind_ms"] > 300; }));
  CHECK(r.post("/api/collections/before/search", {{"text", "keyboard"}})["hits"].size() == 10);
  const int ended = replica.stop(SIGTERM);
  CHECK(WIFEXITED(ended) && WEXITSTATUS(ended) == 0);
  fs::remove_all(dir);
  fs::remove_all(copy);
}

void testReplicaCatchesUp() {
  const std::string dir = tempDir("primary"), copy = tempDir("replica");
  Program primary(dir, kPrimaryArgs);
  Api p(primary.port, "primary-key");
  p.post("/api/collections", {{"name", "shop"}, {"dim", 32}});
  p.post("/api/collections/shop/docs", {{"docs", products(0, 400)}});
  auto copies = [](Api& r) { return r.get("/api/replication")["collections"][0]["full_copies"].get<int>(); };
  auto upToDate = [&](Api& r) { return eventually([&] { return r.get("/api/replication")["behind_ms"].is_number() && sameContents(p, r, "shop"); }); };
  {
    Program replica(copy, replicaArgs(primary.port), 0, kReplicaEnv);
    Api r(replica.port, "replica-key");
    CHECK(upToDate(r) && copies(r) == 1);
    replica.stop(SIGKILL);
  }
  // Written while it was away, and the end of its own log cut short as it was
  // killed: it takes up where its log ends, without copying everything again.
  p.post("/api/collections/shop/docs", {{"docs", products(400, 700)}});
  p.del("/api/collections/shop/docs/sku-000005");
  fs::resize_file(copy + "/shop/docs.log", fs::file_size(copy + "/shop/docs.log") - 7);
  {
    Program replica(copy, replicaArgs(primary.port), 0, kReplicaEnv);
    Api r(replica.port, "replica-key");
    CHECK(upToDate(r) && copies(r) == 0 && r.get("/api/collections/shop")["count"] == 699);
    CHECK(slurp(dir + "/shop/docs.log") == slurp(copy + "/shop/docs.log"));
    replica.stop(SIGTERM);
  }
  // Compacted while it was away: what it has is no longer the beginning of the
  // primary's log, so it is too far behind to go on and copies the whole.
  p.post("/api/collections/shop/docs/delete", {{"filter", {{"price", {{"lt", 100}}}}}});
  CHECK(p.post("/api/collections/shop/compact", json::object())["dropped"].get<int>() > 1);
  {
    Program replica(copy, replicaArgs(primary.port), 0, kReplicaEnv);
    Api r(replica.port, "replica-key");
    CHECK(upToDate(r) && copies(r) == 1);
    CHECK(r.post("/api/collections/shop/verify", json::object())["status"] == "ok");

    // Compacted under its eyes: the old copy answers until the new one is whole.
    const size_t before = p.get("/api/collections/shop")["count"];
    std::atomic<bool> done{false};
    std::atomic<int> bad{0}, asked{0};
    std::thread searching([&] {
      Api s(replica.port, "replica-key");
      while (!done) {
        const json a = s.post("/api/collections/shop/search", {{"text", "desk lamp"}, {"exact", true}});
        if (s.status != 200 || a["hits"].size() != 10 || a["total"].get<size_t>() + 20 < before) ++bad;
        ++asked;
      }
    });
    for (int i = 0; i < 3; ++i) {
      const std::string gone = p.get("/api/collections/shop/docs?limit=1")["docs"][0]["id"];
      p.del("/api/collections/shop/docs/" + gone);
      p.post("/api/collections/shop/compact", json::object());
      CHECK(eventually([&] { return copies(r) == 2 + i; }) && upToDate(r));
    }
    done = true;
    searching.join();
    CHECK(bad == 0 && asked > 0);
    CHECK(!fs::exists(copy + "/.quarry/incoming-shop") && !fs::exists(copy + "/.quarry/dropped-shop"));
  }
  fs::remove_all(dir);
  fs::remove_all(copy);
}

void testReplicaAfterPrimaryCrash() {
  const std::string dir = tempDir("primary"), copy = tempDir("replica"), log = dir + "/shop/docs.log";
  auto primary = std::make_unique<Program>(dir, kPrimaryArgs);
  const int port = primary->port;
  auto restart = [&] { primary.reset(); primary = std::make_unique<Program>(dir, kPrimaryArgs, port); return primary->port == port; };
  Api p(port, "primary-key");
  p.post("/api/collections", {{"name", "shop"}, {"dim", 32}});
  p.post("/api/collections/shop/docs", {{"docs", products(0, 50)}});
  Program replica(copy, replicaArgs(port), 0, kReplicaEnv);
  Api r(replica.port, "replica-key");
  auto same = [&] { return eventually([&] { return sameContents(p, r, "shop"); }); };
  CHECK(same());

  // Killed in the middle of writing, several times. Whatever the primary has
  // afterwards the replica has, and that includes all it had acknowledged.
  size_t next = 50;
  for (int run = 0; run < 4; ++run) {
    std::atomic<size_t> acknowledged{next};
    std::thread writing([&] {
      Api w(port, "primary-key");
      for (size_t i = next;; i += 5) {
        w.post("/api/collections/shop/docs", {{"docs", products(i, i + 5)}});
        if (w.status != 200) return;
        acknowledged = i + 5;
      }
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(150 + 60 * run));
    primary->stop(SIGKILL);
    writing.join();
    CHECK(restart() && same());
    for (size_t i = 0; i < acknowledged; ++i)
      if (r.get("/api/collections/shop/docs/" + demo::product(i)["id"].get<std::string>()), r.status != 200) { CHECK(!"an acknowledged document is missing"); break; }
    next = acknowledged;
  }

  // The primary comes back without the last documents, as after losing power
  // with a disk that had not written what it said it had.
  p.post("/api/collections/shop/docs", {{"docs", json::array({{{"id", "lost"}, {"text", "this one will be lost"}}})}});
  CHECK(eventually([&] { return r.get("/api/collections/shop/docs/lost"), r.status == 200; }));
  auto loseEnd = [&] {
    uint64_t start = 0, end = 0;
    primary->stop(SIGKILL);
    Wal::scan(log, [&](std::string_view, uint64_t at) { start = end; end = at; });
    fs::resize_file(log, start);
  };
  loseEnd();
  CHECK(restart());
  CHECK(eventually([&] { return r.get("/api/collections/shop/docs/lost"), r.status == 404; }) && same());

  // The same, and by the time the replica looks again its log is as long as
  // before, or longer, with other documents in it.
  p.post("/api/collections/shop/docs", {{"docs", json::array({{{"id", "lost"}, {"text", "this one will be lost"}}})}});
  CHECK(eventually([&] { return r.get("/api/collections/shop/docs/lost"), r.status == 200; }));
  loseEnd();
  {
    Database db(dir);
    db.get("shop")->upsert(json::array({{{"id", "kept"}, {"text", "this one was kept"}}}));
    db.get("shop")->upsert(products(5000, 5020));
  }
  CHECK(restart());
  CHECK(eventually([&] { return r.get("/api/collections/shop/docs/kept"), r.status == 200; }) && same());
  CHECK((r.get("/api/collections/shop/docs/lost"), r.status == 404) && r.post("/api/collections/shop/verify", json::object())["status"] == "ok");

  // A collection that the primary can no longer load was not deleted there.
  primary->stop(SIGTERM);
  const std::string settings = slurp(dir + "/shop/config.json");
  { std::ofstream f(dir + "/shop/config.json"); f << "{"; }
  CHECK(restart() && (p.get("/api/collections/shop"), p.status == 404));
  CHECK(eventually([&] { return r.get("/api/replication")["connected"] == true; }));
  std::this_thread::sleep_for(std::chrono::milliseconds(700));
  CHECK((r.get("/api/collections/shop/docs/kept"), r.status == 200));
  primary.reset();
  replica.stop(SIGKILL);
  fs::remove_all(dir);
  fs::remove_all(copy);
}

// Who may follow, and which data directory may become a copy.
void testReplicaAccess() {
  const std::string dir = tempDir("primary"), copy = tempDir("replica");
  {
    Database db(dir);
    Admin admin(dir);
    db.create(Database::parseConfig({{"name", "c"}, {"dim", 16}}))->upsert(sampleDocs());
    const uint32_t settings = settingsChecksum(db.get("c")->config());
    const std::string log = "/api/admin/replication/c/log?from=0&crc=0&settings=" + std::to_string(settings);
    ServerOptions opt;
    opt.admin = &admin;
    Running srv(db, opt);
    Api open(srv.port, "");
    // Without a key anyone could ask, so nobody is answered.
    for (const std::string& path : {std::string("/api/admin/replication"), log}) CHECK(open.get(path)["error"].get<std::string>().find("has no key") != std::string::npos && open.status == 403);
    const auto [w, writeKey] = admin.keys.create("replica", Role::Write, false);
    const auto [o, readKey] = admin.keys.create("reader", Role::Read, false);
    Api reader(srv.port, readKey), good(srv.port, writeKey);
    for (const std::string& path : {std::string("/api/admin/replication"), log}) {
      CHECK((open.get(path), open.status == 401) && (reader.get(path), reader.status == 403));
      good.take(good.cli.Get(path));
      CHECK(good.status == 200);
    }
    const auto whole = good.cli.Get(log);
    CHECK(whole && whole->body == slurp(dir + "/c/docs.log") && whole->get_header_value("X-Quarry-Log-Bytes") == std::to_string(whole->body.size()));
    const std::string tail = "&settings=" + std::to_string(settings);
    const std::string n = std::to_string(whole->body.size()), crc = std::to_string(crc32(whole->body.data(), whole->body.size()));
    const auto end = good.cli.Get("/api/admin/replication/c/log?from=" + n + "&crc=" + crc + tail);
    CHECK(end && end->status == 200 && end->body.empty());
    for (const std::string& query : {"from=" + n + "&crc=1" + tail, "from=99999999&crc=" + crc + tail, std::string("from=0&crc=5") + tail, std::string("from=0&crc=0&settings=1")})
      CHECK((good.get("/api/admin/replication/c/log?" + query), good.status == 409));
    for (const char* query : {"", "from=-1&crc=0&settings=0", "from=0&crc=4294967296&settings=0", "from=x&crc=0&settings=0", "from=0&crc=0&settings=0&wait=1"})
      CHECK((good.get(std::string("/api/admin/replication/c/log?") + query), good.status == 400));
    CHECK((good.get("/api/admin/replication/none/log?from=0&crc=0&settings=0"), good.status == 404));
    CHECK(reader.get("/api/replication") == (json{{"role", "primary"}}) && reader.status == 200);

    // A replica with a key that will not do says so, and has nothing.
    for (const auto& [key, reason] : {std::pair<std::string, std::string>{"wrong", "does not accept the key"}, {readKey, "read-only"}}) {
      Database mine(tempDir("refused"));
      PrimaryAddress at = PrimaryAddress::parse("127.0.0.1:" + std::to_string(srv.port));
      at.key = key;
      Replica replica(mine, at);
      replica.start();
      CHECK(eventually([&] { const json s = replica.status(); return s["error"].is_string() && s["error"].get<std::string>().find(reason) != std::string::npos; }));
      const json s = replica.status();
      CHECK(s["connected"] == false && s["behind_ms"].is_null() && mine.list().empty() && s.dump().find(key + "\"") == std::string::npos);
      replica.stop();
      fs::remove_all(mine.dir());
    }
  }

  CHECK(PrimaryAddress::parse("http://Example.com:80/").url() == "http://example.com:80" && PrimaryAddress::parse("[::1]:7700").url() == "http://[::1]:7700" &&
        PrimaryAddress::parse("https://example.com:443").url() == "https://example.com:443");
  for (const char* bad : {"", "host", "ftp://host:1", "https://host", "host:0", "host:port", "[::1]", "::1", "host:1/path", "user@host:1"}) CHECK_THROWS(PrimaryAddress::parse(bad));

  // A directory with collections of its own is never taken over.
  const PrimaryAddress at = PrimaryAddress::parse("127.0.0.1:1");
  {
    Database own(dir);
    CHECK_THROWS(Replica::claim(own, at));
    CHECK(own.get("c")->count() == 5 && !Replica::release(own));
  }
  {
    Database fresh(copy);
    Replica::claim(fresh, at);
    fresh.create(Database::parseConfig({{"name", "copied"}, {"dim", 16}}));
    Replica::claim(fresh, at);   // started again
    // Started as an ordinary server it keeps its data and takes writes, and
    // from then on it is not for following any more.
    CHECK(Replica::release(fresh) && !Replica::release(fresh));
    CHECK_THROWS(Replica::claim(fresh, at));
  }
  fs::remove_all(dir);
  fs::remove_all(copy);
}

// Reading a log in parts, and what a follower does not accept.
void testLogParts() {
  const std::string dir = tempDir("parts");
  {
    Database db(dir);
    auto a = db.create(Database::parseConfig({{"name", "a"}, {"dim", 16}}));
    a->upsert(products(0, 200));
    a->upsert(json::array({{{"id", "long"}, {"text", std::string(50000, 'x') + " end"}}}));
    a->upsert(products(200, 300));
    a->remove("sku-000003");
    auto follow = [&](const char* name, size_t part) {
      auto b = db.create(Database::parseConfig({{"name", name}, {"dim", 16}}));
      Collection::Place at;
      for (int parts = 0; parts < 10000; ++parts) {
        const Collection::LogPart p = a->logAfter(at, part);
        CHECK(p.follows);
        if (p.records.empty()) break;
        b->follow(p.records);
        at = {at.bytes + p.records.size(), crc32(p.records.data(), p.records.size(), at.crc)};
      }
      CHECK(b->logEnd().bytes == at.bytes && b->logEnd().crc == at.crc && a->logEnd().crc == at.crc);
      return b;
    };
    // However it is cut up, it is the same log, also where one record is
    // longer than a part, and after more places than are remembered.
    for (const auto& [name, part] : {std::pair<const char*, size_t>{"b", 1}, {"c", 4096}, {"d", 1u << 20}}) {
      auto b = follow(name, part);
      CHECK(slurp(dir + "/a/docs.log") == slurp(dir + "/" + name + "/docs.log") && b->list("", 1000, true) == a->list("", 1000, true));
      CHECK(b->verify()["status"] == "ok" && !b->get("sku-000003"));
    }
    const Collection::Place end = a->logEnd();
    a->compact();
    CHECK(!a->logAfter(end, 4096).follows && a->logAfter({}, 4096).follows);

    auto b = db.get("b");
    const uint64_t had = b->logBytes();
    const std::string records = a->logAfter({}, 4096).records;
    std::string flipped = records;
    flipped[100] = char(flipped[100] ^ 1);
    Writer other;   // a whole record of a collection with other settings
    other.u8(1); other.str("x"); other.str(""); other.str("{}"); other.u32(0);
    Writer framed;
    framed.u32(uint32_t(other.buf.size())); framed.u32(crc32(other.buf.data(), other.buf.size())); framed.buf += other.buf;
    for (const std::string& bad : {flipped, records.substr(0, records.size() - 1), records + "1234", std::string(16, '\0'), framed.buf}) CHECK_THROWS(b->follow(bad));
    CHECK(b->logBytes() == had && b->verify()["status"] == "ok");
    Collection mem(Database::parseConfig({{"name", "m"}, {"dim", 16}}), "");
    CHECK_THROWS(mem.logAfter({}, 100));
    CHECK_THROWS(mem.follow(records));
    CHECK(mem.count() == 0);
  }
  fs::remove_all(dir);
}

// Runs the server with these arguments until it ends, which it must do by
// itself, and returns its exit status and everything it said.
std::pair<int, std::string> refusedStart(const std::vector<std::string>& args) {
  std::string command = "'" QUARRY_BINARY "' serve --port 0 --memory";
  for (const std::string& a : args) command += " '" + a + "'";
  FILE* out = ::popen((command + " 2>&1 < /dev/null").c_str(), "r");
  if (!out) return {-1, ""};
  std::string said;
  char buf[512];
  while (const size_t n = std::fread(buf, 1, sizeof buf, out)) said.append(buf, n);
  const int status = ::pclose(out);
  return {WIFEXITED(status) ? WEXITSTATUS(status) : -1, said};
}

#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
// A certificate for this machine and its private key, made afresh for each run
// of the tests and deleted with the folder they are in.
struct Certificate {
  std::string file, key, lockedKey;
  Certificate(const std::string& dir, const std::string& name) : file(dir + "/" + name + ".crt"), key(dir + "/" + name + ".key"), lockedKey(dir + "/" + name + "-locked.key") {
    fs::create_directories(dir);
    const std::unique_ptr<EVP_PKEY, void (*)(EVP_PKEY*)> pair(EVP_EC_gen("P-256"), EVP_PKEY_free);
    const std::unique_ptr<X509, void (*)(X509*)> cert(X509_new(), X509_free);
    const std::unique_ptr<X509_NAME, void (*)(X509_NAME*)> who(X509_NAME_new(), X509_NAME_free);
    X509_NAME_add_entry_by_txt(who.get(), "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>(name.c_str()), -1, -1, 0);
    X509_set_version(cert.get(), 2);
    ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), 1);
    X509_gmtime_adj(X509_getm_notBefore(cert.get()), -3600);
    X509_gmtime_adj(X509_getm_notAfter(cert.get()), 86400);
    X509_set_subject_name(cert.get(), who.get());
    X509_set_issuer_name(cert.get(), who.get());
    X509_set_pubkey(cert.get(), pair.get());
    for (const auto& [kind, value] : {std::pair<int, const char*>{NID_subject_alt_name, "IP:127.0.0.1"}, {NID_basic_constraints, "critical,CA:TRUE"}}) {
      const std::unique_ptr<X509_EXTENSION, void (*)(X509_EXTENSION*)> ext(X509V3_EXT_conf_nid(nullptr, nullptr, kind, value), X509_EXTENSION_free);
      X509_add_ext(cert.get(), ext.get(), -1);
    }
    bool ok = X509_sign(cert.get(), pair.get(), EVP_sha256()) > 0;
    auto write = [&ok](const std::string& path, const std::function<int(BIO*)>& put) {
      const std::unique_ptr<BIO, int (*)(BIO*)> out(BIO_new_file(path.c_str(), "w"), BIO_free);
      ok = ok && out && put(out.get()) == 1;
    };
    write(file, [&](BIO* b) { return PEM_write_bio_X509(b, cert.get()); });
    write(key, [&](BIO* b) { return PEM_write_bio_PrivateKey(b, pair.get(), nullptr, nullptr, 0, nullptr, nullptr); });
    write(lockedKey, [&](BIO* b) { return PEM_write_bio_PrivateKey(b, pair.get(), EVP_aes_256_cbc(), reinterpret_cast<const unsigned char*>("pass"), 4, nullptr, nullptr); });
    if (!ok) throw std::runtime_error("cannot make a certificate for the tests");
  }
};

// Sends bytes as they are to a local port, and returns what comes back until
// the other side closes the connection, or nothing if it does not within ten seconds.
std::optional<std::string> sendPlain(int port, const std::string& bytes) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in at{};
  at.sin_family = AF_INET;
  at.sin_port = htons(uint16_t(port));
  at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  const timeval limit{10, 0};
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
  std::optional<std::string> got;
  if (::connect(fd, reinterpret_cast<const sockaddr*>(&at), sizeof at) == 0 && ::send(fd, bytes.data(), bytes.size(), 0) == ssize_t(bytes.size())) {
    std::string said;
    char buf[512];
    ssize_t n;
    while ((n = ::recv(fd, buf, sizeof buf, 0)) > 0) said.append(buf, size_t(n));
    if (n == 0 || errno == ECONNRESET) got = said;
  }
  ::close(fd);
  return got;
}

void testHttps() {
  const std::string dir = tempDir("https"), files = tempDir("certificates");
  const Certificate mine(files, "mine"), other(files, "other");
  Program server(dir, {"--tls-cert", mine.file, "--tls-key", mine.key, "--key", "k"});
  CHECK(server.port > 0);
  const std::string url = "https://127.0.0.1:" + std::to_string(server.port);
  httplib::Client cli(url);
  cli.set_ca_cert_path(mine.file);
  cli.set_bearer_token_auth("k");

  // The console and the API, with the certificate checked as a browser does.
  for (const auto& [path, holds] : {std::pair<std::string, std::string>{"/", "<title>Quarry</title>"}, {"/app.js", "use strict"}, {"/style.css", ".pill"}}) {
    const auto r = cli.Get(path);
    CHECK(r && r->status == 200 && r->body.find(holds) != std::string::npos);
  }
  auto post = [&](const std::string& path, const json& b) { const auto r = cli.Post(path, b.dump(), "application/json"); return r ? r->status : 0; };
  CHECK(post("/api/collections", {{"name", "c"}, {"dim", 64}}) == 201 && post("/api/collections/c/docs", {{"docs", products(0, 1000)}}) == 200);
  const auto found = cli.Post("/api/collections/c/search", json{{"text", "keyboard"}}.dump(), "application/json");
  CHECK(found && found->status == 200 && json::parse(found->body)["hits"].size() == 10);
  const auto all = cli.Get("/api/collections/c/docs?limit=1000&vector=true");   // more than fits in one record
  CHECK(all && json::parse(all->body)["docs"].size() == 1000);
  {
    httplib::Client keyless(url);
    keyless.set_ca_cert_path(mine.file);
    const auto r = keyless.Get("/api/collections");
    CHECK(r && r->status == 401);
  }

  // A client that trusts another certificate turns back.
  httplib::Client wary(url);
  wary.set_ca_cert_path(other.file);
  const auto turned = wary.Get("/api/meta");
  CHECK(!turned && turned.error() == httplib::Error::SSLServerVerification);

  // Plain HTTP gets no answer: the connection is closed at once, nothing that
  // was asked for is done, and everyone else is served as before.
  auto requests = [&] { const auto r = cli.Get("/api/admin/status"); return r ? json::parse(r->body)["requests"]["total"].get<int>() : -1; };
  const int before = requests();
  for (int i = 0; i < 20; ++i) {
    const auto t0 = std::chrono::steady_clock::now();
    const auto said = sendPlain(server.port, "DELETE /api/collections/c HTTP/1.1\r\nHost: 127.0.0.1\r\nAuthorization: Bearer k\r\n\r\n");
    CHECK(said && said->find("HTTP/") == std::string::npos && said->find("quarry") == std::string::npos);
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(4));
  }
  httplib::Client plain("127.0.0.1", server.port);
  CHECK(!plain.Get("/api/meta"));
  CHECK(requests() == before + 1 && cli.Get("/api/collections/c")->status == 200);
  // Nor does an old version of the protocol.
  {
    httplib::Client old(url);
    old.set_ca_cert_path(mine.file);
    SSL_CTX* ctx = static_cast<SSL_CTX*>(old.tls_context());
    SSL_CTX_set_cipher_list(ctx, "DEFAULT:@SECLEVEL=0");   // or OpenSSL would not even let the client ask
    SSL_CTX_set_min_proto_version(ctx, TLS1_1_VERSION);
    SSL_CTX_set_max_proto_version(ctx, TLS1_1_VERSION);
    CHECK(!old.Get("/api/meta"));
  }
  const int ended = server.stop(SIGTERM);
  CHECK(WIFEXITED(ended) && WEXITSTATUS(ended) == 0);
  fs::remove_all(dir);
  fs::remove_all(files);
}

// Whatever is wrong with the files, the server does not start, least of all
// without encryption, and says which one it is.
void testBadCertificates() {
  const std::string files = tempDir("certificates");
  const Certificate mine(files, "mine"), other(files, "other");
  const std::string junk = files + "/junk.pem";
  { std::ofstream f(junk); f << "not a certificate\n"; }
  auto says = [](const std::string& certificate, const std::string& key, const std::string& reason) {
    const auto [status, said] = refusedStart({"--tls-cert", certificate, "--tls-key", key});
    const bool right = status == 1 && said.find(reason) != std::string::npos && said.find("listening") == std::string::npos;
    if (!right) std::printf("    status %d: %s\n", status, said.c_str());
    return right;
  };
  CHECK(says(files + "/none.crt", mine.key, "cannot read the certificate " + files + "/none.crt: No such file"));
  CHECK(says(mine.file, files + "/none.key", "cannot read the private key " + files + "/none.key: No such file"));
  CHECK(says(files, mine.key, "cannot read the certificate " + files));
  CHECK(says(junk, mine.key, "the certificate " + junk + " cannot be used"));
  CHECK(says(mine.file, junk, "the private key " + junk + " cannot be used"));
  CHECK(says(mine.key, mine.file, "the certificate " + mine.key + " cannot be used"));
  CHECK(says(mine.file, other.key, "the private key " + other.key + " does not belong to the certificate"));
  CHECK(says(mine.file, mine.lockedKey, "is protected by a passphrase"));
  const auto [status, said] = refusedStart({"--replica-of", "https://127.0.0.1:1", "--primary-ca", junk});
  CHECK(status == 1 && said.find("the certificate " + junk + " cannot be used") != std::string::npos);
  fs::remove_all(files);
}

// A replica follows over HTTPS, and sends its key to nobody it cannot identify.
void testReplicaOverTls() {
  const std::string dir = tempDir("primary"), copy = tempDir("replica"), files = tempDir("certificates");
  const Certificate mine(files, "mine"), other(files, "other");
  Program primary(dir, {"--tls-cert", mine.file, "--tls-key", mine.key, "--key", "primary-key"});
  const std::string url = "https://127.0.0.1:" + std::to_string(primary.port);
  httplib::Client cli(url);
  cli.set_ca_cert_path(mine.file);
  cli.set_bearer_token_auth("primary-key");
  CHECK(cli.Post("/api/collections", json{{"name", "c"}, {"dim", 16}}.dump(), "application/json")->status == 201);
  CHECK(cli.Post("/api/collections/c/docs", json{{"docs", sampleDocs()}}.dump(), "application/json")->status == 200);
  {
    Program replica(copy, {"--replica-of", url, "--primary-ca", mine.file}, 0, kReplicaEnv);
    Api r(replica.port, "");
    CHECK(eventually([&] { return r.get("/api/collections/c")["count"] == 5; }));
    CHECK(r.get("/api/replication")["primary"] == url);
  }
  auto refusal = [&](const std::string& address, const std::string& authority) {
    Database db(tempDir("wary"));
    PrimaryAddress at = PrimaryAddress::parse(address);
    at.key = "primary-key";
    at.authority = authority;
    Replica replica(db, at);
    replica.start();
    std::string error;
    eventually([&] { const json s = replica.status(); if (s["error"].is_string()) error = s["error"]; return !error.empty(); });
    replica.stop();
    CHECK(db.list().empty());
    fs::remove_all(db.dir());
    return error;
  };
  CHECK(refusal(url, other.file).find("not one this machine trusts") != std::string::npos);
  CHECK(refusal(url, "").find("not one this machine trusts") != std::string::npos);
  CHECK(refusal("https://localhost:" + std::to_string(primary.port), mine.file).find("not for localhost") != std::string::npos);
  CHECK(refusal("http://127.0.0.1:" + std::to_string(primary.port), "").find("did not answer") != std::string::npos);
  primary.stop(SIGTERM);
  for (const std::string& d : {dir, copy, files}) fs::remove_all(d);
}
#else
void testWithoutTls() {
  for (const std::vector<std::string>& args : {std::vector<std::string>{"--tls-cert", "a", "--tls-key", "b"}, {"--replica-of", "https://127.0.0.1:1"}}) {
    const auto [status, said] = refusedStart(args);
    CHECK(status == 1 && said.find(args[0]) != std::string::npos && said.find("needs a quarry built with TLS") != std::string::npos && said.find("listening") == std::string::npos);
  }
}
#endif

int main(int argc, char** argv) {
  // Some tests kill a server that a client here is talking to, whose next write
  // then fails. That is an error to look at, not a reason to end.
  std::signal(SIGPIPE, SIG_IGN);
  const std::string only = argc > 1 ? argv[1] : "";   // run the tests whose name contains this
  std::vector<std::pair<const char*, std::function<void()>>> tests = {
    {"distance functions", testVecmath},
    {"graph index finds true neighbours", testHnswRecall},
    {"graph index filters, saves and rejects bad files", testHnswFilterAndSave},
    {"tokeniser, keyword index and hashing embedder", testText},
    {"metadata filters", testFilter},
    {"log survives torn and corrupt writes", testWal},
    {"a write that fails leaves log and collection as they were", testFailedWrites},
    {"collection search, replace, delete and validation", testCollectionSearch},
    {"explanations add up to the score in every mode and plan", testExplain},
    {"collections with client vectors only", testCollectionVectorsOnly},
    {"facets and the collection map", testFacetsAndMap},
    {"restart, snapshot, crash recovery and compaction", testPersistence},
    {"compaction leaves every search result exactly as it was", testCompactionKeepsResults},
    {"benchmark and filtered search plans", testBenchAndRecallOnText},
    {"database of collections", testDatabase},
    {"HTTP API end to end", testHttp},
    {"requests built to crash the server are refused", testHostileRequests},
    {"API keys: hashing, matching and persistence", testKeyStore},
    {"keys and roles enforced over HTTP", testAccess},
    {"audit trail survives restarts and torn writes", testAudit},
    {"audit trail stays under its size limit", testAuditRotation},
    {"integrity check walks the graph and finds damaged files", testVerify},
    {"snapshots: round trip, unsafe names, damage and restart", testSnapshots},
    {"server status, request counts and the slow query log", testStatusAndSlowQueries},
    {"request timings and slow queries survive a restart", testStatsAcrossRestarts},
    {"copies of one vector do not cut the graph apart", testHnswDuplicates},
    {"vectors with very large and very small values", testExtremeVectors},
    {"whole numbers past the signed range are held to the limit", testLargeWholeNumbers},
    {"hits follow their rank when scores round to the same number", testRankOrder},
    {"misspelt fields are refused and nulls count as absent", testUnknownFields},
    {"filters compare whole numbers exactly", testFilterNumbers},
    {"filters on what a document does not have", testFilterAbsence},
    {"filters combined with or", testFilterOr},
    {"keywords in text beyond ASCII", testTokenizeUnicode},
    {"a repeated filter sees every write", testRepeatedFilter},
    {"checksums of every length and alignment", testCrc32},
    {"metadata too large for a log record is refused, not lost later", testOversizedMeta},
    {"a graph brought up to date at start is saved", testCaughtUpGraphIsSaved},
    {"searches go on while a batch is written", testSearchDuringWrites},
    {"searches go on during compaction and see whole results", testSearchDuringCompaction},
    {"one process at a time uses a data directory", testDirectoryLock},
    {"deleting a collection that is still in use", testDropWhileBusy},
    {"one collection that cannot be opened does not stop the rest", testUnreadableCollection},
    {"small files are written whole and private when asked", testAtomicFiles},
    {"documents sent again unchanged cost nothing", testUnchangedDocuments},
    {"documents with unusual ids can be fetched and deleted", testUnusualIds},
    {"malformed requests say where they went wrong", testJsonErrors},
    {"pages on other sites cannot write to an open server", testCrossSite},
    {"the authorization scheme in any case", testBearerScheme},
    {"the console cannot be framed or load anything from elsewhere", testPageHeaders},
    {"walking over every document", testListDocuments},
    {"deleting many documents at once", testDeleteMany},
    {"pages of results fit together", testSearchPages},
    {"documents like a stored one", testSearchLike},
    {"the map is redrawn when documents are replaced", testMapFollowsReplacements},
    {"a document with a very long list of tags", testLongLists},
    {"a log that cannot be read is left as it is", testUnreadableLog},
    {"a log that does not fit the settings is refused, not skipped", testSettingsMismatch},
    {"searches go on while a benchmark runs and a write waits for it", testSearchDuringBench},
    {"pages of documents with large metadata stay within bounds", testListLargeMetadata},
    {"a long list in a filter means the same as a short one", testFilterLongList},
    {"read-write keys revoked at the same moment do not lock everyone out", testKeyRace},
    {"misspelt fields in admin calls are refused", testAdminUnknownFields},
    {"misspelt parameters in the address are refused", testUnknownParameters},
    {"a name no collection can have is answered as a missing collection", testImpossibleNames},
    {"a path called with the wrong method says which it takes", testWrongMethod},
    {"the console is not sent again to a browser that has it", testConsoleCaching},
    {"a sample catalogue stopped part-way is finished at the next start", testDemoResumes},
    {"long texts are cut between characters", testClip},
    {"a snapshot is deleted in one step", testSnapshotDeletion},
    {"an open local server does not answer to public names", testRebinding},
    {"what a benchmark request may hold", testBenchRequest},
    {"verification compares the contents of documents, not only their ids", testVerifyContents},
    {"a saved graph whose copies run in a ring is refused", testTwinRing},
    {"the graph is saved while the server runs, once enough has changed", testCheckpoint},
    {"a graph that cannot be saved at the end is reported", testUnsavedGraph},
    {"a new data directory is private and an existing one is left as it is", testPrivateDirectory},
    {"changing some of the metadata of a document", testPatchMeta},
    {"choosing what each hit carries", testSearchFields},
    {"limits given in characters count characters, not bytes", testCharacterLimits},
    {"8-bit codes bound the true distance", testQuantiseBounds},
    {"a quantised collection answers as one that is not", testQuantisedSearch},
    {"quantised collections: API, benchmark, snapshots and damaged files", testQuantisedFiles},
    {"quantised searches go on while the log is replaced", testQuantisedDuringCompaction},
    {"hybrid: a keyword hit the graph walked past is still measured", testHybridAfterGraphMiss},
    {"damaged log: what was cut off is read back into a collection of its own", testRecoverDamagedLog},
    {"compaction starts by itself once most of a collection is deleted", testCompactsWhenMostlyDeleted},
    {"embedding model: text finds documents by meaning", testSemanticSearch},
    {"embedding model: batches, cache and what is never sent", testEmbeddingBatches},
    {"embedding model: every way the endpoint can fail", testEmbeddingFailures},
    {"embedding model: who may be called and who gets the key", testEmbeddingPolicy},
    {"replica: follows every kind of write, answers the same and refuses writes", testReplicaFollows},
    {"replica: catches up after a stop, copies in full when too far behind", testReplicaCatchesUp},
    {"replica: agrees with a primary that was killed or lost data", testReplicaAfterPrimaryCrash},
    {"replica: who may follow, and into which directory", testReplicaAccess},
    {"replica: a log read in parts is the same log", testLogParts},
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
    {"HTTPS: the console and the API, and nothing for plain HTTP", testHttps},
    {"HTTPS: files that cannot be used stop the start", testBadCertificates},
    {"HTTPS: a replica follows only a primary it can identify", testReplicaOverTls},
#else
    {"HTTPS: a build without TLS says so instead of starting without encryption", testWithoutTls},
#endif
  };
  size_t ran = 0;
  for (auto& [name, fn] : tests) {
    if (std::string(name).find(only) == std::string::npos) continue;
    ++ran;
    int before = failures;
    std::printf("%s\n", name);
    try { fn(); } catch (const std::exception& e) { ++failures; std::printf("    FAILED with an unexpected error: %s\n", e.what()); }
    std::printf("  %s\n", failures == before ? "ok" : "FAILED");
  }
  if (ran == 0) { std::printf("no test has '%s' in its name\n", only.c_str()); return 2; }
  std::printf("\n%d checks, %d failed\n", checks, failures);
  return failures ? 1 : 0;
}
