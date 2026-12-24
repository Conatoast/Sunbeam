/**
 * @file src/sunbeam_apps.cpp
 * @brief Public API facade for paired-client host app management (/sunbeam-apps),
 *        coordinating store persistence, discovery, and bounded icon materialization/caching.
 */

// standard includes
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// lib includes
#include <nlohmann/json.hpp>

// local includes
#include "logging.h"
#include "process.h"
#include "sunbeam_apps.h"
#include "sunbeam_apps_discover.h"
#include "sunbeam_apps_icons.h"
#include "sunbeam_apps_store.h"
#include "sunbeam_string_utils.h"

namespace fs = std::filesystem;

namespace sunbeam::apps {
  namespace {
    std::optional<fs::path> lookup_discovered_icon(std::string_view key) {
      auto &cache = icons::global_icon_cache();
      if (auto cached = cache.get_path(key)) {
        return cached;
      }
      // Populate cache on cold call
      (void) discover_apps_json({});
      return cache.get_path(key);
    }
  }  // namespace

  std::optional<fs::path> materialize_icon_to_png(
    const fs::path &src,
    const fs::path &covers_dir,
    std::string_view slug
  ) {
    return icons::materialize_icon_to_png(src, covers_dir, slug);
  }

  std::string list_apps_json(const std::string &apps_file_path) {
    const std::string path = store::resolve_apps_path(apps_file_path);
    const bool is_live = apps_file_path.empty();

    nlohmann::json tree;
    {
      std::lock_guard lg {apps_file_mutex()};
      try {
        tree = store::load_apps_tree_locked(path);
      } catch (const std::exception &e) {
        BOOST_LOG(warning) << "SunbeamApps list_apps_json failed: " << e.what();
        tree = nlohmann::json {
          {"env", nlohmann::json::object()},
          {"apps", nlohmann::json::array()},
        };
      }
    }

    nlohmann::json out_apps = nlohmann::json::array();
    auto &apps = tree["apps"];
    for (std::size_t i = 0; i < apps.size(); ++i) {
      if (!apps[i].is_object()) {
        continue;
      }
      nlohmann::json entry = apps[i];
      store::normalize_app_for_read(entry);
      entry["index"] = static_cast<int>(i);

      const std::string name = entry.contains("name") && entry["name"].is_string()
                                 ? entry["name"].get<std::string>()
                                 : "";
      const std::string img = entry.contains("image-path") && entry["image-path"].is_string()
                                ? entry["image-path"].get<std::string>()
                                : "";

      std::optional<int> id_opt;
      if (is_live) {
        id_opt = store::resolve_live_app_id(name, i);
      } else {
        auto [base_id, _] = proc::calculate_app_id(name, img, static_cast<int>(i));
        id_opt = store::parse_app_id_int(base_id);
      }
      if (id_opt) {
        entry["id"] = *id_opt;
      }
      out_apps.push_back(std::move(entry));
    }

    nlohmann::json body = {
      {"sunbeam", true},
      {"schemaVersion", 1},
      {"canDiscover", true},
      {"canWrite", true},
      {"canCloseAppOnQuit", true},
      {"runningAppId", is_live ? proc::proc.running() : 0},
      {"apps", std::move(out_apps)},
    };
    return body.dump();
  }

  std::string discover_apps_json(const discover_options_t &opts) {
    std::vector<discover::discovered_entry_t> items;
    std::vector<std::pair<std::string, fs::path>> icon_entries;
    discover::discover_apps(opts, items, icon_entries);

    icons::global_icon_cache().replace_paths(icon_entries);

    nlohmann::json json_items = nlohmann::json::array();
    for (const auto &it : items) {
      nlohmann::json obj = {
        {"key", it.key},
        {"category", it.category},
        {"name", it.name},
        {"source", it.source},
        {"launchMode", it.launch_mode},
        {"hasIcon", it.icon_source.has_value()},
      };
      if (!it.detached.empty()) {
        obj["detached"] = it.detached;
      }
      if (!it.image_path.empty()) {
        obj["image-path"] = it.image_path;
      }
      if (it.sunbeam_isolated) {
        obj["sunbeam-isolated"] = true;
      }
      if (it.prep_cmd.is_array() && !it.prep_cmd.empty()) {
        obj["prep-cmd"] = it.prep_cmd;
      }
      json_items.push_back(std::move(obj));
    }

    nlohmann::json body = {
      {"sunbeam", true},
      {"items", std::move(json_items)},
    };
    return body.dump();
  }

  bool read_discovered_icon_bytes(
    std::string_view key,
    std::string &out_bytes,
    std::string &out_content_type
  ) {
    out_bytes.clear();
    out_content_type.clear();
    if (key.empty()) {
      return false;
    }

    const auto src_opt = lookup_discovered_icon(key);
    if (!src_opt) {
      return false;
    }
    return icons::read_icon_bytes_for_path(key, *src_opt, out_bytes, out_content_type, &icons::global_icon_cache());
  }

