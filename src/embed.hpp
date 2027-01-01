// Turns texts into vectors by asking a model behind an HTTP endpoint that
// speaks the OpenAI embeddings format: {"model", "input": [texts]} answered by
// {"data": [{"index", "embedding"}]}.
#pragma once
#include <algorithm>
#include <chrono>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include <httplib.h>
#include <nlohmann/json.hpp>

#include "text.hpp"

namespace quarry {

using json = nlohmann::json;

// The endpoint could not be reached, refused, or answered with something else
// than the vectors asked for. Not the fault of whoever called Quarry.
struct EmbedFailed : std::runtime_error { using std::runtime_error::runtime_error; };

struct Endpoint {
  std::string host;   // an IPv6 address without its brackets
  int port = 80;
  std::string path;

  // As it is written on the command line and compared with what is allowed.
  std::string place() const { return (host.find(':') == std::string::npos ? host : "[" + host + "]") + ":" + std::to_string(port); }
  bool onThisMachine() const { return host == "127.0.0.1" || host == "localhost" || host == "::1"; }

  // Reads "host", "host:port" or "[address]:port".
  static bool parsePlace(std::string s, Endpoint& out) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    std::string port;
    if (!s.empty() && s[0] == '[') {
      const size_t end = s.find(']');
      if (end == std::string::npos || (end + 1 < s.size() && s[end + 1] != ':')) return false;
      out.host = s.substr(1, end - 1);
      if (out.host.find(':') == std::string::npos || out.host.find_first_not_of("0123456789abcdef:.") != std::string::npos) return false;
      if (end + 1 < s.size()) { port = s.substr(end + 2); if (port.empty()) return false; }
    } else {
      const size_t colon = s.find(':');
      out.host = s.substr(0, colon);
      if (out.host.empty() || out.host.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789.-_") != std::string::npos) return false;
      if (colon != std::string::npos) { port = s.substr(colon + 1); if (port.empty()) return false; }
    }
    out.port = 80;
    if (port.empty()) return true;
    if (port.size() > 5 || port.find_first_not_of("0123456789") != std::string::npos) return false;
    out.port = std::stoi(port);
    return out.port >= 1 && out.port <= 65535;
  }

  static Endpoint parse(const std::string& url) {
    const std::string scheme = "http://";
    if (url.rfind("https://", 0) == 0)
      throw std::invalid_argument("'endpoint' must start with http://: this server cannot make encrypted calls, so put a proxy that adds TLS on this machine and give its address");
    if (url.rfind(scheme, 0) != 0) throw std::invalid_argument("'endpoint' must be an address such as http://127.0.0.1:11434/v1/embeddings");
    // The settings of a collection can be read with any key, so nothing secret
    // may be part of them.
    if (url.size() > 500 || url.find_first_of("@?#\\ \t\r\n") != std::string::npos)
      throw std::invalid_argument("'endpoint' must be a plain address, without a user name, '?' or '#'");
    const size_t slash = url.find('/', scheme.size());
    Endpoint e;
    if (!parsePlace(url.substr(scheme.size(), slash == std::string::npos ? slash : slash - scheme.size()), e))
      throw std::invalid_argument("'endpoint' does not name a host and port: " + url);
    e.path = slash == std::string::npos ? "/" : url.substr(slash);
    for (const char c : e.path) if (static_cast<unsigned char>(c) < 0x21 || static_cast<unsigned char>(c) > 0x7E) throw std::invalid_argument("'endpoint' may hold only plain characters");
    return e;
  }
};

// Which endpoints the person who runs the server lets it call. Whoever may
// create a collection names its endpoint, and must not be able to make the
// server call any machine it can reach, or hand over its key. Unless more are
// named, that is this machine only; the key goes only to those that are named.
struct EmbedPolicy {
  std::vector<std::string> places;   // "host:port"
  std::string key;

