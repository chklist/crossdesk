#include "runtime/gui_runtime.h"

#include <SDL3/SDL_timer.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include <web_clipboard_protocol.h>
#include "localization.h"
#include "rd_log.h"
#ifdef _WIN32
#include "platform/windows/input/windows_input_injector.h"
#include "platform/windows/service/autostart_control.h"
#include "service_host.h"
#endif
#if defined(__linux__) && !defined(__OHOS__)
#include "platform/linux/headless/headless_console.h"
#endif

namespace crossdesk {

GuiRuntime::GuiRuntime()
    : clipboard_(*this), devices_(*this), transfers_(*this), settings_(*this),
      keyboard_(*this),
      remote_input_(
          [this](const std::string& id, const RemoteAction& action) {
#ifdef _WIN32
            ScopedUserDesktopInputThread input_thread;
#endif
            return ApplyRemoteInput(id, action);
          },
          [this](const std::string& id) {
#ifdef _WIN32
            ScopedUserDesktopInputThread input_thread;
            locked_mouse_motion_.erase(id);
#endif
            const bool keys_released =
                keyboard_.ReleaseRemotePressedKeys(id, "input_queue_reset");
            const bool touch_released = devices_.ReleaseTouch(id);
            const bool mouse_released = devices_.ReleaseRemoteMouseButtons(id);
            std::lock_guard lock(remote_pointer_input_mutex_);
            last_remote_pointer_input_time_.erase(id);
            return keys_released && mouse_released && touch_released ? InputOutcome::applied
                                                   : InputOutcome::failed;
          },
          [](const std::string& id, int64_t queued_ms, int64_t execution_ms,
             InputOutcome outcome) {
            LOG_DEBUG("Remote input result for peer={}", id);
            LOG_WARN(
                "Remote input result: queue_ms={} execution_ms={} result={}",
                queued_ms, execution_ms, InputOutcomeName(outcome));
          },
          [this] { return devices_.ResetToInitialDisplay(); },
          [this](const std::string& id, unsigned mask) {
#ifdef _WIN32
            ScopedUserDesktopInputThread input_thread;
#endif
            return devices_.ReleaseRemoteMouseButtons(id, mask)
                       ? InputOutcome::applied : InputOutcome::failed;
          }) {}

GuiRuntime::~GuiRuntime() {
  {
    std::lock_guard lock(automation_mutex_);
    automation_closing_ = true;
    automation_tasks_.clear();
  }
  remote_input_.Stop();
#if _WIN32
  windows_rdp_handoff_allowed_->store(false, std::memory_order_relaxed);
  windows_rdp_handoff_connected_->store(false, std::memory_order_relaxed);
  if (windows_service_worker_) windows_service_worker_->Reset();
#endif
  clipboard_.Shutdown();
  lan_.reset();
  transfers_.Shutdown();
  WaitForSessionCleanup();
  RestoreHostDisplayResolutions(true);
}

void GuiRuntime::SendRemoteInput(RemoteAction action, float wheel_delta) {
  const bool mouse = action.type == ControlType::mouse;
  if (mouse && keyboard_.DeferPointerForPaste(action, wheel_delta)) return;
  const bool mouse_move = mouse && action.m.flag == MouseFlag::move;
  if (!mouse && action.type != ControlType::keyboard &&
      action.type != ControlType::keyboard_state)
    return;
  const std::string& target_id = controlled_remote_id_;
  if (target_id.empty()) return;
  const bool group = gallery_group_control_id_ == target_id;
  const bool releasing = mouse
      ? action.m.flag == MouseFlag::left_up ||
        action.m.flag == MouseFlag::right_up ||
        action.m.flag == MouseFlag::middle_up
      : action.type == ControlType::keyboard
          ? action.k.flag == KeyFlag::key_up : action.ks.pressed_count == 0;
  const auto available = [](const auto& props) {
    return props && props->peer_ && !props->closing_ &&
           props->connection_status_ == MiniRtcConnectionStatus::MiniRtcConnectionConnected;
  };
  std::shared_lock lock(remote_sessions_mutex_);
  const auto source = remote_sessions_.find(target_id);
  // A lost leader must stop new input, but its followers still need key/button
  // releases before group control is cleared by the UI.
  if (!releasing &&
      (source == remote_sessions_.end() || !available(source->second)))
    return;
  const bool wheel = mouse && (action.m.flag == MouseFlag::wheel_vertical ||
                               action.m.flag == MouseFlag::wheel_horizontal);
  if (mouse && !wheel) action.pointer_sequence = ++pointer_sequence_;
  auto message = wheel ? std::string{} : action.to_json();
  const bool swap_macos_ctrl_cmd =
      MacosModifierSwap::kSupported && !mouse && config_center_ &&
      config_center_->IsSwapMacosCtrlCmd();
  for (const auto& [id, props] : remote_sessions_) {
    if ((!group && id != target_id) || !available(props) || props->view_only_) continue;
    if (mouse && action.m.relative && !props->relative_mouse_supported_) continue;
    if (wheel) {
      const int steps = props->scroll_.Consume(action.m.flag == MouseFlag::wheel_vertical,
          wheel_delta, config_center_->GetWheelSensitivityPercent(props->device_preference_key_));
      if (steps == 0) continue;
      RemoteAction scaled{};
      scaled.type = ControlType::mouse;
      scaled.m = action.m;
      scaled.m.s = steps;
#ifdef _WIN32
      if (action.m.flag == MouseFlag::wheel_horizontal) {
        std::lock_guard version_lock(props->remote_version_mutex_);
        // winit negates WM_MOUSEHWHEEL. Windows injection expects the native sign.
        if (props->remote_platform_ == HostPlatform::Windows) {
          scaled.m.s = -steps;
        }
      }
#endif
      message = scaled.to_json();
    }
    std::string remapped_message;
    if (MacosModifierSwap::kSupported && !mouse) {
      RemoteAction remapped = action;
      bool changed;
      {
        std::lock_guard version_lock(props->remote_version_mutex_);
        changed = props->modifier_swap_.Apply(remapped,
            swap_macos_ctrl_cmd &&
                MacosModifierSwap::AppliesTo(props->remote_platform_));
      }
      if (changed) remapped_message = remapped.to_json();
    }
    const std::string& payload =
        remapped_message.empty() ? message : remapped_message;
    if (mouse) {
      std::lock_guard cursor_lock(props->remote_cursor_state_mutex_);
      props->cursor_presentation_.NoteInput(SDL_GetTicks());
    }
    // Keep Shift transitions, clicks and wheel gestures in the same reliable
    // order. Relative deltas are additive, so keep them ordered with button
    // edges as well. Only absolute hover can be superseded by a later move.
    const int result = mouse_move && !action.m.relative
        ? MiniRtcSendDataFrame(props->peer_, payload.data(), payload.size(),
                        props->data_label_.c_str())
        : MiniRtcSendReliableDataFrame(
              props->peer_, payload.data(), payload.size(),
              props->keyboard_label_.c_str());
    if (result != 0) LOG_WARN("Send remote input failed, ret={}", result);
  }
}

bool GuiRuntime::PrepareSharedGuiIdentity(bool import_existing,
                                         std::string* error_out) {
  if (error_out) error_out->clear();
#ifdef _WIN32
  if (!SupportsServiceAutostart() || shared_identity_) return true;
  if (!import_existing && settings_.Save() != 0) {
    if (error_out) *error_out = "Cannot save local settings";
    return false;
  }
  const auto trusted = path_manager_->GetConfigPath() / "trusted-devices";
  const auto lan_dir = path_manager_->GetConfigPath() / "lan";
  if (!import_existing && lan_) {
    lan_->Stop();
    while (!lan_->Quiescent()) {
      TickLan();
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    lan_.reset();
    lan_stopping_ = false;
  }
  if (!import_existing) {
    try {
      lan::Identity lan_identity(lan_dir);
      lan_identity.Load();
    } catch (const std::exception& failure) {
      if (error_out) *error_out = failure.what();
      return false;
    }
  }
  std::string error;
  if (!import_existing && !SharedHostIdentity::Prepare(
      trusted, lan_dir, config_center_->ExportSharedHostConfig(), error)) {
    LOG_ERROR("Cannot prepare persistent host: {}", error);
    if (error_out) *error_out = error;
    return false;
  }
  const auto cache = path_manager_->GetCachePath();
  std::unique_ptr<SharedHostIdentity> identity;
  constexpr unsigned max_retries = 3;
  for (unsigned attempt = 0;; ++attempt) {
    bool retryable = false;
    if (!identity) {
      identity = SharedHostIdentity::AttachGui(cache, trusted, lan_dir,
                                               import_existing, error, retryable);
    }
    if (identity) {
      if (!import_existing ||
          config_center_->ApplySharedHostConfig(identity->HostConfig(), &retryable) == 0) {
        break;
      }
      error = retryable ? "Cannot save shared host configuration"
                        : "Invalid shared host configuration";
    }
    if (!retryable || !import_existing || attempt == max_retries) {
      LOG_ERROR("Cannot load the machine identity: {}", error);
      if (error_out) *error_out = error;
      return false;
    }
    // Keep the GUI attached while retrying a config save. A process restart
    // would lose both the claim and the retry budget.
    std::this_thread::sleep_for(std::chrono::milliseconds(250u << attempt));
  }
  shared_identity_ = std::move(identity);
  managed_host_frontend_ = true;
  if (!import_existing) {
    InitializeLan();
    CreateLocalHostProxy();
  }
  StartCrossDeskService();
#else
  (void)import_existing;
#endif
  return true;
}

bool GuiRuntime::PublishSharedIdentity(bool include_config) {
#ifdef _WIN32
  if (managed_host_frontend_) {
    if (!include_config) return true;
    pending_local_config_ =
        {{"op", "config"}, {"config", config_center_->ExportSharedHostConfig()},
         {"privacy_on_connect", config_center_->IsEnablePrivacyScreen()},
         {"request", ++next_local_config_request_}};
    local_config_sent_ = false;
    return true;  // Tick sends after startup/reattachment; errors return to the UI.
  }
  if (shared_identity_) {
    local_host_profile_dirty_ = true;
    std::string error;
    if (!shared_identity_->Publish(include_config ? config_center_->ExportSharedHostConfig()
                                                 : std::string{}, error)) {
      LOG_ERROR("Cannot synchronize the shared device identity: {}", error);
      return false;
    }
  }
#else
  (void)include_config;
#endif
  return true;
}

#ifdef _WIN32
int GuiRuntime::CreateLocalHostProxy() {
  if (!managed_host_frontend_ || peer_) return 0;
  {
    std::unique_lock lock(remote_sessions_mutex_);
    peer_events_ = std::make_shared<PeerEventHandler>(*this, thumbnail_);
  }
  MiniRtcParams params{};
  params.use_cfg_file = false;
  params.hardware_acceleration = true;
  params.native_video_output = true;
  preferred_video_codec_ = config_center_->GetPreferredVideoCodec();
  params.turn_mode = MiniRtcTurnMode::MiniRtcTurnDisabled;
  params.direct_start_bitrate_bps = config_center_->GetDirectStartBitrateBps();
  params.relay_start_bitrate_bps = 1'500'000;
  params.disable_receiver_padding_probing =
      config_center_->IsReceiverPaddingProbingDisabled();
  params.enable_srtp = true;
  params.desktop_encoding_mode = config_center_->GetDesktopEncodingMode();
  desktop_encoding_mode_ = params.desktop_encoding_mode;
  params.user_data = peer_events_.get();
  {
    std::unique_lock lock(remote_sessions_mutex_);
    peer_ = MiniRtcCreatePeerWithVideoCodec(&params, dll_log_path_.c_str(), preferred_video_codec_);
  }
  if (!peer_) {
    LOG_ERROR("Create local host proxy peer failed");
    return -1;
  }
  if (!local_host_) local_host_ = std::make_shared<LocalHostChannel>(false);
  std::weak_ptr<LocalHostChannel> channel = local_host_;
  BindLocalPeer(peer_, [this, channel](nlohmann::json message) {
    if (message.contains("id")) {
      std::lock_guard lock(local_host_state_mutex_);
      const auto found = mirrored_controllers_.find(message.at("id").get<std::string>());
      if (found == mirrored_controllers_.end()) return false;
      message["epoch"] = found->second;
    }
    const auto connection = channel.lock();
    return connection && connection->Send(message);
  });
  local_host_->Send({{"op", "hello"},
      {"clipboard_sync", clipboard_.SyncEnabled()},
      {"privacy_on_connect", config_center_->IsEnablePrivacyScreen()},
      {"privacy_requested", privacy_.Requested() || config_center_->IsEnablePrivacyScreen()}});
  LOG_INFO("GUI waiting for persistent LAN host status");
  return 0;
}
#endif

void GuiRuntime::ReloadRecentConnections() {
  int ret = thumbnail_->LoadThumbnail(recent_connections_);
  if (!ret) {
    LOG_INFO("Load recent connection thumbnails");
  }
  reload_recent_connections_ = false;
}

void GuiRuntime::QueueIncomingHistory(const IncomingHistory& history) {
  // Called under connection_status_mutex_. Several simultaneous LAN sessions
  // can originate from one IP address. Only the latest admission owns its row.
  auto& pending = pending_controller_history_[{history.store, history.record.remote_id}];
  if (pending.generation <= history.generation) pending = history;
}

void GuiRuntime::FlushIncomingHistory() {
  decltype(pending_controller_history_) pending;
  {
    std::unique_lock lock(connection_status_mutex_);
    pending.swap(pending_controller_history_);
  }
  for (const auto& [_, history] : pending) {
    if (history.store->SaveIncomingConnection(history.record, history.generation) != 0)
      LOG_ERROR("Failed to save incoming connection");
    else if (history.store == thumbnail_)
      reload_recent_connections_ = true;
  }
}

void GuiRuntime::HandleRecentConnections() {
  FlushIncomingHistory();
  if (thumbnail_ && session_cleanup_tasks_.empty()) {
    std::vector<std::shared_ptr<RemoteSession>> sessions;
    {
      std::shared_lock lock(remote_sessions_mutex_);
      for (const auto& [_, props] : remote_sessions_)
        if (props && !props->closing_ && props->was_connected_ &&
            props->recent_connection_dirty_.exchange(false))
          sessions.push_back(props);
    }
    for (const auto& props : sessions) {
      std::string host_name;
      HostPlatform platform;
      {
        std::lock_guard lock(props->remote_version_mutex_);
        host_name = props->remote_host_name_;
        platform = props->recent_platform_;
      }
      // Record a successful connection before a preview or host info arrives.
      // The close path still updates its final thumbnail. Remember password
      // controls only credential storage, not whether this device is listed.
      const auto direct = props->lan_session_;
      const Thumbnail::LanTarget target =
          direct ? Thumbnail::LanTarget{direct->target.address,
                                        direct->target.port,
                                        direct->channel->peer_fingerprint}
                 : Thumbnail::LanTarget{};
      const auto& record_id = props->DeviceRecordId();
      if (props->history_store_ && props->history_store_->SaveToThumbnail(
              nullptr, 0, 0, record_id, host_name,
              props->remember_password_ ? props->remote_password_ : "",
              platform, direct ? &target : nullptr, props->history_generation_) == 0)
        reload_recent_connections_ = true;
      else
        LOG_ERROR("Failed to save recent connection");
    }
  }
  if (session_cleanup_tasks_.empty() && reload_recent_connections_ && thumbnail_) {
    uint32_t now_time = SDL_GetTicks();
    if (now_time - recent_connection_image_save_time_ >= 50) {
      ReloadRecentConnections();
    }
  }
}
} // namespace crossdesk
