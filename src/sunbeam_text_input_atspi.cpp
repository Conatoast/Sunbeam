/**
 * @file src/sunbeam_text_input_atspi.cpp
 * @brief Linux AT-SPI2 focus and caret monitor backend for sunbeam_text_input.
 */

// local includes
#include "sunbeam_text_input_internal.h"

#ifdef __linux__
  // standard includes
  #include <algorithm>
  #include <cctype>
  #include <chrono>
  #include <condition_variable>
  #include <cstdlib>
  #include <memory>
  #include <mutex>
  #include <string_view>
  #include <thread>
  #include <unordered_map>
  #include <vector>

  // local includes
  #include "logging.h"

  #ifdef SUNBEAM_HAS_ATSPI
    #include <atspi/atspi.h>
  #endif

using namespace std::chrono_literals;

namespace sunbeam::text_input::detail {
  namespace {
    struct atspi_cache_t {
      bool valid = false;
      bool editable = false;
      bool document_editor = false;
      bool focus_hop = false;
      bool has_y = false;
      int y = 0;
      int pid = 0;
      rect_t elem_rect {};
      rect_t caret_rect {};
      rect_t local_elem_rect {};
      rect_t local_caret_rect {};
      bool coords_screen_space = false;
      bool window_local_y = false;
      std::chrono::steady_clock::time_point updated_at {};
      std::chrono::steady_clock::time_point last_non_editable_focus_at {};
      void *last_source = nullptr;
    };

    struct atspi_pid_snapshot_t {
      bool document_editor = false;
      bool has_y = false;
      int y = 0;
      rect_t elem_rect {};
      rect_t caret_rect {};
      rect_t local_elem_rect {};
      rect_t local_caret_rect {};
      bool coords_screen_space = false;
      bool window_local_y = false;
      std::chrono::steady_clock::time_point updated_at {};
    };

    struct atspi_state_t {
      std::mutex mutex;
      std::condition_variable cv;
      bool stopping = false;
      atspi_cache_t cache {};
      std::unordered_map<int, atspi_pid_snapshot_t> by_pid;
      std::unordered_map<int, std::chrono::steady_clock::time_point> wake_attempted_at;

  #ifdef SUNBEAM_HAS_ATSPI
      std::thread thread;
      std::mutex loop_mutex;
      GMainContext *ctx = nullptr;
      GMainLoop *loop = nullptr;
      bool stop_requested = false;
  #endif
    };

    atspi_state_t &atspi_state() {
      static atspi_state_t instance;
      return instance;
    }

  #ifdef SUNBEAM_HAS_ATSPI
    bool contains_icase(std::string_view haystack, std::string_view needle) {
      if (needle.empty() || haystack.size() < needle.size()) {
        return false;
      }
      auto it = std::search(
        haystack.begin(),
        haystack.end(),
        needle.begin(),
        needle.end(),
        [](unsigned char a, unsigned char b) {
          return std::tolower(a) == std::tolower(b);
        }
      );
      return it != haystack.end();
    }

    struct atspi_info_t {
      AtspiRole role = ATSPI_ROLE_INVALID;
      bool editable = false;
      bool document_editor = false;
      bool has_y = false;
      int y = 0;
      int pid = 0;
      rect_t frame_rect {};
      rect_t elem_rect {};
      rect_t caret_rect {};
      rect_t local_elem_rect {};
      rect_t local_caret_rect {};
      bool coords_screen_space = false;
      bool window_local_y = false;
    };

    bool is_document_role(AtspiRole role) {
      return role == ATSPI_ROLE_DOCUMENT_TEXT ||
             role == ATSPI_ROLE_DOCUMENT_WEB ||
             role == ATSPI_ROLE_DOCUMENT_FRAME ||
             role == ATSPI_ROLE_DOCUMENT_EMAIL ||
             role == ATSPI_ROLE_DOCUMENT_SPREADSHEET ||
             role == ATSPI_ROLE_DOCUMENT_PRESENTATION;
    }

    bool is_interactive_non_editable_role(AtspiRole role) {
      return role == ATSPI_ROLE_LIST_ITEM ||
             role == ATSPI_ROLE_TREE_ITEM ||
             role == ATSPI_ROLE_BUTTON ||
             role == ATSPI_ROLE_TOGGLE_BUTTON ||
             role == ATSPI_ROLE_PUSH_BUTTON_MENU ||
             role == ATSPI_ROLE_IMAGE ||
             role == ATSPI_ROLE_LINK ||
             role == ATSPI_ROLE_PAGE_TAB ||
             role == ATSPI_ROLE_MENU_ITEM ||
             role == ATSPI_ROLE_CHECK_BOX ||
             role == ATSPI_ROLE_RADIO_BUTTON ||
             role == ATSPI_ROLE_TABLE_CELL ||
             role == ATSPI_ROLE_ICON ||
             role == ATSPI_ROLE_LIST ||
             role == ATSPI_ROLE_TREE ||
             role == ATSPI_ROLE_TREE_TABLE ||
             role == ATSPI_ROLE_LIST_BOX ||
             role == ATSPI_ROLE_SECTION ||
             role == ATSPI_ROLE_HEADING ||
             role == ATSPI_ROLE_PARAGRAPH;
    }

