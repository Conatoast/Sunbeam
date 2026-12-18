/**
 * @file src/sunbeam_tray.cpp
 * @brief Definitions for Sunbeam tray branding and extensible right-click menu construction.
 */

// standard includes
#include <mutex>
#include <utility>

// local includes
#include "sunbeam_tray.h"
#include "sunbeam_update.h"

namespace sunbeam::tray {
  std::string format_version_label(const std::string_view version) {
    if (version.empty() || version == "0.0.0") {
      return APP_NAME;
    }
    std::string label {APP_NAME};
    label.append(" v");
    label.append(version);
    return label;
  }

  std::string current_version_label() {
    return format_version_label(sunbeam::update::check_status().version);
  }

#if defined(SUNSHINE_TRAY) && SUNSHINE_TRAY >= 1
  namespace {
    /**
     * @brief Access the mutex protecting menu storage and registered extensions.
     *
     * @return Process-wide tray menu mutex.
     */
    std::mutex &menu_mutex() {
      static std::mutex mutex;
      return mutex;
    }

    /**
     * @brief Access the list of registered menu extension callbacks.
     *
     * @return Mutable vector of registered menu extensions.
     */
    std::vector<menu_extension_t> &menu_extensions() {
      static std::vector<menu_extension_t> extensions;
      return extensions;
    }

    /**
     * @brief Access the process-wide compiled tray menu storage.
     *
     * @return Singleton menu_storage_t backing the active C tray struct.
     */
    menu_storage_t &global_menu_storage() {
      static menu_storage_t storage;
      return storage;
    }
  }  // namespace

  menu_item_t menu_item_t::separator() {
    return menu_item_t {.text = "-"};
  }

  menu_item_t menu_item_t::action(std::string label, const menu_callback_t cb, void *const context) {
    return menu_item_t {
      .text = std::move(label),
      .cb = cb,
      .context = context,
    };
  }

  menu_item_t menu_item_t::info(std::string label) {
    return menu_item_t {
      .text = std::move(label),
      .disabled = true,
    };
  }

  menu_item_t menu_item_t::toggle(std::string label, const bool checked, const menu_callback_t cb, void *const context) {
    return menu_item_t {
      .text = std::move(label),
      .checkbox = true,
      .checked = checked,
      .cb = cb,
      .context = context,
    };
  }

  menu_item_t menu_item_t::submenu_item(std::string label, std::vector<menu_item_t> children) {
    return menu_item_t {
      .text = std::move(label),
      .submenu = std::move(children),
    };
  }

  menu_item_t menu_item_t::external_submenu_item(std::string label, struct tray_menu *const submenu_ptr) {
    return menu_item_t {
      .text = std::move(label),
      .external_submenu = submenu_ptr,
    };
  }

  const char *menu_storage_t::store_string(const std::string &text) {
    strings_.push_back(text);
    return strings_.back().c_str();
  }

  struct tray_menu *menu_storage_t::compile_level(const std::vector<menu_item_t> &items) {
    arrays_.emplace_back();
    const std::size_t array_index = arrays_.size() - 1;
    std::vector<struct tray_menu> compiled;
    compiled.reserve(items.size() + 1);

    for (const auto &item : items) {
      struct tray_menu entry {};
      entry.text = store_string(item.text);
      entry.disabled = item.disabled ? 1 : 0;
      entry.checked = item.checked ? 1 : 0;
      entry.checkbox = item.checkbox ? 1 : 0;
      entry.cb = item.cb;
      entry.context = item.context;
      if (item.external_submenu != nullptr) {
        entry.submenu = item.external_submenu;
      } else if (!item.submenu.empty()) {
        entry.submenu = compile_level(item.submenu);
      }
      compiled.push_back(entry);
    }

    compiled.push_back(tray_menu {});
    arrays_[array_index] = std::move(compiled);
    return arrays_[array_index].data();
  }

  struct tray_menu *menu_storage_t::compile(const std::vector<menu_item_t> &items) {
    strings_.clear();
    arrays_.clear();
    root_ = compile_level(items);
    return root_;
  }

  struct tray_menu *menu_storage_t::root() {
    return root_;
  }

  const struct tray_menu *menu_storage_t::root() const {
    return root_;
  }

  void register_menu_extension(menu_extension_t extension) {
    if (!extension) {
      return;
    }
    const std::scoped_lock lock(menu_mutex());
    menu_extensions().push_back(std::move(extension));
  }

  void clear_menu_extensions() {
    const std::scoped_lock lock(menu_mutex());
    menu_extensions().clear();
  }

  std::vector<menu_item_t> build_menu_spec(const core_callbacks_t &callbacks, const std::string_view version_label) {
    std::vector<menu_item_t> items;
    items.push_back(menu_item_t::action("Open Sunbeam", callbacks.open_ui));
    items.push_back(menu_item_t::separator());
    items.push_back(menu_item_t::info(std::string {version_label}));

    {
      std::vector<menu_extension_t> extensions_copy;
      {
        const std::scoped_lock lock(menu_mutex());
        extensions_copy = menu_extensions();
      }
      for (const auto &extension : extensions_copy) {
        extension(items);
      }
    }

    items.push_back(menu_item_t::separator());
    if (callbacks.virtualhid_submenu != nullptr) {
      items.push_back(menu_item_t::external_submenu_item("Virtual HID Broker", callbacks.virtualhid_submenu));
      items.push_back(menu_item_t::separator());
    }
    if (callbacks.reset_display != nullptr) {
      items.push_back(menu_item_t::action("Reset Display Device Config", callbacks.reset_display));
    }
    items.push_back(menu_item_t::action("Restart", callbacks.restart));
    items.push_back(menu_item_t::action("Quit", callbacks.quit));
    return items;
  }

  struct tray_menu *rebuild_tray_menu(const core_callbacks_t &callbacks) {
    const auto spec = build_menu_spec(callbacks, current_version_label());
    const std::scoped_lock lock(menu_mutex());
    return global_menu_storage().compile(spec);
  }
#endif
}  // namespace sunbeam::tray
