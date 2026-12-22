#include "features/settings/settings_manager.h"

#include <openssl/rand.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>
#include <system_error>
#include <thread>

#if defined(_WIN32)
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif
#if (defined(__linux__) || defined(__APPLE__)) && !defined(__OHOS__)
#include <sys/stat.h>
#endif

#include "common/credential_cache.h"
#include "features/gallery/gallery_workspace.h"
#include "localization.h"
#include "network/lan/lan_identity.h"
#include "rd_log.h"
#include "runtime/gui_runtime.h"

namespace crossdesk {
namespace {

constexpr const char* kHistoryCipherFile = "history_cipher.key";
constexpr size_t kHistoryCipherSize = 32;

#if (defined(__linux__) || defined(__APPLE__)) && !defined(__OHOS__)
bool RestrictCachePermissions(const std::filesystem::path& path,
                              bool directory = false) {
  const int flags = O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK |
                    (directory ? O_DIRECTORY : 0);
  const int fd = open(path.c_str(), flags);
  if (fd < 0 && errno == ENOENT) return true;
  int error = fd < 0 ? errno : 0;
  if (fd >= 0) {
    struct stat info {};
    if (fstat(fd, &info) != 0) {
      error = errno;
    } else if (info.st_uid != geteuid() ||
               (directory ? !S_ISDIR(info.st_mode) : !S_ISREG(info.st_mode))) {
      error = EPERM;
    } else {
      const mode_t mode = directory ? 0700 : 0600;
      if ((info.st_mode & 07777) != mode && fchmod(fd, mode) != 0)
        error = errno;
    }
    close(fd);
  }
  if (error) {
    LOG_WARN("Cannot restrict cache permissions: {}",
             std::error_code(error, std::generic_category()).message());
  }
  return error == 0;
}

[[noreturn]] void CacheReadError(const std::filesystem::path& path, int error) {
  const std::system_error failure(
      error, std::generic_category(),
      "Cannot read credential cache; existing data was kept: " + path.string());
  LOG_ERROR("{}", failure.what());
  throw failure;
}

bool ReadExactFile(const std::filesystem::path& path, void* data, size_t size) {
  const int fd =
      open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0) {
    if (errno == ENOENT) return false;
    CacheReadError(path, errno);
  }
  struct stat info {};
  if (fstat(fd, &info) != 0) {
    const int error = errno;
    close(fd);
    CacheReadError(path, error);
  }
  if (!S_ISREG(info.st_mode)) {
    close(fd);
    CacheReadError(path, EINVAL);
  }
  if (info.st_size != static_cast<off_t>(size)) {
    close(fd);
    return false;
  }
  size_t received = 0;
  while (received < size) {
    const auto count =
        read(fd, static_cast<char*>(data) + received, size - received);
    if (count < 0) {
      if (errno == EINTR) continue;
      const int error = errno;
      close(fd);
      CacheReadError(path, error);
    }
    if (count == 0) break;
    received += static_cast<size_t>(count);
  }
  close(fd);
  return received == size;
}
#else
bool ReadExactFile(const std::filesystem::path& path, void* data, size_t size) {
  std::ifstream input(path, std::ios::binary);
  if (!input) return false;
  input.read(reinterpret_cast<char*>(data), static_cast<std::streamsize>(size));
  return input.gcount() == static_cast<std::streamsize>(size) &&
         input.peek() == std::char_traits<char>::eof() && !input.bad();
}
#endif

template <size_t Size>
void CopyString(char (&destination)[Size], const char* source) {
  static_assert(Size > 0);
  std::memset(destination, 0, Size);
  if (source) {
    std::strncpy(destination, source, Size - 1);
  }
}

std::filesystem::path TemporaryPathFor(const std::filesystem::path& target) {
  const auto timestamp =
      std::chrono::steady_clock::now().time_since_epoch().count();
  const auto thread_id =
      std::hash<std::thread::id>{}(std::this_thread::get_id());
  std::filesystem::path temporary = target;
  temporary += ".tmp-" + std::to_string(timestamp) + "-" +
               std::to_string(thread_id);
  return temporary;
}

bool FlushFileToDisk(FILE* file) {
  if (!file || std::fflush(file) != 0) {
    return false;
  }
#if defined(_WIN32)
  return _commit(_fileno(file)) == 0;
#else
  return fsync(fileno(file)) == 0;
#endif
}

bool ReplaceFileAtomically(const std::filesystem::path& temporary,
                           const std::filesystem::path& target) {
#if defined(_WIN32)
  return MoveFileExW(temporary.c_str(), target.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
  if (::rename(temporary.c_str(), target.c_str()) != 0) {
    return false;
  }

  const std::filesystem::path parent = target.parent_path().empty()
                                           ? std::filesystem::path(".")
                                           : target.parent_path();
  int directory_flags = O_RDONLY;
#if defined(O_DIRECTORY)
  directory_flags |= O_DIRECTORY;
#endif
  const int directory = open(parent.c_str(), directory_flags);
  if (directory >= 0) {
    const bool synced = fsync(directory) == 0;
    close(directory);
    return synced;
  }
  return false;
#endif
}

bool WriteFileAtomically(const std::filesystem::path& target, const void* data,
                         size_t size) {
  std::error_code ec;
  const std::filesystem::path parent = target.parent_path();
  if (!parent.empty()) {
    std::filesystem::create_directories(parent, ec);
    if (ec) {
      return false;
    }
#if (defined(__linux__) || defined(__APPLE__)) && !defined(__OHOS__)
    if (!RestrictCachePermissions(parent, true)) return false;
#endif
  }

#if (defined(__linux__) || defined(__APPLE__)) && !defined(__OHOS__)
  struct stat previous {};
  if (lstat(target.c_str(), &previous) == 0) {
    if (!S_ISREG(previous.st_mode) || previous.st_uid != geteuid()) return false;
  } else if (errno != ENOENT) {
    return false;
  }
#endif

  const std::filesystem::path temporary = TemporaryPathFor(target);
#if defined(_WIN32)
  FILE* file = _wfopen(temporary.c_str(), L"wb");
#elif (defined(__linux__) || defined(__APPLE__)) && !defined(__OHOS__)
  const int fd = open(temporary.c_str(),
                      O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (fd < 0) return false;
  if (fchmod(fd, 0600) != 0) {
    close(fd);
    std::filesystem::remove(temporary, ec);
    return false;
  }
  FILE* file = fdopen(fd, "wb");
  if (!file) {
    close(fd);
    std::filesystem::remove(temporary, ec);
    return false;
  }
#else
  FILE* file = std::fopen(temporary.c_str(), "wb");
#endif
  if (!file) {
    return false;
  }

  const bool written = std::fwrite(data, 1, size, file) == size;
  const bool flushed = written && FlushFileToDisk(file);
  const bool closed = std::fclose(file) == 0;
  if (!written || !flushed || !closed ||
      !ReplaceFileAtomically(temporary, target)) {
    std::filesystem::remove(temporary, ec);
    return false;
  }
  return true;
}

bool NonZeroKey(const unsigned char* data, size_t size) {
  for (size_t i = 0; i < size; ++i) {
    if (data[i] != 0) return true;
  }
  return false;
}

}  // namespace

SettingsManager::SettingsManager(GuiRuntime& owner) : owner_(owner) {}

bool SettingsManager::LoadHistoryCipherLocked() {
  const std::filesystem::path root(owner_.cache_path_);
  std::array<unsigned char, kHistoryCipherSize> raw{};
  const auto cipher_path = root / kHistoryCipherFile;
  if (ReadExactFile(cipher_path, raw.data(), raw.size())) {
    if (!NonZeroKey(raw.data(), sizeof(owner_.aes128_key_))) return false;
    std::memcpy(owner_.aes128_key_, raw.data(), 16);
    std::memcpy(owner_.aes128_iv_, raw.data() + 16, 16);
    return true;
  }

  // A short or inaccessible key must never be replaced by a new one.
  if (std::filesystem::exists(cipher_path)) return false;

  // Migrate AES key/IV from legacy secure_cache*.enc if present so previously
  // remembered LAN passwords and thumbnails remain decryptable.
  credential_cache::CacheV3 v3{};
  if (ReadExactFile(root / "secure_cache_v3.enc", &v3, sizeof(v3)) &&
      credential_cache::Valid(v3) &&
      NonZeroKey(v3.base.key, sizeof(v3.base.key))) {
    std::memcpy(owner_.aes128_key_, v3.base.key, sizeof(owner_.aes128_key_));
    std::memcpy(owner_.aes128_iv_, v3.base.iv, sizeof(owner_.aes128_iv_));
    return SaveHistoryCipherLocked();
  }
  credential_cache::CacheV2 v2{};
  if (ReadExactFile(root / "secure_cache_v2.enc", &v2, sizeof(v2)) &&
      NonZeroKey(v2.key, sizeof(v2.key))) {
    std::memcpy(owner_.aes128_key_, v2.key, sizeof(owner_.aes128_key_));
    std::memcpy(owner_.aes128_iv_, v2.iv, sizeof(owner_.aes128_iv_));
    return SaveHistoryCipherLocked();
  }
  credential_cache::CacheV1 v1{};
  if (ReadExactFile(root / "secure_cache.enc", &v1, sizeof(v1)) &&
      NonZeroKey(v1.key, sizeof(v1.key))) {
    std::memcpy(owner_.aes128_key_, v1.key, sizeof(owner_.aes128_key_));
    std::memcpy(owner_.aes128_iv_, v1.iv, sizeof(owner_.aes128_iv_));
    return SaveHistoryCipherLocked();
  }

  // Keep damaged legacy caches recoverable instead of masking them with a
  // new cipher. Valid legacy versions have already been tried above.
  for (const auto* name : {"secure_cache_v3.enc", "secure_cache_v2.enc", "secure_cache.enc"}) {
    if (std::filesystem::exists(root / name)) return false;
  }

  if (RAND_bytes(owner_.aes128_key_, sizeof(owner_.aes128_key_)) != 1 ||
      RAND_bytes(owner_.aes128_iv_, sizeof(owner_.aes128_iv_)) != 1) {
    LOG_ERROR("Failed to generate local history cipher key");
    return false;
  }
  return SaveHistoryCipherLocked();
}

bool SettingsManager::SaveHistoryCipherLocked() const {
  std::array<unsigned char, kHistoryCipherSize> raw{};
  std::memcpy(raw.data(), owner_.aes128_key_, 16);
  std::memcpy(raw.data() + 16, owner_.aes128_iv_, 16);
  return WriteFileAtomically(
      std::filesystem::path(owner_.cache_path_) / kHistoryCipherFile,
      raw.data(), raw.size());
}

int SettingsManager::Save() {
  std::lock_guard<std::mutex> lock(cache_mutex_);
  return SaveHistoryCipherLocked() && owner_.PublishSharedIdentity() ? 0 : -1;
}

int SettingsManager::Load() {
  std::lock_guard<std::mutex> lock(cache_mutex_);

#if (defined(__linux__) || defined(__APPLE__)) && !defined(__OHOS__)
  if (!RestrictCachePermissions(owner_.cache_path_, true) ||
      !RestrictCachePermissions(std::filesystem::path(owner_.cache_path_) / kHistoryCipherFile))
    return -1;
#endif

  if (!LoadHistoryCipherLocked()) {
    LOG_ERROR("Cannot load or persist the history cipher in '{}'", owner_.cache_path_);
    return -1;
  }

  owner_.language_button_value_ =
      static_cast<int>(owner_.config_center_->GetLanguage());
  owner_.video_encode_format_button_value_ =
      static_cast<int>(owner_.config_center_->GetVideoEncodeFormat());
  owner_.enable_autostart_ = owner_.config_center_->IsEnableAutostart();
  owner_.enable_daemon_ = owner_.config_center_->IsEnableDaemon();
#if _WIN32 && CROSSDESK_PORTABLE
  owner_.portable_service_prompt_suppressed_ =
      owner_.config_center_->IsPortableServicePromptSuppressed();
  owner_.portable_service_do_not_remind_ =
      owner_.portable_service_prompt_suppressed_;
#endif

  const std::string saved_path =
      owner_.config_center_->GetFileTransferSavePath();
  CopyString(owner_.file_transfer_save_path_buf_, saved_path.c_str());
  owner_.file_transfer_save_path_last_ = saved_path;

  owner_.language_button_value_last_ = owner_.language_button_value_;
  owner_.video_encode_format_button_value_last_ =
      owner_.video_encode_format_button_value_;
  owner_.enable_autostart_last_ = owner_.enable_autostart_;

  LOG_INFO("Loaded desktop settings");
  return 0;
}

bool SettingsManager::ImportServerHistory(const std::filesystem::path& source_dir) {
  if (!std::filesystem::exists(source_dir)) return true;
  if (!std::filesystem::is_directory(source_dir)) return false;
  const std::filesystem::path root(owner_.cache_path_);
  if (std::filesystem::exists(source_dir / "thumbnails")) {
    Thumbnail source((source_dir / "thumbnails").string(), owner_.aes128_key_,
                     owner_.aes128_iv_);
    Thumbnail destination((root / "thumbnails").string(), owner_.aes128_key_,
                          owner_.aes128_iv_);
    std::vector<std::pair<std::string, Thumbnail::RecentConnection>> records;
    if (!source.Available() || !destination.Available() ||
        source.LoadThumbnail(records) != 0) return false;
    for (const auto& [_, record] : records) {
      const auto src_json =
          source_dir / "thumbnails" / (record.remote_id + ".json");
      if (!std::filesystem::is_regular_file(src_json) ||
          !destination.ImportRecord(record, std::filesystem::last_write_time(src_json)))
        return false;
      const auto src_png = source_dir / "thumbnails" / (record.remote_id + ".png");
      const auto dst_png = root / "thumbnails" / (record.remote_id + ".png");
      if (std::filesystem::exists(src_png) && !std::filesystem::exists(dst_png)) {
        if (!std::filesystem::copy_file(src_png, dst_png)) return false;
      }
    }
  }

  Aliases source_aliases, aliases;
  if (ReadAliases(source_dir / "recent_connection_aliases.json", source_aliases) != 0)
    return false;
  if (!source_aliases.empty()) {
    const auto target = root / "recent_connection_aliases.json";
    if (ReadAliases(target, aliases) != 0) return false;
    aliases.merge(source_aliases);
    if (WriteAliases(target, aliases) != 0) return false;
  }

  const auto src_wall = source_dir / "deskhub.json";
  const auto dst_wall = root / "deskhub.json";
  if (std::filesystem::exists(src_wall)) {
    gallery::Workspace source_ws, dest_ws;
    if (source_ws.Load(src_wall) && dest_ws.Load(dst_wall)) {
      dest_ws.lan_endpoints.merge(source_ws.lan_endpoints);
      for (const auto& id : source_ws.Ids()) {
        std::vector<std::string> groups;
        for (const auto& m : source_ws.members) {
          if (m.id == id && !m.group.empty()) groups.push_back(m.group);
        }
        if (groups.empty()) dest_ws.Add(id);
        else {
          for (const auto& g : groups) dest_ws.Add(id, g);
        }
      }
      if (!dest_ws.Save(dst_wall)) return false;
    } else {
      return false;
    }
  }
  return true;
}

bool SettingsManager::UpgradeHistory() try {
  const std::filesystem::path root(owner_.cache_path_);
  const auto servers_dir = root / "recent_servers";
  if (!std::filesystem::exists(servers_dir)) return true;
  if (!std::filesystem::is_directory(servers_dir)) return false;
  const auto marker = root / "lan_history_migrated.json";
  if (std::filesystem::exists(marker)) {
    std::ifstream file(marker);
    if (!file) return false;
    const auto state = nlohmann::json::parse(file, nullptr, false);
    if (state.is_object() && state.contains("complete") && state["complete"] == true)
      return true;
  }

  const auto default_server_dir =
      servers_dir / Thumbnail::Digest("api.crossdesk.cn:9099");
  if (!ImportServerHistory(default_server_dir)) return false;
  for (const auto& entry : std::filesystem::directory_iterator(servers_dir)) {
    if (!entry.is_directory() || entry.path() == default_server_dir) continue;
    if (!ImportServerHistory(entry.path())) return false;
  }
  return gallery::WriteAtomically(marker, R"({"complete":true})");
} catch (const std::filesystem::filesystem_error& error) {
  LOG_WARN("Could not migrate legacy server history: {}", error.code().message());
  return false;
} catch (const std::exception&) {
  return false;
}

bool SettingsManager::InitializeHistory() {
  const auto directory = std::filesystem::path(owner_.cache_path_);
  history_directory_ = directory;
  history_store_ = std::make_shared<Thumbnail>(
      (directory / "thumbnails").string(), owner_.aes128_key_,
      owner_.aes128_iv_);
  history_store_->SetSavePreviews(owner_.config_center_->IsSaveRemotePreviews());
  owner_.thumbnail_ = history_store_;
  ReadAliases(directory / "recent_connection_aliases.json",
              recent_connection_aliases_);
  return true;
}

void SettingsManager::ApplyPreviewPreference() {
  const bool enabled = owner_.config_center_->IsSaveRemotePreviews();
  if (save_previews_ == enabled) return;
  if (history_store_ && history_store_->SetSavePreviews(enabled) == 0) {
    save_previews_ = enabled;
  } else {
    save_previews_.reset();
    LOG_ERROR("Failed to apply saved remote preview preference");
  }
}

int SettingsManager::ReadAliases(const std::filesystem::path& path,
                                 Aliases& result) {
  result.clear();
  std::ifstream alias_file(path);
  if (!alias_file.good()) {
    std::error_code error;
    const bool exists = std::filesystem::exists(path, error);
    return (exists || error) ? -1 : 0;
  }

  try {
    nlohmann::json alias_json;
    alias_file >> alias_json;

    const nlohmann::json* aliases = &alias_json;
    if (alias_json.contains("aliases") && alias_json["aliases"].is_object()) {
      aliases = &alias_json["aliases"];
    }
    if (!aliases->is_object()) {
      LOG_WARN("Invalid recent connection alias file");
      return -1;
    }

    for (auto it = aliases->begin(); it != aliases->end(); ++it) {
      if (it.value().is_string()) {
        const std::string remote_id = it.key();
        const std::string alias = it.value().get<std::string>();
        if (!remote_id.empty() && !alias.empty()) {
          result[remote_id] = alias;
        }
      }
    }
  } catch (const std::exception& e) {
    LOG_WARN("Load recent connection aliases failed: {}", e.what());
    return -1;
  }
  return 0;
}

int SettingsManager::SaveRecentConnectionAliases() const {
  return WriteAliases(history_directory_ / "recent_connection_aliases.json",
                      recent_connection_aliases_);
}

int SettingsManager::WriteAliases(const std::filesystem::path& path,
                                  const Aliases& aliases) {
  nlohmann::json alias_json;
  alias_json["aliases"] = nlohmann::json::object();
  for (const auto& [remote_id, alias] : aliases) {
    if (!remote_id.empty() && !alias.empty()) {
      alias_json["aliases"][remote_id] = alias;
    }
  }

  return gallery::WriteAtomically(path, alias_json.dump(2)) ? 0 : -1;
}

std::string SettingsManager::RecentConnectionDisplayName(
    const Thumbnail::RecentConnection& connection) const {
  const auto alias_it = recent_connection_aliases_.find(connection.remote_id);
  if (alias_it != recent_connection_aliases_.end() &&
      !alias_it->second.empty()) {
    return alias_it->second;
  }
  if (!connection.remote_host_name.empty() &&
      connection.remote_host_name != "unknown") {
    return connection.remote_host_name;
  }
  if (!connection.controller_id.empty()) return connection.controller_id;
  if (!connection.lan.address.empty())
    return lan::FormatEndpoint(connection.lan.address, connection.lan.port);
  return connection.remote_id;
}

void SettingsManager::SetRecentConnectionAlias(const std::string& remote_id,
                                               const std::string& alias) {
  if (!remote_id.empty()) {
    recent_connection_aliases_[remote_id] = alias;
  }
}

void SettingsManager::EraseRecentConnectionAlias(const std::string& remote_id) {
  recent_connection_aliases_.erase(remote_id);
}

}  // namespace crossdesk
