// HTTP API and the embedded console.
#pragma once
#include <atomic>
#include <chrono>
#include <string>

#include <httplib.h>

#include "db.hpp"

namespace quarry {

struct Asset { const unsigned char* data; size_t size; };
Asset uiIndexHtml();
Asset uiAppJs();
Asset uiStyleCss();

struct ServerOptions {
  std::string key;                       // empty = no key required
  bool demo = false;
  std::atomic<size_t>* demoTarget = nullptr;
  std::string version;
};

// Compares every byte even after a mismatch, so the time taken does not show
// how much of a guessed key was right.
inline bool sameSecret(const std::string& a, const std::string& b) {
  if (a.size() != b.size()) return false;
  unsigned char diff = 0;
  for (size_t i = 0; i < a.size(); ++i) diff |= static_cast<unsigned char>(a[i] ^ b[i]);
  return diff == 0;
}

struct TooBusy : std::runtime_error { using std::runtime_error::runtime_error; };

inline void buildServer(httplib::Server& svr, Database& db, const ServerOptions& opt) {
  using httplib::Request;
  using httplib::Response;
  static const auto started = std::chrono::steady_clock::now();

  svr.set_payload_max_length(64u << 20);
  // The library's default also sets SO_REUSEPORT, which lets a second server
  // bind a port that is already being served. Only allow quick restarts.
  svr.set_socket_options([](socket_t sock) {
    int yes = 1;
    ::setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof yes);
  });

  auto fail = [](Response& res, int status, const std::string& message) {
    res.status = status;
    res.set_content(json{{"error", message}}.dump(), "application/json");
  };

  // Every API handler returns JSON; errors become a status and {"error": "..."}.
  auto api = [fail](std::function<json(const Request&, Response&)> fn) {
    return [fn, fail](const Request& req, Response& res) {
      try {
        json out = fn(req, res);
        res.set_content(out.dump(-1, ' ', false, json::error_handler_t::replace), "application/json");
      } catch (const NotFound& e) { fail(res, 404, e.what());
      } catch (const Conflict& e) { fail(res, 409, e.what());
      } catch (const TooBusy& e) { fail(res, 429, e.what());
      } catch (const std::invalid_argument& e) { fail(res, 400, e.what());
      } catch (const json::parse_error&) { fail(res, 400, "the request body is not valid JSON");
      } catch (const json::exception& e) { fail(res, 400, std::string("unexpected value in request: ") + e.what());
      } catch (const std::exception& e) { fail(res, 500, e.what()); }
    };
  };
  auto body = [](const Request& req) { return req.body.empty() ? json::object() : json::parse(req.body); };

  const std::string key = opt.key;
  svr.set_pre_routing_handler([key, fail](const Request& req, Response& res) {
    res.set_header("X-Content-Type-Options", "nosniff");
    if (key.empty() || req.path.rfind("/api/", 0) != 0 || req.path == "/api/meta")
      return httplib::Server::HandlerResponse::Unhandled;
    if (sameSecret(req.get_header_value("Authorization"), "Bearer " + key))
      return httplib::Server::HandlerResponse::Unhandled;
    fail(res, 401, "this server needs a key: send 'Authorization: Bearer <key>'");
    return httplib::Server::HandlerResponse::Handled;
  });

  auto asset = [](Asset (*get)(), const char* type) {
    return [get, type](const Request&, Response& res) {
      Asset a = get();
      res.set_header("Cache-Control", "no-cache");
      res.set_content(reinterpret_cast<const char*>(a.data), a.size, type);
    };
  };
  svr.Get("/", asset(uiIndexHtml, "text/html; charset=utf-8"));
  svr.Get("/app.js", asset(uiAppJs, "text/javascript; charset=utf-8"));
  svr.Get("/style.css", asset(uiStyleCss, "text/css; charset=utf-8"));

