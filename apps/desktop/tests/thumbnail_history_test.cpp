#include "thumbnail.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using crossdesk::HostPlatform;
using crossdesk::Thumbnail;

namespace {

struct TemporaryDirectory {
  fs::path path;
  ~TemporaryDirectory() {
    std::error_code error;
    fs::remove_all(path, error);
  }
};

std::string Read(const fs::path& path) {
  std::ifstream input(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(input), {}};
}

#define CHECK(condition)                                              \
  do {                                                                \
    if (!(condition)) {                                               \
      std::cerr << "Line " << __LINE__ << ": " #condition << "\n";    \
      return 1;                                                       \
    }                                                                 \
  } while (false)

}  // namespace

int main() {
  const auto path = fs::temp_directory_path() /
      ("crossdesk-history-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  CHECK(fs::create_directory(path));
  const TemporaryDirectory cleanup{path};
  const auto target = path / "thumbnails";
  const auto source = path / "legacy";
  unsigned char key[16]{1}, iv[16]{2};
  const Thumbnail::LanTarget lan{"192.168.1.60", 52888, {}};
  const auto id = Thumbnail::LanRecordId(lan.address, lan.port);
  const auto filename = id + ".json";
  std::vector<std::pair<std::string, Thumbnail::RecentConnection>> records;
  Thumbnail original(source.string(), key, iv);
  CHECK(original.Available());
  CHECK(original.SaveToThumbnail(nullptr, 0, 0, id, "old", "Abcd12",
                                 HostPlatform::MacOS, &lan) == 0);
  CHECK(original.LoadThumbnail(records) == 0 && records.size() == 1);
  const auto record = records.front().second;
  const auto old_contents = Read(source / filename);
  const auto modified = fs::last_write_time(source / filename);
  CHECK(!old_contents.empty() && record.password == "Abcd12");

  // A file in place of a directory fails even for a privileged test runner.
  std::ofstream(target) << "keep";
  Thumbnail blocked(target.string(), key, iv);
  CHECK(!blocked.Available() && !Thumbnail(target.string()).Available());
  CHECK(blocked.LoadThumbnail(records) != 0 && records.empty());
  CHECK(!blocked.ImportRecord(record, modified));
  CHECK(blocked.SetSavePreviews(false) != 0);
  CHECK(blocked.SaveToThumbnail(nullptr, 0, 0, id, "new", "", HostPlatform::Unknown, &lan) != 0);
  CHECK(blocked.DeleteThumbnail(id) != 0 && blocked.DeleteAllFilesInDirectory() != 0);
  CHECK(Read(target) == "keep" && Read(source / filename) == old_contents);

  fs::remove(target);
  Thumbnail destination(target.string(), key, iv);
  CHECK(destination.Available());
  // Failure while opening the temporary file leaves a retry possible.
  const auto temporary = target / (filename + ".tmp");
  fs::create_directory(temporary);
  CHECK(!destination.ImportRecord(record, modified));
  CHECK(!fs::exists(target / filename) && Read(source / filename) == old_contents);
  fs::remove(temporary);
  CHECK(destination.ImportRecord(record, modified));
  CHECK(fs::last_write_time(target / filename) == modified);
  auto duplicate = record;
  duplicate.remote_host_name = "conflicting name";
  CHECK(destination.ImportRecord(duplicate, modified + std::chrono::hours(1)));
  CHECK(destination.LoadThumbnail(records) == 0 && records.size() == 1);
  CHECK(records.front().second.remote_host_name == "old" && records.front().second.password == "Abcd12");
  const auto preview = target / (id + ".png");
  std::ofstream(preview) << "preview";
  CHECK(destination.SetSavePreviews(false) == 0 && !fs::exists(preview));
  CHECK(Read(target / filename) == old_contents);

  // Restoring access must not enable deletes by an initially unavailable store.
  CHECK(blocked.DeleteThumbnail(id) != 0 && blocked.DeleteAllFilesInDirectory() != 0);
  CHECK(Read(target / filename) == old_contents);

  // The directory may become inaccessible after a successful startup.
  fs::rename(target, path / "saved");
  std::ofstream(target) << "blocked";
  CHECK(destination.LoadThumbnail(records) != 0 && records.empty());
  CHECK(!destination.ImportRecord(record, modified));
  CHECK(destination.SetSavePreviews(false) != 0);
  CHECK(destination.DeleteAllFilesInDirectory() != 0);
  CHECK(Read(path / "saved" / filename) == old_contents);
  fs::remove(target);
  fs::rename(path / "saved", target);

  // Never replace unreadable metadata or silently declare migration complete.
  std::ofstream(target / filename) << "corrupt";
  CHECK(!destination.ImportRecord(record, modified));
  CHECK(destination.LoadThumbnail(records) != 0);
  CHECK(destination.SaveToThumbnail(nullptr, 0, 0, id, "new", "", HostPlatform::Unknown, &lan) != 0);
  CHECK(Read(target / filename) == "corrupt" && Read(source / filename) == old_contents);

  // Earlier direct-connection caches hashed the device ID, not its address.
  const std::string device(32, 'a');
  const auto legacy_id = "lan-" + Thumbnail::Digest("lan_direct/" + device);
  std::ofstream(source / (legacy_id + ".json"))
      << R"({"kind":"lan_direct","remote_id":")" << legacy_id
      << R"(","lan":{"address":"192.168.1.60","port":52888,"device_id":")" << device << R"("}})";
  CHECK(original.LoadThumbnail(records) == 0 && records.size() == 2);
  for (const auto& [name, item] : records)
    if (item.remote_id == legacy_id) CHECK(destination.ImportRecord(item, modified));
  CHECK(destination.LoadThumbnail(records) != 0 && records.size() == 1);
  CHECK(records.front().second.remote_id == legacy_id);
  return 0;
}
