#include "crossdesk_ui.h"
#include "application/window_presentation.h"
#include "fa_solid_900.h"
#include "features/gallery/gallery_window_state.h"
#include "ui/ui_localization.h"

#include <slint-platform.h>

#include <algorithm>
#include <cassert>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

// Set the CROSSDESK_*_UI_SNAPSHOT variables while using Slint's software
// renderer to export deterministic active and inactive visual-check images.
bool WriteWindowSnapshot(const slint::Window &window, const char *path) {
  const auto snapshot = window.take_snapshot();
  if (!snapshot) {
    return false;
  }

  std::ofstream output(path, std::ios::binary);
  output << "P6\n"
         << snapshot->width() << ' ' << snapshot->height() << "\n255\n";
  for (const auto &pixel : *snapshot) {
    output.put(static_cast<char>(pixel.r));
    output.put(static_cast<char>(pixel.g));
    output.put(static_cast<char>(pixel.b));
  }
  return output.good();
}

bool RegisterFontAwesome(slint::Window &window) {
  return !window.window_handle()
              .register_font_from_data(fa_solid_900_ttf,
                                       fa_solid_900_ttf_len)
              .has_value();
}

struct CaptureOptions {
  bool enabled = false;
  std::string page;
  int language = 0;
  std::string snapshot_path;
  std::string demo_assets_path;
};

// Compatibility entry point for the former application-level debug capture
// mode. CROSSDESK_UI_CAPTURE keeps the interactive workflow, while
// CROSSDESK_UI_CAPTURE_SNAPSHOT writes a deterministic PPM and exits so every
// page can be exercised in automation. The legacy /tmp overrides still win.
std::string ReadFirstLine(const char *path) {
  std::ifstream input(path);
  std::string value;
  std::getline(input, value);
  return value;
}

CaptureOptions LoadCaptureOptions() {
  CaptureOptions options;
  if (const char *capture = std::getenv("CROSSDESK_UI_CAPTURE")) {
    options.enabled = std::string_view(capture) != "0";
  }
  if (!options.enabled) {
    return options;
  }

  if (const char *page = std::getenv("CROSSDESK_UI_CAPTURE_PAGE")) {
    options.page = page;
  }
  if (const std::string page_override =
          ReadFirstLine("/tmp/crossdesk-ui-capture-page");
      !page_override.empty()) {
    options.page = page_override;
  }

  std::string language_value =
      ReadFirstLine("/tmp/crossdesk-ui-capture-language");
  if (language_value.empty()) {
    if (const char *language =
            std::getenv("CROSSDESK_UI_CAPTURE_LANGUAGE")) {
      language_value = language;
    }
  }
  if (!language_value.empty()) {
    int language = 0;
    const auto [end, error] = std::from_chars(
        language_value.data(), language_value.data() + language_value.size(),
        language);
    if (error == std::errc{} &&
        end == language_value.data() + language_value.size()) {
      options.language =
          crossdesk::localization::detail::ClampLanguageIndex(language);
    }
  }
  if (const char *snapshot =
          std::getenv("CROSSDESK_UI_CAPTURE_SNAPSHOT")) {
    options.snapshot_path = snapshot;
  }
  if (const char *assets = std::getenv("CROSSDESK_UI_CAPTURE_DEMO_ASSETS")) {
    options.demo_assets_path = assets;
  }
  return options;
}

// Opt-in documentation data, separate from the smoke test's baseline state.
// The images are public page captures, never a user's cached remote desktops.
bool ConfigureDocumentationDemo(
    const slint::ComponentHandle<crossdesk::ui::MainWindow> &window,
    const CaptureOptions &options) {
  if (options.demo_assets_path.empty()) {
    return true;
  }
  struct DemoDevice {
    const char *id;
    const char *name;
    const char *thumbnail;
  };
  const DemoDevice devices[] = {
      {"987654321", "Dev Workstation", "fixtures/source.png"},
      {"246813579", "Office PC", "fixtures/website.png"},
      {"135792468", "Home Laptop", "web-client.png"},
      {"864209753", "Studio Mac", "fixtures/source.png"},
      {"753198642", "Build Server", "fixtures/website.png"},
      {"642087531", "Test Device", "web-client.png"},
  };
  std::vector<crossdesk::ui::RecentConnection> connections;
  for (const auto &device : devices) {
    if (connections.size() == 3 && options.page != "main-recent-overflow" &&
        options.page != "main-recent-scrolled") {
      break;
    }
    const std::string path = options.demo_assets_path + "/" + device.thumbnail;
    const auto thumbnail =
        slint::Image::load_from_path(slint::SharedString(path.c_str()));
    if (thumbnail.size().width == 0 || thumbnail.size().height == 0) {
      std::cerr << "Missing documentation thumbnail: " << path << '\n';
      return false;
    }
    crossdesk::ui::RecentConnection connection{};
    connection.remote_id = device.id;
    connection.display_name = device.name;
    connection.host_name = device.name;
    connection.online = true;
    connection.thumbnail = thumbnail;
    connection.has_thumbnail = true;
    connections.emplace_back(std::move(connection));
  }
  window->set_recent_connections(
      std::make_shared<slint::VectorModel<crossdesk::ui::RecentConnection>>(
          std::move(connections)));
  window->set_lan_listening(true);
#if defined(_WIN32) || defined(__APPLE__) || defined(__linux__)
  window->set_privacy_setting_available(true);
#endif
  if (options.page == "about") {
    window->set_current_version("v1.5.2");
  }
  return true;
}

bool HasNonEmptyEnvironmentVariable(const char *name) {
  const char *value = std::getenv(name);
  return value != nullptr && value[0] != '\0';
}

