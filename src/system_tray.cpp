/**
 * @file src/system_tray.cpp
 * @brief Definitions for the system tray icon and notification system.
 */
// macros
#if defined SUNSHINE_TRAY && SUNSHINE_TRAY >= 1

  /**
   * @def TRAY_ICON
   * @brief Path to the default system tray icon.
   */
  #ifdef __APPLE__
    #define TRAY_ICON WEB_DIR "images/macos-tray-sunshine.svg"
  #else
    #define TRAY_ICON sunbeam::tray::ICON_IDLE
  #endif
  /**
   * @def TRAY_ICON_PLAYING
   * @brief Path to the system tray icon used while streaming.
   */
  #ifdef __APPLE__
    #define TRAY_ICON_PLAYING WEB_DIR "images/macos-tray-playing.svg"
  #else
    #define TRAY_ICON_PLAYING sunbeam::tray::ICON_PLAYING
  #endif
  /**
   * @def TRAY_ICON_PAUSING
   * @brief Path to the system tray icon used while streaming is paused.
   */
  #ifdef __APPLE__
    #define TRAY_ICON_PAUSING WEB_DIR "images/macos-tray-pausing.svg"
  #else
    #define TRAY_ICON_PAUSING sunbeam::tray::ICON_PAUSING
  #endif
  /**
   * @def TRAY_ICON_LOCKED
   * @brief Path to the notification icon used for pairing requests.
   */
  #define TRAY_ICON_LOCKED sunbeam::tray::ICON_LOCKED
  /**
   * @def TRAY_ICON_VIRTUALHID
   * @brief Path to the Virtual HID Broker notification icon.
   */
  #define TRAY_ICON_VIRTUALHID WEB_DIR "images/logo-libvirtualhid.svg"

  #if defined(_WIN32)
    /**
     * @def WIN32_LEAN_AND_MEAN
     * @brief Macro for WIN32 LEAN AND MEAN.
     */
    #define WIN32_LEAN_AND_MEAN
    #include <AccCtrl.h>
    #include <AclAPI.h>
  #elif defined(__APPLE__) || defined(__MACH__)
    #include <CoreFoundation/CoreFoundation.h>
    #include <dispatch/dispatch.h>
  #endif

  // standard includes
  #include <array>
  #include <atomic>
  #include <chrono>
  #include <csignal>
  #include <cstddef>
  #include <filesystem>
  #include <format>
  #include <functional>
  #include <mutex>
  #include <optional>
  #include <string>
  #include <string_view>
  #include <system_error>
  #include <thread>
  #include <unordered_map>
  #include <utility>

  // lib includes
  #include <boost/filesystem.hpp>
  #include <tray.h>
  #if defined(_WIN32) || defined(__APPLE__)
    #include <libvirtualhid/license.hpp>
  #endif

  // local includes
  #include "config.h"
  #include "confighttp.h"
  #include "display_device.h"
  #include "logging.h"
  #include "platform/common.h"
  #include "process.h"
  #include "src/entry_handler.h"
  #include "string_hash.h"
  #include "sunbeam_cursor_fx.h"
  #include "sunbeam_isolated_session.h"
  #include "sunbeam_monitor_mover.h"
  #include "sunbeam_settings.h"
  #include "sunbeam_tray.h"
  #include "sunbeam_virtual_display.h"
  #include "system_tray.h"
  #include "thread_safe.h"
  #ifdef _WIN32
    #include "platform/windows/utf_utils.h"
  #endif

using namespace std::literals;

// system_tray namespace
namespace system_tray {
  namespace {
    /**
     * @brief Access the process-wide tray initialization state.
     *
     * @return Atomic initialization flag shared by tray operations.
     */
    std::atomic_bool &tray_initialized_state() {
      static std::atomic_bool initialized {false};
      return initialized;
    }

    /**
     * @brief Access the mutex that serializes tray data and UI changes.
     *
     * @return Mutex shared by tray operations.
     */
    std::mutex &tray_state_mutex() {
      static std::mutex mutex;
      return mutex;
    }

    /**
     * @brief Access the owned tray worker thread.
     *
     * @return Worker thread used by the threaded tray lifecycle.
     */
    std::jthread &tray_worker_thread() {
      static std::jthread worker;
      return worker;
    }

  #if defined(_WIN32) || defined(__APPLE__)
    /**
     * @brief Access storage for dynamic Virtual HID Broker license menu labels.
     *
     * @return Persistent string storage backing the tray menu label pointers.
     */
    std::array<std::string, 9> &virtualhid_license_menu_text_storage() {
      static std::array<std::string, 9> menu_text;
      return menu_text;
    }

    /**
     * @brief Access storage for the Virtual HID Broker compatibility notification.
     *
     * @return Persistent string storage backing the tray notification pointer.
     */
    std::string &virtualhid_driver_notification_text_storage() {
      static std::string notification_text;
      return notification_text;
    }

    #ifdef _WIN32
    /**
     * @brief Access persistent storage for the Virtual HID Broker benefits menu.
     *
     * The tray C API requires a mutable submenu pointer even though Sunshine
     * treats these entries as immutable.
     *
     * @return Persistent Virtual HID Broker benefits menu storage.
     */
    std::array<struct tray_menu, 5> &virtualhid_benefits_menu_storage() {
      static std::array<struct tray_menu, 5> benefits_menu {{
        {.text = "Xbox One, Xbox Series, DualSense (DS5), Switch Pro, and Generic", .disabled = 1},
        {.text = "Raw Input keyboard and mouse for physical-style input", .disabled = 1},
        {.text = "Motion, touchpads, LEDs, and adaptive triggers where supported", .disabled = 1},
        {.text = "Actively developed and supported by LizardByte", .disabled = 1},
        {},
      }};
      return benefits_menu;
    }
    #endif
  #endif
  }  // namespace

  #if defined(_WIN32) || defined(__APPLE__)
  constexpr auto LIBVIRTUALHID_RELEASES_URL = "https://github.com/LizardByte/libvirtualhid/releases/latest"sv;  ///< Latest Virtual HID Broker release.
  #endif

  void tray_open_ui_cb([[maybe_unused]] struct tray_menu *item) {
    BOOST_LOG(info) << "Opening UI from system tray"sv;
    launch_ui();
  }

  void tray_donate_github_cb([[maybe_unused]] struct tray_menu *item) {
    platf::open_url("https://github.com/sponsors/LizardByte");
  }

  void tray_donate_patreon_cb([[maybe_unused]] struct tray_menu *item) {
    platf::open_url("https://www.patreon.com/LizardByte");
  }

  void tray_donate_paypal_cb([[maybe_unused]] struct tray_menu *item) {
    platf::open_url("https://www.paypal.com/paypalme/ReenigneArcher");
  }

  #if defined(_WIN32) || defined(__APPLE__)
  void tray_virtualhid_license_cb([[maybe_unused]] struct tray_menu *item) {
    BOOST_LOG(info) << "Opening Virtual HID Broker license settings from system tray"sv;
    #ifdef _WIN32
    launch_ui(config::input.gamepad_driver == config::GAMEPAD_DRIVER_VIGEMBUS ? "/config#gamepad_driver" : "/troubleshooting#virtualhid-license");
    #else
    launch_ui("/troubleshooting#virtualhid-license");
    #endif
  }

