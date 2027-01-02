// A read replica: follows the collections of another server, the primary, by
// copying their logs byte for byte and applying each record as it arrives.
//
// What a replica has of a collection is always the beginning of the primary's
// log. With every request it says how long that is and gives its checksum, so
// the primary can tell whether the two still agree. When they do not (the
// primary compacted the log, lost the end of it, or is a different one) the
// collection is copied from the start beside the old one, which goes on
// answering until the copy has caught up.
#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>

#include "db.hpp"
#include "tls.hpp"

namespace quarry {

// The settings of a collection as both sides name them in a request.
inline uint32_t settingsChecksum(const Config& cfg) {
  const std::string text = cfg.toJson().dump();
  return crc32(text.data(), text.size());
}

// Where the primary is and the key it wants.
struct PrimaryAddress {
  Endpoint at;
  std::string key;
  bool encrypted = false;
  std::string authority;   // a file with the certificate to trust, or empty for those the system trusts

  std::string url() const { return (encrypted ? "https://" : "http://") + at.place(); }

  // Reads "host:port", or that with "http://" or "https://" before it.
  static PrimaryAddress parse(std::string s) {
    const std::string asked = s;
    PrimaryAddress p;
    p.encrypted = s.rfind("https://", 0) == 0;
    if (p.encrypted) s = s.substr(8);
    else if (s.rfind("http://", 0) == 0) s = s.substr(7);
    if (!s.empty() && s.back() == '/') s.pop_back();
    const size_t colon = s.rfind(':');
    if (colon == std::string::npos || s.find(']', colon) != std::string::npos || !Endpoint::parsePlace(s, p.at))
      throw std::invalid_argument("must be the address of the primary, such as 10.0.0.5:7700, got '" + asked + "'");
    return p;
  }
};

class Replica {
 public:
  static constexpr auto kPause = std::chrono::milliseconds(200);   // between looks at the primary, once up to date
  static constexpr size_t kPart = 1u << 20;                        // bytes of log in one answer

  // The database must be one that holds nothing but copies of the primary's
  // collections, which claim() sees to.
  Replica(Database& db, PrimaryAddress primary)
      : db_(db), primary_(std::move(primary)), client_(primary_.url()) {
    client_.set_keep_alive(true);
    client_.set_connection_timeout(3);
    client_.set_read_timeout(30);
    client_.set_write_timeout(10);
    client_.set_bearer_token_auth(primary_.key);
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
    // The library checks the certificate, and that it is for this address,
    // before anything is sent.
    if (!primary_.authority.empty()) client_.set_ca_cert_path(primary_.authority);
#endif
  }
  ~Replica() { stop(); }
  Replica(const Replica&) = delete;
  Replica& operator=(const Replica&) = delete;

  void start() { thread_ = std::thread([this] { run(); }); }
  void stop() {
    {
      std::lock_guard lk(mu_);
      stopping_ = true;
    }
    wake_.notify_all();
    client_.stop();
    if (thread_.joinable()) thread_.join();
  }

  std::string primary() const { return primary_.url(); }

  // `behind_ms` is how long ago the primary was last asked for news and
  // everything it had was then copied: every write it had acknowledged by that
  // moment is here. Null until that has happened once since the start.
  json status() const {
    std::lock_guard lk(mu_);
    json out = {{"role", "replica"}, {"primary", primary_.url()}, {"connected", connected_}, {"error", error_.empty() ? json() : json(error_)},
                {"behind_ms", nullptr}, {"collections", json::array()}};
    if (synced_) out["behind_ms"] = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - *synced_).count();
    for (const auto& [name, s] : progress_)
      out["collections"].push_back({{"name", name}, {"log_bytes", s.have}, {"primary_log_bytes", s.of}, {"copying", s.copying},
                                    {"full_copies", s.fullCopies}, {"error", s.error.empty() ? json() : json(s.error)}});
    return out;
  }

  // ---- which data directories may follow ----

  // Marks a data directory as a copy of this primary. Following replaces and
  // deletes collections, so one that holds collections of its own is refused.
  static void claim(const Database& db, const PrimaryAddress& primary) {
    const std::string mark = markOf(db);
    if (!fs::exists(mark) && (!db.list().empty() || !db.skipped().empty()))
      throw std::runtime_error("the data directory " + db.dir() + " holds collections of its own, which following a primary would replace; give the replica another with --data");
    writeFileAtomically(mark, json{{"primary", primary.url()}}.dump(2) + "\n");
  }
  // Makes a data directory an ordinary one again. Returns whether it was a
  // replica's until now.
  static bool release(const Database& db) {
    if (db.dir().empty() || !fs::exists(markOf(db))) return false;
    fs::remove(markOf(db));
    syncDirectory(db.dir() + "/.quarry");
    return true;
  }

