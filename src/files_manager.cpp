#include "files_manager.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <sstream>
#include <system_error>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "crypto.h"
#include "util.h"

namespace uvscope {
namespace {

constexpr std::uint64_t kMaxListingEntries = 5000;
constexpr std::size_t kMaxWriteBytes = 16 * 1024 * 1024;
constexpr std::uint64_t kMaxChunkBytes = 16 * 1024 * 1024;
constexpr auto kUploadTtl = std::chrono::hours(2);

std::string path_text(const std::filesystem::path& path) {
#ifdef _WIN32
  return path.u8string();
#else
  return path.string();
#endif
}

std::filesystem::path path_from_text(const std::string& text) {
  return std::filesystem::u8path(text);
}

std::string lower_ascii(std::string text) {
  for (char& c : text) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
  }
  return text;
}

std::string normalized_compare_text(const std::filesystem::path& path) {
  std::string text = path_text(path);
  std::replace(text.begin(), text.end(), '\\', '/');
#ifdef _WIN32
  text = lower_ascii(text);
#endif
  return text;
}

bool within_root(const std::filesystem::path& root, const std::filesystem::path& candidate) {
  std::string r = normalized_compare_text(root);
  std::string c = normalized_compare_text(candidate);
  if (c == r) return true;
  if (!r.empty() && r.back() != '/') r += '/';
  return c.rfind(r, 0) == 0;
}

std::filesystem::path canonicalish(const std::filesystem::path& path) {
  std::error_code ec;
  const auto absolute = path.is_absolute() ? path : std::filesystem::absolute(path, ec);
  const auto canonical = std::filesystem::weakly_canonical(absolute, ec);
  if (!ec) return canonical;
  return absolute.lexically_normal();
}

std::string iso_from_system(std::chrono::system_clock::time_point point) {
  const std::time_t value = std::chrono::system_clock::to_time_t(point);
  std::tm tm{};
#ifdef _WIN32
  gmtime_s(&tm, &value);
#else
  gmtime_r(&value, &tm);
#endif
  char buffer[32] = {0};
  std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &tm);
  return buffer;
}

std::string iso_from_file_time(std::filesystem::file_time_type value) {
  const auto adjusted =
      std::chrono::time_point_cast<std::chrono::system_clock::duration>(
          value - std::filesystem::file_time_type::clock::now() +
          std::chrono::system_clock::now());
  return iso_from_system(adjusted);
}

bool looks_text(const std::string& data) {
  for (unsigned char c : data) {
    if (c == 0) return false;
    if (c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\b') continue;
    if (c < 0x20) return false;
  }
  return true;
}

bool fail(std::string* error, std::string* code, const std::string& message,
          const std::string& kind) {
  if (error) *error = message;
  if (code) *code = kind;
  return false;
}

bool rename_replace(const std::filesystem::path& from, const std::filesystem::path& to,
                    std::error_code* ec) {
#ifdef _WIN32
  if (MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING)) {
    if (ec) ec->clear();
    return true;
  }
  if (ec) *ec = std::error_code(static_cast<int>(GetLastError()), std::system_category());
  return false;
#else
  std::filesystem::rename(from, to, *ec);
  return !*ec;
#endif
}

bool read_file(const std::filesystem::path& path, std::string* data, std::string* error) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    if (error) *error = "could not open the file for reading";
    return false;
  }
  std::ostringstream buffer;
  buffer << input.rdbuf();
  if (input.bad()) {
    if (error) *error = "could not read the file";
    return false;
  }
  *data = buffer.str();
  return true;
}

bool write_file(const std::filesystem::path& path, const std::string& data,
                std::string* error) {
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  if (!output) {
    if (error) *error = "could not open the file for writing";
    return false;
  }
  output.write(data.data(), static_cast<std::streamsize>(data.size()));
  output.flush();
  if (!output) {
    if (error) *error = "could not write the file";
    return false;
  }
  return true;
}

nlohmann::json path_json(const std::filesystem::path& path) {
  return {{"path", path_text(path)}, {"name", path_text(path.filename())}};
}

}  // namespace