void ResetMainCaptureState(
    const slint::ComponentHandle<crossdesk::ui::MainWindow> &window) {
  window->set_settings_open(false);
  window->set_about_open(false);
  window->set_reset_password_open(false);
  window->set_reset_password_invalid(false);
  window->set_new_password_input("");
  window->set_alias_open(false);
  window->set_alias_input("");
  window->set_rename_group_open(false);
  window->set_rename_group_target("");
  window->set_rename_group_input("");
  window->set_rename_group_error("");
  window->set_delete_open(false);
  window->set_offline_warning("");
  window->set_connection_dialog_open(false);
  window->set_connection_status_text("");
  window->set_connection_pending(false);
  window->set_connection_password_required(false);
  window->set_connection_validating(false);
  window->set_lan_open(false);
  window->set_lan_access_password("");
  window->set_permission_dialog_open(false);
  window->set_screen_recording_granted(true);
  window->set_accessibility_granted(true);
  window->set_wayland_notice_open(false);
  window->set_settings_session_active(false);
  window->set_portable_service_settings_visible(false);
  window->set_portable_service_dialog_open(false);
  window->set_portable_service_suppressed_notice_open(false);
}

void ConfigureMainCapturePage(
    const slint::ComponentHandle<crossdesk::ui::MainWindow> &window,
    const CaptureOptions &options) {
  const int language = crossdesk::ui_localization::ApplyMainWindowStrings(
      window, options.language);
  crossdesk::ui_localization::ApplyStreamWindowStrings(window, language);
  window->set_language_index(language);
  ResetMainCaptureState(window);

#if _WIN32
  window->set_custom_titlebar(false);
  window->set_wayland_titlebar(false);
#if CROSSDESK_PORTABLE
  window->set_portable_service_settings_visible(true);
#endif
#elif defined(__linux__)
  const bool has_x11 = HasNonEmptyEnvironmentVariable("DISPLAY");
  const bool use_xwayland =
      has_x11 && HasNonEmptyEnvironmentVariable("WAYLAND_DISPLAY");
  window->set_custom_titlebar(has_x11);
  window->set_wayland_titlebar(use_xwayland);
#else
  window->set_custom_titlebar(false);
  window->set_wayland_titlebar(false);
#endif

  if (options.page == "settings" || options.page == "settings-scroll-hover" ||
      options.page == "settings-scrolled" || options.page == "settings-scroll-drag") {
    window->set_settings_open(true);
  } else if (options.page == "settings-deskhub" ||
             options.page == "settings-deskhub-error") {
    window->set_settings_open(true);
    window->set_settings_tab(1);
    if (options.page == "settings-deskhub-error") {
      window->set_gallery_settings_error(
          window->global<crossdesk::ui::GalleryStrings>().invoke_tr(
              "无法保存设置，请重试。", "Unable to save settings. Please try again.",
              "Не удалось сохранить настройки. Повторите попытку."));
    }
  } else if (options.page == "about") {
    window->set_current_version("v1.3.5-1-20260924");
    window->set_about_open(true);
  } else if (options.page == "reset-password") {
    window->set_reset_password_open(true);
  } else if (options.page == "reset-password-invalid") {
    window->set_reset_password_open(true);
    window->set_reset_password_invalid(true);
    window->set_new_password_input("123");
  } else if (options.page == "alias") {
    window->set_alias_input("Office workstation");
    window->set_alias_open(true);
  } else if (options.page == "delete") {
    window->set_delete_open(true);
  } else if (options.page == "offline") {
    window->set_offline_warning(crossdesk::ui_localization::Text(
        crossdesk::localization::device_offline[language]));
  } else if (options.page == "connection") {
    window->set_connection_status_text(crossdesk::ui_localization::Text(
        crossdesk::localization::p2p_connecting[language]));
    window->set_connection_pending(true);
    window->set_connection_dialog_open(true);
  } else if (options.page == "connection-password") {
    window->set_connection_status_text(crossdesk::ui_localization::Text(
        crossdesk::localization::reinput_password[language]));
    window->set_connection_password_required(true);
    window->set_connection_dialog_open(true);
  } else if (options.page == "service") {
    window->set_portable_service_settings_visible(true);
    window->set_portable_service_dialog_open(true);
  } else if (options.page == "service-notice") {
    window->set_portable_service_settings_visible(true);
    window->set_portable_service_suppressed_notice_open(true);
  } else if (options.page == "permission") {
    window->set_permission_dialog_open(true);
    window->set_screen_recording_granted(false);
    window->set_accessibility_granted(false);
  } else if (options.page == "wayland-notice") {
    window->set_wayland_notice_open(true);
  }
}

slint::Image CreateStreamPreviewImage() {
  constexpr int preview_width = 640;
  constexpr int preview_height = 360;
  slint::SharedPixelBuffer<slint::Rgb8Pixel> pixels(preview_width,
                                                    preview_height);
  auto *data = reinterpret_cast<uint8_t *>(pixels.begin());
  for (int y = 0; y < preview_height; ++y) {
    for (int x = 0; x < preview_width; ++x) {
      const bool border = x < 8 || y < 8 || x >= preview_width - 8 ||
                          y >= preview_height - 8;
      const size_t offset = (static_cast<size_t>(y) * preview_width + x) * 3;
      data[offset] =
          border ? 240 : static_cast<uint8_t>(35 + 150 * x / preview_width);
      data[offset + 1] =
          border ? 70 : static_cast<uint8_t>(35 + 150 * y / preview_height);
      data[offset + 2] = border ? 70 : 90;
    }
  }
  return slint::Image(std::move(pixels));
}