  void tray_virtualhid_download_cb([[maybe_unused]] struct tray_menu *item) {
    BOOST_LOG(info) << "Opening Virtual HID Broker download from system tray"sv;
    platf::open_url(std::string {LIBVIRTUALHID_RELEASES_URL});
  }
  #endif

  /**
   * @brief Forwards Qt log messages to Sunshine's BOOST_LOG logger.
   * @param level Log level: 0=debug, 1=info, 2=warning, 3=error.
   * @param msg The message string from Qt.
   */
  static void qt_log_to_boost(int level, const char *msg) {
    if (msg == nullptr) {
      return;
    }
    switch (level) {
      case 0:
        BOOST_LOG(debug) << "Qt: " << msg;
        break;
      case 1:
        BOOST_LOG(info) << "Qt: " << msg;
        break;
      case 2:
        BOOST_LOG(warning) << "Qt: " << msg;
        break;
      default:
        BOOST_LOG(error) << "Qt: " << msg;
        break;
    }
  }

  void tray_reset_display_device_config_cb([[maybe_unused]] struct tray_menu *item) {
    BOOST_LOG(info) << "Resetting display device config from system tray"sv;

    std::ignore = display_device::reset_persistence();
  }

  void tray_restart_cb([[maybe_unused]] struct tray_menu *item) {
    BOOST_LOG(info) << "Restarting from system tray"sv;

    platf::restart();
  }

  void tray_quit_cb([[maybe_unused]] struct tray_menu *item) {
    BOOST_LOG(info) << "Quitting from system tray"sv;

  #ifdef _WIN32
    // If we're running in a service, return a special status to
    // tell it to terminate too, otherwise it will just respawn us.
    if (GetConsoleWindow() == nullptr) {
      lifetime::exit_sunshine(ERROR_SHUTDOWN_IN_PROGRESS, true);
      return;
    }
  #endif

    lifetime::exit_sunshine(0, true);
  }

  #if defined(_WIN32) || defined(__APPLE__)
  /**
   * @brief Create the initial Virtual HID Broker license submenu.
   *
   * @return Menu storage with a checking state, benefits, license settings, and driver download.
   */
  std::array<struct tray_menu, 9> initial_virtualhid_license_menu() {
    std::array<struct tray_menu, 9> menu {};
    menu[0] = {.text = "Status: Checking", .disabled = 1};
    menu[1] = {.text = "-"};
    menu[2] = {.text = "Get/Manage License", .cb = tray_virtualhid_license_cb};
    #ifdef _WIN32
    menu[3] = {.text = "Virtual HID Broker Benefits", .submenu = virtualhid_benefits_menu_storage().data()};
    menu[4] = {.text = "Download Virtual HID Broker", .cb = tray_virtualhid_download_cb};
    #else
    menu[3] = {.text = "Download Virtual HID Broker", .cb = tray_virtualhid_download_cb};
    #endif
    return menu;
  }

  static auto virtualhid_license_menu = initial_virtualhid_license_menu();  ///< Virtual HID Broker license submenu.
  #endif

  #ifdef __APPLE__
  /**
   * @brief Leave macOS tray menu presentation to Qt's native status item.
   *
   * Qt opens an attached context menu on mouse press. Supplying a callback
   * prevents the tray library from opening a second popup on activation.
   *
   * @param tray_icon Tray icon that received the click.
   */
  void tray_native_menu_click_cb([[maybe_unused]] struct tray *tray_icon) {
  }
  #endif

  /**
   * @brief Build the core Sunbeam tray callbacks for the current platform.
   *
   * @return Callback structure wired to system_tray handlers.
   */
  sunbeam::tray::core_callbacks_t sunbeam_tray_callbacks() {
    sunbeam::tray::core_callbacks_t callbacks {
      .open_ui = tray_open_ui_cb,
      .restart = tray_restart_cb,
      .quit = tray_quit_cb,
    };
  #ifdef _WIN32
    callbacks.reset_display = tray_reset_display_device_config_cb;
  #endif
  #if defined(_WIN32) || defined(__APPLE__)
    callbacks.virtualhid_submenu = virtualhid_license_menu.data();
  #endif
    return callbacks;
  }

  // Tray menu
  static struct tray tray = {
    .icon = TRAY_ICON,
    .tooltip = sunbeam::tray::APP_NAME,
  #ifdef __APPLE__
    .cb = tray_native_menu_click_cb,
  #endif
    .menu = sunbeam::tray::rebuild_tray_menu(sunbeam_tray_callbacks()),
  #if defined(_WIN32) || defined(__APPLE__)
    .iconPathCount = 5,
    .allIconPaths = {TRAY_ICON, TRAY_ICON_LOCKED, TRAY_ICON_PLAYING, TRAY_ICON_PAUSING, TRAY_ICON_VIRTUALHID},
  #else
    .iconPathCount = 4,
    .allIconPaths = {TRAY_ICON, TRAY_ICON_LOCKED, TRAY_ICON_PLAYING, TRAY_ICON_PAUSING},
  #endif
  };

  #ifdef SUNSHINE_TESTS
  const struct tray &tray_data_for_testing() {
    return tray;
  }

  bool tray_initialized_for_testing() {
    return tray_initialized_state().load();
  }

  void reset_tray_data_for_testing() {
    const std::scoped_lock lock(tray_state_mutex());
    tray.icon = tray.allIconPaths[0];
    tray.tooltip = sunbeam::tray::APP_NAME;
    tray.menu = sunbeam::tray::rebuild_tray_menu(sunbeam_tray_callbacks());
    tray.notification_icon = nullptr;
    tray.notification_text = nullptr;
    tray.notification_title = nullptr;
    tray.notification_cb = nullptr;
    #if defined(_WIN32) || defined(__APPLE__)
    virtualhid_license_menu_text_storage() = {};
    virtualhid_driver_notification_text_storage().clear();
    virtualhid_license_menu = initial_virtualhid_license_menu();
    #endif
  }
  #endif

  #if defined(_WIN32) || defined(__APPLE__)
  /**
   * @brief Return the user-visible label for a Virtual HID Broker license state.
   *
   * @param state License state reported by libvirtualhid.
   * @return Short state label suitable for a tray menu.
   */
  std::string_view virtualhid_license_state_label(lvh::LicenseState state) {
    using enum lvh::LicenseState;

    switch (state) {
      case unlicensed:
        return "Not Activated";
      case licensed:
        return "Licensed";
      case expired:
        return "Expired";
      case disabled:
        return "Disabled";
      case invalid:
        return "Invalid";
      case unavailable:
      default:
        return "Unavailable";
    }
  }

  /**
   * @brief Return explanatory tray text for a non-active license state.
   *
   * @param state License state reported by libvirtualhid.
   * @return Short explanation of the state.
   */
  std::string_view virtualhid_license_state_detail(lvh::LicenseState state) {
    using enum lvh::LicenseState;

    switch (state) {
      case unlicensed:
        return "No license is active on this machine";
      case expired:
        return "The license on this machine has expired";
      case disabled:
        return "The license on this machine is disabled";
      case invalid:
        return "The license on this machine is invalid";
      case licensed:
        return "This machine is activated";
      case unavailable:
      default:
        return "The local license service is unavailable";
    }
  }

