// Server administration: API keys with roles, and the audit trail of admin
// actions, snapshots of collections, request metrics and the slow query log.
// What has to outlast a restart lives in a ".quarry" folder
// inside the data directory, a name no collection can have, so it never
// collides with one.
#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <sys/resource.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#endif

#include "db.hpp"

namespace quarry {

// Compares every byte even after a mismatch, so the time taken does not show
// how much of a guessed key was right.
inline bool sameSecret(const std::string& a, const std::string& b) {
  if (a.size() != b.size()) return false;
  unsigned char diff = 0;
  for (size_t i = 0; i < a.size(); ++i) diff |= static_cast<unsigned char>(a[i] ^ b[i]);
  return diff == 0;
}

// SHA-256 (FIPS 180-4).
inline std::array<uint8_t, 32> sha256(std::string_view data) {
  static const uint32_t k[64] = {
      0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
      0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
      0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
      0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
      0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
      0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
      0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
      0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
  uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  auto rotr = [](uint32_t x, int n) { return (x >> n) | (x << (32 - n)); };

  std::string msg(data);
  const uint64_t bits = uint64_t(data.size()) * 8;
  msg.push_back(char(0x80));
  while (msg.size() % 64 != 56) msg.push_back('\0');
  for (int i = 7; i >= 0; --i) msg.push_back(char((bits >> (i * 8)) & 0xFF));

  for (size_t off = 0; off < msg.size(); off += 64) {
    uint32_t w[64];
    for (size_t i = 0; i < 16; ++i) {
      const unsigned char* p = reinterpret_cast<const unsigned char*>(msg.data()) + off + i * 4;
      w[i] = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
    }
    for (size_t i = 16; i < 64; ++i) {
      const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
      const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (size_t i = 0; i < 64; ++i) {
      const uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
      const uint32_t ch = (e & f) ^ (~e & g);
      const uint32_t t1 = hh + s1 + ch + k[i] + w[i];
      const uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
      const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      const uint32_t t2 = s0 + maj;
      hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
  }
  std::array<uint8_t, 32> out{};
  for (size_t i = 0; i < 8; ++i)
    for (size_t j = 0; j < 4; ++j) out[i * 4 + j] = uint8_t(h[i] >> (24 - 8 * j));
  return out;
}

inline std::string toHex(const uint8_t* data, size_t n) {
  static const char digits[] = "0123456789abcdef";
  std::string out;
  out.reserve(n * 2);
  for (size_t i = 0; i < n; ++i) { out.push_back(digits[data[i] >> 4]); out.push_back(digits[data[i] & 15]); }
  return out;
}

inline std::string sha256Hex(std::string_view data) {
  const auto digest = sha256(data);
  return toHex(digest.data(), digest.size());
}

inline long long nowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

// What a caller may do: search and fetch, or everything.
enum class Role { None, Read, Write };
inline const char* roleName(Role r) { return r == Role::Write ? "write" : r == Role::Read ? "read" : "none"; }

struct ApiKey {
  std::string id, name, prefix, hash;
  Role role = Role::Read;
  long long created = 0;   // milliseconds since 1970
  long long lastUsed = 0;  // since this start; 0 = not yet

  json toJson() const {
    return {{"id", id}, {"name", name}, {"role", roleName(role)}, {"prefix", prefix}, {"created", created},
            {"last_used", lastUsed ? json(lastUsed) : json()}};
  }
};

// API keys. A key is shown once, when it is made; only its SHA-256 is kept,
// in memory and on disk. Keys are 192 random bits, so a plain hash is enough:
// there is nothing shorter to guess than the hash itself.
class KeyStore {
 public:
  static constexpr size_t kMaxKeys = 200;

  // An empty `file` keeps keys in memory. A file that exists but cannot be
  // read is an error: starting without the keys would open the server.
  explicit KeyStore(std::string file) : file_(std::move(file)) {
    if (file_.empty() || !fs::exists(file_)) return;
    std::ifstream f(file_);
    json j = json::parse(f, nullptr, false);
    if (!j.is_object() || !j.contains("keys") || !j["keys"].is_array())
      throw std::runtime_error(file_ + " is not a valid key file; repair or remove it (removing it removes every key)");
    for (const json& e : j["keys"]) {
      ApiKey k;
      const bool whole = e.is_object() && e.contains("id") && e["id"].is_string() && e.contains("hash") && e["hash"].is_string() &&
                         e.contains("role") && e["role"].is_string() && (e["role"] == "read" || e["role"] == "write");
      if (!whole || e["hash"].get<std::string>().size() != 64)
        throw std::runtime_error(file_ + " holds a key entry that cannot be read; repair or remove it");
      k.id = e["id"].get<std::string>();
      k.hash = e["hash"].get<std::string>();
      k.role = e["role"] == "write" ? Role::Write : Role::Read;
      if (e.contains("name") && e["name"].is_string()) k.name = e["name"].get<std::string>();
      if (e.contains("prefix") && e["prefix"].is_string()) k.prefix = e["prefix"].get<std::string>();
      if (e.contains("created") && e["created"].is_number_integer()) k.created = e["created"].get<long long>();
      keys_.push_back(std::move(k));
    }
  }

  bool persistent() const { return !file_.empty(); }
  size_t size() const { std::lock_guard lk(mu_); return keys_.size(); }
  size_t count(Role role) const {
    std::lock_guard lk(mu_);
    return role == Role::Write ? writers() : keys_.size() - writers();
  }

  json list() const {
    std::lock_guard lk(mu_);
    json out = json::array();
    for (const ApiKey& k : keys_) out.push_back(k.toJson());
    return out;
  }

  static bool parseRole(const std::string& s, Role& out) {
    if (s == "read") { out = Role::Read; return true; }
    if (s == "write") { out = Role::Write; return true; }
    return false;
  }

  // Makes a key and returns it with its secret, which is not kept anywhere.
  // Once a key exists the API is closed to everyone without one, so unless the
  // server can be managed some other way (`managed`: it was given a key at
  // start) there must always be a read-write key. That is checked here, with the
  // list locked, so that two calls at once cannot each rely on the other's key.
  std::pair<ApiKey, std::string> create(const std::string& name, Role role, bool managed = true) {
    if (role != Role::Read && role != Role::Write) throw std::invalid_argument("'role' must be read or write");
    if (name.empty() || characters(name) > 64) throw std::invalid_argument("'name' must be 1 to 64 characters");
    for (unsigned char c : name) if (c < 32 || c == 127) throw std::invalid_argument("'name' must not contain control characters");
    const std::string secret = "qk_" + randomHex(24);
    ApiKey k;
    k.id = randomHex(4);
    k.name = name;
    k.role = role;
    k.prefix = secret.substr(0, 9);
    k.hash = sha256Hex(secret);
    k.created = nowMs();
    std::lock_guard lk(mu_);
    if (role == Role::Read && !managed && writers() == 0)
      throw std::invalid_argument("the first key must be read-write, or nobody could manage the server once keys are enforced");
    if (keys_.size() >= kMaxKeys) throw std::invalid_argument("at most " + std::to_string(kMaxKeys) + " keys; revoke one first");
    for (const ApiKey& other : keys_) if (other.id == k.id) throw std::runtime_error("could not make a key; try again");
    keys_.push_back(k);
    try { saveLocked(); } catch (...) { keys_.pop_back(); throw; }
    return {k, secret};
  }

  // Removes a key; it stops working at once. Returns the key removed.
  std::optional<ApiKey> revoke(const std::string& id, bool managed = true) {
    std::lock_guard lk(mu_);
    for (size_t i = 0; i < keys_.size(); ++i) {
      if (keys_[i].id != id) continue;
      if (keys_[i].role == Role::Write && !managed && writers() == 1 && keys_.size() > 1)
        throw Conflict("this is the last read-write key: revoke the read-only keys first, or make another read-write key");
      ApiKey gone = keys_[i];
      keys_.erase(keys_.begin() + std::ptrdiff_t(i));
      try { saveLocked(); } catch (...) { keys_.insert(keys_.begin() + std::ptrdiff_t(i), gone); throw; }
      return gone;
    }
    return std::nullopt;
  }

  std::optional<ApiKey> find(const std::string& id) const {
    std::lock_guard lk(mu_);
    for (const ApiKey& k : keys_) if (k.id == id) return k;
    return std::nullopt;
  }

  // The key this secret belongs to. The secret is hashed and the hash is
  // compared with every stored one in constant time, without stopping at a
  // match, so the time taken says nothing about which keys exist.
  std::optional<ApiKey> match(std::string_view secret) const {
    const std::string hash = sha256Hex(secret);
    std::lock_guard lk(mu_);
    ApiKey* found = nullptr;
    for (ApiKey& k : keys_) if (sameSecret(k.hash, hash)) found = &k;
    if (!found) return std::nullopt;
    found->lastUsed = nowMs();
    return *found;
  }

 private:
  static std::string randomHex(size_t bytes) {
    std::random_device rd;
    std::vector<uint8_t> raw(bytes);
    for (size_t i = 0; i < bytes; i += 4) {
      const uint32_t r = rd();
      for (size_t j = 0; j < 4 && i + j < bytes; ++j) raw[i + j] = uint8_t(r >> (8 * j));
    }
    return toHex(raw.data(), raw.size());
  }

  size_t writers() const {
    return size_t(std::count_if(keys_.begin(), keys_.end(), [](const ApiKey& k) { return k.role == Role::Write; }));
  }

  void saveLocked() {
    if (file_.empty()) return;
    json list = json::array();
    for (const ApiKey& k : keys_)
      list.push_back({{"id", k.id}, {"name", k.name}, {"role", roleName(k.role)}, {"prefix", k.prefix},
                      {"hash", k.hash}, {"created", k.created}});
    writeFileAtomically(file_, json{{"keys", list}}.dump(2) + "\n", true);
  }

  std::string file_;
  mutable std::mutex mu_;
  mutable std::vector<ApiKey> keys_;
};

// Who made a request: a named key, the key the server was started with, or
// nobody in particular when the server is open.
struct Caller {
  Role role = Role::None;
  std::string kind = "none";  // "key", "server-key", "open" or "none"
  std::string id, name;

  json toJson() const {
    json j = {{"kind", kind}};
    if (kind == "key") { j["id"] = id; j["name"] = name; }
    return j;
  }
};

// How much of the audit trail is kept on disk: at most `bytes`, spread over at
// most `files` files.
struct AuditLimits {
  uint64_t bytes = 20u << 20;
  size_t files = 5;
};

// The audit trail: one record per admin action, appended to a checksummed log
// and flushed to disk before the action is reported as done. A full log is
// renamed to audit.log.1, the one before it to audit.log.2 and so on, and the
// oldest is deleted to make room, so together they never pass the limit.
class AuditLog {
 public:
  static constexpr size_t kKept = 2000;      // most recent entries held in memory
  static constexpr size_t kMaxEntry = 8000;  // bytes; a longer one loses its details

  explicit AuditLog(const std::string& file, AuditLimits limits = {}) : file_(file), limits_(limits) {
    if (limits_.files < 2) throw std::invalid_argument("the audit log needs at least 2 files, or a full one would take the whole trail with it");
    if (perFile() < kMaxEntry + kHead) throw std::invalid_argument("the audit log needs at least " + std::to_string(kMaxEntry + kHead) + " bytes for each of its files");
    if (file_.empty()) return;
    std::error_code ec;
    fs::remove(file_ + ".tmp", ec);   // left by a trim that a crash interrupted
    findOlder();
    for (auto it = older_.rbegin(); it != older_.rend(); ++it) {
      const Wal::Scan found = Wal::scan(pathOf(it->number), [&](std::string_view payload, uint64_t) { load(*it, payload); });
      if (found.error || found.good < found.fileSize)
        std::fprintf(stderr, "quarry: %s is damaged; the %llu entries before the damage are shown\n", pathOf(it->number).c_str(), static_cast<unsigned long long>(it->entries));
    }
    wal_.open(file_, [this](std::string_view payload, uint64_t) { load(current_, payload); });
    // The limits may be lower than last time, and the log of a version that
    // had none can be of any size. Should this fail, the next entry tries again.
    try {
      while (older_.size() > limits_.files - 1 || (!older_.empty() && bytesLocked() > limits_.bytes)) dropOldest();
      if (wal_.size() > limits_.bytes) trimCurrent();
    } catch (const std::exception& err) {
      std::fprintf(stderr, "quarry: the audit log is larger than its limit: %s\n", err.what());
    }
  }

  bool persistent() const { return !file_.empty(); }
  const std::string& file() const { return file_; }
  // Entries kept, in every file; not those deleted to make room.
  uint64_t total() const { std::lock_guard lk(mu_); return total_; }

  void record(const Caller& who, const std::string& from, const std::string& action, const std::string& target,
              json detail, bool ok) {
    // A refused request can carry a name of any length.
    json e = {{"at", nowMs()}, {"action", action}, {"target", clip(target, 300)}, {"actor", who.toJson()},
              {"from", from}, {"ok", ok}, {"detail", std::move(detail)}};
    std::string text = e.dump(-1, ' ', false, json::error_handler_t::replace);
    if (text.size() > kMaxEntry) {
      json less = {{"shortened", true}};
      if (e["detail"].is_object() && e["detail"].contains("error") && e["detail"]["error"].is_string())
        less["error"] = clip(e["detail"]["error"].get<std::string>(), 500);
      e["detail"] = std::move(less);
      text = e.dump(-1, ' ', false, json::error_handler_t::replace);
    }
    std::lock_guard lk(mu_);
    if (persistent()) {
      // The action has already happened; failing to note it must not undo it
      // or hide it from the caller, so the entry is kept in memory regardless.
      try {
        if (!wal_.isOpen()) wal_.open(file_, [](std::string_view, uint64_t) {});
        const uint64_t need = kHead + text.size();
        if (wal_.size() > 0 && wal_.size() + need > perFile()) rotate();
        while (!older_.empty() && bytesLocked() + need > limits_.bytes) dropOldest();
        wal_.append(text);
        wal_.sync();
      } catch (const std::exception& err) { std::fprintf(stderr, "quarry: audit entry not written to %s: %s\n", file_.c_str(), err.what()); }
    }
    note(current_, std::move(e));
  }

  // Newest first.
  json recent(size_t limit) const {
    std::lock_guard lk(mu_);
    json out = json::array();
    for (auto it = entries_.rbegin(); it != entries_.rend() && out.size() < limit; ++it) out.push_back(*it);
    return out;
  }

  // What is kept: the times of the oldest and newest entries, and the space
  // they take out of what they may.
  json retained() const {
    std::lock_guard lk(mu_);
    json oldest, newest;
    if (!entries_.empty()) {
      newest = entries_.back().value("at", json());
      oldest = entries_.front().value("at", json());
    }
    if (persistent()) {
      if (current_.entries) oldest = current_.first;
      for (const File& f : older_) if (f.entries) oldest = f.first;
    }
    json out = {{"oldest", oldest}, {"newest", newest}};
    if (persistent()) {
      out["bytes"] = bytesLocked();
      out["max_bytes"] = limits_.bytes;
      out["files"] = older_.size() + 1;
      out["max_files"] = limits_.files;
    }
    return out;
  }

 private:
  static constexpr uint64_t kHead = 8;   // what the log adds to each record

  struct File {
    unsigned number = 0;     // audit.log.<number>; 0 for the one being written
    uint64_t bytes = 0;      // kept for the older files only
    uint64_t entries = 0;
    json first;              // when its first entry was made
  };

  uint64_t perFile() const { return limits_.files ? limits_.bytes / limits_.files : 0; }
  std::string pathOf(unsigned number) const { return number ? file_ + "." + std::to_string(number) : file_; }
  uint64_t bytesLocked() const {
    uint64_t n = wal_.size();
    for (const File& f : older_) n += f.bytes;
    return n;
  }

  void load(File& f, std::string_view payload) {
    json e = json::parse(payload.begin(), payload.end(), nullptr, false);
    if (e.is_object()) note(f, std::move(e));
  }

  void note(File& f, json e) {
    if (f.entries++ == 0) f.first = e.value("at", json());
    ++total_;
    entries_.push_back(std::move(e));
    if (entries_.size() > kKept) {
      entries_.pop_front();
      if (!persistent()) --total_;
    }
  }

  void findOlder() {
    const std::string prefix = fs::path(file_).filename().string() + ".";
    std::error_code ec;
    for (fs::directory_iterator it(parentOf(file_), ec), end; !ec && it != end; it.increment(ec)) {
      const std::string name = it->path().filename().string();
      if (name.rfind(prefix, 0) != 0) continue;
      const std::string digits = name.substr(prefix.size());
      if (digits.empty() || digits.size() > 6 || digits[0] == '0' || digits.find_first_not_of("0123456789") != std::string::npos) continue;
      std::error_code e2;
      if (!it->is_regular_file(e2)) continue;
      File f;
      f.number = unsigned(std::stoul(digits));
      f.bytes = uint64_t(it->file_size(e2));
      if (e2) continue;
      older_.push_back(std::move(f));
    }
    std::sort(older_.begin(), older_.end(), [](const File& a, const File& b) { return a.number < b.number; });
  }

  void dropOldest() {
    const File& f = older_.back();
    std::error_code ec;
    fs::remove(pathOf(f.number), ec);
    if (ec) throw std::runtime_error("cannot delete " + pathOf(f.number) + ": " + ec.message());
    forget(f.entries);
    older_.pop_back();
  }

  // Takes the oldest `n` entries off the count, and out of memory if they
  // were still held there.
  void forget(uint64_t n) {
    total_ -= std::min(n, total_);
    while (entries_.size() > total_) entries_.pop_front();
  }

  void move(const std::string& from, const std::string& to) {
    if (std::rename(from.c_str(), to.c_str()) != 0)
      throw std::runtime_error("cannot rename " + from + " to " + to + ": " + std::strerror(errno));
  }

  // Starts a new file. What is known about each one changes with its name, so
  // that a step that fails leaves a state the next entry can carry on from.
  void rotate() {
    while (older_.size() > limits_.files - 2) dropOldest();
    wal_.close();
    // A crash half-way through the renames leaves a number unused, and only
    // the files before that gap have to move.
    size_t moving = 0;
    while (moving < older_.size() && older_[moving].number == moving + 1) ++moving;
    for (size_t i = moving; i-- > 0;) {
      move(pathOf(older_[i].number), pathOf(older_[i].number + 1));
      ++older_[i].number;
    }
    move(file_, pathOf(1));
    File full = std::move(current_);
    full.number = 1;
    full.bytes = wal_.size();
    older_.push_front(std::move(full));
    current_ = File{};
    wal_.open(file_, [](std::string_view, uint64_t) {});
    syncDirectory(parentOf(file_));
  }

  // Cuts a single file that is over the limit by itself down to its newest
  // entries, leaving room for one more file.
  void trimCurrent() {
    const uint64_t room = limits_.bytes - perFile();
    std::deque<std::string> keep;
    uint64_t bytes = 0;
    Wal::scan(file_, [&](std::string_view payload, uint64_t) {
      keep.emplace_back(payload);
      bytes += kHead + payload.size();
      while (bytes > room) { bytes -= kHead + keep.front().size(); keep.pop_front(); }
    });
    const std::string tmp = file_ + ".tmp";
    Wal out;
    out.open(tmp, [](std::string_view, uint64_t) {});
    for (const std::string& payload : keep) out.append(payload);
    out.sync();
    out.close();
    wal_.close();
    move(tmp, file_);
    syncDirectory(parentOf(file_));
    entries_.clear();
    total_ = 0;
    current_ = File{};
    wal_.open(file_, [this](std::string_view payload, uint64_t) { load(current_, payload); });
  }

  std::string file_;
  AuditLimits limits_;
  mutable std::mutex mu_;
  Wal wal_;
  File current_;
  std::deque<File> older_;   // newest first
  std::deque<json> entries_;
  uint64_t total_ = 0;
};

// A snapshot name becomes a folder name, so it is held to the same letters as
// a collection name: no dots, slashes or anything else a path could be built
// from.
inline bool validSnapshotName(const std::string& s) {
  if (s.empty() || s.size() > 80) return false;
  for (char c : s) if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) return false;
  return true;
}

// Snapshots: whole copies of a collection (settings, log and graph) kept in
// their own folder, each with a manifest listing the files and their
// checksums. A snapshot is written under a temporary name and renamed when
// complete, so a half-written one is never listed or restored.
class Snapshots {
 public:
  // An empty `dir` means there is no data directory and so no snapshots.
  explicit Snapshots(std::string dir) : dir_(std::move(dir)) {
    if (dir_.empty()) return;
    fs::create_directories(dir_);
    // Anything left by a snapshot or restore that a crash interrupted.
    std::error_code ec;
    fs::remove_all(staging(), ec);
    for (const auto& entry : fs::directory_iterator(dir_, ec))
      if (entry.path().filename().string().rfind(".partial-", 0) == 0) { std::error_code e2; fs::remove_all(entry.path(), e2); }
  }

  bool available() const { return !dir_.empty(); }
  const std::string& dir() const { return dir_; }

  // Newest first.
  json list() const {
    json out = json::array();
    if (dir_.empty()) return out;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(dir_, ec)) {
      const std::string name = entry.path().filename().string();
      if (!entry.is_directory() || !validSnapshotName(name)) continue;
      const json m = manifest(name);
      if (m.is_object()) out.push_back(summary(name, m));
    }
    std::sort(out.begin(), out.end(), [](const json& a, const json& b) {
      return a["created"] != b["created"] ? a["created"].get<long long>() > b["created"].get<long long>() : a["name"] < b["name"];
    });
    return out;
  }

  // Copies `c` into a new snapshot. With no name given, one is made from the
  // collection's name and the time.
  json create(const Collection& c, std::string name) {
    require();
    std::lock_guard lk(mu_);
    if (name.empty()) {
      const std::string base = c.config().name + "-" + stamp();
      name = base;
      for (int i = 2; fs::exists(dir_ + "/" + name); ++i) name = base + "-" + std::to_string(i);
    }
    if (!validSnapshotName(name)) throw std::invalid_argument("a snapshot name must be 1 to 80 characters from a-z, 0-9, '-' and '_'");
    const std::string target = dir_ + "/" + name, partial = dir_ + "/.partial-" + name;
    if (fs::exists(target)) throw Conflict("a snapshot named '" + name + "' already exists");
    std::error_code ec;
    fs::remove_all(partial, ec);
    fs::create_directories(partial);
    try {
      json m = c.exportTo(partial);
      m["format"] = 1;
      m["name"] = name;
      m["collection"] = c.config().name;
      m["created"] = nowMs();
      writeFileAtomically(partial + "/manifest.json", m.dump(2) + "\n");
      syncDirectory(partial);
      fs::rename(partial, target);
      syncDirectory(dir_);
      return summary(name, m);
    } catch (...) {
      fs::remove_all(partial, ec);
      throw;
    }
  }

  // Loads snapshot `name` as a new collection called `as`. Every file is
  // checked against the manifest first, so a damaged snapshot is refused.
  std::shared_ptr<Collection> restore(Database& db, const std::string& name, const std::string& as) {
    require();
    if (!validSnapshotName(name)) throw std::invalid_argument("a snapshot name must be 1 to 80 characters from a-z, 0-9, '-' and '_'");
    if (!validName(as)) throw std::invalid_argument("'as' must be 1 to 48 characters from a-z, 0-9, '-' and '_'");
    std::lock_guard lk(mu_);
    const json m = manifest(name);
    if (!m.is_object()) throw NotFound("no snapshot named '" + name + "'");
    if (db.find(as)) throw Conflict("a collection named '" + as + "' already exists");
    json settings = m.contains("config") ? m["config"] : json();
    if (!settings.is_object()) throw Conflict("snapshot '" + name + "' has no collection settings in its manifest");
    settings["name"] = as;
    Config cfg;
    try { cfg = Database::parseConfig(settings); }
    catch (const std::exception& e) { throw Conflict("snapshot '" + name + "' has settings that cannot be used: " + e.what()); }

    // Only these two files are ever read, by these names: nothing in the
    // manifest decides which paths are opened.
    const std::string from = dir_ + "/" + name;
    for (const char* file : {"docs.log", "graph.snap"}) {
      const json* listed = nullptr;
      if (m.contains("files") && m["files"].is_array())
        for (const json& f : m["files"]) if (f.is_object() && f.value("name", std::string()) == file) listed = &f;
      uint64_t bytes = 0;
      uint32_t crc = 0;
      if (!listed || !(*listed).contains("bytes") || !(*listed).contains("crc32") || !(*listed)["bytes"].is_number_unsigned() ||
          !(*listed)["crc32"].is_number_unsigned() || !fileChecksum(from + "/" + file, bytes, crc) ||
          bytes != (*listed)["bytes"].get<uint64_t>() || crc != (*listed)["crc32"].get<uint32_t>())
        throw Conflict("snapshot '" + name + "' is damaged: " + file + " does not match the size and checksum in its manifest");
    }

    std::error_code ec;
    fs::create_directories(staging());
    const std::string staged = staging() + "/" + as;
    fs::remove_all(staged, ec);
    fs::create_directories(staged);
    try {
      fs::copy_file(from + "/docs.log", staged + "/docs.log");
      fs::copy_file(from + "/graph.snap", staged + "/graph.snap");
      auto c = db.adopt(cfg, staged);
      fs::remove_all(staged, ec);
      return c;
    } catch (...) {
      fs::remove_all(staged, ec);
      throw;
    }
  }

  // Loads what can be read of a collection's damaged-log copies into a new
  // collection called `as`, and fills `report` with what was found. The live
  // collection is not touched: the records in a copy are older than anything
  // written since the damage was found, and something is missing from the
  // middle of them, so replaying them over it could undo a later change or
  // bring back a document whose deletion was the part that was lost.
  std::shared_ptr<Collection> recover(Database& db, const std::string& name, const std::string& as, json& report) {
    if (dir_.empty()) throw std::invalid_argument("this server keeps everything in memory, so there is no damaged log to recover from");
    if (!validName(as)) throw std::invalid_argument("'as' must be 1 to 48 characters from a-z, 0-9, '-' and '_'");
    const auto source = db.get(name);
    std::lock_guard lk(mu_);
    const std::vector<std::string> copies = source->damagedCopies();
    if (copies.empty()) throw Conflict("'" + name + "' has no copy of a damaged log to recover from");
    if (db.find(as)) throw Conflict("a collection named '" + as + "' already exists");
    Config cfg = source->config();
    cfg.name = as;

    std::error_code ec;
    fs::create_directories(staging());
    const std::string staged = staging() + "/" + as;
    fs::remove_all(staged, ec);
    fs::create_directories(staged);
    try {
      uint64_t records = 0, skipped = 0, bytes = 0, unreadable = 0;
      std::set<std::string> written;
      std::vector<std::string> deletedElsewhere;
      json files = json::array();
      {
        Wal log;
        log.open(staged + "/docs.log", [](std::string_view, uint64_t) {});
        for (const std::string& copy : copies) {
          const Wal::Salvage found = Wal::salvage(copy, [&](std::string_view payload) {
            std::string id;
            const int op = Collection::describe(payload, id);
            if (op == 0) { ++unreadable; return; }
            if (op == 1) written.insert(id);
            else if (!written.erase(id)) deletedElsewhere.push_back(id);
            log.append(payload);
          });
          files.push_back({{"name", fs::path(copy).filename().string()}, {"bytes", found.bytes}, {"records", found.records}, {"skipped_bytes", found.skipped}});
          records += found.records; skipped += found.skipped; bytes += found.bytes;
        }
        log.sync();
      }
      auto c = db.adopt(cfg, staged);
      fs::remove_all(staged, ec);
      std::sort(deletedElsewhere.begin(), deletedElsewhere.end());
      deletedElsewhere.erase(std::unique(deletedElsewhere.begin(), deletedElsewhere.end()), deletedElsewhere.end());
      json ids = json::array();
      for (size_t i = 0; i < deletedElsewhere.size() && i < 100; ++i) ids.push_back(deletedElsewhere[i]);
      report = {{"recovered_from", name}, {"files", std::move(files)}, {"bytes", bytes}, {"records", records - unreadable},
                {"skipped_bytes", skipped}, {"records_not_understood", unreadable}, {"documents", c->count()},
                {"deletions_of_other_documents", {{"count", deletedElsewhere.size()}, {"ids", std::move(ids)}}}};
      return c;
    } catch (...) {
      fs::remove_all(staged, ec);
      throw;
    }
  }

  // Deletes a snapshot. Returns what it was, or nothing if there is none.
  std::optional<json> remove(const std::string& name) {
    require();
    if (!validSnapshotName(name)) throw std::invalid_argument("a snapshot name must be 1 to 80 characters from a-z, 0-9, '-' and '_'");
    std::lock_guard lk(mu_);
    const std::string path = dir_ + "/" + name;
    std::error_code ec;
    if (!fs::is_directory(path, ec)) return std::nullopt;
    const json m = manifest(name);
    json was = m.is_object() ? summary(name, m) : json{{"name", name}};
    // Renamed in one step first: a crash half-way must not leave a snapshot
    // that is listed but has lost some of its files. What is left under this
    // name is cleared away at the next start.
    const std::string doomed = dir_ + "/.partial-deleted-" + name;
    fs::remove_all(doomed, ec);
    fs::rename(path, doomed, ec);
    if (ec) throw std::runtime_error("cannot remove " + path + ": " + ec.message());
    syncDirectory(dir_);
    fs::remove_all(doomed, ec);
    return was;
  }

 private:
  void require() const {
    if (dir_.empty()) throw std::invalid_argument("this server keeps everything in memory, so it has nowhere to keep snapshots");
  }
  std::string staging() const { return dir_ + "/.staging"; }

  static std::string stamp() {
    const std::time_t now = std::time(nullptr);
    std::tm utc{};
    gmtime_r(&now, &utc);
    char buf[32];
    std::strftime(buf, sizeof buf, "%Y%m%d-%H%M%S", &utc);
    return buf;
  }

  json manifest(const std::string& name) const {
    std::ifstream f(dir_ + "/" + name + "/manifest.json");
    if (!f) return json();
    json m = json::parse(f, nullptr, false);
    return m.is_object() ? m : json();
  }

  // What a listing shows. The size is what the files take on disk now.
  json summary(const std::string& name, const json& m) const {
    uint64_t bytes = 0;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(dir_ + "/" + name, ec)) {
      std::error_code e2;
      if (entry.is_regular_file(e2)) { const auto n = entry.file_size(e2); if (!e2) bytes += uint64_t(n); }
    }
    if (bytes == 0 && m.contains("files") && m["files"].is_array())
      for (const json& f : m["files"]) if (f.is_object() && f.contains("bytes") && f["bytes"].is_number_unsigned()) bytes += f["bytes"].get<uint64_t>();
    auto whole = [&m](const char* key) { return m.contains(key) && m[key].is_number_integer() ? m[key].get<long long>() : 0LL; };
    const json cfg = m.contains("config") && m["config"].is_object() ? m["config"] : json::object();
    return {{"name", name}, {"collection", m.value("collection", std::string())}, {"created", whole("created")},
            {"documents", whole("documents")}, {"deleted", whole("deleted")}, {"bytes", bytes},
            {"dim", cfg.value("dim", 0)}, {"metric", cfg.value("metric", std::string())}};
  }

  std::string dir_;
  std::mutex mu_;
};

// Requests and how long they took, for one route. Times go into buckets that
// are exact below 16 microseconds and within an eighth above, so percentiles
// cover every request counted in a fixed, small amount of memory, and recording
// one takes no lock.
struct RouteStats {
  static constexpr size_t kBuckets = 16 + 60 * 8;