FilesManager::FilesManager(std::filesystem::path data_dir)
    : data_dir_(std::move(data_dir)) {}

bool FilesManager::unrestricted(const User& user) const {
  return user.role == "admin" && user.file_roots.empty();
}

std::vector<std::filesystem::path> FilesManager::configured_roots(const User& user) const {
  std::vector<std::filesystem::path> roots;
  for (const auto& value : user.file_roots) {
    if (value.empty()) continue;
    roots.push_back(canonicalish(path_from_text(value)));
  }
  return roots;
}

nlohmann::json FilesManager::roots(const User& user) const {
  nlohmann::json entries = nlohmann::json::array();
  if (unrestricted(user)) {
#ifdef _WIN32
    for (char drive = 'A'; drive <= 'Z'; ++drive) {
      std::filesystem::path path(std::string(1, drive) + ":\\");
      std::error_code ec;
      if (!std::filesystem::exists(path, ec)) continue;
      entries.push_back({{"path", path_text(path)},
                         {"name", std::string(1, drive) + ":"},
                         {"exists", true}});
    }
#else
    entries.push_back({{"path", "/"}, {"name", "/"}, {"exists", true}});
#endif
  } else {
    for (const auto& root : configured_roots(user)) {
      std::error_code ec;
      const bool exists = std::filesystem::exists(root, ec);
      std::string name = path_text(root.filename());
      if (name.empty()) name = path_text(root);
      entries.push_back({{"path", path_text(root)}, {"name", name}, {"exists", exists}});
    }
  }
  return {{"unrestricted", unrestricted(user)}, {"roots", entries}};
}

bool FilesManager::allowed(const User& user, const std::filesystem::path& path,
                           std::string* error, std::string* code) const {
  if (unrestricted(user)) return true;
  const auto roots = configured_roots(user);
  if (roots.empty()) {
    return fail(error, code, "no file roots are configured for this account", "no_roots");
  }
  for (const auto& root : roots) {
    if (within_root(root, path)) return true;
  }
  return fail(error, code, "path is outside the allowed file roots", "outside_roots");
}

bool FilesManager::resolve(const User& user, const std::string& raw, bool must_exist,
                           std::filesystem::path* out, std::string* error,
                           std::string* code) const {
  if (raw.empty()) return fail(error, code, "path is required", "invalid_path");
  if (raw.find('\0') != std::string::npos) {
    return fail(error, code, "path contains a NUL byte", "invalid_path");
  }
  const auto input = path_from_text(raw);
  if (!input.is_absolute()) {
    return fail(error, code, "path must be absolute", "invalid_path");
  }
  const auto path = canonicalish(input);
  std::error_code ec;
  if (must_exist && !std::filesystem::exists(path, ec)) {
    return fail(error, code, "path does not exist", "not_found");
  }
  if (!allowed(user, path, error, code)) return false;
  *out = path;
  return true;
}