void ConfigureStreamCapturePage(
    const slint::ComponentHandle<crossdesk::ui::StreamWindow> &stream,
    int language) {
  language = crossdesk::ui_localization::ApplyStreamWindowStrings(
      stream, language);
#if defined(__linux__)
  stream->set_custom_titlebar(
      HasNonEmptyEnvironmentVariable("DISPLAY") &&
      HasNonEmptyEnvironmentVariable("WAYLAND_DISPLAY"));
#else
  stream->set_custom_titlebar(false);
#endif
  stream->set_native_video_enabled(false);
  stream->set_window_maximized(false);
  stream->set_fullscreen_enabled(false);
  stream->set_stats_visible(false);
  stream->set_file_transfer_visible(false);
  stream->set_receiving_text("");
  stream->set_status_text("");

  stream->set_session_title("Mac (589173341)");
  stream->set_displays(
      std::make_shared<slint::VectorModel<slint::SharedString>>(
          std::vector{slint::SharedString("Display 1")}));
  stream->set_frame(CreateStreamPreviewImage());
  stream->set_has_frame(true);
  const float height = stream->get_custom_titlebar() ? 752.0f : 720.0f;
  stream->window().set_size(
      slint::LogicalSize(slint::Size<float>{1280.0f, height}));
}

void ConfigureServerCapturePage(
    const slint::ComponentHandle<crossdesk::ui::ServerWindow> &server,
    int language) {
  language = crossdesk::localization::detail::ClampLanguageIndex(language);
  crossdesk::ui::ControllerEntry controller;
  controller.remote_id = "589173341";
  controller.display_name = "Mac";
  server->set_controllers(
      std::make_shared<slint::VectorModel<crossdesk::ui::ControllerEntry>>(
          std::vector{controller}));
  crossdesk::ui_localization::ApplyServerStrings(server, language);
  server->set_file_transfer_visible(false);
  server->set_sending_file(false);
  server->window().set_size(slint::LogicalSize(
      slint::Size<float>{225.0f, server->get_content_height()}));
}

