/**
 * @file src/sunbeam_isolated_keymap.h
 * @brief Virtual-key, mouse button, UTF-8 to XKB keysym, and absolute coordinate mapping
 *        helpers for Sunbeam's isolated Wayland session.
 */
#pragma once

// standard includes
#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

// local includes
#include "platform/common.h"

namespace sunbeam::isolated_session::keymap {
  // Sunshine button identifiers (match input.cpp / virtualhid_input.cpp).
  inline constexpr int SB_BUTTON_LEFT = 1;
  inline constexpr int SB_BUTTON_MIDDLE = 2;
  inline constexpr int SB_BUTTON_RIGHT = 3;
  inline constexpr int SB_BUTTON_X1 = 4;
  inline constexpr int SB_BUTTON_X2 = 5;

  // Sunshine touch event types (Limelight.h).
  inline constexpr std::uint8_t SB_TOUCH_DOWN = 0x07;
  inline constexpr std::uint8_t SB_TOUCH_UP = 0x08;
  inline constexpr std::uint8_t SB_TOUCH_MOVE = 0x09;
  inline constexpr std::uint8_t SB_TOUCH_CANCEL = 0x0A;
  inline constexpr std::uint8_t SB_TOUCH_CANCEL_ALL = 0x0B;

  // Wayland pointer axis constants.
  inline constexpr std::uint32_t WL_AXIS_VERTICAL = 0;
  inline constexpr std::uint32_t WL_AXIS_HORIZONTAL = 1;

  // XKB keysym constants.
  inline constexpr std::uint32_t XKB_KEY_TAB = 0xFF09;
  inline constexpr std::uint32_t XKB_KEY_RETURN = 0xFF0D;

  // Extended keyboard codes from libvirtualhid.
  inline constexpr std::uint16_t VK_EXT_UNDO = 0x0101;
  inline constexpr std::uint16_t VK_EXT_CUT = 0x0102;
  inline constexpr std::uint16_t VK_EXT_COPY = 0x0103;
  inline constexpr std::uint16_t VK_EXT_PASTE = 0x0104;

  std::uint32_t map_vk_to_linux_key(std::uint16_t vk_code, bool extended = false);
  std::optional<std::uint32_t> map_mouse_button_to_linux(int button);
  std::vector<std::uint32_t> utf8_to_xkb_keysyms(std::string_view utf8);
  std::pair<double, double> map_abs_to_logical(
    const platf::touch_port_t &tp,
    float x,
    float y,
    int logical_w,
    int logical_h
  );
}  // namespace sunbeam::isolated_session::keymap
