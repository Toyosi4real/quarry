// HTTP API and the embedded console.
#pragma once
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <string>

#include <httplib.h>

#include "admin.hpp"

namespace quarry {

struct Asset { const unsigned char* data; size_t size; };
Asset uiIndexHtml();
Asset uiAppJs();
Asset uiStyleCss();

struct ServerOptions {
  std::string key;                       // a read-write key given at start; empty = none
  Admin* admin = nullptr;                // keys and audit trail; null = kept in memory by the server
  bool demo = false;
  std::atomic<size_t>* demoTarget = nullptr;
  std::string version;
};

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
  std::shared_ptr<Admin> ownAdmin = opt.admin ? nullptr : std::make_shared<Admin>(std::string());
  Admin* admin = opt.admin ? opt.admin : ownAdmin.get();

  // Keys are enforced as soon as there is one: the key given at start, or any
  // made since. With none, the API is open.
  auto enforced = [admin, key] { return !key.empty() || admin->keys.size() > 0; };

  // Who is calling, from 'Authorization: Bearer <key>'.
  auto identify = [admin, key, enforced](const Request& req) {
    Caller c;
    if (!enforced()) { c.role = Role::Write; c.kind = "open"; return c; }
    const std::string header = req.get_header_value("Authorization");
    if (header.rfind("Bearer ", 0) != 0) return c;
    const std::string secret = header.substr(7);
    // Both comparisons always run, so a wrong key costs the same either way.
    const bool startKey = !key.empty() && sameSecret(secret, key);
    const std::optional<ApiKey> named = admin->keys.match(secret);
    if (startKey) { c.role = Role::Write; c.kind = "server-key"; }
    else if (named) { c.role = named->role; c.kind = "key"; c.id = named->id; c.name = named->name; }
    return c;
  };

  // A read-only key may fetch, search and measure. Everything else, and every
  // admin endpoint, needs a read-write key.
  auto needsWrite = [](const Request& req) {
    if (req.path.rfind("/api/admin/", 0) == 0) return true;
    if (req.method == "GET" || req.method == "HEAD" || req.method == "OPTIONS") return false;
    const std::string prefix = "/api/collections/";
    if (req.method == "POST" && req.path.rfind(prefix, 0) == 0) {
      const size_t slash = req.path.find('/', prefix.size());
      if (slash != std::string::npos && validName(req.path.substr(prefix.size(), slash - prefix.size()))) {
        const std::string rest = req.path.substr(slash + 1);
        if (rest == "search" || rest == "bench") return false;
      }
    }
    return true;
  };

  svr.set_pre_routing_handler([ownAdmin, enforced, identify, needsWrite, fail](const Request& req, Response& res) {
    res.set_header("X-Content-Type-Options", "nosniff");
    if (req.path.rfind("/api/", 0) != 0 || req.path == "/api/meta" || !enforced())
      return httplib::Server::HandlerResponse::Unhandled;
    const Caller who = identify(req);
    if (who.role == Role::None) {
      fail(res, 401, "this server needs a key: send 'Authorization: Bearer <key>'");
      return httplib::Server::HandlerResponse::Handled;
    }
    if (who.role != Role::Write && needsWrite(req)) {
      fail(res, 403, "this key is read-only: it can search and fetch, but not change or manage anything");
      return httplib::Server::HandlerResponse::Handled;
    }
    return httplib::Server::HandlerResponse::Unhandled;
  });

  // Runs an admin action and notes it in the audit trail, whether it worked or
  // not. `fn` fills in `detail` with what is worth remembering about it.
  auto audited = [admin, identify](const Request& req, const std::string& action, const std::string& target,
                                   const std::function<json(json& detail)>& fn) {
    // Looked up first: making the first key changes who an open caller is.
    const Caller who = identify(req);
    json detail = json::object();
    try {
      json out = fn(detail);
      admin->audit.record(who, req.remote_addr, action, target, std::move(detail), true);
      return out;
    } catch (const std::exception& e) {
      detail["error"] = e.what();
      admin->audit.record(who, req.remote_addr, action, target, std::move(detail), false);
      throw;
    }
  };