  explicit RouteStats(std::string label) : route(std::move(label)) {}

  static size_t bucketOf(uint64_t us) {
    if (us < 16) return size_t(us);
    const int top = int(std::bit_width(us)) - 1;   // 4..63
    return 16 + size_t(top - 4) * 8 + size_t((us >> (top - 3)) & 7);
  }
  // The middle of the range of times a bucket holds.
  static uint64_t bucketValue(size_t b) {
    if (b < 16) return b;
    const int top = 4 + int((b - 16) / 8);
    const uint64_t low = (uint64_t(8) + (b - 16) % 8) << (top - 3), width = uint64_t(1) << (top - 3);
    return low + width / 2;
  }

  void add(uint64_t us, bool error) {
    count.fetch_add(1, std::memory_order_relaxed);
    if (error) errors.fetch_add(1, std::memory_order_relaxed);
    totalUs.fetch_add(us, std::memory_order_relaxed);
    buckets[bucketOf(us)].fetch_add(1, std::memory_order_relaxed);
    uint64_t seen = maxUs.load(std::memory_order_relaxed);
    while (us > seen && !maxUs.compare_exchange_weak(seen, us, std::memory_order_relaxed)) {}
  }

  // The time that fraction `p` of requests came in under, in microseconds.
  uint64_t percentile(double p) const {
    std::array<uint64_t, kBuckets> copy;
    uint64_t total = 0;
    for (size_t i = 0; i < kBuckets; ++i) { copy[i] = buckets[i].load(std::memory_order_relaxed); total += copy[i]; }
    if (total == 0) return 0;
    const uint64_t rank = std::min<uint64_t>(total - 1, uint64_t(p * double(total)));
    uint64_t before = 0;
    for (size_t i = 0; i < kBuckets; ++i) {
      before += copy[i];
      if (before > rank) return std::min(bucketValue(i), std::max<uint64_t>(maxUs.load(std::memory_order_relaxed), 1));
    }
    return maxUs.load(std::memory_order_relaxed);
  }