 private:
  struct Away : std::runtime_error { using std::runtime_error::runtime_error; };   // nothing can be had from the primary now

  // A collection being followed, and how far.
  struct Follower { std::shared_ptr<Collection> c; Collection::Place place; uint64_t target = 0; };
  struct Progress { uint64_t have = 0, of = 0, fullCopies = 0; bool copying = false; std::string error; };

  static std::string markOf(const Database& db) { return db.dir() + "/.quarry/replica.json"; }

  bool stopping() const { std::lock_guard lk(mu_); return stopping_; }

  void run() {
    int failed = 0;
    std::string said;
    while (!stopping()) {
      bool more = false;
      std::string error;
      try { more = round(error); }
      catch (const Away& e) { error = e.what(); std::lock_guard lk(mu_); connected_ = false; }
      catch (const std::exception& e) { error = e.what(); }
      if (stopping()) break;
      // One failure may be a connection that was closed between two requests.
      failed = error.empty() ? 0 : failed + 1;
      if (failed >= 2 && said != error) std::fprintf(stderr, "quarry: following %s: %s\n", primary_.url().c_str(), error.c_str());
      if (failed >= 2) said = error;
      if (failed == 0 && !said.empty()) { said.clear(); std::fprintf(stderr, "quarry: following %s again\n", primary_.url().c_str()); }
      std::unique_lock lk(mu_);
      error_ = error;
      if (!more || failed) wake_.wait_for(lk, kPause * std::min(failed + 1, 10), [this] { return stopping_; });
    }
  }

  // Asks the primary what it has and takes up to one part of every log. Returns
  // whether there is more to fetch. What goes wrong with one collection does
  // not hold up the others, and is put in `error`.
  bool round(std::string& error) {
    const auto asked = std::chrono::steady_clock::now();
    const json list = json::parse(get("/api/admin/replication").body, nullptr, false);
    if (!list.is_object() || !list.contains("collections") || !list["collections"].is_array() || !list.contains("unavailable") || !list["unavailable"].is_array())
      throw Away("what answers there is not a Quarry server that can be followed");
    { std::lock_guard lk(mu_); connected_ = true; }

    bool allAtEnd = true, more = false;
    std::set<std::string> there;
    // One the primary has on disk but could not load is not one it deleted.
    for (const json& name : list["unavailable"]) if (name.is_string()) there.insert(name.get<std::string>());
    for (const json& settings : list["collections"]) {
      if (stopping()) return false;
      std::string name = settings.is_object() && settings.contains("name") && settings["name"].is_string() ? settings["name"].get<std::string>() : std::string();
      if (!name.empty()) there.insert(name);
      std::string problem;
      try {
        const Config cfg = Database::parseConfig(settings);
        const Step s = step(cfg);
        allAtEnd = allAtEnd && s == Step::AtEnd;
        more = more || s == Step::More;
      } catch (const Away&) { throw;
      } catch (const std::exception& e) {
        problem = e.what();
        allAtEnd = false;
        if (error.empty()) error = "'" + name + "': " + problem;
      }
      std::lock_guard lk(mu_);
      if (validName(name)) progress_[name].error = problem;
    }
    for (const auto& c : db_.list()) if (!there.count(c->config().name)) forget(c->config().name);
    for (auto it = copies_.begin(); it != copies_.end();) {
      if (there.count(it->first)) { ++it; continue; }
      db_.unstage(it->first);
      it = copies_.erase(it);
    }
    std::lock_guard lk(mu_);
    for (auto it = progress_.begin(); it != progress_.end();) it = there.count(it->first) ? std::next(it) : progress_.erase(it);
    if (allAtEnd) synced_ = asked;
    return more;
  }

  enum class Step { AtEnd, More, Later };   // where the primary's log ends, there is more of it, look again in a while