int RunCaptureMode(
    const CaptureOptions &options,
    slint::ComponentHandle<crossdesk::ui::MainWindow> &window,
    slint::ComponentHandle<crossdesk::ui::StreamWindow> &stream,
    slint::ComponentHandle<crossdesk::ui::ServerWindow> &server) {
  ConfigureMainCapturePage(window, options);
  if (!ConfigureDocumentationDemo(window, options)) {
    return 8;
  }
  // Preview DeskHub with the same demo images, without opening any sessions.
  if (options.page.starts_with("gallery")) {
    window->set_gallery_mode(true);
    std::vector<crossdesk::ui::GalleryTile> tiles;
    const auto recent = window->get_recent_connections();
    for (size_t index = 0; index < recent->row_count(); ++index) {
      const auto device = recent->row_data(index).value();
      crossdesk::ui::GalleryTile tile{};
      tile.id = device.remote_id;
      tile.name = device.display_name;
      tile.online = tile.presence_known = tile.connected = true;
      tile.has_frame = device.has_thumbnail;
      tile.frame = device.thumbnail;
      tile.selected = options.page == "gallery-batch";
      tiles.push_back(tile);
    }
    window->set_gallery_tiles(
        std::make_shared<slint::VectorModel<crossdesk::ui::GalleryTile>>(tiles));
    window->set_gallery_count(static_cast<int>(tiles.size()));
    window->set_gallery_connected(static_cast<int>(tiles.size()));
    window->set_gallery_groups(
        std::make_shared<slint::VectorModel<slint::SharedString>>(
            std::vector{window->global<crossdesk::ui::GalleryStrings>().invoke_tr(
                "全部设备", "All devices", "Все устройства")}));
    window->set_gallery_batch(options.page == "gallery-batch");
    window->set_gallery_selected(options.page == "gallery-batch"
                                    ? static_cast<int>(tiles.size()) : 0);
    window->set_gallery_adding(options.page == "gallery-add");
    if (options.page == "gallery-focus" && !tiles.empty())
      window->set_gallery_focused(tiles.front());
    // Match the initial 960 x 720 DeskHub window including its frame.
    auto size = slint::LogicalSize(slint::Size<float>{960.0f, 720.0f});
#if defined(_WIN32)
    size = crossdesk::WindowsGalleryClientSize(window->window(), size);
#elif defined(__APPLE__)
    size.height -= 22.0f;
#endif
    window->window().set_size(size);
  }
  // Workbench states use the same rendered components and demo-only data.
  if (options.page == "main-empty" || options.page == "main-empty-group") {
    window->set_recent_connections(
        std::make_shared<slint::VectorModel<crossdesk::ui::RecentConnection>>());
    window->set_recent_group_index(options.page == "main-empty-group" ? 1 : 0);
  } else if (options.page == "main-error") {
    window->set_remote_id_input("invalid:99999");
    window->set_connection_input_error(
        window->global<crossdesk::ui::GalleryStrings>().invoke_tr(
            "请输入有效的 IP 或域名", "Enter a valid IP address or hostname",
            "Введите корректный IP-адрес или имя хоста"));
  } else if (options.page == "main-offline") {
    window->set_lan_listening(false);
    const auto connections = window->get_recent_connections();
    for (size_t index = 0; index < connections->row_count(); ++index) {
      auto device = connections->row_data(index).value();
      device.online = false;
      connections->set_row_data(index, device);
    }
  }
  stream->hide();
  server->hide();

  slint::Window *capture_window = &window->window();
  const bool capture_stream =
      options.page == "stream" || options.page == "stream-video-settings" ||
      options.page == "stream-update" || options.page == "stream-update-legacy";
  if (capture_stream) {
    ConfigureStreamCapturePage(stream, options.language);
    if (!options.demo_assets_path.empty()) {
      // Reuse a public page capture as an explicitly illustrative remote frame.
      const auto frame = slint::Image::load_from_path(slint::SharedString(
          (options.demo_assets_path + "/fixtures/website.png").c_str()));
      if (frame.size().width == 0 || frame.size().height == 0) {
        return 8;
      }
      stream->set_frame(frame);
      stream->set_session_title("Office PC (246813579)");
      stream->set_privacy_can_toggle(true);
      stream->set_privacy_off(true);
      stream->window().set_size(
          slint::LogicalSize(slint::Size<float>{960.0f, 600.0f}));
    }
    if (options.page == "stream-video-settings") {
      stream->set_video_settings_enabled(true);
      stream->set_video_menu_open(true);
    }
    window->hide();
    stream->show();
    capture_window = &stream->window();
  } else if (options.page == "server") {
    ConfigureServerCapturePage(server, options.language);
    window->hide();
    server->show();
    capture_window = &server->window();
  } else {
    window->show();
  }

  if (!options.snapshot_path.empty()) {
    // Let the native backend apply its window size and display scale before
    // taking the snapshot; capturing immediately after show() can yield 1x.
    bool snapshot_written = false;
    slint::Timer snapshot_timer;
    slint::Timer capture_settle_timer;
    slint::Timer pointer_move_timer;
    snapshot_timer.start(slint::TimerMode::SingleShot,
                         std::chrono::milliseconds(250), [&] {
      if (options.page == "main-device-tooltip" ||
          options.page == "main-device-tooltip-moved" ||
          options.page == "main-device-tooltip-edge" ||
          options.page == "main-device-tooltip-exit") {
        const float titlebar = window->get_minimum_window_height() - 472.0f;
        window->window().dispatch_pointer_move_event(
            slint::LogicalPosition(slint::Point<float>{90.0f, titlebar + 330.0f}));
        if (options.page != "main-device-tooltip") {
          // A second event in the same card verifies hover movement without
          // pressing the mouse or relying on another enter/leave event.
          pointer_move_timer.start(slint::TimerMode::SingleShot,
                                   std::chrono::milliseconds(50), [&, titlebar] {
            const bool edge = options.page == "main-device-tooltip-edge";
            const bool leave = options.page == "main-device-tooltip-exit";
            window->window().dispatch_pointer_move_event(slint::LogicalPosition(
                slint::Point<float>{leave ? 2.0f : edge ? window->get_minimum_window_width() - 40.0f : 170.0f,
                    leave ? 2.0f : titlebar + 340.0f}));
          });
        }
      } else if (options.page == "settings-scroll-hover" ||
                 options.page == "settings-scrolled" ||
                 options.page == "settings-scroll-drag") {
        const float dialog_x = (window->get_minimum_window_width() - 400.0f) / 2;
        const float dialog_y = (window->get_minimum_window_height() - 446.0f) / 2;
        const auto scrollbar_position = slint::LogicalPosition(
            slint::Point<float>{dialog_x + 389.0f, dialog_y + 150.0f});
        if (options.page == "settings-scrolled") {
          window->window().dispatch_pointer_scroll_event(
              slint::LogicalPosition(slint::Point<float>{320.0f, 260.0f}),
              0.0f, -2000.0f);
        }
        window->window().dispatch_pointer_move_event(scrollbar_position);
        if (options.page == "settings-scroll-drag") {
          window->window().dispatch_pointer_press_event(
              scrollbar_position, slint::PointerEventButton::Left);
          const auto drag_end = slint::LogicalPosition(
              slint::Point<float>{dialog_x + 389.0f, dialog_y + 340.0f});
          window->window().dispatch_pointer_move_event(drag_end);
          window->window().dispatch_pointer_release_event(
              drag_end, slint::PointerEventButton::Left);
        }
      } else if (options.page == "update-scrolled") {
        window->window().dispatch_pointer_scroll_event(
            slint::LogicalPosition(slint::Point<float>{320.0f, 260.0f}),
            0.0f, -2000.0f);
        window->window().dispatch_pointer_move_event(
            slint::LogicalPosition(slint::Point<float>{2.0f, 2.0f}));
      } else if (options.page == "main-recent-scrolled") {
        window->window().dispatch_pointer_scroll_event(
            slint::LogicalPosition(slint::Point<float>{
                400.0f, window->get_minimum_window_height() - 472.0f + 360.0f}),
            -400.0f, 0.0f);
        window->window().dispatch_pointer_move_event(
            slint::LogicalPosition(slint::Point<float>{2.0f, 2.0f}));
      } else if (options.page == "main-menu" ||
                 options.page == "main-menu-badges") {
        const auto menu_position = slint::LogicalPosition(
            slint::Point<float>{window->get_minimum_window_width() - 38.0f,
                window->get_minimum_window_height() - 472.0f + 20.0f});
        window->window().dispatch_pointer_press_event(
            menu_position, slint::PointerEventButton::Left);
        window->window().dispatch_pointer_release_event(
            menu_position, slint::PointerEventButton::Left);
        window->window().dispatch_pointer_move_event(
            slint::LogicalPosition(slint::Point<float>{2.0f, 2.0f}));
      } else if (options.page == "main-copy-tooltip" ||
                 options.page == "main-password-tooltip") {
        const bool copy = options.page == "main-copy-tooltip";
        window->window().dispatch_pointer_move_event(slint::LogicalPosition(
            slint::Point<float>{window->get_minimum_window_width() / 2 - (copy ? 48.0f : 38.0f),
                window->get_minimum_window_height() - 472.0f +
                    (copy ? 150.0f : 184.0f)}));
      } else if (options.page == "main-copy-released" ||
                 options.page == "main-copy-released-outside" ||
                 options.page == "main-keyboard-tab") {
        const auto copy_position = slint::LogicalPosition(slint::Point<float>{
            window->get_minimum_window_width() / 2 - 48.0f,
            window->get_minimum_window_height() - 472.0f + 150.0f});
        window->window().dispatch_pointer_move_event(copy_position);
        window->window().dispatch_pointer_press_event(
            copy_position, slint::PointerEventButton::Left);
        window->window().dispatch_pointer_release_event(
            copy_position, slint::PointerEventButton::Left);
        if (options.page != "main-copy-released") {
          window->window().dispatch_pointer_move_event(
              slint::LogicalPosition(slint::Point<float>{2.0f, 2.0f}));
        }
        if (options.page == "main-keyboard-tab") {
          // Traverse the remote ID input and focus the Connect button.
          for (int index = 0; index < 2; ++index) {
            window->window().dispatch_key_press_event("\t");
            window->window().dispatch_key_release_event("\t");
          }
        }
      }
      // Let settings scroll animations settle as well as hover/focus feedback.
      capture_settle_timer.start(slint::TimerMode::SingleShot,
                                std::chrono::milliseconds(
                                    options.page.rfind("settings", 0) == 0 ? 350 : 150), [&] {
        snapshot_written =
            WriteWindowSnapshot(*capture_window, options.snapshot_path.c_str());
        slint::quit_event_loop();
      });
    });
    slint::run_event_loop();
    return snapshot_written ? 0 : 7;
  }

  if (capture_stream || options.page == "server") {
    slint::run_event_loop();
  } else {
    window->run();
  }
  return 0;
}