  json toJson() const {
    const uint64_t n = count.load(std::memory_order_relaxed);
    return {{"route", route}, {"count", n}, {"errors", errors.load(std::memory_order_relaxed)},
            {"mean_us", n ? double(totalUs.load(std::memory_order_relaxed)) / double(n) : 0.0},
            {"p50_us", percentile(0.50)}, {"p95_us", percentile(0.95)}, {"p99_us", percentile(0.99)},
            {"max_us", maxUs.load(std::memory_order_relaxed)}};
  }

  // The counters as they are kept in a file: of the buckets, those in use.
  json save() const {
    json used = json::array();
    for (size_t i = 0; i < kBuckets; ++i)
      if (const uint64_t n = buckets[i].load(std::memory_order_relaxed)) used.push_back(json::array({i, n}));
    return {{"route", route}, {"count", count.load(std::memory_order_relaxed)}, {"errors", errors.load(std::memory_order_relaxed)},
            {"total_us", totalUs.load(std::memory_order_relaxed)}, {"max_us", maxUs.load(std::memory_order_relaxed)}, {"buckets", std::move(used)}};
  }

  // Adds what save() wrote. Anything else is passed over whole.
  void restore(const json& j) {
    for (const char* k : {"count", "errors", "total_us", "max_us"}) if (!j.contains(k) || !j[k].is_number_unsigned()) return;
    if (!j.contains("buckets") || !j["buckets"].is_array()) return;
    for (const json& b : j["buckets"])
      if (!b.is_array() || b.size() != 2 || !b[0].is_number_unsigned() || !b[1].is_number_unsigned() || b[0].get<uint64_t>() >= kBuckets) return;
    for (const json& b : j["buckets"]) buckets[b[0].get<size_t>()].fetch_add(b[1].get<uint64_t>(), std::memory_order_relaxed);
    count.fetch_add(j["count"].get<uint64_t>(), std::memory_order_relaxed);
    errors.fetch_add(j["errors"].get<uint64_t>(), std::memory_order_relaxed);
    totalUs.fetch_add(j["total_us"].get<uint64_t>(), std::memory_order_relaxed);
    maxUs.store(std::max(maxUs.load(std::memory_order_relaxed), j["max_us"].get<uint64_t>()), std::memory_order_relaxed);
  }

