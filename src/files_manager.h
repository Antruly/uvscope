#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "store.h"

namespace uvscope {

// Filesystem gateway for the desktop Files app. All entry points re-check the
// user's capability and roots; the caller is responsible for the
// files.read / files.write / files.delete permission checks and auditing.
class FilesManager {
 public:
  explicit FilesManager(std::filesystem::path data_dir);

  // Allowed roots for the user. Unrestricted administrators get the filesystem
  // root (or the drive list on Windows); other users get their configured
  // roots, which may be empty.
  nlohmann::json roots(const User& user) const;

  bool list(const User& user, const std::string& path, nlohmann::json* out,
            std::string* error, std::string* code) const;
  bool read(const User& user, const std::string& path, std::size_t max_bytes,
            nlohmann::json* out, std::string* error, std::string* code) const;
  bool write(const User& user, const std::string& path, const std::string& data,
             const std::string& encoding, const std::string& expected_hash,
             nlohmann::json* out, std::string* error, std::string* code) const;
  bool make_directory(const User& user, const std::string& path, nlohmann::json* out,
                      std::string* error, std::string* code) const;
  bool rename_path(const User& user, const std::string& from, const std::string& to,
                   nlohmann::json* out, std::string* error, std::string* code) const;
  bool remove_path(const User& user, const std::string& path, bool permanent,
                   nlohmann::json* out, std::string* error, std::string* code) const;

  bool trash_list(const User& user, nlohmann::json* out, std::string* error) const;
  bool trash_restore(const User& user, const std::string& id, nlohmann::json* out,
                     std::string* error, std::string* code) const;
  bool trash_purge(const User& user, const std::string& id, nlohmann::json* out,
                   std::string* error, std::string* code) const;

  bool upload_init(const User& user, const std::string& path, std::int64_t size,
                   std::string* id, std::string* error, std::string* code);
  bool upload_chunk(const User& user, const std::string& id, std::uint64_t offset,
                    const std::string& data, bool final, nlohmann::json* out,
                    std::string* error, std::string* code);

  bool resolve_download(const User& user, const std::string& path,
                        std::filesystem::path* out, std::uint64_t* size,
                        std::string* error, std::string* code) const;

  static std::string content_disposition(const std::string& filename);

 private:
  struct UploadState {
    std::int64_t user_id = 0;
    std::filesystem::path target;
    std::filesystem::path temp;
    std::uint64_t received = 0;
    std::int64_t expected_size = -1;
    std::chrono::steady_clock::time_point started;
  };

  bool resolve(const User& user, const std::string& raw, bool must_exist,
               std::filesystem::path* out, std::string* error, std::string* code) const;
  bool allowed(const User& user, const std::filesystem::path& path,
               std::string* error, std::string* code) const;
  bool unrestricted(const User& user) const;
  std::vector<std::filesystem::path> configured_roots(const User& user) const;
  std::filesystem::path trash_root(const User& user) const;
  std::filesystem::path trash_item(const User& user, const std::string& id) const;
  static bool valid_trash_id(const std::string& id);

  std::filesystem::path data_dir_;
  mutable std::mutex upload_mutex_;
  std::map<std::string, UploadState> uploads_;
};

}  // namespace uvscope
