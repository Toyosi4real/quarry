// The set of collections, each in its own folder under the data directory.
#pragma once
#include <map>
#include <memory>

#include "collection.hpp"

namespace quarry {

struct NotFound : std::runtime_error { using std::runtime_error::runtime_error; };
struct Conflict : std::runtime_error { using std::runtime_error::runtime_error; };

inline bool validName(const std::string& s) {
  if (s.empty() || s.size() > 48) return false;
  for (char c : s) if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) return false;
  return true;
}

class Database {
 public:
  // An empty `dir` keeps everything in memory.
  explicit Database(std::string dir) : dir_(std::move(dir)) {
    if (dir_.empty()) return;
    fs::create_directories(dir_);
    for (const auto& entry : fs::directory_iterator(dir_)) {
      if (!entry.is_directory()) continue;
      std::ifstream f(entry.path() / "config.json");
      if (!f) continue;
      json j = json::parse(f, nullptr, false);
      Config cfg;
      try { cfg = parseConfig(j); } catch (const std::exception&) { continue; }
      if (cfg.name != entry.path().filename().string()) continue;
      collections_[cfg.name] = std::make_shared<Collection>(cfg, entry.path().string());
    }
  }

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
      if (!j["embedder"].is_string() || (j["embedder"] != "hash" && j["embedder"] != "none"))
        throw std::invalid_argument("'embedder' must be hash or none");
      c.embedder = j["embedder"].get<std::string>();
    }
    return c;
  }

  std::shared_ptr<Collection> create(const Config& cfg) {
    std::lock_guard lk(mu_);
    if (collections_.count(cfg.name)) throw Conflict("a collection named '" + cfg.name + "' already exists");
    std::string path;
    if (!dir_.empty()) {
      path = dir_ + "/" + cfg.name;
      fs::create_directories(path);
      std::ofstream f(path + "/config.json", std::ios::trunc);
      f << cfg.toJson().dump(2) << "\n";
      if (!f) throw std::runtime_error("cannot write " + path + "/config.json");
    }
    auto c = std::make_shared<Collection>(cfg, path);
    collections_[cfg.name] = c;
    return c;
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

  bool drop(const std::string& name) {
    std::shared_ptr<Collection> c;
    {
      std::lock_guard lk(mu_);
      auto it = collections_.find(name);
      if (it == collections_.end()) return false;
      c = it->second;
      collections_.erase(it);
    }
    if (!dir_.empty()) { std::error_code ec; fs::remove_all(dir_ + "/" + name, ec); }
    return true;
  }

  std::vector<std::shared_ptr<Collection>> list() const {
    std::lock_guard lk(mu_);
    std::vector<std::shared_ptr<Collection>> out;
    for (auto& [name, c] : collections_) out.push_back(c);
    return out;
  }

  void flushAll() { for (auto& c : list()) c->flush(); }

 private:
  std::string dir_;
  mutable std::mutex mu_;
  std::map<std::string, std::shared_ptr<Collection>> collections_;
};

}  // namespace quarry
