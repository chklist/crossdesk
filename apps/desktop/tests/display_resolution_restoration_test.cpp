#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>

#include "common/private_file.h"
#include "runtime/display_resolution_restoration.h"

int main() {
  using namespace crossdesk;
  namespace fs = std::filesystem;
  using Restore = DisplayResolutionRestoration::Restore;
  const auto expect = [](bool value, const char* message) {
    if (!value) {
      std::cerr << message << '\n';
      std::exit(1);
    }
  };
  const auto directory = fs::temp_directory_path() /
      ("crossdesk-modes-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  expect(fs::create_directory(directory), "cannot create a temporary test directory");
  const auto path = directory / "display_mode_recovery.json";
  const std::string key = "output|monitor";
  const DisplayModeRecord first{{1920, 1080, 60}, {1280, 720, 60}, {1920, 1080, 500, 281}};
  const DisplayModeRecord second{first.applied, {1024, 768, 60}, {1280, 720, 333, 187}};
  const auto unavailable = [](const auto&, const auto&) { return false; };

  // Simulate a crash between saving the second change and switching modes.
  {
    DisplayResolutionRestoration session;
    session.Load(path, unavailable);
    const auto capture = []() -> Restore { return [] { return true; }; };
    expect(session.Apply(key, capture, [&] { return session.Prepare(key, first); }),
           "the first mode must be recorded before switching");
    expect(session.Prepare(key, second), "cannot record an in-flight mode switch");
  }
  bool connected = false;
  DisplayResolutionRestoration restart;
  restart.Load(path, [&](const std::string& id, const DisplayModeRecord& record) {
    expect(id == key && record.original == first.original && record.screen == first.screen,
           "a repeated switch must preserve the initial mode and root geometry");
    expect(record.Matches(first.applied) && record.Matches(second.applied) &&
           !record.Matches({1600, 900, 60}),
           "only the two possible in-flight modes are eligible for recovery");
    return connected;
  });
  expect(!restart.RestoreAll() && fs::exists(path), "retain unavailable displays for retry");
  bool captured = false;
  expect(!restart.Apply(key, [&]() -> Restore { captured = true; return {}; },
                        [] { return true; }) && !captured,
         "a reconnect must not overwrite an unresolved baseline");
  connected = true;
  expect(restart.RestoreAll() && !fs::exists(path), "successful recovery must clear the journal");

  int captures = 0, attempts = 0;
  {
    DisplayResolutionRestoration session;
    session.Load(path, unavailable);
    const auto capture = [&]() -> Restore {
      ++captures;
      return [&] { return ++attempts > 1; };
    };
    expect(session.Apply(key, capture, [&] { return session.Prepare(key, first); }) &&
           session.Apply(key, capture, [&] { return session.Prepare(key, second); }) &&
           captures == 1, "a live session must capture the original mode only once");
    DisplayResolutionRestoration snapshot;
    snapshot.Load(path, [&](const std::string&, const DisplayModeRecord& record) {
      expect(!record.Matches(first.applied) && record.Matches(second.applied),
             "a completed switch must retire the previous mode");
      return false;
    });
    expect(!snapshot.RestoreAll(), "a live change must be on disk");
    expect(!session.RestoreAll() && fs::exists(path) &&
           session.RestoreAll() && !fs::exists(path),
           "only a successful live restore may clear the journal");
  }
  for (const std::string damaged : {"{", R"({"version":2,"displays":{}})",
      R"({"version":1,"displays":{"id":{"original":[-1],"applied":[2],"screen":[1,1,1,1]}}})"}) {
    private_file::Write(path, damaged);
    DisplayResolutionRestoration session;
    session.Load(path, unavailable);
    expect(!session.Prepare(key, first) && session.RestoreAll() && private_file::Read(path) == damaged,
           "unknown or corrupt recovery data must remain untouched");
  }
  fs::remove(path);
  fs::remove(directory);
}
