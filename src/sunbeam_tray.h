/**
 * @file src/sunbeam_tray.h
 * @brief Sunbeam tray branding, icon paths, and extensible right-click menu builder.
 */
#pragma once

// standard includes
#include <deque>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#if defined(SUNSHINE_TRAY) && SUNSHINE_TRAY >= 1
  // lib includes
  #include <tray.h>
#endif

/**
 * @brief Sunbeam system tray branding, icon selection, and extensible menu management.
 */
namespace sunbeam::tray {
  inline constexpr const char *APP_NAME = "Sunbeam";  ///< User-visible application name for tray tooltips and notifications.
  inline constexpr const char *APP_ID = "sunbeam";  ///< Technical application identifier for D-Bus and desktop integration.
  inline constexpr const char *DESKTOP_FILE = "sunbeam.desktop";  ///< Desktop file name registered with the tray backend.

  inline constexpr const char *ICON_IDLE = SUNSHINE_ASSETS_DIR "/sunbeam-tray.svg";  ///< Default idle Sunbeam tray icon path.
  inline constexpr const char *ICON_LOCKED = SUNSHINE_ASSETS_DIR "/sunbeam-tray-locked.svg";  ///< Pairing/locked Sunbeam tray icon path.
  inline constexpr const char *ICON_PLAYING = SUNSHINE_ASSETS_DIR "/sunbeam-tray-playing.svg";  ///< Streaming Sunbeam tray icon path.
  inline constexpr const char *ICON_PAUSING = SUNSHINE_ASSETS_DIR "/sunbeam-tray-pausing.svg";  ///< Paused Sunbeam tray icon path.

  /**
   * @brief Format a raw version string into a tray menu label.
   *
   * @param version Raw version string (e.g. "0.1.0-beta.2").
   * @return Formatted label such as "Sunbeam v0.1.0-beta.2", or "Sunbeam" when unset or "0.0.0".
   */
  std::string format_version_label(std::string_view version);

  /**
   * @brief Query the running Sunbeam version and format it for the tray menu.
   *
   * @return Formatted version label for the current Sunbeam host.
   */
  std::string current_version_label();

#if defined(SUNSHINE_TRAY) && SUNSHINE_TRAY >= 1
  /**
   * @brief Callback signature invoked when a tray menu item is activated.
   */
  using menu_callback_t = void (*)(struct tray_menu *);

  /**
   * @brief Declarative descriptor for a tray menu item or submenu.
   */
  struct menu_item_t {
    std::string text;  ///< Display label, or "-" for a separator.
    bool disabled = false;  ///< Whether the item is non-interactive.
    bool checkbox = false;  ///< Whether the item renders as a checkable toggle.
    bool checked = false;  ///< Initial checked state when checkbox is true.
    menu_callback_t cb = nullptr;  ///< Activation callback, or nullptr for informational/parent items.
    void *context = nullptr;  ///< Opaque user context pointer forwarded to the callback.
    struct tray_menu *external_submenu = nullptr;  ///< Optional externally-owned submenu array.
    std::vector<menu_item_t> submenu;  ///< Owned child menu descriptors.

    /**
     * @brief Create a menu separator descriptor.
     *
     * @return Separator menu item.
     */
    static menu_item_t separator();

    /**
     * @brief Create an interactive action menu item.
     *
     * @param label User-visible item text.
     * @param cb Callback invoked on click.
     * @param context Optional context pointer stored on the item.
     * @return Action menu item.
     */
    static menu_item_t action(std::string label, menu_callback_t cb, void *context = nullptr);

    /**
     * @brief Create a disabled informational menu item.
     *
     * @param label User-visible informational text.
     * @return Disabled informational menu item.
     */
    static menu_item_t info(std::string label);

    /**
     * @brief Create a checkable toggle menu item.
     *
     * @param label User-visible toggle text.
     * @param checked Whether the toggle starts checked.
     * @param cb Callback invoked when toggled.
     * @param context Optional context pointer stored on the item.
     * @return Checkable menu item.
     */
    static menu_item_t toggle(std::string label, bool checked, menu_callback_t cb, void *context = nullptr);

