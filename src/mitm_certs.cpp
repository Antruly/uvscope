#include "mitm_certs.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <memory>
#include <vector>

#include <openssl/bio.h>
#include <openssl/bn.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include "util.h"

namespace uvscope {
namespace {

using BioPtr = std::unique_ptr<BIO, decltype(&BIO_free)>;
using X509Ptr = std::unique_ptr<X509, decltype(&X509_free)>;
using PkeyPtr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using CtxPtr = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;

std::string bio_string(BIO* bio) {
  if (bio == nullptr) return {};
  char* data = nullptr;
  const long len = BIO_get_mem_data(bio, &data);
  if (len <= 0 || data == nullptr) return {};
  return std::string(data, static_cast<std::size_t>(len));
}

std::string openssl_error_text() {
  const unsigned long code = ERR_get_error();
  if (code == 0) return {};
  char buffer[256] = {0};
  ERR_error_string_n(code, buffer, sizeof(buffer));
  return std::string(buffer);
}

bool safe_cert_id(const std::string& id) {
  if (id.empty() || id.size() > 128) return false;
  for (unsigned char c : id) {
    if (!(std::isxdigit(c) || c == '-' || c == '_')) return false;
  }
  return true;
}

bool add_extension(X509* cert, X509V3_CTX* ctx, int nid, const std::string& value,
                   bool critical) {
  X509_EXTENSION* ext = X509V3_EXT_conf_nid(nullptr, ctx, nid, value.c_str());
  if (ext == nullptr) return false;
  if (critical) X509_EXTENSION_set_critical(ext, 1);
  const bool ok = X509_add_ext(cert, ext, -1) == 1;
  X509_EXTENSION_free(ext);
  return ok;
}

PkeyPtr generate_rsa_key() {
  EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr);
  if (ctx == nullptr) return PkeyPtr(nullptr, &EVP_PKEY_free);
  EVP_PKEY* key = nullptr;
  if (EVP_PKEY_keygen_init(ctx) <= 0 ||
      EVP_PKEY_CTX_set_rsa_keygen_bits(ctx, 2048) <= 0 ||
      EVP_PKEY_keygen(ctx, &key) <= 0) {
    EVP_PKEY_CTX_free(ctx);
    return PkeyPtr(nullptr, &EVP_PKEY_free);
  }
  EVP_PKEY_CTX_free(ctx);
  return PkeyPtr(key, &EVP_PKEY_free);
}

bool parse_certificate_chain(const std::string& pem,
                             std::vector<X509Ptr>* chain,
                             std::string* error) {
  if (pem.find("BEGIN CERTIFICATE") == std::string::npos) {
    if (error) *error = "certificate PEM does not contain a certificate";
    return false;
  }
  BioPtr bio(BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size())), &BIO_free);
  if (!bio) {
    if (error) *error = "could not read the certificate PEM";
    return false;
  }
  X509* leaf = PEM_read_bio_X509_AUX(bio.get(), nullptr, nullptr, nullptr);
  if (leaf == nullptr) {
    ERR_clear_error();
    if (error) *error = "certificate PEM could not be parsed";
    return false;
  }
  chain->emplace_back(leaf, &X509_free);
  while (true) {
    X509* extra = PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr);
    if (extra == nullptr) {
      ERR_clear_error();
      break;
    }
    chain->emplace_back(extra, &X509_free);
    if (chain->size() >= 64) break;
  }
  return true;
}

bool parse_private_key(const std::string& pem, PkeyPtr* out, std::string* error) {
  if (pem.find("PRIVATE KEY") == std::string::npos) {
    if (error) *error = "key PEM does not contain a private key";
    return false;
  }
  BioPtr bio(BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size())), &BIO_free);
  if (!bio) {
    if (error) *error = "could not read the private key PEM";
    return false;
  }
  EVP_PKEY* key = PEM_read_bio_PrivateKey(bio.get(), nullptr, nullptr, nullptr);
  if (key == nullptr) {
    ERR_clear_error();
    if (error) *error = "private key PEM could not be parsed";
    return false;
  }
  *out = PkeyPtr(key, &EVP_PKEY_free);
  return true;
}

int alpn_select_callback(SSL*, const unsigned char** out, unsigned char* outlen,
                         const unsigned char* in, unsigned int inlen, void*) {
  // Only http/1.1 is offered by the interception server. Clients without ALPN
  // (or without an overlapping protocol) still complete the handshake.
  static const char kHttp11[] = "http/1.1";
  const unsigned int want_len = static_cast<unsigned int>(sizeof(kHttp11) - 1);
  unsigned int offset = 0;
  while (offset < inlen) {
    const unsigned int len = in[offset];
    ++offset;
    if (len > inlen - offset) break;
    if (len == want_len &&
        std::memcmp(in + offset, kHttp11, want_len) == 0) {
      *out = in + offset;
      *outlen = static_cast<unsigned char>(len);
      return SSL_TLSEXT_ERR_OK;
    }
    offset += len;
  }
  return SSL_TLSEXT_ERR_NOACK;
}