    bool compute_focus_hop(
      std::chrono::steady_clock::time_point now,
      std::chrono::steady_clock::time_point click_press_at,
      std::chrono::steady_clock::time_point last_non_editable_focus_at
    ) {
      if (last_non_editable_focus_at == std::chrono::steady_clock::time_point {}) {
        return false;
      }
      const bool press_recent =
        click_press_at != std::chrono::steady_clock::time_point {} &&
        (now - click_press_at) <= 1000ms;
      if (press_recent) {
        return last_non_editable_focus_at + 30ms >= click_press_at;
      }
      return (now - last_non_editable_focus_at) <= 250ms;
    }

    bool is_valid_screen_rect(const AtspiRect *rect) {
      return rect && rect->width > 0 && rect->height > 0 && rect->x >= -10000 && rect->y >= -10000;
    }

    void evict_oldest_pid_entries(std::unordered_map<int, atspi_pid_snapshot_t> &by_pid) {
      while (by_pid.size() > ATSPI_PID_CACHE_LIMIT) {
        auto oldest = by_pid.begin();
        for (auto it = by_pid.begin(); it != by_pid.end(); ++it) {
          if (it->second.updated_at < oldest->second.updated_at) {
            oldest = it;
          }
        }
        by_pid.erase(oldest);
      }
    }

    void inspect_atspi_ancestors(
      AtspiAccessible *obj,
      int display_width,
      int display_height,
      rect_t &out_frame_rect,
      rect_t &out_doc_rect,
      bool &out_coords_screen_space,
      int &out_pid
    ) {
      out_frame_rect = {};
      out_doc_rect = {};
      out_coords_screen_space = (std::getenv("WAYLAND_DISPLAY") == nullptr);
      if (!obj) {
        return;
      }

      AtspiAccessible *cur = static_cast<AtspiAccessible *>(g_object_ref(obj));
      for (int hop = 0; hop < 96 && cur; ++hop) {
        GError *err = nullptr;
        AtspiRole role = atspi_accessible_get_role(cur, &err);
        if (err) {
          g_error_free(err);
          err = nullptr;
        }
        if (role == ATSPI_ROLE_DOCUMENT_WEB) {
          if (AtspiComponent *comp = atspi_accessible_get_component_iface(cur)) {
            AtspiRect *rect = atspi_component_get_extents(comp, ATSPI_COORD_TYPE_SCREEN, &err);
            if (err) {
              g_error_free(err);
              err = nullptr;
            }
            if (is_valid_screen_rect(rect)) {
              out_doc_rect = {rect->x, rect->y, rect->width, rect->height};
            }
            if (rect) {
              g_free(rect);
            }
            g_object_unref(comp);
          }
        } else if (role == ATSPI_ROLE_FRAME || role == ATSPI_ROLE_WINDOW || role == ATSPI_ROLE_DIALOG) {
          if (out_pid <= 0) {
            guint pid = atspi_accessible_get_process_id(cur, &err);
            if (err) {
              g_error_free(err);
              err = nullptr;
            } else if (pid > 0) {
              out_pid = static_cast<int>(pid);
            }
          }
          if (AtspiComponent *comp = atspi_accessible_get_component_iface(cur)) {
            AtspiRect *rect = atspi_component_get_extents(comp, ATSPI_COORD_TYPE_SCREEN, &err);
            if (err) {
              g_error_free(err);
              err = nullptr;
            }
            if (is_valid_screen_rect(rect)) {
              out_frame_rect = {rect->x, rect->y, rect->width, rect->height};
              if (!out_coords_screen_space) {
                const bool nonzero_origin = (rect->x != 0 || rect->y != 0);
                const bool fills_display = display_width > 0 && display_height > 0 &&
                                           rect->width * 100 >= display_width * 85 &&
                                           rect->height * 100 >= display_height * 85;
                out_coords_screen_space = nonzero_origin || fills_display;
              }
            }
            if (rect) {
              g_free(rect);
            }
            g_object_unref(comp);
          }
          break;
        }
        AtspiAccessible *parent = atspi_accessible_get_parent(cur, &err);
        if (err) {
          g_error_free(err);
          err = nullptr;
        }
        g_object_unref(cur);
        cur = parent;
      }
      if (cur) {
        g_object_unref(cur);
      }
    }

    bool is_atspi_frame_sleeping(AtspiAccessible *frame) {
      if (!frame) {
        return false;
      }
      GError *err = nullptr;
      AtspiRole role = atspi_accessible_get_role(frame, &err);
      if (err) {
        g_error_free(err);
        err = nullptr;
        return false;
      }
      if (role != ATSPI_ROLE_FRAME && role != ATSPI_ROLE_WINDOW && role != ATSPI_ROLE_DIALOG) {
        return false;
      }

      gint child_count = atspi_accessible_get_child_count(frame, &err);
      if (err) {
        g_error_free(err);
        err = nullptr;
        return false;
      }

      bool needs_wake = (child_count == 0);
      if (child_count == 1) {
        AtspiAccessible *child0 = atspi_accessible_get_child_at_index(frame, 0, &err);
        if (err) {
          g_error_free(err);
          err = nullptr;
        }
        if (child0) {
          gint sub_count = atspi_accessible_get_child_count(child0, &err);
          if (err) {
            g_error_free(err);
            err = nullptr;
          } else if (sub_count == 0) {
            needs_wake = true;
          }
          g_object_unref(child0);
        } else {
          needs_wake = true;
        }
      }

      return needs_wake;
    }