  /**
   * @brief Assign text and behavior to one Virtual HID Broker submenu item.
   *
   * @tparam Callback Callback type accepted by the tray library.
   * @param index Submenu index to populate.
   * @param text User-visible menu text.
   * @param disabled Whether the item is informational rather than actionable.
   * @param callback Callback invoked for actionable items.
   */
  template<typename Callback = std::nullptr_t>
  void set_virtualhid_license_menu_item(
    const std::size_t index,
    std::string text,
    const bool disabled,
    Callback callback = nullptr
  ) {
    auto &menu_text = virtualhid_license_menu_text_storage();
    menu_text[index] = std::move(text);
    virtualhid_license_menu[index] = {
      .text = menu_text[index].c_str(),
      .disabled = disabled,
      .cb = callback,
    };
  }

  /**
   * @brief Rebuild the Virtual HID Broker submenu for the latest license state.
   *
   * @param license Latest machine license details.
   */
  void rebuild_virtualhid_license_menu(const lvh::LicenseStatus &license) {
    virtualhid_license_menu = {};
    virtualhid_license_menu_text_storage() = {};

    set_virtualhid_license_menu_item(0, std::format("Status: {}", virtualhid_license_state_label(license.state)), true);
    if (license.licensed()) {
      set_virtualhid_license_menu_item(
        1,
        license.plan_name.empty() ? std::string {virtualhid_license_state_detail(license.state)} : std::format("Plan: {}", license.plan_name),
        true
      );
      set_virtualhid_license_menu_item(
        2,
        license.customer_email.empty() ? "Customer: Not reported" : std::format("Customer: {}", license.customer_email),
        true
      );
      set_virtualhid_license_menu_item(
        3,
        license.activation_limit == 0 ?
          "Machine activation limit: Not reported" :
          std::format("Machine activation limit: {}", license.activation_limit),
        true
      );
    } else {
      set_virtualhid_license_menu_item(1, std::string {virtualhid_license_state_detail(license.state)}, true);
    #ifdef _WIN32
      set_virtualhid_license_menu_item(2, "Driver-backed keyboard, mouse, and gamepads are locked", true);
    #else
      set_virtualhid_license_menu_item(2, "Virtual gamepads are locked", true);
    #endif
      set_virtualhid_license_menu_item(
        3,
        license.service_available ? "License service: Available" : "License service: Unavailable",
        true
      );
    }
    virtualhid_license_menu[4] = {.text = "-"};
    set_virtualhid_license_menu_item(5, "Get/Manage License", false, tray_virtualhid_license_cb);
    #ifdef _WIN32
    set_virtualhid_license_menu_item(6, "Virtual HID Broker Benefits", false);
    virtualhid_license_menu[6].submenu = virtualhid_benefits_menu_storage().data();
    set_virtualhid_license_menu_item(7, "Download Virtual HID Broker", false, tray_virtualhid_download_cb);
    #else
    set_virtualhid_license_menu_item(6, "Download Virtual HID Broker", false, tray_virtualhid_download_cb);
    #endif
  }

  /**
   * @brief Clear notification fields before replacing the tray state.
   */
  void clear_tray_notification() {
    tray.notification_title = nullptr;
    tray.notification_text = nullptr;
    tray.notification_cb = nullptr;
    tray.notification_icon = nullptr;
  }

  void update_tray_virtualhid_license(const lvh::LicenseStatus &license, const bool notify_if_unlicensed) {
    const std::scoped_lock lock(tray_state_mutex());
    clear_tray_notification();
    rebuild_virtualhid_license_menu(license);

    #ifdef _WIN32
    if (config::input.controller && config::input.gamepad_driver.empty()) {
      tray.notification_title = "Choose a Gamepad Backend";
      tray.notification_text =
        "Choose a gamepad backend in Input settings. Virtual HID Broker is a paid upgrade; ViGEmBus is limited and has reached end of life.";
      tray.notification_icon = tray.allIconPaths[4];
      tray.notification_cb = []() {
        launch_ui("/config#gamepad_driver");
      };
    } else if (config::input.controller && config::input.gamepad_driver != config::GAMEPAD_DRIVER_NONE && config::input.gamepad_driver != config::GAMEPAD_DRIVER_VIGEMBUS && notify_if_unlicensed && !license.licensed()) {
      tray.notification_title = "Virtual HID Broker License";
      tray.notification_text =
        "Get or manage a license, or use the limited, end-of-life ViGEmBus driver.";
      tray.notification_icon = tray.allIconPaths[4];
      tray.notification_cb = []() {
        launch_ui("/troubleshooting#virtualhid-license");
      };
    }
    #else
    if (config::input.controller && config::input.gamepad_driver != config::GAMEPAD_DRIVER_NONE && notify_if_unlicensed && !license.licensed()) {
      if (license.service_available) {
        tray.notification_title = "Virtual HID Broker License";
        tray.notification_text = "Activate a machine license to use virtual gamepads. Click to manage the license.";
        tray.notification_cb = []() {
          launch_ui("/troubleshooting#virtualhid-license");
        };
      } else {
        tray.notification_title = "Virtual HID Broker Is Unavailable";
        tray.notification_text = "Install and start Virtual HID Broker to use virtual gamepads. Click to download.";
        tray.notification_cb = []() {
          tray_virtualhid_download_cb(nullptr);
        };
      }
      tray.notification_icon = tray.allIconPaths[4];
    }
    #endif

    if (tray_initialized_state().load()) {
      tray_update(&tray);
    }
  }

  void prepare_tray_virtualhid_license() {
    const auto result = lvh::get_license_status();
    update_tray_virtualhid_license(result.license, !result.license.licensed());
  }

  void update_tray_virtualhid_driver(
    const bool installed,
    const std::string_view version,
    const bool version_compatible,
    const std::string_view supported_versions
  ) {
    if (!config::input.controller || config::input.gamepad_driver == config::GAMEPAD_DRIVER_NONE || !installed || version_compatible) {
      return;
    }
    #ifdef _WIN32
    if (config::input.gamepad_driver.empty() || config::input.gamepad_driver == config::GAMEPAD_DRIVER_VIGEMBUS) {
      return;
    }
    #endif

    const std::scoped_lock lock(tray_state_mutex());
    clear_tray_notification();

    const auto displayed_version = version.empty() ? "unknown" : std::format("v{}", version);
    auto &notification_text = virtualhid_driver_notification_text_storage();
    notification_text = std::format(
      "Installed Virtual HID Broker {} is not supported by this version of Sunshine. Supported versions: {}. Restart Sunshine after updating. Click for instructions.",
      displayed_version,
      supported_versions
    );
    tray.notification_title = "Update Virtual HID Broker";
    tray.notification_text = notification_text.c_str();
    tray.notification_icon = tray.allIconPaths[4];
    tray.notification_cb = []() {
      launch_ui("/troubleshooting#virtualhid");
    };

    BOOST_LOG(warning) << notification_text;
    if (tray_initialized_state().load()) {
      tray_update(&tray);
    }
  }

  void prepare_tray_virtualhid_driver() {
    const auto status = confighttp::get_virtualhid_driver_status();
    update_tray_virtualhid_driver(
      status.value("installed", false),
      status.value("version", std::string {}),
      status.value("version_compatible", false),
      status.value("supported_versions", std::string {})
    );
  }
  #endif

