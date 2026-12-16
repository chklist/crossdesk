#include <cstdlib>
#include <iostream>

#include "platform/windows/screen_capturer/headless_recovery.h"
#ifdef _WIN32
#include "platform/windows/screen_capturer/display_presence.h"
#endif

int main() {
  using namespace crossdesk;
  const auto expect = [](bool value, const char* message) {
    if (!value) {
      std::cerr << message << '\n';
      std::exit(1);
    }
  };

  HeadlessRecovery headless;
  expect(!headless.ShouldProvision(100, true, false, false) &&
         !headless.ShouldProvision(900, false, false, false) &&
         !headless.ShouldProvision(1100, true, false, false) &&
         !headless.ShouldProvision(2099, true, false, false),
         "a transient topology change must restart the debounce period");
  expect(!headless.ShouldProvision(2100, true, true, false) &&
         !headless.ShouldProvision(2100, true, false, true) &&
         headless.ShouldProvision(2100, true, false, false),
         "only a missing, idle virtual display can be provisioned");
  headless.Attempted(2100);
  expect(!headless.ShouldProvision(17099, true, false, false) &&
         headless.ShouldProvision(17100, true, false, false),
         "a failed plug must not cause a tight retry loop");

  DisplayReturnRecovery recovery;
  expect(!recovery.ShouldRetry(100, true, 0), "ordinary GDI sessions must stay on GDI");
  recovery.DisplayLost();
  expect(!recovery.ShouldRetry(200, false, 100) &&
         !recovery.ShouldRetry(20000, false, 100) &&
         recovery.ShouldRetry(20100, true, 20000),
         "stale GPU frames cannot cancel a retry after falling back to GDI");
  recovery.Attempted(20100);
  recovery.BackendChanged();
  expect(!recovery.ShouldRetry(21000, false, 21000) &&
         !recovery.ShouldRetry(35099, true, 35099) &&
         recovery.ShouldRetry(35100, true, 35100),
         "a brief GPU startup must retain the pending, rate-limited retry");
  recovery.Attempted(35100);
  recovery.BackendChanged();
  expect(!recovery.ShouldRetry(36000, false, 36000) &&
         !recovery.ShouldRetry(51000, false, 51000) &&
         !recovery.ShouldRetry(52000, true, 52000),
         "stable GPU delivery must disarm automatic retries");
  recovery.DisplayLost();
  recovery.Reset();
  expect(!recovery.ShouldRetry(70000, true, 0), "a new session must forget the previous outage");

#ifdef _WIN32
  DisplayPresenceProbe probe;
  probe.query_error = ERROR_ACCESS_DENIED;
  expect(!HasUnknownEmptyDisplayTopology(probe), "a denied query cannot authorize a plug");
  probe.query_error = ERROR_INSUFFICIENT_BUFFER;
  expect(!HasUnknownEmptyDisplayTopology(probe), "a topology race cannot authorize a plug");
  probe.query_error = ERROR_NOT_SUPPORTED;
  expect(HasUnknownEmptyDisplayTopology(probe), "a truly empty unknown topology should be detected");
  probe.active_paths = 1;
  expect(!HasUnknownEmptyDisplayTopology(probe), "an active path is not an empty topology");
  probe.query_succeeded = true;
  probe.desktop_devices = probe.available_targets = probe.embedded_or_virtual_targets = 1;
  expect(ClassifyDisplayPresence(probe, true) == DisplayPresence::present,
         "a stalled virtual display must not request another virtual display");
#endif
}
