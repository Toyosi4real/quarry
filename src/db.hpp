// The set of collections, each in its own folder under the data directory.
#pragma once
#include <map>
#include <memory>
#include <set>

#include <sys/file.h>

#include "collection.hpp"

namespace quarry {

struct Conflict : std::runtime_error { using std::runtime_error::runtime_error; };

inline bool validName(const std::string& s) {
  if (s.empty() || s.size() > 48) return false;
  for (char c : s) if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) return false;
  return true;
}

// Holds a data directory for one process at a time. Two servers appending to
// the same logs would overwrite each other's records. The system lets go of the
// lock when the process ends, however it ends, so it never has to be cleared.
class DirectoryLock {
 public:
  explicit DirectoryLock(const std::string& file) : fd_(::open(file.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644)) {
    if (fd_ < 0) throw std::runtime_error("cannot open " + file + ": " + std::strerror(errno));
    if (::flock(fd_, LOCK_EX | LOCK_NB) == 0) return;
    const int err = errno;
    ::close(fd_);
    if (err == EWOULDBLOCK) throw std::runtime_error("another quarry server is using this data directory; stop it, or give this one its own with --data");
    throw std::runtime_error("cannot lock " + file + ": " + std::strerror(err));
  }
  ~DirectoryLock() { ::close(fd_); }
  DirectoryLock(const DirectoryLock&) = delete;
  DirectoryLock& operator=(const DirectoryLock&) = delete;

 private:
  int fd_;
};

class Database {
 public:
  // An empty `dir` keeps everything in memory. `embeds` says which embedding
  // endpoints collections may call.
  explicit Database(std::string dir, EmbedPolicy embeds = {}) : dir_(std::move(dir)), embeds_(std::move(embeds)) {
    if (dir_.empty()) return;
    // Made private to its owner, as the documents in it may be. One that is
    // already there keeps the permissions it was given.
    if (!fs::exists(dir_)) {
      fs::create_directories(dir_);
      fs::permissions(dir_, fs::perms::owner_all);
    }
    fs::create_directories(dir_ + "/.quarry");
    lock_ = std::make_unique<DirectoryLock>(dir_ + "/.quarry/lock");
    std::vector<fs::path> dropped;   // left by a deletion, or a copy of a primary's collection, that was interrupted
    for (const auto& entry : fs::directory_iterator(dir_ + "/.quarry"))
      for (const char* kind : {"dropped-", "incoming-"})
        if (entry.path().filename().string().rfind(kind, 0) == 0) dropped.push_back(entry.path());
    for (const auto& path : dropped) { std::error_code ec; fs::remove_all(path, ec); }
    for (const auto& entry : fs::directory_iterator(dir_)) {
      if (!entry.is_directory()) continue;
      const std::string folder = entry.path().filename().string();
      std::ifstream f(entry.path() / "config.json");
      if (!f) {
        // A folder with a log but no settings held a collection once; any other folder is not ours.
        if (fs::exists(entry.path() / "docs.log")) skipped_.push_back({folder, "config.json is missing"});
        continue;
      }
      json j = json::parse(f, nullptr, false);
      Config cfg;
      try { cfg = parseConfig(j); } catch (const std::exception& e) {
        skipped_.push_back({folder, j.is_discarded() ? "config.json is not valid JSON" : std::string("config.json: ") + e.what()});
        continue;
      }
      if (cfg.name != folder) {
        skipped_.push_back({folder, "config.json names a different collection, '" + cfg.name + "'"});
        continue;
      }
      // One collection that cannot be opened must not keep the others offline.
      try { collections_[cfg.name] = std::make_shared<Collection>(cfg, entry.path().string(), embeds_); }
      catch (const std::exception& e) { skipped_.push_back({folder, e.what()}); }
    }
  }

  // Folders in the data directory that look like collections but could not be
  // loaded, with the reason. Their files are left alone.
  const std::vector<std::pair<std::string, std::string>>& skipped() const { return skipped_; }

