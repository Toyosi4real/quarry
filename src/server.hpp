// HTTP API and the embedded console.
#pragma once
#include <atomic>
#include <cctype>
#include <chrono>
#include <functional>
#include <memory>
#include <string>

#include <httplib.h>

#include "admin.hpp"
#include "replica.hpp"

namespace quarry {

struct Asset { const unsigned char* data; size_t size; };
Asset uiIndexHtml();
Asset uiAppJs();
Asset uiStyleCss();

struct ServerOptions {
  std::string key;                       // a read-write key given at start; empty = none
  Admin* admin = nullptr;                // keys and audit trail; null = kept in memory by the server
  bool localOnly = false;                // bound to this machine's own address
  bool demo = false;
  std::atomic<size_t>* demoTarget = nullptr;
  std::string version;
  const Replica* replica = nullptr;      // set when this server follows a primary, and takes no writes of its own
};

struct TooBusy : std::runtime_error { using std::runtime_error::runtime_error; };
struct Refused : std::runtime_error { using std::runtime_error::runtime_error; };

// The calls that change documents or collections, which a replica does not
// take: what it holds is what its primary holds. Compaction is one, as it
// writes another log than the primary's.
inline bool changesData(std::string_view route) {
  for (const char* r : {"POST /api/collections", "DELETE /api/collections/{name}", "POST /api/collections/{name}/docs", "POST /api/collections/{name}/docs/delete",
                        "PATCH /api/collections/{name}/docs/{id}", "DELETE /api/collections/{name}/docs/{id}", "POST /api/collections/{name}/compact", "POST /api/collections/{name}/recover",
                        "POST /api/admin/snapshots/{name}/restore"})
    if (route == r) return true;
  return false;
}

// How deeply lists and objects are nested in a JSON text, found by counting
// brackets outside strings. Copying, comparing and writing a JSON value all
// recurse once per level, so a body of a hundred thousand '[' would run a
// request thread out of stack; this is checked before the body is parsed.
inline size_t jsonDepth(std::string_view text) {
  size_t depth = 0, deepest = 0;
  bool inString = false;
  for (size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    if (inString) {
      if (c == '\\') ++i;
      else if (c == '"') inString = false;
    } else if (c == '"') inString = true;
    else if (c == '[' || c == '{') deepest = std::max(deepest, ++depth);
    else if ((c == ']' || c == '}') && depth > 0) --depth;
  }
  return deepest;
}
constexpr size_t kMaxJsonDepth = 64;

// The useful part of the parser's message, which reads "[json.exception.
// parse_error.101] parse error at line 1, column 8: syntax error ...". What it
// quotes from the request can be long, so the middle is left out.
inline std::string whereJsonBroke(const std::string& message) {
  const std::string lead = "parse error at ";
  const size_t at = message.find(lead);
  std::string out = at == std::string::npos ? message : message.substr(at + lead.size());
  if (out.size() > 300) out = out.substr(0, 150) + " ... " + out.substr(out.size() - 130);
  return out;
}

// The one script written into the page itself, which sets the theme before
// anything is drawn, named by its hash for the content security policy.
inline const std::string& themeScriptHash() {
  static const std::string hash = [] {
    const Asset page = uiIndexHtml();
    const std::string_view html(reinterpret_cast<const char*>(page.data), page.size);
    const size_t from = html.find("<script>") + 8, to = html.find("</script>", from);
    const auto digest = sha256(html.substr(from, to - from));
    return "sha256-" + httplib::detail::base64_encode(std::string(digest.begin(), digest.end()));
  }();
  return hash;
}

// Whether a Host header could only come from someone who meant this machine or
// its network. A web page can point a name of its own at 127.0.0.1 after it has
// loaded, and the browser then treats this server as part of that site; but
// it still says the name. Addresses, names without a dot and endings that are
// never given out on the public internet cannot be used that way.
inline bool privateHost(std::string host) {
  if (!host.empty() && host[0] == '[') return true;
  host = host.substr(0, host.find(':'));
  if (!host.empty() && host.back() == '.') host.pop_back();
  const size_t dot = host.rfind('.');
  if (dot == std::string::npos) return true;
  std::string last = host.substr(dot + 1);
  std::transform(last.begin(), last.end(), last.begin(), [](unsigned char c) { return char(std::tolower(c)); });
  if (!last.empty() && last.find_first_not_of("0123456789") == std::string::npos) return true;
  for (const char* ending : {"localhost", "local", "internal", "test"}) if (last == ending) return true;
  return false;
}

// The methods that a path takes, as an Allow header lists them, or nothing if
// there is no such path. A route is written "GET /api/collections/{name}", where
// {...} stands for one part of the path, or for all of the rest at the end of
// .../docs/{id}, as an id may hold slashes.
inline std::string methodsFor(const std::vector<std::string>& routes, const std::string& path) {
  auto fits = [&path](std::string_view route) {
    size_t at = 0;
    for (size_t i = 0; i < route.size();) {
      if (route[i] != '{') { if (at >= path.size() || path[at] != route[i]) return false; ++at; ++i; continue; }
      const size_t from = at;
      const bool rest = route.substr(i) == "{id}" && route.find("/docs/") != std::string_view::npos;
      while (at < path.size() && (rest || path[at] != '/')) ++at;
      if (at == from) return false;
      i = route.find('}', i) + 1;
    }
    return at == path.size();
  };
  std::string out;
  for (const std::string& route : routes) {
    const size_t space = route.find(' ');
    if (fits(std::string_view(route).substr(space + 1))) out += (out.empty() ? "" : ", ") + route.substr(0, space);
  }
  return out;
}

inline void buildServer(httplib::Server& svr, Database& db, const ServerOptions& opt) {
  using httplib::Request;
  using httplib::Response;
  static const auto started = std::chrono::steady_clock::now();
  static const long long startedAt = nowMs();
  std::shared_ptr<Admin> ownAdmin = opt.admin ? nullptr : std::make_shared<Admin>(std::string());
  Admin* admin = opt.admin ? opt.admin : ownAdmin.get();

  svr.set_payload_max_length(64u << 20);
  // The library's default also sets SO_REUSEPORT, which lets a second server
  // bind a port that is already being served. Only allow quick restarts.
  svr.set_socket_options([](socket_t sock) {
    int yes = 1;
    ::setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof yes);
  });

