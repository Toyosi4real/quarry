// A collection: documents with a vector, optional text and metadata, indexed
// for vector search (HNSW), keyword search (BM25) and filtering, and written
// to an append-only log so it survives restarts and crashes.
#pragma once
#include <atomic>
#include <chrono>
#include <filesystem>
#include <cstring>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <random>
#include <shared_mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "embed.hpp"
#include "filter.hpp"
#include "hnsw.hpp"
#include "text.hpp"
#include "wal.hpp"

namespace quarry {

namespace fs = std::filesystem;

struct NotFound : std::runtime_error { using std::runtime_error::runtime_error; };

struct Doc {
  std::string id;
  std::string text;
  json meta;
};

struct Config {
  std::string name;
  uint32_t dim = 384;
  Metric metric = Metric::Cosine;
  std::string embedder = "hash";  // "hash", "http" or "none"
  std::string endpoint, model;    // for "http": where the model is and its name
  int embedBatch = 64;            // for "http": the most texts sent in one call
  int M = 16;
  int efConstruction = 200;
  std::string quantisation = "none";  // "none" or "int8"

  bool quantised() const { return quantisation != "none"; }
  // Quantisation is left out when there is none, as in the settings files
  // written before there was a choice.
  json toJson() const {
    json out = {{"name", name}, {"dim", dim}, {"metric", metricName(metric)}, {"embedder", embedder},
                {"m", M}, {"ef_construction", efConstruction}};
    if (quantised()) out["quantisation"] = quantisation;
    if (embedder == "http") { out["endpoint"] = endpoint; out["model"] = model; out["embed_batch"] = embedBatch; }
    return out;
  }
};

class Collection {
 public:
  // An empty `dir` keeps everything in memory, which a quantised collection
  // cannot do: its full vectors are on disk.
  // `embeds` says which embedding endpoints may be called.
  Collection(Config cfg, std::string dir, const EmbedPolicy& embeds = {})
      : cfg_(std::move(cfg)), dir_(std::move(dir)), codes_(cfg_.dim), hnsw_(newGraph(arena_, codes_)) {
    if (cfg_.quantised() && dir_.empty())
      throw std::invalid_argument("a quantised collection keeps its full vectors on disk, so it needs a server with a data directory");
    if (cfg_.embedder == "http")
      remote_ = std::make_unique<RemoteEmbedder>(cfg_.endpoint, cfg_.model, size_t(cfg_.embedBatch), embeds,
                                                 [this](const json& v) { return readVector(v, "the vector"); });
    if (!dir_.empty()) load();
  }
  Collection(const Collection&) = delete;
  Collection& operator=(const Collection&) = delete;

  // Called when the collection is deleted. A request that was already holding
  // it can still read, but nothing more is written to files about to go.
  void close() {
    std::lock_guard writer(writeMu_);
    closed_ = true;
    std::lock_guard file(fileMu_);
    wal_.close();
  }

  // ---- replication: the log of one server is copied byte for byte by another ----

  // A place in the log, and the checksum of everything before it. Two logs that
  // agree on both are the same up to there. This needs no numbering of logs,
  // and it notices every way in which one can change behind a reader's back: a
  // compaction, an end that was lost, an older copy put back.
  struct Place { uint64_t bytes = 0; uint32_t crc = 0; };

  struct LogPart {
    bool follows = false;   // whether the log held what the reader said it had
    std::string records;    // the whole records that come next, or nothing at the end
    uint64_t logBytes = 0;  // how long the log was when they were read
  };

  // The records after `from`, about `limit` bytes of them, and at least one if
  // there is one. Only what has reached the disk is given out, so no reader has
  // a write that this server could lose by being killed. Neither searches nor
  // writes wait for it.
  LogPart logAfter(Place from, size_t limit) const {
    LogPart out;
    FileReader file;
    uint64_t fileId = 0;
    std::optional<uint32_t> known;
    {
      std::lock_guard lk(fileMu_);
      if (dir_.empty()) throw std::invalid_argument("'" + cfg_.name + "' is kept in memory and has no log to follow");
      if (!wal_.isOpen()) throw std::runtime_error("the log of '" + cfg_.name + "' is not open");
      file.open(walPath());
      out.logBytes = wal_.size();
      fileId = fileId_;
      if (const auto it = places_.find(from.bytes); it != places_.end()) known = it->second;
    }
    // From here on a compaction may replace the file; this goes on reading the
    // one it opened, whose first `logBytes` bytes never change.
    if (from.bytes > out.logBytes) return out;
    std::string buf;
    if (!known) {
      uint32_t crc = 0;
      for (uint64_t at = 0; at < from.bytes; at += buf.size()) {
        buf.resize(size_t(std::min<uint64_t>(1u << 20, from.bytes - at)));
        file.read(at, buf.data(), buf.size(), "records");
        crc = crc32(buf.data(), buf.size(), crc);
      }
      known = crc;
      remember({from.bytes, crc}, fileId);
    }
    if (*known != from.crc) return out;
    out.follows = true;
    const uint64_t left = out.logBytes - from.bytes;
    out.records.resize(size_t(std::min<uint64_t>(std::max<uint64_t>(limit, Wal::kHead), left)));
    file.read(from.bytes, out.records.data(), out.records.size(), "records");
    size_t whole = 0;
    while (out.records.size() - whole >= Wal::kHead) {
      uint32_t length = 0;
      std::memcpy(&length, out.records.data() + whole, 4);
      const uint64_t end = whole + Wal::kHead + uint64_t(length);
      if (length == 0 || length > Wal::kMaxRecord || end > left) throw std::runtime_error("the log of '" + cfg_.name + "' is damaged at byte " + std::to_string(from.bytes + whole));
      if (end > out.records.size()) {
        if (whole > 0) break;
        const size_t had = out.records.size();   // one record longer than the limit
        out.records.resize(size_t(end));
        file.read(from.bytes + had, out.records.data() + had, size_t(end) - had, "records");
      }
      whole = size_t(end);
    }
    out.records.resize(whole);
    if (whole > 0) remember({from.bytes + whole, crc32(out.records.data(), whole, from.crc)}, fileId);
    return out;
  }

  // Where this collection's own log ends.
  Place logEnd() const {
    std::lock_guard writer(writeMu_);
    refuseIfClosed();
    Place p;
    if (!fileChecksum(walPath(), p.bytes, p.crc, wal_.size())) throw std::runtime_error("cannot read " + walPath());
    return p;
  }
  uint64_t logBytes() const { return wal_.size(); }

  // Adds records read from another server's log to this one and applies them.
  // All of them are checked first and on disk before any of them shows.
  void follow(std::string_view records) {
    std::vector<std::string_view> payloads;
    for (size_t at = 0; at < records.size();) {
      uint32_t head[2] = {0, 0};
      if (records.size() - at >= Wal::kHead) std::memcpy(head, records.data() + at, Wal::kHead);
      if (head[0] == 0 || head[0] > Wal::kMaxRecord || head[0] > records.size() - at - Wal::kHead) throw std::runtime_error("a record of the primary's log arrived cut short");
      const std::string_view payload = records.substr(at + Wal::kHead, head[0]);
      if (crc32(payload.data(), payload.size()) != head[1]) throw std::runtime_error("a record of the primary's log fails its checksum");
      if (!fits(payload)) throw std::runtime_error("a record of the primary's log does not fit the settings of this collection");
      payloads.push_back(payload);
      at += Wal::kHead + head[0];
    }
    std::lock_guard writer(writeMu_);
    refuseIfClosed();
    if (!logged()) throw std::logic_error("a collection kept in memory cannot follow a log");
    uint64_t end = wal_.size();
    for (const std::string_view payload : payloads) wal_.append(payload);
    wal_.sync();
    for (const std::string_view payload : payloads) applyRecord(payload, end += Wal::kHead + payload.size(), true);
  }

  // Moves the collection's folder, on the same disk, while it is in use.
  void moveTo(const std::string& dir) {
    std::lock_guard writer(writeMu_);
    refuseIfClosed();
    auto lk = changing();
    std::lock_guard file(fileMu_);
    fs::rename(dir_, dir);
    dir_ = dir;
    wal_.moved(walPath());
  }

  const Config& config() const { return cfg_; }
  uint64_t tornBytes() const { return tornBytes_; }
  // The file that the end of a damaged log was copied to at start, or empty.
  const std::string& setAside() const { return setAside_; }
  bool loadedFromSnapshot() const { return loadedSnapshot_; }

  // Every file that the end of a damaged log was copied to, at this start or
  // an earlier one, oldest first.
  std::vector<std::string> damagedCopies() const {
    std::vector<std::pair<int, std::string>> found;
    if (dir_.empty()) return {};
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(dir_, ec)) {
      const std::string name = entry.path().filename().string();
      const std::string stem = "docs.log.damaged";
      if (name == stem) found.push_back({1, entry.path().string()});
      else if (name.rfind(stem + "-", 0) == 0 && name.size() > stem.size() + 1 && name.size() <= stem.size() + 7 &&
               std::all_of(name.begin() + long(stem.size()) + 1, name.end(), [](unsigned char ch) { return std::isdigit(ch); }))
        found.push_back({std::stoi(name.substr(stem.size() + 1)), entry.path().string()});
    }
    std::sort(found.begin(), found.end());
    std::vector<std::string> paths;
    for (auto& f : found) paths.push_back(std::move(f.second));
    return paths;
  }

  // What a log record does, without applying it: 1 and the id of the document
  // it writes, 2 and the id of the one it deletes, or 0 for anything else.
  static int describe(std::string_view payload, std::string& id) {
    Reader r{payload};
    const uint8_t op = r.u8();
    if (op != 1 && op != 2) return 0;
    id = std::string(r.str());
    return r.ok ? op : 0;
  }

  // Compacts when deleted entries are at least half of what is held, and at
  // least a thousand: below that the space is not worth making writers wait
  // for. Returns how many entries were dropped.
  size_t compactIfDue() {
    {
      auto lk = reading();
      if (closed_ || dead_ < kCompactAtLeast || dead_ < liveCount_) return 0;
    }
    return compact();
  }
  static constexpr size_t kCompactAtLeast = 1000;

  size_t count() const { auto lk = reading(); return liveCount_; }

  // Adds or replaces documents. The whole batch is validated before any of it
  // is applied, and it is on disk when this returns. Searches go on meanwhile
  // and see the documents applied so far. A document sent again exactly as it
  // is stored is left alone, so repeating an import costs neither log nor
  // graph; `unchanged` receives how many there were. Texts that a model has to
  // turn into vectors are sent to it before the collection is locked.
  size_t upsert(const json& docs, size_t* unchanged = nullptr) {
    if (!docs.is_array()) throw std::invalid_argument("'docs' must be a list");
    if (docs.size() > 10000) throw std::invalid_argument("at most 10000 documents per request");
    std::vector<Prepared> batch;
    batch.reserve(docs.size());
    for (size_t i = 0; i < docs.size(); ++i) batch.push_back(prepare(docs[i], i));
    if (remote_) embedMissing(batch);
    std::lock_guard writer(writeMu_);
    refuseIfClosed();
    const size_t sent = batch.size();
    std::unordered_set<std::string_view> replaced;   // an id seen earlier in the batch no longer has its stored value
    std::vector<uint8_t> same(sent, 0);
    for (size_t i = 0; i < sent; ++i) {
      same[i] = !replaced.count(batch[i].doc.id) && isStored(batch[i]);
      if (!same[i]) replaced.insert(batch[i].doc.id);
    }
    std::vector<Prepared> changed;
    for (size_t i = 0; i < sent; ++i) if (!same[i]) changed.push_back(std::move(batch[i]));
    batch = std::move(changed);
    if (unchanged) *unchanged = sent - batch.size();
    apply(batch);
    return sent;
  }

