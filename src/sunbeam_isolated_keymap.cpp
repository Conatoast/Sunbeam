/**
 * @file src/sunbeam_isolated_keymap.cpp
 * @brief Virtual-key, mouse button, UTF-8 to XKB keysym, and absolute coordinate mapping
 *        implementations for Sunbeam's isolated Wayland session.
 */

// local includes
#include "sunbeam_isolated_keymap.h"

// standard includes
#include <algorithm>
#include <array>
#include <cstddef>

#ifdef __linux__
  #include <linux/input-event-codes.h>
#endif

namespace sunbeam::isolated_session::keymap {
  namespace {
    // Fallback constants when compiling pure unit tests on non-Linux hosts.
#ifndef BTN_LEFT
    constexpr std::uint32_t BTN_LEFT = 0x110;
    constexpr std::uint32_t BTN_RIGHT = 0x111;
    constexpr std::uint32_t BTN_MIDDLE = 0x112;
    constexpr std::uint32_t BTN_SIDE = 0x113;
    constexpr std::uint32_t BTN_EXTRA = 0x114;
#endif
  }  // namespace

  std::uint32_t map_vk_to_linux_key(std::uint16_t vk_code, bool /*extended*/) {
#ifdef __linux__
    static constexpr std::array<std::pair<std::uint16_t, std::uint32_t>, 53> special_keys {{
      {0x08, KEY_BACKSPACE},
      {0x09, KEY_TAB},
      {0x0D, KEY_ENTER},
      {0x10, KEY_LEFTSHIFT},
      {0xA0, KEY_LEFTSHIFT},
      {0x11, KEY_LEFTCTRL},
      {0xA2, KEY_LEFTCTRL},
      {0x12, KEY_LEFTALT},
      {0xA4, KEY_LEFTALT},
      {0x14, KEY_CAPSLOCK},
      {0x1B, KEY_ESC},
      {0x20, KEY_SPACE},
      {0x21, KEY_PAGEUP},
      {0x22, KEY_PAGEDOWN},
      {0x23, KEY_END},
      {0x24, KEY_HOME},
      {0x25, KEY_LEFT},
      {0x26, KEY_UP},
      {0x27, KEY_RIGHT},
      {0x28, KEY_DOWN},
      {0x2C, KEY_SYSRQ},
      {0x2D, KEY_INSERT},
      {0x2E, KEY_DELETE},
      {0x5B, KEY_LEFTMETA},
      {0x5C, KEY_RIGHTMETA},
      {0x5D, KEY_COMPOSE},
      {0x6A, KEY_KPASTERISK},
      {0x6B, KEY_KPPLUS},
      {0x6D, KEY_KPMINUS},
      {0x6E, KEY_KPDOT},
      {0x6F, KEY_KPSLASH},
      {0x90, KEY_NUMLOCK},
      {0x91, KEY_SCROLLLOCK},
      {0xA1, KEY_RIGHTSHIFT},
      {0xA3, KEY_RIGHTCTRL},
      {0xA5, KEY_RIGHTALT},
      {0xBA, KEY_SEMICOLON},
      {0xBB, KEY_EQUAL},
      {0xBC, KEY_COMMA},
      {0xBD, KEY_MINUS},
      {0xBE, KEY_DOT},
      {0xBF, KEY_SLASH},
      {0xC0, KEY_GRAVE},
      {0xC1, KEY_RO},
      {0xDB, KEY_LEFTBRACE},
      {0xDC, KEY_BACKSLASH},
      {0xDD, KEY_RIGHTBRACE},
      {0xDE, KEY_APOSTROPHE},
      {0xE2, KEY_102ND},
      {VK_EXT_UNDO, KEY_UNDO},
      {VK_EXT_CUT, KEY_CUT},
      {VK_EXT_COPY, KEY_COPY},
      {VK_EXT_PASTE, KEY_PASTE},
    }};
    for (const auto &[vk, linux_key] : special_keys) {
      if (vk == vk_code) {
        return linux_key;
      }
    }
    if (vk_code >= 0x30 && vk_code <= 0x39) {
      static constexpr std::array<std::uint32_t, 10> digits {
        KEY_0,
        KEY_1,
        KEY_2,
        KEY_3,
        KEY_4,
        KEY_5,
        KEY_6,
        KEY_7,
        KEY_8,
        KEY_9,
      };
      return digits[vk_code - 0x30];
    }
    if (vk_code >= 0x41 && vk_code <= 0x5A) {
      static constexpr std::array<std::uint32_t, 26> letters {
        KEY_A,
        KEY_B,
        KEY_C,
        KEY_D,
        KEY_E,
        KEY_F,
        KEY_G,
        KEY_H,
        KEY_I,
        KEY_J,
        KEY_K,
        KEY_L,
        KEY_M,
        KEY_N,
        KEY_O,
        KEY_P,
        KEY_Q,
        KEY_R,
        KEY_S,
        KEY_T,
        KEY_U,
        KEY_V,
        KEY_W,
        KEY_X,
        KEY_Y,
        KEY_Z,
      };
      return letters[vk_code - 0x41];
    }
    if (vk_code >= 0x60 && vk_code <= 0x69) {
      static constexpr std::array<std::uint32_t, 10> kp_digits {
        KEY_KP0,
        KEY_KP1,
        KEY_KP2,
        KEY_KP3,
        KEY_KP4,
        KEY_KP5,
        KEY_KP6,
        KEY_KP7,
        KEY_KP8,
        KEY_KP9,
      };
      return kp_digits[vk_code - 0x60];
    }
    if (vk_code >= 0x70 && vk_code <= 0x87) {
      static constexpr std::array<std::uint32_t, 24> fkeys {
        KEY_F1,
        KEY_F2,
        KEY_F3,
        KEY_F4,
        KEY_F5,
        KEY_F6,
        KEY_F7,
        KEY_F8,
        KEY_F9,
        KEY_F10,
        KEY_F11,
        KEY_F12,
        KEY_F13,
        KEY_F14,
        KEY_F15,
        KEY_F16,
        KEY_F17,
        KEY_F18,
        KEY_F19,
        KEY_F20,
        KEY_F21,
        KEY_F22,
        KEY_F23,
        KEY_F24,
      };
      return fkeys[vk_code - 0x70];
    }
#else
    (void) vk_code;
#endif
    return 0;
  }

