#include <algorithm>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "localization.h"
#include "platform/video_renderer.h"
#include "rd_log.h"
#include "rendering/video_frame_diagnostics.h"
#include "screen_lock.h"
#include "runtime/gui_runtime.h"
#ifdef _WIN32
#include "service_host.h"
#endif

namespace crossdesk {

bool GuiRuntime::HasActiveSession() {
  if (lan_ && !lan_->Quiescent()) return true;
  {
    std::shared_lock lock(remote_sessions_mutex_);
    if (std::any_of(remote_sessions_.begin(), remote_sessions_.end(), [](const auto& entry) {
          return entry.second->was_connected_ && !entry.second->closing_;
        })) return true;
  }
  std::shared_lock lock(connection_status_mutex_);
  return std::any_of(connection_status_.begin(), connection_status_.end(),
                     [](const auto& entry) {
                       return entry.second == MiniRtcConnectionStatus::MiniRtcConnectionConnecting ||
                              entry.second == MiniRtcConnectionStatus::MiniRtcConnectionConnected;
                     });
}

void GuiRuntime::MuteRemoteAudio(const std::shared_ptr<RemoteSession>& props) {
  if (!props) return;
  std::lock_guard delivery_lock(audio_delivery_mutex_);
  props->audio_capture_button_pressed_ = false;
  props->audio_allowed_ = false;
  devices_.ClearAudio(props->remote_id_);
  props->preview_needs_sync_ = true;
}

void GuiRuntime::UnmuteRemoteAudio(const std::shared_ptr<RemoteSession>& props) {
  if (!props || props->closing_) return;
  props->audio_capture_button_pressed_ = true;
  props->preview_needs_sync_ = true;
  RemoteAction action{};
  action.type = ControlType::audio_capture;
  action.a = true;
  const auto message = action.to_json();
  MiniRtcSendReliableDataFrame(props->peer_, message.data(), message.size(),
                        props->control_data_label_.c_str());
}

void GuiRuntime::HandleServerControllerDisconnected(
    const std::string& remote_id, const char* reason) {
  if (auto events = ControllerEvents(remote_id)) {
    events->ClipboardText().Forget(remote_id);
    transfers_.Cancel(events.get(), remote_id);
  }
  {
    std::lock_guard lock(display_resolution_commands_mutex_);
    initial_display_resolutions_.erase(remote_id);
  }

  bool has_connected_controller = false;
  std::string remaining_controller_id;
  {
    std::unique_lock lock(connection_status_mutex_);
    connection_status_.erase(remote_id);
    controller_connection_epochs_.erase(remote_id);
    incoming_controllers_changed_ = true;
    preview_subscriptions_.Remove(remote_id);
    disconnect_lock_.Disconnected(remote_id,
        config_center_->IsLockOnDisconnect() && !managed_host_frontend_);
    remote_input_.Disconnect(remote_id);
    devices_.OnControllerConnectionsChanged(remote_id);
    connection_host_names_.erase(remote_id);
    controller_history_.erase(remote_id);
    codec_status_controllers_.erase(remote_id);
    privacy_sessions_.Disconnected(remote_id);
    for (const auto& [id, status] : connection_status_) {
      if (status != MiniRtcConnectionStatus::MiniRtcConnectionConnected) {
        continue;
      }
      has_connected_controller = true;
      if (remaining_controller_id.empty()) {
        remaining_controller_id = id;
      }
    }
#if _WIN32
    windows_rdp_handoff_connected_->store(has_connected_controller,
                                          std::memory_order_relaxed);
#endif
    if (!has_connected_controller) {
      ++display_resolution_epoch_;
      privacy_.Disconnected();
      if (managed_host_frontend_) privacy_.CaptureChanged(false);
    }
  }
  clipboard_.ForgetWeb(remote_id);
  ReleaseIncomingMicrophone(remote_id);
  if (has_connected_controller) {
    remote_client_id_ = remaining_controller_id;
    return;
  }

  LOG_INFO("Last remote controller disconnected; recovering privacy, reason={}",
           reason ? reason : "unknown");
  is_server_mode_ = false;
  // Direct callbacks are drained by the session manager off the UI thread.
  if (remote_id.starts_with("lan/"))
    devices_.StopIdleSpeakerCapturer();
  else
    devices_.StopSpeakerCapturer();
  start_mouse_controller_ = false;
  remote_client_id_.clear();
  audio_capture_ = false;
}

void GuiRuntime::HandleScreenLock() {
  std::unique_lock lock(connection_status_mutex_);
  if (!disconnect_lock_.TakeRequest(config_center_->IsLockOnDisconnect()))
    return;
  RestoreHostDisplayResolutions(true);
#if defined(_WIN32) || defined(__APPLE__) || (defined(__linux__) && !defined(__OHOS__))
  if (LockScreen()) LOG_INFO("Requested screen lock after last controller disconnected");
#endif
}

void GuiRuntime::CloseRemoteSession(std::shared_ptr<RemoteSession> props) {
  if (!props) return;
  if (microphone_target_ == props) StopMicrophone();
  if (props->lan_session_ && !props->lan_session_->closing) {
    if (lan_) lan_->Close(props->lan_session_);
    return;
  }
  if (props->closing_.exchange(true)) return;
  MuteRemoteAudio(props);
  if (props->peer_events_) {
    props->peer_events_->StopAccepting();
    transfers_.Cancel(props->peer_events_.get());
  }
  props->connection_established_ = false;
  props->streaming_ = false;
  props->connection_status_.store(MiniRtcConnectionStatus::MiniRtcConnectionClosed);
  std::shared_ptr<std::vector<unsigned char>> frame_snapshot;
  int video_width = 0;
  int video_height = 0;
  const bool save_preview = config_center_->IsSaveRemotePreviews();
  if (save_preview) {
    std::lock_guard<std::mutex> lock(props->video_frame_mutex_);
    frame_snapshot = props->front_frame_;
    video_width = props->video_width_;
    video_height = props->video_height_;
    if ((!frame_snapshot || frame_snapshot->empty()) &&
        props->thumbnail_frame_ && !props->thumbnail_frame_->empty()) {
      frame_snapshot = props->thumbnail_frame_;
      video_width = props->thumbnail_width_;
      video_height = props->thumbnail_height_;
    }
  }
  auto native_renderer = props->GetVideoRenderer();
  if (save_preview && (!frame_snapshot || frame_snapshot->empty()) &&
      native_renderer) {
    auto native_snapshot = std::make_shared<std::vector<unsigned char>>();
    if (native_renderer->CopyLatestNv12(props->remote_id_,
                                        native_snapshot.get(), &video_width,
                                        &video_height)) {
      frame_snapshot = std::move(native_snapshot);
    }
  }

  if (native_renderer) {
    native_renderer->DiscardStream(props->remote_id_);
    NotifyVideoFrameReady(*props);
  }

  {
    std::unique_lock lock(remote_sessions_mutex_);
    props->peer_ = nullptr;
  }
  HostPlatform platform;
  {
    std::lock_guard lock(props->remote_version_mutex_);
    platform = props->recent_platform_;
  }
  const auto queued_at = std::chrono::steady_clock::now();
  session_cleanup_tasks_[props->remote_id_] = session_cleanup_queue_.PostTask(
      [props, frame_snapshot, video_width, video_height, platform,
       thumbnail = props->history_store_, queued_at]() mutable {
        if (props->peer_events_) props->peer_events_->Deactivate();
        if (thumbnail && props->was_connected_) {
          const char* nv12 = frame_snapshot && !frame_snapshot->empty()
              ? reinterpret_cast<const char*>(frame_snapshot->data()) : nullptr;
          const auto direct = props->lan_session_;
          if (direct) {
            const Thumbnail::LanTarget target{direct->target.address,
                                              direct->target.port,
                                              direct->channel->peer_fingerprint};
            const auto& record_id = props->DeviceRecordId();
            if (thumbnail->SaveToThumbnail(
                    nv12, video_width, video_height, record_id,
                    props->remote_host_name_,
                    props->remember_password_ ? props->remote_password_ : "",
                    platform, &target, props->history_generation_) != 0) {
              LOG_ERROR("Failed to save recent connection");
            }
          }
        }
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - queued_at).count();
        LOG_INFO("Session cleanup completed in {} ms", elapsed);
      });
}