bool FilesManager::list(const User& user, const std::string& path, nlohmann::json* out,
                        std::string* error, std::string* code) const {
  std::filesystem::path directory;
  if (!resolve(user, path, true, &directory, error, code)) return false;
  std::error_code ec;
  if (!std::filesystem::is_directory(directory, ec)) {
    return fail(error, code, "path is not a directory", "not_a_directory");
  }

  nlohmann::json entries = nlohmann::json::array();
  bool truncated = false;
  std::filesystem::directory_iterator iterator(
      directory, std::filesystem::directory_options::skip_permission_denied, ec);
  if (ec) {
    return fail(error, code, "could not open the directory: " + ec.message(),
                "permission_denied");
  }
  for (const auto& entry : iterator) {
    if (entries.size() >= kMaxListingEntries) {
      truncated = true;
      break;
    }
    std::error_code item_error;
    const auto link_status = entry.symlink_status(item_error);
    std::string type = "other";
    if (!item_error) {
      if (std::filesystem::is_symlink(link_status)) type = "symlink";
      else if (std::filesystem::is_directory(link_status)) type = "dir";
      else if (std::filesystem::is_regular_file(link_status)) type = "file";
    }
    const std::string name = path_text(entry.path().filename());
    std::uint64_t size = 0;
    if (type == "file") {
      std::error_code size_error;
      size = entry.file_size(size_error);
      if (size_error) size = 0;
    }
    std::string modified;
    std::error_code time_error;
    const auto modified_time = entry.last_write_time(time_error);
    if (!time_error) modified = iso_from_file_time(modified_time);
    nlohmann::json item = {{"name", name},
                           {"path", path_text(entry.path())},
                           {"type", type},
                           {"size", size},
                           {"modifiedAt", modified},
                           {"hidden", !name.empty() && name[0] == '.'}};
    if (type == "symlink") {
      std::error_code link_error;
      const auto target = std::filesystem::read_symlink(entry.path(), link_error);
      if (!link_error) item["target"] = path_text(target);
    }
    entries.push_back(std::move(item));
  }

  std::sort(entries.begin(), entries.end(), [](const nlohmann::json& left,
                                               const nlohmann::json& right) {
    const std::string left_type = left.value("type", "other");
    const std::string right_type = right.value("type", "other");
    const bool left_dir = left_type == "dir" || left_type == "symlink";
    const bool right_dir = right_type == "dir" || right_type == "symlink";
    if (left_dir != right_dir) return left_dir;
    return lower_ascii(left.value("name", "")) < lower_ascii(right.value("name", ""));
  });

  const auto parent = directory.parent_path();
  *out = {{"path", path_text(directory)},
          {"parent", path_text(parent.empty() ? directory : parent)},
          {"entries", entries},
          {"truncated", truncated}};
  return true;
}

bool FilesManager::read(const User& user, const std::string& path, std::size_t max_bytes,
                        nlohmann::json* out, std::string* error, std::string* code) const {
  std::filesystem::path file;
  if (!resolve(user, path, true, &file, error, code)) return false;
  std::error_code ec;
  if (!std::filesystem::is_regular_file(file, ec)) {
    return fail(error, code, "path is not a regular file", "not_a_file");
  }
  const std::uint64_t size = std::filesystem::file_size(file, ec);
  if (ec) return fail(error, code, "could not stat the file", "io_error");
  if (max_bytes == 0) max_bytes = 2 * 1024 * 1024;
  if (size > max_bytes) {
    return fail(error, code,
                "file is larger than the " + std::to_string(max_bytes) +
                    "-byte preview limit",
                "too_large");
  }
  std::string data;
  std::string read_error;
  if (!read_file(file, &data, &read_error)) return fail(error, code, read_error, "io_error");
  const bool text = looks_text(data);
  const auto modified = std::filesystem::last_write_time(file, ec);
  *out = {{"path", path_text(file)},
          {"name", path_text(file.filename())},
          {"size", data.size()},
          {"modifiedAt", ec ? std::string() : iso_from_file_time(modified)},
          {"encoding", text ? "text" : "base64"},
          {"binary", !text},
          {"content", text ? data : base64_encode(data)},
          {"hash", sha256_hex(data)}};
  return true;
}