    bool wake_atspi_frame_if_needed(AtspiAccessible *frame) {
      if (!is_atspi_frame_sleeping(frame)) {
        return false;
      }

      GError *err = nullptr;
      if (GHashTable *attrs = atspi_accessible_get_attributes(frame, &err)) {
        g_hash_table_unref(attrs);
      }
      if (err) {
        g_error_free(err);
        err = nullptr;
      }
      return true;
    }

    void wake_existing_atspi_frames() {
      AtspiAccessible *desktop = atspi_get_desktop(0);
      if (!desktop) {
        return;
      }
      GError *err = nullptr;
      const gint app_count = std::min<gint>(256, atspi_accessible_get_child_count(desktop, &err));
      if (err) {
        g_error_free(err);
        err = nullptr;
        g_object_unref(desktop);
        return;
      }

      int woken = 0;
      for (gint i = 0; i < app_count; ++i) {
        AtspiAccessible *app = atspi_accessible_get_child_at_index(desktop, i, &err);
        if (err) {
          g_error_free(err);
          err = nullptr;
        }
        if (!app) {
          continue;
        }
        const gint win_count = std::min<gint>(16, atspi_accessible_get_child_count(app, &err));
        if (err) {
          g_error_free(err);
          err = nullptr;
        } else {
          for (gint j = 0; j < win_count; ++j) {
            AtspiAccessible *win = atspi_accessible_get_child_at_index(app, j, &err);
            if (err) {
              g_error_free(err);
              err = nullptr;
            }
            if (!win) {
              continue;
            }
            if (wake_atspi_frame_if_needed(win)) {
              ++woken;
            }
            g_object_unref(win);
          }
        }
        g_object_unref(app);
      }
      g_object_unref(desktop);
      if (woken > 0) {
        BOOST_LOG(info) << "Sunbeam woke " << woken << " sleeping AT-SPI2 window tree(s)";
      }
    }

    atspi_info_t inspect_atspi_accessible(
      AtspiAccessible *obj,
      int caret_offset_hint,
      int display_width,
      int display_height,
      double display_scale
    ) {
      atspi_info_t info;
      if (!obj) {
        return info;
      }

      GError *err = nullptr;
      info.role = atspi_accessible_get_role(obj, &err);
      if (err) {
        g_error_free(err);
        err = nullptr;
      }

      guint obj_pid = atspi_accessible_get_process_id(obj, &err);
      if (err) {
        g_error_free(err);
        err = nullptr;
      } else if (obj_pid > 0) {
        info.pid = static_cast<int>(obj_pid);
      }

      bool has_read_only = false;
      bool has_editable = false;
      bool is_multi_line = false;
      bool is_single_line = false;
      if (AtspiStateSet *states = atspi_accessible_get_state_set(obj)) {
        has_read_only = atspi_state_set_contains(states, ATSPI_STATE_READ_ONLY);
        has_editable = atspi_state_set_contains(states, ATSPI_STATE_EDITABLE);
        is_multi_line = atspi_state_set_contains(states, ATSPI_STATE_MULTI_LINE);
        is_single_line = atspi_state_set_contains(states, ATSPI_STATE_SINGLE_LINE);
        g_object_unref(states);
      }

      bool attr_read_only = false;
      bool has_editor_attr = false;
      if (GHashTable *attrs = atspi_accessible_get_attributes(obj, &err)) {
        if (const char *ro = static_cast<const char *>(g_hash_table_lookup(attrs, "readonly"))) {
          attr_read_only = contains_icase(ro, "true");
        }
        if (const char *roledesc = static_cast<const char *>(g_hash_table_lookup(attrs, "roledescription"))) {
          if (contains_icase(roledesc, "editor")) {
            has_editor_attr = true;
          }
        }
        if (!has_editor_attr) {
          if (const char *cls = static_cast<const char *>(g_hash_table_lookup(attrs, "class"))) {
            if (contains_icase(cls, "inputarea") || contains_icase(cls, "monaco") || contains_icase(cls, "cm-content") || contains_icase(cls, "ace_text-input") || contains_icase(cls, "codemirror")) {
              has_editor_attr = true;
            }
          }
        }
        g_hash_table_unref(attrs);
      }
      if (err) {
        g_error_free(err);
        err = nullptr;
      }

      if (!has_read_only && !attr_read_only) {
        info.editable = has_editable ||
                        info.role == ATSPI_ROLE_ENTRY ||
                        info.role == ATSPI_ROLE_PASSWORD_TEXT ||
                        info.role == ATSPI_ROLE_TERMINAL;
      }

      if (!info.editable) {
        return info;
      }

      if (AtspiComponent *comp = atspi_accessible_get_component_iface(obj)) {
        AtspiRect *rect = atspi_component_get_extents(comp, ATSPI_COORD_TYPE_SCREEN, &err);
        if (err) {
          g_error_free(err);
          err = nullptr;
        }
        if (is_valid_screen_rect(rect)) {
          info.elem_rect = {rect->x, rect->y, rect->width, rect->height};
        }
        if (rect) {
          g_free(rect);
        }
        g_object_unref(comp);
      }

      if (AtspiText *text_iface = atspi_accessible_get_text_iface(obj)) {
        gint offset = caret_offset_hint;
        if (offset < 0) {
          offset = atspi_text_get_caret_offset(text_iface, &err);
          if (err) {
            g_error_free(err);
            err = nullptr;
            offset = -1;
          }
        }
        if (offset >= 0) {
          AtspiRect *rect = atspi_text_get_character_extents(text_iface, offset, ATSPI_COORD_TYPE_SCREEN, &err);
          if (err) {
            g_error_free(err);
            err = nullptr;
          }
          if (rect && rect->height > 0 && rect->y >= -10000) {
            info.caret_rect = {rect->x, rect->y, std::max(1, rect->width), rect->height};
          }
          if (rect) {
            g_free(rect);
          }
        }
        g_object_unref(text_iface);
      }

      rect_t frame_rect {};
      rect_t doc_rect {};
      inspect_atspi_ancestors(obj, display_width, display_height, frame_rect, doc_rect, info.coords_screen_space, info.pid);
      info.frame_rect = frame_rect;

      info.local_elem_rect = normalize_window_local_rect(info.elem_rect, frame_rect, doc_rect, display_scale);
      info.local_caret_rect = normalize_window_local_rect(info.caret_rect, frame_rect, doc_rect, display_scale);

      const rect_t &y_source_rect = info.local_caret_rect.valid() ? info.local_caret_rect : info.local_elem_rect;
      if (y_source_rect.valid()) {
        info.has_y = true;
        if (std::getenv("WAYLAND_DISPLAY") != nullptr && frame_rect.valid() && frame_rect.x == 0 && frame_rect.y == 0) {
          info.window_local_y = true;
          info.y = y_source_rect.y + y_source_rect.height / 2;
        } else {
          info.window_local_y = false;
          info.y = (frame_rect.valid() ? frame_rect.y : 0) + y_source_rect.y + y_source_rect.height / 2;
        }
      }

      const rect_t &class_rect = info.local_elem_rect.valid() ? info.local_elem_rect : info.elem_rect;
      info.document_editor = classify_document_editor(
        is_document_role(info.role),
        is_single_line,
        info.role == ATSPI_ROLE_PASSWORD_TEXT,
        info.role == ATSPI_ROLE_TERMINAL,
        is_multi_line,
        has_editor_attr,
        class_rect,
        display_height
      );
      return info;
    }