  // Changes some of a document's metadata and leaves its text, its vector and
  // the rest as they are: a field in `patch` replaces the one stored, and null
  // takes it out (JSON Merge Patch, RFC 7396). Reading and writing are one step,
  // so changes to different fields made at once all last. Returns the document
  // as it now is, or nothing if there is none with this id.
  std::optional<json> patchMeta(const std::string& id, const json& patch) {
    if (!patch.is_object()) throw std::invalid_argument("'meta' must be an object");
    std::lock_guard writer(writeMu_);
    refuseIfClosed();
    const auto it = idmap_.find(id);
    if (it == idmap_.end()) return std::nullopt;
    Prepared p;
    p.doc = docs_[it->second];
    p.doc.meta.merge_patch(patch);
    p.meta = p.doc.meta.dump();
    if (p.meta.size() > (1u << 20)) throw std::invalid_argument("'meta' would be longer than 1 MB");
    p.vec = fullVector(it->second);
    if (!isStored(p)) {
      std::vector<Prepared> one;
      one.push_back(std::move(p));
      apply(one);
    }
    return document(idmap_.at(id), false);
  }

  bool remove(const std::string& id) {
    std::lock_guard writer(writeMu_);
    refuseIfClosed();
    if (!idmap_.count(id)) return false;
    if (logged()) { Writer w; w.u8(2); w.str(id); wal_.append(w.buf); wal_.sync(); }
    const Words old = wordsOf(id);
    auto lk = changing();
    removeDoc(id, old);
    ++version_;
    return true;
  }

  // Deletes every document whose id is in `ids` (a list), or every one that
  // passes `filter`, whichever is not null. Returns how many there were. All of
  // the deletions are on disk before any of them shows.
  size_t removeMany(const json& ids, const json& filter) {
    if (ids.is_null() == filter.is_null()) throw std::invalid_argument("send either 'ids' or 'filter'");
    std::unordered_set<std::string> wanted;
    const Filter f = Filter::parse(filter);
    if (filter.is_null()) {
      if (!ids.is_array()) throw std::invalid_argument("'ids' must be a list");
      for (const json& id : ids) wanted.insert(idOf(id, "'ids'"));
    } else if (f.empty()) {
      throw std::invalid_argument("'filter' is empty, which would delete every document; delete the collection instead");
    }
    std::lock_guard writer(writeMu_);
    refuseIfClosed();
    std::vector<std::string> gone;
    if (filter.is_null()) {
      for (const std::string& id : wanted) if (idmap_.count(id)) gone.push_back(id);
    } else {
      for (size_t i = 0; i < docs_.size(); ++i) if (live_[i] && f.matches(docs_[i].meta)) gone.push_back(docs_[i].id);
    }
    if (logged()) {
      for (const std::string& id : gone) { Writer w; w.u8(2); w.str(id); wal_.append(w.buf); }
      wal_.sync();
    }
    for (const std::string& id : gone) {
      const Words old = wordsOf(id);
      auto lk = changing();
      removeDoc(id, old);
      ++version_;
    }
    return gone.size();
  }

  std::optional<json> get(const std::string& id, bool withVector = false) const {
    auto lk = reading();
    auto it = idmap_.find(id);
    if (it == idmap_.end()) return std::nullopt;
    return document(it->second, withVector);
  }

  // Up to `limit` documents in order of id, starting after `after`. `next` is
  // what to pass as `after` for the page that follows, or null at the end. The
  // order does not depend on when documents were written, so a walk over all
  // pages meets every document that is there throughout, exactly once.
  json list(const std::string& after, size_t limit, bool withVectors) const {
    auto lk = reading();
    limit = std::clamp<size_t>(limit, 1, 1000);
    // The smallest ids past `after`, with one spare to tell whether more follow.
    std::vector<std::pair<std::string_view, uint32_t>> page;
    for (const auto& [id, iid] : idmap_) {
      if (id <= after) continue;
      if (page.size() > limit) {
        if (page.front().first <= id) continue;
        std::pop_heap(page.begin(), page.end());
        page.pop_back();
      }
      page.emplace_back(id, iid);
      std::push_heap(page.begin(), page.end());
    }
    std::sort_heap(page.begin(), page.end());
    json out = {{"docs", json::array()}, {"total", liveCount_}, {"next", nullptr}};
    size_t bytes = 0;
    for (size_t i = 0; i < page.size(); ++i) {
      if (i == limit || bytes > (16u << 20)) { out["next"] = std::string(page[i - 1].first); break; }
      const Doc& d = docs_[page[i].second];
      bytes += d.text.size() + d.meta.dump().size() + (withVectors ? size_t(cfg_.dim) * 12 : 0);
      out["docs"].push_back(document(page[i].second, withVectors));
    }
    return out;
  }

  json search(const json& req) const {
    auto t0 = std::chrono::steady_clock::now();
    if (!req.is_object()) throw std::invalid_argument("search request must be an object");
    refuseUnknown(req, "a search", {"text", "vector", "k", "mode", "alpha", "ef", "filter", "exact", "explain", "offset", "like", "fields"});
    std::string text;
    if (req.contains("text") && !req["text"].is_null()) {
      if (!req["text"].is_string()) throw std::invalid_argument("'text' must be a string");
      text = req["text"].get<std::string>();
    }
    bool hasVec = req.contains("vector") && !req["vector"].is_null();
    // "like" asks for documents near one that is stored, leaving that one out.
    std::string like;
    if (req.contains("like") && !req["like"].is_null()) {
      if (hasVec) throw std::invalid_argument("send 'like' or 'vector', not both");
      like = idOf(req["like"], "'like'");
      hasVec = true;
    }
    const bool byLike = req.contains("like") && !req["like"].is_null();
    size_t k = size_t(std::clamp<long long>(intField(req, "k", 10), 1, 200));
    const bool paged = req.contains("offset") && !req["offset"].is_null();
    const long long offsetAsked = intField(req, "offset", 0);
    if (offsetAsked < 0 || offsetAsked > (long long)(kPagedDepth - k))
      throw std::invalid_argument("'offset' must be from 0 to " + std::to_string(kPagedDepth - k) + ": paging reaches the first " + std::to_string(kPagedDepth) + " results");
    const size_t offset = size_t(offsetAsked);
    double alpha = 0.5;
    if (req.contains("alpha") && !req["alpha"].is_null()) {
      if (!req["alpha"].is_number()) throw std::invalid_argument("'alpha' must be a number from 0 to 1");
      alpha = std::clamp(req["alpha"].get<double>(), 0.0, 1.0);
    }
    Filter filter = Filter::parse(req.contains("filter") ? req["filter"] : json());
    bool wantExact = false;
    if (req.contains("exact") && !req["exact"].is_null()) {
      if (!req["exact"].is_boolean()) throw std::invalid_argument("'exact' must be true or false");
      wantExact = req["exact"].get<bool>();
    }
    bool explain = false;
    if (req.contains("explain") && !req["explain"].is_null()) {
      if (!req["explain"].is_boolean()) throw std::invalid_argument("'explain' must be true or false");
      explain = req["explain"].get<bool>();
    }
    // What each hit carries of its document. Long texts make up most of an
    // answer, and a caller that keeps its own copy has no use for them.
    bool withText = true, withMeta = true, withVector = false;
    if (req.contains("fields") && !req["fields"].is_null()) {
      withText = withMeta = false;
      if (!req["fields"].is_array()) throw std::invalid_argument("'fields' must be a list");
      for (const json& f : req["fields"]) {
        if (f == "text") withText = true;
        else if (f == "meta") withMeta = true;
        else if (f == "vector") withVector = true;
        else throw std::invalid_argument("'fields' may hold text, meta and vector");
      }
    }
    std::string mode = "auto";
    if (req.contains("mode") && !req["mode"].is_null()) {
      if (!req["mode"].is_string()) throw std::invalid_argument("'mode' must be a string");
      mode = req["mode"].get<std::string>();
    }
    bool canVector = hasVec || (!text.empty() && cfg_.embedder != "none");
    bool canKeyword = !text.empty();
    if (mode == "auto") {
      if (canVector && canKeyword) mode = "hybrid";
      else if (canVector) mode = "vector";
      else if (canKeyword) mode = "keyword";
      else throw std::invalid_argument("search needs 'text', 'vector' or 'like'");
    } else if (mode == "vector") {
      if (!canVector) throw std::invalid_argument(text.empty() ? "vector search needs 'vector' or 'text'"
                                                               : "this collection has no embedder: send 'vector'");
    } else if (mode == "keyword") {
      if (!canKeyword) throw std::invalid_argument("keyword search needs 'text'");
    } else if (mode == "hybrid") {
      if (!canVector || !canKeyword) throw std::invalid_argument("hybrid search needs 'text', plus 'vector' when the collection has no embedder");
    } else {
      throw std::invalid_argument("'mode' must be vector, keyword, hybrid or auto");
    }
    bool useVector = mode != "keyword", useKeyword = mode != "vector";

    std::vector<float> q;
    std::optional<long long> embedUs;
    if (useVector) {
      if (byLike) {}   // copied below, with the collection locked
      else if (hasVec) q = readVector(req["vector"], "vector");
      else if (remote_) {
        if (blank(text)) throw std::invalid_argument("'text' is blank");
        const auto asked = std::chrono::steady_clock::now();
        q = std::move(remote_->embed({text}).front());
        embedUs = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - asked).count();
      } else {
        q.resize(cfg_.dim);
        if (!hashEmbed(text, q.data(), cfg_.dim)) throw std::invalid_argument("'text' has no searchable words");
      }
    }

    auto lk = reading();
    const size_t n = docs_.size();
    uint32_t itself = UINT32_MAX;
    if (byLike) {
      const auto it = idmap_.find(like);
      if (it == idmap_.end()) throw NotFound("no document with id '" + like + "'");
      itself = it->second;
      if (useVector) q = fullVector(itself);
    }
    const std::vector<uint8_t>* allow = nullptr;
    std::shared_ptr<const Kept> kept;
    size_t matched = liveCount_;
    if (!filter.empty()) {
      kept = evaluate(filter, req["filter"].dump(-1, ' ', false, json::error_handler_t::replace));
      matched = kept->count;
      allow = &kept->bitmap;
    } else if (dead_ > 0) {
      allow = &live_;
    }