  bool save_app_json(
    std::string_view body,
    std::string &out_json,
    std::string &out_error,
    const std::string &apps_file_path,
    bool do_refresh
  ) {
    out_json.clear();
    out_error.clear();

    nlohmann::json input = nlohmann::json::parse(body, nullptr, false);
    if (input.is_discarded() || !input.is_object()) {
      out_error = "Invalid JSON body: expected object";
      return false;
    }

    if (!input.contains("name") || !input["name"].is_string()) {
      out_error = "Field 'name' is required";
      return false;
    }
    const std::string name = sunbeam::string_utils::trim_ascii(input["name"].get<std::string>());
    if (name.empty()) {
      out_error = "Field 'name' cannot be empty";
      return false;
    }
    input["name"] = name;

    if (!input.contains("index") || !input["index"].is_number_integer()) {
      out_error = "Field 'index' must be an integer (-1 to add)";
      return false;
    }
    const int index = input["index"].get<int>();

    std::string discover_key;
    if (input.contains("discover-key") && input["discover-key"].is_string()) {
      discover_key = sunbeam::string_utils::trim_ascii(input["discover-key"].get<std::string>());
    }

    input.erase("index");
    input.erase("id");
    input.erase("discover-key");
    store::normalize_app_for_write(input);

    const std::string path = store::resolve_apps_path(apps_file_path);
    const fs::path covers_dir = fs::path(path).parent_path() / "covers";

    // Materialize discovered icon into covers/ as a PNG when no explicit image-path is supplied.
    if (!input.contains("image-path") && !discover_key.empty()) {
      if (auto src_opt = lookup_discovered_icon(discover_key)) {
        if (auto png = materialize_icon_to_png(*src_opt, covers_dir, name)) {
          input["image-path"] = png->string();
        }
      }
    } else if (input.contains("image-path") && input["image-path"].is_string()) {
      const fs::path img_path(input["image-path"].get<std::string>());
      const std::string ext = sunbeam::string_utils::to_lower_ascii(img_path.extension().string());
      std::error_code ec;
      if (ext != ".png" && img_path.is_absolute() && fs::is_regular_file(img_path, ec)) {
        if (auto png = materialize_icon_to_png(img_path, covers_dir, name)) {
          input["image-path"] = png->string();
        }
      }
    }

    {
      std::lock_guard lg {apps_file_mutex()};
      try {
        nlohmann::json tree = store::load_apps_tree_locked(path);
        auto &apps = tree["apps"];

        if (index == -1) {
          apps.push_back(std::move(input));
        } else if (index >= 0 && static_cast<std::size_t>(index) < apps.size()) {
          apps[static_cast<std::size_t>(index)] = std::move(input);
        } else {
          out_error = "App index out of range";
          return false;
        }

        store::sort_apps_by_name(apps);
        store::save_apps_tree_locked(path, tree);
      } catch (const std::exception &e) {
        out_error = e.what();
        return false;
      }
    }

    if (do_refresh) {
      proc::refresh(path);
    }

    out_json = list_apps_json(apps_file_path);
    return true;
  }

  delete_status_t delete_app_by_index(
    int index,
    bool terminate_if_running,
    std::string &out_json,
    std::string &out_error,
    const std::string &apps_file_path,
    bool do_refresh
  ) {
    out_json.clear();
    out_error.clear();

    if (index < 0) {
      out_error = "Invalid app index";
      return delete_status_t::bad_request;
    }

    const std::string path = store::resolve_apps_path(apps_file_path);
    bool need_terminate = false;

    {
      std::lock_guard lg {apps_file_mutex()};
      try {
        nlohmann::json tree = store::load_apps_tree_locked(path);
        auto &apps = tree["apps"];
        if (static_cast<std::size_t>(index) >= apps.size()) {
          out_error = "App index out of range";
          return delete_status_t::not_found;
        }

        if (do_refresh) {
          const int running_id = proc::proc.running();
          if (running_id != 0) {
            const std::string name = apps[static_cast<std::size_t>(index)].contains("name") &&
                                       apps[static_cast<std::size_t>(index)]["name"].is_string()
                                       ? apps[static_cast<std::size_t>(index)]["name"].get<std::string>()
                                       : "";
            const auto target_id = store::resolve_live_app_id(name, static_cast<std::size_t>(index));
            if (target_id && *target_id == running_id) {
              if (!terminate_if_running) {
                out_error = "App is currently running";
                return delete_status_t::conflict_running;
              }
              need_terminate = true;
            }
          }
        }

        if (need_terminate) {
          proc::proc.terminate();
        }

        nlohmann::json next_apps = nlohmann::json::array();
        for (std::size_t i = 0; i < apps.size(); ++i) {
          if (static_cast<int>(i) != index) {
            next_apps.push_back(std::move(apps[i]));
          }
        }
        tree["apps"] = std::move(next_apps);
        store::save_apps_tree_locked(path, tree);
      } catch (const std::exception &e) {
        out_error = e.what();
        return delete_status_t::error;
      }
    }

    if (do_refresh) {
      proc::refresh(path);
    }

    out_json = list_apps_json(apps_file_path);
    return delete_status_t::ok;
  }

#ifdef SUNSHINE_TESTS
  namespace testing {
    void clear_discover_cache() {
      icons::global_icon_cache().clear();
    }
  }  // namespace testing
#endif
}  // namespace sunbeam::apps