  static Config parseConfig(const json& j) {
    if (!j.is_object()) throw std::invalid_argument("collection settings must be an object");
    Config c;
    if (!j.contains("name") || !j["name"].is_string()) throw std::invalid_argument("'name' is required");
    c.name = j["name"].get<std::string>();
    if (!validName(c.name)) throw std::invalid_argument("'name' must be 1 to 48 characters from a-z, 0-9, '-' and '_'");
    auto whole = [&](const char* key, long long lo, long long hi, long long fallback) {
      if (!j.contains(key) || j[key].is_null()) return fallback;
      if (!j[key].is_number_integer() || j[key].get<long long>() < lo || j[key].get<long long>() > hi)
        throw std::invalid_argument(std::string("'") + key + "' must be a whole number from " + std::to_string(lo) + " to " + std::to_string(hi));
      return j[key].get<long long>();
    };
    c.dim = uint32_t(whole("dim", 2, 4096, 384));
    c.M = int(whole("m", 4, 64, 16));
    c.efConstruction = int(whole("ef_construction", 8, 1000, 200));
    if (j.contains("metric") && !j["metric"].is_null()) {
      if (!j["metric"].is_string() || !parseMetric(j["metric"].get<std::string>(), c.metric))
        throw std::invalid_argument("'metric' must be cosine, dot or l2");
    }
    if (j.contains("embedder") && !j["embedder"].is_null()) {
      if (!j["embedder"].is_string() || (j["embedder"] != "hash" && j["embedder"] != "http" && j["embedder"] != "none"))
        throw std::invalid_argument("'embedder' must be hash, http or none");
      c.embedder = j["embedder"].get<std::string>();
    }
    const bool remote = c.embedder == "http";
    for (const auto& [key, to] : {std::pair<const char*, std::string*>{"endpoint", &c.endpoint}, {"model", &c.model}}) {
      const bool given = j.contains(key) && !j[key].is_null();
      if (given && !remote) throw std::invalid_argument(std::string("'") + key + "' goes with \"embedder\": \"http\"");
      if (!remote) continue;
      if (!given || !j[key].is_string() || j[key].get_ref<const std::string&>().empty()) throw std::invalid_argument(std::string("the http embedder needs '") + key + "'");
      *to = j[key].get<std::string>();
    }
    if (c.model.size() > 200) throw std::invalid_argument("'model' is longer than 200 bytes");
    if (remote) Endpoint::parse(c.endpoint);
    else if (j.contains("embed_batch") && !j["embed_batch"].is_null()) throw std::invalid_argument("'embed_batch' goes with \"embedder\": \"http\"");
    c.embedBatch = int(whole("embed_batch", 1, 2048, 64));
    if (j.contains("quantisation") && !j["quantisation"].is_null()) {
      if (!j["quantisation"].is_string() || (j["quantisation"] != "none" && j["quantisation"] != "int8"))
        throw std::invalid_argument("'quantisation' must be none or int8");
      c.quantisation = j["quantisation"].get<std::string>();
    }
    return c;
  }

  std::shared_ptr<Collection> create(const Config& cfg) {
    if (cfg.embedder == "http")
      if (const Endpoint e = Endpoint::parse(cfg.endpoint); !embeds_.allows(e))
        throw std::invalid_argument("this server may only call embedding endpoints on its own machine; start it with --embed-host " + e.place() + " to allow this one");
    std::lock_guard lk(mu_);
    if (collections_.count(cfg.name) || held_.count(cfg.name)) throw Conflict("a collection named '" + cfg.name + "' already exists");
    std::string path;
    if (!dir_.empty()) {
      path = dir_ + "/" + cfg.name;
      // A folder that was skipped at start still holds someone's documents:
      // opening its log under new settings would misread or overwrite them.
      if (fs::exists(path + "/docs.log"))
        throw Conflict("the data directory already has a '" + cfg.name + "' folder that could not be loaded; repair or remove it first");
      fs::create_directories(path);
      writeFileAtomically(path + "/config.json", cfg.toJson().dump(2) + "\n");
      syncDirectory(dir_);
    }
    auto c = std::make_shared<Collection>(cfg, path, embeds_);
    collections_[cfg.name] = c;
    return c;
  }

  const std::string& dir() const { return dir_; }

  // Takes over a folder prepared elsewhere on the same disk (a restored
  // snapshot) as the collection `cfg.name`: moves it into the data directory
  // and loads it. The name is held while it loads, which can take a moment,
  // without making every other request wait.
  std::shared_ptr<Collection> adopt(const Config& cfg, const std::string& staged) {
    if (dir_.empty()) throw std::invalid_argument("this server keeps everything in memory, so there is nowhere to restore to");
    const std::string path = dir_ + "/" + cfg.name;
    {
      std::lock_guard lk(mu_);
      if (collections_.count(cfg.name) || held_.count(cfg.name)) throw Conflict("a collection named '" + cfg.name + "' already exists");
      if (fs::exists(path)) throw Conflict("the data directory already has a '" + cfg.name + "' folder; repair or remove it first");
      held_.insert(cfg.name);
    }
    std::shared_ptr<Collection> c;
    try {
      writeFileAtomically(staged + "/config.json", cfg.toJson().dump(2) + "\n");
      syncFile(staged + "/docs.log");
      fs::rename(staged, path);
      syncDirectory(dir_);
      c = std::make_shared<Collection>(cfg, path, embeds_);
    } catch (...) {
      std::error_code ec;
      fs::remove_all(path, ec);
      std::lock_guard lk(mu_);
      held_.erase(cfg.name);
      throw;
    }
    std::lock_guard lk(mu_);
    held_.erase(cfg.name);
    collections_[cfg.name] = c;
    return c;
  }