bool FilesManager::write(const User& user, const std::string& path, const std::string& data,
                         const std::string& encoding, const std::string& expected_hash,
                         nlohmann::json* out, std::string* error, std::string* code) const {
  std::string payload = data;
  if (lower_ascii(encoding) == "base64") {
    const auto decoded = base64_decode(data);
    if (!decoded) return fail(error, code, "body is not valid base64", "invalid_encoding");
    payload = *decoded;
  }
  if (payload.size() > kMaxWriteBytes) {
    return fail(error, code, "file is too large to write in one request", "too_large");
  }
  std::filesystem::path file;
  if (!resolve(user, path, false, &file, error, code)) return false;
  const auto parent = file.parent_path();
  std::error_code ec;
  if (parent.empty() || !std::filesystem::is_directory(parent, ec)) {
    return fail(error, code, "parent directory does not exist", "parent_missing");
  }
  if (std::filesystem::is_directory(file, ec)) {
    return fail(error, code, "path is a directory", "not_a_file");
  }
  if (!expected_hash.empty()) {
    std::error_code exists_error;
    if (std::filesystem::exists(file, exists_error)) {
      std::string current;
      if (!read_file(file, &current, error)) return false;
      if (sha256_hex(current) != expected_hash) {
        return fail(error, code, "file changed since it was opened", "conflict");
      }
    }
  }
  const auto temporary = parent / (".uvscope-tmp-" + random_hex(8));
  std::string write_error;
  if (!write_file(temporary, payload, &write_error)) {
    return fail(error, code, write_error, "io_error");
  }
  std::error_code status_error;
  const auto target_status = std::filesystem::status(file, status_error);
  if (!status_error && std::filesystem::exists(target_status)) {
    std::error_code permission_error;
    std::filesystem::permissions(temporary, target_status.permissions(), permission_error);
  }
  std::error_code rename_error;
  if (!rename_replace(temporary, file, &rename_error)) {
    std::filesystem::remove(temporary, ec);
    return fail(error, code, "could not replace the file: " + rename_error.message(),
                "io_error");
  }
  const auto modified = std::filesystem::last_write_time(file, ec);
  *out = {{"path", path_text(file)},
          {"name", path_text(file.filename())},
          {"size", payload.size()},
          {"modifiedAt", ec ? std::string() : iso_from_file_time(modified)},
          {"hash", sha256_hex(payload)}};
  return true;
}

bool FilesManager::make_directory(const User& user, const std::string& path,
                                  nlohmann::json* out, std::string* error,
                                  std::string* code) const {
  std::filesystem::path directory;
  if (!resolve(user, path, false, &directory, error, code)) return false;
  const auto parent = directory.parent_path();
  std::error_code ec;
  if (parent.empty() || !std::filesystem::is_directory(parent, ec)) {
    return fail(error, code, "parent directory does not exist", "parent_missing");
  }
  if (std::filesystem::exists(directory, ec)) {
    return fail(error, code, "path already exists", "exists");
  }
  if (!std::filesystem::create_directory(directory, ec)) {
    return fail(error, code, "could not create the directory: " + ec.message(),
                "io_error");
  }
  *out = path_json(directory);
  return true;
}

bool FilesManager::rename_path(const User& user, const std::string& from,
                               const std::string& to, nlohmann::json* out,
                               std::string* error, std::string* code) const {
  std::filesystem::path source;
  std::filesystem::path target;
  if (!resolve(user, from, true, &source, error, code)) return false;
  if (!resolve(user, to, false, &target, error, code)) return false;
  if (source == source.root_path()) {
    return fail(error, code, "cannot rename a filesystem root", "root_protected");
  }
  std::error_code ec;
  const auto parent = target.parent_path();
  if (parent.empty() || !std::filesystem::is_directory(parent, ec)) {
    return fail(error, code, "target parent directory does not exist", "parent_missing");
  }
  if (std::filesystem::exists(target, ec)) {
    return fail(error, code, "target already exists", "exists");
  }
  std::filesystem::rename(source, target, ec);
  if (ec) {
    return fail(error, code, "could not rename: " + ec.message(), "io_error");
  }
  *out = path_json(target);
  return true;
}