    struct pid_atspi_query_result_t {
      bool found_app = false;
      bool woke_any = false;
      bool has_awake_collection = false;
      bool found_focused_editable = false;
      bool found_focused_non_editable = false;
      atspi_info_t editable_info {};
    };

    pid_atspi_query_result_t query_atspi_frames_for_pid(
      int target_pid,
      bool allow_wake,
      int display_width,
      int display_height,
      double display_scale
    ) {
      pid_atspi_query_result_t res;
      if (target_pid <= 0) {
        return res;
      }
      AtspiAccessible *desktop = atspi_get_desktop(0);
      if (!desktop) {
        return res;
      }

      GError *err = nullptr;
      const gint app_count = std::min<gint>(256, atspi_accessible_get_child_count(desktop, &err));
      if (err) {
        g_error_free(err);
        err = nullptr;
        g_object_unref(desktop);
        return res;
      }

      AtspiStateSet *focused_states = atspi_state_set_new(nullptr);
      atspi_state_set_add(focused_states, ATSPI_STATE_FOCUSED);
      AtspiMatchRule *focused_rule = atspi_match_rule_new(
        focused_states,
        ATSPI_Collection_MATCH_ALL,
        nullptr,
        ATSPI_Collection_MATCH_ALL,
        nullptr,
        ATSPI_Collection_MATCH_ALL,
        nullptr,
        ATSPI_Collection_MATCH_ALL,
        FALSE
      );
      g_object_unref(focused_states);

      bool best_editable_on_screen = false;
      std::vector<AtspiAccessible *> sleeping_targets;

      for (gint i = 0; i < app_count; ++i) {
        AtspiAccessible *app = atspi_accessible_get_child_at_index(desktop, i, &err);
        if (err) {
          g_error_free(err);
          err = nullptr;
        }
        if (!app) {
          continue;
        }
        guint raw_app_pid = atspi_accessible_get_process_id(app, &err);
        if (err) {
          g_error_free(err);
          err = nullptr;
          raw_app_pid = 0;
        }
        const int app_pid = static_cast<int>(raw_app_pid);
        if (app_pid == target_pid || app_pid <= 0) {
          const gint win_count = std::min<gint>(16, atspi_accessible_get_child_count(app, &err));
          if (err) {
            g_error_free(err);
            err = nullptr;
          } else {
            if (app_pid == target_pid) {
              res.found_app = true;
            }
            for (gint j = 0; j < win_count; ++j) {
              AtspiAccessible *win = atspi_accessible_get_child_at_index(app, j, &err);
              if (err) {
                g_error_free(err);
                err = nullptr;
              }
              if (!win) {
                continue;
              }
              bool win_matches = (app_pid == target_pid);
              if (!win_matches) {
                guint raw_win_pid = atspi_accessible_get_process_id(win, &err);
                if (err) {
                  g_error_free(err);
                  err = nullptr;
                  raw_win_pid = 0;
                }
                win_matches = (static_cast<int>(raw_win_pid) == target_pid);
              }
              if (win_matches) {
                res.found_app = true;
                if (!is_atspi_frame_sleeping(win)) {
                  if (AtspiCollection *col = atspi_accessible_get_collection_iface(win)) {
                    res.has_awake_collection = true;
                    GArray *matches = atspi_collection_get_matches(
                      col,
                      focused_rule,
                      ATSPI_Collection_SORT_ORDER_CANONICAL,
                      16,
                      TRUE,
                      &err
                    );
                    if (err) {
                      g_error_free(err);
                      err = nullptr;
                    }
                    if (matches) {
                      for (guint k = 0; k < matches->len; ++k) {
                        AtspiAccessible *match = g_array_index(matches, AtspiAccessible *, k);
                        if (!match) {
                          continue;
                        }
                        atspi_info_t info = inspect_atspi_accessible(match, -1, display_width, display_height, display_scale);
                        if (info.editable) {
                          if (info.pid <= 0) {
                            info.pid = target_pid;
                          }
                          const rect_t &local_check = info.local_elem_rect.valid() ? info.local_elem_rect : info.local_caret_rect;
                          const bool on_screen =
                            !local_check.valid() || is_rect_within_frame(local_check, info.frame_rect.width, info.frame_rect.height);
                          if (!res.found_focused_editable || (on_screen && !best_editable_on_screen)) {
                            res.editable_info = info;
                            res.found_focused_editable = true;
                            best_editable_on_screen = on_screen;
                          }
                        } else {
                          res.found_focused_non_editable = true;
                        }
                        g_object_unref(match);
                      }
                      g_array_free(matches, TRUE);
                    }
                    g_object_unref(col);
                  }
                } else if (allow_wake) {
                  sleeping_targets.push_back(static_cast<AtspiAccessible *>(g_object_ref(win)));
                }
              }
              g_object_unref(win);
            }
            if (app_pid == target_pid && win_count == 0 && allow_wake) {
              sleeping_targets.push_back(static_cast<AtspiAccessible *>(g_object_ref(app)));
            }
          }
        }
        g_object_unref(app);
      }

      int woken = 0;
      if (!res.found_focused_editable && !res.has_awake_collection && allow_wake) {
        for (AtspiAccessible *target : sleeping_targets) {
          if (GHashTable *attrs = atspi_accessible_get_attributes(target, &err)) {
            g_hash_table_unref(attrs);
          }
          if (err) {
            g_error_free(err);
            err = nullptr;
          }
          ++woken;
        }
      }
      for (AtspiAccessible *target : sleeping_targets) {
        g_object_unref(target);
      }
      g_object_unref(focused_rule);
      g_object_unref(desktop);

      if (woken > 0) {
        BOOST_LOG(info) << "Sunbeam lazily woke " << woken << " sleeping AT-SPI2 window tree(s) for pid " << target_pid;
        res.woke_any = true;
      }
      return res;
    }