  // Starts an empty collection out of sight, to be filled and then put in place
  // with install(). Left behind, it is removed at the next start.
  std::shared_ptr<Collection> stage(const Config& cfg) {
    const std::string path = dir_ + "/.quarry/incoming-" + cfg.name;
    fs::remove_all(path);
    fs::create_directories(path);
    writeFileAtomically(path + "/config.json", cfg.toJson().dump(2) + "\n");
    return std::make_shared<Collection>(cfg, path, embeds_);
  }

  // Removes the files of a staged collection that is not wanted after all.
  void unstage(const std::string& name) {
    std::error_code ec;
    fs::remove_all(dir_ + "/.quarry/incoming-" + name, ec);
  }

  // Puts a staged collection where it belongs, in place of the one of that name
  // if there is one. That one answers until the moment they change places, and
  // requests that still hold it can finish.
  void install(const std::shared_ptr<Collection>& staged) {
    const std::string name = staged->config().name, path = dir_ + "/" + name, aside = dir_ + "/.quarry/dropped-" + name;
    if (const auto old = find(name)) old->close();
    fs::remove_all(aside);
    if (fs::exists(path)) fs::rename(path, aside);
    staged->moveTo(path);
    syncDirectory(dir_);
    {
      std::lock_guard lk(mu_);
      collections_[name] = staged;
    }
    std::error_code ec;
    fs::remove_all(aside, ec);
  }

  std::shared_ptr<Collection> find(const std::string& name) const {
    std::lock_guard lk(mu_);
    auto it = collections_.find(name);
    return it == collections_.end() ? nullptr : it->second;
  }

  std::shared_ptr<Collection> get(const std::string& name) const {
    auto c = find(name);
    if (!c) throw NotFound("no collection named '" + name + "'");
    return c;
  }

  // Deletes a collection and its files. The name stays taken until the files
  // are gone, so a new collection of that name never shares a folder with it.
  bool drop(const std::string& name) {
    std::shared_ptr<Collection> c;
    {
      std::lock_guard lk(mu_);
      auto it = collections_.find(name);
      if (it == collections_.end()) return false;
      c = it->second;
      collections_.erase(it);
      held_.insert(name);
    }
    struct Release {
      Database& db; const std::string& name;
      ~Release() { std::lock_guard lk(db.mu_); db.held_.erase(name); }
    } release{*this, name};
    c->close();   // waits for a write or compaction still under way
    if (dir_.empty()) return true;
    // Moved aside in one step before it is taken apart: a crash half-way must
    // not leave a folder that looks like a damaged collection.
    const std::string path = dir_ + "/" + name, aside = dir_ + "/.quarry/dropped-" + name;
    std::error_code ec;
    fs::remove_all(aside, ec);
    fs::rename(path, aside, ec);
    if (ec) throw std::runtime_error("cannot delete the files in " + path + " (" + ec.message() + "); the collection will be back at the next start unless they are removed");
    fs::remove_all(aside, ec);   // what cannot be removed now is tried again at the next start
    return true;
  }

  std::vector<std::shared_ptr<Collection>> list() const {
    std::lock_guard lk(mu_);
    std::vector<std::shared_ptr<Collection>> out;
    for (auto& [name, c] : collections_) out.push_back(c);
    return out;
  }

  void checkpointAll() { for (auto& c : list()) c->checkpoint(); }
  // Compacts every collection that has become mostly deleted entries, and
  // tells `done(name, dropped, documents)` about each.
  void compactDue(const std::function<void(const std::string&, size_t, size_t)>& done) {
    for (auto& c : list()) {
      const size_t dropped = c->compactIfDue();
      if (dropped) done(c->config().name, dropped, c->count());
    }
  }
  // Saves every graph that changed. Returns the names of those it could not save.
  std::vector<std::string> flushAll() {
    std::vector<std::string> failed;
    for (auto& c : list()) if (!c->flush()) failed.push_back(c->config().name);
    return failed;
  }

 private:
  std::string dir_;
  EmbedPolicy embeds_;
  std::unique_ptr<DirectoryLock> lock_;   // none when everything is in memory
  mutable std::mutex mu_;
  std::map<std::string, std::shared_ptr<Collection>> collections_;
  std::set<std::string> held_;   // names being restored or deleted: taken, but not in the list
  std::vector<std::pair<std::string, std::string>> skipped_;
};

}  // namespace quarry