  const std::string route;
  std::atomic<uint64_t> count{0}, errors{0}, totalUs{0}, maxUs{0};
  std::array<std::atomic<uint64_t>, kBuckets> buckets{};
};

class Metrics {
 public:
  // The counters for a route, made on first use. The reference stays valid.
  RouteStats& route(const std::string& label) {
    std::lock_guard lk(mu_);
    for (RouteStats& r : routes_) if (r.route == label) return r;
    RouteStats& made = routes_.emplace_back(label);
    for (const json& r : earlier_) if (r["route"] == label) made.restore(r);
    return made;
  }

  json save() const {
    std::lock_guard lk(mu_);
    json routes = json::array();
    for (const RouteStats& r : routes_) if (r.count.load(std::memory_order_relaxed)) routes.push_back(r.save());
    return {{"since", since_}, {"unauthorised", unauthorised.load(std::memory_order_relaxed)},
            {"forbidden", forbidden.load(std::memory_order_relaxed)}, {"routes", std::move(routes)}};
  }

  // Takes what an earlier run saved. Its routes are held until each is asked
  // for by name, so one that this version does not have is let go.
  void restore(const json& j) {
    if (!j.is_object() || !j.contains("since") || !j["since"].is_number_integer() || !j.contains("routes") || !j["routes"].is_array()) return;
    std::lock_guard lk(mu_);
    since_ = std::clamp(j["since"].get<long long>(), 0LL, since_);
    if (j.contains("unauthorised") && j["unauthorised"].is_number_unsigned()) unauthorised = j["unauthorised"].get<uint64_t>();
    if (j.contains("forbidden") && j["forbidden"].is_number_unsigned()) forbidden = j["forbidden"].get<uint64_t>();
    for (const json& r : j["routes"]) if (r.is_object() && r.contains("route") && r["route"].is_string()) earlier_.push_back(r);
  }