  /**
   * @brief Get resource path.
   *
   * @param relativePath Relative path.
   * @return Absolute path to the resource file for the current platform bundle layout.
   */
  const char *GetResourcePath(const char *relativePath) {
    if (!relativePath || !*relativePath) {
      return nullptr;
    }

    if (std::filesystem::path {relativePath}.is_absolute()) {
      return relativePath;
    }

  #if defined(_WIN32) || defined(__APPLE__)
    // Simple cache ensures our string pointers live forever.
    static std::unordered_map<std::string, std::string, util::transparent_string_hash, std::equal_to<>> g_cache;
    auto search = g_cache.find(std::string_view {relativePath});
    if (search != g_cache.end()) {
      return search->second.c_str();
    }
  #endif

  #ifdef _WIN32
    std::array<wchar_t, 32768> executable {};
    const auto executable_length = GetModuleFileNameW(nullptr, executable.data(), executable.size());
    if (executable_length == 0 || executable_length >= executable.size()) {
      return relativePath;
    }

    const auto full_path =
      (std::filesystem::path {executable.data()}.parent_path() / utf_utils::from_utf8(relativePath)).lexically_normal();
    auto full = utf_utils::to_utf8(full_path.wstring());

    BOOST_LOG(debug) << "System Tray: using " << full << " for icon path";

    const auto it = g_cache.try_emplace(relativePath, std::move(full)).first;
    return it->second.c_str();
  #elif defined(__APPLE__)
    // If we're running from an .app bundle, get the internal Resources dir
    CFBundleRef bundle = CFBundleGetMainBundle();
    if (!bundle) {
      return relativePath;
    }

    CFURLRef resourcesURL = CFBundleCopyResourcesDirectoryURL(bundle);
    if (!resourcesURL) {
      return relativePath;
    }

    char resourcesPath[PATH_MAX];
    bool ok = CFURLGetFileSystemRepresentation(
      resourcesURL,
      true,
      reinterpret_cast<UInt8 *>(resourcesPath),
      sizeof(resourcesPath)
    );
    CFRelease(resourcesURL);
    if (!ok) {
      return relativePath;
    }

    std::string full;
    if (relativePath && relativePath[0] == '/') {
      full = relativePath;
    } else {
      full = std::string(resourcesPath) + "/" + relativePath;
    }

    BOOST_LOG(debug) << "System Tray: using " << full << " for icon path";

    const auto it = g_cache.try_emplace(relativePath, std::move(full)).first;
    return it->second.c_str();
  #else
    return relativePath;
  #endif
  }

  /**
   * @brief Get the colored artwork for a tray state notification.
   * @param icon_index Index of the state in the tray icon paths.
   * @return Path to the notification artwork.
   */
  static const char *notification_icon_path(const std::size_t icon_index) {
  #ifdef __APPLE__
    constexpr std::array notification_icons {
      sunbeam::tray::ICON_IDLE,
      TRAY_ICON_LOCKED,
      sunbeam::tray::ICON_PLAYING,
      sunbeam::tray::ICON_PAUSING,
    };
    return GetResourcePath(notification_icons[icon_index]);
  #else
    return tray.allIconPaths[icon_index];
  #endif
  }

  /**
   * @brief Resolve tray icons against the current executable or application bundle.
   */
  void resolve_tray_icon_paths() {
  #if defined(_WIN32) || defined(__APPLE__)
    std::optional<int> notification_icon_index;
    if (tray.notification_icon != nullptr) {
      for (int index = 0; index < tray.iconPathCount; ++index) {
        if (std::string_view {tray.notification_icon} == tray.allIconPaths[index]) {
          notification_icon_index = index;
          break;
        }
      }
    }

    for (int index = 0; index < tray.iconPathCount; ++index) {
      tray.allIconPaths[index] = GetResourcePath(tray.allIconPaths[index]);
    }
    tray.icon = tray.allIconPaths[0];
    if (notification_icon_index.has_value()) {
      tray.notification_icon = tray.allIconPaths[*notification_icon_index];
    }
  #endif
  }

  #ifdef SUNSHINE_TESTS
  const char *resource_path_for_testing(const char *relative_path) {
    return GetResourcePath(relative_path);
  }

  void resolve_tray_icon_paths_for_testing() {
    resolve_tray_icon_paths();
  }
  #endif

  /**
   * @brief Initialize the tray, optionally observing an owning thread's stop request.
   *
   * @param stop_token Stop token supplied by the managed tray worker, or an empty token for direct initialization.
   * @return Zero when initialization succeeds; otherwise, a non-zero error code.
   */
  void refresh_sunbeam_menu() {
  #if defined(__linux__) || defined(_WIN32)
    const std::scoped_lock lock(tray_state_mutex());
    tray.menu = sunbeam::tray::rebuild_tray_menu(sunbeam_tray_callbacks());
    if (tray_initialized_state().load()) {
      tray_update(&tray);
    }
  #endif
  }

  #if defined(__linux__) || defined(_WIN32)
  void refresh_cursor_fx_tray_menu() {
    refresh_sunbeam_menu();
  }

  struct mover_action_t {
    std::uintptr_t hwnd = 0;
    std::string device_name;
  };

  std::mutex &mover_actions_mutex() {
    static std::mutex mutex;
    return mutex;
  }

  std::vector<mover_action_t> &mover_actions() {
    static std::vector<mover_action_t> actions;
    return actions;
  }

  void tray_mm_quick_send_cb(struct tray_menu * /*item*/) {
    sunbeam::monitor_mover::move_active_window_to_stream_or_next();
  }

  void tray_mm_picker_cb(struct tray_menu * /*item*/) {
    sunbeam::monitor_mover::show_quick_picker_popup();
  }

  void tray_mm_refresh_cb(struct tray_menu * /*item*/) {
    refresh_sunbeam_menu();
  }

  void tray_mm_toggle_enabled_cb(struct tray_menu * /*item*/) {
    sunbeam::settings::set_monitor_mover_enabled(!sunbeam::settings::monitor_mover_enabled());
  }

  void tray_mm_toggle_companion_cb(struct tray_menu * /*item*/) {
    sunbeam::settings::set_monitor_mover_system_menu_companion(!sunbeam::settings::monitor_mover_system_menu_companion());
  }

  void tray_mm_move_window_cb(struct tray_menu *item) {
    if (!item || !item->context) {
      return;
    }
    const std::size_t idx = reinterpret_cast<std::size_t>(item->context) - 1;
    mover_action_t act;
    {
      std::lock_guard lg {mover_actions_mutex()};
      if (idx >= mover_actions().size()) {
        return;
      }
      act = mover_actions()[idx];
    }
    sunbeam::monitor_mover::move_window_to_monitor(act.hwnd, act.device_name);
    refresh_sunbeam_menu();
  }

  void tray_vd_toggle_cb(struct tray_menu * /*item*/) {
    sunbeam::settings::set_virtual_display_enabled(!sunbeam::settings::virtual_display_enabled());
  }

  void tray_vd_scale_auto_cb(struct tray_menu * /*item*/) {
    sunbeam::settings::set_virtual_display_scale_mode(sunbeam::virtual_display::scale_mode_t::auto_scale);
  }

  void tray_vd_scale_100_cb(struct tray_menu * /*item*/) {
    sunbeam::settings::set_virtual_display_scale_mode(sunbeam::virtual_display::scale_mode_t::s100);
  }

  void tray_vd_scale_125_cb(struct tray_menu * /*item*/) {
    sunbeam::settings::set_virtual_display_scale_mode(sunbeam::virtual_display::scale_mode_t::s125);
  }

