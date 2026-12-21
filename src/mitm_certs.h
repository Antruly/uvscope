#pragma once

#include <filesystem>
#include <string>

struct ssl_ctx_st;

namespace uvscope {

struct ResolvedCertificate {
  std::string cert_pem;
  std::string key_pem;
  bool ephemeral = false;
};

// Generates a short-lived self-signed RSA 2048 server certificate:
// CN=localhost, SAN DNS:localhost, IP:127.0.0.1, IP:::1, 7 days, SHA-256,
// serverAuth EKU. Never persisted.
bool generate_ephemeral_certificate(std::string* cert_pem, std::string* key_pem,
                                    std::string* error);

// Parses the leaf certificate and private key and verifies they match.
bool validate_certificate_pair(const std::string& cert_pem,
                               const std::string& key_pem, std::string* error);

// Resolves the certificate material for a listener:
//   1. cert_id non-empty: read <certs_dir>/<cert_id>/cert.pem and key.pem
//   2. cert_pem/key_pem non-empty: use the pair as given
//   3. otherwise: generate an ephemeral certificate
// All paths validate the parsed pair. Errors never include PEM contents.
bool resolve_certificate(const std::string& cert_id, const std::string& cert_pem,
                         const std::string& key_pem,
                         const std::filesystem::path& certs_dir,
                         ResolvedCertificate* out, std::string* error);

// Builds a SERVER SSL_CTX for MITM interception. ALPN selects only
// "http/1.1"; TLS 1.2/1.3. Returns nullptr and sets error on failure.
ssl_ctx_st* create_tls_server_context(const std::string& cert_pem,
                                      const std::string& key_pem,
                                      std::string* error);

// Builds a CLIENT SSL_CTX for upstream interception. Certificate verification
// is intentionally disabled (VERIFY_NONE): this is a debugging proxy.
ssl_ctx_st* create_tls_client_context(std::string* error);

}  // namespace uvscope