bool context_use_certificate_and_key(SSL_CTX* ctx, const std::string& cert_pem,
                                     const std::string& key_pem, std::string* error) {
  std::vector<X509Ptr> chain;
  if (!parse_certificate_chain(cert_pem, &chain, error)) return false;
  if (chain.empty()) {
    if (error) *error = "certificate PEM could not be parsed";
    return false;
  }
  if (SSL_CTX_use_certificate(ctx, chain.front().get()) != 1) {
    ERR_clear_error();
    if (error) *error = "certificate could not be loaded into the TLS context";
    return false;
  }
  for (std::size_t i = 1; i < chain.size(); ++i) {
    X509* extra = chain[i].release();
    if (SSL_CTX_add_extra_chain_cert(ctx, extra) != 1) {
      X509_free(extra);
      ERR_clear_error();
      if (error) *error = "certificate chain could not be loaded into the TLS context";
      return false;
    }
  }
  PkeyPtr key(nullptr, &EVP_PKEY_free);
  if (!parse_private_key(key_pem, &key, error)) return false;
  if (SSL_CTX_use_PrivateKey(ctx, key.get()) != 1) {
    ERR_clear_error();
    if (error) *error = "private key could not be loaded into the TLS context";
    return false;
  }
  if (SSL_CTX_check_private_key(ctx) != 1) {
    ERR_clear_error();
    if (error) *error = "certificate and private key do not match";
    return false;
  }
  return true;
}

}  // namespace

bool generate_ephemeral_certificate(std::string* cert_pem, std::string* key_pem,
                                    std::string* error) {
  ERR_clear_error();
  PkeyPtr key = generate_rsa_key();
  if (!key) {
    if (error) *error = "could not generate the ephemeral private key";
    return false;
  }
  X509Ptr cert(X509_new(), &X509_free);
  if (!cert) {
    if (error) *error = "could not allocate the ephemeral certificate";
    return false;
  }
  X509_set_version(cert.get(), 2);
  const std::string serial_hex = random_hex(8);
  BIGNUM* serial_bn = nullptr;
  BN_hex2bn(&serial_bn, serial_hex.c_str());
  if (serial_bn != nullptr) {
    BN_to_ASN1_INTEGER(serial_bn, X509_get_serialNumber(cert.get()));
    BN_free(serial_bn);
  }
  X509_gmtime_adj(X509_getm_notBefore(cert.get()), -300);
  X509_gmtime_adj(X509_getm_notAfter(cert.get()), 7L * 24 * 60 * 60);
  X509_set_pubkey(cert.get(), key.get());
  struct X509_name_st* name = const_cast<struct X509_name_st*>(
      X509_get_subject_name(cert.get()));
  if (name == nullptr ||
      X509_NAME_add_entry_by_txt(
          name, "CN", MBSTRING_ASC,
          reinterpret_cast<const unsigned char*>("localhost"), -1, -1, 0) != 1) {
    if (error) *error = "could not set the ephemeral certificate subject";
    return false;
  }
  X509_set_issuer_name(cert.get(), name);

  X509V3_CTX ctx;
  X509V3_set_ctx_nodb(&ctx);
  X509V3_set_ctx(&ctx, cert.get(), cert.get(), nullptr, nullptr, 0);
  if (!add_extension(cert.get(), &ctx, NID_subject_alt_name,
                     "DNS:localhost,IP:127.0.0.1,IP:::1", false) ||
      !add_extension(cert.get(), &ctx, NID_basic_constraints, "critical,CA:FALSE", true) ||
      !add_extension(cert.get(), &ctx, NID_key_usage,
                     "critical,digitalSignature,keyEncipherment", true) ||
      !add_extension(cert.get(), &ctx, NID_ext_key_usage, "serverAuth", false) ||
      !add_extension(cert.get(), &ctx, NID_subject_key_identifier, "hash", false) ||
      !add_extension(cert.get(), &ctx, NID_authority_key_identifier, "keyid:always",
                     false)) {
    ERR_clear_error();
    if (error) *error = "could not add the ephemeral certificate extensions";
    return false;
  }
  if (X509_sign(cert.get(), key.get(), EVP_sha256()) <= 0) {
    ERR_clear_error();
    if (error) *error = "could not sign the ephemeral certificate";
    return false;
  }
  BioPtr cert_bio(BIO_new(BIO_s_mem()), &BIO_free);
  BioPtr key_bio(BIO_new(BIO_s_mem()), &BIO_free);
  if (!cert_bio || !key_bio || PEM_write_bio_X509(cert_bio.get(), cert.get()) != 1 ||
      PEM_write_bio_PrivateKey(key_bio.get(), key.get(), nullptr, nullptr, 0, nullptr,
                               nullptr) != 1) {
    ERR_clear_error();
    if (error) *error = "could not encode the ephemeral certificate";
    return false;
  }
  const std::string cert_text = bio_string(cert_bio.get());
  const std::string key_text = bio_string(key_bio.get());
  if (cert_text.empty() || key_text.empty()) {
    if (error) *error = "could not encode the ephemeral certificate";
    return false;
  }
  if (cert_pem) *cert_pem = cert_text;
  if (key_pem) *key_pem = key_text;
  return true;
}