void GuiRuntime::CloseServerController(const std::string& remote_id) {
  std::shared_ptr<lan::Session> session;
  {
    std::shared_lock lock(remote_sessions_mutex_);
    if (auto it = lan_controllers_.find(remote_id); it != lan_controllers_.end())
      session = it->second.session;
  }
  if (session && lan_) {
    lan_->Close(session);
    return;
  }
#ifdef _WIN32
  if (managed_host_frontend_ && peer_ && !remote_id.empty() &&
      !controller_cleanup_tasks_.count(remote_id)) {
    controller_cleanup_tasks_[remote_id] = session_cleanup_queue_.PostTask(
        [peer = peer_, remote_id] {
          if (PeerDisconnectPeerConnection(peer, "", remote_id.c_str()) != 0) {
            LOG_WARN("Could not queue controller disconnect notification");
          }
        });
  }
#endif
}

void GuiRuntime::CloseConnectionPeer() {
  if (!peer_) return;
  {
    std::lock_guard lock(controller_trust_mutex_);
    std::erase_if(controller_trust_, [this](const auto& item) {
      return item.second.events == peer_events_.get();
    });
  }
  if (peer_events_) {
    peer_events_->StopAccepting();
    transfers_.Cancel(peer_events_.get());
  }
  std::vector<std::string> controllers;
  {
    std::shared_lock lock(connection_status_mutex_);
    for (const auto& [id, status] : connection_status_)
      controllers.push_back(id);
  }
  for (const auto& id : controllers)
    HandleServerControllerDisconnected(id, "peer_closed");
#ifdef _WIN32
  {
    std::lock_guard lock(local_host_state_mutex_);
    mirrored_controllers_.clear();
    detached_mirror_history_.clear();
    local_controller_info_.clear();
    local_host_status_.controllers_dirty = true;
  }
#endif
  MiniRtcPeerPtr* peer;
  {
    std::unique_lock lock(remote_sessions_mutex_);
    peer = std::exchange(peer_, nullptr);
  }
  for (auto& [id, task] : controller_cleanup_tasks_) {
    if (task.valid()) task.get();
  }
  controller_cleanup_tasks_.clear();
  if (peer_events_) peer_events_->Deactivate();
  UnbindLocalPeer(peer);
  MiniRtcDestroyPeer(&peer);
}

