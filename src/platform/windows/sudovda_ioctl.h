/**
 * @file src/platform/windows/sudovda_ioctl.h
 * @brief SudoMaker Virtual Display Adapter (SudoVDA) IOCTL protocol definitions for Windows.
 */
#pragma once

#ifdef _WIN32

  // standard includes
  #include <cstdint>

  // platform includes
  // clang-format off
  #include <windows.h>
  #include <winioctl.h>
  // clang-format on

namespace sunbeam::sudovda {
  inline constexpr DWORD IOCTL_ADD_VIRTUAL_DISPLAY =
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS);
  inline constexpr DWORD IOCTL_REMOVE_VIRTUAL_DISPLAY =
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS);
  inline constexpr DWORD IOCTL_SET_RENDER_ADAPTER =
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS);
  inline constexpr DWORD IOCTL_GET_WATCHDOG =
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS);
  inline constexpr DWORD IOCTL_DRIVER_PING =
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x888, METHOD_BUFFERED, FILE_ANY_ACCESS);
  inline constexpr DWORD IOCTL_GET_PROTOCOL_VERSION =
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x8FF, METHOD_BUFFERED, FILE_ANY_ACCESS);

  struct protocol_version_t {
    std::uint8_t major = 0;
    std::uint8_t minor = 0;
    std::uint8_t incremental = 0;
    bool test_build = false;
  };

  inline constexpr protocol_version_t EXPECTED_PROTOCOL_VERSION {0, 2, 1, true};

  inline constexpr const char *HARDWARE_ID = "root\\sudomaker\\sudovda";

  // {4d36e968-e325-11ce-bfc1-08002be10318}
  inline constexpr GUID CLASS_GUID = {
    0x4d36e968,
    0xe325,
    0x11ce,
    {0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18},
  };

  // {e5bcc234-1e0c-418a-a0d4-ef8b7501414d}
  inline constexpr GUID INTERFACE_GUID = {
    0xe5bcc234,
    0x1e0c,
    0x418a,
    {0xa0, 0xd4, 0xef, 0x8b, 0x75, 0x01, 0x41, 0x4d},
  };

  struct add_params_t {
    UINT width;
    UINT height;
    UINT refresh_rate;
    GUID monitor_guid;
    CHAR device_name[14];
    CHAR serial_number[14];
  };

  struct remove_params_t {
    GUID monitor_guid;
  };

  struct add_out_t {
    LUID adapter_luid;
    UINT target_id;
  };

  struct set_render_adapter_params_t {
    LUID adapter_luid;
  };

  struct get_watchdog_out_t {
    UINT timeout;
    UINT countdown;
  };

  struct get_protocol_version_out_t {
    protocol_version_t version;
  };

  inline bool is_protocol_compatible(const protocol_version_t &other) {
    if (EXPECTED_PROTOCOL_VERSION.major != other.major) {
      return false;
    }
    if (EXPECTED_PROTOCOL_VERSION.minor > other.minor) {
      return false;
    }
    return true;
  }
}  // namespace sunbeam::sudovda

#endif  // _WIN32
