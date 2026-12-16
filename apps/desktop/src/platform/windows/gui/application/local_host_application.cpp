#include "application/gui_application.h"

#include <SDL3/SDL_timer.h>
#include <stream_names.h>
#include <web_clipboard_protocol.h>
#include <algorithm>
#include <string_view>
#include <utility>

#include "interactive_desktop.h"
#include "service_host.h"
#include "localization.h"
#include "rd_log.h"
#include "platform/windows/screen_capturer/dxgi_cursor_state.h"

namespace crossdesk {
namespace {
using Json = nlohmann::json;
Json DeviceInfo(const TrustedDevices::Device& device) {
  return {{"key", device.public_key}, {"name", device.name}, {"device", device.device_id}};
}
TrustedDevices::Device ReadDevice(const Json& message) {
  return {message.at("key").get<std::string>(), message.at("name").get<std::string>(),
          message.at("device").get<std::string>()};
}
}  // namespace

bool GuiRuntime::SendLocalHostCommand(Json message) {
  return local_host_ && local_host_->Send(message);
}

bool GuiRuntime::ForwardUserSessionData(const std::string& id,
    const std::string& stream, const char* data, size_t size, bool trusted) {
  if (!trusted && stream != control_data_label_) return true;
  const bool user_stream = stream == file_label_ || stream == file_feedback_label_ ||
      stream == clipboard_label_ || stream == web_clipboard::kStream ||
      stream == kClipboardFilesStream;
  Json action;
  if ((stream == control_data_label_ || stream == kWebControlStream) && size <= 65536)
    action = Json::parse(data, data + size, nullptr, false);
  const auto type = action.is_object() ? action.value("type", Json{}) : Json{};
  const bool host_info = type == static_cast<int>(ControlType::host_infomation);
  const bool preview = type == "deskhub_preview";
  const bool user_control = type == "file_browser" ||
      (stream == control_data_label_ && type == static_cast<int>(ControlType::microphone_request)) ||
      type == static_cast<int>(ControlType::privacy_command);
  const bool audio = type == static_cast<int>(ControlType::audio_capture);
  uint64_t epoch = 0;
  int64_t connected_at = 0;
  std::string remote_address;
  {
    std::lock_guard lock(local_host_state_mutex_);
    const auto found = local_controller_info_.find(id);
    if (found == local_controller_info_.end()) return user_stream || user_control;
    if (!found->second.contains("epoch")) {
      // The first status snapshot after admission will carry this metadata.
      // Commands and user data must not reach the GUI before then.
      if (host_info) found->second["host_info"] = std::move(action);
      return user_stream || user_control;
    }
    if (!trusted) return true;
    epoch = found->second.at("epoch");
    connected_at = found->second.value("connected_at", int64_t{0});
    if (host_info) found->second["host_info"] = action;
    if (preview) found->second["preview"] = action;
  }
  {
    std::shared_lock lock(remote_sessions_mutex_);
    if (const auto it = lan_controllers_.find(id);
        it != lan_controllers_.end() && it->second.session &&
        it->second.session->channel &&
        lan::IsIpAddress(it->second.session->channel->remote_address)) {
      remote_address = lan::NormalizeAddress(it->second.session->channel->remote_address);
    }
  }
  if (local_gui_ready_ && local_host_ &&
      (user_stream || user_control || host_info || preview || audio)) {
    // IPC uses the native label; the Web alias belongs to the SCTP boundary.
    const auto& forwarded_stream = stream == kWebControlStream ? control_data_label_ : stream;
    if (!local_host_->Send({{"op", "data"}, {"id", id}, {"epoch", epoch},
        {"connected_at", connected_at}, {"remote_address", remote_address},
        {"stream", forwarded_stream},
        {"bytes", Json::binary(std::vector<uint8_t>(data, data + size))}})) {
      LOG_WARN(
          "Cannot forward user-session data on {}; reconnecting local frontend",
          stream);
      local_gui_ready_ = false;
      // Reset the mirrored sessions so an incomplete reliable stream fails
      // explicitly. Never fall through to file/clipboard handling as SYSTEM.
      local_host_->Reconnect();
    }
  }
  return user_stream || user_control;
}

void GuiRuntime::PublishLocalHostStatus() {
  if (!local_host_ || !local_gui_ready_) return;
  Json controllers = Json::object();
  for (const auto& id : ConnectedControllers()) {
    if (!IsAuthorizedController(id)) continue;
    Json info;
    {
      std::lock_guard lock(local_host_state_mutex_);
      const auto found = local_controller_info_.find(id);
      if (found == local_controller_info_.end() || !found->second.contains("epoch")) continue;
      info = found->second;
    }
    if (auto device = VerifiedController(id)) info["verified"] = DeviceInfo(*device);
    {
      std::shared_lock lock(remote_sessions_mutex_);
      if (const auto it = lan_controllers_.find(id);
          it != lan_controllers_.end() && it->second.session &&
          it->second.session->channel &&
          lan::IsIpAddress(it->second.session->channel->remote_address)) {
        info["remote_address"] =
            lan::NormalizeAddress(it->second.session->channel->remote_address);
      }
    }
    controllers[id] = std::move(info);
  }

  const bool lan_listening = LanAvailable() && lan_->listening();
  Json lan_interfaces = Json::array();
  std::string lan_password;
  std::string lan_selected_address;
  bool lan_listen_all = true;
  bool lan_password_pending = false;
  if (LanAvailable()) {
    lan_listen_all = lan_->identity().listen_all();
    lan_password_pending = lan_->password_pending();
    lan_selected_address = lan_->identity().settings().value("address", "");
    lan_password = lan_->access_password();
    for (const auto& iface : lan_->interfaces()) {
      lan_interfaces.push_back({
          {"address", iface.address},
          {"port", lan_->PortFor(iface.address)},
          {"error", lan_->ListenerError(iface.address)},
      });
    }
    if (auto issue = lan_->TakeListenerWarning()) {
      local_host_->Send({{"op", "lan_warning"},
                         {"address", issue->address},
                         {"port", issue->port},
                         {"error", issue->error}});
    }
  }

  Json status{{"op", "status"},
      {"online", lan_listening},
      {"lan_listening", lan_listening},
      {"lan_listen_all", lan_listen_all},
      {"lan_password_pending", lan_password_pending},
      {"lan_password", lan_password},
      {"lan_selected_address", lan_selected_address},
      {"lan_interfaces", std::move(lan_interfaces)},
      {"lan_error", lan_error_},
      {"controllers", std::move(controllers)},
      {"capture", screen_capturer_is_started_ && host_capture_tick_ != 0 &&
                  SDL_GetTicks() - host_capture_tick_.load() < 2000},
      {"privacy_virtual_frame", privacy_.DisplayOffFrameTime()},
      {"cursor_owned", devices_.OwnsNativeCursor()}};
  const bool refresh_profile = local_host_profile_dirty_.exchange(false);
  if (refresh_profile) {
    // The GUI reads these fixed log files under its own Windows token.
    const auto directory = std::filesystem::path(dll_log_path_).u8string();
    status["diagnostic_log_directory"] = std::string(directory.begin(), directory.end());
    status["config"] = config_center_->ExportSharedHostConfig();
    auto& trusted = status["trusted"] = Json::array();
    if (trusted_devices_)
      for (const auto& device : trusted_devices_->List()) trusted.push_back(DeviceInfo(device));
  }
  for (const char* field : {"config", "trusted", "controllers", "lan_interfaces", "lan_password"}) {
    if (status.contains(field) && local_host_status_.values.contains(field) &&
        status.at(field) == local_host_status_.values.at(field)) status.erase(field);
  }
  if (local_host_->Send(status)) local_host_status_.values.update(status);
  else if (refresh_profile) local_host_profile_dirty_ = true;
}

void GuiApplication::PollHostPresence(uint64_t now) {
  if (!host_presence_worker_) {
    host_presence_worker_ = std::make_unique<ServiceQueryWorker>([](const std::string&) {
      ServiceQueryResult result;
      result.response = QueryCrossDeskService("host-presence", 500);
      return result;
    });
  }
  if (auto result = host_presence_worker_->Take()) {
    const auto status = Json::parse(result->response, nullptr, false);
    service_host_online_.reset();
    service_host_in_other_session_ = false;
    if (status.is_object() && status.contains("ok") && status["ok"] == true &&
        status.contains("online") && status["online"].is_boolean() &&
        status.contains("session_id") && status["session_id"].is_number_unsigned()) {
      service_host_online_ = status["online"].get<bool>();
      service_host_in_other_session_ = !IsCurrentProcessSession(status["session_id"].get<DWORD>());
    }
  }
  if (now >= next_host_presence_query_) {
    host_presence_worker_->RequestStatus();
    next_host_presence_query_ = now + 2000;
  }
}

void GuiApplication::TickLocalHost() {
  if (!local_host_) return;
  const auto error = [this](const std::string& message) {
    if (unattended_host_) local_host_->Send({{"op", "error"}, {"message", message}});
    else {
      offline_warning_text_ = message;
      show_offline_warning_window_ = true;
    }
  };
  const auto deliver = [this](const std::string& id, const std::string& stream,
                              const char* bytes, size_t size) {
    PeerEventHandler::OnReceiveDataBuffer(bytes, size, id.data(), id.size(),
        stream.data(), stream.size(), peer_events_.get());
  };
  const auto remove_mirror = [this](const std::string& id) {
    if (peer_events_) peer_events_->ApplyConnectionStatus(MiniRtcConnectionClosed, id);
    std::lock_guard lock(local_host_state_mutex_);
    mirrored_controllers_.erase(id);
    local_controller_info_.erase(id);
  };
  const auto ensure_mirror = [this, &remove_mirror](
      const std::string& id, uint64_t epoch, int64_t connected_at,
      const std::string& remote_address) {
    if (!peer_ || !peer_events_ || !epoch || id.empty() || id.size() > 128)
      return false;
    uint64_t existing = 0;
    {
      std::lock_guard lock(local_host_state_mutex_);
      if (!remote_address.empty())
        local_controller_info_[id]["remote_address"] = remote_address;
      const auto found = mirrored_controllers_.find(id);
      if (found != mirrored_controllers_.end()) existing = found->second;
    }
    if (existing == epoch) return true;
    local_host_status_.controllers_dirty = true;
    if (existing) remove_mirror(id);
    // Reattaching the frontend to the same service admission must retain a
    // manual deletion's generation while that remote controller stays online.
    auto saved = detached_mirror_history_.extract(id);
    if (saved && saved.mapped().first == epoch &&
        saved.mapped().second.record.connected_at == connected_at &&
        saved.mapped().second.store == thumbnail_) {
      std::unique_lock lock(connection_status_mutex_);
      controller_history_[id] = std::move(saved.mapped().second);
    }
    {
      std::lock_guard lock(local_host_state_mutex_);
      mirrored_controllers_[id] = epoch;
    }
    peer_events_->ApplyConnectionStatus(MiniRtcConnectionConnected, id, connected_at);
    return true;
  };
  for (auto& message : local_host_->Receive()) {
    try {
      const auto op = message.at("op").get<std::string>();
      if (op == "attached" || op == "detached" || (unattended_host_ && op == "hello")) {
        local_host_status_.Reset();
        local_host_profile_dirty_ = true;
      }
      if (unattended_host_) {
        if (op == "attached" || op == "hello" || op == "detached") {
          frontend_clipboard_sync_ = op == "hello" && message.value("clipboard_sync", false);
          local_gui_ready_ = op != "detached";
          if (op == "detached") {
            std::string id;
            uint32_t request;
            {
              std::lock_guard lock(incoming_microphone_mutex_);
              id.swap(incoming_microphone_controller_);
              request = std::exchange(incoming_microphone_request_, 0);
            }
            if (request) SendMicrophoneStatus(id, {request, MicrophoneState::unavailable});
            SharedDxgiCursorState().SetExternalCursorHidden(false);
            devices_.SetNativeCursorPolicy(true, true);
          }
          if (op == "hello") {
            devices_.SetNativeCursorPolicy(message.value("privacy_on_connect", true),
                message.value("privacy_requested", true));
          }
          PublishLocalHostStatus();
          for (const auto& id : ConnectedControllers()) AnnounceHostCapabilities(id);
          LOG_INFO("User-session frontend {}; LAN host remains running",
                   local_gui_ready_ ? "attached" : "detached");
          continue;
        }
        if (!local_gui_ready_) continue;
        if (op == "clipboard_sync") {
          frontend_clipboard_sync_ = message.value("enabled", false);
          for (const auto& id : ConnectedControllers())
            if (IsAuthorizedController(id)) AnnounceHostCapabilities(id);
          continue;
        }
        if (op == "privacy_cursor") {
          if (message.contains("requested"))
            devices_.SetNativeCursorPolicy(host_cursor_default_, message.at("requested").get<bool>());
          const bool hidden = message.at("hidden").get<bool>();
          if (hidden != SharedDxgiCursorState().ExternalCursorHidden()) {
            SharedDxgiCursorState().SetExternalCursorHidden(hidden);
            LOG_INFO("Host cursor: user-session privacy cursor hidden={}", hidden);
          }
          continue;
        }
        if (op == "data" || op == "audio" || op == "disconnect") {
          const auto id = message.at("id").get<std::string>();
          if (!IsAuthorizedController(id)) continue;
          {
            std::lock_guard lock(local_host_state_mutex_);
            const auto found = local_controller_info_.find(id);
            if (found == local_controller_info_.end() || !found->second.contains("epoch") ||
                message.at("epoch") != found->second.at("epoch")) continue;
          }
          if (op == "disconnect") { CloseServerController(id); continue; }
          const auto& bytes = message.at("bytes").get_binary();
          const auto stream = message.at("stream").get<std::string>();
          if (bytes.empty()) continue;
          if (op == "audio") {
            if (stream != audio_label_ || bytes.size() > 65536) continue;
            WithController(id, [&](MiniRtcPeerPtr* peer, const std::string& wire) {
              MiniRtcAudioFrame frame{};
              frame.data = reinterpret_cast<const char*>(bytes.data());
              frame.size = bytes.size();
              frame.captured_timestamp = MiniRtcGetSystemTimeMicros(peer);
              return MiniRtcSendAudioFrameToPeer(peer, &frame, audio_label_.c_str(),
                                               wire.data(), wire.size());
            });
          } else if (stream == file_label_ || stream == file_feedback_label_ ||
                     stream == clipboard_label_ || stream == web_clipboard::kStream ||
                     stream == kClipboardFilesStream ||
                     stream == control_data_label_) {
            // Forward PCM only after the user-session GUI opened its virtual cable.
            if (stream == control_data_label_ && bytes.size() <= 512) {
              const std::string_view payload(reinterpret_cast<const char*>(bytes.data()), bytes.size());
              if (payload.find("\"microphone\"") != std::string_view::npos) {
                RemoteAction status{};
                if (status.from_json(std::string(payload)) && status.type == ControlType::microphone_status) {
                  std::lock_guard lock(incoming_microphone_mutex_);
                  if (status.microphone.state == MicrophoneState::ready) {
                    incoming_microphone_controller_ = id;
                    incoming_microphone_request_ = status.microphone.request_id;
                  } else if (id == incoming_microphone_controller_ &&
                             incoming_microphone_request_ == status.microphone.request_id) {
                    incoming_microphone_controller_.clear();
                    incoming_microphone_request_ = 0;
                  }
                }
              }
            }
            SendControllerData(id, reinterpret_cast<const char*>(bytes.data()), bytes.size(), stream.c_str());
          }
        } else if (op == "lan_reset_password") {
          if (LanAvailable()) {
            lan_error_.clear();
            lan_->ResetPassword();
          }
          PublishLocalHostStatus();
        } else if (op == "lan_set_password") {
          bool ok = false;
          std::string err;
          if (LanAvailable()) {
            try {
              lan_error_.clear();
              lan_->SetPassword(message.at("password").get<std::string>());
              ok = true;
            } catch (const std::exception& failure) {
              err = failure.what();
              lan_error_ = err;
            }
          } else {
            err = lan_error_.empty() ? "Busy" : lan_error_;
          }
          if (message.contains("request")) {
            local_host_->Send({{"op", "lan_op_result"},
                               {"request", message.at("request")},
                               {"action", op},
                               {"ok", ok},
                               {"error", err}});
          }
          PublishLocalHostStatus();
        } else if (op == "lan_configure") {
          bool ok = false;
          std::string err;
          if (LanAvailable()) {
            try {
              lan_->Configure(message.at("address").get<std::string>(),
                              message.at("port").get<unsigned>());
              lan_error_.clear();
              ok = PublishSharedIdentity();
              if (!ok) err = "Cannot save shared LAN configuration";
            } catch (const std::exception& failure) {
              err = failure.what();
            }
          } else {
            err = lan_error_.empty() ? "Busy" : lan_error_;
          }
          if (message.contains("request")) {
            local_host_->Send({{"op", "lan_op_result"},
                               {"request", message.at("request")},
                               {"action", op},
                               {"ok", ok},
                               {"error", err}});
          }
          PublishLocalHostStatus();
        } else if (op == "lan_listen_all") {
          bool ok = false;
          std::string err;
          if (LanAvailable()) {
            try {
              lan_->SetListenAll(message.at("enabled").get<bool>());
              ok = PublishSharedIdentity();
              if (!ok) err = "Cannot save shared LAN listener mode";
            } catch (const std::exception& failure) {
              err = failure.what();
            }
          } else {
            err = lan_error_.empty() ? "Busy" : lan_error_;
          }
          if (message.contains("request")) {
            local_host_->Send({{"op", "lan_op_result"},
                               {"request", message.at("request")},
                               {"action", op},
                               {"ok", ok},
                               {"error", err}});
          }
          PublishLocalHostStatus();
        } else if (op == "lan_select_address") {
          bool ok = false;
          std::string err;
          if (LanAvailable()) {
            try {
              lan_->identity().SelectAddress(message.at("address").get<std::string>());
              ok = PublishSharedIdentity();
              if (!ok) err = "Cannot save selected LAN address";
            } catch (const std::exception& failure) {
              err = failure.what();
            }
          } else {
            err = lan_error_.empty() ? "Busy" : lan_error_;
          }
          if (message.contains("request")) {
            local_host_->Send({{"op", "lan_op_result"},
                               {"request", message.at("request")},
                               {"action", op},
                               {"ok", ok},
                               {"error", err}});
          }
          PublishLocalHostStatus();
        } else if (op == "config") {
          const auto previous = config_center_->ExportSharedHostConfig();
          bool ok = config_center_->ApplySharedHostConfig(message.at("config")) == 0;
          if (ok) {
            devices_.SetNativeCursorPolicy(message.value("privacy_on_connect", true),
                                           host_cursor_preference_);
            ok = PublishSharedIdentity(true);
            ApplySettingsFromConfig(false);
            TickControllerTrust();
          } else {
            config_center_->ApplySharedHostConfig(previous);
          }
          if (!local_host_->Send({{"op", "config_result"}, {"ok", ok},
                                  {"request", message.at("request")}})) {
            LOG_WARN("Cannot acknowledge host settings; reconnecting local frontend");
            local_host_->Reconnect();
          }
          if (!ok) error("Could not apply host settings");
        } else if (op == "connection_settings") {
          const int codec = message.value("codec", message.value("av1", false) ? 1 : 0);
          if (codec >= 0 && codec <= static_cast<int>(MiniRtcVideoCodec::H265)) {
            MiniRtcConnectionParams params{};
            params.video_codec = static_cast<MiniRtcVideoCodec>(codec);
            params.hardware_acceleration = message.value("hardware_acceleration", true);
            params.turn_mode = MiniRtcTurnMode::MiniRtcTurnDisabled;
            params.desktop_encoding_mode = config_center_->GetDesktopEncodingMode();
            if (message.contains("disable_desktop_realtime_rate_control")) {
              params.desktop_encoding_mode = message.at("disable_desktop_realtime_rate_control").get<bool>()
                  ? MiniRtcDesktopEncodingMode::EncoderDefault : MiniRtcDesktopEncodingMode::LowLoad;
            }
            for (const auto& id : ConnectedControllers()) {
              WithController(id, [&](MiniRtcPeerPtr* peer, const std::string&) {
                return MiniRtcUpdateConnectionParams(peer, &params);
              }, false);
            }
          }
        } else if (op == "trust_add") {
          if (!AddTrustedDevice(ReadDevice(message))) error("Could not add trusted device");
        } else if (op == "trust_remove") {
          if (!RemoveTrustedDevice(message.at("key"))) error("Could not remove trusted device");
        }
        continue;
      }

      if (op == "attached" || op == "detached") {
        if (host_presence_worker_) host_presence_worker_->Reset();
        service_host_online_.reset();
        service_host_in_other_session_ = false;
        next_host_presence_query_ = 0;
        local_status_deadline_ = op == "attached" ? GetTickCount64() + 15000 : 0;
        SharedDxgiCursorState().SetExternalControllerAvailable(op == "attached");
        local_config_sent_ = false;
        local_cursor_hidden_sent_.reset();
        local_cursor_request_sent_.reset();
        local_cursor_policy_ready_ = false;
      }
      if (op == "attached") {
        LOG_INFO("GUI connected to the persistent host channel");
        local_host_->Send({{"op", "hello"},
            {"clipboard_sync", clipboard_.SyncEnabled()},
            {"privacy_on_connect", config_center_->IsEnablePrivacyScreen()},
            {"privacy_requested", privacy_.Requested() || config_center_->IsEnablePrivacyScreen()}});
      } else if (op == "detached") {
        SharedDxgiCursorState().SetExternalCursorHidden(false);
        std::map<std::string, uint64_t> mirrors;
        {
          std::lock_guard lock(local_host_state_mutex_);
          mirrors = mirrored_controllers_;
        }
        for (const auto& [id, epoch] : mirrors) {
          {
            std::unique_lock lock(connection_status_mutex_);
            auto history = controller_history_.extract(id);
            if (history && history.mapped().store)
              detached_mirror_history_[id] = {epoch, std::move(history.mapped())};
          }
          remove_mirror(id);
        }
        privacy_.Disconnected();
      } else if (op == "lan_warning") {
        ApplyLocalHostLanWarning(
            lan::FormatEndpoint(message.at("address").get<std::string>(),
                                message.at("port").get<unsigned>()),
            message.at("error").get<std::string>());
      } else if (op == "lan_op_result") {
        const auto req = message.at("request").get<uint64_t>();
        const bool ok = message.value("ok", false);
        const auto err = message.value("error", std::string{});
        const auto action = message.value("action", std::string{});
        if (!ok && req == pending_lan_op_request_)
          ApplyLocalHostLanOpError(action, err);
      } else if (op == "status" && peer_ && local_host_->Connected()) {
        // Retain omitted fields across heartbeats, including while a local
        // settings request is pending. Detach/attach clears this snapshot.
        local_host_status_.Merge(message);
        const auto& status = local_host_status_.values;
        privacy_.NoteHostDisplayOffFrame(status.value("privacy_virtual_frame", uint64_t{0}));
        SharedDxgiCursorState().SetExternalCursorHidden(status.value("cursor_owned", false));
        local_status_deadline_ = GetTickCount64() + 15000;
        if (pending_local_config_.is_null()) {
          if (local_host_status_.config_dirty) {
            const auto& config = status.at("config").get_ref<const std::string&>();
            const bool changed = config != config_center_->ExportSharedHostConfig();
            if (!changed || config_center_->ApplySharedHostConfig(config) == 0) {
              local_host_status_.config_dirty = false;
              if (changed) ApplySettingsFromConfig(false);
            }
          }
        }
        if (local_host_status_.controllers_dirty) {
          bool applied = true;
          const auto& controllers = status.at("controllers");
          if (!controllers.empty() && std::all_of(controllers.begin(), controllers.end(),
                  [](const auto& info) { return info.contains("host_info"); }))
            local_cursor_policy_ready_ = true;
          std::vector<std::string> removed;
          {
            std::lock_guard lock(local_host_state_mutex_);
            for (const auto& [id, _] : mirrored_controllers_)
              if (!controllers.contains(id)) removed.push_back(id);
          }
          for (const auto& id : removed) remove_mirror(id);
          for (const auto& [id, info] : controllers.items()) {
            if (!ensure_mirror(id, info.at("epoch"), info.value("connected_at", int64_t{0}),
                               info.value("remote_address", std::string{}))) {
              applied = false;
              continue;
            }
            if (info.contains("verified")) {
              std::lock_guard lock(controller_trust_mutex_);
              auto& trust = controller_trust_[id];
              trust.events = peer_events_.get();
              trust.verified = ReadDevice(info.at("verified"));
            }
            for (const char* field : {"host_info", "preview"}) {
              if (!info.contains(field)) continue;
              bool changed = false;
              {
                std::lock_guard lock(local_host_state_mutex_);
                auto& previous = local_controller_info_[id][field];
                changed = previous != info.at(field);
                previous = info.at(field);
              }
              if (changed) {
                const auto data = info.at(field).dump();
                deliver(id, control_data_label_, data.data(), data.size());
              }
            }
          }
          local_host_status_.controllers_dirty = !applied;
          if (applied) detached_mirror_history_.clear();
        }
        if (trusted_devices_ && local_host_status_.trusted_dirty) {
          std::vector<TrustedDevices::Device> current;
          for (const auto& item : status.at("trusted")) current.push_back(ReadDevice(item));
          trusted_devices_->Replace(current);
          local_host_status_.trusted_dirty = false;
        }
      } else if (op == "microphone_pcm") {
        const auto id = message.at("id").get<std::string>();
        {
          std::lock_guard lock(local_host_state_mutex_);
          const auto it = mirrored_controllers_.find(id);
          if (it == mirrored_controllers_.end() || it->second != message.at("epoch")) continue;
        }
        const auto request = message.at("request_id").get<uint32_t>();
        if (!request || GetTickCount64() - message.at("tick").get<uint64_t>() > 250) continue;
        const auto& data = message.at("bytes").get_binary();
        ReceiveMicrophoneAudio(id, peer_events_.get(), reinterpret_cast<const char*>(data.data()),
                               data.size(), request);
      } else if (op == "data") {
        const auto id = message.at("id").get<std::string>();
        if (!ensure_mirror(id, message.at("epoch"), message.value("connected_at", int64_t{0}),
                           message.value("remote_address", std::string{}))) continue;
        const auto stream = message.at("stream").get<std::string>();
        const auto& data = message.at("bytes").get_binary();
        deliver(id, stream, reinterpret_cast<const char*>(data.data()), data.size());
      } else if (op == "config_result") {
        if (!pending_local_config_.is_null() && message.at("request") == pending_local_config_.at("request")) {
          pending_local_config_ = Json{};
          local_host_status_.config_dirty = true;
        }
      } else if (op == "error") {
        error(message.at("message"));
      }
    } catch (const std::exception&) {
      LOG_WARN("Ignored malformed local host message");
    }
  }
  if (managed_host_frontend_ && !pending_local_config_.is_null() && !local_config_sent_)
    local_config_sent_ = local_host_->Send(pending_local_config_);
  if (managed_host_frontend_) {
    const auto now = GetTickCount64();
    if (!local_host_->Connected()) PollHostPresence(now);
    if (local_status_deadline_ && now >= local_status_deadline_) {
      local_status_deadline_ = 0;
      LOG_WARN("Persistent host status timed out; reattaching the user frontend");
      local_host_->Reconnect();
    }
    const bool hidden = SharedDxgiCursorState().LocalPrivacyCursorHidden();
    const bool requested = privacy_.Requested();
    if (requested || !config_center_->IsEnablePrivacyScreen()) local_cursor_policy_ready_ = true;
    if (local_cursor_hidden_sent_ != hidden ||
        (local_cursor_policy_ready_ && local_cursor_request_sent_ != requested)) {
      Json command{{"op", "privacy_cursor"}, {"hidden", hidden}};
      if (local_cursor_policy_ready_) command["requested"] = requested;
      if (local_host_->Send(command)) {
        local_cursor_hidden_sent_ = hidden;
        if (local_cursor_policy_ready_) local_cursor_request_sent_ = requested;
      }
    }
  }
  if (unattended_host_ && GetTickCount64() >= next_local_host_status_) {
    next_local_host_status_ = GetTickCount64() + 250;
    PublishLocalHostStatus();
    if (show_offline_warning_window_) {
      error(offline_warning_text_);
      show_offline_warning_window_ = false;
    }
  }
}
}  // namespace crossdesk