// Sample the native window while the same restoration used by the application
// runs. A component-only screenshot used to miss the conflicting restore width.
bool VerifyMainWindowGeometry() {
  for (bool restore : {false, true}) {
    auto component = crossdesk::ui::MainWindow::create();
    auto &window = component->window();
    crossdesk::gallery::WindowState placement;
    const float width = component->get_minimum_window_width();
    const float height = component->get_minimum_window_height();
    if (width != 836.0f || height != 520.0f) return false;
    if (restore) {
      placement.BeginRestore();
      placement.PrepareForShow(
          window, false,
          placement.RestoreSize(false, window.scale_factor(), height, width),
          std::nullopt);
    }
    window.show();
    bool stable = true;
    int samples = 0;
    slint::Timer timer;
    timer.start(slint::TimerMode::Repeated, std::chrono::milliseconds(16), [&] {
      const auto actual = window.size();
      const auto expected = placement.RestoreSize(
          false, window.scale_factor(), height, width);
      if (actual.width != expected.width || actual.height != expected.height) {
        std::cerr << "Startup geometry changed: restore=" << restore
                  << " sample=" << samples << " actual=" << actual.width
                  << 'x' << actual.height << " expected=" << expected.width
                  << 'x' << expected.height << '\n';
        stable = false;
      }
      if (placement.RestoringNormal()) {
        if (!placement.NormalSizeRestored(actual, expected))
          window.set_size(expected);
      } else if (placement.Restoring()) {
        // Match the application's fixed connection-window role. AppKit can
        // report a fixed-size window as zoomed even at its normal dimensions.
        placement.FinishRestore(false, actual, false, false);
      }
      if (++samples == 20) slint::quit_event_loop();
    });
    slint::run_event_loop();
    timer.stop();
    window.hide();
    if (!stable || placement.Restoring()) return false;
  }
  return true;
}

