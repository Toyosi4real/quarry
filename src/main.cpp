#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <thread>

#include "demo.hpp"
#include "server.hpp"
#include "tls.hpp"

#ifndef QUARRY_VERSION
#define QUARRY_VERSION "0.0.0"
#endif

using namespace quarry;

namespace {

std::atomic<bool> stopRequested{false};
void onSignal(int) { stopRequested = true; }

const char* kHelp =
    "quarry " QUARRY_VERSION " - vector and keyword search engine\n"
    "\n"
    "Usage:\n"
    "  quarry serve [options]     start the server and console\n"
    "  quarry bench [options]     measure accuracy and speed on generated vectors\n"
    "  quarry --version\n"
    "\n"
    "serve options:\n"
    "  --port <n>       port to listen on (default 7700)\n"
    "  --host <addr>    address to bind (default 127.0.0.1)\n"
    "  --data <dir>     where collections are stored (default ./quarry-data)\n"
    "  --memory         keep everything in memory, write nothing\n"
    "  --key <secret>   a read-write key: require 'Authorization: Bearer <secret>'\n"
    "                   on the API (more keys can be made on the Admin page).\n"
    "                   QUARRY_KEY in the environment does the same without\n"
    "                   showing the key in the list of running programs\n"
    "  --tls-cert <file>, --tls-key <file>\n"
    "                   serve HTTPS, and only that, with this certificate and private\n"
    "                   key (PEM files; any intermediate certificates follow the\n"
    "                   server's own in the first)\n"
    "  --audit-size <n> most megabytes the audit log may take on disk (default 20)\n"
    "  --audit-files <n> files it is split into; the oldest is deleted to make\n"
    "                   room for new entries (default 5)\n"
    "  --embed-host <host:port>\n"
    "                   let collections call an embedding model there (http); may be\n"
    "                   repeated. Without it only this machine may be called. The key\n"
    "                   in QUARRY_EMBED_KEY is sent to the hosts named here only\n"
    "  --replica-of <address>\n"
    "                   follow the server there (its primary): hold a copy of all its\n"
    "                   collections, keep up with it, answer searches and take no\n"
    "                   writes. Needs a read-write key of the primary in\n"
    "                   QUARRY_PRIMARY_KEY and a data directory of its own. The\n"
    "                   address is host:port, or https://host:port for a primary\n"
    "                   with --tls-cert\n"
    "  --primary-ca <file>\n"
    "                   trust this certificate (PEM) for the primary, in place of\n"
    "                   the authorities this machine trusts\n"
    "  --no-auto-compact\n"
    "                   leave deleted entries where they are until a compaction is\n"
    "                   asked for. Otherwise a collection is compacted when at least\n"
    "                   half of its entries, and a thousand of them, are deleted\n"
    "  --demo           load a sample product catalogue if none exists\n"
    "  --demo-size <n>  products in the sample catalogue (default 12000)\n"
    "\n"
    "bench options:\n"
    "  --n <count>      vectors to index (default 50000)\n"
    "  --dim <d>        dimensions (default 128)\n"
    "  --k <k>          neighbours per query (default 10)\n"
    "  --quantisation int8\n"
    "                   measure the same vectors again with 8-bit codes in memory,\n"
    "                   beside the first figures (writes a temporary folder)\n";

struct Args {
  std::vector<std::string> v;
  size_t i = 0;
  bool more() const { return i < v.size(); }
  std::string next() { return v[i++]; }
  std::string value(const std::string& flag) {
    if (!more()) { std::fprintf(stderr, "quarry: %s needs a value\n", flag.c_str()); std::exit(2); }
    return next();
  }
  std::string filled(const std::string& flag) {
    std::string s = value(flag);
    if (s.empty()) { std::fprintf(stderr, "quarry: %s must not be empty\n", flag.c_str()); std::exit(2); }
    return s;
  }
  long number(const std::string& flag, long lo, long hi) {
    std::string s = value(flag);
    char* end = nullptr;
    long n = std::strtol(s.c_str(), &end, 10);
    if (s.empty() || *end != '\0' || n < lo || n > hi) {
      std::fprintf(stderr, "quarry: %s must be a whole number from %ld to %ld, got '%s'\n", flag.c_str(), lo, hi, s.c_str());
      std::exit(2);
    }
    return n;
  }
};

int serve(Args& a) {
  int port = 7700;
  std::string host = "127.0.0.1", data = "quarry-data", key;
  bool demoMode = false, memory = false, autoCompact = true;
  size_t demoSize = 12000;
  AuditLimits audit;
  EmbedPolicy embeds;
  std::optional<PrimaryAddress> primary;
  std::string primaryAuthority, certificate, certificateKey;
  while (a.more()) {
    std::string f = a.next();
    if (f == "--help" || f == "-h") { std::fputs(kHelp, stdout); return 0; }
    else if (f == "--port") port = int(a.number(f, 0, 65535));
    // Empty, usually from a variable that is not set, these would mean every
    // network address and nowhere at all: refused rather than taken.
    else if (f == "--host") host = a.filled(f);
    else if (f == "--data") data = a.filled(f);
    else if (f == "--key") {
      // An empty key (an unset variable in a start script, say) must not
      // quietly start a server that anyone can write to.
      key = a.value(f);
      if (key.empty()) { std::fprintf(stderr, "quarry: --key must not be empty (leave it out to run without a key)\n"); return 2; }
    }
    else if (f == "--memory") memory = true;
    else if (f == "--audit-size") audit.bytes = uint64_t(a.number(f, 1, 100000)) << 20;
    else if (f == "--audit-files") audit.files = size_t(a.number(f, 2, 100));
    else if (f == "--embed-host") {
      const std::string place = a.filled(f);
      Endpoint e;
      if (!Endpoint::parsePlace(place, e)) { std::fprintf(stderr, "quarry: --embed-host must be a host and port such as 10.0.0.5:8080, got '%s'\n", place.c_str()); return 2; }
      embeds.places.push_back(e.place());
    }
    else if (f == "--replica-of") {
      const std::string where = a.filled(f);
      try { primary = PrimaryAddress::parse(where); }
      catch (const std::invalid_argument& e) { std::fprintf(stderr, "quarry: --replica-of %s\n", e.what()); return 2; }
    }
    else if (f == "--primary-ca") primaryAuthority = a.filled(f);
    else if (f == "--tls-cert") certificate = a.filled(f);
    else if (f == "--tls-key") certificateKey = a.filled(f);
    else if (f == "--demo") demoMode = true;
    else if (f == "--no-auto-compact") autoCompact = false;
    else if (f == "--demo-size") demoSize = size_t(a.number(f, 100, 1000000));
    else { std::fprintf(stderr, "quarry: unknown option '%s' (see quarry --help)\n", f.c_str()); return 2; }
  }

  const bool keyFromFlag = !key.empty();
  if (const char* fromEnvironment = std::getenv("QUARRY_KEY"); fromEnvironment && key.empty()) {
    key = fromEnvironment;
    if (key.empty()) { std::fprintf(stderr, "quarry: QUARRY_KEY is set but empty (unset it to run without a key)\n"); return 2; }
  }

  if (const char* embedKey = std::getenv("QUARRY_EMBED_KEY"); embedKey && *embedKey) {
    embeds.key = embedKey;
    if (embeds.key.find_first_of("\r\n") != std::string::npos) { std::fprintf(stderr, "quarry: QUARRY_EMBED_KEY must be a single line\n"); return 2; }
    if (embeds.places.empty()) std::fprintf(stderr, "quarry: QUARRY_EMBED_KEY is set but not used: name the endpoint it is for with --embed-host\n");
  }

  if (certificate.empty() != certificateKey.empty()) {
    std::fprintf(stderr, "quarry: --tls-cert and --tls-key go together: %s is missing\n", certificate.empty() ? "--tls-cert" : "--tls-key");
    return 2;
  }
  if (!primaryAuthority.empty() && !(primary && primary->encrypted)) {
    std::fprintf(stderr, "quarry: --primary-ca goes with --replica-of https://<host:port>\n");
    return 2;
  }
  // Before anything is opened, so that a wrong path is not found out after
  // minutes of loading, and never means a server without encryption.
  std::unique_ptr<httplib::Server> server;
  try {
    server = certificate.empty() ? std::make_unique<httplib::Server>() : tlsServer(certificate, certificateKey);
    if (primary && primary->encrypted) requireTls("--replica-of https://");
    if (!primaryAuthority.empty()) checkAuthorities("--primary-ca", primaryAuthority);
  } catch (const TlsError& e) {
    std::fprintf(stderr, "quarry: %s\n", e.what());
    return 1;
  }
  httplib::Server& svr = *server;

  if (primary) {
    primary->authority = primaryAuthority;
    if (memory) { std::fprintf(stderr, "quarry: a replica keeps its copy on disk, so --replica-of cannot be used with --memory\n"); return 2; }
    if (demoMode) { std::fprintf(stderr, "quarry: a replica holds only what its primary holds, so --replica-of cannot be used with --demo\n"); return 2; }
    const char* theirs = std::getenv("QUARRY_PRIMARY_KEY");
    primary->key = theirs ? theirs : "";
    if (primary->key.empty() || primary->key.find_first_of("\r\n") != std::string::npos) {
      std::fprintf(stderr, "quarry: --replica-of needs a read-write key of the primary, on a single line, in QUARRY_PRIMARY_KEY\n");
      return 2;
    }
  }

  std::unique_ptr<Database> db;
  try {
    db = std::make_unique<Database>(memory ? std::string() : data, embeds);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "quarry: cannot open %s: %s\n", data.c_str(), e.what());
    return 1;
  }
  try {
    if (primary) Replica::claim(*db, *primary);
    else if (Replica::release(*db)) std::printf("the data in %s was a replica's copy; from now on it is this server's own and takes writes\n", data.c_str());
  } catch (const std::exception& e) {
    std::fprintf(stderr, "quarry: %s\n", e.what());
    return 1;
  }
  for (auto& c : db->list()) {
    std::printf("loaded '%s': %zu documents%s", c->config().name.c_str(), c->count(),
                c->loadedFromSnapshot() ? " (graph restored from snapshot)" : "");
    if (!c->setAside().empty())
      std::printf(", without what followed a damaged record: %llu bytes, copied to %s", static_cast<unsigned long long>(c->tornBytes()), c->setAside().c_str());
    else if (c->tornBytes()) std::printf(", dropped %llu bytes of an unfinished write", static_cast<unsigned long long>(c->tornBytes()));
    std::printf("\n");
  }

