/*
 * @Author: DI JUNKUN
 * @Date: 2024-05-29
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _CONFIG_CENTER_H_
#define _CONFIG_CENTER_H_

#include <minirtc.h>

#include <atomic>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <string>
#include <vector>

#include "privacy/privacy_screen_mode.h"

namespace crossdesk {

class ConfigCenter {
 public:
  enum class LANGUAGE {
    CHINESE = 0, ENGLISH = 1, RUSSIAN = 2, TRADITIONAL_CHINESE = 3,
    JAPANESE = 4, KOREAN = 5, GERMAN = 6, FRENCH = 7, SPANISH = 8,
    BRAZILIAN_PORTUGUESE = 9, TURKISH = 10, HEBREW = 11, SYSTEM = 12
  };
  // config.ini and numeric console commands reserve 10 for "follow system".
  static constexpr int kSystemLanguageSetting = 10;
  static LANGUAGE LanguageFromSetting(long value);
  static int LanguageSettingValue(LANGUAGE language);
  enum class VIDEO_ENCODE_FORMAT { H264_H265 = 0, AV1 = 1 };

 public:
  enum class LoadMode { RepairFile, ReadOnly };
  explicit ConfigCenter(const std::string& config_path = "config.ini",
                        LoadMode mode = LoadMode::RepairFile);
  ~ConfigCenter();

  struct StreamWindowSize {
    int width;
    int height;
    bool operator==(const StreamWindowSize& other) const {
      return width == other.width && height == other.height;
    }
  };

  // write config
  int SetLanguage(LANGUAGE language);
  int SetDesktopRealtimeRateControl(bool enabled);
  int SetVideoEncodeFormat(VIDEO_ENCODE_FORMAT video_encode_format);
#if defined(__APPLE__) || (defined(__linux__) && !defined(__OHOS__))
  bool MigrateAutostart();
  static bool MigrateAutostartFromFile(const std::string& config_path,
                                       bool client_running);
#endif
  int SetAutostart(bool enabled);
  int SetDaemon(bool enable_daemon);
  int SetPrivacyScreen(bool enable_privacy_screen);
  int SetPrivacyLocalUnlock(bool allowed);
  int SetPrivacyScreenMode(PrivacyScreenMode mode);
#ifdef __APPLE__
  int SetAutoVirtualDisplay(bool enabled);
  bool IsAutoVirtualDisplay() const { return auto_virtual_display_.load(); }
#endif
  int SetMuteLocalAudio(bool enabled);
  bool IsMuteLocalAudio() const { return mute_local_audio_.load(); }
#ifdef _WIN32
  int SetCaptureAllAudioOutputs(bool enabled);
  bool IsCaptureAllAudioOutputsEnabled() const { return capture_all_audio_outputs_.load(); }
#endif
  int SetLockOnDisconnect(bool enabled);
  int SetTrustedDevicesOnly(bool enabled);
  int SetSaveRemotePreviews(bool enabled);
  int SetPauseVideoWhenMinimized(bool enabled);
  int SetClipboardSyncEnabled(bool enabled);
  int SetDeviceClipboardSyncEnabled(const std::string& device, bool enabled);
  int SetSwapMacosCtrlCmd(bool enabled);
  int SetInputSensitivity(const std::string& device, int mouse_percent, int wheel_percent);
  int SetStreamWindowSize(const std::string& device, StreamWindowSize size);
  int SetPortableServicePromptSuppressed(bool suppressed);
  int SetLastPresentedRelease(const std::string& version);
  int SetFileTransferSavePath(const std::string& path);

  // read config

  LANGUAGE GetLanguage() const;
  VIDEO_ENCODE_FORMAT GetVideoEncodeFormat() const;
  MiniRtcVideoCodec GetPreferredVideoCodec() const;
  bool IsDesktopRealtimeRateControlEnabled() const { return desktop_realtime_rate_control_.load(); }
  MiniRtcDesktopEncodingMode GetDesktopEncodingMode() const {
    return IsDesktopRealtimeRateControlEnabled() ? MiniRtcDesktopEncodingMode::LowLoad
                                                : MiniRtcDesktopEncodingMode::EncoderDefault;
  }
  int GetDirectStartBitrateBps() const;
  struct StartingBitrateCorrection {
    std::string key;
    std::string entered;
    int fallback_bps;
  };
  std::vector<StartingBitrateCorrection> TakeInvalidStartingBitrates();
  bool IsReceiverPaddingProbingDisabled() const;
  bool IsEnableSrtp() const;
  bool IsEnableAutostart() const;
  bool IsEnableDaemon() const;
  bool IsEnablePrivacyScreen() const;
  bool IsPrivacyLocalUnlockAllowed() const;
  PrivacyScreenMode GetPrivacyScreenMode() const { return privacy_screen_mode_.load(); }
  bool IsLockOnDisconnect() const;
  bool IsTrustedDevicesOnly() const;
  bool IsSaveRemotePreviews() const;
  bool IsPauseVideoWhenMinimized() const;
  bool IsClipboardSyncEnabled() const { return clipboard_sync_enabled_.load(); }
  bool IsDeviceClipboardSyncEnabled(const std::string& device) const;
  bool IsSwapMacosCtrlCmd() const { return swap_macos_ctrl_cmd_.load(); }
  int GetMouseSensitivityPercent() const { return mouse_sensitivity_percent_.load(); }
  int GetWheelSensitivityPercent(const std::string& device) const;
  std::optional<StreamWindowSize> GetStreamWindowSize(const std::string& device) const;
  bool IsPortableServicePromptSuppressed() const;
  std::string GetLastPresentedRelease() const;
  std::string GetFileTransferSavePath() const;

  int Load(LoadMode mode = LoadMode::RepairFile);
  int Save();
  // Only connection/admission preferences cross into the SYSTEM host profile.
  std::string ExportSharedHostConfig() const;
  int ApplySharedHostConfig(const std::string& contents,
                            bool* save_failed = nullptr);

 private:
  int CommitIni(bool warn_only = false);
  int StoreValues(std::initializer_list<std::pair<const char*, std::string>> values);
  mutable std::mutex file_path_mutex_;
  std::string config_path_;
  struct IniStorage;
  std::unique_ptr<IniStorage> ini_;
  const char* section_ = "Settings";

  LANGUAGE language_ = LANGUAGE::SYSTEM;
  std::atomic<bool> desktop_realtime_rate_control_{false};
  VIDEO_ENCODE_FORMAT video_encode_format_ = VIDEO_ENCODE_FORMAT::H264_H265;
  static constexpr int kDefaultDirectStartBitrateBps = 15'000'000;
  int direct_start_bitrate_bps_ = kDefaultDirectStartBitrateBps;
  static constexpr bool kDefaultDisableReceiverPaddingProbing = true;
  bool disable_receiver_padding_probing_ = kDefaultDisableReceiverPaddingProbing;
  bool enable_autostart_ = false;
  bool enable_daemon_ = false;
  std::atomic<bool> enable_privacy_screen_{false};
  std::atomic<bool> privacy_local_unlock_allowed_{true};
  std::atomic<PrivacyScreenMode> privacy_screen_mode_{kDefaultPrivacyScreenMode};
#ifdef __APPLE__
  std::atomic<bool> auto_virtual_display_{true};
#endif
  std::atomic<bool> mute_local_audio_{false};
#ifdef _WIN32
  std::atomic<bool> capture_all_audio_outputs_{false};
#endif
  std::atomic<bool> lock_on_disconnect_{false};
  std::atomic<bool> trusted_devices_only_{false};
  std::atomic<bool> save_remote_previews_{true};
  std::atomic<bool> pause_video_when_minimized_{true};
  std::atomic<bool> clipboard_sync_enabled_{true};
  std::atomic<bool> swap_macos_ctrl_cmd_{false};
  std::atomic<int> mouse_sensitivity_percent_{100};
  int legacy_wheel_sensitivity_percent_ = 100;
  std::map<std::string, int> device_wheel_sensitivity_;
  bool portable_service_prompt_suppressed_ = false;
  std::string last_presented_release_;
  std::string file_transfer_save_path_ = "";
};
}  // namespace crossdesk
#endif