  const bool demo = opt.demo;
  auto* demoTarget = opt.demoTarget;
  const std::string version = opt.version;
  const bool needsKey = !key.empty();
  svr.Get("/api/meta", api([=](const Request&, Response&) {
    auto up = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - started).count();
    return json{{"name", "quarry"}, {"version", version}, {"demo", demo},
                {"demo_target", demoTarget ? demoTarget->load() : 0}, {"needs_key", needsKey}, {"uptime_s", up}};
  }));

  svr.Get("/api/collections", api([&db](const Request&, Response&) {
    json out = json::array();
    for (auto& c : db.list()) out.push_back(c->stats());
    return json{{"collections", out}};
  }));

  svr.Post("/api/collections", api([&db, body](const Request& req, Response& res) {
    auto c = db.create(Database::parseConfig(body(req)));
    res.status = 201;
    return c->stats();
  }));

  const std::string one = R"(/api/collections/([a-z0-9_-]{1,48}))";

  svr.Get(one, api([&db](const Request& req, Response&) { return db.get(req.matches[1])->stats(); }));

  svr.Delete(one, api([&db](const Request& req, Response&) {
    if (!db.drop(req.matches[1])) throw NotFound("no collection named '" + req.matches[1].str() + "'");
    return json{{"deleted", true}};
  }));

  svr.Post(one + "/docs", api([&db, body](const Request& req, Response&) {
    json b = body(req);
    if (!b.is_object() || !b.contains("docs")) throw std::invalid_argument("send {\"docs\": [...]}");
    auto c = db.get(req.matches[1]);
    size_t n = c->upsert(b["docs"]);
    return json{{"upserted", n}, {"count", c->count()}};
  }));

  svr.Get(one + "/docs/(.+)", api([&db](const Request& req, Response&) {
    auto d = db.get(req.matches[1])->get(req.matches[2]);
    if (!d) throw NotFound("no document with id '" + req.matches[2].str() + "'");
    return *d;
  }));

  svr.Delete(one + "/docs/(.+)", api([&db](const Request& req, Response&) {
    if (!db.get(req.matches[1])->remove(req.matches[2]))
      throw NotFound("no document with id '" + req.matches[2].str() + "'");
    return json{{"deleted", true}};
  }));

  svr.Post(one + "/search", api([&db, body](const Request& req, Response&) {
    return db.get(req.matches[1])->search(body(req));
  }));

  svr.Get(one + "/facets", api([&db](const Request& req, Response&) { return db.get(req.matches[1])->facets(); }));

  svr.Get(one + "/map", api([&db](const Request& req, Response&) {
    size_t n = 1500;
    if (req.has_param("n")) {
      // std::stoul alone would accept "-5" (wrapping to a huge value) and "50x".
      const std::string s = req.get_param_value("n");
      if (s.empty() || s.size() > 9 || s.find_first_not_of("0123456789") != std::string::npos)
        throw std::invalid_argument("'n' must be a whole number");
      n = size_t(std::stoul(s));
    }
    return db.get(req.matches[1])->map(n);
  }));

  // A benchmark holds a core for seconds, so only one runs at a time.
  static std::atomic<bool> benching{false};
  svr.Post(one + "/bench", api([&db, body](const Request& req, Response&) {
    auto c = db.get(req.matches[1]);
    json b = body(req);
    bool expected = false;
    if (!benching.compare_exchange_strong(expected, true)) throw TooBusy("a benchmark is already running");
    struct Release { ~Release() { benching = false; } } release;
    return c->bench(b);
  }));

  svr.Post(one + "/compact", api([&db](const Request& req, Response&) {
    auto c = db.get(req.matches[1]);
    size_t dropped = c->compact();
    return json{{"dropped", dropped}, {"count", c->count()}};
  }));

  svr.Post(one + "/snapshot", api([&db](const Request& req, Response&) {
    // false for a collection kept in memory, which has no file to save to.
    return json{{"saved", db.get(req.matches[1])->snapshot()}};
  }));

  svr.set_error_handler([fail](const Request& req, Response& res) {
    if (!res.body.empty()) return;
    if (res.status == 413) fail(res, 413, "the request body is larger than 64 MB");
    else if (req.path.rfind("/api/", 0) == 0) fail(res, res.status == 404 ? 404 : res.status, res.status == 404 ? "no such endpoint" : "request failed");
  });
}

}  // namespace quarry