  // Takes one collection a part further.
  Step step(const Config& cfg) {
    const std::string& name = cfg.name;
    const auto live = db_.find(name);
    auto copy = copies_.find(name);
    if (copy != copies_.end() && copy->second.c->config().toJson() != cfg.toJson()) { copies_.erase(copy); copy = copies_.end(); }
    if (copy == copies_.end() && (!live || live->config().toJson() != cfg.toJson())) copy = begin(cfg);
    const bool copying = copy != copies_.end();
    Follower& f = copying ? copy->second : followed_[name];
    if (!copying && f.c != live) f = {live, live->logEnd(), 0};
    // A write that failed half-way leaves the count of bytes behind the log.
    if (f.place.bytes != f.c->logBytes()) f.place = f.c->logEnd();

    const httplib::Response res = get("/api/admin/replication/" + name + "/log?from=" + std::to_string(f.place.bytes) +
                                      "&crc=" + std::to_string(f.place.crc) + "&settings=" + std::to_string(settingsChecksum(cfg)));
    if (res.status == 404) return Step::Later;   // deleted since the list was made
    if (res.status == 409) {
      if (f.place.bytes == 0) throw std::runtime_error("the primary's settings for this collection are not the ones it listed");
      begin(cfg);
      return Step::More;
    }
    const std::string length = res.get_header_value("X-Quarry-Log-Bytes");
    if (length.empty() || length.size() > 19 || length.find_first_not_of("0123456789") != std::string::npos) throw Away("the answer does not say how long the log is");
    const uint64_t logBytes = std::stoull(length);
    if (!res.body.empty()) {
      f.c->follow(res.body);
      f.place = {f.place.bytes + res.body.size(), crc32(res.body.data(), res.body.size(), f.place.crc)};
    }
    // A copy is shown once it has all that the primary had when it was begun.
    if (copying && f.target == 0) f.target = logBytes;
    const bool whole = copying && f.place.bytes >= f.target;
    {
      std::lock_guard lk(mu_);
      Progress& p = progress_[name];
      p.have = f.place.bytes; p.of = logBytes; p.copying = copying && !whole;
    }
    const Step next = f.place.bytes >= logBytes ? Step::AtEnd : Step::More;
    if (whole) {
      db_.install(f.c);
      followed_[name] = f;
      copies_.erase(name);
      std::lock_guard lk(mu_);
      ++progress_[name].fullCopies;
    }
    return next;
  }

  // Starts copying a collection from the beginning of the primary's log.
  std::map<std::string, Follower>::iterator begin(const Config& cfg) {
    copies_.erase(cfg.name);
    return copies_.emplace(cfg.name, Follower{db_.stage(cfg), {}, 0}).first;
  }

  void forget(const std::string& name) {
    followed_.erase(name);
    copies_.erase(name);
    db_.drop(name);
  }

  httplib::Response get(const std::string& path) {
    auto res = client_.Get(path);
    if (!res && primary_.encrypted) {
      if (res.error() == httplib::Error::SSLServerVerification) throw Away("the primary's certificate is not one this machine trusts, so nothing was sent to it; give the certificate to trust with --primary-ca");
      if (res.error() == httplib::Error::SSLServerHostnameVerification) throw Away("the primary's certificate is not for " + primary_.at.host + ", so nothing was sent to it");
      if (res.error() == httplib::Error::SSLConnection) throw Away("no encrypted connection could be made; does the primary have --tls-cert?");
    }
    if (!res) throw Away(res.error() == httplib::Error::Connection || res.error() == httplib::Error::ConnectionTimeout
                           ? "the primary cannot be reached" : "the primary did not answer (" + httplib::to_string(res.error()) + ")");
    if (res->status == 200 || ((res->status == 404 || res->status == 409) && path.find("/log?") != std::string::npos)) return *res;
    const json j = json::parse(res->body, nullptr, false);
    std::string why = j.is_object() && j.contains("error") && j["error"].is_string() ? ": " + clip(j["error"].get<std::string>(), 300) : "";
    if (res->status == 401) why = ": it does not accept the key in QUARRY_PRIMARY_KEY";
    const std::string message = "the primary answered " + std::to_string(res->status) + why;
    if (res->status == 500) throw std::runtime_error(message);   // trouble with one collection
    throw Away(message);
  }

  Database& db_;
  const PrimaryAddress primary_;
  httplib::Client client_;
  // Used by the thread that follows, and by nobody else.
  std::map<std::string, Follower> followed_;   // the collections in use
  std::map<std::string, Follower> copies_;     // new ones being filled, not in use yet
  mutable std::mutex mu_;   // guards what follows
  std::condition_variable wake_;
  bool stopping_ = false, connected_ = false;
  std::string error_;
  std::optional<std::chrono::steady_clock::time_point> synced_;
  std::map<std::string, Progress> progress_;
  std::thread thread_;
};

}  // namespace quarry