bool FilesManager::remove_path(const User& user, const std::string& path, bool permanent,
                               nlohmann::json* out, std::string* error,
                               std::string* code) const {
  std::filesystem::path victim;
  if (!resolve(user, path, true, &victim, error, code)) return false;
  if (victim == victim.root_path()) {
    return fail(error, code, "cannot delete a filesystem root", "root_protected");
  }
  const auto data_dir = canonicalish(data_dir_);
  if (victim == data_dir || within_root(victim, data_dir)) {
    return fail(error, code, "cannot delete uvscope's data directory or its parent",
                "root_protected");
  }
  std::error_code ec;
  const std::uint64_t size = std::filesystem::is_regular_file(victim, ec)
                                 ? std::filesystem::file_size(victim, ec)
                                 : 0;
  if (permanent) {
    const auto removed = std::filesystem::remove_all(victim, ec);
    if (ec) return fail(error, code, "could not delete: " + ec.message(), "io_error");
    *out = {{"path", path_text(victim)}, {"removed", removed}, {"permanent", true}};
    return true;
  }

  const std::string id = random_hex(10);
  const auto directory = trash_item(user, id);
  const auto item = directory / "item";
  std::filesystem::create_directories(directory, ec);
  if (ec) {
    return fail(error, code, "could not create the trash entry", "io_error");
  }
  bool moved = false;
  std::filesystem::rename(victim, item, ec);
  if (!ec) {
    moved = true;
  } else if (ec == std::errc::cross_device_link) {
    std::error_code copy_error;
    std::filesystem::copy(victim, item,
                          std::filesystem::copy_options::recursive |
                              std::filesystem::copy_options::copy_symlinks |
                              std::filesystem::copy_options::overwrite_existing,
                          copy_error);
    if (!copy_error) {
      std::error_code remove_error;
      std::filesystem::remove_all(victim, remove_error);
      moved = !remove_error;
    }
  }
  if (!moved) {
    std::error_code cleanup_error;
    std::filesystem::remove_all(directory, cleanup_error);
    return fail(error, code, "could not move the item to trash: " + ec.message(),
                "io_error");
  }
  nlohmann::json meta = {{"originalPath", path_text(victim)},
                         {"name", path_text(victim.filename())},
                         {"size", size},
                         {"deletedAt", now_iso8601()}};
  if (!write_file(directory / "meta.json", meta.dump(2), error)) {
    std::error_code restore_error;
    std::filesystem::rename(item, victim, restore_error);
    std::error_code cleanup_error;
    std::filesystem::remove_all(directory, cleanup_error);
    return false;
  }
  *out = {{"trashId", id},
          {"originalPath", path_text(victim)},
          {"name", path_text(victim.filename())},
          {"permanent", false}};
  return true;
}

std::filesystem::path FilesManager::trash_root(const User& user) const {
  return data_dir_ / "trash" / std::to_string(user.id);
}

std::filesystem::path FilesManager::trash_item(const User& user, const std::string& id) const {
  return trash_root(user) / id;
}

bool FilesManager::valid_trash_id(const std::string& id) {
  if (id.empty() || id.size() > 64) return false;
  for (unsigned char c : id) {
    if (!std::isalnum(c) && c != '-' && c != '_') return false;
  }
  return true;
}

bool FilesManager::trash_list(const User& user, nlohmann::json* out, std::string* error) const {
  nlohmann::json entries = nlohmann::json::array();
  const auto root = trash_root(user);
  std::error_code ec;
  if (!std::filesystem::is_directory(root, ec)) {
    *out = {{"entries", entries}};
    return true;
  }
  std::filesystem::directory_iterator iterator(
      root, std::filesystem::directory_options::skip_permission_denied, ec);
  if (ec) {
    if (error) *error = "could not read the trash directory";
    return false;
  }
  for (const auto& entry : iterator) {
    if (!entry.is_directory(ec)) continue;
    std::string read_error;
    std::string text;
    if (!read_file(entry.path() / "meta.json", &text, &read_error)) continue;
    const auto meta = nlohmann::json::parse(text, nullptr, false);
    if (!meta.is_object()) continue;
    entries.push_back({{"id", path_text(entry.path().filename())},
                       {"originalPath", meta.value("originalPath", "")},
                       {"name", meta.value("name", "")},
                       {"size", meta.value("size", 0)},
                       {"deletedAt", meta.value("deletedAt", "")}});
  }
  std::sort(entries.begin(), entries.end(),
            [](const nlohmann::json& left, const nlohmann::json& right) {
              return left.value("deletedAt", "") > right.value("deletedAt", "");
            });
  *out = {{"entries", entries}};
  return true;
}