  // When counting began, which may be several starts of the server ago.
  long long since() const { std::lock_guard lk(mu_); return since_; }

  // Routes that have been called, busiest first.
  json toJson() const {
    std::lock_guard lk(mu_);
    json routes = json::array();
    uint64_t total = 0, errors = 0;
    for (const RouteStats& r : routes_) {
      const uint64_t n = r.count.load(std::memory_order_relaxed);
      total += n;
      errors += r.errors.load(std::memory_order_relaxed);
      if (n) routes.push_back(r.toJson());
    }
    std::sort(routes.begin(), routes.end(), [](const json& a, const json& b) {
      return a["count"] != b["count"] ? a["count"].get<uint64_t>() > b["count"].get<uint64_t>() : a["route"] < b["route"];
    });
    const uint64_t noKey = unauthorised.load(std::memory_order_relaxed), readOnly = forbidden.load(std::memory_order_relaxed);
    return {{"total", total + noKey + readOnly}, {"errors", errors}, {"unauthorised", noKey}, {"forbidden", readOnly},
            {"since", since_}, {"routes", std::move(routes)}};
  }

  std::atomic<uint64_t> unauthorised{0}, forbidden{0};   // turned away before reaching a route

 private:
  mutable std::mutex mu_;
  std::deque<RouteStats> routes_;
  std::vector<json> earlier_;
  long long since_ = nowMs();
};

// The slowest recent searches. A search that takes at least the threshold is
// noted with its plan and timing; the most recent ones are kept.
class SlowLog {
 public:
  static constexpr size_t kKept = 200;
  static constexpr double kDefaultMs = 20.0, kMaxMs = 600000.0;