bool validate_certificate_pair(const std::string& cert_pem,
                               const std::string& key_pem, std::string* error) {
  ERR_clear_error();
  std::vector<X509Ptr> chain;
  if (!parse_certificate_chain(cert_pem, &chain, error)) return false;
  if (chain.empty()) {
    if (error) *error = "certificate PEM could not be parsed";
    return false;
  }
  PkeyPtr key(nullptr, &EVP_PKEY_free);
  if (!parse_private_key(key_pem, &key, error)) return false;
  if (X509_check_private_key(chain.front().get(), key.get()) != 1) {
    ERR_clear_error();
    if (error) *error = "certificate and private key do not match";
    return false;
  }
  return true;
}

bool resolve_certificate(const std::string& cert_id, const std::string& cert_pem,
                         const std::string& key_pem,
                         const std::filesystem::path& certs_dir,
                         ResolvedCertificate* out, std::string* error) {
  if (out == nullptr) return false;
  ResolvedCertificate resolved;
  if (!trim(cert_id).empty()) {
    const std::string id = trim(cert_id);
    if (!safe_cert_id(id) || certs_dir.empty()) {
      if (error) *error = "certificate not found: " + id;
      return false;
    }
    const auto dir = certs_dir / id;
    const std::string cert = read_file(dir / "cert.pem", 4 * 1024 * 1024);
    const std::string key = read_file(dir / "key.pem", 4 * 1024 * 1024);
    if (cert.empty() || key.empty()) {
      if (error) *error = "certificate not found: " + id;
      return false;
    }
    resolved.cert_pem = cert;
    resolved.key_pem = key;
    resolved.ephemeral = false;
  } else {
    const bool has_cert = !cert_pem.empty();
    const bool has_key = !key_pem.empty();
    if (has_cert != has_key) {
      if (error) *error = "certPem and keyPem must be provided together";
      return false;
    }
    if (has_cert) {
      resolved.cert_pem = cert_pem;
      resolved.key_pem = key_pem;
      resolved.ephemeral = false;
    } else {
      std::string gen_error;
      if (!generate_ephemeral_certificate(&resolved.cert_pem, &resolved.key_pem,
                                          &gen_error)) {
        if (error) {
          *error = gen_error.empty() ? "could not generate an ephemeral certificate"
                                     : gen_error;
        }
        return false;
      }
      resolved.ephemeral = true;
    }
  }
  std::string pair_error;
  if (!validate_certificate_pair(resolved.cert_pem, resolved.key_pem, &pair_error)) {
    if (error) *error = pair_error.empty() ? "certificate and private key are invalid"
                                           : pair_error;
    return false;
  }
  *out = std::move(resolved);
  return true;
}

ssl_ctx_st* create_tls_server_context(const std::string& cert_pem,
                                      const std::string& key_pem,
                                      std::string* error) {
  ERR_clear_error();
  CtxPtr ctx(SSL_CTX_new(TLS_server_method()), &SSL_CTX_free);
  if (!ctx) {
    const std::string detail = openssl_error_text();
    if (error) *error = "could not create the TLS server context" +
                        (detail.empty() ? std::string() : ": " + detail);
    return nullptr;
  }
  SSL_CTX_set_min_proto_version(ctx.get(), TLS1_2_VERSION);
  SSL_CTX_set_verify(ctx.get(), SSL_VERIFY_NONE, nullptr);
  if (!context_use_certificate_and_key(ctx.get(), cert_pem, key_pem, error)) {
    return nullptr;
  }
  SSL_CTX_set_alpn_select_cb(ctx.get(), &alpn_select_callback, nullptr);
  return ctx.release();
}

ssl_ctx_st* create_tls_client_context(std::string* error) {
  ERR_clear_error();
  CtxPtr ctx(SSL_CTX_new(TLS_client_method()), &SSL_CTX_free);
  if (!ctx) {
    const std::string detail = openssl_error_text();
    if (error) *error = "could not create the TLS client context" +
                        (detail.empty() ? std::string() : ": " + detail);
    return nullptr;
  }
  SSL_CTX_set_min_proto_version(ctx.get(), TLS1_2_VERSION);
  // Debugging proxy: upstream certificates are not verified.
  SSL_CTX_set_verify(ctx.get(), SSL_VERIFY_NONE, nullptr);
  return ctx.release();
}

}  // namespace uvscope