bool FilesManager::trash_restore(const User& user, const std::string& id,
                                 nlohmann::json* out, std::string* error,
                                 std::string* code) const {
  if (!valid_trash_id(id)) {
    return fail(error, code, "invalid trash id", "bad_request");
  }
  const auto directory = trash_item(user, id);
  std::error_code ec;
  if (!std::filesystem::is_directory(directory, ec)) {
    return fail(error, code, "trash entry not found", "not_found");
  }
  std::string text;
  if (!read_file(directory / "meta.json", &text, error)) return false;
  const auto meta = nlohmann::json::parse(text, nullptr, false);
  if (!meta.is_object() || !meta.contains("originalPath") ||
      !meta["originalPath"].is_string()) {
    return fail(error, code, "trash metadata is invalid", "io_error");
  }
  std::filesystem::path target;
  if (!resolve(user, meta["originalPath"].get<std::string>(), false, &target, error, code)) {
    return false;
  }
  const auto parent = target.parent_path();
  if (parent.empty() || !std::filesystem::is_directory(parent, ec)) {
    return fail(error, code, "original parent directory no longer exists", "parent_missing");
  }
  if (std::filesystem::exists(target, ec)) {
    return fail(error, code, "an item already exists at the original path", "exists");
  }
  const auto item = directory / "item";
  if (!std::filesystem::exists(item, ec)) {
    return fail(error, code, "trash payload is missing", "not_found");
  }
  std::filesystem::rename(item, target, ec);
  if (ec) {
    if (ec == std::errc::cross_device_link) {
      std::error_code copy_error;
      std::filesystem::copy(item, target,
                            std::filesystem::copy_options::recursive |
                                std::filesystem::copy_options::copy_symlinks |
                                std::filesystem::copy_options::overwrite_existing,
                            copy_error);
      if (copy_error) {
        return fail(error, code, "could not restore: " + copy_error.message(), "io_error");
      }
      std::filesystem::remove_all(item, ec);
    } else {
      return fail(error, code, "could not restore: " + ec.message(), "io_error");
    }
  }
  std::error_code cleanup_error;
  std::filesystem::remove(directory / "meta.json", cleanup_error);
  std::filesystem::remove(directory, cleanup_error);
  *out = {{"path", path_text(target)}, {"name", path_text(target.filename())}};
  return true;
}

bool FilesManager::trash_purge(const User& user, const std::string& id,
                               nlohmann::json* out, std::string* error,
                               std::string* code) const {
  if (!valid_trash_id(id)) {
    return fail(error, code, "invalid trash id", "bad_request");
  }
  const auto directory = trash_item(user, id);
  std::error_code ec;
  if (!std::filesystem::is_directory(directory, ec)) {
    return fail(error, code, "trash entry not found", "not_found");
  }
  std::filesystem::remove_all(directory, ec);
  if (ec) return fail(error, code, "could not purge: " + ec.message(), "io_error");
  *out = {{"id", id}, {"purged", true}};
  return true;
}

bool FilesManager::upload_init(const User& user, const std::string& path, std::int64_t size,
                               std::string* id, std::string* error, std::string* code) {
  if (size < 0) return fail(error, code, "size must be non-negative", "bad_request");
  std::filesystem::path target;
  if (!resolve(user, path, false, &target, error, code)) return false;
  const auto parent = target.parent_path();
  std::error_code ec;
  if (parent.empty() || !std::filesystem::is_directory(parent, ec)) {
    return fail(error, code, "parent directory does not exist", "parent_missing");
  }
  if (std::filesystem::is_directory(target, ec)) {
    return fail(error, code, "target is a directory", "not_a_file");
  }
  const auto upload_dir = data_dir_ / "uploads";
  std::filesystem::create_directories(upload_dir, ec);
  if (ec) {
    return fail(error, code, "could not create the upload directory", "io_error");
  }
  const std::string upload_id = random_hex(12);
  const auto temp = upload_dir / (upload_id + ".part");
  {
    std::ofstream empty(temp, std::ios::binary | std::ios::trunc);
    if (!empty) return fail(error, code, "could not create the upload file", "io_error");
  }
  std::lock_guard<std::mutex> lock(upload_mutex_);
  const auto cutoff = std::chrono::steady_clock::now() - kUploadTtl;
  for (auto it = uploads_.begin(); it != uploads_.end();) {
    if (it->second.started < cutoff) {
      std::error_code remove_error;
      std::filesystem::remove(it->second.temp, remove_error);
      it = uploads_.erase(it);
    } else {
      ++it;
    }
  }
  UploadState state;
  state.user_id = user.id;
  state.target = target;
  state.temp = temp;
  state.expected_size = size;
  state.started = std::chrono::steady_clock::now();
  uploads_[upload_id] = state;
  *id = upload_id;
  return true;
}