  void tray_vd_scale_150_cb(struct tray_menu * /*item*/) {
    sunbeam::settings::set_virtual_display_scale_mode(sunbeam::virtual_display::scale_mode_t::s150);
  }

  void tray_vd_scale_175_cb(struct tray_menu * /*item*/) {
    sunbeam::settings::set_virtual_display_scale_mode(sunbeam::virtual_display::scale_mode_t::s175);
  }

  void tray_vd_scale_200_cb(struct tray_menu * /*item*/) {
    sunbeam::settings::set_virtual_display_scale_mode(sunbeam::virtual_display::scale_mode_t::s200);
  }

  void tray_vd_grace_0_cb(struct tray_menu * /*item*/) {
    sunbeam::settings::set_virtual_display_grace_seconds(0);
  }

  void tray_vd_grace_20_cb(struct tray_menu * /*item*/) {
    sunbeam::settings::set_virtual_display_grace_seconds(20);
  }

  void tray_vd_grace_60_cb(struct tray_menu * /*item*/) {
    sunbeam::settings::set_virtual_display_grace_seconds(60);
  }

  void tray_vd_grace_keep_cb(struct tray_menu * /*item*/) {
    sunbeam::settings::set_virtual_display_grace_seconds(sunbeam::virtual_display::GRACE_KEEP_FOREVER);
  }

  #ifdef SUNSHINE_BUILD_KWIN
  void tray_cursor_fx_toggle_cb(struct tray_menu * /*item*/) {
    sunbeam::settings::set_cursor_teleport_fx(!sunbeam::settings::cursor_teleport_fx_enabled());
  }

  void tray_window_fx_toggle_cb(struct tray_menu * /*item*/) {
    sunbeam::settings::set_window_teleport_fx(!sunbeam::settings::window_teleport_fx_enabled());
  }

  void tray_dual_cursor_toggle_cb(struct tray_menu * /*item*/) {
    sunbeam::settings::set_dual_cursor_memory(!sunbeam::settings::dual_cursor_memory_enabled());
  }
  #endif

  void tray_iso_clip_toggle_cb(struct tray_menu * /*item*/) {
    auto cfg = sunbeam::settings::isolated_desktop_config();
    cfg.clipboard_sync = !cfg.clipboard_sync;
    sunbeam::settings::set_isolated_desktop_config(cfg);
  }

  void tray_iso_browser_toggle_cb(struct tray_menu * /*item*/) {
    auto cfg = sunbeam::settings::isolated_desktop_config();
    cfg.separate_browser_profile = !cfg.separate_browser_profile;
    sunbeam::settings::set_isolated_desktop_config(cfg);
  }

  void tray_iso_grace_0_cb(struct tray_menu * /*item*/) {
    auto cfg = sunbeam::settings::isolated_desktop_config();
    cfg.grace_seconds = 0;
    sunbeam::settings::set_isolated_desktop_config(cfg);
  }

  void tray_iso_grace_60_cb(struct tray_menu * /*item*/) {
    auto cfg = sunbeam::settings::isolated_desktop_config();
    cfg.grace_seconds = 60;
    sunbeam::settings::set_isolated_desktop_config(cfg);
  }

  void tray_iso_grace_300_cb(struct tray_menu * /*item*/) {
    auto cfg = sunbeam::settings::isolated_desktop_config();
    cfg.grace_seconds = 300;
    sunbeam::settings::set_isolated_desktop_config(cfg);
  }

  void tray_iso_grace_keep_cb(struct tray_menu * /*item*/) {
    auto cfg = sunbeam::settings::isolated_desktop_config();
    cfg.grace_seconds = sunbeam::isolated_session::GRACE_KEEP_FOREVER;
    sunbeam::settings::set_isolated_desktop_config(cfg);
  }

  void tray_iso_scale_auto_cb(struct tray_menu * /*item*/) {
    auto cfg = sunbeam::settings::isolated_desktop_config();
    cfg.scale_mode = sunbeam::virtual_display::scale_mode_t::auto_scale;
    sunbeam::settings::set_isolated_desktop_config(cfg);
  }

  void tray_iso_scale_100_cb(struct tray_menu * /*item*/) {
    auto cfg = sunbeam::settings::isolated_desktop_config();
    cfg.scale_mode = sunbeam::virtual_display::scale_mode_t::s100;
    sunbeam::settings::set_isolated_desktop_config(cfg);
  }

  void tray_iso_scale_125_cb(struct tray_menu * /*item*/) {
    auto cfg = sunbeam::settings::isolated_desktop_config();
    cfg.scale_mode = sunbeam::virtual_display::scale_mode_t::s125;
    sunbeam::settings::set_isolated_desktop_config(cfg);
  }

  void tray_iso_scale_150_cb(struct tray_menu * /*item*/) {
    auto cfg = sunbeam::settings::isolated_desktop_config();
    cfg.scale_mode = sunbeam::virtual_display::scale_mode_t::s150;
    sunbeam::settings::set_isolated_desktop_config(cfg);
  }

  void tray_iso_scale_175_cb(struct tray_menu * /*item*/) {
    auto cfg = sunbeam::settings::isolated_desktop_config();
    cfg.scale_mode = sunbeam::virtual_display::scale_mode_t::s175;
    sunbeam::settings::set_isolated_desktop_config(cfg);
  }

  void tray_iso_scale_200_cb(struct tray_menu * /*item*/) {
    auto cfg = sunbeam::settings::isolated_desktop_config();
    cfg.scale_mode = sunbeam::virtual_display::scale_mode_t::s200;
    sunbeam::settings::set_isolated_desktop_config(cfg);
  }

  void tray_iso_stop_cb(struct tray_menu * /*item*/) {
    sunbeam::isolated_session::stop_session_now();
  }

  #ifdef SUNSHINE_BUILD_KWIN
  void tray_cursor_fx_sun_to_moon_cb(struct tray_menu * /*item*/) {
    sunbeam::settings::set_cursor_teleport_style(sunbeam::cursor_fx::style_t::sun_to_moon);
  }

  void tray_cursor_fx_moon_to_sun_cb(struct tray_menu * /*item*/) {
    sunbeam::settings::set_cursor_teleport_style(sunbeam::cursor_fx::style_t::moon_to_sun);
  }

  void tray_window_fx_curl_dust_cb(struct tray_menu * /*item*/) {
    sunbeam::settings::set_window_teleport_style(sunbeam::cursor_fx::window_style_t::curl_dust);
  }

  void tray_window_fx_wind_powder_cb(struct tray_menu * /*item*/) {
    sunbeam::settings::set_window_teleport_style(sunbeam::cursor_fx::window_style_t::wind_powder);
  }

  void tray_window_density_50_cb(struct tray_menu * /*item*/) {
    sunbeam::settings::set_window_particle_density_percent(50);
  }

  void tray_window_density_100_cb(struct tray_menu * /*item*/) {
    sunbeam::settings::set_window_particle_density_percent(100);
  }

  void tray_window_density_150_cb(struct tray_menu * /*item*/) {
    sunbeam::settings::set_window_particle_density_percent(150);
  }

  void tray_window_density_225_cb(struct tray_menu * /*item*/) {
    sunbeam::settings::set_window_particle_density_percent(225);
  }

  void tray_window_density_300_cb(struct tray_menu * /*item*/) {
    sunbeam::settings::set_window_particle_density_percent(300);
  }

