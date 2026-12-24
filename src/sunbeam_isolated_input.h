/**
 * @file src/sunbeam_isolated_input.h
 * @brief Wayland org_kde_kwin_fake_input transport for Sunbeam's isolated co-op session.
 */
#pragma once

// standard includes
#include <cstdint>
#include <mutex>
#include <vector>

// local includes
#include "platform/common.h"
#include "sunbeam_kwin_fake_input.h"

namespace sunbeam::isolated_session::input {
  /**
   * @brief Thread-safe fake-input injector targeting the isolated nested KWin Wayland socket.
   */
  class transport_t {
  public:
    transport_t() = default;
    ~transport_t();

    transport_t(const transport_t &) = delete;
    transport_t &operator=(const transport_t &) = delete;
    transport_t(transport_t &&) = delete;
    transport_t &operator=(transport_t &&) = delete;

    bool connect(const char *socket_name);
    void disconnect();

    void move_mouse(int dx, int dy);
    void abs_mouse(const platf::touch_port_t &tp, float x, float y, int logical_w, int logical_h);
    void button_mouse(int button, bool release);
    void scroll(int high_res_distance);
    void hscroll(int high_res_distance);
    void keyboard_update(std::uint16_t modcode, bool release, std::uint8_t flags, bool extended = false);
    void unicode(const char *utf8, int size);
    void touch_update(
      const platf::touch_port_t &tp,
      const platf::touch_input_t &touch,
      int logical_w,
      int logical_h
    );

  private:
    std::mutex mutex_;
    sunbeam::kwin_fake_input::client_t client_;
    std::vector<std::uint32_t> active_touches_;
  };
}  // namespace sunbeam::isolated_session::input