  for (auto& [folder, reason] : db->skipped())
    std::fprintf(stderr, "quarry: skipped %s/%s: %s\n", data.c_str(), folder.c_str(), reason.c_str());

  std::unique_ptr<Admin> admin;
  try {
    admin = std::make_unique<Admin>(memory ? std::string() : data, audit);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "quarry: %s\n", e.what());
    return 1;
  }

  std::atomic<size_t> demoTarget{0};
  ServerOptions opt;
  opt.key = key;
  opt.admin = admin.get();
  opt.localOnly = host == "127.0.0.1" || host == "localhost" || host == "::1";
  opt.demo = demoMode;
  opt.demoTarget = &demoTarget;
  opt.version = QUARRY_VERSION;
  std::unique_ptr<Replica> replica;
  if (primary) replica = std::make_unique<Replica>(*db, *primary);
  opt.replica = replica.get();
  buildServer(svr, *db, opt);

  int bound = port == 0 ? svr.bind_to_any_port(host) : (svr.bind_to_port(host, port) ? port : -1);
  if (bound < 0) {
    std::fprintf(stderr, "quarry: cannot listen on %s:%d (is something else using it?)\n", host.c_str(), port);
    return 1;
  }

  std::thread loader;
  if (demoMode) {
    auto existing = db->find("catalogue");
    const size_t from = existing ? demo::resumeAt(*existing, demoSize) : 0;
    if (from < demoSize) {
      demoTarget = demoSize;
      loader = std::thread([&, from] {
        try {
          auto c = db->find("catalogue");
          if (!c) {
            Config cfg;
            cfg.name = "catalogue"; cfg.dim = 256;
            c = db->create(cfg);
          }
          for (size_t done = from; done < demoSize && !stopRequested;) {
            json batch = json::array();
            for (size_t j = 0; j < 200 && done < demoSize; ++j, ++done) batch.push_back(demo::product(done));
            c->upsert(batch);
          }
          if (!stopRequested) c->snapshot();
          // Loaded: from here on a smaller count means documents were deleted,
          // not that loading is still under way.
          demoTarget = 0;
        } catch (const std::exception& e) {
          std::fprintf(stderr, "quarry: sample catalogue failed to load: %s\n", e.what());
        }
      });
    }
  }

  std::signal(SIGINT, onSignal);
  std::signal(SIGTERM, onSignal);
  std::thread watcher([&] {
    while (!stopRequested) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    svr.stop();
  });
  std::thread saver([&] {
    for (int tenths = 1; !stopRequested; ++tenths) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      if (tenths % 300 != 0) continue;   // every half a minute
      // Short of memory for a copy of the graph, it is left for the next time.
      try { db->checkpointAll(); }
      catch (const std::exception& e) { std::fprintf(stderr, "quarry: could not save the graphs: %s\n", e.what()); }
      try { admin->saveStats(); }
      catch (const std::exception& e) { std::fprintf(stderr, "quarry: could not save request timings and slow queries: %s\n", e.what()); }
      // A replica gets its compactions from the primary, in the log it copies.
      if (autoCompact && !replica) {
        try {
          db->compactDue([&](const std::string& name, size_t dropped, size_t documents) {
            std::printf("compacted '%s' by itself: %zu deleted entries dropped, %zu documents kept\n", name.c_str(), dropped, documents);
            Caller automatic;
            automatic.kind = "automatic";
            admin->audit.record(automatic, "", "collection.compact", name, json{{"dropped", dropped}, {"documents", documents}, {"automatic", true}}, true);
          });
        } catch (const std::exception& e) { std::fprintf(stderr, "quarry: could not compact: %s\n", e.what()); }
      }
    }
  });

  // An IPv6 address goes in brackets in a link.
  const std::string linked = host.find(':') != std::string::npos ? "[" + host + "]" : host;
  std::printf("quarry %s listening on %s://%s:%d  (%s)\n", QUARRY_VERSION, certificate.empty() ? "http" : "https", linked.c_str(), bound,
              memory ? "in memory" : ("data in " + data).c_str());
  if (!key.empty()) std::printf("the API requires the key given %s\n", keyFromFlag ? "with --key" : "in QUARRY_KEY");
  if (const size_t n = admin->keys.size()) std::printf("the API requires one of %zu stored key%s\n", n, n == 1 ? "" : "s");
  if (key.empty() && admin->keys.size() == 0 && !opt.localOnly)
    std::printf("warning: no key is set, so anyone who can reach %s can read, change and delete everything; start with --key or make a key on the Admin page\n", host.c_str());
  if (replica) {
    std::printf("following %s; writes are refused here\n", replica->primary().c_str());
    replica->start();
  }
  std::fflush(stdout);
  svr.listen_after_bind();

  stopRequested = true;
  watcher.join();
  if (replica) replica->stop();
  saver.join();
  if (loader.joinable()) loader.join();
  try { admin->saveStats(); }
  catch (const std::exception& e) { std::fprintf(stderr, "quarry: could not save request timings and slow queries: %s\n", e.what()); }
  const std::vector<std::string> unsaved = db->flushAll();
  for (const std::string& name : unsaved)
    std::fprintf(stderr, "quarry: the graph of '%s' could not be saved (is the disk full?); every document is in its log, and the graph is rebuilt from that at the next start\n", name.c_str());
  std::printf(unsaved.empty() ? "stopped cleanly\n" : "stopped\n");
  return 0;
}