// Exercise hit targets after the workbench layout change, rather than calling
// callbacks directly: overlapping surfaces must not swallow these actions.
bool VerifyWorkbenchActions() {
  auto window = crossdesk::ui::MainWindow::create();
  const float width = window->get_minimum_window_width();
  window->window().set_size(
      slint::LogicalSize(slint::Size<float>{width, window->get_minimum_window_height()}));
  auto click = [&](float x, float y) {
    const auto position = slint::LogicalPosition(slint::Point<float>{x, y});
    window->window().dispatch_pointer_press_event(
        position, slint::PointerEventButton::Left);
    window->window().dispatch_pointer_release_event(
        position, slint::PointerEventButton::Left);
  };
  int copies = 0, refreshes = 0, connections = 0;
  bool gallery_opened = false;
  window->set_lan_interfaces(
      std::make_shared<slint::VectorModel<slint::SharedString>>(
          std::vector<slint::SharedString>{"192.168.1.10"}));
  window->set_lan_interface_labels(window->get_lan_interfaces());
  window->set_lan_listener_ip("192.168.1.10");
  window->set_lan_listener_port("52888");
  window->set_lan_new_password("123456");
  window->on_lan_copy_text([&](slint::SharedString) { ++copies; return true; });
  window->on_lan_reset_password([&] { ++refreshes; });
  window->on_open_gallery([&] { gallery_opened = true; });
  window->set_remote_id_input("192.168.1.20:52888");
  window->on_lan_prepare_connect([&](slint::SharedString endpoint, bool) {
    if (endpoint == "192.168.1.20:52888") ++connections;
    return slint::SharedString("Invalid LAN endpoint");
  });
  click(462, 168);
  click(426, 202);
  click(456, 202);
  click(486, 202);
  if (copies != 1 || refreshes != 1 ||
      !window->get_reset_password_open()) return false;
  window->set_reset_password_open(false);
  window->set_lan_password_pending(true);
  click(456, 202);
  click(486, 202);
  if (refreshes != 1 || window->get_reset_password_open()) return false;
  click(674, 234);
  // Space activates the focused primary button; pending state blocks repeats.
  window->window().dispatch_key_press_event(" ");
  window->window().dispatch_key_release_event(" ");
  if (connections != 2) return false;
  window->set_lan_connecting(true);
  click(674, 234);
  if (connections != 2) return false;
  window->set_lan_connecting(false);
  click(106, 151);
  if (!window->get_settings_open()) return false;
  // Both tabs must remain at the same position, including with a save error.
  click(667, 76);
  if (window->get_settings_tab() != 1) return false;
  click(381, 76);
  if (window->get_settings_tab() != 0) return false;
  click(667, 76);
  window->set_gallery_settings_error("Unable to save settings. Please try again.");
  click(381, 76);
  if (window->get_settings_tab() != 0) return false;
  window->set_gallery_settings_error("");
  window->set_settings_open(false);
  click(106, 463);
  if (!gallery_opened) return false;
  crossdesk::ui::RecentConnection device{};
  device.remote_id = "987654321";
  device.display_name = "Workstation";
  device.online = true;
  window->set_recent_connections(
      std::make_shared<slint::VectorModel<crossdesk::ui::RecentConnection>>(
          std::vector{device}));
  bool recent_connected = false;
  window->on_recent_connect([&](slint::SharedString id) {
    recent_connected = id == "987654321";
  });
  click(316, 370);
  if (!recent_connected) return false;
  bool password_submitted = false, cancelled = false;
  window->on_connection_submit_password([&](slint::SharedString value, bool) {
    password_submitted = value == "654321";
  });
  window->on_connection_cancel([&] { cancelled = true; });
  window->set_connection_password("654321");
  window->set_connection_password_required(true);
  window->set_connection_dialog_open(true);
  click(width / 2 + 62, 336);
  click(width / 2 - 62, 336);
  if (!password_submitted || !cancelled) return false;
  window->set_connection_dialog_open(false);

  // Rounded frames must preserve editor focus, text bindings and Enter actions.
  auto type = [&](std::string_view text) {
    for (char character : text) {
      const slint::SharedString key(std::string(1, character).c_str());
      window->window().dispatch_key_press_event(key);
      window->window().dispatch_key_release_event(key);
    }
  };
  bool renamed = false;
  window->on_recent_edit_alias([&](slint::SharedString, slint::SharedString name) {
    renamed = name == "Office";
  });
  window->set_alias_input("");
  window->set_alias_open(true);
  click(width / 2, 262);
  type("Office\n");
  if (!renamed || window->get_alias_open()) {
    std::cerr << "Alias editor did not accept the typed name; text="
              << std::string(window->get_alias_input()) << '\n';
    return false;
  }

  bool added = false;
  window->on_gallery_add_ip([&](slint::SharedString endpoint,
      slint::SharedString password, slint::SharedString group, bool) {
    added = endpoint == "192.168.1.20:52888" && password == "123456" && group == "Lab";
    return added;
  });
  window->set_gallery_mode(true);
  window->window().set_size(slint::LogicalSize(slint::Size<float>{width, 448.0f}));
  window->set_gallery_adding(true);
  click(width / 2, 142);
  type("192.168.1.20:52888\n123456\nLab\n");
  if (!added || window->get_gallery_adding()) {
    std::cerr << "Add-device editors did not retain Enter focus traversal\n";
    return false;
  }
  return true;
}

bool VerifySystemShortcutMenu() {
  auto stream = crossdesk::ui::StreamWindow::create();
  stream->window().set_size(slint::LogicalSize(slint::Size<float>{1280, 720}));
  stream->show();
  std::vector<std::string> commands;
  stream->on_send_shortcut([&](slint::SharedString command) { commands.emplace_back(command); });
  const auto settle = [] {
    for (int i = 0; i < 20; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(16));
      slint::platform::update_timers_and_animations();
    }
  };
  const auto click = [&](float x, float y) {
    const slint::LogicalPosition point({x, stream->get_video_area_top() + y});
    stream->window().dispatch_pointer_move_event(point);
    stream->window().dispatch_pointer_press_event(point, slint::PointerEventButton::Left);
    stream->window().dispatch_pointer_release_event(point, slint::PointerEventButton::Left);
  };
  // The toolbar starts collapsed. Reveal it before targeting its buttons.
  click(19, 19);
  settle();
  stream->set_secure_attention_supported(true);
  settle();
  click(90, 19);
  if (!stream->invoke_is_local_control_area(90, 90)) return false;
  click(90, 68);

  // Switching away from a Windows host hides the entire shortcut entry and
  // closes an open menu; its former rows must no longer dispatch commands.
  click(90, 19);
  if (!stream->invoke_is_local_control_area(90, 90)) return false;
  stream->set_secure_attention_supported(false);
  settle();
  if (stream->invoke_is_local_control_area(90, 90)) return false;
  click(90, 98);
  if (commands != std::vector<std::string>{"Ctrl+Alt+Del"}) return false;

  stream->set_secure_attention_supported(true);
  settle();
  click(90, 19);
  click(90, 98);
  return commands == std::vector<std::string>{"Ctrl+Alt+Del", "Win+L"};
}