  // A whole number in the query string, or `fallback` when it is absent.
  // std::stoul alone would accept "-5" (wrapping to a huge value) and "50x".
  auto wholeParam = [](const Request& req, const char* name, size_t fallback) {
    if (!req.has_param(name)) return fallback;
    const std::string s = req.get_param_value(name);
    if (s.empty() || s.size() > 9 || s.find_first_not_of("0123456789") != std::string::npos)
      throw std::invalid_argument(std::string("'") + name + "' must be a whole number");
    return size_t(std::stoul(s));
  };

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
  // Open to everyone: it is how a client learns whether it needs a key, and
  // what the key it holds may do.
  svr.Get("/api/meta", api([=](const Request& req, Response&) {
    auto up = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - started).count();
    const Caller who = identify(req);
    return json{{"name", "quarry"}, {"version", version}, {"demo", demo},
                {"demo_target", demoTarget ? demoTarget->load() : 0}, {"needs_key", enforced()}, {"uptime_s", up},
                {"role", who.role == Role::None ? json() : json(roleName(who.role))},
                {"key", who.kind == "key" ? json{{"id", who.id}, {"name", who.name}} : json()}};
  }));

  svr.Get("/api/collections", api([&db](const Request&, Response&) {
    json out = json::array();
    for (auto& c : db.list()) out.push_back(c->stats());
    return json{{"collections", out}};
  }));

  svr.Post("/api/collections", api([&db, body, audited](const Request& req, Response& res) {
    const Config cfg = Database::parseConfig(body(req));
    return audited(req, "collection.create", cfg.name, [&](json& detail) {
      auto c = db.create(cfg);
      detail = {{"dim", cfg.dim}, {"metric", metricName(cfg.metric)}, {"embedder", cfg.embedder}};
      res.status = 201;
      return c->stats();
    });
  }));

  const std::string one = R"(/api/collections/([a-z0-9_-]{1,48}))";

  svr.Get(one, api([&db](const Request& req, Response&) { return db.get(req.matches[1])->stats(); }));

  svr.Delete(one, api([&db, audited](const Request& req, Response&) {
    const std::string name = req.matches[1];
    return audited(req, "collection.delete", name, [&](json& detail) {
      auto c = db.get(name);
      detail = {{"documents", c->count()}};
      c.reset();
      if (!db.drop(name)) throw NotFound("no collection named '" + name + "'");
      return json{{"deleted", true}};
    });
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

  svr.Get(one + "/map", api([&db, wholeParam](const Request& req, Response&) {
    return db.get(req.matches[1])->map(wholeParam(req, "n", 1500));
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

  svr.Post(one + "/compact", api([&db, audited](const Request& req, Response&) {
    auto c = db.get(req.matches[1]);
    return audited(req, "collection.compact", c->config().name, [&](json& detail) {
      // The figures either side, so the caller can see what was reclaimed.
      auto figures = [&c] {
        const json s = c->stats();
        json f = json::object();
        for (const char* k : {"count", "deleted", "graph_nodes", "log_bytes", "graph_file_bytes", "disk_bytes",
                              "vector_bytes", "graph_bytes", "text_bytes"}) f[k] = s[k];
        return f;
      };
      const json before = figures();
      const auto t0 = std::chrono::steady_clock::now();
      size_t dropped = c->compact();
      const double ms = double(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count()) / 1000.0;
      const json after = figures();
      detail = {{"dropped", dropped}, {"documents", c->count()}, {"log_bytes_before", before["log_bytes"]}, {"log_bytes_after", after["log_bytes"]}};
      return json{{"dropped", dropped}, {"count", c->count()}, {"before", before}, {"after", after}, {"took_ms", ms}};
    });
  }));

  svr.Post(one + "/verify", api([&db, audited](const Request& req, Response&) {
    auto c = db.get(req.matches[1]);
    return audited(req, "collection.verify", c->config().name, [&](json& detail) {
      json out = c->verify();
      detail = {{"status", out["status"]}};
      for (const json& check : out["checks"])
        if (check["status"] != "ok") detail["problems"].push_back(check["name"]);
      return out;
    });
  }));

  svr.Post(one + "/snapshot", api([&db, audited](const Request& req, Response&) {
    auto c = db.get(req.matches[1]);
    return audited(req, "collection.save-graph", c->config().name, [&](json& detail) {
      // false for a collection kept in memory, which has no file to save to.
      const bool saved = c->snapshot();
      detail = {{"saved", saved}};
      return json{{"saved", saved}};
    });
  }));

  // ---- administration: keys and the audit trail ----

  const bool startKey = !key.empty();
  svr.Get("/api/admin/keys", api([admin, enforced, startKey](const Request&, Response&) {
    return json{{"keys", admin->keys.list()}, {"enforced", enforced()}, {"server_key", startKey},
                {"persistent", admin->keys.persistent()}};
  }));

  svr.Post("/api/admin/keys", api([admin, body, audited, startKey](const Request& req, Response& res) {
    const json b = body(req);
    if (!b.is_object() || !b.contains("name") || !b["name"].is_string()) throw std::invalid_argument("'name' is required");
    Role role = Role::None;
    if (!b.contains("role") || !b["role"].is_string() || !KeyStore::parseRole(b["role"].get<std::string>(), role))
      throw std::invalid_argument("'role' must be read or write");
    const std::string name = b["name"].get<std::string>();
    return audited(req, "key.create", name, [&](json& detail) {
      detail = {{"role", roleName(role)}};
      // Once a key exists the API is closed to everyone without one, so the
      // first must be able to manage the rest.
      if (role == Role::Read && !startKey && admin->keys.count(Role::Write) == 0)
        throw std::invalid_argument("the first key must be read-write, or nobody could manage the server once keys are enforced");
      auto [made, secret] = admin->keys.create(name, role);
      detail["id"] = made.id;
      res.status = 201;
      json out = made.toJson();
      out["secret"] = secret;
      return out;
    });
  }));

  svr.Delete(R"(/api/admin/keys/([0-9a-f]{1,32}))", api([admin, audited, startKey](const Request& req, Response&) {
    const std::string id = req.matches[1];
    const std::optional<ApiKey> target = admin->keys.find(id);
    if (!target) throw NotFound("no key with id '" + id + "'");
    return audited(req, "key.revoke", target->name, [&](json& detail) {
      detail = {{"id", id}, {"role", roleName(target->role)}};
      // Removing the last read-write key while read-only ones remain would
      // leave the server locked with nobody able to manage it.
      if (target->role == Role::Write && !startKey && admin->keys.count(Role::Write) == 1 && admin->keys.size() > 1)
        throw Conflict("this is the last read-write key: revoke the read-only keys first, or make another read-write key");
      if (!admin->keys.revoke(id)) throw NotFound("no key with id '" + id + "'");
      return json{{"revoked", true}, {"keys", admin->keys.size()}};
    });
  }));

  // ---- administration: snapshots ----

  svr.Get("/api/admin/snapshots", api([admin](const Request&, Response&) {
    return json{{"snapshots", admin->snapshots.list()}, {"available", admin->snapshots.available()}};
  }));

  svr.Post("/api/admin/snapshots", api([&db, admin, body, audited](const Request& req, Response& res) {
    const json b = body(req);
    if (!b.is_object() || !b.contains("collection") || !b["collection"].is_string()) throw std::invalid_argument("'collection' is required");
    std::string name;
    if (b.contains("name") && !b["name"].is_null()) {
      if (!b["name"].is_string()) throw std::invalid_argument("'name' must be a string");
      name = b["name"].get<std::string>();
      if (!validSnapshotName(name)) throw std::invalid_argument("a snapshot name must be 1 to 80 characters from a-z, 0-9, '-' and '_'");
    }
    auto c = db.get(b["collection"].get<std::string>());
    return audited(req, "snapshot.create", name.empty() ? c->config().name : name, [&](json& detail) {
      detail = {{"collection", c->config().name}};
      const auto t0 = std::chrono::steady_clock::now();
      json out = admin->snapshots.create(*c, name);
      out["took_ms"] = double(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count()) / 1000.0;
      detail["snapshot"] = out["name"];
      detail["documents"] = out["documents"];
      detail["bytes"] = out["bytes"];
      res.status = 201;
      return out;
    });
  }));

  // The name is checked by the handler, not the pattern, so an unsafe one is
  // answered with a reason rather than "no such endpoint".
  const std::string snap = R"(/api/admin/snapshots/([^/]+))";

  svr.Post(snap + "/restore", api([&db, admin, body, audited](const Request& req, Response& res) {
    const std::string name = req.matches[1];
    const json b = body(req);
    if (!b.is_object() || !b.contains("as") || !b["as"].is_string()) throw std::invalid_argument("send {\"as\": \"<new collection name>\"}");
    const std::string as = b["as"].get<std::string>();
    return audited(req, "snapshot.restore", validSnapshotName(name) ? name : "(refused name)", [&](json& detail) {
      detail = {{"as", validName(as) ? as : "(refused name)"}};
      const auto t0 = std::chrono::steady_clock::now();
      auto c = admin->snapshots.restore(db, name, as);
      json out = c->stats();
      out["restored_from"] = name;
      out["took_ms"] = double(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count()) / 1000.0;
      detail["documents"] = c->count();
      res.status = 201;
      return out;
    });
  }));

  svr.Delete(snap, api([admin, audited](const Request& req, Response&) {
    const std::string name = req.matches[1];
    return audited(req, "snapshot.delete", validSnapshotName(name) ? name : "(refused name)", [&](json& detail) {
      const std::optional<json> was = admin->snapshots.remove(name);
      if (!was) throw NotFound("no snapshot named '" + name + "'");
      detail = {{"collection", was->value("collection", std::string())}, {"bytes", was->value("bytes", 0ULL)}};
      return json{{"deleted", true}};
    });
  }));

  svr.Get("/api/admin/audit", api([admin, wholeParam](const Request& req, Response&) {
    const size_t limit = std::min<size_t>(std::max<size_t>(wholeParam(req, "limit", 100), 1), AuditLog::kKept);
    return json{{"entries", admin->audit.recent(limit)}, {"total", admin->audit.total()},
                {"persistent", admin->audit.persistent()}};
  }));

  svr.set_error_handler([fail](const Request& req, Response& res) {
    if (!res.body.empty()) return;
    if (res.status == 413) fail(res, 413, "the request body is larger than 64 MB");
    else if (req.path.rfind("/api/", 0) == 0) fail(res, res.status == 404 ? 404 : res.status, res.status == 404 ? "no such endpoint" : "request failed");
  });
}

}  // namespace quarry