    pid_atspi_query_result_t request_query_atspi_pid(atspi_state_t &st, int target_pid) {
      if (target_pid <= 0) {
        return {};
      }
      const auto now = std::chrono::steady_clock::now();
      const auto ctx = get_display_click_context();
      bool allow_wake = true;
      {
        std::lock_guard lg {st.mutex};
        if (auto it = st.wake_attempted_at.find(target_pid); it != st.wake_attempted_at.end()) {
          if (now - it->second < ATSPI_WAKE_COOLDOWN) {
            allow_wake = false;
          }
        }
      }

      struct query_request_t {
        int target_pid = 0;
        bool allow_wake = true;
        int display_width = 0;
        int display_height = 0;
        double display_scale = 1.0;
        std::mutex mtx;
        std::condition_variable cv;
        bool done = false;
        pid_atspi_query_result_t result {};
      };

      auto req = std::make_shared<query_request_t>();
      req->target_pid = target_pid;
      req->allow_wake = allow_wake;
      req->display_width = ctx.display_width;
      req->display_height = ctx.display_height;
      req->display_scale = ctx.display_scale;

      {
        std::lock_guard lg {st.loop_mutex};
        if (!st.ctx || !st.loop || st.stop_requested) {
          return {};
        }
        g_main_context_invoke_full(
          st.ctx,
          G_PRIORITY_HIGH,
          [](gpointer data) -> gboolean {
            auto &r = **static_cast<std::shared_ptr<query_request_t> *>(data);
            const pid_atspi_query_result_t query_res = query_atspi_frames_for_pid(
              r.target_pid,
              r.allow_wake,
              r.display_width,
              r.display_height,
              r.display_scale
            );
            {
              std::lock_guard rl {r.mtx};
              r.result = query_res;
              r.done = true;
            }
            r.cv.notify_all();
            return G_SOURCE_REMOVE;
          },
          new std::shared_ptr<query_request_t>(req),
          [](gpointer data) {
            auto *ptr = static_cast<std::shared_ptr<query_request_t> *>(data);
            if (ptr && *ptr) {
              {
                std::lock_guard rl {(*ptr)->mtx};
                (*ptr)->done = true;
              }
              (*ptr)->cv.notify_all();
            }
            delete ptr;
          }
        );
      }

      std::unique_lock ul {req->mtx};
      if (!req->cv.wait_for(ul, 120ms, [&req] {
            return req->done;
          })) {
        return {};
      }
      if (req->result.woke_any) {
        std::lock_guard lg {st.mutex};
        st.wake_attempted_at[target_pid] = std::chrono::steady_clock::now();
        while (st.wake_attempted_at.size() > ATSPI_PID_CACHE_LIMIT) {
          auto oldest = st.wake_attempted_at.begin();
          for (auto it = st.wake_attempted_at.begin(); it != st.wake_attempted_at.end(); ++it) {
            if (it->second < oldest->second) {
              oldest = it;
            }
          }
          st.wake_attempted_at.erase(oldest);
        }
      }
      return req->result;
    }