    // Every page is cut from the same ranking. Fetching more for later pages
    // would reorder a hybrid ranking, so hits would be repeated or missed.
    const size_t fetch = paged ? kPagedDepth : mode == "hybrid" ? std::max<size_t>(k * 5, 50) : k;
    size_t ef = size_t(std::clamp<long long>(intField(req, "ef", (long long)std::max<size_t>(64, fetch)), 1, 4000));
    // The graph cannot return more candidates than it keeps, so the effort is
    // never below the number asked of it. The response reports what was used.
    ef = std::max(ef, fetch);
    std::string plan = "none";
    std::vector<Hnsw::Cand> vhits;
    std::vector<Bm25::Hit> khits;
    size_t measured = 0;   // keyword hits the graph walked past that are in the vector list all the same
    std::vector<std::string> terms;
    if (useKeyword) terms = tokenize(text);
    // A filter that keeps only a sliver of the collection is answered by
    // scanning the survivors: that is both exact and cheaper than walking
    // a graph where almost every node is rejected.
    const size_t exactLimit = std::max<size_t>(2000, n / 20);
    if (matched > 0) {
      // One more than needed when the document asked about will be taken out.
      const size_t want = fetch + (byLike ? 1 : 0);
      auto leaveOut = [&](auto& list) {
        if (byLike) list.erase(std::remove_if(list.begin(), list.end(), [&](const auto& h) { return h.second == itself; }), list.end());
        if (list.size() > fetch) list.resize(fetch);
      };
      if (useVector) {
        bool exact = wantExact || (!filter.empty() && matched <= exactLimit);
        if (exact) { vhits = exactScan(q.data(), want, allow); plan = "exact"; }
        else { vhits = graphSearch(q.data(), want, std::max(ef, want), allow); plan = "graph"; }
        leaveOut(vhits);
      }
      if (useKeyword) { khits = bm25_.search(terms, want, allow); leaveOut(khits); }
      if (!useVector) plan = "keyword";
      // The walk through the graph is approximate, and fusion reads a document
      // missing from the vector list as one that is far from the query. A
      // document the keyword list found is at hand, so it is measured and takes
      // the place its distance earns among the candidates. The list stays as
      // long as it was, and what the walk found is only ever pushed down by
      // something nearer.
      if (useVector && useKeyword && plan == "graph") {
        std::unordered_set<uint32_t> walked;
        for (const Hnsw::Cand& c : vhits) walked.insert(c.second);
        std::vector<float> scratch;
        for (const Bm25::Hit& h : khits)
          if (!walked.count(h.second)) vhits.push_back({distance(cfg_.metric, q.data(), full(h.second, scratch), cfg_.dim), h.second});
        std::sort(vhits.begin(), vhits.end());
        if (vhits.size() > fetch) vhits.resize(fetch);
        for (const Hnsw::Cand& c : vhits) measured += !walked.count(c.second);
      }
    }

    // A hybrid score is the sum of two parts, one from each list, and is kept
    // as those parts so an explanation reports the numbers that ranked the hit.
    struct Row {
      uint32_t iid; double score;
      int vrank = 0; float vdist = 0, vsim = 0; double vpart = 0;
      int krank = 0; float kscore = 0; double kpart = 0;
    };
    std::unordered_map<uint32_t, Row> rows;
    for (size_t i = 0; i < vhits.size(); ++i) {
      Row& r = rows[vhits[i].second];
      r.iid = vhits[i].second; r.vrank = int(i) + 1; r.vdist = vhits[i].first; r.vsim = similarity(cfg_.metric, vhits[i].first);
    }
    for (size_t i = 0; i < khits.size(); ++i) {
      Row& r = rows[khits[i].second];
      r.iid = khits[i].second; r.krank = int(i) + 1; r.kscore = khits[i].first;
    }
    std::vector<Row> ranked;
    ranked.reserve(rows.size());
    for (auto& [iid, r] : rows) {
      if (mode == "vector") r.score = r.vsim;
      else if (mode == "keyword") r.score = r.kscore;
      else {
        r.vpart = alpha * reciprocalRank(r.vrank);
        r.kpart = (1.0 - alpha) * reciprocalRank(r.krank);
        r.score = r.vpart + r.kpart;
      }
      ranked.push_back(r);
    }
    // With one list its own order stands. Different distances can round to the
    // same similarity, so sorting by the score shown would shuffle close hits.
    std::sort(ranked.begin(), ranked.end(), [&mode](const Row& a, const Row& b) {
      if (mode == "vector") return a.vrank < b.vrank;
      if (mode == "keyword") return a.krank < b.krank;
      return a.score != b.score ? a.score > b.score : a.iid < b.iid;
    });
    ranked.erase(ranked.begin(), ranked.begin() + std::ptrdiff_t(std::min(offset, ranked.size())));
    if (ranked.size() > k) ranked.resize(k);