  void tray_window_size_50_cb(struct tray_menu * /*item*/) {
    sunbeam::settings::set_window_particle_size_percent(50);
  }

  void tray_window_size_70_cb(struct tray_menu * /*item*/) {
    sunbeam::settings::set_window_particle_size_percent(70);
  }

  void tray_window_size_100_cb(struct tray_menu * /*item*/) {
    sunbeam::settings::set_window_particle_size_percent(100);
  }

  void tray_window_size_140_cb(struct tray_menu * /*item*/) {
    sunbeam::settings::set_window_particle_size_percent(140);
  }

  void tray_window_size_180_cb(struct tray_menu * /*item*/) {
    sunbeam::settings::set_window_particle_size_percent(180);
  }
  #endif

  void register_sunbeam_tray_extensions_once() {
    static std::once_flag once;
    std::call_once(once, []() {
      sunbeam::settings::set_on_change_callback([]() {
        system_tray::refresh_sunbeam_menu();
      });
      sunbeam::virtual_display::set_state_change_callback([]() {
        system_tray::refresh_sunbeam_menu();
      });
      sunbeam::isolated_session::set_state_change_callback([]() {
        system_tray::refresh_sunbeam_menu();
      });
      sunbeam::tray::register_menu_extension([](std::vector<sunbeam::tray::menu_item_t> &items) {
        using sunbeam::tray::menu_item_t;

        if (sunbeam::virtual_display::is_supported()) {
          const auto vd = sunbeam::virtual_display::get_status();
          std::string status_label;
          if (!vd.enabled) {
            status_label = "Status: Off (physical monitor)";
          } else if (vd.active) {
            status_label = std::format(
              "Status: Active ({} · {}x)",
              vd.output_name,
              sunbeam::virtual_display::format_scale_arg(vd.effective_scale)
            );
          } else {
            status_label = "Status: Ready (next stream)";
          }

          using sunbeam::virtual_display::scale_mode_t;
          std::vector<menu_item_t> scale_sub {
            menu_item_t::toggle("Auto (1x / 1.5x)", vd.scale_mode == scale_mode_t::auto_scale, tray_vd_scale_auto_cb),
            menu_item_t::toggle("100%", vd.scale_mode == scale_mode_t::s100, tray_vd_scale_100_cb),
            menu_item_t::toggle("125%", vd.scale_mode == scale_mode_t::s125, tray_vd_scale_125_cb),
            menu_item_t::toggle("150%", vd.scale_mode == scale_mode_t::s150, tray_vd_scale_150_cb),
            menu_item_t::toggle("175%", vd.scale_mode == scale_mode_t::s175, tray_vd_scale_175_cb),
            menu_item_t::toggle("200%", vd.scale_mode == scale_mode_t::s200, tray_vd_scale_200_cb),
          };

          std::vector<menu_item_t> grace_sub {
            menu_item_t::toggle("Immediate (0s)", vd.grace_seconds == 0, tray_vd_grace_0_cb),
            menu_item_t::toggle("20 seconds", vd.grace_seconds == 20, tray_vd_grace_20_cb),
            menu_item_t::toggle("60 seconds", vd.grace_seconds == 60, tray_vd_grace_60_cb),
            menu_item_t::toggle("Keep until Sunbeam stops", vd.grace_seconds < 0, tray_vd_grace_keep_cb),
          };

          std::vector<menu_item_t> vd_sub {
            menu_item_t::info(std::move(status_label)),
            menu_item_t::toggle("Enabled", vd.enabled, tray_vd_toggle_cb),
            menu_item_t::separator(),
            menu_item_t::submenu_item("Scale", std::move(scale_sub)),
            menu_item_t::submenu_item("Keep-Alive Grace", std::move(grace_sub)),
          };
          items.push_back(menu_item_t::submenu_item("Virtual Display", std::move(vd_sub)));
        }

        if (sunbeam::isolated_session::is_supported()) {
          const auto iso = sunbeam::isolated_session::get_status();
          std::string iso_status = "Status: Idle";
          if (iso.active_stream) {
            iso_status = "Status: Active Stream";
          } else if (iso.running) {
            iso_status = "Status: Running (background)";
          }

          using sunbeam::virtual_display::scale_mode_t;
          std::vector<menu_item_t> iso_scale_sub {
            menu_item_t::toggle("Auto (1x / 1.5x)", iso.scale_mode == scale_mode_t::auto_scale, tray_iso_scale_auto_cb),
            menu_item_t::toggle("100%", iso.scale_mode == scale_mode_t::s100, tray_iso_scale_100_cb),
            menu_item_t::toggle("125%", iso.scale_mode == scale_mode_t::s125, tray_iso_scale_125_cb),
            menu_item_t::toggle("150%", iso.scale_mode == scale_mode_t::s150, tray_iso_scale_150_cb),
            menu_item_t::toggle("175%", iso.scale_mode == scale_mode_t::s175, tray_iso_scale_175_cb),
            menu_item_t::toggle("200%", iso.scale_mode == scale_mode_t::s200, tray_iso_scale_200_cb),
          };
          std::vector<menu_item_t> iso_grace_sub {
            menu_item_t::toggle("Off (stop on exit)", iso.grace_seconds == 0, tray_iso_grace_0_cb),
            menu_item_t::toggle("60 seconds", iso.grace_seconds == 60, tray_iso_grace_60_cb),
            menu_item_t::toggle("5 minutes", iso.grace_seconds == 300, tray_iso_grace_300_cb),
            menu_item_t::toggle("Keep alive", iso.grace_seconds < 0, tray_iso_grace_keep_cb),
          };
          auto stop_item = menu_item_t::action("Stop Isolated Session", tray_iso_stop_cb);
          stop_item.disabled = !iso.running;

          std::vector<menu_item_t> iso_sub {
            menu_item_t::info(std::move(iso_status)),
            menu_item_t::toggle("Clipboard Sync", iso.clipboard_sync, tray_iso_clip_toggle_cb),
            menu_item_t::toggle("Separate Browser Profile", iso.separate_browser_profile, tray_iso_browser_toggle_cb),
            menu_item_t::separator(),
            menu_item_t::submenu_item("Scale", std::move(iso_scale_sub)),
            menu_item_t::submenu_item("Keep Alive", std::move(iso_grace_sub)),
            menu_item_t::separator(),
            std::move(stop_item),
          };
          items.push_back(menu_item_t::submenu_item("Isolated Desktop", std::move(iso_sub)));
        }

        if (sunbeam::monitor_mover::is_supported()) {
          const auto monitors = sunbeam::monitor_mover::enumerate_monitors();
          const auto windows = sunbeam::monitor_mover::enumerate_windows(15);
          std::vector<mover_action_t> next_actions;
          std::vector<menu_item_t> mm_sub;
          mm_sub.push_back(menu_item_t::action("Send Active Window -> Stream / Next (Win+Alt+S)", tray_mm_quick_send_cb));
          mm_sub.push_back(menu_item_t::action("Quick Monitor Picker... (Win+Alt+M)", tray_mm_picker_cb));

          if (monitors.size() >= 2 && !windows.empty()) {
            mm_sub.push_back(menu_item_t::separator());
            for (const auto &win : windows) {
              std::vector<menu_item_t> win_mon_sub;
              for (std::size_t i = 0; i < monitors.size(); ++i) {
                const auto &mon = monitors[i];
                next_actions.push_back(mover_action_t {
                  .hwnd = win.handle,
                  .device_name = mon.device_name,
                });
                void *ctx = reinterpret_cast<void *>(next_actions.size());
                win_mon_sub.push_back(menu_item_t::toggle(
                  sunbeam::monitor_mover::format_monitor_label(i + 1, mon),
                  mon.device_name == win.monitor_device_name,
                  tray_mm_move_window_cb,
                  ctx
                ));
              }
              mm_sub.push_back(menu_item_t::submenu_item(
                sunbeam::monitor_mover::format_window_menu_label(win.title, 44),
                std::move(win_mon_sub)
              ));
            }
          } else if (monitors.size() < 2) {
            mm_sub.push_back(menu_item_t::separator());
            mm_sub.push_back(menu_item_t::info("Only one monitor detected"));
          }

          {
            std::lock_guard lg {mover_actions_mutex()};
            mover_actions() = std::move(next_actions);
          }

          mm_sub.push_back(menu_item_t::separator());
          mm_sub.push_back(menu_item_t::action("Refresh Window List", tray_mm_refresh_cb));
          mm_sub.push_back(menu_item_t::toggle(
            "Hotkeys & Monitor Mover",
            sunbeam::settings::monitor_mover_enabled(),
            tray_mm_toggle_enabled_cb
          ));
          mm_sub.push_back(menu_item_t::toggle(
            "System Menu Companion (Shift+Right-Click)",
            sunbeam::settings::monitor_mover_system_menu_companion(),
            tray_mm_toggle_companion_cb
          ));
          items.push_back(menu_item_t::submenu_item("Move Window to Monitor", std::move(mm_sub)));
        }

  #ifdef SUNSHINE_BUILD_KWIN
        const bool fx_on = sunbeam::settings::cursor_teleport_fx_enabled();
        const bool win_fx_on = sunbeam::settings::window_teleport_fx_enabled();
        const bool dual_on = sunbeam::settings::dual_cursor_memory_enabled();
        const auto fx_style = sunbeam::settings::cursor_teleport_style();
        const auto win_style = sunbeam::settings::window_teleport_style();
        const auto win_density_pct = sunbeam::settings::window_particle_density_percent();
        const auto win_size_pct = sunbeam::settings::window_particle_size_percent();
        std::vector<menu_item_t> win_style_sub {
          menu_item_t::toggle(
            "Curl Turbulence Dust",
            win_style == sunbeam::cursor_fx::window_style_t::curl_dust,
            tray_window_fx_curl_dust_cb
          ),
          menu_item_t::toggle(
            "Wind-Swept Powder & Ash",
            win_style == sunbeam::cursor_fx::window_style_t::wind_powder,
            tray_window_fx_wind_powder_cb
          ),
        };
        std::vector<menu_item_t> win_density_sub {
          menu_item_t::toggle("50%", win_density_pct == 50, tray_window_density_50_cb),
          menu_item_t::toggle("100%", win_density_pct == 100, tray_window_density_100_cb),
          menu_item_t::toggle("150% (Default)", win_density_pct == 150, tray_window_density_150_cb),
          menu_item_t::toggle("225%", win_density_pct == 225, tray_window_density_225_cb),
          menu_item_t::toggle("300%", win_density_pct == 300, tray_window_density_300_cb),
        };
        std::vector<menu_item_t> win_size_sub {
          menu_item_t::toggle("50% (Ultra Fine)", win_size_pct == 50, tray_window_size_50_cb),
          menu_item_t::toggle("70% (Fine)", win_size_pct == 70, tray_window_size_70_cb),
          menu_item_t::toggle("100% (Standard)", win_size_pct == 100, tray_window_size_100_cb),
          menu_item_t::toggle("140%", win_size_pct == 140, tray_window_size_140_cb),
          menu_item_t::toggle("180%", win_size_pct == 180, tray_window_size_180_cb),
        };
        std::vector<menu_item_t> sub {
          menu_item_t::toggle("Cursor Teleport", fx_on, tray_cursor_fx_toggle_cb),
          menu_item_t::toggle("Window Teleport", win_fx_on, tray_window_fx_toggle_cb),
          menu_item_t::toggle("Dual Cursor Memory", dual_on, tray_dual_cursor_toggle_cb),
          menu_item_t::separator(),
          menu_item_t::submenu_item("Window Effect", std::move(win_style_sub)),
          menu_item_t::submenu_item("Particle Density", std::move(win_density_sub)),
          menu_item_t::submenu_item("Particle Size", std::move(win_size_sub)),
          menu_item_t::separator(),
          menu_item_t::toggle(
            "Sunbeam -> Moonbeam (Gold -> Purple)",
            fx_style == sunbeam::cursor_fx::style_t::sun_to_moon,
            tray_cursor_fx_sun_to_moon_cb
          ),
          menu_item_t::toggle(
            "Moonbeam -> Sunbeam (Purple -> Gold)",
            fx_style == sunbeam::cursor_fx::style_t::moon_to_sun,
            tray_cursor_fx_moon_to_sun_cb
          ),
        };
        items.push_back(menu_item_t::submenu_item("Teleport FX", std::move(sub)));
  #endif
      });
    });
  }
  #endif