  double thresholdMs() const { return double(thresholdUs_.load(std::memory_order_relaxed)) / 1000.0; }
  void setThresholdMs(double ms) { thresholdUs_.store(uint64_t(std::clamp(ms, 0.0, kMaxMs) * 1000.0 + 0.5), std::memory_order_relaxed); }
  bool isSlow(uint64_t us) const { return us >= thresholdUs_.load(std::memory_order_relaxed); }

  void add(json entry) {
    std::lock_guard lk(mu_);
    ++seen_;
    entries_.push_back(std::move(entry));
    if (entries_.size() > kKept) entries_.pop_front();
  }

  size_t clear() {
    std::lock_guard lk(mu_);
    const size_t n = entries_.size();
    entries_.clear();
    return n;
  }

  json save() const {
    std::lock_guard lk(mu_);
    return {{"seen", seen_}, {"entries", entries_}};
  }

  // Takes what save() wrote, passing over entries that are not whole: the
  // console and the sorting below count on these fields.
  void restore(const json& j) {
    if (!j.is_object() || !j.contains("entries") || !j["entries"].is_array()) return;
    std::lock_guard lk(mu_);
    for (const json& e : j["entries"]) {
      if (!e.is_object()) continue;
      bool whole = e.contains("total_us") && e["total_us"].is_number_unsigned();
      for (const char* k : {"at", "engine_us", "k", "matched", "total"}) whole = whole && e.contains(k) && e[k].is_number();
      for (const char* k : {"collection", "mode", "plan"}) whole = whole && e.contains(k) && e[k].is_string();
      if (!whole) continue;
      entries_.push_back(e);
      if (entries_.size() > kKept) entries_.pop_front();
    }
    seen_ = entries_.size();
    if (j.contains("seen") && j["seen"].is_number_unsigned()) seen_ = std::max(seen_, j["seen"].get<uint64_t>());
  }

