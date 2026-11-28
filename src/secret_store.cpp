#include "secret_store.h"

#include <cstring>
#include <fstream>
#include <vector>

#include <openssl/evp.h>
#include <openssl/rand.h>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace uvscope {
namespace {

constexpr std::size_t kKeyBytes = 32;
constexpr std::size_t kIvBytes = 12;
constexpr std::size_t kTagBytes = 16;
constexpr char kPrefix[] = "v1:";

std::string base64_encode(const unsigned char* data, std::size_t size) {
  std::string out(4 * ((size + 2) / 3) + 1, '\0');
  const int written = EVP_EncodeBlock(
      reinterpret_cast<unsigned char*>(&out[0]), data,
      static_cast<int>(size));
  if (written <= 0) return std::string();
  out.resize(static_cast<std::size_t>(written));
  return out;
}

bool base64_decode(const std::string& text, std::vector<unsigned char>* out) {
  if (text.empty() || text.size() % 4 != 0) return false;
  out->assign(3 * (text.size() / 4), 0);
  const int written =
      EVP_DecodeBlock(out->data(),
                      reinterpret_cast<const unsigned char*>(text.data()),
                      static_cast<int>(text.size()));
  if (written < 0) return false;
  std::size_t size = static_cast<std::size_t>(written);
  // Padding is counted as bytes by EVP_DecodeBlock; trim it back off.
  for (std::size_t i = text.size(); i > 0; --i) {
    if (text[i - 1] != '=') break;
    --size;
  }
  out->resize(size);
  return true;
}

bool read_key_file(const std::filesystem::path& path,
                   std::array<unsigned char, kKeyBytes>* key,
                   std::string* error) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    if (error) *error = "cannot read the routing key file";
    return false;
  }
  in.read(reinterpret_cast<char*>(key->data()),
          static_cast<std::streamsize>(key->size()));
  if (in.gcount() != static_cast<std::streamsize>(key->size())) {
    if (error) *error = "the routing key file is not 32 bytes";
    return false;
  }
  return true;
}

bool write_new_key_file(const std::filesystem::path& path,
                        const std::array<unsigned char, kKeyBytes>& key,
                        std::string* error) {
#if defined(_WIN32)
  // _wopen keeps non-ASCII user directories (a Chinese profile name, for
  // example) working; _open would go through the narrow ANSI code page.
  const int fd = ::_wopen(path.c_str(),
                          _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY,
                          _S_IREAD | _S_IWRITE);
  if (fd < 0) {
    if (error) *error = "cannot create the routing key file";
    return false;
  }
  const int written = ::_write(fd, key.data(), static_cast<unsigned int>(key.size()));
  ::_close(fd);
  if (written != static_cast<int>(key.size())) {
    if (error) *error = "cannot write the routing key file";
    return false;
  }
#else
  const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
  if (fd < 0) {
    if (error) *error = "cannot create the routing key file";
    return false;
  }
  std::size_t done = 0;
  while (done < key.size()) {
    const ssize_t n = ::write(fd, key.data() + done, key.size() - done);
    if (n <= 0) break;
    done += static_cast<std::size_t>(n);
  }
  ::close(fd);
  if (done != key.size()) {
    if (error) *error = "cannot write the routing key file";
    return false;
  }
#endif
  return true;
}

}  // namespace

SecretStore::SecretStore(std::filesystem::path key_path)
    : key_path_(std::move(key_path)) {}

bool SecretStore::ensure_key(std::string* error) {
  if (key_ready_) return true;
  std::error_code ec;
  if (std::filesystem::exists(key_path_, ec)) {
    if (!read_key_file(key_path_, &key_, error)) return false;
    key_ready_ = true;
    return true;
  }
  if (RAND_bytes(key_.data(), static_cast<int>(key_.size())) != 1) {
    if (error) *error = "cannot generate a routing key";
    return false;
  }
  if (!write_new_key_file(key_path_, key_, error)) {
    // A concurrent first use may have created it between the check and the
    // create; read that copy instead of failing.
    std::error_code exists_ec;
    if (std::filesystem::exists(key_path_, exists_ec)) {
      if (read_key_file(key_path_, &key_, error)) {
        key_ready_ = true;
        return true;
      }
    }
    return false;
  }
  key_ready_ = true;
  return true;
}