    /**
     * @brief Create a parent item with an owned nested submenu.
     *
     * @param label User-visible parent item text.
     * @param children Child items rendered in the submenu.
     * @return Submenu parent item.
     */
    static menu_item_t submenu_item(std::string label, std::vector<menu_item_t> children);

    /**
     * @brief Create a parent item referencing an externally-owned tray_menu array.
     *
     * @param label User-visible parent item text.
     * @param submenu_ptr Pointer to a null-terminated external tray_menu array.
     * @return Submenu parent item.
     */
    static menu_item_t external_submenu_item(std::string label, struct tray_menu *submenu_ptr);
  };

  /**
   * @brief Core host callbacks wired into the default Sunbeam tray menu.
   */
  struct core_callbacks_t {
    menu_callback_t open_ui = nullptr;  ///< Opens the Sunbeam web UI.
    menu_callback_t reset_display = nullptr;  ///< Optional Windows display-device persistence reset.
    menu_callback_t restart = nullptr;  ///< Restarts the host service/process.
    menu_callback_t quit = nullptr;  ///< Exits the host process.
    struct tray_menu *virtualhid_submenu = nullptr;  ///< Optional Windows/macOS Virtual HID Broker submenu.
  };

  /**
   * @brief Hook function that appends or modifies custom items in the Sunbeam tray menu.
   */
  using menu_extension_t = std::function<void(std::vector<menu_item_t> &)>;

  /**
   * @brief Owns stable C-compatible tray_menu arrays and backing strings.
   */
  class menu_storage_t {
  public:
    /**
     * @brief Compile a tree of menu_item_t descriptors into null-terminated tray_menu arrays.
     *
     * @param items Top-level menu item descriptors.
     * @return Pointer to the compiled root tray_menu array.
     */
    struct tray_menu *compile(const std::vector<menu_item_t> &items);

    /**
     * @brief Access the compiled root menu array.
     *
     * @return Mutable pointer to the compiled root tray_menu array, or nullptr if uncompiled.
     */
    struct tray_menu *root();

    /**
     * @brief Access the compiled root menu array for read-only inspection.
     *
     * @return Const pointer to the compiled root tray_menu array, or nullptr if uncompiled.
     */
    const struct tray_menu *root() const;

  private:
    /**
     * @brief Compile one menu level and return a stable pointer to its null-terminated array.
     *
     * @param items Descriptors for this menu level.
     * @return Pointer to the compiled tray_menu array for this level.
     */
    struct tray_menu *compile_level(const std::vector<menu_item_t> &items);

    /**
     * @brief Store a string in stable deque storage and return its C-string pointer.
     *
     * @param text String to store.
     * @return Null-terminated pointer valid for the lifetime of the compiled menu.
     */
    const char *store_string(const std::string &text);

    std::deque<std::string> strings_;  ///< Stable backing storage for all menu item labels.
    std::deque<std::vector<struct tray_menu>> arrays_;  ///< Stable backing storage for root and submenu arrays.
    struct tray_menu *root_ = nullptr;  ///< Cached pointer to the compiled root menu array.
  };

  /**
   * @brief Register an extension callback to inject custom right-click menu items.
   *
   * @param extension Callback invoked with the middle menu item list during menu builds.
   */
  void register_menu_extension(menu_extension_t extension);

  /**
   * @brief Remove all registered tray menu extension callbacks.
   */
  void clear_menu_extensions();

  /**
   * @brief Build the declarative Sunbeam tray menu specification.
   *
   * @param callbacks Core host action callbacks and optional platform submenus.
   * @param version_label Preformatted Sunbeam version label shown in the menu.
   * @return Ordered list of top-level menu descriptors.
   */
  std::vector<menu_item_t> build_menu_spec(const core_callbacks_t &callbacks, std::string_view version_label);

  /**
   * @brief Rebuild the process-wide C tray menu array using the current version and extensions.
   *
   * @param callbacks Core host action callbacks and optional platform submenus.
   * @return Pointer to the null-terminated root tray_menu array.
   */
  struct tray_menu *rebuild_tray_menu(const core_callbacks_t &callbacks);
#endif
}  // namespace sunbeam::tray
