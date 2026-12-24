/**
 * @file src/sunbeam_isolated_input.cpp
 * @brief Wayland org_kde_kwin_fake_input transport implementation for Sunbeam's isolated session.
 */

// local includes
#include "sunbeam_isolated_input.h"

#include "logging.h"
#include "sunbeam_isolated_keymap.h"

// standard includes
#include <algorithm>
#include <string_view>

#if defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)
  #include <wayland-client.h>

  // generated protocol header
  #include <fake-input.h>
#endif

namespace sunbeam::isolated_session::input {
  transport_t::~transport_t() {
    disconnect();
  }

  bool transport_t::connect(const char *socket_name) {
#if defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)
    std::lock_guard lg {mutex_};
    if (!client_.connect(socket_name, "Sunbeam", "Isolated Desktop Input", 1)) {
      BOOST_LOG(warning) << "Sunbeam isolated session: failed to connect org_kde_kwin_fake_input client";
      return false;
    }
    return true;
#else
    (void) socket_name;
    return false;
#endif
  }

  void transport_t::disconnect() {
    std::lock_guard lg {mutex_};
    client_.disconnect();
    active_touches_.clear();
  }

  void transport_t::move_mouse(int dx, int dy) {
#if defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)
    std::lock_guard lg {mutex_};
    if (!client_.is_connected()) {
      return;
    }
    org_kde_kwin_fake_input_pointer_motion(
      client_.proxy(),
      wl_fixed_from_int(dx),
      wl_fixed_from_int(dy)
    );
    client_.flush();
#else
    (void) dx;
    (void) dy;
#endif
  }

  void transport_t::abs_mouse(const platf::touch_port_t &tp, float x, float y, int logical_w, int logical_h) {
#if defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)
    const auto [lx, ly] = keymap::map_abs_to_logical(tp, x, y, logical_w, logical_h);
    std::lock_guard lg {mutex_};
    if (!client_.is_connected() || client_.version() < 3) {
      return;
    }
    org_kde_kwin_fake_input_pointer_motion_absolute(
      client_.proxy(),
      wl_fixed_from_double(lx),
      wl_fixed_from_double(ly)
    );
    client_.flush();
#else
    (void) tp;
    (void) x;
    (void) y;
    (void) logical_w;
    (void) logical_h;
#endif
  }

  void transport_t::button_mouse(int button, bool release) {
#if defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)
    const auto linux_btn = keymap::map_mouse_button_to_linux(button);
    if (!linux_btn) {
      return;
    }
    std::lock_guard lg {mutex_};
    if (!client_.is_connected()) {
      return;
    }
    org_kde_kwin_fake_input_button(client_.proxy(), *linux_btn, release ? 0u : 1u);
    client_.flush();
#else
    (void) button;
    (void) release;
#endif
  }

  void transport_t::scroll(int high_res_distance) {
#if defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)
    std::lock_guard lg {mutex_};
    if (!client_.is_connected()) {
      return;
    }
    const double value = -static_cast<double>(high_res_distance) / 120.0 * 15.0;
    org_kde_kwin_fake_input_axis(client_.proxy(), keymap::WL_AXIS_VERTICAL, wl_fixed_from_double(value));
    client_.flush();
#else
    (void) high_res_distance;
#endif
  }

  void transport_t::hscroll(int high_res_distance) {
#if defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)
    std::lock_guard lg {mutex_};
    if (!client_.is_connected()) {
      return;
    }
    const double value = static_cast<double>(high_res_distance) / 120.0 * 15.0;
    org_kde_kwin_fake_input_axis(client_.proxy(), keymap::WL_AXIS_HORIZONTAL, wl_fixed_from_double(value));
    client_.flush();
#else
    (void) high_res_distance;
#endif
  }

  void transport_t::keyboard_update(std::uint16_t modcode, bool release, std::uint8_t /*flags*/, bool extended) {
#if defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)
    const std::uint32_t linux_key = keymap::map_vk_to_linux_key(modcode, extended);
    if (linux_key == 0) {
      return;
    }
    std::lock_guard lg {mutex_};
    if (!client_.is_connected() || client_.version() < 4) {
      return;
    }
    org_kde_kwin_fake_input_keyboard_key(client_.proxy(), linux_key, release ? 0u : 1u);
    client_.flush();
#else
    (void) modcode;
    (void) release;
    (void) extended;
#endif
  }

  void transport_t::unicode(const char *utf8, int size) {
#if defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)
    if (!utf8 || size <= 0) {
      return;
    }
    const auto syms = keymap::utf8_to_xkb_keysyms(std::string_view(utf8, static_cast<std::size_t>(size)));
    if (syms.empty()) {
      return;
    }
    std::lock_guard lg {mutex_};
    if (!client_.is_connected() || client_.version() < 6) {
      return;
    }
    for (std::uint32_t sym : syms) {
      org_kde_kwin_fake_input_keyboard_keysym(client_.proxy(), sym, 1u);
      org_kde_kwin_fake_input_keyboard_keysym(client_.proxy(), sym, 0u);
    }
    client_.flush();
#else
    (void) utf8;
    (void) size;
#endif
  }

  void transport_t::touch_update(
    const platf::touch_port_t & /*tp*/,
    const platf::touch_input_t &touch,
    int logical_w,
    int logical_h
  ) {
#if defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)
    std::lock_guard lg {mutex_};
    if (!client_.is_connected() || client_.version() < 2) {
      return;
    }
    const double lx = std::clamp<double>(touch.x, 0.0, 1.0) * logical_w;
    const double ly = std::clamp<double>(touch.y, 0.0, 1.0) * logical_h;
    switch (touch.eventType) {
      case keymap::SB_TOUCH_CANCEL_ALL:
        org_kde_kwin_fake_input_touch_cancel(client_.proxy());
        active_touches_.clear();
        break;
      case keymap::SB_TOUCH_CANCEL:
        org_kde_kwin_fake_input_touch_up(client_.proxy(), touch.pointerId);
        org_kde_kwin_fake_input_touch_frame(client_.proxy());
        std::erase(active_touches_, touch.pointerId);
        break;
      case keymap::SB_TOUCH_UP:
        org_kde_kwin_fake_input_touch_up(client_.proxy(), touch.pointerId);
        org_kde_kwin_fake_input_touch_frame(client_.proxy());
        std::erase(active_touches_, touch.pointerId);
        break;
      case keymap::SB_TOUCH_DOWN:
        org_kde_kwin_fake_input_touch_down(
          client_.proxy(),
          touch.pointerId,
          wl_fixed_from_double(lx),
          wl_fixed_from_double(ly)
        );
        org_kde_kwin_fake_input_touch_frame(client_.proxy());
        if (std::find(active_touches_.begin(), active_touches_.end(), touch.pointerId) == active_touches_.end()) {
          active_touches_.push_back(touch.pointerId);
        }
        break;
      case keymap::SB_TOUCH_MOVE:
        org_kde_kwin_fake_input_touch_motion(
          client_.proxy(),
          touch.pointerId,
          wl_fixed_from_double(lx),
          wl_fixed_from_double(ly)
        );
        org_kde_kwin_fake_input_touch_frame(client_.proxy());
        break;
      default:
        return;
    }
    client_.flush();
#else
    (void) touch;
    (void) logical_w;
    (void) logical_h;
#endif
  }
}  // namespace sunbeam::isolated_session::input