  auto fail = [](Response& res, int status, const std::string& message) {
    res.status = status;
    // The message may quote bytes from the request that are not valid UTF-8.
    res.set_content(json{{"error", message}}.dump(-1, ' ', false, json::error_handler_t::replace), "application/json");
  };

  // Every API handler returns JSON; errors become a status and {"error": "..."}.
  // `route` names it in the request counts, with the time each call took. One
  // that answers with something else than JSON returns kAnswered.
  const json kAnswered(json::value_t::discarded);
  const Replica* replica = opt.replica;
  auto routes = std::make_shared<std::vector<std::string>>();
  auto api = [fail, admin, routes, replica](const char* route, std::function<json(const Request&, Response&)> fn) {
    routes->push_back(route);
    RouteStats* stats = &admin->metrics.route(route);
    const bool refused = replica && changesData(route);
    return [fn, fail, stats, refused, replica](const Request& req, Response& res) {
      const auto t0 = std::chrono::steady_clock::now();
      struct Timed {
        RouteStats* stats; const Response& res; std::chrono::steady_clock::time_point t0;
        ~Timed() {
          stats->add(uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count()), res.status >= 400);
        }
      } timed{stats, res, t0};
      try {
        if (refused) throw Refused("this server is a read replica and takes no changes; send them to its primary at " + replica->primary());
        json out = fn(req, res);
        if (!out.is_discarded()) res.set_content(out.dump(-1, ' ', false, json::error_handler_t::replace), "application/json");
      } catch (const NotFound& e) { fail(res, 404, e.what());
      } catch (const Conflict& e) { fail(res, 409, e.what());
      } catch (const TooBusy& e) { fail(res, 429, e.what());
      } catch (const Refused& e) { fail(res, 403, e.what());
      } catch (const EmbedFailed& e) { fail(res, 502, e.what());
      } catch (const std::invalid_argument& e) { fail(res, 400, e.what());
      } catch (const json::parse_error& e) { fail(res, 400, "the request body is not valid JSON: " + whereJsonBroke(e.what()));
      } catch (const json::exception& e) { fail(res, 400, std::string("unexpected value in request: ") + e.what());
      } catch (const std::exception& e) { fail(res, 500, e.what()); }
    };
  };
  auto body = [](const Request& req) {
    if (req.body.empty()) return json(json::object());
    if (jsonDepth(req.body) > kMaxJsonDepth)
      throw std::invalid_argument("the request body nests lists and objects more than " + std::to_string(kMaxJsonDepth) + " deep");
    return json::parse(req.body);
  };

  const std::string key = opt.key;

  // Keys are enforced as soon as there is one: the key given at start, or any
  // made since. With none, the API is open.
  auto enforced = [admin, key] { return !key.empty() || admin->keys.size() > 0; };

  // Who is calling, from 'Authorization: Bearer <key>'.
  auto identify = [admin, key, enforced](const Request& req) {
    Caller c;
    if (!enforced()) { c.role = Role::Write; c.kind = "open"; return c; }
    // The name of the scheme may be written in any case.
    const std::string header = req.get_header_value("Authorization");
    std::string scheme = header.substr(0, 7);
    std::transform(scheme.begin(), scheme.end(), scheme.begin(), [](unsigned char ch) { return char(std::tolower(ch)); });
    if (scheme != "bearer ") return c;
    const std::string secret = header.substr(std::min(header.find_first_not_of(' ', 7), header.size()));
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
      if (slash != std::string::npos) {
        const std::string rest = req.path.substr(slash + 1);
        if (rest == "search" || rest == "bench") return false;
      }
    }
    return true;
  };

  // Whether a browser sent this from a page of another site. Without a key any
  // page the user visits could otherwise post to a server on their machine, as
  // browsers allow that without asking. With one it cannot: a page cannot add
  // the Authorization header. Programs other than browsers send no Origin.
  auto fromAnotherSite = [](const Request& req) {
    if (req.method == "GET" || req.method == "HEAD" || !req.has_header("Origin")) return false;
    if (req.get_header_value("Sec-Fetch-Site") == "same-origin") return false;
    const std::string origin = req.get_header_value("Origin");
    const size_t scheme = origin.find("://");
    const std::string from = scheme == std::string::npos ? std::string() : origin.substr(scheme + 3);
    return from.empty() || (from != req.get_header_value("Host") && from != req.get_header_value("X-Forwarded-Host"));
  };

  const bool localOnly = opt.localOnly;
  svr.set_pre_routing_handler([localOnly, ownAdmin, admin, enforced, identify, needsWrite, fromAnotherSite, fail](const Request& req, Response& res) {
    res.set_header("X-Content-Type-Options", "nosniff");
    res.set_header("Referrer-Policy", "no-referrer");
    if (req.path.rfind("/api/", 0) == 0) res.set_header("Cache-Control", "no-store");   // documents, and once a new key
    else {
      // The console loads only what this server sends, and no other site may
      // show it in a frame, where a click could be lured onto its buttons.
      res.set_header("Content-Security-Policy", "default-src 'self'; script-src 'self' '" + themeScriptHash() + "'; style-src 'self' 'unsafe-inline'; "
                                                "img-src 'self' data:; object-src 'none'; base-uri 'none'; form-action 'self'; frame-ancestors 'none'");
      res.set_header("X-Frame-Options", "DENY");
    }
    if (req.path.rfind("/api/", 0) == 0 && !enforced() && fromAnotherSite(req)) {
      admin->metrics.forbidden.fetch_add(1, std::memory_order_relaxed);
      fail(res, 403, "this request came from a page on another site (" + req.get_header_value("Origin") + "), which may not change this server");
      return httplib::Server::HandlerResponse::Handled;
    }
    if (localOnly && req.path.rfind("/api/", 0) == 0 && !enforced() && !privateHost(req.get_header_value("Host"))) {
      admin->metrics.forbidden.fetch_add(1, std::memory_order_relaxed);
      fail(res, 403, "this server has no key and answers only to localhost, not to the name '" + req.get_header_value("Host") + "'; set a key to reach it under another name");
      return httplib::Server::HandlerResponse::Handled;
    }
    if (req.path.rfind("/api/", 0) != 0 || req.path == "/api/meta" || !enforced())
      return httplib::Server::HandlerResponse::Unhandled;
    const Caller who = identify(req);
    if (who.role == Role::None) {
      admin->metrics.unauthorised.fetch_add(1, std::memory_order_relaxed);
      res.set_header("WWW-Authenticate", "Bearer");
      fail(res, 401, "this server needs a key: send 'Authorization: Bearer <key>'");
      return httplib::Server::HandlerResponse::Handled;
    }
    if (who.role != Role::Write && needsWrite(req)) {
      admin->metrics.forbidden.fetch_add(1, std::memory_order_relaxed);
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

  // A parameter nobody reads is refused, as a field in a body is. Passing over a
  // misspelt 'after' would send a program that walks the pages round for ever.
  auto onlyParams = [](const Request& req, std::initializer_list<const char*> known) {
    for (const auto& param : req.params) {
      if (std::find(known.begin(), known.end(), param.first) != known.end()) continue;
      std::string list;
      for (const char* k : known) list += (list.empty() ? "" : ", ") + std::string(k);
      throw std::invalid_argument("unknown parameter '" + param.first + "' in the address (it takes " + list + ")");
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

  auto flagParam = [](const Request& req, const char* name) {
    if (!req.has_param(name)) return false;
    const std::string s = req.get_param_value(name);
    if (s != "true" && s != "false") throw std::invalid_argument(std::string("'") + name + "' must be true or false");
    return s == "true";
  };

  // A browser keeps these and asks each time whether its copy is still good.
  auto asset = [](Asset (*get)(), const char* type) {
    const Asset file = get();
    const std::string tag = "\"" + sha256Hex(std::string_view(reinterpret_cast<const char*>(file.data), file.size)).substr(0, 16) + "\"";
    return [get, type, tag](const Request& req, Response& res) {
      Asset a = get();
      res.set_header("Cache-Control", "no-cache");
      res.set_header("ETag", tag);
      if (req.get_header_value("If-None-Match").find(tag) != std::string::npos) { res.status = 304; return; }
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
  svr.Get("/api/meta", api("GET /api/meta", [=](const Request& req, Response&) {
    auto up = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - started).count();
    const Caller who = identify(req);
    return json{{"name", "quarry"}, {"version", version}, {"demo", demo},
                {"demo_target", demoTarget ? demoTarget->load() : 0}, {"needs_key", enforced()}, {"uptime_s", up},
                {"role", who.role == Role::None ? json() : json(roleName(who.role))}, {"replica", replica != nullptr},
                {"key", who.kind == "key" ? json{{"id", who.id}, {"name", who.name}} : json()}};
  }));

  svr.Get("/api/collections", api("GET /api/collections", [&db](const Request&, Response&) {
    json out = json::array();
    for (auto& c : db.list()) out.push_back(c->stats());
    return json{{"collections", out}};
  }));

  svr.Post("/api/collections", api("POST /api/collections", [&db, body, audited](const Request& req, Response& res) {
    const json settings = body(req);
    const Config cfg = Database::parseConfig(settings);
    refuseUnknown(settings, "the collection settings", {"name", "dim", "metric", "embedder", "m", "ef_construction", "quantisation", "endpoint", "model", "embed_batch"});
    return audited(req, "collection.create", cfg.name, [&](json& detail) {
      auto c = db.create(cfg);
      detail = {{"dim", cfg.dim}, {"metric", metricName(cfg.metric)}, {"embedder", cfg.embedder}, {"quantisation", cfg.quantisation}};
      if (cfg.embedder == "http") { detail["endpoint"] = cfg.endpoint; detail["model"] = cfg.model; }
      res.status = 201;
      return c->stats();
    });
  }));

  // Any name, so one that no collection can have is answered with "no
  // collection named" it rather than "no such endpoint".
  const std::string one = "/api/collections/([^/]+)";

  svr.Get(one, api("GET /api/collections/{name}", [&db](const Request& req, Response&) { return db.get(req.matches[1])->stats(); }));

  svr.Delete(one, api("DELETE /api/collections/{name}", [&db, audited](const Request& req, Response&) {
    const std::string name = req.matches[1];
    return audited(req, "collection.delete", name, [&](json& detail) {
      auto c = db.get(name);
      detail = {{"documents", c->count()}};
      c.reset();
      if (!db.drop(name)) throw NotFound("no collection named '" + name + "'");
      return json{{"deleted", true}};
    });
  }));

  svr.Post(one + "/docs", api("POST /api/collections/{name}/docs", [&db, body](const Request& req, Response&) {
    json b = body(req);
    if (!b.is_object() || !b.contains("docs")) throw std::invalid_argument("send {\"docs\": [...]}");
    refuseUnknown(b, "the request", {"docs"});
    auto c = db.get(req.matches[1]);
    size_t unchanged = 0;
    const size_t n = c->upsert(b["docs"], &unchanged);
    return json{{"upserted", n}, {"unchanged", unchanged}, {"count", c->count()}};
  }));

  svr.Get(one + "/docs", api("GET /api/collections/{name}/docs", [&db, onlyParams, wholeParam, flagParam](const Request& req, Response&) {
    onlyParams(req, {"limit", "after", "vector"});
    return db.get(req.matches[1])->list(req.get_param_value("after"), wholeParam(req, "limit", 100), flagParam(req, "vector"));
  }));

  svr.Post(one + "/docs/delete", api("POST /api/collections/{name}/docs/delete", [&db, body](const Request& req, Response&) {
    const json b = body(req);
    if (!b.is_object()) throw std::invalid_argument("send {\"ids\": [...]} or {\"filter\": {...}}");
    refuseUnknown(b, "the request", {"ids", "filter"});
    auto c = db.get(req.matches[1]);
    const size_t n = c->removeMany(b.value("ids", json()), b.value("filter", json()));
    return json{{"deleted", n}, {"count", c->count()}};
  }));

  // Not (.+), which stops at a line break: an id may hold any character.
  svr.Get(one + "/docs/([\\s\\S]+)", api("GET /api/collections/{name}/docs/{id}", [&db, onlyParams, flagParam](const Request& req, Response&) {
    onlyParams(req, {"vector"});
    auto d = db.get(req.matches[1])->get(req.matches[2], flagParam(req, "vector"));
    if (!d) throw NotFound("no document with id '" + req.matches[2].str() + "'");
    return *d;
  }));

  svr.Patch(one + "/docs/([\\s\\S]+)", api("PATCH /api/collections/{name}/docs/{id}", [&db, body](const Request& req, Response&) {
    const json b = body(req);
    if (!b.is_object() || !b.contains("meta")) throw std::invalid_argument("send {\"meta\": {...}} with the fields to change");
    refuseUnknown(b, "the request", {"meta"});
    auto d = db.get(req.matches[1])->patchMeta(req.matches[2], b["meta"]);
    if (!d) throw NotFound("no document with id '" + req.matches[2].str() + "'");
    return *d;
  }));

  svr.Delete(one + "/docs/([\\s\\S]+)", api("DELETE /api/collections/{name}/docs/{id}", [&db](const Request& req, Response&) {
    if (!db.get(req.matches[1])->remove(req.matches[2]))
      throw NotFound("no document with id '" + req.matches[2].str() + "'");
    return json{{"deleted", true}};
  }));

  svr.Post(one + "/search", api("POST /api/collections/{name}/search", [&db, body, admin](const Request& req, Response&) {
    const auto t0 = std::chrono::steady_clock::now();
    auto c = db.get(req.matches[1]);
    const json b = body(req);
    json out = c->search(b);
    const uint64_t us = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
    if (admin->slow.isSlow(us)) {
      // What was asked and how it was answered; never the hits themselves.
      json e = {{"at", nowMs()}, {"collection", c->config().name}, {"total_us", us}, {"engine_us", out["took_us"]}, {"embed_us", out.contains("embed_us") ? out["embed_us"] : json()},
                {"mode", out["mode"]}, {"plan", out["plan"]}, {"k", out["k"]}, {"hits", out["hits"].size()},
                {"matched", out["matched"]}, {"total", out["total"]}, {"ef", out.contains("ef") ? out["ef"] : json()},
                {"text", b.contains("text") && b["text"].is_string() ? json(clip(b["text"].get<std::string>(), 200)) : json()},
                {"has_vector", b.contains("vector") && !b["vector"].is_null()}, {"like", b.contains("like") ? b["like"] : json()},
                {"exact", b.contains("exact") && b["exact"].is_boolean() && b["exact"].get<bool>()},
                {"filter", b.contains("filter") && !b["filter"].is_null() ? json(clip(b["filter"].dump(-1, ' ', false, json::error_handler_t::replace), 300)) : json()}};
      admin->slow.add(std::move(e));
    }
    return out;
  }));

  svr.Get(one + "/facets", api("GET /api/collections/{name}/facets", [&db](const Request& req, Response&) { return db.get(req.matches[1])->facets(); }));

  svr.Get(one + "/map", api("GET /api/collections/{name}/map", [&db, onlyParams, wholeParam](const Request& req, Response&) {
    onlyParams(req, {"n"});
    return db.get(req.matches[1])->map(wholeParam(req, "n", 1500));
  }));

  // A benchmark holds a core for seconds, so only one runs at a time.
  static std::atomic<bool> benching{false};
  svr.Post(one + "/bench", api("POST /api/collections/{name}/bench", [&db, body](const Request& req, Response&) {
    auto c = db.get(req.matches[1]);
    json b = body(req);
    bool expected = false;
    if (!benching.compare_exchange_strong(expected, true)) throw TooBusy("a benchmark is already running");
    struct Release { ~Release() { benching = false; } } release;
    return c->bench(b);
  }));

  svr.Post(one + "/compact", api("POST /api/collections/{name}/compact", [&db, audited](const Request& req, Response&) {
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

  // What followed a damaged record in the log was kept in a file at the start
  // that found it. This loads what can be read of it as a collection of its own.
  svr.Post(one + "/recover", api("POST /api/collections/{name}/recover", [&db, admin, body, audited](const Request& req, Response& res) {
    const std::string name = req.matches[1];
    const json b = body(req);
    if (!b.is_object() || !b.contains("as") || !b["as"].is_string()) throw std::invalid_argument("send {\"as\": \"<new collection name>\"}");
    refuseUnknown(b, "a recovery", {"as"});
    const std::string as = b["as"].get<std::string>();
    return audited(req, "collection.recover", validName(name) ? name : "(refused name)", [&](json& detail) {
      detail = {{"as", validName(as) ? as : "(refused name)"}};
      json report;
      auto c = admin->snapshots.recover(db, name, as, report);
      detail["documents"] = c->count();
      detail["skipped_bytes"] = report["skipped_bytes"];
      json out = c->stats();
      out["recovery"] = std::move(report);
      res.status = 201;
      return out;
    });
  }));

  svr.Post(one + "/verify", api("POST /api/collections/{name}/verify", [&db, audited](const Request& req, Response&) {
    auto c = db.get(req.matches[1]);
    return audited(req, "collection.verify", c->config().name, [&](json& detail) {
      json out = c->verify();
      detail = {{"status", out["status"]}};
      for (const json& check : out["checks"])
        if (check["status"] != "ok") detail["problems"].push_back(check["name"]);
      return out;
    });
  }));

  svr.Post(one + "/snapshot", api("POST /api/collections/{name}/snapshot", [&db, audited](const Request& req, Response&) {
    auto c = db.get(req.matches[1]);
    return audited(req, "collection.save-graph", c->config().name, [&](json& detail) {
      // false for a collection kept in memory, which has no file to save to.
      const bool saved = c->snapshot();
      detail = {{"saved", saved}};
      return json{{"saved", saved}};
    });
  }));

  // ---- replication ----

  // Any key may ask how fresh the answers of this server are.
  svr.Get("/api/replication", api("GET /api/replication", [replica](const Request&, Response&) {
    return replica ? replica->status() : json{{"role", "primary"}};
  }));

  // What a replica reads. A log holds deleted documents until it is compacted,
  // so a read-only key is not enough, and a server that asks nobody for a key
  // does not hand its logs out at all.
  auto forReplicas = [enforced] {
    if (!enforced()) throw Refused("this server has no key, and only gives its logs to replicas that send one; start it with --key or make a key on the Admin page");
  };

  svr.Get("/api/admin/replication", api("GET /api/admin/replication", [&db, forReplicas](const Request&, Response&) {
    forReplicas();
    json out = {{"collections", json::array()}, {"unavailable", json::array()}};
    for (const auto& c : db.list()) out["collections"].push_back(c->config().toJson());
    for (const auto& [folder, reason] : db.skipped()) out["unavailable"].push_back(folder);
    return out;
  }));

  svr.Get("/api/admin/replication/([^/]+)/log", api("GET /api/admin/replication/{name}/log", [&db, onlyParams, forReplicas, kAnswered](const Request& req, Response& res) {
    forReplicas();
    onlyParams(req, {"from", "crc", "settings"});
    auto number = [&req](const char* name, uint64_t most) {
      const std::string s = req.get_param_value(name);
      if (s.empty() || s.size() > 19 || s.find_first_not_of("0123456789") != std::string::npos || std::stoull(s) > most)
        throw std::invalid_argument(std::string("'") + name + "' must be a whole number from 0 to " + std::to_string(most));
      return std::stoull(s);
    };
    const Collection::Place from{number("from", uint64_t(std::numeric_limits<int64_t>::max())), uint32_t(number("crc", UINT32_MAX))};
    const auto c = db.get(req.matches[1]);
    if (number("settings", UINT32_MAX) != settingsChecksum(c->config())) throw Conflict("the settings of this collection are not the ones given");
    Collection::LogPart part = c->logAfter(from, Replica::kPart);
    if (!part.follows) throw Conflict("the log does not begin with the " + std::to_string(from.bytes) + " bytes described; read it from the start");
    res.set_header("X-Quarry-Log-Bytes", std::to_string(part.logBytes));
    res.set_content(std::move(part.records), "application/octet-stream");
    return kAnswered;
  }));

  // ---- administration: keys and the audit trail ----

  const bool startKey = !key.empty();
  svr.Get("/api/admin/keys", api("GET /api/admin/keys", [admin, enforced, startKey](const Request&, Response&) {
    return json{{"keys", admin->keys.list()}, {"enforced", enforced()}, {"server_key", startKey},
                {"persistent", admin->keys.persistent()}};
  }));

  svr.Post("/api/admin/keys", api("POST /api/admin/keys", [admin, body, audited, startKey](const Request& req, Response& res) {
    const json b = body(req);
    if (!b.is_object() || !b.contains("name") || !b["name"].is_string()) throw std::invalid_argument("'name' is required");
    refuseUnknown(b, "a new key", {"name", "role"});
    Role role = Role::None;
    if (!b.contains("role") || !b["role"].is_string() || !KeyStore::parseRole(b["role"].get<std::string>(), role))
      throw std::invalid_argument("'role' must be read or write");
    const std::string name = b["name"].get<std::string>();
    return audited(req, "key.create", name, [&](json& detail) {
      detail = {{"role", roleName(role)}};
      auto [made, secret] = admin->keys.create(name, role, startKey);
      detail["id"] = made.id;
      res.status = 201;
      json out = made.toJson();
      out["secret"] = secret;
      return out;
    });
  }));

  svr.Delete(R"(/api/admin/keys/([0-9a-f]{1,32}))", api("DELETE /api/admin/keys/{id}", [admin, audited, startKey](const Request& req, Response&) {
    const std::string id = req.matches[1];
    const std::optional<ApiKey> target = admin->keys.find(id);
    if (!target) throw NotFound("no key with id '" + id + "'");
    return audited(req, "key.revoke", target->name, [&](json& detail) {
      detail = {{"id", id}, {"role", roleName(target->role)}};
      if (!admin->keys.revoke(id, startKey)) throw NotFound("no key with id '" + id + "'");
      return json{{"revoked", true}, {"keys", admin->keys.size()}};
    });
  }));

  // ---- administration: snapshots ----

  svr.Get("/api/admin/snapshots", api("GET /api/admin/snapshots", [admin](const Request&, Response&) {
    return json{{"snapshots", admin->snapshots.list()}, {"available", admin->snapshots.available()}};
  }));

  svr.Post("/api/admin/snapshots", api("POST /api/admin/snapshots", [&db, admin, body, audited](const Request& req, Response& res) {
    const json b = body(req);
    if (!b.is_object() || !b.contains("collection") || !b["collection"].is_string()) throw std::invalid_argument("'collection' is required");
    refuseUnknown(b, "a new snapshot", {"collection", "name"});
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

  svr.Post(snap + "/restore", api("POST /api/admin/snapshots/{name}/restore", [&db, admin, body, audited](const Request& req, Response& res) {
    const std::string name = req.matches[1];
    const json b = body(req);
    if (!b.is_object() || !b.contains("as") || !b["as"].is_string()) throw std::invalid_argument("send {\"as\": \"<new collection name>\"}");
    refuseUnknown(b, "a restore", {"as"});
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

  svr.Delete(snap, api("DELETE /api/admin/snapshots/{name}", [admin, audited](const Request& req, Response&) {
    const std::string name = req.matches[1];
    return audited(req, "snapshot.delete", validSnapshotName(name) ? name : "(refused name)", [&](json& detail) {
      const std::optional<json> was = admin->snapshots.remove(name);
      if (!was) throw NotFound("no snapshot named '" + name + "'");
      detail = {{"collection", was->value("collection", std::string())}, {"bytes", was->value("bytes", 0ULL)}};
      return json{{"deleted", true}};
    });
  }));

  // ---- administration: status, slow queries, settings ----

  const std::string dataDir = db.dir();
  svr.Get("/api/admin/status", api("GET /api/admin/status", [&db, admin, enforced, startKey, version, dataDir, replica](const Request&, Response&) {
    const auto up = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - started).count();
    uint64_t engine = 0, documents = 0, deleted = 0;
    size_t collections = 0;
    for (auto& c : db.list()) {
      const json s = c->stats();
      engine += s["vector_bytes"].get<uint64_t>() + s["graph_bytes"].get<uint64_t>() + s["text_bytes"].get<uint64_t>();
      documents += s["count"].get<uint64_t>();
      deleted += s["deleted"].get<uint64_t>();
      ++collections;
    }
    const uint64_t resident = residentBytes();
    return json{{"version", version}, {"started_at", startedAt}, {"uptime_s", up}, {"pid", long(::getpid())},
                {"memory", {{"resident_bytes", resident ? json(resident) : json()}, {"peak_resident_bytes", peakResidentBytes()}, {"engine_bytes", engine}}},
                {"data", {{"persistent", !dataDir.empty()}, {"dir", dataDir}, {"bytes", directoryBytes(dataDir)},
                          {"snapshots_bytes", directoryBytes(admin->snapshots.dir())}, {"snapshots", admin->snapshots.list().size()}}},
                {"collections", {{"count", collections}, {"documents", documents}, {"deleted", deleted}}},
                {"replication", replica ? replica->status() : json{{"role", "primary"}}},
                {"requests", admin->metrics.toJson()},
                {"access", {{"enforced", enforced()}, {"keys", admin->keys.size()}, {"read_keys", admin->keys.count(Role::Read)},
                            {"write_keys", admin->keys.count(Role::Write)}, {"server_key", startKey}}},
                {"slow_queries", {{"threshold_ms", admin->slow.thresholdMs()}}}, {"audit_entries", admin->audit.total()}};
  }));

  svr.Get("/api/admin/slow", api("GET /api/admin/slow", [admin, onlyParams, wholeParam](const Request& req, Response&) {
    onlyParams(req, {"limit"});
    json out = admin->slow.toJson(std::min<size_t>(std::max<size_t>(wholeParam(req, "limit", 50), 1), SlowLog::kKept));
    out["since"] = admin->metrics.since();
    out["persistent"] = admin->persistent();
    return out;
  }));

  svr.Delete("/api/admin/slow", api("DELETE /api/admin/slow", [admin, audited](const Request& req, Response&) {
    return audited(req, "slow-log.clear", "", [&](json& detail) {
      const size_t n = admin->slow.clear();
      detail = {{"entries", n}};
      admin->saveStats();   // now, or a crash would bring them back
      return json{{"cleared", n}};
    });
  }));

  svr.Get("/api/admin/settings", api("GET /api/admin/settings", [admin](const Request&, Response&) {
    return json{{"slow_query_ms", admin->slow.thresholdMs()}, {"persistent", admin->persistent()}};
  }));

  svr.Post("/api/admin/settings", api("POST /api/admin/settings", [admin, body, audited](const Request& req, Response&) {
    const json b = body(req);
    if (!b.is_object() || !b.contains("slow_query_ms") || !b["slow_query_ms"].is_number() ||
        !(b["slow_query_ms"].get<double>() >= 0.0) || b["slow_query_ms"].get<double>() > SlowLog::kMaxMs)
      throw std::invalid_argument("'slow_query_ms' must be a number from 0 to 600000");
    refuseUnknown(b, "the settings", {"slow_query_ms"});
    return audited(req, "settings.change", "slow_query_ms", [&](json& detail) {
      detail = {{"from", admin->slow.thresholdMs()}};
      admin->setSlowQueryMs(b["slow_query_ms"].get<double>());
      detail["to"] = admin->slow.thresholdMs();
      return json{{"slow_query_ms", admin->slow.thresholdMs()}, {"persistent", admin->persistent()}};
    });
  }));

  svr.Get("/api/admin/audit", api("GET /api/admin/audit", [admin, onlyParams, wholeParam](const Request& req, Response&) {
    onlyParams(req, {"limit"});
    const size_t limit = std::min<size_t>(std::max<size_t>(wholeParam(req, "limit", 100), 1), AuditLog::kKept);
    return json{{"entries", admin->audit.recent(limit)}, {"total", admin->audit.total()},
                {"persistent", admin->audit.persistent()}, {"retained", admin->audit.retained()}};
  }));

  svr.set_error_handler([fail, routes](const Request& req, Response& res) {
    if (!res.body.empty()) return;
    if (const std::string allowed = res.status == 404 ? methodsFor(*routes, req.path) : ""; !allowed.empty()) {
      res.set_header("Allow", allowed);
      return fail(res, 405, req.path + " does not take " + req.method + ", only " + allowed);
    }
    if (res.status == 413) fail(res, 413, "the request body is larger than 64 MB");
    else if (req.path.rfind("/api/", 0) == 0) fail(res, res.status == 404 ? 404 : res.status, res.status == 404 ? "no such endpoint" : "request failed");
  });
}

}  // namespace quarry