  int init_tray_with_stop_token(const std::stop_token stop_token) {
  #ifdef _WIN32
    // If we're running as SYSTEM, Explorer.exe will not have permission to open our thread handle
    // to monitor for thread termination. If Explorer fails to open our thread, our tray icon
    // will persist forever if we terminate unexpectedly. To avoid this, we will modify our thread
    // DACL to add an ACE that allows SYNCHRONIZE access to Everyone.
    {
      PACL old_dacl;
      PSECURITY_DESCRIPTOR sd;
      auto security_error = GetSecurityInfo(GetCurrentThread(), SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &old_dacl, nullptr, &sd);
      if (security_error != ERROR_SUCCESS) {
        BOOST_LOG(warning) << "GetSecurityInfo() failed: "sv << security_error;
        return 1;
      }

      auto free_sd = util::fail_guard([sd]() {
        LocalFree(sd);
      });

      SID_IDENTIFIER_AUTHORITY sid_authority = SECURITY_WORLD_SID_AUTHORITY;
      PSID world_sid;
      if (!AllocateAndInitializeSid(&sid_authority, 1, SECURITY_WORLD_RID, 0, 0, 0, 0, 0, 0, 0, &world_sid)) {
        security_error = GetLastError();
        BOOST_LOG(warning) << "AllocateAndInitializeSid() failed: "sv << security_error;
        return 1;
      }

      auto free_sid = util::fail_guard([world_sid]() {
        FreeSid(world_sid);
      });

      EXPLICIT_ACCESS ea {};
      ea.grfAccessPermissions = SYNCHRONIZE;
      ea.grfAccessMode = GRANT_ACCESS;
      ea.grfInheritance = NO_INHERITANCE;
      ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
      ea.Trustee.ptstrName = (LPSTR) world_sid;

      PACL new_dacl;
      security_error = SetEntriesInAcl(1, &ea, old_dacl, &new_dacl);
      if (security_error != ERROR_SUCCESS) {
        BOOST_LOG(warning) << "SetEntriesInAcl() failed: "sv << security_error;
        return 1;
      }

      auto free_new_dacl = util::fail_guard([new_dacl]() {
        LocalFree(new_dacl);
      });

      security_error = SetSecurityInfo(GetCurrentThread(), SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, new_dacl, nullptr);
      if (security_error != ERROR_SUCCESS) {
        BOOST_LOG(warning) << "SetSecurityInfo() failed: "sv << security_error;
        return 1;
      }
    }

    // Wait for the shell to be initialized before registering the tray icon.
    // This ensures the tray icon works reliably after a logoff/logon cycle.
    while (GetShellWindow() == nullptr && !stop_token.stop_requested()) {
      Sleep(1000);
    }
    if (stop_token.stop_requested()) {
      return 1;
    }
  #endif

    resolve_tray_icon_paths();

    tray_set_log_callback(qt_log_to_boost);

    tray_set_app_info(sunbeam::tray::APP_ID, sunbeam::tray::APP_NAME, sunbeam::tray::DESKTOP_FILE);

    {
      const std::scoped_lock lock(tray_state_mutex());
      if (stop_token.stop_requested()) {
        return 1;
      }
  #if defined(__linux__) || defined(_WIN32)
      register_sunbeam_tray_extensions_once();
  #endif
      tray.menu = sunbeam::tray::rebuild_tray_menu(sunbeam_tray_callbacks());
  #ifdef __APPLE__
      const int result = tray_init_with_options(&tray, TRAY_OPTION_TEMPLATE_ICON);
  #else
      const int result = tray_init(&tray);
  #endif
      if (result < 0) {
        BOOST_LOG(warning) << "Failed to create system tray"sv;
        return 1;
      }

      tray_initialized_state().store(true);
    }

    BOOST_LOG(info) << "System tray created"sv;
    return 0;
  }

