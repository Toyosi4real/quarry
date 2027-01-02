// Encrypted connections, by OpenSSL. Nothing here does cryptography of its own:
// it hands OpenSSL the files and says in plain words what is wrong with them.
// In a build without OpenSSL the same calls exist and say that.
#pragma once
#include <cerrno>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>

#include <httplib.h>

namespace quarry {

#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
constexpr bool kTls = true;
#else
constexpr bool kTls = false;
#endif

// Files that cannot be used, or a build that cannot use any.
struct TlsError : std::runtime_error { using std::runtime_error::runtime_error; };

inline void requireTls(const std::string& option) {
  if (!kTls) throw TlsError(option + " needs a quarry built with TLS, and this one was not: install OpenSSL 3 and configure it with -DQUARRY_TLS=ON");
}

inline void requireReadable(const std::string& path, const std::string& what) {
  FILE* f = std::fopen(path.c_str(), "rb");
  // A folder can be opened but not read.
  if (!f || (std::fgetc(f) == EOF && std::ferror(f))) {
    const std::string why = std::strerror(errno);
    if (f) std::fclose(f);
    throw TlsError("cannot read the " + what + " " + path + ": " + why);
  }
  std::fclose(f);
}

#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
// OpenSSL's reason for the failure it met first, and an empty list of them for next time.
inline std::string opensslReason() {
  const unsigned long e = ERR_get_error();
  const char* why = e ? ERR_reason_error_string(e) : nullptr;
  const std::string out = why ? why : "unknown error";
  ERR_clear_error();
  return out;
}
#endif

// A server that speaks HTTPS only, by the certificate (with any intermediate
// ones after it) and private key in two PEM files. Throws a TlsError that says
// which file is wrong and how.
inline std::unique_ptr<httplib::Server> tlsServer(const std::string& certificate, const std::string& key) {
  requireTls("--tls-cert");
  requireReadable(certificate, "certificate");
  requireReadable(key, "private key");
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
  std::string problem;
  auto svr = std::make_unique<httplib::SSLServer>([&](httplib::tls::ctx_t handle) {
    SSL_CTX* ctx = static_cast<SSL_CTX*>(handle);
    ERR_clear_error();
    // Otherwise OpenSSL asks for a passphrase at the terminal and waits.
    bool locked = false;
    SSL_CTX_set_default_passwd_cb_userdata(ctx, &locked);
    SSL_CTX_set_default_passwd_cb(ctx, [](char*, int, int, void* asked) { *static_cast<bool*>(asked) = true; return -1; });
    if (SSL_CTX_use_certificate_chain_file(ctx, certificate.c_str()) != 1)
      problem = "the certificate " + certificate + " cannot be used (" + opensslReason() + "); it must be a PEM file with the server's certificate first";
    else if (SSL_CTX_use_PrivateKey_file(ctx, key.c_str(), SSL_FILETYPE_PEM) != 1) {
      const bool other = ERR_GET_REASON(ERR_peek_error()) == X509_R_KEY_VALUES_MISMATCH;
      const std::string why = opensslReason();
      problem = locked ? "the private key " + key + " is protected by a passphrase, which a server cannot be asked for; give it one that is not"
              : other ? "the private key " + key + " does not belong to the certificate " + certificate
                      : "the private key " + key + " cannot be used (" + why + "); it must be a PEM file";
    } else if (SSL_CTX_check_private_key(ctx) != 1) {
      problem = "the private key " + key + " does not belong to the certificate " + certificate;
      ERR_clear_error();
    }
    SSL_CTX_set_default_passwd_cb(ctx, nullptr);
    SSL_CTX_set_default_passwd_cb_userdata(ctx, nullptr);
    return problem.empty();
  });
  if (!problem.empty()) throw TlsError(problem);
  if (!svr->is_valid()) throw TlsError("OpenSSL could not be set up");
  return svr;
#else
  return nullptr;
#endif
}

// Checks that a file holds certificates that a client can be told to trust.
inline void checkAuthorities(const std::string& option, const std::string& path) {
  requireTls(option);
  requireReadable(path, "certificate");
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
  ERR_clear_error();
  const std::unique_ptr<X509_STORE, void (*)(X509_STORE*)> store(X509_STORE_new(), X509_STORE_free);
  if (!store || X509_STORE_load_locations(store.get(), path.c_str(), nullptr) != 1)
    throw TlsError("the certificate " + path + " cannot be used (" + opensslReason() + "); it must be a PEM file");
#endif
}

}  // namespace quarry