  // Slowest first.
  json toJson(size_t limit) const {
    std::lock_guard lk(mu_);
    std::vector<json> all(entries_.begin(), entries_.end());
    std::stable_sort(all.begin(), all.end(), [](const json& a, const json& b) {
      return a["total_us"].get<uint64_t>() > b["total_us"].get<uint64_t>();
    });
    if (all.size() > limit) all.resize(limit);
    return {{"threshold_ms", thresholdMs()}, {"entries", all}, {"kept", entries_.size()}, {"seen", seen_}, {"capacity", kKept}};
  }

 private:
  std::atomic<uint64_t> thresholdUs_{uint64_t(kDefaultMs * 1000.0)};
  mutable std::mutex mu_;
  std::deque<json> entries_;
  uint64_t seen_ = 0;
};

// Memory the process holds right now, or 0 where the system does not say.
inline uint64_t residentBytes() {
#if defined(__APPLE__)
  mach_task_basic_info_data_t info;
  mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
  if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info), &count) == KERN_SUCCESS)
    return uint64_t(info.resident_size);
#else
  // Linux: total and resident pages. Absent elsewhere, which reports 0.
  if (FILE* f = std::fopen("/proc/self/statm", "r")) {
    unsigned long long pages = 0, resident = 0;
    const int got = std::fscanf(f, "%llu %llu", &pages, &resident);
    std::fclose(f);
    const long page = ::sysconf(_SC_PAGESIZE);
    if (got == 2 && page > 0) return uint64_t(resident) * uint64_t(page);
  }