  int init_tray() {
    return init_tray_with_stop_token({});
  }

  int process_tray_events() {
    if (!tray_initialized_state().load()) {
      BOOST_LOG(error) << "System tray is not initialized"sv;
      return 1;
    }

    // Block until an event is processed or tray_quit() is called
    return tray_loop(1);
  }

  void run_tray_until_exit(const std::shared_ptr<safe::event_t<bool>> &shutdown_event) {
    if (!tray_initialized_state().load()) {
      BOOST_LOG(info) << "System tray is unavailable; continuing without it"sv;
      shutdown_event->view();
      return;
    }

    while (process_tray_events() == 0);
    shutdown_event->raise(true);
  }

  int end_tray() {
    auto &worker = tray_worker_thread();
    worker.request_stop();

    {
      const std::scoped_lock lock(tray_state_mutex());
      if (tray_initialized_state().exchange(false)) {
        tray_exit();
      }
    }

    if (worker.joinable() && worker.get_id() != std::this_thread::get_id()) {
      worker.join();
    }
    return 0;
  }

  void update_tray_playing(std::string app_name) {
    const std::scoped_lock lock(tray_state_mutex());
    if (!tray_initialized_state().load()) {
      return;
    }

    tray.notification_title = nullptr;
    tray.notification_text = nullptr;
    tray.notification_cb = nullptr;
    tray.notification_icon = nullptr;
    tray.icon = tray.allIconPaths[2];
    tray_update(&tray);
    tray.icon = tray.allIconPaths[2];
    tray.notification_title = "Stream Started";

    // The tray keeps a pointer to the text, so it lives in static storage; set it on every call.
    static std::string msg;
    msg = std::format("Streaming started for {}", app_name);
    tray.notification_text = msg.c_str();
    tray.tooltip = msg.c_str();
    tray.notification_icon = notification_icon_path(2);
    tray_update(&tray);
  }

  void update_tray_pausing(std::string app_name) {
    const std::scoped_lock lock(tray_state_mutex());
    if (!tray_initialized_state().load()) {
      return;
    }

    tray.notification_title = nullptr;
    tray.notification_text = nullptr;
    tray.notification_cb = nullptr;
    tray.notification_icon = nullptr;
    tray.icon = tray.allIconPaths[3];
    tray_update(&tray);

    // The tray keeps a pointer to the text, so it lives in static storage; set it on every call.
    static std::string msg;
    msg = std::format("Streaming paused for {}", app_name);
    tray.icon = tray.allIconPaths[3];
    tray.notification_title = "Stream Paused";
    tray.notification_text = msg.c_str();
    tray.tooltip = msg.c_str();
    tray.notification_icon = notification_icon_path(3);
    tray_update(&tray);
  }

  void update_tray_stopped(std::string app_name) {
    const std::scoped_lock lock(tray_state_mutex());
    if (!tray_initialized_state().load()) {
      return;
    }

    tray.notification_title = nullptr;
    tray.notification_text = nullptr;
    tray.notification_cb = nullptr;
    tray.notification_icon = nullptr;
    tray.icon = tray.allIconPaths[0];
    tray_update(&tray);

    // The tray keeps a pointer to the text, so it lives in static storage; set it on every call.
    static std::string msg;
    msg = std::format("Application {} successfully stopped", app_name);
    tray.icon = tray.allIconPaths[0];
    tray.notification_icon = notification_icon_path(0);
    tray.notification_title = "Application Stopped";
    tray.notification_text = msg.c_str();
    tray.tooltip = sunbeam::tray::APP_NAME;
    tray_update(&tray);
  }

  void update_tray_require_pin() {
    const std::scoped_lock lock(tray_state_mutex());
    if (!tray_initialized_state().load()) {
      return;
    }

    tray.notification_title = nullptr;
    tray.notification_text = nullptr;
    tray.notification_cb = nullptr;
    tray.notification_icon = nullptr;
    tray.icon = tray.allIconPaths[0];
    tray_update(&tray);
    tray.icon = tray.allIconPaths[0];
    tray.notification_title = "Incoming Pairing Request";
    tray.notification_text = "Click here to complete the pairing process";
    tray.notification_icon = notification_icon_path(1);
    tray.tooltip = sunbeam::tray::APP_NAME;
    tray.notification_cb = []() {
      launch_ui("/pin");
    };
    tray_update(&tray);
  }

  // Threading functions available on all platforms
  /**
   * @brief Run the managed system tray event loop.
   *
   * @param stop_token Stop token owned by the tray worker thread.
   */
  static void tray_thread_worker(const std::stop_token stop_token) {
    platf::set_thread_name("system_tray");
    BOOST_LOG(info) << "System tray thread started"sv;

    // Initialize the tray in this thread
    if (init_tray_with_stop_token(stop_token) != 0) {
      if (!stop_token.stop_requested()) {
        BOOST_LOG(error) << "Failed to initialize tray in thread"sv;
      }
      return;
    }

    // Main tray event loop
    while (!stop_token.stop_requested() && process_tray_events() == 0) {
      // Continue until the tray requests shutdown or event processing stops.
    }

    {
      const std::scoped_lock lock(tray_state_mutex());
      tray_initialized_state().store(false);
    }

    BOOST_LOG(info) << "System tray thread ended"sv;
  }

  int init_tray_threaded() {
    try {
      auto &worker = tray_worker_thread();
      if (worker.joinable()) {
        BOOST_LOG(error) << "System tray thread is already running"sv;
        return 1;
      }
      worker = std::jthread(tray_thread_worker);

      BOOST_LOG(info) << "System tray thread initialized successfully"sv;
      return 0;
    } catch (const std::system_error &e) {
      BOOST_LOG(error) << "Failed to create tray thread: " << e.what();
      return 1;
    }
  }

}  // namespace system_tray
#endif