    void on_atspi_event(AtspiEvent *event, void *user_data) {
      if (!event) {
        return;
      }
      auto &st = *static_cast<atspi_state_t *>(user_data);

      if (event->source && event->type) {
        const std::string_view type_sv {event->type};
        bool updated_atspi = false;
        if (type_sv == "window:activate" || type_sv == "window:create") {
          wake_atspi_frame_if_needed(event->source);
        } else if (type_sv == "object:state-changed:focused" && event->detail1 == 0) {
          std::lock_guard lg {st.mutex};
          if (st.cache.last_source == event->source) {
            st.cache.editable = false;
            st.cache.document_editor = false;
            st.cache.focus_hop = false;
            st.cache.updated_at = std::chrono::steady_clock::now();
            updated_atspi = true;
          }
        } else if (type_sv == "focus:" || (type_sv == "object:state-changed:focused" && event->detail1 != 0) || type_sv == "object:text-caret-moved") {
          const auto ctx = get_display_click_context();
          const int hint = (type_sv == "object:text-caret-moved") ? event->detail1 : -1;
          const atspi_info_t info = inspect_atspi_accessible(
            event->source,
            hint,
            ctx.display_width,
            ctx.display_height,
            ctx.display_scale
          );
          const auto now = std::chrono::steady_clock::now();
          const auto click_press_at = get_display_click_context().click_press_at;

          std::lock_guard lg {st.mutex};
          if (type_sv == "object:text-caret-moved") {
            if (info.editable) {
              st.cache.valid = true;
              st.cache.editable = true;
              st.cache.document_editor = info.document_editor;
              st.cache.has_y = info.has_y;
              if (info.has_y) {
                st.cache.y = info.y;
                st.cache.window_local_y = info.window_local_y;
              }
              if (info.pid > 0) {
                st.cache.pid = info.pid;
              }
              if (info.elem_rect.valid()) {
                st.cache.elem_rect = info.elem_rect;
              }
              if (info.caret_rect.valid()) {
                st.cache.caret_rect = info.caret_rect;
              }
              if (info.local_elem_rect.valid()) {
                st.cache.local_elem_rect = info.local_elem_rect;
              }
              if (info.local_caret_rect.valid()) {
                st.cache.local_caret_rect = info.local_caret_rect;
              }
              st.cache.coords_screen_space = info.coords_screen_space;
              st.cache.updated_at = now;
              st.cache.last_source = event->source;
              st.cache.focus_hop = compute_focus_hop(now, click_press_at, st.cache.last_non_editable_focus_at);
              updated_atspi = true;
            }
          } else {
            st.cache.valid = true;
            st.cache.editable = info.editable;
            st.cache.document_editor = info.document_editor;
            st.cache.has_y = info.has_y;
            if (info.has_y) {
              st.cache.y = info.y;
              st.cache.window_local_y = info.window_local_y;
            }
            st.cache.pid = info.pid;
            st.cache.elem_rect = info.elem_rect;
            st.cache.caret_rect = info.caret_rect;
            st.cache.local_elem_rect = info.local_elem_rect;
            st.cache.local_caret_rect = info.local_caret_rect;
            st.cache.coords_screen_space = info.coords_screen_space;
            st.cache.updated_at = now;
            st.cache.last_source = event->source;
            updated_atspi = true;

            if (!info.editable) {
              st.cache.focus_hop = false;
              if (is_interactive_non_editable_role(info.role)) {
                st.cache.last_non_editable_focus_at = now;
              }
            } else {
              st.cache.focus_hop = compute_focus_hop(now, click_press_at, st.cache.last_non_editable_focus_at);
            }
          }

          const rect_t &local_check = info.local_elem_rect.valid() ? info.local_elem_rect : info.local_caret_rect;
          const bool local_on_screen =
            !local_check.valid() || is_rect_within_frame(local_check, info.frame_rect.width, info.frame_rect.height);
          if (
            info.editable &&
            info.pid > 0 &&
            local_on_screen &&
            (info.local_elem_rect.valid() || info.elem_rect.valid() || info.local_caret_rect.valid() || info.caret_rect.valid())
          ) {
            st.by_pid[info.pid] = {
              st.cache.document_editor,
              st.cache.has_y,
              st.cache.y,
              st.cache.elem_rect,
              st.cache.caret_rect,
              st.cache.local_elem_rect,
              st.cache.local_caret_rect,
              st.cache.coords_screen_space,
              st.cache.window_local_y,
              now,
            };
            evict_oldest_pid_entries(st.by_pid);
          }
        }
        if (updated_atspi) {
          st.cv.notify_all();
        }
      }

      g_boxed_free(ATSPI_TYPE_EVENT, event);
    }

