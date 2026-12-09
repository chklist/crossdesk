#ifndef CROSSDESK_GUI_SETTINGS_MANAGER_H_
#define CROSSDESK_GUI_SETTINGS_MANAGER_H_

#include <cstdint>
#include <mutex>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>

#include "thumbnail.h"

namespace crossdesk {

class GuiRuntime;

// Owns persistent GUI settings, local history encryption key, and
// recent-connection aliases.
class SettingsManager {
public:
  explicit SettingsManager(GuiRuntime &owner);

  int Save();
  int Load();

  bool UpgradeHistory();
  bool InitializeHistory();
  void ApplyPreviewPreference();
  const std::filesystem::path& HistoryDirectory() const { return history_directory_; }
  int SaveRecentConnectionAliases() const;
  std::string RecentConnectionDisplayName(
      const Thumbnail::RecentConnection &connection) const;
  void SetRecentConnectionAlias(const std::string &remote_id,
                                const std::string &alias);
  void EraseRecentConnectionAlias(const std::string &remote_id);

private:
  using Aliases = std::unordered_map<std::string, std::string>;
  static int WriteAliases(const std::filesystem::path& path, const Aliases& aliases);
  static int ReadAliases(const std::filesystem::path& path, Aliases& aliases);
  bool LoadHistoryCipherLocked();
  bool SaveHistoryCipherLocked() const;
  bool ImportServerHistory(const std::filesystem::path& source_dir);

  GuiRuntime &owner_;
  mutable std::mutex cache_mutex_;
  std::filesystem::path history_directory_;
  std::shared_ptr<Thumbnail> history_store_;
  std::optional<bool> save_previews_;
  Aliases recent_connection_aliases_;
};

} // namespace crossdesk

#endif // CROSSDESK_GUI_SETTINGS_MANAGER_H_