// A folder for the life of the object.
struct TemporaryFolder {
  std::string path = (fs::temp_directory_path() / "quarry-bench-XXXXXX").string();
  TemporaryFolder() { if (!::mkdtemp(path.data())) throw std::runtime_error("cannot make a temporary folder " + path + ": " + std::strerror(errno)); }
  ~TemporaryFolder() { std::error_code ec; fs::remove_all(path, ec); }
};

// Indexes `n` generated vectors, the same ones each time, and measures searches.
json benchOne(size_t n, size_t dim, size_t k, const std::string& quantisation, const std::string& dir) {
  Config cfg;
  cfg.name = "bench"; cfg.dim = uint32_t(dim); cfg.embedder = "none"; cfg.quantisation = quantisation;
  Collection c(cfg, dir);
  // Clustered data: uniform random vectors in high dimensions are all nearly
  // equidistant, which says little about real embeddings.
  std::mt19937_64 rng(42);
  std::normal_distribution<float> nd;
  const size_t clusters = 256;
  std::vector<float> centres(clusters * dim);
  for (float& x : centres) x = nd(rng);
  auto t0 = std::chrono::steady_clock::now();
  for (size_t done = 0; done < n;) {
    json batch = json::array();
    for (size_t j = 0; j < 1000 && done < n; ++j, ++done) {
      const float* centre = centres.data() + (rng() % clusters) * dim;
      std::vector<float> v(dim);
      for (size_t d = 0; d < dim; ++d) v[d] = centre[d] + 0.7f * nd(rng);
      batch.push_back({{"id", done}, {"vector", v}});
    }
    c.upsert(batch);
  }
  double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  std::printf("indexed %zu vectors of %zu dimensions in %.1f s (%.0f per second)\n", n, dim, secs, double(n) / secs);
  json r = c.bench({{"queries", 1000}, {"k", k}});
  std::printf("exact scan:  p50 %.0f us, p95 %.0f us\n", r["exact"]["p50_us"].get<double>(), r["exact"]["p95_us"].get<double>());
  return r;
}

