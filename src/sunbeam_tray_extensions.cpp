/**
 * @file src/sunbeam_tray_extensions.cpp
 * @brief Definitions for Sunbeam's default tray menu extensions and action callbacks.
 */

// standard includes
#include <cstdint>
#include <format>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

// local includes
#include "sunbeam_cursor_fx.h"
#include "sunbeam_isolated_session.h"
#include "sunbeam_monitor_mover.h"
#include "sunbeam_settings.h"
#include "sunbeam_tray.h"
#include "sunbeam_tray_extensions.h"
#include "sunbeam_virtual_display.h"

namespace sunbeam::tray {
#if defined(SUNSHINE_TRAY) && SUNSHINE_TRAY >= 1 && (defined(__linux__) || defined(_WIN32))
  namespace {
    std::mutex &refresh_cb_mutex() {
      static std::mutex mutex;
      return mutex;
    }

    std::function<void()> &refresh_callback() {
      static std::function<void()> cb;
      return cb;
    }

    void trigger_refresh() {
      std::function<void()> cb;
      {
        std::lock_guard lg {refresh_cb_mutex()};
        cb = refresh_callback();
      }
      if (cb) {
        cb();
      }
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
      trigger_refresh();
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
      trigger_refresh();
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

    void append_virtual_display_submenu(std::vector<menu_item_t> &items) {
      if (!sunbeam::virtual_display::is_supported()) {
        return;
      }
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

    void append_isolated_desktop_submenu(std::vector<menu_item_t> &items) {
      if (!sunbeam::isolated_session::is_supported()) {
        return;
      }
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

    void append_monitor_mover_submenu(std::vector<menu_item_t> &items) {
      if (!sunbeam::monitor_mover::is_supported()) {
        return;
      }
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
    void append_teleport_fx_submenu(std::vector<menu_item_t> &items) {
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
    }
  #endif
  }  // namespace

  void register_default_extensions(std::function<void()> refresh_cb) {
    {
      std::lock_guard lg {refresh_cb_mutex()};
      refresh_callback() = std::move(refresh_cb);
    }
    static std::once_flag once;
    std::call_once(once, []() {
      sunbeam::settings::set_on_change_callback(trigger_refresh);
      sunbeam::virtual_display::set_state_change_callback(trigger_refresh);
      sunbeam::isolated_session::set_state_change_callback(trigger_refresh);
      register_menu_extension([](std::vector<menu_item_t> &items) {
        append_virtual_display_submenu(items);
        append_isolated_desktop_submenu(items);
        append_monitor_mover_submenu(items);
  #ifdef SUNSHINE_BUILD_KWIN
        append_teleport_fx_submenu(items);
  #endif
      });
    });
  }
#else
  void register_default_extensions(std::function<void()> /*refresh_cb*/) {
  }
#endif
}  // namespace sunbeam::tray
