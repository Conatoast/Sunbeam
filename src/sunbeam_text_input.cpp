/**
 * @file src/sunbeam_text_input.cpp
 * @brief Host-side text-field detection and Sunbeam 0x5510 control-channel notifications.
 */

// standard includes
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <ios>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

// local includes
#include "logging.h"
#include "sunbeam_settings.h"
#include "sunbeam_text_input.h"

#ifdef __linux__
  #ifdef SUNBEAM_HAS_GIO
    #include <gio/gio.h>
  #endif
  #ifdef SUNBEAM_HAS_ATSPI
    #include <atspi/atspi.h>
  #endif
  #ifdef SUNSHINE_BUILD_X11
    #include <X11/Xlib.h>
  #endif
#elif defined(_WIN32)
  #include <objbase.h>
  #include <uiautomation.h>
  #include <windows.h>
#endif

using namespace std::chrono_literals;

namespace sunbeam::text_input {
  namespace {
    constexpr auto DEFAULT_DEBOUNCE = 80ms;
#ifdef __linux__
    constexpr auto ATSPI_FRESH_WINDOW = 300ms;
    constexpr auto ATSPI_WAKE_COOLDOWN = 5000ms;
    constexpr auto ATSPI_WAKE_WAIT = 60ms;
    constexpr std::size_t ATSPI_PID_CACHE_LIMIT = 64;
#endif

    struct worker_state_t {
      std::mutex mutex;
      std::condition_variable cv;
      bool running = false;
      bool pending_click = false;
      std::chrono::steady_clock::time_point click_deadline {};
      std::chrono::milliseconds debounce_delay = DEFAULT_DEBOUNCE;

      int display_left = 0;
      int display_top = 0;
      int display_width = 0;
      int display_height = 0;
      double display_scale = 1.0;
      std::uint16_t seq = 0;

      std::atomic<bool> has_abs_pointer {false};
      std::atomic<std::uint64_t> abs_pointer_xy {0};  ///< Packed (uint32_t(x) << 32) | uint32_t(y) for lock-free 1000Hz updates
      std::chrono::steady_clock::time_point click_press_at {};
      std::chrono::steady_clock::time_point click_release_at {};

      sender_fn sender;
#ifdef SUNSHINE_TESTS
      probe_fn test_probe;
#endif

      std::thread worker_thread;

#ifdef __linux__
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
      } atspi;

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
      std::unordered_map<int, atspi_pid_snapshot_t> atspi_by_pid;
      std::unordered_map<int, std::chrono::steady_clock::time_point> atspi_wake_attempted_at;
      std::condition_variable atspi_cv;

  #ifdef SUNBEAM_HAS_ATSPI
      std::thread atspi_thread;
      std::mutex loop_mutex;
      GMainContext *atspi_ctx = nullptr;
      GMainLoop *atspi_loop = nullptr;
      bool atspi_stop_requested = false;
  #endif

  #ifdef SUNBEAM_HAS_GIO
      GDBusConnection *dbus_conn = nullptr;
      bool dbus_warned = false;
      bool ptr_dbus_warned = false;
  #endif
#endif
    };

    worker_state_t &state() {
      static worker_state_t instance;
      return instance;
    }

    bool is_normal_sized_rect(const rect_t &r) {
      return r.valid() && r.width > 4 && r.height > 4;
    }

#ifdef __linux__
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

  #ifdef SUNBEAM_HAS_ATSPI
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