int bench(Args& a) {
  size_t n = 50000, dim = 128, k = 10;
  std::string quantisation = "none";
  while (a.more()) {
    std::string f = a.next();
    if (f == "--help" || f == "-h") { std::fputs(kHelp, stdout); return 0; }
    else if (f == "--n") n = size_t(a.number(f, 1000, 5000000));
    else if (f == "--dim") dim = size_t(a.number(f, 2, 4096));
    else if (f == "--k") k = size_t(a.number(f, 1, 100));
    else if (f == "--quantisation") {
      quantisation = a.value(f);
      if (quantisation != "none" && quantisation != "int8") { std::fprintf(stderr, "quarry: --quantisation must be none or int8, got '%s'\n", quantisation.c_str()); return 2; }
    }
    else { std::fprintf(stderr, "quarry: unknown option '%s' (see quarry --help)\n", f.c_str()); return 2; }
  }
  try {
    const json plain = benchOne(n, dim, k, "none", "");
    std::printf("\n%6s  %9s  %9s  %9s  %9s\n", "ef", "recall", "p50 us", "p95 us", "per sec");
    for (auto& run : plain["runs"])
      std::printf("%6d  %9.4f  %9.0f  %9.0f  %9.0f\n", run["ef"].get<int>(), run["recall"].get<double>(),
                  run["p50_us"].get<double>(), run["p95_us"].get<double>(), run["qps"].get<double>());
    if (quantisation == "none") return 0;

    std::printf("\nthe same with %s codes in memory and full vectors on disk\n", quantisation.c_str());
    const TemporaryFolder folder;
    const json coded = benchOne(n, dim, k, quantisation, folder.path);
    const double before = double(plain["vector_bytes"].get<uint64_t>()) / double(n), after = double(coded["vector_bytes"].get<uint64_t>()) / double(n);
    std::printf("memory for vectors:  %.0f bytes each instead of %.0f (%.2f times less)\n", after, before, before / after);
    std::printf("\n%6s  %9s  %11s  %9s  %11s\n", "ef", "recall", "unquantised", "p50 us", "unquantised");
    for (size_t i = 0; i < coded["runs"].size(); ++i) {
      const json &x = coded["runs"][i], &y = plain["runs"][i];
      std::printf("%6d  %9.4f  %11.4f  %9.0f  %11.0f\n", x["ef"].get<int>(), x["recall"].get<double>(), y["recall"].get<double>(),
                  x["p50_us"].get<double>(), y["p50_us"].get<double>());
    }
  } catch (const std::exception& e) {
    std::fprintf(stderr, "quarry: the benchmark failed: %s\n", e.what());
    return 1;
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  Args a;
  for (int i = 1; i < argc; ++i) a.v.emplace_back(argv[i]);
  if (!a.more() || a.v[0] == "--help" || a.v[0] == "-h" || a.v[0] == "help") { std::fputs(kHelp, stdout); return a.more() ? 0 : 2; }
  std::string cmd = a.next();
  if (cmd == "--version" || cmd == "-V") { std::printf("quarry %s\n", QUARRY_VERSION); return 0; }
  if (cmd == "serve") return serve(a);
  if (cmd == "bench") return bench(a);
  std::fprintf(stderr, "quarry: unknown command '%s' (see quarry --help)\n", cmd.c_str());
  return 2;
}