  std::optional<std::uint32_t> map_mouse_button_to_linux(int button) {
    switch (button) {
      case SB_BUTTON_LEFT:
        return BTN_LEFT;
      case SB_BUTTON_MIDDLE:
        return BTN_MIDDLE;
      case SB_BUTTON_RIGHT:
        return BTN_RIGHT;
      case SB_BUTTON_X1:
        return BTN_SIDE;
      case SB_BUTTON_X2:
        return BTN_EXTRA;
      default:
        return std::nullopt;
    }
  }

  std::vector<std::uint32_t> utf8_to_xkb_keysyms(std::string_view utf8) {
    std::vector<std::uint32_t> out;
    std::size_t i = 0;
    while (i < utf8.size()) {
      const auto b0 = static_cast<unsigned char>(utf8[i]);
      std::uint32_t cp = 0;
      std::size_t len = 1;
      if (b0 < 0x80) {
        cp = b0;
        len = 1;
      } else if ((b0 & 0xE0) == 0xC0 && i + 1 < utf8.size()) {
        const auto b1 = static_cast<unsigned char>(utf8[i + 1]);
        if ((b1 & 0xC0) != 0x80) {
          ++i;
          continue;
        }
        cp = ((b0 & 0x1F) << 6) | (b1 & 0x3F);
        if (cp < 0x80) {
          i += 2;
          continue;
        }
        len = 2;
      } else if ((b0 & 0xF0) == 0xE0 && i + 2 < utf8.size()) {
        const auto b1 = static_cast<unsigned char>(utf8[i + 1]);
        const auto b2 = static_cast<unsigned char>(utf8[i + 2]);
        if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80) {
          ++i;
          continue;
        }
        cp = ((b0 & 0x0F) << 12) | ((b1 & 0x3F) << 6) | (b2 & 0x3F);
        if (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF)) {
          i += 3;
          continue;
        }
        len = 3;
      } else if ((b0 & 0xF8) == 0xF0 && i + 3 < utf8.size()) {
        const auto b1 = static_cast<unsigned char>(utf8[i + 1]);
        const auto b2 = static_cast<unsigned char>(utf8[i + 2]);
        const auto b3 = static_cast<unsigned char>(utf8[i + 3]);
        if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80 || (b3 & 0xC0) != 0x80) {
          ++i;
          continue;
        }
        cp = ((b0 & 0x07) << 18) | ((b1 & 0x3F) << 12) | ((b2 & 0x3F) << 6) | (b3 & 0x3F);
        if (cp < 0x10000 || cp > 0x10FFFF) {
          i += 4;
          continue;
        }
        len = 4;
      } else {
        ++i;
        continue;
      }
      i += len;

      if (cp == '\n' || cp == '\r') {
        out.push_back(XKB_KEY_RETURN);
      } else if (cp == '\t') {
        out.push_back(XKB_KEY_TAB);
      } else if (cp >= 0x20 && cp <= 0xFF) {
        out.push_back(cp);
      } else if (cp > 0xFF) {
        out.push_back(0x01000000u | cp);
      }
    }
    return out;
  }

  std::pair<double, double> map_abs_to_logical(
    const platf::touch_port_t &tp,
    float x,
    float y,
    int logical_w,
    int logical_h
  ) {
    const double src_w = tp.logical_width > 0 ? tp.logical_width : (tp.width > 0 ? tp.width : logical_w);
    const double src_h = tp.logical_height > 0 ? tp.logical_height : (tp.height > 0 ? tp.height : logical_h);
    const double dst_w = logical_w > 0 ? logical_w : src_w;
    const double dst_h = logical_h > 0 ? logical_h : src_h;
    if (src_w <= 0.0 || src_h <= 0.0) {
      return {0.0, 0.0};
    }
    const double rel_x = static_cast<double>(x) - static_cast<double>(tp.offset_x);
    const double rel_y = static_cast<double>(y) - static_cast<double>(tp.offset_y);
    const double nx = std::clamp(rel_x / src_w, 0.0, 1.0);
    const double ny = std::clamp(rel_y / src_h, 0.0, 1.0);
    return {nx * dst_w, ny * dst_h};
  }
}  // namespace sunbeam::isolated_session::keymap