bool FilesManager::upload_chunk(const User& user, const std::string& id,
                                std::uint64_t offset, const std::string& data, bool final,
                                nlohmann::json* out, std::string* error,
                                std::string* code) {
  if (!valid_trash_id(id)) {
    return fail(error, code, "invalid upload id", "bad_request");
  }
  if (data.size() > kMaxChunkBytes) {
    return fail(error, code, "upload chunk is too large", "too_large");
  }
  std::lock_guard<std::mutex> lock(upload_mutex_);
  const auto found = uploads_.find(id);
  if (found == uploads_.end()) {
    return fail(error, code, "upload session not found", "upload_not_found");
  }
  auto& state = found->second;
  if (state.user_id != user.id) {
    return fail(error, code, "upload session belongs to another user", "forbidden");
  }
  if (offset != state.received) {
    return fail(error, code, "upload offset does not match", "upload_offset");
  }
  std::fstream output(state.temp, std::ios::binary | std::ios::in | std::ios::out);
  if (!output) return fail(error, code, "could not open the upload file", "io_error");
  output.seekp(static_cast<std::streamoff>(offset));
  output.write(data.data(), static_cast<std::streamsize>(data.size()));
  output.flush();
  if (!output) return fail(error, code, "could not write the upload chunk", "io_error");
  state.received += data.size();

  if (!final) {
    *out = {{"received", state.received}};
    return true;
  }
  output.close();
  if (state.expected_size >= 0 &&
      state.received != static_cast<std::uint64_t>(state.expected_size)) {
    std::error_code remove_error;
    std::filesystem::remove(state.temp, remove_error);
    uploads_.erase(found);
    return fail(error, code, "upload size does not match the announced size",
                "upload_incomplete");
  }
  std::string check_error;
  std::string check_code;
  if (!allowed(user, state.target, &check_error, &check_code)) {
    std::error_code remove_error;
    std::filesystem::remove(state.temp, remove_error);
    uploads_.erase(found);
    return fail(error, code, check_error, check_code);
  }
  std::error_code rename_error;
  if (!rename_replace(state.temp, state.target, &rename_error)) {
    return fail(error, code, "could not finalize the upload: " + rename_error.message(),
                "io_error");
  }
  const auto size = state.received;
  const auto target = state.target;
  uploads_.erase(found);
  std::error_code time_error;
  const auto modified = std::filesystem::last_write_time(target, time_error);
  *out = {{"path", path_text(target)},
          {"name", path_text(target.filename())},
          {"size", size},
          {"modifiedAt", time_error ? std::string() : iso_from_file_time(modified)}};
  return true;
}

bool FilesManager::resolve_download(const User& user, const std::string& path,
                                    std::filesystem::path* out, std::uint64_t* size,
                                    std::string* error, std::string* code) const {
  std::filesystem::path file;
  if (!resolve(user, path, true, &file, error, code)) return false;
  std::error_code ec;
  if (!std::filesystem::is_regular_file(file, ec)) {
    return fail(error, code, "path is not a regular file", "not_a_file");
  }
  *size = std::filesystem::file_size(file, ec);
  if (ec) return fail(error, code, "could not stat the file", "io_error");
  *out = file;
  return true;
}

std::string FilesManager::content_disposition(const std::string& filename) {
  std::string safe;
  for (char c : filename) {
    safe += (c == '\r' || c == '\n' || c == '"') ? '_' : c;
  }
  std::string encoded;
  for (unsigned char c : filename) {
    if (std::isalnum(c) || c == '-' || c == '.' || c == '_' || c == '~') {
      encoded += static_cast<char>(c);
    } else {
      char buffer[4] = {0};
      std::snprintf(buffer, sizeof(buffer), "%%%02X", c);
      encoded += buffer;
    }
  }
  return "attachment; filename=\"" + safe + "\"; filename*=UTF-8''" + encoded;
}

}  // namespace uvscope
