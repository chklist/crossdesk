#include "application/gui_application.h"

#include <Windows.h>
#include <SDL3/SDL.h>

#include <chrono>
#include <thread>
#include <vector>

#include "rd_log.h"
#include "unattended_config.h"
#include "shared_identity.h"
#include "platform/windows/winrt_apartment.h"

namespace crossdesk {

int GuiApplication::RunUnattended(void* stop_event, void* heartbeat) {
  if (!stop_event || !IsLocalSystemProcess() ||
      !RepairUnattendedDirectory(false) ||
      (!IsUnattendedEnabled() && !SharedHostIdentity::GuiPresent()))
    return 1;
  unattended_host_ = true;
  DWORD session = 0;
  if (!ProcessIdToSessionId(GetCurrentProcessId(), &session) || session == 0)
    return 1;

  path_manager_ = std::make_unique<PathManager>("CrossDesk");
  std::string identity_error;
  shared_identity_ = SharedHostIdentity::AcquireHost(identity_error);
  if (!shared_identity_) {
    LOG_ERROR("Cannot acquire the unattended host identity: {}", identity_error);
    return 1;
  }
  cache_path_ = shared_identity_->CachePath().string();
  const auto log_directory = UnattendedLogPath();
  if (log_directory.empty()) return 1;
  exec_log_path_ = log_directory.string();
  dll_log_path_ = exec_log_path_;
  InitializeLogger();
  LOG_INFO("Unattended host initialized in session {}", session);
  // Reconnect starts WGC on this main thread, whereas the first unlock can
  // start it on the capture recovery thread. Both need their own WinRT scope.
  ScopedWinRtApartment apartment;
  if (!apartment.ready()) return 1;
  config_center_ = std::make_unique<ConfigCenter>(cache_path_ + "/config.ini");
  InitializeTrustedDevices(shared_identity_->TrustedDevicesPath());
  if (config_center_->SetPrivacyScreen(false) != 0 ||
      config_center_->SetSaveRemotePreviews(false) != 0)
    return 1;
  if (!InitializeSettings()) return 1;

  // The transport and device controllers do not need a Slint window, an SDL
  // video driver, a tray icon, or a logged-in user's audio/clipboard session.
  if (!SDL_Init(SDL_INIT_EVENTS)) return 1;
  devices_.Initialize();
  InitializeLan();
  local_host_ = std::make_shared<LocalHostChannel>(true);
  ULONGLONG next_heartbeat = 0;
  ULONGLONG next_status_check = 0;
  ULONGLONG next_status_heartbeat = 0;
  bool published_listening = false;
  std::vector<std::string> published_endpoints;
  std::string published_password;
  while (WaitForSingleObject(stop_event, 16) == WAIT_TIMEOUT) {
    HandleSessionCleanup();
    TickLocalHost();
    TickLan();
    if (lan_ && !lan_->TakeNewPassword().empty()) {
      PublishSharedIdentity();
      local_host_profile_dirty_ = true;
    }
    TickControllerTrust();
    HandleScreenLock();
    HandleWindowsServiceIntegration();
    devices_.UpdateInteractions();
    ShareLocalCursorState();
    const auto now = GetTickCount64();
    if (heartbeat && now >= next_heartbeat) {
      SetEvent(heartbeat);
      next_heartbeat = now + 1000;
    }
    if (now >= next_status_check) {
      next_status_check = now + 250;
      const bool listening = LanAvailable() && lan_->listening();
      std::vector<std::string> endpoints;
      std::string password;
      if (LanAvailable()) {
        for (const auto& iface : lan_->interfaces()) {
          endpoints.push_back(
              lan::FormatEndpoint(iface.address, lan_->PortFor(iface.address)));
        }
        try {
          password = lan_->identity().ReadPassword();
        } catch (const std::exception&) {
        }
      }
      if (now >= next_status_heartbeat || listening != published_listening ||
          endpoints != published_endpoints || password != published_password) {
        std::string diagnostic;
        if (WriteUnattendedStatus(endpoints, password, listening, session,
                                  &diagnostic)) {
          published_listening = listening;
          published_endpoints = std::move(endpoints);
          published_password = std::move(password);
          next_status_heartbeat = now + 5000;
          if (!diagnostic.empty())
            LOG_WARN("Repaired machine identity directory permissions: {}", diagnostic);
        } else {
          next_status_check = now + 1000;
          LOG_WARN("Could not publish unattended host status: {}", diagnostic);
        }
      }
    }
    // Pump native device messages without constructing an application window.
    MSG message{};
    for (unsigned count = 0;
         count < 64 && PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE); ++count) {
      TranslateMessage(&message);
      DispatchMessageW(&message);
    }
  }

  // Quiesce network callbacks before destroying the controllers they use.
  remote_input_.Stop();
  BeginShutdown();
  while (!ShutdownDrained()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  local_host_.reset();
  keyboard_.ReleaseAllRemotePressedKeys("unattended_host_exit");
  devices_.DestroyDevices();
  devices_.DestroyFactories();
  privacy_.Shutdown();
  HandleScreenLock();
  WriteUnattendedStatus({}, {}, false, session);
  SDL_Quit();
  return 0;
}
}  // namespace crossdesk