void GuiRuntime::CloseAllRemoteSessions() {
  CloseConnectionPeer();
  std::vector<std::shared_ptr<RemoteSession>> sessions;
  {
    std::shared_lock lock(remote_sessions_mutex_);
    for (const auto& [id, props] : remote_sessions_) sessions.push_back(props);
  }
  for (const auto& props : sessions) CloseRemoteSession(props);
  {
    std::unique_lock lock(remote_sessions_mutex_);
    remote_sessions_.clear();
  }
}

void GuiRuntime::HandleSessionCleanup() {
  transfers_.Poll();
  auto completed = [](auto& task) {
    if (!task.valid() || task.wait_for(std::chrono::seconds(0)) !=
                             std::future_status::ready) return false;
    try {
      task.get();
    } catch (const std::exception& error) {
      LOG_ERROR("Connection cleanup failed: {}", error.what());
    }
    task = {};
    return true;
  };
  for (auto it = controller_cleanup_tasks_.begin();
       it != controller_cleanup_tasks_.end();) {
    if (completed(it->second)) it = controller_cleanup_tasks_.erase(it);
    else ++it;
  }
  for (auto it = session_cleanup_tasks_.begin();
       it != session_cleanup_tasks_.end();) {
    if (it->second.wait_for(std::chrono::seconds(0)) !=
        std::future_status::ready) {
      ++it;
      continue;
    }
    try {
      it->second.get();
    } catch (const std::exception& error) {
      LOG_ERROR("Session cleanup failed");
      LOG_DEBUG("Session cleanup failed for [{}]: {}", it->first, error.what());
    }
    it = session_cleanup_tasks_.erase(it);
    reload_recent_connections_ = true;
    recent_connection_image_save_time_ = 0;
  }
}

void GuiRuntime::WaitForSessionCleanup() {
  auto drain = [](auto& task) {
    if (!task.valid()) return;
    try {
      task.get();
    } catch (const std::exception& error) {
      LOG_ERROR("Connection cleanup failed: {}", error.what());
    }
  };
  for (auto& [id, task] : controller_cleanup_tasks_) drain(task);
  controller_cleanup_tasks_.clear();
  for (auto& [id, task] : session_cleanup_tasks_) {
    try {
      task.get();
    } catch (const std::exception& error) {
      LOG_ERROR("Session cleanup failed");
      LOG_DEBUG("Session cleanup failed for [{}]: {}", id, error.what());
    }
  }
  session_cleanup_tasks_.clear();
}

void GuiRuntime::ResetRemoteSessionResources(
    std::shared_ptr<RemoteSession> props) {
  props->net_traffic_stats_.Reset();
  props->received_video_stats_.Reset();
  {
    std::lock_guard lock(props->gallery_frame_mutex_);
    props->gallery_video_latency_->Reset();
    props->gallery_frame_timing_ = {};
  }
  {
    std::lock_guard<std::mutex> lock(props->video_frame_mutex_);
    LogVideoFrameDiagnostics(props->remote_id_, props->video_latency_->Reset());
    props->video_frame_timing_ = {};
    props->front_frame_.reset();
    props->back_frame_.reset();
    props->thumbnail_frame_.reset();
    props->thumbnail_width_ = 0;
    props->thumbnail_height_ = 0;
    props->background_snapshot_time_ = {};
    props->video_width_ = 0;
    props->video_height_ = 0;
    props->video_size_ = 0;
    props->render_rect_dirty_ = true;
    props->stream_cleanup_pending_ = false;
  }
  {
    std::lock_guard<std::mutex> lock(props->remote_cursor_state_mutex_);
    props->remote_cursor_state_ = {};
    props->remote_cursor_state_received_ = false;
    props->cursor_presentation_ = {};
  }
}

std::shared_ptr<GuiRuntime::RemoteSession> GuiRuntime::FindRemoteSession(
    const std::string& remote_id) {
  if (remote_id.empty()) {
    return nullptr;
  }

  std::shared_lock lock(remote_sessions_mutex_);
  auto it = remote_sessions_.find(remote_id);
  if (it == remote_sessions_.end()) {
    if (remote_id.rfind("lan-", 0) == 0)
      for (const auto& [_, props] : remote_sessions_)
        if (!props->closing_ && props->lan_record_id_ == remote_id)
          return props;
    return nullptr;
  }
  return it->second;
}

}  // namespace crossdesk