    void run_atspi_loop() {
      auto &st = atspi_state();
      {
        std::lock_guard lg {st.loop_mutex};
        if (st.stop_requested) {
          return;
        }
      }

      if (!atspi_get_a11y_bus()) {
        BOOST_LOG(warning) << "Sunbeam AT-SPI2 bus unavailable; falling back to KWin D-Bus";
        return;
      }

      // atspi_init() attaches the bus to g_main_context_default() (Qt's main thread).
      // Call it before atspi_set_main_context(ctx) so libatspi migrates all bus sources
      // and deferred-message handling onto this listener thread before registering events.
      int init_rc = atspi_init();
      if ((init_rc != 0 && init_rc != 1) || !atspi_is_initialized() || !atspi_get_a11y_bus()) {
        BOOST_LOG(info) << "Sunbeam AT-SPI2 unavailable (init code " << init_rc << "); falling back to KWin D-Bus";
        return;
      }

      GMainContext *ctx = g_main_context_new();
      GMainLoop *loop = g_main_loop_new(ctx, FALSE);
      g_main_context_push_thread_default(ctx);
      atspi_set_main_context(ctx);

      {
        std::lock_guard lg {st.loop_mutex};
        if (st.stop_requested) {
          g_main_context_pop_thread_default(ctx);
          g_main_loop_unref(loop);
          g_main_context_unref(ctx);
          return;
        }
        st.ctx = ctx;
        st.loop = loop;
      }

      AtspiEventListener *listener = atspi_event_listener_new(on_atspi_event, &st, nullptr);
      const char *events[] = {
        "object:state-changed:focused",
        "focus:",
        "object:text-caret-moved",
        "window:activate",
        "window:create",
      };
      for (const char *ev : events) {
        GError *err = nullptr;
        if (!atspi_event_listener_register(listener, ev, &err)) {
          BOOST_LOG(warning) << "Sunbeam failed to register AT-SPI2 listener for " << ev
                             << ": " << (err ? err->message : "unknown error");
          if (err) {
            g_error_free(err);
          }
        }
      }

      wake_existing_atspi_frames();
      BOOST_LOG(info) << "Sunbeam AT-SPI2 focus listener active";
      g_main_loop_run(loop);

      for (const char *ev : events) {
        GError *err = nullptr;
        atspi_event_listener_deregister(listener, ev, &err);
        if (err) {
          g_error_free(err);
        }
      }
      g_object_unref(listener);

      {
        std::lock_guard lg {st.loop_mutex};
        st.loop = nullptr;
        st.ctx = nullptr;
      }
      g_main_context_pop_thread_default(ctx);
      g_main_loop_unref(loop);
      g_main_context_unref(ctx);
    }
  #endif  // SUNBEAM_HAS_ATSPI
  }  // namespace

  void atspi_start() {
    auto &st = atspi_state();
    {
      std::lock_guard lg {st.mutex};
      st.stopping = false;
    }
  #ifdef SUNBEAM_HAS_ATSPI
    {
      std::lock_guard lg {st.loop_mutex};
      st.stop_requested = false;
    }
    st.thread = std::thread(run_atspi_loop);
  #endif
  }

  void atspi_stop() {
    auto &st = atspi_state();
    {
      std::lock_guard lg {st.mutex};
      st.stopping = true;
      st.cv.notify_all();
    }
  #ifdef SUNBEAM_HAS_ATSPI
    {
      std::lock_guard lg {st.loop_mutex};
      st.stop_requested = true;
      if (st.loop && st.ctx) {
        g_main_context_invoke(
          st.ctx,
          [](gpointer data) -> gboolean {
            g_main_loop_quit(static_cast<GMainLoop *>(data));
            return G_SOURCE_REMOVE;
          },
          st.loop
        );
      }
    }
    if (st.thread.joinable()) {
      st.thread.join();
    }
  #endif
  }

  void atspi_reset() {
    auto &st = atspi_state();
    std::lock_guard lg {st.mutex};
    st.cache = {};
    st.by_pid.clear();
    st.wake_attempted_at.clear();
  }