bool VerifyRemoteIdEditing() {
  auto window = crossdesk::ui::MainWindow::create();
  window->window().set_size(slint::LogicalSize(slint::Size<float>{
      window->get_minimum_window_width(), window->get_minimum_window_height()}));
  window->invoke_reset_remote_id();
  const auto key = [&](const slint::SharedString& text) {
    window->window().dispatch_key_press_event(text);
    window->window().dispatch_key_release_event(text);
  };
  const auto settle = [] {
    for (int i = 0; i < 10; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
      slint::platform::update_timers_and_animations();
    }
  };
  settle(); // Let the initial timer state settle before the first user edit.
  for (char ch : std::string("192.168.1.20:52888")) {
    key(slint::SharedString(std::string(1, ch)));
    settle(); // Separate edits must not leave the formatter repeating.
  }
  if (std::string(window->get_remote_id_input()) != "192.168.1.20:52888") return false;
  window->window().dispatch_key_press_event(slint::platform::key_codes::Control);
  key("a");
  window->window().dispatch_key_release_event(slint::platform::key_codes::Control);
  settle(); // Formatting must not repeatedly collapse the selection.
  for (char ch : std::string("host.local")) {
    key(slint::SharedString(std::string(1, ch)));
    settle();
  }
  return std::string(window->get_remote_id_input()) == "host.local";
}

} // namespace

