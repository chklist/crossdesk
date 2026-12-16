#include "runtime/peer_event_handler.h"

#include <remote_action.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "device_controller.h"
#include "file_transfer.h"
#include "localization.h"
#include "platform.h"
#include "platform/video_renderer.h"
#include "rd_log.h"
#include "rendering/video_frame_diagnostics.h"
#include "runtime/gui_runtime.h"
#include "screen_capturer.h"

#if _WIN32
#include "interactive_state.h"
#include "service_host.h"
#endif

namespace crossdesk {
namespace {

#if defined(_WIN32)
constexpr HostPlatform kClientPlatform = HostPlatform::Windows;
#elif defined(__APPLE__)
constexpr HostPlatform kClientPlatform = HostPlatform::MacOS;
#elif defined(__OHOS__)
constexpr HostPlatform kClientPlatform = HostPlatform::HarmonyOS;
#elif (defined(__linux__) && !defined(__OHOS__))
constexpr HostPlatform kClientPlatform = HostPlatform::Linux;
#else
constexpr HostPlatform kClientPlatform = HostPlatform::Unknown;
#endif

}  // namespace

std::string PeerEventHandler::ConnectionKey(const char* id, size_t size) const {
  if (auto session = direct_.lock()) return session->key;
  return direct_bound_ ? std::string{} : std::string(id, size);
}

std::string PeerEventHandler::WireId(const std::string& key) const {
  if (auto session = direct_.lock()) return session->remote_id;
  return key;
}

std::string PeerEventHandler::HistoryControllerId(const std::string& remote_id) const {
  if (const auto session = direct_.lock();
      session && session->channel && lan::IsIpAddress(session->channel->remote_address)) {
    return lan::NormalizeAddress(session->channel->remote_address);
  }
#ifdef _WIN32
  if (owner_.managed_host_frontend_) {
    std::lock_guard lock(owner_.local_host_state_mutex_);
    if (const auto found = owner_.local_controller_info_.find(remote_id);
        found != owner_.local_controller_info_.end()) {
      const auto address = found->second.value("remote_address", std::string{});
      if (lan::IsIpAddress(address)) return lan::NormalizeAddress(address);
    }
  }
#endif
  return {};
}

void PeerEventHandler::RecordIncomingConnection(const std::string& remote_id, int64_t connected_at) {
  if (!incoming_history_) return;
  auto& history = owner_.controller_history_[remote_id];
  if (history.store) return;  // Already admitted, including a resumed Windows mirror.
  auto& record = history.record;
  record.controller_id = HistoryControllerId(remote_id);
  record.incoming_lan = true;
  record.remote_id = Thumbnail::IncomingRecordId(record.controller_id);
  if (record.remote_id.empty()) return;
  record.connected_at = connected_at;
  history.store = incoming_history_;
  history.generation = history.store->ClaimRecordGeneration(record.remote_id);
  owner_.QueueIncomingHistory(history);
}

bool PeerEventHandler::DataAllowed() const {
  if (!direct_bound_) return owner_.managed_host_frontend_;
  auto session = direct_.lock();
  return session && session->DataAllowed();
}

PeerEventHandler::PeerEventHandler(GuiRuntime& owner, std::shared_ptr<Thumbnail> incoming_history)
    : owner_(owner), incoming_history_(std::move(incoming_history)) {
  owner_.transfers_.Connected(this, "");
}

void PeerEventHandler::OnConnectionStatus(MiniRtcConnectionStatus status,
                                          const char* user_id, size_t size,
                                          void* context) {
  auto* handler = static_cast<PeerEventHandler*>(context);
  if (!handler) return;
  if (handler->direct_bound_) {
    auto callback = handler->EnterCallback();
    if (callback)
      if (auto session = handler->direct_.lock()) session->Status(status);
    return;
  }
  DispatchConnectionStatus(status, user_id, size, context);
}

void PeerEventHandler::DispatchConnectionStatus(MiniRtcConnectionStatus status,
                                                const char* user_id,
                                                const size_t user_id_size,
                                                void* user_data, int64_t connected_at) {
  auto* handler = static_cast<PeerEventHandler*>(user_data);
  if (!handler) return;
  auto callback = handler->EnterCallback();
  if (!callback) return;
  GuiRuntime* runtime = &handler->owner_;

  std::string remote_id = handler->ConnectionKey(user_id, user_id_size);
  const bool disconnected = status == MiniRtcConnectionStatus::MiniRtcConnectionDisconnected ||
                            status == MiniRtcConnectionStatus::MiniRtcConnectionFailed ||
                            status == MiniRtcConnectionStatus::MiniRtcConnectionClosed;
  if (status == MiniRtcConnectionStatus::MiniRtcConnectionConnected)
    runtime->transfers_.Connected(handler, remote_id);
  else if (disconnected)
    runtime->transfers_.Cancel(handler, remote_id);
  std::shared_ptr<GuiRuntime::RemoteSession> props;
  {
    std::shared_lock lock(runtime->remote_sessions_mutex_);
    auto it = runtime->remote_sessions_.find(remote_id);
    if (it != runtime->remote_sessions_.end()) {
      props = it->second;
    }
  }

  if (!props) {
    if (status == MiniRtcConnectionStatus::MiniRtcConnectionConnected) {
      if (!runtime->BeginControllerTrust(remote_id, handler)) return;
      if (connected_at <= 0) connected_at = std::time(nullptr);
      runtime->BeginDisplayResolutionStartup(remote_id, handler);
    } else {
      runtime->ForgetControllerTrust(remote_id, handler);
      std::lock_guard lock(runtime->display_resolution_commands_mutex_);
      std::erase_if(runtime->display_resolution_commands_, [&](const auto& request) {
        return request.remote_id == remote_id;
      });
      runtime->initial_display_resolutions_.erase(remote_id);
    }
#ifdef _WIN32
    if (runtime->unattended_host_) {
      std::lock_guard lock(runtime->local_host_state_mutex_);
      if (status == MiniRtcConnectionStatus::MiniRtcConnectionConnecting ||
          status == MiniRtcConnectionStatus::MiniRtcConnectionGathering) {
        // Keep early host info across negotiation callbacks. A new negotiation
        // for an admitted ID must discard the previous session's capabilities.
        auto& info = runtime->local_controller_info_[remote_id];
        if (info.contains("epoch")) info.clear();
      } else if (status == MiniRtcConnectionStatus::MiniRtcConnectionConnected) {
        auto& info = runtime->local_controller_info_[remote_id];
        if (!info.contains("epoch")) {
          info["epoch"] = ++runtime->next_controller_epoch_;
          info["connected_at"] = connected_at;
        }
      } else if (disconnected) {
        runtime->local_controller_info_.erase(remote_id);
      }
    }
#endif
  }

  if (props) {
    props->connection_status_.store(status);
    if (status != MiniRtcConnectionStatus::MiniRtcConnectionConnecting && status != MiniRtcConnectionStatus::MiniRtcConnectionGathering)
      props->connection_auth_.Complete();

    switch (status) {
      case MiniRtcConnectionStatus::MiniRtcConnectionConnected: {
        runtime->ResetRemoteServiceStatus(*props);
        {
          std::lock_guard lock(props->remote_cursor_state_mutex_);
          props->remote_cursor_state_ = {};
          props->remote_cursor_state_received_ = false;
          props->cursor_presentation_ = {};
        }
        {
          const auto msg = runtime->BuildHostInformation(true,
              runtime->remote_resolutions_.Get(props->device_preference_key_));
          const int ret =
              MiniRtcSendReliableDataFrame(props->peer_, msg.data(), msg.size(),
                                    runtime->control_data_label_.c_str());
          if (ret != 0) {
            LOG_WARN("Host information send failed, ret={}", ret);
          }
        }

        props->connection_established_ = true;
        props->was_connected_ = true;
        props->recent_connection_dirty_ = true;
        break;
      }
      case MiniRtcConnectionStatus::MiniRtcConnectionDisconnected:
      case MiniRtcConnectionStatus::MiniRtcConnectionFailed:
      case MiniRtcConnectionStatus::MiniRtcConnectionClosed: {
        runtime->keyboard_.ReleaseRemotePressedKeys(remote_id,
                                                    "connection_closed");
        props->connection_established_ = false;
        {
          std::lock_guard lock(props->remote_version_mutex_);
          props->remote_host_info_received_ = false;
          props->wayland_share_ended_ = false;
          props->relative_mouse_supported_ = false;
          props->remote_app_version_.clear();
          props->remote_platform_ = HostPlatform::Unknown;
          props->modifier_swap_ = {};
        }
        props->net_traffic_stats_.Reset();
        props->received_video_stats_.Reset();
        {
          std::lock_guard lock(props->gallery_frame_mutex_);
          props->gallery_video_latency_->Reset();
          props->gallery_frame_timing_ = {};
        }
        props->traversal_mode_ = MiniRtcTraversalMode::MiniRtcTraversalUnknown;
        props->enable_mouse_control_ = false;
        props->preview_subscription_supported_ = false;
        props->preview_resolution_supported_ = false;
        props->preview_fps15_supported_ = false;
        props->high_frame_rate_supported_ = false;
        props->preview_bandwidth_supported_ = false;
        props->preview_needs_sync_ = true;
        props->audio_allowed_ = false;
        props->microphone_supported_ = false;
        {
          std::lock_guard lock(props->microphone_reply_mutex_);
          props->microphone_request_id_ = 0;
          props->microphone_reply_.reset();
        }
        handler->ClipboardText().Forget(remote_id);
        {
          // Serialize revocation with the UI's connected-state check and focus restore.
          std::unique_lock lock(runtime->remote_sessions_mutex_);
          props->clipboard_focused_ = false;
        }
        runtime->ResetRemoteServiceStatus(*props);
        {
          std::lock_guard lock(props->video_settings_mutex_);
          props->confirmed_frame_rate_ = {};
          props->applied_video_settings_.accepted = false;
          props->video_settings_supported_ = false;
          props->video_settings_pending_ = false;
          props->video_settings_failed_ = false;
        }
        {
          std::lock_guard lock(props->display_resolution_mutex_);
          props->display_resolution_ = {};
        }
        {
          std::lock_guard lock(props->remote_cursor_state_mutex_);
          props->remote_cursor_state_ = {};
          props->remote_cursor_state_received_ = false;
          props->cursor_presentation_ = {};
        }

        std::shared_ptr<std::vector<unsigned char>> native_snapshot;
        int native_snapshot_width = 0;
        int native_snapshot_height = 0;
        bool needs_native_snapshot = false;
        {
          std::lock_guard<std::mutex> lock(props->video_frame_mutex_);
          needs_native_snapshot =
              !props->thumbnail_frame_ || props->thumbnail_frame_->empty();
        }
        if (needs_native_snapshot &&
            runtime->config_center_->IsSaveRemotePreviews()) {
          auto native_renderer = props->GetVideoRenderer();
          auto snapshot = std::make_shared<std::vector<unsigned char>>();
          if (native_renderer &&
              native_renderer->CopyLatestNv12(remote_id, snapshot.get(),
                                              &native_snapshot_width,
                                              &native_snapshot_height)) {
            native_snapshot = std::move(snapshot);
          }
        }
        {
          std::lock_guard<std::mutex> lock(props->video_frame_mutex_);
          LogVideoFrameDiagnostics(props->remote_id_, props->video_latency_->Reset());
          props->video_frame_timing_ = {};
          props->front_frame_.reset();
          props->back_frame_.reset();
          if (native_snapshot &&
              (!props->thumbnail_frame_ || props->thumbnail_frame_->empty())) {
            props->thumbnail_frame_ = std::move(native_snapshot);
            props->thumbnail_width_ = native_snapshot_width;
            props->thumbnail_height_ = native_snapshot_height;
          }
          props->video_width_ = 0;
          props->video_height_ = 0;
          props->video_size_ = 0;
          props->render_rect_dirty_ = true;
          props->stream_cleanup_pending_ = true;
        }
        auto native_renderer = props->GetVideoRenderer();
        if (native_renderer) {
          native_renderer->DiscardStream(remote_id);
        }
        runtime->NotifyVideoFrameReady(*props);

        if (status == MiniRtcConnectionStatus::MiniRtcConnectionClosed) {
          props->remote_close_pending_.store(true, std::memory_order_release);
        }

        break;
      }
      default:
        break;
    }
  } else {
    if (disconnected) {
      runtime->HandleServerControllerDisconnected(remote_id, "connection_closed");
      return;
    }
    {
      std::unique_lock lock(runtime->connection_status_mutex_);
      if (status == MiniRtcConnectionStatus::MiniRtcConnectionConnected) {
        const auto previous = runtime->connection_status_.find(remote_id);
        if (previous == runtime->connection_status_.end() || previous->second != status) {
          runtime->controller_connection_epochs_[remote_id] = ++runtime->next_controller_connection_epoch_;
          runtime->preview_subscriptions_.Remove(remote_id);
          handler->RecordIncomingConnection(remote_id, connected_at);
        }
        runtime->disconnect_lock_.Connected(remote_id);
        // Local privacy requires explicit desktop capability. Host info may
        // arrive before Connected; consume that saved capability here.
        const bool automatic_enable = runtime->privacy_sessions_.Connected(
            remote_id, runtime->config_center_->IsEnablePrivacyScreen());
        runtime->ApplyPrivacyAdmission(automatic_enable);
      }
      runtime->connection_status_[remote_id] = status;
      runtime->incoming_controllers_changed_ = true;
      if (status == MiniRtcConnectionStatus::MiniRtcConnectionConnected)
        runtime->remote_input_.Connect(remote_id);
#if _WIN32
      runtime->windows_rdp_handoff_connected_->store(std::any_of(
          runtime->connection_status_.begin(), runtime->connection_status_.end(),
          [](const auto& entry) { return entry.second == MiniRtcConnectionStatus::MiniRtcConnectionConnected; }),
          std::memory_order_relaxed);
#endif
      runtime->devices_.OnControllerConnectionsChanged(remote_id, handler->direct_);
    }

    if (status == MiniRtcConnectionStatus::MiniRtcConnectionConnected) {
#if _WIN32
      runtime->last_windows_service_status_tick_ = 0;
#endif
      if (!runtime->managed_host_frontend_ || handler->IsDirect())
        runtime->AnnounceHostCapabilities(remote_id);

      runtime->is_server_mode_ = true;
      runtime->devices_.StartSpeakerCapturer();
      runtime->remote_client_id_ = remote_id;
      if (!runtime->managed_host_frontend_ || handler->IsDirect())
        runtime->start_mouse_controller_ = true;
    }
  }
}

void PeerEventHandler::OnNetStatusReport(
    const char* /*client_id*/, size_t /*client_id_size*/, MiniRtcTraversalMode mode,
    const MiniRtcNetTrafficStats* net_traffic_stats, const char* user_id,
    const size_t user_id_size, void* user_data) {
  auto* handler = static_cast<PeerEventHandler*>(user_data);
  if (!handler) return;
  auto callback = handler->EnterCallback();
  if (!callback) return;
  GuiRuntime* runtime = &handler->owner_;

  std::string remote_id = handler->ConnectionKey(user_id, user_id_size);
  auto props = runtime->FindRemoteSession(remote_id);
  if (!props) {
    bool report_codecs = false;
    {
      std::shared_lock lock(runtime->connection_status_mutex_);
      const auto status = runtime->connection_status_.find(remote_id);
      report_codecs = runtime->codec_status_controllers_.count(remote_id) != 0 &&
          status != runtime->connection_status_.end() &&
          status->second == MiniRtcConnectionStatus::MiniRtcConnectionConnected;
    }
    if (net_traffic_stats && report_codecs) {
      RemoteAction action{};
      action.type = ControlType::video_codec_status;
      std::snprintf(action.vcs.encoder, sizeof(action.vcs.encoder), "%.*s",
                    static_cast<int>(sizeof(net_traffic_stats->video_encoder)),
                    net_traffic_stats->video_encoder);
      const auto message = action.to_json();
      // Report only to this controller, after releasing the status lock.
      runtime->SendControllerData(remote_id, message.data(), message.size(),
                                  runtime->control_data_label_.c_str());
    }
    return;
  }
  if (props->traversal_mode_ != mode) {
    props->net_traffic_stats_.ResetLatency();
    props->traversal_mode_ = mode;
    LOG_INFO("Net mode: [{}]", int(props->traversal_mode_.load()));
  }

  if (!net_traffic_stats) {
    return;
  }

  props->net_traffic_stats_.Store(*net_traffic_stats);
}
std::string GuiRuntime::BuildHostInformation(bool advertise_trust,
    const std::vector<DisplayResolutionPreference>& preferences) {
  auto action = MakeHostInformation(GetHostName(), devices_.host_display_list(),
      UserSessionFeaturesAvailable(), CROSSDESK_VERSION, kClientPlatform);
  action.display_resolutions = QueryHostDisplayResolutions();
  action.preferred_display_resolutions = preferences;
  action.i.supports_video_settings = true;
#ifndef __OHOS__
  action.i.supports_microphone = UserSessionFeaturesAvailable();
#endif
  action.i.supports_high_frame_rate = ScreenCapturer::kSupportsHighFrameRate;
  action.i.supports_video_codec_status = true;
  action.i.supports_text_input = devices_.SupportsTextInput();
  action.i.supports_native_touch = devices_.SupportsNativeTouch();
  action.i.wayland_share_ended = !advertise_trust && devices_.WaylandShareEnded();
  action.i.supports_relative_mouse = HostSupportsRelativeMouse();
  action.i.supports_deskhub_preview = true;
  action.i.supports_deskhub_resolution = true;
  action.i.supports_deskhub_fps15 = true;
  action.i.supports_deskhub_bandwidth = true;
  action.i.supports_file_browser = UserSessionFeaturesAvailable();
  action.i.supports_chunked_clipboard_text = UserSessionFeaturesAvailable();
  action.i.supports_clipboard_write_ack = clipboard_.SyncEnabled();
#ifdef _WIN32
  if (unattended_host_)
    action.i.supports_clipboard_write_ack = local_gui_ready_ && frontend_clipboard_sync_;
#endif
#ifndef __OHOS__
  action.i.supports_file_clipboard = UserSessionFeaturesAvailable();
  action.i.file_clipboard_version = action.i.supports_file_clipboard ? 2 : 0;
#endif
  for (std::size_t i = 0; i < action.i.display_num; ++i)
    LOG_INFO("Local display [{}:{}]", i + 1, action.i.display_list[i]);
  auto message = action.to_json();
  FreeRemoteAction(action);
  auto information = nlohmann::json::parse(message);
  // Older desktop builds advertise native directory RPC, but their Web
  // control router cannot carry it. Negotiate the Web route independently.
  information["host_info"]["supports_web_file_browser"] = UserSessionFeaturesAvailable();
  if (advertise_trust) information["device_trust_version"] = 1;
  return information.dump();
}

void GuiRuntime::AnnounceHostCapabilities(const std::string& id) {
  const auto message = BuildHostInformation();
  const int ret = SendControllerData(id, message.data(), message.size(), control_data_label_.c_str());
  if (ret != 0) LOG_WARN("Host information send failed, ret={}", ret);
}

}  // namespace crossdesk
