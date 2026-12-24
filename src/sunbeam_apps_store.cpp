/**
 * @file src/sunbeam_apps_store.cpp
 * @brief Shared apps.json persistence, normalization, app-ID resolution, and cross-module file lock.
 */

// standard includes
#include <algorithm>
#include <filesystem>
#include <initializer_list>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

// lib includes
#include <nlohmann/json.hpp>

// local includes
#include "config.h"
#include "file_handler.h"
#include "process.h"
#include "sunbeam_apps_store.h"
#include "sunbeam_string_utils.h"

namespace fs = std::filesystem;

namespace sunbeam::apps {
  namespace {
    void erase_null_members(nlohmann::json &obj, std::initializer_list<const char *> members) {
      for (const char *m : members) {
        if (obj.contains(m) && obj[m].is_null()) {
          obj.erase(m);
        }
      }
    }
  }  // namespace

  std::mutex &apps_file_mutex() {
    static std::mutex mutex;
    return mutex;
  }

  namespace store {
    std::string resolve_apps_path(const std::string &apps_file_path) {
      return apps_file_path.empty() ? config::stream.file_apps : apps_file_path;
    }

    std::optional<int> parse_app_id_int(const std::string &id_str) {
      if (id_str.empty()) {
        return std::nullopt;
      }
      try {
        return std::stoi(id_str);
      } catch (...) {
        return std::nullopt;
      }
    }

    std::optional<int> resolve_live_app_id(const std::string &name, std::size_t index) {
      const auto &live_apps = proc::proc.get_apps();
      if (index < live_apps.size() && live_apps[index].name == name) {
        return parse_app_id_int(live_apps[index].id);
      }
      for (const auto &ctx : live_apps) {
        if (ctx.name == name) {
          return parse_app_id_int(ctx.id);
        }
      }
      return std::nullopt;
    }

    void normalize_app_for_read(nlohmann::json &app) {
      static const char *boolean_keys[] = {
        "exclude-global-prep-cmd",
        "elevated",
        "auto-detach",
        "wait-all",
        "sunbeam-isolated",
      };
      for (const char *key : boolean_keys) {
        if (app.contains(key) && app[key].is_string()) {
          app[key] = app[key].get<std::string>() == "true";
        }
      }
      if (app.contains("exit-timeout") && app["exit-timeout"].is_string()) {
        try {
          app["exit-timeout"] = std::stoi(app["exit-timeout"].get<std::string>());
        } catch (...) {
          app.erase("exit-timeout");
        }
      }
      if (app.contains("prep-cmd") && app["prep-cmd"].is_array()) {
        for (auto &prep : app["prep-cmd"]) {
          if (prep.is_object() && prep.contains("elevated") && prep["elevated"].is_string()) {
            prep["elevated"] = prep["elevated"].get<std::string>() == "true";
          }
        }
      }
    }

    void normalize_app_for_write(nlohmann::json &app) {
      erase_null_members(app, {
                                "prep-cmd",
                                "detached",
                                "exclude-global-prep-cmd",
                                "elevated",
                                "auto-detach",
                                "wait-all",
                                "exit-timeout",
                                "cmd",
                                "output",
                                "working-dir",
                                "image-path",
                                "sunbeam-isolated",
                              });

      if (app.contains("prep-cmd")) {
        if (!app["prep-cmd"].is_array()) {
          app.erase("prep-cmd");
        } else {
          nlohmann::json cleaned = nlohmann::json::array();
          for (auto &step : app["prep-cmd"]) {
            if (!step.is_object()) {
              continue;
            }
            erase_null_members(step, {"do", "undo", "elevated"});
            std::string do_cmd = step.contains("do") && step["do"].is_string()
                                   ? sunbeam::string_utils::trim_ascii(step["do"].get<std::string>())
                                   : "";
            std::string undo_cmd = step.contains("undo") && step["undo"].is_string()
                                     ? sunbeam::string_utils::trim_ascii(step["undo"].get<std::string>())
                                     : "";
            if (do_cmd.empty() && undo_cmd.empty()) {
              continue;
            }
            nlohmann::json norm_step;
            norm_step["do"] = std::move(do_cmd);
            norm_step["undo"] = std::move(undo_cmd);
            if (step.contains("elevated") && step["elevated"].is_boolean() && step["elevated"].get<bool>()) {
              norm_step["elevated"] = true;
            }
            cleaned.push_back(std::move(norm_step));
          }
          if (cleaned.empty()) {
            app.erase("prep-cmd");
          } else {
            app["prep-cmd"] = std::move(cleaned);
          }
        }
      }

      if (app.contains("detached")) {
        if (!app["detached"].is_array()) {
          app.erase("detached");
        } else {
          nlohmann::json cleaned = nlohmann::json::array();
          for (auto &item : app["detached"]) {
            if (!item.is_string()) {
              continue;
            }
            std::string line = sunbeam::string_utils::trim_ascii(item.get<std::string>());
            if (!line.empty()) {
              cleaned.push_back(std::move(line));
            }
          }
          if (cleaned.empty()) {
            app.erase("detached");
          } else {
            app["detached"] = std::move(cleaned);
          }
        }
      }

      for (const char *str_key : {"cmd", "output", "working-dir", "image-path"}) {
        if (app.contains(str_key)) {
          if (!app[str_key].is_string()) {
            app.erase(str_key);
          } else {
            std::string val = sunbeam::string_utils::trim_ascii(app[str_key].get<std::string>());
            if (val.empty()) {
              app.erase(str_key);
            } else {
              app[str_key] = std::move(val);
            }
          }
        }
      }
    }

    nlohmann::json load_apps_tree_locked(const std::string &path) {
      std::error_code ec;
      if (!fs::exists(path, ec)) {
        return nlohmann::json {
          {"env", nlohmann::json::object()},
          {"apps", nlohmann::json::array()},
        };
      }
      const std::string content = file_handler::read_file(path.c_str());
      if (sunbeam::string_utils::trim_ascii_view(content).empty()) {
        return nlohmann::json {
          {"env", nlohmann::json::object()},
          {"apps", nlohmann::json::array()},
        };
      }
      nlohmann::json tree = nlohmann::json::parse(content);
      if (!tree.is_object()) {
        tree = nlohmann::json::object();
      }
      if (!tree.contains("apps") || !tree["apps"].is_array()) {
        tree["apps"] = nlohmann::json::array();
      }
      return tree;
    }

    void save_apps_tree_locked(const std::string &path, const nlohmann::json &tree) {
      std::error_code ec;
      const fs::path target(path);
      if (target.has_parent_path()) {
        fs::create_directories(target.parent_path(), ec);
      }
      file_handler::write_file(path.c_str(), tree.dump(4));
    }

    void sort_apps_by_name(nlohmann::json &apps) {
      std::sort(apps.begin(), apps.end(), [](const nlohmann::json &a, const nlohmann::json &b) {
        const std::string an = a.contains("name") && a["name"].is_string() ? a["name"].get<std::string>() : "";
        const std::string bn = b.contains("name") && b["name"].is_string() ? b["name"].get<std::string>() : "";
        return an < bn;
      });
    }
  }  // namespace store
}  // namespace sunbeam::apps