  bool named(const Endpoint& e) const { return std::find(places.begin(), places.end(), e.place()) != places.end(); }
  bool allows(const Endpoint& e) const { return e.onThisMachine() || named(e); }
};

class RemoteEmbedder {
 public:
  using Vector = std::vector<float>;
  static constexpr size_t kCacheBytes = 32u << 20;   // texts and their vectors
  static constexpr size_t kCallBytes = 4u << 20;     // texts in one call, unless a single one is longer

  // `accept` turns a list of numbers into a vector as it is stored, or throws
  // std::invalid_argument saying what is wrong with it.
  RemoteEmbedder(std::string url, std::string model, size_t batch, EmbedPolicy policy, std::function<Vector(const json&)> accept)
      : url_(std::move(url)), model_(std::move(model)), batch_(batch), policy_(std::move(policy)), accept_(std::move(accept)),
        endpoint_(Endpoint::parse(url_)) {}

  // The vector of every text, in order. Texts met before come from the cache,
  // one that is repeated is sent once, and the rest go in batches. What each
  // batch gave is cached at once, so an import that fails part-way and is sent
  // again carries on where it was.
  std::vector<Vector> embed(const std::vector<std::string_view>& texts) {
    std::vector<Vector> out(texts.size());
    std::unordered_map<std::string_view, std::vector<size_t>> missing;
    std::vector<std::string_view> ask;
    {
      std::lock_guard lk(mu_);
      for (size_t i = 0; i < texts.size(); ++i) {
        if (const Vector* v = lookUp(texts[i])) { out[i] = *v; ++cached_; continue; }
        auto& at = missing[texts[i]];
        if (at.empty()) ask.push_back(texts[i]);
        at.push_back(i);
      }
    }
    if (ask.empty()) return out;
    if (!policy_.allows(endpoint_))
      throw EmbedFailed("this server may not call the embedding endpoint at " + endpoint_.place() + "; start it with --embed-host " + endpoint_.place() + " to allow that");
    httplib::Client cli(endpoint_.host, endpoint_.port);
    cli.set_keep_alive(true);
    cli.set_connection_timeout(5);
    cli.set_read_timeout(60);
    cli.set_write_timeout(60);
    if (!policy_.key.empty() && policy_.named(endpoint_)) cli.set_bearer_token_auth(policy_.key);
    for (size_t from = 0; from < ask.size();) {
      size_t to = from, bytes = 0;
      while (to < ask.size() && to - from < batch_ && (to == from || bytes + ask[to].size() <= kCallBytes)) bytes += ask[to++].size();
      std::vector<Vector> got = call(cli, ask, from, to);
      std::lock_guard lk(mu_);
      ++calls_;
      sent_ += to - from;
      for (size_t i = from; i < to; ++i) {
        for (const size_t at : missing[ask[i]]) out[at] = got[i - from];
        remember(ask[i], std::move(got[i - from]));
      }
      from = to;
    }
    return out;
  }

  json stats() const {
    std::lock_guard lk(mu_);
    return {{"calls", calls_}, {"texts_sent", sent_}, {"from_cache", cached_}, {"cache_entries", entries_.size()}, {"cache_bytes", bytes_}};
  }

 private:
  struct Entry { std::string text; Vector vector; };

  std::string who() const { return "the embedding endpoint " + url_; }

  // Sends texts [from, to) and returns their vectors. An endpoint that says it
  // is busy is asked twice more.
  std::vector<Vector> call(httplib::Client& cli, const std::vector<std::string_view>& texts, size_t from, size_t to) const {
    json body = {{"model", model_}, {"input", json::array()}};
    for (size_t i = from; i < to; ++i) body["input"].push_back(std::string(texts[i]));
    const std::string payload = body.dump(-1, ' ', false, json::error_handler_t::replace);
    for (int attempt = 0;; ++attempt) {
      const auto res = cli.Post(endpoint_.path, payload, "application/json");
      if (!res) throw EmbedFailed(who() + (res.error() == httplib::Error::Connection || res.error() == httplib::Error::ConnectionTimeout
                                               ? " cannot be reached" : " did not answer (" + httplib::to_string(res.error()) + ")"));
      if (res->status == 200) return read(res->body, to - from);
      const bool busy = res->status == 429 || (res->status >= 502 && res->status <= 504);
      if (!busy || attempt == 2) throw EmbedFailed(who() + " answered " + std::to_string(res->status) + reason(res->body));
      const std::string after = res->get_header_value("Retry-After");
      const bool said = !after.empty() && after.size() < 6 && after.find_first_not_of("0123456789") == std::string::npos;
      std::this_thread::sleep_for(said ? std::chrono::milliseconds(1000 * std::min(std::stoi(after), 10)) : std::chrono::milliseconds(attempt ? 1000 : 250));
    }
  }