#endif
  return 0;
}

// The most memory the process has held at once.
inline uint64_t peakResidentBytes() {
  struct rusage usage;
  if (::getrusage(RUSAGE_SELF, &usage) != 0 || usage.ru_maxrss < 0) return 0;
#if defined(__APPLE__)
  return uint64_t(usage.ru_maxrss);            // bytes
#else
  return uint64_t(usage.ru_maxrss) * 1024;     // kilobytes
#endif
}

// Bytes in every file under a folder.
inline uint64_t directoryBytes(const std::string& dir) {
  uint64_t total = 0;
  std::error_code ec;
  if (dir.empty() || !fs::is_directory(dir, ec)) return 0;
  for (fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
    std::error_code e2;
    if (it->is_regular_file(e2) && !it->is_symlink(e2)) { const auto n = it->file_size(e2); if (!e2) total += uint64_t(n); }
  }
  return total;
}

// Everything the admin endpoints keep between requests.
class Admin {
 public:
  // An empty `dataDir` keeps keys and the audit trail in memory.
  explicit Admin(const std::string& dataDir, AuditLimits auditLimits = {})
      : dir_(prepare(dataDir)),
        keys(dir_.empty() ? std::string() : dir_ + "/keys.json"),
        audit(dir_.empty() ? std::string() : dir_ + "/audit.log", auditLimits),
        snapshots(dir_.empty() ? std::string() : dir_ + "/snapshots") {
    if (dir_.empty()) return;
    // Settings that cannot be read fall back to the defaults.
    std::ifstream f(dir_ + "/settings.json");
    const json j = f ? json::parse(f, nullptr, false) : json();
    if (j.is_object() && j.contains("slow_query_ms") && j["slow_query_ms"].is_number()) slow.setThresholdMs(j["slow_query_ms"].get<double>());
    // So do counts and slow queries: a server must not fail to start over them.
    if (std::ifstream s(statsFile()); s) {
      const json kept = json::parse(s, nullptr, false);
      if (kept.is_object()) {
        metrics.restore(kept.value("requests", json()));
        slow.restore(kept.value("slow", json()));
      } else std::fprintf(stderr, "quarry: %s cannot be read, so request counts and slow queries start again\n", statsFile().c_str());
    }
  }

  // Writes the request counts and the slow query log to one file, replacing
  // the last: its size depends on the number of routes and of slow queries
  // kept, not on how long the server has run. Searches are in it, so it is
  // readable by its owner only.
  void saveStats() {
    if (dir_.empty()) return;
    std::lock_guard lk(statsMu_);
    const std::string text = json{{"requests", metrics.save()}, {"slow", slow.save()}}.dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
    if (text == statsSaved_) return;
    writeFileAtomically(statsFile(), text, true);
    statsSaved_ = text;
  }
  std::string statsFile() const { return dir_ + "/stats.json"; }

  // How long a search must take to be noted as slow. Kept across restarts.
  void setSlowQueryMs(double ms) {
    const double was = slow.thresholdMs();
    slow.setThresholdMs(ms);
    if (dir_.empty()) return;
    try { writeFileAtomically(dir_ + "/settings.json", json{{"slow_query_ms", slow.thresholdMs()}}.dump(2) + "\n"); }
    catch (...) { slow.setThresholdMs(was); throw; }
  }

  const std::string& dir() const { return dir_; }
  bool persistent() const { return !dir_.empty(); }

 private:
  static std::string prepare(const std::string& dataDir) {
    if (dataDir.empty()) return {};
    const std::string dir = dataDir + "/.quarry";
    fs::create_directories(dir);
    return dir;
  }

  std::string dir_;
  std::mutex statsMu_;
  std::string statsSaved_;   // what the file holds

 public:
  KeyStore keys;
  AuditLog audit;
  Snapshots snapshots;
  Metrics metrics;
  SlowLog slow;
};

}  // namespace quarry