    const std::shared_ptr<const Basis> basis = currentBasis();
    json hits = json::array();
    std::vector<float> scratch;
    for (const Row& r : ranked) {
      const Doc& d = docs_[r.iid];
      json h = {{"id", d.id}, {"score", r.score}};
      if (withText) h["text"] = d.text;
      if (withMeta) h["meta"] = d.meta;
      if (withVector) h["values"] = fullVector(r.iid);
      h["vector"] = r.vrank ? json{{"rank", r.vrank}, {"similarity", r.vsim}} : json();
      h["keyword"] = r.krank ? json{{"rank", r.krank}, {"score", r.kscore}} : json();
      if (basis) { auto xy = project(*basis, near(r.iid, scratch)); h["xy"] = {xy.first, xy.second}; }
      if (explain) {
        json e = {{"score", r.score}};
        std::string byVector, byKeyword;
        if (useVector) {
          // A hit that only the keyword list found is still measured against
          // the query, so the panel can say how far outside the list it fell.
          const float dist = r.vrank ? r.vdist : distance(cfg_.metric, q.data(), full(r.iid, scratch), cfg_.dim);
          e["vector"] = {{"rank", r.vrank ? json(r.vrank) : json()}, {"distance", dist},
                         {"similarity", r.vrank ? r.vsim : similarity(cfg_.metric, dist)},
                         {"metric", metricName(cfg_.metric)}, {"candidates", vhits.size()}};
          byVector = r.vrank ? "ranked " + ordinal(r.vrank) + " by vector similarity"
                             : "outside the top " + std::to_string(vhits.size()) + " by vector similarity";
        }
        if (useKeyword) {
          const Bm25::Explanation x = bm25_.explain(terms, r.iid);
          json parts = json::array();
          size_t found = 0;
          for (const Bm25::TermPart& t : x.terms) {
            if (t.tf) ++found;
            parts.push_back({{"term", t.term}, {"tf", t.tf}, {"df", t.df}, {"idf", t.idf},
                             {"tf_weight", t.tfWeight}, {"score", t.score}});
          }
          e["keyword"] = {{"rank", r.krank ? json(r.krank) : json()}, {"score", r.krank ? r.kscore : x.score},
                          {"length", x.length}, {"average_length", x.averageLength}, {"length_norm", x.lengthNorm},
                          {"documents", x.documents}, {"matched_terms", found}, {"candidates", khits.size()},
                          {"terms", std::move(parts)}};
          byKeyword = r.krank ? ordinal(r.krank) + " by keywords"
                    : found ? "outside the top " + std::to_string(khits.size()) + " by keywords"
                            : "contains none of the query words";
          if (!useVector)
            byKeyword = "ranked " + byKeyword + ", containing " + std::to_string(found) + " of " +
                        std::to_string(x.terms.size()) + " query word" + (x.terms.size() == 1 ? "" : "s");
        }
        if (useVector && useKeyword) {
          e["fusion"] = {{"method", "reciprocal rank"}, {"rank_constant", 60}, {"scale", 61}, {"alpha", alpha},
                         {"vector", {{"rank", r.vrank ? json(r.vrank) : json()}, {"reciprocal", reciprocalRank(r.vrank)},
                                     {"weight", alpha}, {"contribution", r.vpart}}},
                         {"keyword", {{"rank", r.krank ? json(r.krank) : json()}, {"reciprocal", reciprocalRank(r.krank)},
                                      {"weight", 1.0 - alpha}, {"contribution", r.kpart}}}};
          e["summary"] = byVector + ", " + byKeyword;
        } else {
          e["summary"] = useVector ? byVector : byKeyword;
        }
        h["explain"] = std::move(e);
      }
      hits.push_back(std::move(h));
    }
    json out = {{"hits", std::move(hits)}, {"mode", mode}, {"plan", plan}, {"k", k},
                {"matched", matched}, {"total", liveCount_}};
    if (useVector) out["ef"] = ef;
    if (embedUs) out["embed_us"] = *embedUs;   // the part of took_us spent on turning the text into a vector
    if (paged) out["offset"] = offset;
    if (explain) {
      const std::string keeps = "the filter keeps " + std::to_string(matched) + " of " + std::to_string(liveCount_) + " documents";
      const std::string limit = "the " + std::to_string(exactLimit) + " an exact scan is used for";
      std::string reason;
      if (matched == 0) reason = "no document passes the filter, so nothing was searched";
      else if (plan == "keyword") reason = filter.empty() ? "keyword mode reads the word index only"
                                                          : "keyword mode reads the word index only; " + keeps;
      else if (plan == "exact" && wantExact) reason = "'exact' was set, so the query was compared with every document" + std::string(filter.empty() ? "" : " that passes the filter");
      else if (plan == "exact") reason = keeps + ", within " + limit + ", so the query was compared with each of them";
      else if (!filter.empty()) reason = keeps + ", more than " + limit + ", so the filter was applied inside the graph search";
      else reason = "no filter, so the graph was searched at effort " + std::to_string(ef);
      json x = {{"plan", plan}, {"reason", reason}, {"filtered", !filter.empty()}, {"matched", matched},
                {"total", liveCount_}, {"exact_limit", exactLimit}, {"candidates", fetch}};
      if (useKeyword) x["bm25"] = {{"k1", Bm25::k1}, {"b", Bm25::b}};
      if (useVector && useKeyword && plan == "graph") x["measured_from_keywords"] = measured;
      out["explain"] = std::move(x);
    }
    if (basis && useVector) { auto xy = project(*basis, q.data()); out["query_xy"] = {xy.first, xy.second}; }
    out["took_us"] = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
    return out;
  }

  json stats() const {
    auto lk = reading();
    Hnsw::Stats hs = hnsw_.stats();
    json levels = json::array();
    for (size_t i = 0; i < hs.perLevel.size(); ++i) levels.push_back({{"level", i}, {"nodes", hs.perLevel[i]}});
    size_t textBytes = 0;
    for (const Doc& d : docs_) textBytes += d.text.size();
    json out = cfg_.toJson();
    out["count"] = liveCount_;
    out["deleted"] = dead_;
    out["levels"] = levels;
    out["max_level"] = hs.maxLevel;
    out["avg_degree"] = hs.avgDegree;
    out["degree_hist"] = hs.degreeHist;
    out["repeated_vectors"] = hs.copies;   // entries whose vector is exactly that of an earlier one
    out["quantisation"] = cfg_.quantisation;
    out["vector_bytes"] = vectorBytes();
    out["full_vector_bytes"] = docs_.size() * cfg_.dim * sizeof(float);   // what they take, or would take, as 32-bit floats
    out["graph_bytes"] = hs.linkBytes;
    out["text_bytes"] = textBytes;
    out["terms"] = bm25_.terms();
    out["log_bytes"] = wal_.size();
    out["graph_nodes"] = hs.nodes;   // live documents plus deleted entries still in the graph
    const uint64_t graphFile = dir_.empty() ? 0 : fileSize(snapshotPath());
    out["graph_file_bytes"] = graphFile;
    out["disk_bytes"] = dir_.empty() ? 0 : wal_.size() + graphFile + fileSize(dir_ + "/config.json");
    if (remote_) out["embedding"] = remote_->stats();
    out["persistent"] = !dir_.empty();
    out["recovered_from_snapshot"] = loadedSnapshot_;
    out["torn_bytes_dropped"] = tornBytes_;
    out["damaged_log_copy"] = setAside_.empty() ? json() : json(fs::path(setAside_).filename().string());
    json copies = json::array();
    for (const std::string& path : damagedCopies()) copies.push_back(fs::path(path).filename().string());
    out["damaged_log_copies"] = std::move(copies);
    return out;
  }

  // Measures the graph against an exact scan on this collection's own data.
  json bench(const json& req) const {
    if (!req.is_object()) throw std::invalid_argument("a benchmark request must be an object");
    refuseUnknown(req, "a benchmark", {"queries", "k", "efs"});
    size_t queries = size_t(std::clamp<long long>(intField(req, "queries", 200), 10, 2000));
    size_t k = size_t(std::clamp<long long>(intField(req, "k", 10), 1, 100));
    std::vector<size_t> efs = {8, 16, 32, 64, 128, 256};
    if (req.contains("efs") && !req["efs"].is_null()) {
      if (!req["efs"].is_array() || req["efs"].empty() || req["efs"].size() > 12) throw std::invalid_argument("'efs' must be a list of 1 to 12 numbers");
      efs.clear();
      for (const json& e : req["efs"]) {
        if (!e.is_number_integer()) throw std::invalid_argument("'efs' must be a list of whole numbers");
        efs.push_back(size_t(std::clamp<long long>(wholeNumber(e), 1, 4000)));
      }
    }
    // Writes wait until it is done, and wait here rather than at the lock that
    // searches use: one queued there for seconds would hold up every search.
    std::lock_guard writer(writeMu_);
    if (liveCount_ < k + 1) throw std::invalid_argument("the collection needs more than " + std::to_string(k) + " documents to benchmark");
    std::vector<uint32_t> liveIds;
    liveIds.reserve(liveCount_);
    for (uint32_t i = 0; i < docs_.size(); ++i) if (live_[i]) liveIds.push_back(i);
    const std::vector<uint8_t>* allow = dead_ > 0 ? &live_ : nullptr;

    // Each query is a stored vector moved by noise half as long as the vector
    // itself: near real data, as real queries are, but not on top of a document.
    std::mt19937_64 rng(0xbe9c4);
    float scale = 0;
    std::vector<float> scratch;
    for (size_t i = 0; i < 32; ++i) { const float* v = full(liveIds[rng() % liveIds.size()], scratch); scale += std::sqrt(dot(v, v, cfg_.dim)); }
    scale /= 32.0f;
    std::normal_distribution<float> noise(0.0f, 0.5f * scale / std::sqrt(float(cfg_.dim)));
    std::vector<float> qs(queries * cfg_.dim);
    for (size_t i = 0; i < queries; ++i) {
      const float* src = full(liveIds[rng() % liveIds.size()], scratch);
      float* dst = qs.data() + i * cfg_.dim;
      for (size_t j = 0; j < cfg_.dim; ++j) dst[j] = src[j] + noise(rng);
      if (cfg_.metric == Metric::Cosine) normalize(dst, cfg_.dim);
    }
    using clock = std::chrono::steady_clock;
    auto micros = [](clock::time_point a, clock::time_point b) {
      return double(std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count()) / 1000.0;
    };
    auto summarise = [](std::vector<double>& t) {
      std::sort(t.begin(), t.end());
      double sum = 0; for (double x : t) sum += x;
      return json{{"p50_us", t[t.size() / 2]}, {"p95_us", t[std::min(t.size() - 1, t.size() * 95 / 100)]},
                  {"mean_us", sum / double(t.size())}, {"qps", sum > 0 ? 1e6 * double(t.size()) / sum : 0.0}};
    };
    std::vector<std::vector<uint32_t>> truth(queries);
    std::vector<double> times(queries);
    for (size_t i = 0; i < queries; ++i) {
      auto a = clock::now();
      auto hits = exactScan(qs.data() + i * cfg_.dim, k, allow);
      times[i] = micros(a, clock::now());
      for (auto& h : hits) truth[i].push_back(h.second);
      std::sort(truth[i].begin(), truth[i].end());
    }
    auto found = [&truth](size_t i, const std::vector<Hnsw::Cand>& hits) {
      size_t n = 0;
      for (const auto& h : hits) n += std::binary_search(truth[i].begin(), truth[i].end(), h.second) ? 1 : 0;
      return n;
    };
    json out = {{"queries", queries}, {"k", k}, {"count", liveCount_}, {"dim", cfg_.dim}, {"quantisation", cfg_.quantisation},
                {"vector_bytes", vectorBytes()}, {"full_vector_bytes", docs_.size() * cfg_.dim * sizeof(float)}};
    out["exact"] = summarise(times);
    size_t wanted = 0;
    for (const auto& t : truth) wanted += t.size();
    auto share = [&wanted](size_t n) { return wanted ? double(n) / double(wanted) : 0.0; };
    json runs = json::array();
    for (size_t ef : efs) {
      size_t right = 0;
      for (size_t i = 0; i < queries; ++i) {
        auto a = clock::now();
        auto hits = graphSearch(qs.data() + i * cfg_.dim, k, ef, allow);
        times[i] = micros(a, clock::now());
        right += found(i, hits);
      }
      json r = summarise(times);
      r["ef"] = ef;
      r["recall"] = share(right);
      // The same graph walked by full vectors, which are read from disk one at
      // a time: what quantisation costs in accuracy, without loading them all.
      if (cfg_.quantised()) {
        size_t unquantised = 0;
        for (size_t i = 0; i < queries; ++i) unquantised += found(i, graphSearch(qs.data() + i * cfg_.dim, k, ef, allow, true));
        r["recall_unquantised"] = share(unquantised);
      }
      runs.push_back(std::move(r));
    }
    out["runs"] = std::move(runs);
    return out;
  }

  // Values seen in metadata, for building filter controls.
  json facets() const {
    auto lk = reading();
    struct Field { size_t strings = 0, numbers = 0, bools = 0; double lo = 0, hi = 0; std::unordered_map<std::string, size_t> values; bool overflow = false; };
    std::map<std::string, Field> fields;
    std::unordered_set<std::string_view> listed;   // values already met in one list
    for (size_t i = 0; i < docs_.size(); ++i) {
      if (!live_[i] || !docs_[i].meta.is_object()) continue;
      for (auto it = docs_[i].meta.begin(); it != docs_[i].meta.end(); ++it) {
        Field& f = fields[it.key()];
        const json& v = it.value();
        auto text = [&f](const std::string& value) {
          ++f.strings;
          if (f.values.size() < 500 || f.values.count(value)) ++f.values[value];
          else f.overflow = true;
        };
        if (v.is_string()) {
          text(v.get_ref<const std::string&>());
        } else if (v.is_array()) {
          // A list of tags: each one is a value a filter on this field can match.
          // Listed twice, it is still one document.
          listed.clear();
          for (const json& x : v)
            if (x.is_string() && listed.insert(x.get_ref<const std::string&>()).second) text(x.get_ref<const std::string&>());
        } else if (v.is_number()) {
          double x = v.get<double>();
          if (f.numbers == 0) f.lo = f.hi = x; else { f.lo = std::min(f.lo, x); f.hi = std::max(f.hi, x); }
          ++f.numbers;
        } else if (v.is_boolean()) {
          ++f.bools;
          ++f.values[v.get<bool>() ? "true" : "false"];
        }
      }
    }
    json out = json::object();
    for (auto& [name, f] : fields) {
      if (f.numbers >= f.strings && f.numbers >= f.bools && f.numbers > 0) {
        out[name] = {{"type", "number"}, {"min", f.lo}, {"max", f.hi}};
      } else if (f.strings > 0 || f.bools > 0) {
        std::vector<std::pair<std::string, size_t>> vals(f.values.begin(), f.values.end());
        std::sort(vals.begin(), vals.end(), [](auto& a, auto& b) { return a.second != b.second ? a.second > b.second : a.first < b.first; });
        json list = json::array();
        for (size_t i = 0; i < vals.size() && i < 40; ++i) list.push_back({{"value", vals[i].first}, {"count", vals[i].second}});
        out[name] = {{"type", f.bools > f.strings ? "boolean" : "string"}, {"distinct", vals.size()},
                     {"more", f.overflow || vals.size() > 40}, {"values", list}};
      }
    }
    return out;
  }

  // A two-dimensional picture of the collection: a sample of vectors projected
  // onto their two directions of greatest spread (principal components).
  json map(size_t limit) const {
    auto lk = reading();
    limit = std::clamp<size_t>(limit, 10, 5000);
    json out = {{"points", json::array()}, {"group_field", nullptr}, {"groups", json::array()}};
    if (liveCount_ < 3) return out;
    const std::shared_ptr<const Basis> basis = ensureBasis();
    std::vector<uint32_t> sample = sampleLive(limit);
    // Colour by the text field with the fewest distinct values (between 2 and 16).
    std::map<std::string, std::unordered_map<std::string, size_t>> seen;
    for (uint32_t i : sample) {
      if (!docs_[i].meta.is_object()) continue;
      for (auto it = docs_[i].meta.begin(); it != docs_[i].meta.end(); ++it)
        if (it.value().is_string()) { auto& m = seen[it.key()]; if (m.size() <= 16) ++m[it.value().get<std::string>()]; }
    }
    std::string field;
    size_t best = 0;
    for (auto& [name, vals] : seen)
      if (vals.size() >= 2 && vals.size() <= 16 && (field.empty() || vals.size() < best)) { field = name; best = vals.size(); }
    std::vector<std::string> groups;
    if (!field.empty()) {
      for (auto& [v, c] : seen[field]) groups.push_back(v);
      std::sort(groups.begin(), groups.end());
      out["group_field"] = field;
      out["groups"] = groups;
    }
    std::vector<float> scratch;
    for (uint32_t i : sample) {
      auto xy = project(*basis, near(i, scratch));
      int g = -1;
      if (!field.empty() && docs_[i].meta.is_object()) {
        auto it = docs_[i].meta.find(field);
        if (it != docs_[i].meta.end() && it->is_string()) {
          auto pos = std::lower_bound(groups.begin(), groups.end(), it->get_ref<const std::string&>());
          if (pos != groups.end() && *pos == it->get_ref<const std::string&>()) g = int(pos - groups.begin());
        }
      }
      out["points"].push_back({{"id", docs_[i].id}, {"x", xy.first}, {"y", xy.second}, {"g", g}});
    }
    return out;
  }

  // Checks the collection against itself and against its files, changing
  // nothing: the tables in memory, every vector, a walk of the whole graph, the
  // keyword statistics, every record checksum in the log, and the saved graph.
  // Searches go on while it runs; writes wait.
  json verify() const {
    const auto t0 = std::chrono::steady_clock::now();
    std::lock_guard writer(writeMu_);
    refuseIfClosed();
    json checks = json::array();
    bool failed = false, warned = false;
    auto note = [&](const char* name, const char* status, const std::string& detail) {
      checks.push_back({{"name", name}, {"status", status}, {"detail", detail}});
      if (std::string(status) == "fail") failed = true;
      if (std::string(status) == "warn") warned = true;
    };
    auto plural = [](uint64_t n, const char* one, const char* many) { return std::to_string(n) + " " + (n == 1 ? one : many); };
    const size_t n = docs_.size();

    // The tables that describe each stored document must agree with each other.
    {
      std::string problem;
      size_t liveSeen = 0;
      for (uint8_t l : live_) liveSeen += l ? 1 : 0;
      if (live_.size() != n || (cfg_.quantised() ? codes_.size() != n || where_.size() != n : arena_.size() != n * size_t(cfg_.dim))) problem = "the document, vector and deletion tables have different lengths";
      else if (liveSeen != liveCount_ || liveCount_ + dead_ != n) problem = "the count of live documents does not match the deletion table";
      else if (idmap_.size() != liveCount_) problem = "the id table has " + std::to_string(idmap_.size()) + " entries for " + std::to_string(liveCount_) + " live documents";
      else for (const auto& [id, iid] : idmap_)
        if (iid >= n || !live_[iid] || docs_[iid].id != id) { problem = "the id table points '" + id + "' at the wrong entry"; break; }
      note("Documents", problem.empty() ? "ok" : "fail", problem.empty()
        ? plural(liveCount_, "document", "documents") + " and " + plural(dead_, "deleted entry", "deleted entries") + "; every id leads to its own live document"
        : problem);
      if (!problem.empty()) return finishVerify(std::move(checks), "fail", t0);
    }

    // Every stored number must be finite, and of length one where the metric assumes it.
    {
      size_t notFinite = 0, notUnit = 0, notCoded = 0;
      std::string unreadable;
      std::vector<float> scratch;
      std::vector<int8_t> code(cfg_.dim);
      for (size_t i = 0; i < n; ++i) {
        const float* v = nullptr;
        try { v = full(uint32_t(i), scratch); } catch (const std::exception& e) { unreadable = e.what(); break; }
        bool finite = true;
        for (size_t j = 0; j < cfg_.dim; ++j) finite = finite && std::isfinite(v[j]);
        if (!finite) { ++notFinite; continue; }
        if (cfg_.metric == Metric::Cosine && std::fabs(dot(v, v, cfg_.dim) - 1.0f) > 1e-3f) { ++notUnit; continue; }
        if (!cfg_.quantised()) continue;
        const Code c = codes_[uint32_t(i)];
        if (quantise(v, code.data(), cfg_.dim) != c.scale || std::memcmp(code.data(), c.v, cfg_.dim) != 0) ++notCoded;
      }
      const std::string shape = plural(n, "vector", "vectors") + " of " + std::to_string(cfg_.dim) + " dimensions";
      if (!unreadable.empty()) note("Vectors", "fail", unreadable);
      else if (notFinite) note("Vectors", "fail", plural(notFinite, "vector holds", "vectors hold") + " a value that is not a finite number");
      else if (notUnit) note("Vectors", "fail", plural(notUnit, "vector is", "vectors are") + " not of length one, which cosine distance assumes");
      else if (notCoded) note("Vectors", "fail", "the 8-bit " + plural(notCoded, "copy in memory does", "copies in memory do") + " not match the full vector on disk");
      else note("Vectors", "ok", shape + ", all finite" + (cfg_.metric == Metric::Cosine ? " and of length one" : "") +
                                 (cfg_.quantised() ? "; each on disk matches its 8-bit copy in memory" : ""));
    }

    // Walk the whole graph.
    {
      const Hnsw::Health h = hnsw_.check();
      if (!h.ok) note("Graph", "fail", h.problem);
      else if (hnsw_.size() != n) note("Graph", "fail", "the graph has " + std::to_string(hnsw_.size()) + " nodes for " + std::to_string(n) + " stored entries");
      else if (h.reachable < n)
        note("Graph", "warn", std::to_string(n - h.reachable) + " of " + plural(n, "node", "nodes") + " cannot be reached from the entry point along base-layer links; compaction rebuilds the graph");
      else note("Graph", "ok", plural(n, "node", "nodes") + " and " + plural(h.links, "link", "links") + " walked: every link is valid and every node can be reached from the entry point");
    }

    // The keyword statistics must be those of the live documents.
    {
      uint64_t words = 0;
      uint32_t withText = 0;
      for (size_t i = 0; i < n; ++i) {
        if (!live_[i]) continue;
        const size_t len = tokenize(docs_[i].text).size();
        words += len;
        withText += len ? 1 : 0;
      }
      if (withText != bm25_.documents() || words != bm25_.totalLength())
        note("Keyword index", "fail", "it counts " + std::to_string(bm25_.documents()) + " texts and " + std::to_string(bm25_.totalLength()) +
             " words, but the live documents hold " + std::to_string(withText) + " and " + std::to_string(words));
      else note("Keyword index", "ok", plural(bm25_.terms(), "distinct word", "distinct words") + " across " + plural(withText, "text", "texts") + "; word counts match the live documents");
    }

    if (dir_.empty()) {
      note("Files", "ok", "this collection is kept in memory and has no files");
      return finishVerify(std::move(checks), failed ? "fail" : warned ? "warn" : "ok", t0);
    }

    // Read the log back from disk: every record must pass its checksum, and
    // replaying them must give exactly the documents held in memory.
    {
      std::unordered_map<std::string, uint32_t> replayed;   // id -> checksum of the record
      uint64_t malformed = 0;
      const Wal::Scan s = Wal::scan(walPath(), [&](std::string_view payload, uint64_t) {
        Reader r{payload};
        const uint8_t op = r.u8();
        if (op == 1) {
          std::string id(r.str());
          r.str(); r.str();
          if (!r.ok || !r.raw(size_t(cfg_.dim) * sizeof(float)) || r.pos != payload.size()) { ++malformed; return; }
          replayed[std::move(id)] = crc32(payload.data(), payload.size());
        } else if (op == 2) {
          std::string id(r.str());
          if (!r.ok) { ++malformed; return; }
          replayed.erase(id);
        } else {
          ++malformed;
        }
      });
      std::string problem;
      std::vector<float> scratch;
      if (!s.exists) problem = "the file docs.log is missing";
      else if (s.error) problem = std::string("the file docs.log cannot be read: ") + std::strerror(s.error);
      else if (s.good != s.fileSize) problem = "the record at byte " + std::to_string(s.good) + " is cut short or fails its checksum; " + std::to_string(s.fileSize - s.good) + " bytes after it cannot be read";
      else if (s.fileSize != wal_.size()) problem = "the file docs.log is " + std::to_string(s.fileSize) + " bytes on disk but " + std::to_string(wal_.size()) + " were written";
      else if (malformed) problem = plural(malformed, "record passes its checksum but does", "records pass their checksums but do") + " not describe a document";
      else if (replayed.size() != idmap_.size()) problem = "replaying the log gives " + std::to_string(replayed.size()) + " documents, but " + std::to_string(idmap_.size()) + " are held in memory";
      else try { for (const auto& [id, iid] : idmap_) {
        const auto it = replayed.find(id);
        if (it == replayed.end()) { problem = "document '" + id + "' is in memory but not in the log"; break; }
        const std::string record = documentRecord(docs_[iid].id, docs_[iid].text, docs_[iid].meta.dump(), full(iid, scratch));
        if (crc32(record.data(), record.size()) != it->second) { problem = "document '" + id + "' in memory is not the one in the log"; break; }
      } } catch (const std::exception& e) { problem = e.what(); }
      note("Log file", problem.empty() ? "ok" : "fail", problem.empty()
        ? plural(s.records, "record", "records") + " in " + std::to_string(s.fileSize) + " bytes, every checksum matches, and replaying them gives the " + plural(idmap_.size(), "document", "documents") + " in memory"
        : problem);
    }

    // The saved graph, if there is one.
    {
      std::ifstream f(snapshotPath(), std::ios::binary);
      char magic[8];
      uint64_t offset = 0;
      uint32_t count = 0, crc = 0;
      if (!f) {
        note("Graph file", "ok", "none saved yet; the graph is rebuilt from the log at the next start, and saved when the server stops");
      } else if (!(f.read(magic, 8) && std::memcmp(magic, "QRYSNAP1", 8) == 0 && f.read(reinterpret_cast<char*>(&offset), 8) &&
                   f.read(reinterpret_cast<char*>(&count), 4) && f.read(reinterpret_cast<char*>(&crc), 4))) {
        note("Graph file", "fail", "the file graph.snap does not start with a valid header");
      } else {
        std::ostringstream rest;
        rest << f.rdbuf();
        const std::string graph = rest.str();
        std::istringstream is(graph);
        Hnsw saved = newGraph(arena_, codes_);
        if (crc32(graph.data(), graph.size()) != crc) note("Graph file", "fail", "the file graph.snap fails its checksum");
        else if (offset > wal_.size()) note("Graph file", "fail", "the file graph.snap covers " + std::to_string(offset) + " bytes of log, more than the log holds");
        else if (!saved.load(is) || saved.size() != count) note("Graph file", "fail", "the file graph.snap passes its checksum but does not hold a graph for this collection");
        else if (offset == wal_.size() && count != n) note("Graph file", "fail", "the file graph.snap holds " + std::to_string(count) + " nodes for " + std::to_string(n) + " stored entries");
        else if (offset < wal_.size())
          note("Graph file", "ok", "checksum matches; it covers the first " + std::to_string(offset) + " of " + std::to_string(wal_.size()) + " log bytes, and the rest is replayed at the next start");
        else note("Graph file", "ok", "checksum matches and it is up to date with the log (" + plural(count, "node", "nodes") + ")");
      }
    }

    // The settings file must describe this collection.
    {
      std::ifstream f(dir_ + "/config.json");
      const json j = f ? json::parse(f, nullptr, false) : json(json::value_t::discarded);
      if (!f) note("Settings file", "fail", "the file config.json is missing");
      else if (j.is_discarded()) note("Settings file", "fail", "the file config.json is not valid JSON");
      else if (j != cfg_.toJson()) note("Settings file", "fail", "the settings in config.json are not the ones in use");
      else note("Settings file", "ok", "the settings in config.json are the ones in use");
    }
    return finishVerify(std::move(checks), failed ? "fail" : warned ? "warn" : "ok", t0);
  }

  // Copies the collection as it stands into the folder `dest`: its settings,
  // the log up to the last acknowledged write, and the graph. The three files
  // describe one moment, because writes wait while it runs; searches do not.
  // Returns what was written, with a checksum for each file.
  json exportTo(const std::string& dest) const {
    std::lock_guard writer(writeMu_);
    refuseIfClosed();
    if (dir_.empty()) throw std::invalid_argument("'" + cfg_.name + "' is kept in memory and has no files to copy");
    const uint64_t logBytes = wal_.size();
    json files = json::array();
    auto wrote = [&](const std::string& name) {
      uint64_t bytes = 0;
      uint32_t crc = 0;
      if (!syncFile(dest + "/" + name) || !fileChecksum(dest + "/" + name, bytes, crc)) throw std::runtime_error("cannot read back " + dest + "/" + name);
      files.push_back({{"name", name}, {"bytes", bytes}, {"crc32", crc}});
      return bytes;
    };
    {
      std::ifstream in(walPath(), std::ios::binary);
      std::ofstream out(dest + "/docs.log", std::ios::binary | std::ios::trunc);
      std::vector<char> buf(1u << 20);
      uint64_t left = logBytes;
      while (left > 0 && in) {
        in.read(buf.data(), std::streamsize(std::min<uint64_t>(buf.size(), left)));
        const std::streamsize got = in.gcount();
        if (got <= 0) break;
        out.write(buf.data(), got);
        left -= uint64_t(got);
      }
      out.flush();
      if (left > 0 || !out) throw std::runtime_error("cannot copy " + walPath() + " to " + dest);
    }
    if (wrote("docs.log") != logBytes) throw std::runtime_error("the copy of " + walPath() + " is incomplete");
    std::ostringstream os;
    hnsw_.save(os);
    if (!writeGraphFile(dest + "/graph.snap", logBytes, hnsw_.size(), os.str())) throw std::runtime_error("cannot write " + dest + "/graph.snap");
    wrote("graph.snap");
    {
      writeFileAtomically(dest + "/config.json", cfg_.toJson().dump(2) + "\n");
    }
    wrote("config.json");
    return {{"documents", liveCount_}, {"deleted", dead_}, {"config", cfg_.toJson()}, {"files", std::move(files)}};
  }

  // Writes the graph beside the log so the next start can skip rebuilding it.
  // Returns false for a collection kept in memory, which has nowhere to save
  // to, and throws if the file cannot be written.
  bool snapshot() {
    std::lock_guard writer(writeMu_);
    refuseIfClosed();
    if (dir_.empty()) return false;
    if (!snapshotLocked()) throw std::runtime_error("cannot write " + snapshotPath());
    return true;
  }

  // Saves a snapshot only if something changed since the last one. A failed
  // write is tried again at the next flush; the log alone is enough to restart.
  // Returns false if it could not be written.
  bool flush() {
    std::lock_guard writer(writeMu_);
    return closed_ || version_ == snapshotVersion_ || snapshotLocked();
  }

  // Saves a snapshot if enough changed since the last one: a tenth of the
  // collection, and not under a thousand changes. After a crash only what was
  // written since has to be added to the graph again. Called every so often
  // while the server runs. Returns whether it saved one.
  bool checkpoint() {
    std::lock_guard writer(writeMu_);
    const uint64_t changes = version_ - snapshotVersion_;
    if (closed_ || dir_.empty() || changes < 1000 || changes * 10 < docs_.size()) return false;
    return snapshotLocked();
  }

  // Rewrites the log and rebuilds the indexes without deleted documents.
  // Returns how many were dropped. The new vectors, graph and word index are
  // built beside the old ones, so searches go on until they change places.
  size_t compact() {
    std::lock_guard writer(writeMu_);
    refuseIfClosed();
    size_t dropped = dead_;
    if (dropped == 0) return 0;
    std::vector<uint32_t> keep;   // the documents that stay, in order
    keep.reserve(liveCount_);
    for (uint32_t i = 0; i < docs_.size(); ++i) if (live_[i]) keep.push_back(i);
    std::vector<float> arena;
    Codes codes(cfg_.dim);
    std::vector<uint64_t> where;   // filled in as the new log is written
    FileReader onDisk;
    std::unordered_map<std::string, uint32_t> idmap;
    Bm25 bm25;
    Hnsw graph = newGraph(arena, codes);
    if (cfg_.quantised()) { codes.reserve(keep.size()); where.reserve(keep.size()); }
    else arena.reserve(keep.size() * cfg_.dim);
    idmap.reserve(keep.size());
    for (uint32_t i = 0; i < keep.size(); ++i) {
      const Doc& d = docs_[keep[i]];
      if (cfg_.quantised()) codes.add(codes_[keep[i]]);
      else arena.insert(arena.end(), vec(keep[i]), vec(keep[i]) + cfg_.dim);
      idmap[d.id] = i;
      bm25.add(i, tokenize(d.text));
      graph.insert(i);
    }
    // The new log is written in full before anything in memory changes, so a
    // failure part-way (a full disk, say) leaves the collection as it was.
    if (!dir_.empty()) {
      std::string tmp = walPath() + ".compact";
      std::error_code ec;
      fs::remove(tmp, ec);
      try {
        Wal fresh;
        fresh.open(tmp, [](std::string_view, uint64_t) {});
        size_t written = 0;
        uint64_t end = 0;
        std::vector<float> scratch;
        for (const uint32_t i : keep) {
          const std::string record = documentRecord(docs_[i].id, docs_[i].text, docs_[i].meta.dump(), full(i, scratch));
          fresh.append(record);
          end += Wal::kHead + record.size();
          if (cfg_.quantised()) where.push_back(end - vectorSize());
          if ((++written & 1023) == 0) fresh.sync();
        }
        fresh.sync();
        // Searches read from the old file until the tables change places.
        if (cfg_.quantised()) onDisk.open(tmp);
      } catch (...) {
        fs::remove(tmp, ec);
        throw;
      }
      fs::remove(snapshotPath(), ec);
      { auto lk = changing(); ++version_; }  // the snapshot is gone either way, so the next flush writes one
      bool replaced = false;
      {
        std::lock_guard file(fileMu_);
        wal_.close();
        fs::rename(tmp, walPath(), ec);
        replaced = !ec;
        syncDirectory(dir_);
        ++fileId_;
        places_.clear();
        wal_.open(walPath(), [](std::string_view, uint64_t) {});
      }
      if (!replaced) {
        fs::remove(tmp, ec);
        throw std::runtime_error("cannot replace " + walPath() + " with its compacted copy");
      }
    }
    std::vector<Doc> docs;
    docs.reserve(keep.size());
    std::vector<uint8_t> live(keep.size(), 1);
    {
      auto lk = changing();
      for (const uint32_t i : keep) docs.push_back(std::move(docs_[i]));
      docs_.swap(docs);
      arena_.swap(arena);
      codes_.swap(codes);
      where_.swap(where);
      onDisk_.swap(onDisk);
      live_.swap(live);
      idmap_.swap(idmap);
      std::swap(bm25_, bm25);
      hnsw_.take(std::move(graph));
      liveCount_ = docs_.size();
      dead_ = 0;
      { std::lock_guard bl(basisMu_); basis_.reset(); }
      ++version_;
    }
    snapshotLocked();
    return dropped;
  }

 private:
  // `meta` is doc.meta as text, for the log, and `where` the place of the vector there.
  struct Prepared { Doc doc; std::string meta; std::vector<float> vec; uint64_t where = 0; };
  // Which documents a filter keeps, as the collection stood at `version`.
  struct Kept { std::string filter; uint64_t version = 0; std::vector<uint8_t> bitmap; size_t count = 0; };

  // Applications tend to send the same few filters again and again (one
  // customer's documents, what is in stock), and checking every document is
  // most of the cost of a filtered search, so the latest answers are kept
  // until the next write. Call with the collection locked.
  std::shared_ptr<const Kept> evaluate(const Filter& filter, std::string text) const {
    {
      std::lock_guard fl(filtersMu_);
      for (size_t i = 0; i < filters_.size(); ++i) {
        if (filters_[i]->version != version_ || filters_[i]->filter != text) continue;
        std::rotate(filters_.begin(), filters_.begin() + std::ptrdiff_t(i), filters_.begin() + std::ptrdiff_t(i) + 1);
        return filters_.front();
      }
    }
    auto kept = std::make_shared<Kept>();
    kept->filter = std::move(text);
    kept->version = version_;
    kept->bitmap.assign(docs_.size(), 0);
    for (size_t i = 0; i < docs_.size(); ++i)
      if (live_[i] && filter.matches(docs_[i].meta)) { kept->bitmap[i] = 1; ++kept->count; }
    std::lock_guard fl(filtersMu_);
    if (filters_.size() >= kKeptFilters) filters_.pop_back();
    filters_.insert(filters_.begin(), kept);
    return kept;
  }
  static constexpr size_t kKeptFilters = 16;

  // Holds the collection still for a search. A change waits for it.
  std::shared_lock<std::shared_mutex> reading() const {
    waiting_.fetch_add(1);
    std::shared_lock lk(mu_);
    waiting_.fetch_sub(1);
    return lk;
  }
  // Holds everyone else off while the tables change. The caller also holds
  // writeMu_. A thread that lets go and at once asks again can win every time,
  // so searches that are already waiting are given a moment to go first.
  std::unique_lock<std::shared_mutex> changing() {
    for (int i = 0; i < 1000 && waiting_.load() > 0; ++i) std::this_thread::yield();
    return std::unique_lock(mu_);
  }

  // Notes the checksum up to a place that a reader has reached, so that it need
  // not be worked out again when the reader comes back for more. The furthest
  // are kept: readers that have caught up are all at the end.
  void remember(Place p, uint64_t fileId) const {
    std::lock_guard lk(fileMu_);
    if (fileId != fileId_) return;
    places_[p.bytes] = p.crc;
    if (places_.size() > kKeptPlaces) places_.erase(places_.begin());
  }
  static constexpr size_t kKeptPlaces = 64;

  // Whether writes go to a log. One that should but cannot, because the log
  // could not be opened again after a compaction, is refused: answering as if
  // it were saved would lose it at the next start.
  bool logged() const {
    if (dir_.empty()) return false;
    if (!wal_.isOpen()) throw std::runtime_error("the log of '" + cfg_.name + "' is not open, so nothing can be saved; restart the server");
    return true;
  }

  void refuseIfClosed() const {
    if (closed_) throw NotFound("the collection '" + cfg_.name + "' has been deleted");
  }

  struct Basis { size_t count = 0; uint64_t version = 0; std::vector<float> mean, c1, c2; };

  static long long intField(const json& req, const char* name, long long fallback) {
    if (!req.is_object() || !req.contains(name) || req[name].is_null()) return fallback;
    if (!req[name].is_number_integer()) throw std::invalid_argument(std::string("'") + name + "' must be a whole number");
    return wholeNumber(req[name]);
  }
  // Read as signed, a whole number above 2^63 would wrap to a negative one and
  // then be raised to the smallest value allowed instead of held to the largest.
  static long long wholeNumber(const json& v) {
    if (v.is_number_unsigned() && v.get<unsigned long long>() > (unsigned long long)std::numeric_limits<long long>::max())
      return std::numeric_limits<long long>::max();
    return v.get<long long>();
  }

  static constexpr size_t kPagedDepth = 1000;   // how far down the ranking paging reaches

  // Reciprocal rank fusion, scaled so first place scores 1. A document
  // missing from a list (rank 0) gets nothing from it.
  static double reciprocalRank(int rank) { return rank ? 61.0 / (60.0 + rank) : 0.0; }

  static std::string ordinal(int n) {
    const int tens = n % 100, ones = n % 10;
    const char* suffix = (tens >= 11 && tens <= 13) ? "th" : ones == 1 ? "st" : ones == 2 ? "nd" : ones == 3 ? "rd" : "th";
    return std::to_string(n) + suffix;
  }

  static uint64_t fileSize(const std::string& path) {
    std::error_code ec;
    const auto n = fs::file_size(path, ec);
    return ec ? 0 : uint64_t(n);
  }

  static json finishVerify(json checks, const char* status, std::chrono::steady_clock::time_point t0) {
    const double ms = double(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count()) / 1000.0;
    return {{"status", status}, {"ok", std::string(status) != "fail"}, {"checks", std::move(checks)}, {"took_ms", ms}};
  }

  // A graph file: a header saying how much of the log the graph covers and
  // how many nodes it has, a checksum, then the graph.
  static bool writeGraphFile(const std::string& path, uint64_t offset, uint32_t count, const std::string& graph) {
    const uint32_t crc = crc32(graph.data(), graph.size());
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f.write("QRYSNAP1", 8);
    f.write(reinterpret_cast<const char*>(&offset), 8);
    f.write(reinterpret_cast<const char*>(&count), 4);
    f.write(reinterpret_cast<const char*>(&crc), 4);
    f.write(graph.data(), std::streamsize(graph.size()));
    f.flush();
    return bool(f);
  }

  std::string walPath() const { return dir_ + "/docs.log"; }
  std::string snapshotPath() const { return dir_ + "/graph.snap"; }
  size_t vectorSize() const { return size_t(cfg_.dim) * sizeof(float); }
  Hnsw newGraph(const std::vector<float>& arena, const Codes& codes) const {
    return cfg_.quantised() ? Hnsw(cfg_.dim, cfg_.metric, cfg_.M, cfg_.efConstruction, &codes)
                            : Hnsw(cfg_.dim, cfg_.metric, cfg_.M, cfg_.efConstruction, &arena);
  }

  // The stored vector, when all of them are in memory in full.
  const float* vec(uint32_t i) const { return arena_.data() + size_t(i) * cfg_.dim; }
  // The stored vector to the last digit, read from the log into `scratch` if
  // the collection is quantised.
  const float* full(uint32_t i, std::vector<float>& scratch) const {
    if (!cfg_.quantised()) return vec(i);
    scratch.resize(cfg_.dim);
    onDisk_.read(where_[i], scratch.data(), vectorSize());
    return scratch.data();
  }
  std::vector<float> fullVector(uint32_t i) const {
    std::vector<float> scratch;
    const float* v = full(i, scratch);
    return std::vector<float>(v, v + cfg_.dim);
  }
  // The stored vector as far as memory holds it: good enough for a picture.
  const float* near(uint32_t i, std::vector<float>& scratch) const {
    if (!cfg_.quantised()) return vec(i);
    scratch.resize(cfg_.dim);
    const Code c = codes_[i];
    for (size_t j = 0; j < cfg_.dim; ++j) scratch[j] = float(c.v[j]) * c.scale;
    return scratch.data();
  }
  // Memory the vectors take, with what it takes to find the full ones on disk.
  size_t vectorBytes() const { return arena_.size() * sizeof(float) + codes_.bytes() + where_.size() * sizeof(uint64_t); }

  std::vector<float> readVector(const json& v, const std::string& where) const {
    if (!v.is_array() || v.size() != cfg_.dim)
      throw std::invalid_argument(where + " must be a list of " + std::to_string(cfg_.dim) + " numbers");
    std::vector<float> out(cfg_.dim);
    for (size_t i = 0; i < cfg_.dim; ++i) {
      if (!v[i].is_number()) throw std::invalid_argument(where + " must contain only numbers");
      out[i] = v[i].get<float>();
      if (!std::isfinite(out[i])) throw std::invalid_argument(where + " contains a value that is not finite");
    }
    if (cfg_.metric == Metric::Cosine && !normalize(out.data(), cfg_.dim))
      throw std::invalid_argument(where + " is all zeros, which has no direction for cosine similarity");
    // Any two vectors within this length have a finite distance. Beyond it a
    // score could be infinite or not a number, which has no place in a ranking.
    if (cfg_.metric != Metric::Cosine && !(dot(out.data(), out.data(), cfg_.dim) < std::numeric_limits<float>::max() / 4))
      throw std::invalid_argument(where + " is too long: its values are too large to compare as 32-bit floats");
    return out;
  }

  // An id as it is stored: a string, or a whole number written out.
  static std::string idOf(const json& id, const std::string& where) {
    if (id.is_string()) return id.get<std::string>();
    // Unsigned first: read as signed, a whole number above 2^63 would wrap to
    // a negative one and collide with a different document's id.
    if (id.is_number_unsigned()) return std::to_string(id.get<unsigned long long>());
    if (id.is_number_integer()) return std::to_string(id.get<long long>());
    throw std::invalid_argument(where + (where == "'ids'" ? " must hold strings or whole numbers" : " must be a string or a whole number"));
  }

  Prepared prepare(const json& d, size_t index) const {
    std::string where = "docs[" + std::to_string(index) + "]";
    if (!d.is_object()) throw std::invalid_argument(where + " must be an object");
    refuseUnknown(d, where, {"id", "text", "vector", "meta"});
    Prepared p;
    if (!d.contains("id")) throw std::invalid_argument(where + " has no 'id'");
    p.doc.id = idOf(d["id"], where + ".id");
    if (p.doc.id.empty() || characters(p.doc.id) > 256) throw std::invalid_argument(where + ".id must be 1 to 256 characters");
    if (d.contains("text") && !d["text"].is_null()) {
      if (!d["text"].is_string()) throw std::invalid_argument(where + ".text must be a string");
      p.doc.text = d["text"].get<std::string>();
      if (p.doc.text.size() > (1u << 20)) throw std::invalid_argument(where + ".text is longer than 1 MB");
    }
    p.doc.meta = json::object();
    if (d.contains("meta") && !d["meta"].is_null()) {
      if (!d["meta"].is_object()) throw std::invalid_argument(where + ".meta must be an object");
      p.doc.meta = d["meta"];
    }
    // Measured as it is stored: written out in full, a number such as 1e15 is
    // several times longer than it was in the request.
    p.meta = p.doc.meta.dump();
    if (p.meta.size() > (1u << 20)) throw std::invalid_argument(where + ".meta is longer than 1 MB");
    if (d.contains("vector") && !d["vector"].is_null()) {
      p.vec = readVector(d["vector"], where + ".vector");
    } else if (cfg_.embedder == "hash") {
      p.vec.resize(cfg_.dim);
      if (!hashEmbed(p.doc.text, p.vec.data(), cfg_.dim))
        throw std::invalid_argument(where + " needs 'vector' or 'text' with at least one word");
    } else if (remote_) {
      if (blank(p.doc.text)) throw std::invalid_argument(where + " needs 'vector' or a 'text' that is not blank");   // embedMissing() fills in the vector
    } else {
      throw std::invalid_argument(where + " has no 'vector' and this collection has no embedder");
    }
    return p;
  }

  static bool blank(const std::string& text) { return text.find_first_not_of(" \t\r\n\f\v") == std::string::npos; }

  // Asks the model for the vectors of the documents that came without one.
  void embedMissing(std::vector<Prepared>& batch) const {
    std::vector<std::string_view> texts;
    std::vector<size_t> at;
    for (size_t i = 0; i < batch.size(); ++i)
      if (batch[i].vec.empty()) { texts.push_back(batch[i].doc.text); at.push_back(i); }
    std::vector<std::vector<float>> vectors = remote_->embed(texts);
    for (size_t i = 0; i < at.size(); ++i) batch[at[i]].vec = std::move(vectors[i]);
  }

  json document(uint32_t iid, bool withVector) const {
    const Doc& d = docs_[iid];
    json out = {{"id", d.id}, {"text", d.text}, {"meta", d.meta}};
    if (withVector) out["vector"] = fullVector(iid);
    return out;
  }

  // Whether the collection already holds this document, to the last digit.
  bool isStored(const Prepared& p) const {
    const auto it = idmap_.find(p.doc.id);
    if (it == idmap_.end()) return false;
    const Doc& d = docs_[it->second];
    std::vector<float> scratch;
    return d.text == p.doc.text && d.meta.dump() == p.meta && std::memcmp(full(it->second, scratch), p.vec.data(), vectorSize()) == 0;
  }

  // Writes documents to the log, then to the indexes. The caller holds writeMu_.
  void apply(std::vector<Prepared>& batch) {
    // The batch reaches the disk before any of it becomes searchable: if the
    // log cannot be written, nothing changes and the caller gets the error.
    if (logged()) {
      uint64_t end = wal_.size();
      for (Prepared& p : batch) {
        const std::string record = documentRecord(p.doc.id, p.doc.text, p.meta, p.vec.data());
        wal_.append(record);
        end += Wal::kHead + record.size();
        p.where = end - vectorSize();
      }
      wal_.sync();
    }
    for (Prepared& p : batch) {
      // Splitting a long text into words takes milliseconds; searches need not
      // wait for that.
      const Words words = tokenize(p.doc.text), old = wordsOf(p.doc.id);
      auto lk = changing();
      addDoc(std::move(p.doc), p.vec.data(), p.where, words, old, true);
      ++version_;
    }
  }

  using Words = std::vector<std::string>;

  // The words of the stored document with this id, which retire() needs. None
  // if there is no such document.
  Words wordsOf(const std::string& id) const {
    const auto it = idmap_.find(id);
    return it == idmap_.end() ? Words() : tokenize(docs_[it->second].text);
  }

  // `where` is the place of the vector in the log, `words` are those of the new
  // text and `old` those of the document it replaces.
  uint32_t addDoc(Doc&& d, const float* v, uint64_t where, const Words& words, const Words& old, bool indexNow) {
    auto it = idmap_.find(d.id);
    if (it != idmap_.end()) { retire(it->second, old); }
    uint32_t iid = uint32_t(docs_.size());
    if (cfg_.quantised()) { codes_.add(v); where_.push_back(where); }
    else arena_.insert(arena_.end(), v, v + cfg_.dim);
    bm25_.add(iid, words);
    idmap_[d.id] = iid;
    docs_.push_back(std::move(d));
    live_.push_back(1);
    ++liveCount_;
    if (indexNow) hnsw_.insert(iid);
    return iid;
  }

  void removeDoc(const std::string& id, const Words& old) {
    auto it = idmap_.find(id);
    if (it == idmap_.end()) return;
    retire(it->second, old);
    idmap_.erase(it);
  }

  // Marks a stored document as deleted. It stays in the graph as a bridge
  // until compaction, but stops counting towards keyword statistics at once.
  void retire(uint32_t iid, const Words& words) {
    live_[iid] = 0;
    --liveCount_;
    ++dead_;
    bm25_.remove(iid, words);
  }

  // The log record that stores a document.
  std::string documentRecord(const std::string& id, const std::string& text, const std::string& meta, const float* v) const {
    Writer w;
    w.u8(1); w.str(id); w.str(text); w.str(meta);
    w.floats(v, cfg_.dim);
    return std::move(w.buf);
  }

  // Whether a log record describes a change to this collection.
  bool fits(std::string_view payload) const {
    Reader r{payload};
    const uint8_t op = r.u8();
    r.str();
    if (op == 1) { r.str(); r.str(); r.raw(vectorSize()); }
    return r.ok && r.pos == payload.size() && (op == 1 || op == 2);
  }

  // `end` is where the record ends in the log. Returns false for one that does
  // not describe a document of this collection.
  bool applyRecord(std::string_view payload, uint64_t end, bool indexNow) {
    Reader r{payload};
    uint8_t op = r.u8();
    if (op == 1) {
      Doc d;
      d.id = std::string(r.str());
      d.text = std::string(r.str());
      std::string_view meta = r.str();
      const char* raw = r.raw(size_t(cfg_.dim) * sizeof(float));
      if (!r.ok || !raw || r.pos != payload.size()) return false;
      d.meta = json::parse(meta.begin(), meta.end(), nullptr, false);
      if (!d.meta.is_object()) d.meta = json::object();
      std::vector<float> v(cfg_.dim);
      std::memcpy(v.data(), raw, size_t(cfg_.dim) * sizeof(float));
      const Words words = tokenize(d.text), old = wordsOf(d.id);
      auto lk = changing();
      addDoc(std::move(d), v.data(), end - vectorSize(), words, old, indexNow);
      ++version_;
    } else if (op == 2) {
      std::string id(r.str());
      if (!r.ok) return false;
      const Words old = wordsOf(id);
      auto lk = changing();
      removeDoc(id, old);
      ++version_;
    } else {
      return false;
    }
    return true;
  }

  void load() {
    fs::create_directories(dir_);
    uint64_t snapOffset = 0;
    uint32_t snapCount = 0;
    std::string graph;
    bool pending = false;
    {
      std::ifstream f(snapshotPath(), std::ios::binary);
      char magic[8];
      uint32_t crc = 0;
      if (f && f.read(magic, 8) && std::memcmp(magic, "QRYSNAP1", 8) == 0 &&
          f.read(reinterpret_cast<char*>(&snapOffset), 8) && f.read(reinterpret_cast<char*>(&snapCount), 4) &&
          f.read(reinterpret_cast<char*>(&crc), 4)) {
        std::ostringstream rest;
        rest << f.rdbuf();
        graph = rest.str();
        pending = crc32(graph.data(), graph.size()) == crc;
      }
    }
    auto finish = [&] {
      if (!pending) return;
      pending = false;
      std::istringstream is(graph);
      if (docs_.size() == snapCount && hnsw_.load(is) && hnsw_.size() == snapCount) { loadedSnapshot_ = true; return; }
      hnsw_.clear();
      for (uint32_t i = 0; i < docs_.size(); ++i) hnsw_.insert(i);
    };
    uint64_t misfits = 0;
    tornBytes_ = wal_.open(walPath(), [&](std::string_view payload, uint64_t end) {
      if (pending && end > snapOffset) finish();
      if (misfits || !applyRecord(payload, end, !pending)) ++misfits;
    });
    // Each of them passed its checksum, so it is the settings that are wrong.
    // Starting without them would show an empty or partial collection.
    if (misfits) throw std::runtime_error("docs.log holds documents that do not fit the settings in config.json (vectors of " + std::to_string(cfg_.dim) + " dimensions); put the original settings back");
    setAside_ = wal_.setAside();
    if (cfg_.quantised()) onDisk_.open(walPath());
    finish();
    // A snapshot that claims more log than exists belongs to a different log.
    if (loadedSnapshot_ && snapOffset > wal_.size()) {
      loadedSnapshot_ = false;
      hnsw_.clear();
      for (uint32_t i = 0; i < docs_.size(); ++i) hnsw_.insert(i);
    }
    // A graph that had to be rebuilt, or brought up to date with writes made
    // after it was saved, is worth saving at the next flush: otherwise every
    // start would do the same work again until something was written.
    // Counted as that many changes, so a checkpoint does not wait for the end.
    version_ = 0;
    if (!docs_.empty() && (!loadedSnapshot_ || snapOffset < wal_.size()))
      version_ += std::max<size_t>(1, loadedSnapshot_ ? docs_.size() - snapCount : docs_.size());
  }

  bool snapshotLocked() {
    if (dir_.empty()) { snapshotVersion_ = version_; return true; }
    std::ostringstream os;
    hnsw_.save(os);
    std::string tmp = snapshotPath() + ".tmp";
    if (!writeGraphFile(tmp, wal_.size(), hnsw_.size(), os.str())) { std::error_code ec; fs::remove(tmp, ec); return false; }
    std::error_code ec;
    fs::rename(tmp, snapshotPath(), ec);
    if (ec) { fs::remove(tmp, ec); return false; }
    snapshotVersion_ = version_;
    return true;
  }

  std::vector<Hnsw::Cand> exactScan(const float* q, size_t k, const std::vector<uint8_t>* allow) const {
    // The best k so far, as a heap with the furthest on top. Almost every
    // document is turned away by one comparison, so nothing is stored for it.
    std::vector<Hnsw::Cand> best;
    if (k == 0) return best;
    const uint32_t n = uint32_t(docs_.size());
    if (cfg_.quantised())
      return closest(q, k, [&](const auto& consider) { for (uint32_t i = 0; i < n; ++i) if (!allow || (*allow)[i]) consider(i); });
    best.reserve(k);
    for (uint32_t i = 0; i < n; ++i) {
      if (allow && !(*allow)[i]) continue;
      const Hnsw::Cand c{distance(cfg_.metric, q, vec(i), cfg_.dim), i};
      if (best.size() < k) {
        best.push_back(c);
        std::push_heap(best.begin(), best.end());
      } else if (c < best.front()) {
        std::pop_heap(best.begin(), best.end());
        best.back() = c;
        std::push_heap(best.begin(), best.end());
      }
    }
    std::sort_heap(best.begin(), best.end());
    return best;
  }

  // The nearest `k` by way of the graph. Over codes the walk returns all it
  // kept, and the closest of those are found by their full vectors. With
  // `fullWalk` the walk itself goes by full vectors too, which is slow.
  std::vector<Hnsw::Cand> graphSearch(const float* q, size_t k, size_t ef, const std::vector<uint8_t>* allow, bool fullWalk = false) const {
    if (!cfg_.quantised()) return hnsw_.search(q, k, ef, allow);
    std::vector<float> scratch;
    const Hnsw::FullVector read = [&](uint32_t i) { return full(i, scratch); };
    const std::vector<Hnsw::Cand> kept = hnsw_.search(q, std::max(k, ef), ef, allow, 0, fullWalk ? &read : nullptr);
    return closest(q, k, [&](const auto& consider) { for (const Hnsw::Cand& c : kept) consider(c.second); });
  }

  // The nearest `k` of the documents that `each` passes on, by their full
  // vectors, reading as few of those as will do. A code says between which two
  // distances the true one lies. Whatever is further at best than k others are
  // at worst is out, and the rest are read in order of how close they could be
  // until the next could not be among the nearest. So the answer is that of a
  // comparison with every full vector, the same to the last digit.
  template <class Each>
  std::vector<Hnsw::Cand> closest(const float* q, size_t k, Each each) const {
    std::vector<Hnsw::Cand> open, best;   // `open` holds the least each could be at
    std::vector<float> most;              // the k smallest upper bounds, the largest on top
    if (k == 0) return best;
    const float length = std::sqrt(dot(q, q, cfg_.dim));
    each([&](uint32_t i) {
      const Code c = codes_[i];
      const Bounds b = boundsOf(cfg_.metric, distance(cfg_.metric, q, c, cfg_.dim), length, c, cfg_.dim);
      if (most.size() == k) {
        if (b.least > most.front()) return;
        if (b.most < most.front()) { std::pop_heap(most.begin(), most.end()); most.back() = b.most; std::push_heap(most.begin(), most.end()); }
      } else {
        most.push_back(b.most);
        std::push_heap(most.begin(), most.end());
      }
      open.push_back({b.least, i});
    });
    std::sort(open.begin(), open.end());
    std::vector<float> scratch;
    for (const auto& [least, i] : open) {
      if (best.size() == k && least > best.front().first) break;
      const Hnsw::Cand c{distance(cfg_.metric, q, full(i, scratch), cfg_.dim), i};
      if (best.size() < k) {
        best.push_back(c);
        std::push_heap(best.begin(), best.end());
      } else if (c < best.front()) {
        std::pop_heap(best.begin(), best.end());
        best.back() = c;
        std::push_heap(best.begin(), best.end());
      }
    }
    std::sort_heap(best.begin(), best.end());
    return best;
  }

  // Up to `limit` live documents spread evenly over the collection. It walks
  // the ids with a stride that shares no factor with their count, so it visits
  // each id once and does not fall into step with any pattern in the data.
  std::vector<uint32_t> sampleLive(size_t limit) const {
    std::vector<uint32_t> out;
    const size_t n = docs_.size();
    if (n == 0) return out;
    size_t step = std::max<size_t>(1, size_t(double(n) * 0.6180339887));
    while (std::gcd(step, n) != 1) ++step;
    size_t i = 0;
    for (size_t seen = 0; seen < n && out.size() < limit; ++seen, i = (i + step) % n)
      if (live_[i]) out.push_back(uint32_t(i));
    return out;
  }

  std::shared_ptr<const Basis> currentBasis() const { std::lock_guard bl(basisMu_); return basis_; }

  std::pair<float, float> project(const Basis& basis, const float* v) const {
    float x = 0, y = 0;
    for (size_t j = 0; j < cfg_.dim; ++j) {
      float c = v[j] - basis.mean[j];
      x += c * basis.c1[j];
      y += c * basis.c2[j];
    }
    return {x, y};
  }

  // Top two principal components of a sample, by power iteration. It can take
  // a second for long vectors, so only other maps wait for it; searches use the
  // last one until it is ready.
  std::shared_ptr<const Basis> ensureBasis() const {
    std::lock_guard one(basisWork_);
    const std::shared_ptr<const Basis> last = currentBasis();
    // Counted in changes, not documents: replacing them all leaves the count as
    // it was but can turn the directions of greatest spread right round.
    if (last && (version_ - last->version) * 4 <= last->count) return last;
    std::vector<uint32_t> s = sampleLive(2000);
    const size_t d = cfg_.dim;
    Basis b;
    b.mean.assign(d, 0.0f);
    std::vector<float> scratch;
    for (uint32_t i : s) { const float* v = near(i, scratch); for (size_t j = 0; j < d; ++j) b.mean[j] += v[j]; }
    for (float& m : b.mean) m /= float(s.size());
    std::mt19937 rng(7);
    std::normal_distribution<float> nd;
    auto component = [&](const std::vector<float>* against) {
      std::vector<float> c(d), next(d), centred(d);
      for (float& x : c) x = nd(rng);
      normalize(c.data(), d);
      for (int iter = 0; iter < 30; ++iter) {
        std::fill(next.begin(), next.end(), 0.0f);
        for (uint32_t i : s) {
          const float* v = near(i, scratch);
          for (size_t j = 0; j < d; ++j) centred[j] = v[j] - b.mean[j];
          float p = dot(centred.data(), c.data(), d);
          for (size_t j = 0; j < d; ++j) next[j] += p * centred[j];
        }
        if (against) {
          float p = dot(next.data(), against->data(), d);
          for (size_t j = 0; j < d; ++j) next[j] -= p * (*against)[j];
        }
        if (!normalize(next.data(), d)) break;
        c.swap(next);
      }
      return c;
    };
    b.c1 = component(nullptr);
    b.c2 = component(&b.c1);
    b.count = liveCount_;
    b.version = version_;
    const auto made = std::make_shared<const Basis>(std::move(b));
    std::lock_guard bl(basisMu_);
    basis_ = made;
    return made;
  }

  Config cfg_;
  std::string dir_;
  std::unique_ptr<RemoteEmbedder> remote_;   // only with the "http" embedder
  // Two locks, always taken in this order. writeMu_ is held by whoever changes
  // the collection or its files, from start to finish, so holding it is enough
  // to read everything. mu_ is held exclusively only while the tables are
  // being changed, which keeps searches from waiting for the disk or for a
  // whole batch.
  mutable std::mutex writeMu_;
  mutable std::shared_mutex mu_;
  mutable std::atomic<int> waiting_{0};   // searches waiting for mu_
  // The vectors: in full in `arena_`, or as codes in `codes_`, with where each
  // is in the log in full. Declared before hnsw_, which points at them.
  std::vector<float> arena_;
  Codes codes_;
  std::vector<uint64_t> where_;
  FileReader onDisk_;
  Hnsw hnsw_;
  Bm25 bm25_;
  std::vector<Doc> docs_;
  std::vector<uint8_t> live_;
  std::unordered_map<std::string, uint32_t> idmap_;
  size_t liveCount_ = 0, dead_ = 0;
  Wal wal_;
  // Held while the log file is replaced, closed or moved, and by a reader of
  // the log while it opens the file. Taken after the two above.
  mutable std::mutex fileMu_;
  uint64_t fileId_ = 0;   // changes when the file is replaced
  mutable std::map<uint64_t, uint32_t> places_;   // checksums up to places that readers have reached
  uint64_t tornBytes_ = 0;
  std::string setAside_;
  bool loadedSnapshot_ = false;
  bool closed_ = false;   // guarded by writeMu_
  uint64_t version_ = 0, snapshotVersion_ = 0;
  mutable std::mutex filtersMu_;
  mutable std::vector<std::shared_ptr<const Kept>> filters_;   // most recently used first
  mutable std::mutex basisWork_;   // held by whoever is computing a new one
  mutable std::mutex basisMu_;     // held only to read or replace the pointer
  mutable std::shared_ptr<const Basis> basis_;
};

}  // namespace quarry