int main() {
  if (!VerifySystemShortcutMenu()) {
    std::cerr << "Shortcut menu must dispatch Windows shortcuts and hide for unsupported hosts\n";
    return 13;
  }
  if (!VerifyRemoteIdEditing()) {
    std::cerr << "Remote ID editor must preserve Ctrl+A selection after formatting\n";
    return 12;
  }
  const CaptureOptions capture_options = LoadCaptureOptions();
  if (!VerifyMainWindowGeometry()) {
    std::cerr << "Main window dimensions must stay stable through startup\n";
    return 11;
  }
  if (!VerifyWorkbenchActions()) {
    std::cerr << "Workbench controls must retain their pointer and keyboard actions\n";
    return 10;
  }
  auto window = crossdesk::ui::MainWindow::create();
  auto stream = crossdesk::ui::StreamWindow::create();
  auto server = crossdesk::ui::ServerWindow::create();
  if (!RegisterFontAwesome(window->window()) ||
      !RegisterFontAwesome(stream->window()) ||
      !RegisterFontAwesome(server->window())) {
    return 1;
  }
  window->set_lan_listener_ip("192.168.1.10");
  window->set_lan_listener_port("52888");
  window->set_lan_new_password("123456");
  window->set_connection_dialog_open(true);
  window->set_connection_password_required(true);
  window->set_custom_titlebar(true);
  window->set_wayland_titlebar(true);
  window->set_settings_session_active(true);
  window->set_portable_service_settings_visible(true);
  assert(std::string(window->get_lan_listener_address()) == "192.168.1.10:52888");
  assert(window->get_connection_dialog_open());
  assert(window->get_connection_password_required());
  assert(window->get_custom_titlebar());
  assert(window->get_wayland_titlebar());
  assert(window->get_settings_session_active());
  assert(window->get_portable_service_settings_visible());
  if (const char *snapshot_path =
          std::getenv("CROSSDESK_MAIN_UI_SNAPSHOT")) {
    window->show();
    const bool snapshot_written =
        WriteWindowSnapshot(window->window(), snapshot_path);
    window->hide();
    if (!snapshot_written) {
      return 2;
    }
  }
  if (const char *snapshot_path =
          std::getenv("CROSSDESK_MAIN_INACTIVE_UI_SNAPSHOT")) {
    window->set_window_active(false);
    window->show();
    const bool snapshot_written =
        WriteWindowSnapshot(window->window(), snapshot_path);
    window->hide();
    window->set_window_active(true);
    if (!snapshot_written) {
      return 3;
    }
  }
  window->set_settings_open(true);
  window->set_about_open(true);
  assert(window->get_settings_open());
  assert(window->get_about_open());
  if (const char *snapshot_path =
          std::getenv("CROSSDESK_SETTINGS_UI_SNAPSHOT")) {
    window->set_about_open(false);
    window->set_connection_dialog_open(false);
    window->show();
    const bool snapshot_written =
        WriteWindowSnapshot(window->window(), snapshot_path);
    window->hide();
    if (!snapshot_written) {
      return 6;
    }
    window->set_connection_dialog_open(true);
    window->set_about_open(true);
  }
  window->set_remote_id_input("987654321");
  window->invoke_reset_remote_id();
  assert(std::string(window->get_remote_id_input()).empty());

  std::vector<crossdesk::ui::RecentConnection> connections;
  crossdesk::ui::RecentConnection connection{};
  connection.remote_id = "987654321";
  connection.display_name = "Office PC";
  connection.host_name = "office-pc";
  connection.online = true;
  connections.emplace_back(std::move(connection));
  window->set_recent_connections(
      std::make_shared<slint::VectorModel<crossdesk::ui::RecentConnection>>(
          std::move(connections)));
  assert(window->get_recent_connections()->row_count() == 1);

  bool connect_requested = false;
  window->on_lan_prepare_connect([&](slint::SharedString endpoint, bool) {
    connect_requested = std::string(endpoint) == "192.168.1.20:52888";
    return slint::SharedString();
  });
  window->invoke_request_lan_connection("192.168.1.20:52888", "", false);
  assert(connect_requested);

  bool password_submitted = false;
  window->on_connection_submit_password(
      [&](slint::SharedString password, bool remember) {
        password_submitted = std::string(password) == "654321" && remember;
      });
  window->invoke_connection_submit_password("654321", true);
  assert(password_submitted);

  stream->set_session_title("Remote host (123456789)");
  stream->set_custom_titlebar(true);
  stream->set_native_video_enabled(true);
  stream->set_window_maximized(true);
  assert(stream->get_session_title() == "Remote host (123456789)");
  assert(stream->get_custom_titlebar());
  assert(stream->get_native_video_enabled());
  assert(stream->get_window_maximized());
  // Keep snapshots on the CPU-rendered UI path; the native Metal video view
  // is intentionally outside Slint's component snapshot.
  stream->set_native_video_enabled(false);
  if (const char *snapshot_path =
          std::getenv("CROSSDESK_STREAM_UI_SNAPSHOT")) {
    stream->set_window_maximized(false);
    stream->show();
    const bool snapshot_written =
        WriteWindowSnapshot(stream->window(), snapshot_path);
    stream->hide();
    stream->set_window_maximized(true);
    if (!snapshot_written) {
      return 4;
    }
  }
  if (const char *snapshot_path =
          std::getenv("CROSSDESK_STREAM_INACTIVE_UI_SNAPSHOT")) {
    stream->set_window_maximized(false);
    stream->set_window_active(false);
    stream->show();
    const bool snapshot_written =
        WriteWindowSnapshot(stream->window(), snapshot_path);
    stream->hide();
    stream->set_window_active(true);
    stream->set_window_maximized(true);
    if (!snapshot_written) {
      return 5;
    }
  }

  bool maximize_requested = false;
  stream->on_toggle_maximize_stream_window(
      [&] { maximize_requested = true; });
  stream->invoke_toggle_maximize_stream_window();
  assert(maximize_requested);

  bool keyboard_focus_changed = false;
  bool keyboard_input_received = false;
  stream->on_keyboard_focus_changed(
      [&](bool focused) { keyboard_focus_changed = focused; });
  stream->on_key_input(
      [&](slint::SharedString text, bool pressed, bool, bool, bool, bool) {
        keyboard_input_received = std::string(text) == "a" && pressed;
      });
  stream->window().set_size(
      slint::LogicalSize(slint::Size<float>{1280.0f, 720.0f}));
  stream->window().dispatch_pointer_press_event(
      slint::LogicalPosition(slint::Point<float>{640.0f, 360.0f}),
      slint::PointerEventButton::Left);
  stream->window().dispatch_pointer_release_event(
      slint::LogicalPosition(slint::Point<float>{640.0f, 360.0f}),
      slint::PointerEventButton::Left);
  stream->window().dispatch_key_press_event("a");
  assert(keyboard_focus_changed);
  assert(keyboard_input_received);

  stream->window().dispatch_key_release_event("a");

  crossdesk::ui::FileTransferEntry transfer;
  transfer.name = "archive.zip";
  transfer.status = "Sending";
  transfer.progress = 0.5f;
  transfer.speed = "1.0 mbps";
  transfer.size = "2.00 MB";
  stream->set_file_transfers(
      std::make_shared<
          slint::VectorModel<crossdesk::ui::FileTransferEntry>>(
          std::vector{transfer}));
  stream->set_file_transfer_visible(true);
  crossdesk::ui::NetworkStatsRow video_stats;
  video_stats.label = "Video";
  video_stats.inbound = "427 kbps";
  video_stats.outbound = "5 kbps";
  video_stats.loss_rate = "0%";
  stream->set_stats_rows(
      std::make_shared<
          slint::VectorModel<crossdesk::ui::NetworkStatsRow>>(
          std::vector{video_stats}));
  stream->set_stats_fps("53");
  stream->set_stats_resolution("3024x1964");
  stream->set_stats_connection_mode("Direct");
  stream->set_stats_visible(true);
  stream->set_fullscreen_enabled(true);
  assert(stream->get_file_transfers()->row_count() == 1);
  assert(stream->get_file_transfer_visible());
  assert(stream->get_stats_rows()->row_count() == 1);
  assert(std::string(stream->get_stats_fps()) == "53");
  assert(std::string(stream->get_stats_resolution()) == "3024x1964");
  assert(std::string(stream->get_stats_connection_mode()) == "Direct");
  assert(stream->get_stats_visible());
  assert(stream->get_fullscreen_enabled());

  bool display_switched = false;
  stream->on_switch_display(
      [&](int index) { display_switched = index == 1; });
  stream->invoke_switch_display(1);
  assert(display_switched);

  auto &stream_strings = stream->global<crossdesk::ui::StreamStrings>();
  stream_strings.set_select_display("Select Display");
  stream_strings.set_expand_control("Expand Control Bar");
  assert(std::string(stream_strings.get_select_display()) == "Select Display");
  assert(std::string(stream_strings.get_expand_control()) ==
         "Expand Control Bar");

  crossdesk::ui::ControllerEntry controller;
  controller.remote_id = "123456789";
  controller.display_name = "Remote host";
  server->set_controllers(
      std::make_shared<slint::VectorModel<crossdesk::ui::ControllerEntry>>(
          std::vector{controller}));
  server->set_file_transfer_visible(true);
  server->set_sending_file(true);
  server->set_file_progress(0.5f);
  server->set_current_file_name("archive.zip");
  server->set_file_size_text("1.00 MB / 2.00 MB");
  assert(server->get_controllers()->row_count() == 1);
  assert(server->get_file_transfer_visible());
  assert(server->get_sending_file());
  assert(server->get_file_progress() == 0.5f);

  bool controller_selected = false;
  server->on_controller_selected(
      [&](int index) { controller_selected = index == 0; });
  server->invoke_controller_selected(0);
  assert(controller_selected);

  if (capture_options.enabled) {
    return RunCaptureMode(capture_options, window, stream, server);
  }

  return 0;
}