  void atspi_snapshot_state(linux_probe_input_t &in) {
    auto &st = atspi_state();
    std::lock_guard lg {st.mutex};
    in.atspi_valid = st.cache.valid;
    in.atspi_fresh = false;
    in.atspi_editable = false;
    in.atspi_document_editor = false;
    in.atspi_focus_hop = false;
    in.atspi_pid_no_editable_focus = false;
    in.atspi_has_y = false;
    in.atspi_y = 0;
    in.atspi_pid = 0;
    in.elem_rect = {};
    in.caret_rect = {};
    in.local_elem_rect = {};
    in.local_caret_rect = {};
    in.coords_screen_space = false;
    in.window_local_y = false;
    if (st.cache.valid) {
      const auto age = std::chrono::steady_clock::now() - st.cache.updated_at;
      in.atspi_fresh = (age <= ATSPI_FRESH_WINDOW);
      in.atspi_editable = st.cache.editable;
      in.atspi_document_editor = st.cache.document_editor;
      in.atspi_focus_hop = st.cache.focus_hop;
      in.atspi_has_y = st.cache.has_y;
      in.atspi_y = st.cache.y;
      in.atspi_pid = st.cache.pid;
      in.elem_rect = st.cache.elem_rect;
      in.caret_rect = st.cache.caret_rect;
      in.local_elem_rect = st.cache.local_elem_rect;
      in.local_caret_rect = st.cache.local_caret_rect;
      in.coords_screen_space = st.cache.coords_screen_space;
      in.window_local_y = st.cache.window_local_y;
    }
  }

  void atspi_resolve_pid_fallback(linux_probe_input_t &in, bool &has_fresh_for_pointer) {
    auto &st = atspi_state();
  #ifdef SUNBEAM_HAS_ATSPI
    const auto wake_started_at = std::chrono::steady_clock::now();
    const pid_atspi_query_result_t query_res = request_query_atspi_pid(st, in.kwin_pointer_pid);
    if (query_res.found_focused_editable) {
      const auto &info = query_res.editable_info;
      in.atspi_valid = true;
      in.atspi_fresh = false;
      in.atspi_editable = true;
      in.atspi_document_editor = info.document_editor;
      in.atspi_focus_hop = false;
      in.atspi_has_y = info.has_y;
      in.atspi_y = info.y;
      in.atspi_pid = (info.pid > 0 ? info.pid : in.kwin_pointer_pid);
      in.elem_rect = info.elem_rect;
      in.caret_rect = info.caret_rect;
      in.local_elem_rect = info.local_elem_rect;
      in.local_caret_rect = info.local_caret_rect;
      in.coords_screen_space = info.coords_screen_space;
      in.window_local_y = info.window_local_y;

      const rect_t &local_check = info.local_elem_rect.valid() ? info.local_elem_rect : info.local_caret_rect;
      const bool local_on_screen =
        !local_check.valid() || is_rect_within_frame(local_check, info.frame_rect.width, info.frame_rect.height);
      if (local_on_screen && (info.local_elem_rect.valid() || info.elem_rect.valid() || info.local_caret_rect.valid() || info.caret_rect.valid())) {
        const auto now = std::chrono::steady_clock::now();
        std::lock_guard lg {st.mutex};
        st.by_pid[in.kwin_pointer_pid] = {
          info.document_editor,
          info.has_y,
          info.y,
          info.elem_rect,
          info.caret_rect,
          info.local_elem_rect,
          info.local_caret_rect,
          info.coords_screen_space,
          info.window_local_y,
          now,
        };
        evict_oldest_pid_entries(st.by_pid);
      }
    } else if (query_res.woke_any) {
      {
        std::unique_lock ul {st.mutex};
        st.cv.wait_for(ul, ATSPI_WAKE_WAIT, [&st, &in, wake_started_at] {
          return st.stopping || (st.cache.valid && st.cache.pid == in.kwin_pointer_pid && st.cache.updated_at >= wake_started_at);
        });
      }
      atspi_snapshot_state(in);
      if (in.atspi_valid && in.atspi_fresh && in.atspi_pid == in.kwin_pointer_pid) {
        has_fresh_for_pointer = true;
      } else {
        in.atspi_woke_sleeping_pid = true;
        in.atspi_valid = false;
        in.atspi_fresh = false;
        in.atspi_editable = false;
      }
    } else if (query_res.has_awake_collection) {
      in.atspi_pid_no_editable_focus = true;
      in.atspi_valid = false;
      in.atspi_fresh = false;
      in.atspi_editable = false;
      std::lock_guard lg {st.mutex};
      st.by_pid.erase(in.kwin_pointer_pid);
    }
  #endif

    if (!has_fresh_for_pointer && !in.atspi_woke_sleeping_pid && !in.atspi_pid_no_editable_focus) {
      const bool current_matches = in.atspi_valid && in.atspi_editable && in.atspi_pid == in.kwin_pointer_pid;
      if (!current_matches) {
        std::lock_guard lg {st.mutex};
        if (auto it = st.by_pid.find(in.kwin_pointer_pid); it != st.by_pid.end()) {
          const auto &snap = it->second;
          in.atspi_valid = true;
          in.atspi_fresh = false;
          in.atspi_editable = true;
          in.atspi_document_editor = snap.document_editor;
          in.atspi_focus_hop = false;
          in.atspi_has_y = snap.has_y;
          in.atspi_y = snap.y;
          in.atspi_pid = in.kwin_pointer_pid;
          in.elem_rect = snap.elem_rect;
          in.caret_rect = snap.caret_rect;
          in.local_elem_rect = snap.local_elem_rect;
          in.local_caret_rect = snap.local_caret_rect;
          in.coords_screen_space = snap.coords_screen_space;
          in.window_local_y = snap.window_local_y;
        }
      }
    }
  }
}  // namespace sunbeam::text_input::detail
#endif  // __linux__