bool SecretStore::encrypt(const std::string& plaintext, std::string* encoded,
                          std::string* error) {
  if (encoded == nullptr) return false;
  std::lock_guard<std::mutex> lock(mutex_);
  if (!ensure_key(error)) return false;

  std::array<unsigned char, kIvBytes> iv{};
  if (RAND_bytes(iv.data(), static_cast<int>(iv.size())) != 1) {
    if (error) *error = "cannot generate an IV";
    return false;
  }

  EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
  if (ctx == nullptr) {
    if (error) *error = "cannot allocate a cipher context";
    return false;
  }
  std::vector<unsigned char> cipher(plaintext.size() + kTagBytes);
  std::array<unsigned char, kTagBytes> tag{};
  int len = 0;
  bool ok = EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, key_.data(),
                               iv.data()) == 1 &&
            EVP_EncryptUpdate(ctx, cipher.data(), &len,
                              reinterpret_cast<const unsigned char*>(
                                  plaintext.data()),
                              static_cast<int>(plaintext.size())) == 1;
  int total = len;
  if (ok) {
    ok = EVP_EncryptFinal_ex(ctx, cipher.data() + total, &len) == 1;
    total += len;
  }
  if (ok) {
    ok = EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, kTagBytes,
                             tag.data()) == 1;
  }
  EVP_CIPHER_CTX_free(ctx);
  if (!ok) {
    if (error) *error = "cannot encrypt the secret";
    return false;
  }
  // Layout: IV || tag || ciphertext.
  std::vector<unsigned char> framed(kIvBytes + kTagBytes +
                                    static_cast<std::size_t>(total));
  std::memcpy(framed.data(), iv.data(), kIvBytes);
  std::memcpy(framed.data() + kIvBytes, tag.data(), kTagBytes);
  std::memcpy(framed.data() + kIvBytes + kTagBytes, cipher.data(),
              static_cast<std::size_t>(total));
  *encoded = std::string(kPrefix) + base64_encode(framed.data(), framed.size());
  return true;
}

bool SecretStore::decrypt(const std::string& encoded, std::string* plaintext,
                          std::string* error) {
  if (plaintext == nullptr) return false;
  if (encoded.rfind(kPrefix, 0) != 0) {
    if (error) *error = "unknown secret format";
    return false;
  }
  std::vector<unsigned char> framed;
  if (!base64_decode(encoded.substr(sizeof(kPrefix) - 1), &framed) ||
      framed.size() < kIvBytes + kTagBytes) {
    if (error) *error = "corrupt secret";
    return false;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  if (!ensure_key(error)) return false;

  const unsigned char* iv = framed.data();
  const unsigned char* tag = framed.data() + kIvBytes;
  const unsigned char* data = framed.data() + kIvBytes + kTagBytes;
  const int data_size = static_cast<int>(framed.size() - kIvBytes - kTagBytes);

  EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
  if (ctx == nullptr) {
    if (error) *error = "cannot allocate a cipher context";
    return false;
  }
  std::vector<unsigned char> plain(static_cast<std::size_t>(data_size) +
                                   kTagBytes);
  int len = 0;
  bool ok = EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, key_.data(),
                               iv) == 1 &&
            EVP_DecryptUpdate(ctx, plain.data(), &len, data, data_size) == 1;
  int total = len;
  if (ok) {
    ok = EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, kTagBytes,
                             const_cast<unsigned char*>(tag)) == 1;
  }
  if (ok) {
    ok = EVP_DecryptFinal_ex(ctx, plain.data() + total, &len) == 1;
    total += len;
  }
  EVP_CIPHER_CTX_free(ctx);
  if (!ok) {
    if (error) *error = "cannot decrypt the secret (wrong key or corrupt data)";
    return false;
  }
  plaintext->assign(reinterpret_cast<char*>(plain.data()),
                    static_cast<std::size_t>(total));
  return true;
}

}  // namespace uvscope
