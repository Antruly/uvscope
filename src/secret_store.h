#pragma once

#include <array>
#include <filesystem>
#include <mutex>
#include <string>

namespace uvscope {

// Encrypts small secrets (upstream proxy passwords) at rest with AES-256-GCM.
//
// The key is a 32-byte random file created on first use next to the database
// (POSIX: mode 0600). It protects a copy of the database from leaking the
// password; it does not protect against code running as the same user, which
// can read the key file just as well. Values are tagged "v1:" so a future
// format can be introduced without guessing at the old one.
class SecretStore {
 public:
  explicit SecretStore(std::filesystem::path key_path);

  bool encrypt(const std::string& plaintext, std::string* encoded,
               std::string* error);
  bool decrypt(const std::string& encoded, std::string* plaintext,
               std::string* error);

 private:
  bool ensure_key(std::string* error);

  std::filesystem::path key_path_;
  std::mutex mutex_;
  std::array<unsigned char, 32> key_{};
  bool key_ready_ = false;
};

}  // namespace uvscope