    pid_atspi_query_result_t request_query_atspi_pid(worker_state_t &st, int target_pid) {
      if (target_pid <= 0) {
        return {};
      }
      const auto now = std::chrono::steady_clock::now();
      int display_w = 0;
      int display_h = 0;
      double display_scale = 1.0;
      bool allow_wake = true;
      {
        std::lock_guard lg {st.mutex};
        display_w = st.display_width;
        display_h = st.display_height;
        display_scale = st.display_scale;
        if (auto it = st.atspi_wake_attempted_at.find(target_pid); it != st.atspi_wake_attempted_at.end()) {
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
      req->display_width = display_w;
      req->display_height = display_h;
      req->display_scale = display_scale;

      {
        std::lock_guard lg {st.loop_mutex};
        if (!st.atspi_ctx || !st.atspi_loop || st.atspi_stop_requested) {
          return {};
        }
        g_main_context_invoke_full(
          st.atspi_ctx,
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
        st.atspi_wake_attempted_at[target_pid] = std::chrono::steady_clock::now();
        while (st.atspi_wake_attempted_at.size() > ATSPI_PID_CACHE_LIMIT) {
          auto oldest = st.atspi_wake_attempted_at.begin();
          for (auto it = st.atspi_wake_attempted_at.begin(); it != st.atspi_wake_attempted_at.end(); ++it) {
            if (it->second < oldest->second) {
              oldest = it;
            }
          }
          st.atspi_wake_attempted_at.erase(oldest);
        }
      }
      return req->result;
    }

    void on_atspi_event(AtspiEvent *event, void *user_data) {
      if (!event) {
        return;
      }
      auto &st = *static_cast<worker_state_t *>(user_data);

      if (event->source && event->type) {
        const std::string_view type_sv {event->type};
        bool updated_atspi = false;
        if (type_sv == "window:activate" || type_sv == "window:create") {
          wake_atspi_frame_if_needed(event->source);
        } else if (type_sv == "object:state-changed:focused" && event->detail1 == 0) {
          std::lock_guard lg {st.mutex};
          if (st.atspi.last_source == event->source) {
            st.atspi.editable = false;
            st.atspi.document_editor = false;
            st.atspi.focus_hop = false;
            st.atspi.updated_at = std::chrono::steady_clock::now();
            updated_atspi = true;
          }
        } else if (type_sv == "focus:" || (type_sv == "object:state-changed:focused" && event->detail1 != 0) || type_sv == "object:text-caret-moved") {
          int display_w = 0;
          int display_h = 0;
          double display_scale = 1.0;
          {
            std::lock_guard lg {st.mutex};
            display_w = st.display_width;
            display_h = st.display_height;
            display_scale = st.display_scale;
          }

          const int hint = (type_sv == "object:text-caret-moved") ? event->detail1 : -1;
          const atspi_info_t info = inspect_atspi_accessible(event->source, hint, display_w, display_h, display_scale);
          const auto now = std::chrono::steady_clock::now();

          std::lock_guard lg {st.mutex};
          if (type_sv == "object:text-caret-moved") {
            if (info.editable) {
              st.atspi.valid = true;
              st.atspi.editable = true;
              st.atspi.document_editor = info.document_editor;
              st.atspi.has_y = info.has_y;
              if (info.has_y) {
                st.atspi.y = info.y;
                st.atspi.window_local_y = info.window_local_y;
              }
              if (info.pid > 0) {
                st.atspi.pid = info.pid;
              }
              if (info.elem_rect.valid()) {
                st.atspi.elem_rect = info.elem_rect;
              }
              if (info.caret_rect.valid()) {
                st.atspi.caret_rect = info.caret_rect;
              }
              if (info.local_elem_rect.valid()) {
                st.atspi.local_elem_rect = info.local_elem_rect;
              }
              if (info.local_caret_rect.valid()) {
                st.atspi.local_caret_rect = info.local_caret_rect;
              }
              st.atspi.coords_screen_space = info.coords_screen_space;
              st.atspi.updated_at = now;
              st.atspi.last_source = event->source;
              st.atspi.focus_hop = compute_focus_hop(now, st.click_press_at, st.atspi.last_non_editable_focus_at);
              updated_atspi = true;
            }
          } else {
            st.atspi.valid = true;
            st.atspi.editable = info.editable;
            st.atspi.document_editor = info.document_editor;
            st.atspi.has_y = info.has_y;
            if (info.has_y) {
              st.atspi.y = info.y;
              st.atspi.window_local_y = info.window_local_y;
            }
            st.atspi.pid = info.pid;
            st.atspi.elem_rect = info.elem_rect;
            st.atspi.caret_rect = info.caret_rect;
            st.atspi.local_elem_rect = info.local_elem_rect;
            st.atspi.local_caret_rect = info.local_caret_rect;
            st.atspi.coords_screen_space = info.coords_screen_space;
            st.atspi.updated_at = now;
            st.atspi.last_source = event->source;
            updated_atspi = true;

            if (!info.editable) {
              st.atspi.focus_hop = false;
              if (is_interactive_non_editable_role(info.role)) {
                st.atspi.last_non_editable_focus_at = now;
              }
            } else {
              st.atspi.focus_hop = compute_focus_hop(now, st.click_press_at, st.atspi.last_non_editable_focus_at);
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
            st.atspi_by_pid[info.pid] = {
              st.atspi.document_editor,
              st.atspi.has_y,
              st.atspi.y,
              st.atspi.elem_rect,
              st.atspi.caret_rect,
              st.atspi.local_elem_rect,
              st.atspi.local_caret_rect,
              st.atspi.coords_screen_space,
              st.atspi.window_local_y,
              now,
            };
            while (st.atspi_by_pid.size() > ATSPI_PID_CACHE_LIMIT) {
              auto oldest = st.atspi_by_pid.begin();
              for (auto it = st.atspi_by_pid.begin(); it != st.atspi_by_pid.end(); ++it) {
                if (it->second.updated_at < oldest->second.updated_at) {
                  oldest = it;
                }
              }
              st.atspi_by_pid.erase(oldest);
            }
          }
        }
        if (updated_atspi) {
          st.atspi_cv.notify_all();
        }
      }

      g_boxed_free(ATSPI_TYPE_EVENT, event);
    }

    void run_atspi_loop() {
      auto &st = state();
      {
        std::lock_guard lg {st.loop_mutex};
        if (st.atspi_stop_requested) {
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
        if (st.atspi_stop_requested) {
          g_main_context_pop_thread_default(ctx);
          g_main_loop_unref(loop);
          g_main_context_unref(ctx);
          return;
        }
        st.atspi_ctx = ctx;
        st.atspi_loop = loop;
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
        st.atspi_loop = nullptr;
        st.atspi_ctx = nullptr;
      }
      g_main_context_pop_thread_default(ctx);
      g_main_loop_unref(loop);
      g_main_context_unref(ctx);
    }
  #endif  // SUNBEAM_HAS_ATSPI

  #ifdef SUNBEAM_HAS_GIO
    bool query_kwin_virtual_keyboard(worker_state_t &st, bool &out_active, bool &out_supports_text_input) {
      out_active = false;
      out_supports_text_input = false;

      if (!st.dbus_conn) {
        GError *err = nullptr;
        st.dbus_conn = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
        if (!st.dbus_conn) {
          if (!st.dbus_warned) {
            BOOST_LOG(info) << "Sunbeam session D-Bus unavailable: " << (err ? err->message : "unknown error");
            st.dbus_warned = true;
          }
          if (err) {
            g_error_free(err);
          }
          return false;
        }
      }

      GError *err = nullptr;
      GVariant *reply = g_dbus_connection_call_sync(
        st.dbus_conn,
        "org.kde.KWin",
        "/VirtualKeyboard",
        "org.freedesktop.DBus.Properties",
        "GetAll",
        g_variant_new("(s)", "org.kde.kwin.VirtualKeyboard"),
        G_VARIANT_TYPE("(a{sv})"),
        G_DBUS_CALL_FLAGS_NONE,
        150,
        nullptr,
        &err
      );
      if (!reply) {
        if (!st.dbus_warned) {
          BOOST_LOG(warning) << "Sunbeam KWin VirtualKeyboard query failed: " << (err ? err->message : "unknown error");
          st.dbus_warned = true;
        }
        if (err) {
          g_error_free(err);
        }
        return false;
      }

      GVariant *props = nullptr;
      g_variant_get(reply, "(@a{sv})", &props);
      if (props) {
        gboolean active = FALSE;
        gboolean supports = FALSE;
        if (g_variant_lookup(props, "active", "b", &active)) {
          out_active = (active != FALSE);
        }
        if (g_variant_lookup(props, "activeClientSupportsTextInput", "b", &supports)) {
          out_supports_text_input = (supports != FALSE);
        }
        g_variant_unref(props);
      }
      g_variant_unref(reply);
      return true;
    }

    bool query_kwin_pointer_locator(worker_state_t &st, int &out_pid, int &out_x, int &out_y) {
      out_pid = 0;
      out_x = 0;
      out_y = 0;

      if (!st.dbus_conn) {
        GError *err = nullptr;
        st.dbus_conn = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
        if (!st.dbus_conn) {
          if (err) {
            g_error_free(err);
          }
          return false;
        }
      }

      GError *err = nullptr;
      GVariant *reply = g_dbus_connection_call_sync(
        st.dbus_conn,
        "org.kde.KWin",
        "/org/freedesktop/a11y/Manager",
        "org.freedesktop.a11y.PointerLocator",
        "QueryPointer",
        nullptr,
        G_VARIANT_TYPE("(a{sv}dd)"),
        G_DBUS_CALL_FLAGS_NONE,
        150,
        nullptr,
        &err
      );
      if (!reply) {
        if (!st.ptr_dbus_warned) {
          BOOST_LOG(warning) << "Sunbeam KWin PointerLocator query failed: " << (err ? err->message : "unknown error");
          st.ptr_dbus_warned = true;
        }
        if (err) {
          g_error_free(err);
        }
        return false;
      }

      GVariant *app_data = nullptr;
      gdouble rel_x = 0.0;
      gdouble rel_y = 0.0;
      g_variant_get(reply, "(@a{sv}dd)", &app_data, &rel_x, &rel_y);
      if (app_data) {
        gint32 pid32 = 0;
        guint32 pidu32 = 0;
        if (g_variant_lookup(app_data, "pid", "i", &pid32)) {
          out_pid = static_cast<int>(pid32);
        } else if (g_variant_lookup(app_data, "pid", "u", &pidu32)) {
          out_pid = static_cast<int>(pidu32);
        }
        g_variant_unref(app_data);
      }
      g_variant_unref(reply);

      if (!std::isfinite(rel_x) || !std::isfinite(rel_y)) {
        return false;
      }
      out_x = static_cast<int>(std::lround(rel_x));
      out_y = static_cast<int>(std::lround(rel_y));
      return true;
    }
  #endif  // SUNBEAM_HAS_GIO

    void snapshot_atspi_state(worker_state_t &st, linux_probe_input_t &in) {
      std::lock_guard lg {st.mutex};
      in.atspi_valid = st.atspi.valid;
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
      if (st.atspi.valid) {
        const auto age = std::chrono::steady_clock::now() - st.atspi.updated_at;
        in.atspi_fresh = (age <= ATSPI_FRESH_WINDOW);
        in.atspi_editable = st.atspi.editable;
        in.atspi_document_editor = st.atspi.document_editor;
        in.atspi_focus_hop = st.atspi.focus_hop;
        in.atspi_has_y = st.atspi.has_y;
        in.atspi_y = st.atspi.y;
        in.atspi_pid = st.atspi.pid;
        in.elem_rect = st.atspi.elem_rect;
        in.caret_rect = st.atspi.caret_rect;
        in.local_elem_rect = st.atspi.local_elem_rect;
        in.local_caret_rect = st.atspi.local_caret_rect;
        in.coords_screen_space = st.atspi.coords_screen_space;
        in.window_local_y = st.atspi.window_local_y;
      }
    }

    detection_result_t probe_linux(worker_state_t &st) {
      linux_probe_input_t in;
      snapshot_atspi_state(st, in);
      {
        std::lock_guard lg {st.mutex};
        in.display_height = st.display_height;
      }
      if (st.has_abs_pointer.load(std::memory_order_acquire)) {
        const std::uint64_t packed = st.abs_pointer_xy.load(std::memory_order_relaxed);
        in.has_abs_pointer = true;
        in.abs_pointer_x = static_cast<int>(static_cast<std::int32_t>(packed >> 32));
        in.abs_pointer_y = static_cast<int>(static_cast<std::int32_t>(packed & 0xFFFFFFFFu));
      }

  #ifdef SUNSHINE_BUILD_X11
      if (!in.has_abs_pointer && std::getenv("WAYLAND_DISPLAY") == nullptr) {
        if (Display *dpy = XOpenDisplay(nullptr)) {
          const Window root = DefaultRootWindow(dpy);
          Window root_ret {};
          Window child_ret {};
          int rx = 0;
          int ry = 0;
          int wx = 0;
          int wy = 0;
          unsigned int mask = 0;
          if (XQueryPointer(dpy, root, &root_ret, &child_ret, &rx, &ry, &wx, &wy, &mask)) {
            in.has_abs_pointer = true;
            in.abs_pointer_x = rx;
            in.abs_pointer_y = ry;
          }
          XCloseDisplay(dpy);
        }
      }
  #endif

      bool kwin_ok = false;
      bool kwin_active = false;
      bool kwin_supports = false;
  #ifdef SUNBEAM_HAS_GIO
      kwin_ok = query_kwin_virtual_keyboard(st, kwin_active, kwin_supports);
      in.has_kwin_pointer = query_kwin_pointer_locator(st, in.kwin_pointer_pid, in.kwin_pointer_x, in.kwin_pointer_y);
  #endif
      in.kwin_text_input = kwin_ok && kwin_active && kwin_supports;

      const bool fresh_other_pid_non_editable =
        in.atspi_fresh &&
        !in.atspi_editable &&
        in.kwin_text_input &&
        in.has_kwin_pointer &&
        in.kwin_pointer_pid > 0 &&
        in.atspi_pid > 0 &&
        in.kwin_pointer_pid != in.atspi_pid;
      bool has_fresh_for_pointer = in.atspi_fresh && !fresh_other_pid_non_editable;

      if (!has_fresh_for_pointer && in.kwin_text_input && in.has_kwin_pointer && in.kwin_pointer_pid > 0) {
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
            st.atspi_by_pid[in.kwin_pointer_pid] = {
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
            while (st.atspi_by_pid.size() > ATSPI_PID_CACHE_LIMIT) {
              auto oldest = st.atspi_by_pid.begin();
              for (auto it = st.atspi_by_pid.begin(); it != st.atspi_by_pid.end(); ++it) {
                if (it->second.updated_at < oldest->second.updated_at) {
                  oldest = it;
                }
              }
              st.atspi_by_pid.erase(oldest);
            }
          }
        } else if (query_res.woke_any) {
          {
            std::unique_lock ul {st.mutex};
            st.atspi_cv.wait_for(ul, ATSPI_WAKE_WAIT, [&st, &in, wake_started_at] {
              return !st.running || (st.atspi.valid && st.atspi.pid == in.kwin_pointer_pid && st.atspi.updated_at >= wake_started_at);
            });
          }
          snapshot_atspi_state(st, in);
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
          st.atspi_by_pid.erase(in.kwin_pointer_pid);
        }
  #endif
        if (!has_fresh_for_pointer && !in.atspi_woke_sleeping_pid && !in.atspi_pid_no_editable_focus) {
          const bool current_matches = in.atspi_valid && in.atspi_editable && in.atspi_pid == in.kwin_pointer_pid;
          if (!current_matches) {
            std::lock_guard lg {st.mutex};
            if (auto it = st.atspi_by_pid.find(in.kwin_pointer_pid); it != st.atspi_by_pid.end()) {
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

      const detection_result_t result = evaluate_linux_probe(in);

      if (sunbeam::settings::text_input_diagnostics_enabled()) {
        BOOST_LOG(info) << "Sunbeam text_input probe [linux]: atspi_valid=" << in.atspi_valid
                        << " atspi_fresh=" << in.atspi_fresh
                        << " atspi_editable=" << in.atspi_editable
                        << " atspi_pid=" << in.atspi_pid
                        << " focus_hop=" << in.atspi_focus_hop
                        << " woke_pid=" << in.atspi_woke_sleeping_pid
                        << " no_ed_focus=" << in.atspi_pid_no_editable_focus
                        << " coords_screen=" << in.coords_screen_space
                        << " display_h=" << in.display_height
                        << " kwin_ptr=" << in.has_kwin_pointer
                        << "(" << in.kwin_pointer_pid << "," << in.kwin_pointer_x << "," << in.kwin_pointer_y << ")"
                        << " local_rect=(" << in.local_elem_rect.x << "," << in.local_elem_rect.y << ","
                        << in.local_elem_rect.width << "x" << in.local_elem_rect.height << ")"
                        << " local_caret=(" << in.local_caret_rect.x << "," << in.local_caret_rect.y << ","
                        << in.local_caret_rect.width << "x" << in.local_caret_rect.height << ")"
                        << " doc_editor=" << result.document_editor
                        << " kwin_ok=" << kwin_ok
                        << " kwin_active=" << kwin_active
                        << " kwin_supports=" << kwin_supports
                        << " kwin_text_input=" << in.kwin_text_input
                        << " -> active=" << result.active
                        << " indirect=" << result.indirect_focus
                        << " has_y=" << result.has_caret_y
                        << " y=" << result.caret_y;
      } else {
        BOOST_LOG(debug) << "Sunbeam text_input probe [linux]: atspi_valid=" << in.atspi_valid
                         << " atspi_fresh=" << in.atspi_fresh
                         << " atspi_editable=" << in.atspi_editable
                         << " atspi_pid=" << in.atspi_pid
                         << " focus_hop=" << in.atspi_focus_hop
                         << " woke_pid=" << in.atspi_woke_sleeping_pid
                         << " no_ed_focus=" << in.atspi_pid_no_editable_focus
                         << " coords_screen=" << in.coords_screen_space
                         << " display_h=" << in.display_height
                         << " kwin_ptr=" << in.has_kwin_pointer
                         << "(" << in.kwin_pointer_pid << "," << in.kwin_pointer_x << "," << in.kwin_pointer_y << ")"
                         << " local_rect=(" << in.local_elem_rect.x << "," << in.local_elem_rect.y << ","
                         << in.local_elem_rect.width << "x" << in.local_elem_rect.height << ")"
                         << " local_caret=(" << in.local_caret_rect.x << "," << in.local_caret_rect.y << ","
                         << in.local_caret_rect.width << "x" << in.local_caret_rect.height << ")"
                         << " doc_editor=" << result.document_editor
                         << " kwin_ok=" << kwin_ok
                         << " kwin_active=" << kwin_active
                         << " kwin_supports=" << kwin_supports
                         << " kwin_text_input=" << in.kwin_text_input
                         << " -> active=" << result.active
                         << " indirect=" << result.indirect_focus
                         << " has_y=" << result.has_caret_y
                         << " y=" << result.caret_y;
      }
      return result;
    }

#elif defined(_WIN32)
    class uia_holder_t {
    public:
      uia_holder_t() {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        com_initialized_ = SUCCEEDED(hr);
        if (com_initialized_ || hr == RPC_E_CHANGED_MODE) {
          CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_IUIAutomation, reinterpret_cast<void **>(&uia_));
        }
      }

      ~uia_holder_t() {
        if (uia_) {
          uia_->Release();
          uia_ = nullptr;
        }
        if (com_initialized_) {
          CoUninitialize();
        }
      }

      IUIAutomation *get() const {
        return uia_;
      }

    private:
      bool com_initialized_ = false;
      IUIAutomation *uia_ = nullptr;
    };

    bool query_uia_focused(
      IUIAutomation *uia,
      int display_height,
      bool &out_editable,
      bool &out_is_document,
      bool &out_has_rect,
      RECT &out_rect,
      int &out_y
    ) {
      out_editable = false;
      out_is_document = false;
      out_has_rect = false;
      out_rect = {};
      if (!uia) {
        return false;
      }

      IUIAutomationElement *elem = nullptr;
      if (FAILED(uia->GetFocusedElement(&elem)) || !elem) {
        return false;
      }

      BOOL is_enabled = TRUE;
      if (SUCCEEDED(elem->get_CurrentIsEnabled(&is_enabled)) && !is_enabled) {
        elem->Release();
        return true;
      }

      CONTROLTYPEID ctrl_type = 0;
      const bool has_ctrl_type = SUCCEEDED(elem->get_CurrentControlType(&ctrl_type));

      bool editable = false;
      VARIANT var;
      VariantInit(&var);

  #ifdef UIA_IsTextEditPatternAvailablePropertyId
      if (SUCCEEDED(elem->GetCurrentPropertyValue(UIA_IsTextEditPatternAvailablePropertyId, &var)) && var.vt == VT_BOOL && var.boolVal == VARIANT_TRUE) {
        editable = true;
      }
      VariantClear(&var);
  #endif

      if (!editable && has_ctrl_type) {
        if (ctrl_type == UIA_EditControlTypeId || ctrl_type == UIA_DocumentControlTypeId) {
          bool read_only = false;
          if (SUCCEEDED(elem->GetCurrentPropertyValue(UIA_ValueIsReadOnlyPropertyId, &var)) && var.vt == VT_BOOL && var.boolVal == VARIANT_TRUE) {
            read_only = true;
          }
          VariantClear(&var);
          editable = !read_only;
        }
      }

      if (!editable) {
        bool has_value = false;
        if (SUCCEEDED(elem->GetCurrentPropertyValue(UIA_IsValuePatternAvailablePropertyId, &var)) && var.vt == VT_BOOL && var.boolVal == VARIANT_TRUE) {
          has_value = true;
        }
        VariantClear(&var);

        bool has_text = false;
        if (SUCCEEDED(elem->GetCurrentPropertyValue(UIA_IsTextPatternAvailablePropertyId, &var)) && var.vt == VT_BOOL && var.boolVal == VARIANT_TRUE) {
          has_text = true;
        }
        VariantClear(&var);

        if (has_value && has_text) {
          bool read_only = false;
          if (SUCCEEDED(elem->GetCurrentPropertyValue(UIA_ValueIsReadOnlyPropertyId, &var)) && var.vt == VT_BOOL && var.boolVal == VARIANT_TRUE) {
            read_only = true;
          }
          VariantClear(&var);
          editable = !read_only;
        }
      }

      out_editable = editable;
      if (editable) {
        RECT rect {};
        rect_t r {};
        if (SUCCEEDED(elem->get_CurrentBoundingRectangle(&rect)) && rect.bottom > rect.top) {
          out_has_rect = true;
          out_rect = rect;
          out_y = static_cast<int>((rect.top + rect.bottom) / 2);
          r = {
            static_cast<int>(rect.left),
            static_cast<int>(rect.top),
            static_cast<int>(rect.right - rect.left),
            static_cast<int>(rect.bottom - rect.top)
          };
        }
        const bool is_doc_role = has_ctrl_type && ctrl_type == UIA_DocumentControlTypeId;
        const bool is_password = false;
        out_is_document = classify_document_editor(
          is_doc_role,
          false,
          is_password,
          false,
          !is_doc_role && r.height >= 300,
          false,
          r,
          display_height
        );
      }

      elem->Release();
      return true;
    }

    detection_result_t probe_windows(IUIAutomation *uia, int display_height) {
      detection_result_t result;

      bool has_caret_pt = false;
      POINT caret_pt {};
      GUITHREADINFO gui {};
      gui.cbSize = sizeof(gui);
      if (GetGUIThreadInfo(0, &gui) && gui.hwndCaret) {
        if (gui.rcCaret.bottom > gui.rcCaret.top || gui.rcCaret.right > gui.rcCaret.left) {
          POINT pt {gui.rcCaret.left, (gui.rcCaret.top + gui.rcCaret.bottom) / 2};
          if (ClientToScreen(gui.hwndCaret, &pt)) {
            has_caret_pt = true;
            caret_pt = pt;
            result.active = true;
            result.has_caret_y = true;
            result.caret_y = static_cast<int>(pt.y);
          }
        }
      }

      bool uia_editable = false;
      bool uia_is_document = false;
      bool uia_has_rect = false;
      RECT uia_rect {};
      int uia_y = 0;
      const bool uia_queried = query_uia_focused(uia, display_height, uia_editable, uia_is_document, uia_has_rect, uia_rect, uia_y);
      if (uia_queried && uia_editable) {
        result.active = true;
        result.document_editor = uia_is_document;
        if (!result.has_caret_y && uia_has_rect) {
          result.has_caret_y = true;
          result.caret_y = uia_y;
        }
      }

      CURSORINFO ci {};
      ci.cbSize = sizeof(ci);
      if (GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING)) {
        if (!result.active && !uia_queried && ci.hCursor == LoadCursor(nullptr, IDC_IBEAM)) {
          result.active = true;
        }
        if (result.active && !result.has_caret_y) {
          result.has_caret_y = true;
          result.caret_y = static_cast<int>(ci.ptScreenPos.y);
        }
        if (result.active && (uia_has_rect || has_caret_pt)) {
          const rect_t elem_r = uia_has_rect ? rect_t {
                                                 static_cast<int>(uia_rect.left),
                                                 static_cast<int>(uia_rect.top),
                                                 static_cast<int>(uia_rect.right - uia_rect.left),
                                                 static_cast<int>(uia_rect.bottom - uia_rect.top)
                                               } :
                                               rect_t {};
          const rect_t caret_r = has_caret_pt ? rect_t {static_cast<int>(caret_pt.x), static_cast<int>(caret_pt.y), 2, 16} : rect_t {};
          if (is_normal_sized_rect(elem_r)) {
            if (!is_point_near_rect(ci.ptScreenPos.x, ci.ptScreenPos.y, elem_r, 8)) {
              result.indirect_focus = true;
            }
          } else {
            const bool near_elem = elem_r.valid() && is_point_near_rect(ci.ptScreenPos.x, ci.ptScreenPos.y, elem_r, 32);
            const bool near_caret = caret_r.valid() && is_point_near_rect(ci.ptScreenPos.x, ci.ptScreenPos.y, caret_r, 48);
            if (!near_elem && !near_caret) {
              result.indirect_focus = true;
            }
          }
        }
        if (result.has_caret_y) {
          POINT pt {ci.ptScreenPos.x, static_cast<LONG>(result.caret_y)};
          HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
          MONITORINFO mi {};
          mi.cbSize = sizeof(mi);
          if (mon && GetMonitorInfo(mon, &mi)) {
            result.has_display_override = true;
            result.display_top_override = static_cast<int>(mi.rcMonitor.top);
            result.display_height_override = static_cast<int>(mi.rcMonitor.bottom - mi.rcMonitor.top);
          }
        }
      }

      return result;
    }
#endif

    void worker_loop() {
      auto &st = state();
#ifdef _WIN32
      uia_holder_t uia_holder;
#endif

      while (true) {
        {
          std::unique_lock ul {st.mutex};
          st.cv.wait(ul, [&st] {
            return !st.running || st.pending_click;
          });
          if (!st.running) {
            break;
          }
          while (st.running && st.pending_click) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= st.click_deadline) {
              break;
            }
            st.cv.wait_until(ul, st.click_deadline);
          }
          if (!st.running) {
            break;
          }
          if (!st.pending_click) {
            continue;
          }
          st.pending_click = false;
        }

        sender_fn sender_copy;
        int display_top = 0;
        int display_height = 0;
#ifdef SUNSHINE_TESTS
        probe_fn test_probe_copy;
#endif
        {
          std::lock_guard lg {st.mutex};
          sender_copy = st.sender;
          display_top = st.display_top;
          display_height = st.display_height;
#ifdef SUNSHINE_TESTS
          test_probe_copy = st.test_probe;
#endif
        }

        if (!sender_copy) {
          if (sunbeam::settings::text_input_diagnostics_enabled()) {
            BOOST_LOG(info) << "Sunbeam text_input: click skipped (no active sender)";
          } else {
            BOOST_LOG(debug) << "Sunbeam text_input: click skipped (no active sender)";
          }
          continue;
        }

        detection_result_t det;
#ifdef SUNSHINE_TESTS
        if (test_probe_copy) {
          det = test_probe_copy();
        } else
#endif
        {
#ifdef __linux__
          det = probe_linux(st);
#elif defined(_WIN32)
          det = probe_windows(uia_holder.get(), display_height);
#endif
        }

        if (det.has_display_override && det.display_height_override > 0) {
          display_top = det.display_top_override;
          display_height = det.display_height_override;
        }

        state_t out;
        out.flags = FLAG_FROM_CLICK;
        if (det.active) {
          out.flags |= FLAG_ACTIVE;
          if (det.indirect_focus) {
            out.flags |= FLAG_INDIRECT_FOCUS;
          }
          if (det.document_editor) {
            out.flags |= FLAG_DOCUMENT_EDITOR;
          }
        }
        if (det.active && det.has_caret_y && display_height > 0) {
          out.flags |= FLAG_HAS_CARET_Y;
          out.caret_y_norm = normalize_caret_y(det.caret_y, display_top, display_height);
        }

        {
          std::lock_guard lg {st.mutex};
          st.seq = static_cast<std::uint16_t>(st.seq + 1);
          out.seq = st.seq;
          sender_copy = st.sender;
        }

        if (sender_copy) {
          if (sunbeam::settings::text_input_diagnostics_enabled()) {
            BOOST_LOG(info) << "Sunbeam text_input send: seq=" << out.seq
                            << " flags=0x" << std::hex << static_cast<unsigned>(out.flags) << std::dec
                            << " caret_y_norm=" << out.caret_y_norm
                            << " display=(" << display_top << "," << display_height << ")";
          } else {
            BOOST_LOG(debug) << "Sunbeam text_input send: seq=" << out.seq
                             << " flags=0x" << std::hex << static_cast<unsigned>(out.flags) << std::dec
                             << " caret_y_norm=" << out.caret_y_norm
                             << " display=(" << display_top << "," << display_height << ")";
          }
          sender_copy(out);
        }
      }

#if defined(__linux__) && defined(SUNBEAM_HAS_GIO)
      if (st.dbus_conn) {
        g_object_unref(st.dbus_conn);
        st.dbus_conn = nullptr;
      }
#endif
    }
  }  // namespace

  std::array<std::uint8_t, 6> encode_packet(std::uint8_t flags, std::uint16_t caret_y_norm, std::uint16_t seq) {
    return {
      flags,
      0,
      static_cast<std::uint8_t>(caret_y_norm & 0xFFu),
      static_cast<std::uint8_t>((caret_y_norm >> 8) & 0xFFu),
      static_cast<std::uint8_t>(seq & 0xFFu),
      static_cast<std::uint8_t>((seq >> 8) & 0xFFu),
    };
  }

  std::uint16_t normalize_caret_y(int caret_y, int display_top, int display_height) {
    if (display_height <= 0) {
      return 0;
    }
    const long long rel = static_cast<long long>(caret_y) - static_cast<long long>(display_top);
    if (rel <= 0) {
      return 0;
    }
    if (rel >= display_height) {
      return 65535;
    }
    const long long scaled = (rel * 65535LL + (display_height / 2)) / display_height;
    return static_cast<std::uint16_t>(std::clamp<long long>(scaled, 0, 65535));
  }

  bool is_point_near_rect(int px, int py, const rect_t &rect, int pad) {
    if (!rect.valid()) {
      return false;
    }
    const int eff_pad = (rect.width <= 4 || rect.height <= 4) ? std::max(pad, 48) : std::max(0, pad);
    const long long left = static_cast<long long>(rect.x) - eff_pad;
    const long long top = static_cast<long long>(rect.y) - eff_pad;
    const long long right = static_cast<long long>(rect.x) + rect.width + eff_pad;
    const long long bottom = static_cast<long long>(rect.y) + rect.height + eff_pad;
    return px >= left && px <= right && py >= top && py <= bottom;
  }

  rect_t normalize_window_local_rect(const rect_t &elem_rect, const rect_t &frame_rect, const rect_t &doc_rect, double display_scale) {
    if (!elem_rect.valid()) {
      return {};
    }
    if (!frame_rect.valid()) {
      return elem_rect;
    }

    const bool doc_exceeds_frame = doc_rect.valid() && (doc_rect.width > frame_rect.width + 8 ||
                                                        doc_rect.height > frame_rect.height + 8 ||
                                                        (doc_rect.x + doc_rect.width) > (frame_rect.x + frame_rect.width) + 8 ||
                                                        (doc_rect.y + doc_rect.height) > (frame_rect.y + frame_rect.height) + 8);
    const bool elem_exceeds_frame =
      (elem_rect.x + elem_rect.width) > (frame_rect.x + frame_rect.width) + 8 ||
      (elem_rect.y + elem_rect.height) > (frame_rect.y + frame_rect.height) + 8;

    if (doc_exceeds_frame || elem_exceeds_frame) {
      double scale = display_scale;
      if (scale <= 1.05 && doc_rect.valid() && frame_rect.width > 0 && frame_rect.height > 0) {
        scale = std::max(
          static_cast<double>(doc_rect.width) / static_cast<double>(frame_rect.width),
          static_cast<double>(doc_rect.height) / static_cast<double>(frame_rect.height)
        );
      }
      if (scale > 1.05) {
        const double orig_x = (frame_rect.x == 0) ? 0.0 : ((doc_rect.valid() && std::abs(doc_rect.x - frame_rect.x) <= 8) ? static_cast<double>(frame_rect.x) : static_cast<double>(frame_rect.x) * scale);
        const double orig_y = (frame_rect.y == 0) ? 0.0 : ((doc_rect.valid() && std::abs(doc_rect.y - frame_rect.y) <= 8) ? static_cast<double>(frame_rect.y) : static_cast<double>(frame_rect.y) * scale);
        return {
          static_cast<int>(std::lround((static_cast<double>(elem_rect.x) - orig_x) / scale)),
          static_cast<int>(std::lround((static_cast<double>(elem_rect.y) - orig_y) / scale)),
          std::max(1, static_cast<int>(std::lround(static_cast<double>(elem_rect.width) / scale))),
          std::max(1, static_cast<int>(std::lround(static_cast<double>(elem_rect.height) / scale)))
        };
      }
    }

    return {
      elem_rect.x - frame_rect.x,
      elem_rect.y - frame_rect.y,
      elem_rect.width,
      elem_rect.height
    };
  }

  bool is_rect_within_frame(const rect_t &local_rect, int frame_width, int frame_height) {
    if (!local_rect.valid()) {
      return false;
    }
    if (frame_width <= 0 || frame_height <= 0) {
      return true;
    }
    const long long right = static_cast<long long>(local_rect.x) + local_rect.width;
    const long long bottom = static_cast<long long>(local_rect.y) + local_rect.height;
    return local_rect.x < frame_width && right > 0 && local_rect.y < frame_height && bottom > 0;
  }

  detection_result_t evaluate_linux_probe(const linux_probe_input_t &in) {
    detection_result_t result;
    const bool fresh_other_pid_non_editable =
      in.atspi_fresh &&
      !in.atspi_editable &&
      in.kwin_text_input &&
      in.has_kwin_pointer &&
      in.kwin_pointer_pid > 0 &&
      in.atspi_pid > 0 &&
      in.kwin_pointer_pid != in.atspi_pid;
    const bool use_fresh_atspi = in.atspi_fresh && !fresh_other_pid_non_editable;

    if (use_fresh_atspi) {
      result.active = in.atspi_editable;
    } else {
      result.active = in.kwin_text_input;
    }

    if (!result.active) {
      return result;
    }

    const bool cached_matches =
      !use_fresh_atspi &&
      in.atspi_valid &&
      in.atspi_editable &&
      (!in.has_kwin_pointer || in.atspi_pid <= 0 || in.kwin_pointer_pid <= 0 || in.kwin_pointer_pid == in.atspi_pid);
    const bool have_atspi_meta = (use_fresh_atspi && in.atspi_editable) || cached_matches;

    if (!have_atspi_meta) {
      if (in.atspi_woke_sleeping_pid || in.atspi_pid_no_editable_focus) {
        result.indirect_focus = true;
      }
      return result;
    }

    result.document_editor = in.atspi_document_editor;

    bool hit_miss = false;
    if (in.has_kwin_pointer) {
      if (use_fresh_atspi && in.kwin_pointer_pid > 0 && in.atspi_pid > 0 && in.kwin_pointer_pid != in.atspi_pid) {
        hit_miss = true;
      } else if (is_normal_sized_rect(in.local_elem_rect)) {
        hit_miss = !is_point_near_rect(in.kwin_pointer_x, in.kwin_pointer_y, in.local_elem_rect, 2);
      } else if (in.local_elem_rect.valid() || in.local_caret_rect.valid()) {
        const bool near_elem = in.local_elem_rect.valid() &&
                               is_point_near_rect(in.kwin_pointer_x, in.kwin_pointer_y, in.local_elem_rect, 32);
        const bool near_caret = in.local_caret_rect.valid() &&
                                is_point_near_rect(in.kwin_pointer_x, in.kwin_pointer_y, in.local_caret_rect, 48);
        hit_miss = !near_elem && !near_caret;
      }
    } else if (in.coords_screen_space && in.has_abs_pointer && (in.elem_rect.valid() || in.caret_rect.valid())) {
      if (is_normal_sized_rect(in.elem_rect)) {
        hit_miss = !is_point_near_rect(in.abs_pointer_x, in.abs_pointer_y, in.elem_rect, 8);
      } else {
        const bool near_elem = in.elem_rect.valid() &&
                               is_point_near_rect(in.abs_pointer_x, in.abs_pointer_y, in.elem_rect, 32);
        const bool near_caret = in.caret_rect.valid() &&
                                is_point_near_rect(in.abs_pointer_x, in.abs_pointer_y, in.caret_rect, 48);
        hit_miss = !near_elem && !near_caret;
      }
    }

    result.indirect_focus = (use_fresh_atspi && in.atspi_focus_hop) || hit_miss;
    if (in.atspi_has_y) {
      result.has_caret_y = true;
      result.caret_y = in.atspi_y;
      if (in.window_local_y && in.display_height > 0) {
        result.has_display_override = true;
        result.display_top_override = 0;
        result.display_height_override = in.display_height;
      }
    }
    return result;
  }

  bool classify_document_editor(
    bool is_document_role,
    bool is_single_line,
    bool is_password,
    bool is_terminal,
    bool is_multi_line,
    bool has_editor_attr,
    const rect_t &elem_rect,
    int display_height
  ) {
    if (is_password || is_single_line || is_terminal) {
      return false;
    }
    if (is_document_role || has_editor_attr) {
      return true;
    }
    if (is_multi_line && elem_rect.height >= 300) {
      if (display_height <= 0) {
        return true;
      }
      return static_cast<long long>(elem_rect.height) * 100 >= static_cast<long long>(display_height) * 30;
    }
    return false;
  }

  void set_display_bounds(int top, int height) {
    auto &st = state();
    std::lock_guard lg {st.mutex};
    st.display_top = top;
    st.display_height = std::max(0, height);
  }

  void set_display_rect(int left, int top, int width, int height, double scale) {
    auto &st = state();
    std::lock_guard lg {st.mutex};
    st.display_left = left;
    st.display_top = top;
    st.display_width = std::max(0, width);
    st.display_height = std::max(0, height);
    st.display_scale = std::clamp(scale, 0.5, 8.0);
  }

  void notify_pointer_abs(int x, int y) {
    auto &st = state();
    const std::uint64_t packed = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(static_cast<std::int32_t>(x))) << 32) |
                                 static_cast<std::uint32_t>(static_cast<std::int32_t>(y));
    st.abs_pointer_xy.store(packed, std::memory_order_relaxed);
    st.has_abs_pointer.store(true, std::memory_order_release);
  }

  void notify_pointer_rel() {
    state().has_abs_pointer.store(false, std::memory_order_release);
  }

  void notify_left_click_press() {
    auto &st = state();
    std::lock_guard lg {st.mutex};
    if (!st.running) {
      return;
    }
    st.click_press_at = std::chrono::steady_clock::now();
  }

  void set_sender(sender_fn sender) {
    auto &st = state();
    std::lock_guard lg {st.mutex};
    st.sender = std::move(sender);
  }

  void start() {
    auto &st = state();
    {
      std::lock_guard lg {st.mutex};
      if (st.running) {
        return;
      }
      st.running = true;
      st.pending_click = false;
    }

#if defined(__linux__) && defined(SUNBEAM_HAS_ATSPI)
    bool spawn_atspi = true;
  #ifdef SUNSHINE_TESTS
    {
      std::lock_guard lg {st.mutex};
      spawn_atspi = !static_cast<bool>(st.test_probe);
    }
  #endif
    if (spawn_atspi) {
      {
        std::lock_guard lg {st.loop_mutex};
        st.atspi_stop_requested = false;
      }
      st.atspi_thread = std::thread(run_atspi_loop);
    }
#endif
    st.worker_thread = std::thread(worker_loop);
  }

  void stop() {
    auto &st = state();
    {
      std::lock_guard lg {st.mutex};
      if (!st.running) {
        return;
      }
      st.running = false;
      st.pending_click = false;
      st.cv.notify_all();
#ifdef __linux__
      st.atspi_cv.notify_all();
#endif
    }

#if defined(__linux__) && defined(SUNBEAM_HAS_ATSPI)
    {
      std::lock_guard lg {st.loop_mutex};
      st.atspi_stop_requested = true;
      if (st.atspi_loop && st.atspi_ctx) {
        g_main_context_invoke(
          st.atspi_ctx,
          [](gpointer data) -> gboolean {
            g_main_loop_quit(static_cast<GMainLoop *>(data));
            return G_SOURCE_REMOVE;
          },
          st.atspi_loop
        );
      }
    }
    if (st.atspi_thread.joinable()) {
      st.atspi_thread.join();
    }
#endif

    if (st.worker_thread.joinable()) {
      st.worker_thread.join();
    }
  }

  void notify_left_click_release() {
    auto &st = state();
    std::lock_guard lg {st.mutex};
    if (!st.running) {
      return;
    }
    const auto now = std::chrono::steady_clock::now();
    st.click_release_at = now;
    st.pending_click = true;
    st.click_deadline = now + st.debounce_delay;
    st.cv.notify_one();
  }

#ifdef SUNSHINE_TESTS
  namespace testing {
    void set_probe(probe_fn probe) {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      st.test_probe = std::move(probe);
    }

    void set_debounce_delay(std::chrono::milliseconds delay) {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      st.debounce_delay = std::max(0ms, delay);
    }

    void reset() {
      stop();
      auto &st = state();
      std::lock_guard lg {st.mutex};
      st.pending_click = false;
      st.debounce_delay = DEFAULT_DEBOUNCE;
      st.display_left = 0;
      st.display_top = 0;
      st.display_width = 0;
      st.display_height = 0;
      st.display_scale = 1.0;
      st.seq = 0;
      st.has_abs_pointer.store(false, std::memory_order_release);
      st.abs_pointer_xy.store(0, std::memory_order_relaxed);
      st.click_press_at = {};
      st.click_release_at = {};
      st.sender = {};
      st.test_probe = {};
  #ifdef __linux__
      st.atspi = {};
      st.atspi_by_pid.clear();
      st.atspi_wake_attempted_at.clear();
  #endif
    }
  }  // namespace testing
#endif
}  // namespace sunbeam::text_input