  // What the endpoint said was wrong, if it said so in one of the usual forms.
  static std::string reason(const std::string& body) {
    const json j = json::parse(body, nullptr, false);
    if (!j.is_object() || !j.contains("error")) return "";
    const json& e = j["error"];
    if (e.is_string()) return ": " + clip(e.get<std::string>(), 200);
    if (e.is_object() && e.contains("message") && e["message"].is_string()) return ": " + clip(e["message"].get<std::string>(), 200);
    return "";
  }

  std::vector<Vector> read(const std::string& body, size_t wanted) const {
    const json j = json::parse(body, nullptr, false);
    if (!j.is_object() || !j.contains("data") || !j["data"].is_array())
      throw EmbedFailed(who() + " did not answer in the OpenAI embeddings format, with a list called 'data'");
    const json& data = j["data"];
    if (data.size() != wanted) throw EmbedFailed(who() + " answered with " + std::to_string(data.size()) + " vectors for " + std::to_string(wanted) + " texts");
    std::vector<Vector> out(wanted);
    for (size_t i = 0; i < wanted; ++i) {
      const json& item = data[i];
      size_t at = i;
      // The order is that of "index" where there is one.
      if (item.is_object() && item.contains("index")) {
        if (!item["index"].is_number_unsigned() || item["index"].get<uint64_t>() >= wanted) throw EmbedFailed(who() + " numbered its vectors wrongly");
        at = item["index"].get<size_t>();
      }
      if (!out[at].empty()) throw EmbedFailed(who() + " numbered its vectors wrongly");
      if (!item.is_object() || !item.contains("embedding")) throw EmbedFailed(who() + " left out an 'embedding'");
      try {
        out[at] = accept_(item["embedding"]);
      } catch (const std::invalid_argument& e) { throw EmbedFailed(who() + " gave a vector that does not fit this collection: " + e.what()); }
    }
    return out;
  }

  static size_t cost(const Entry& e) { return e.text.size() + e.vector.size() * sizeof(float) + 160; }

  // The caller holds mu_ for both.
  const Vector* lookUp(std::string_view text) {
    const auto it = index_.find(text);
    if (it == index_.end()) return nullptr;
    entries_.splice(entries_.begin(), entries_, it->second);   // most recently used first
    return &it->second->vector;
  }
  void remember(std::string_view text, Vector&& v) {
    if (index_.count(text)) return;   // another request asked for it meanwhile
    entries_.push_front({std::string(text), std::move(v)});
    index_[entries_.front().text] = entries_.begin();
    bytes_ += cost(entries_.front());
    while (bytes_ > kCacheBytes) {
      bytes_ -= cost(entries_.back());
      index_.erase(entries_.back().text);
      entries_.pop_back();
    }
  }

  const std::string url_, model_;
  const size_t batch_;
  const EmbedPolicy policy_;
  const std::function<Vector(const json&)> accept_;
  const Endpoint endpoint_;
  mutable std::mutex mu_;
  std::list<Entry> entries_;
  std::unordered_map<std::string_view, std::list<Entry>::iterator> index_;   // keyed by the text in the entry
  size_t bytes_ = 0;
  uint64_t calls_ = 0, sent_ = 0, cached_ = 0;
};

}  // namespace quarry
