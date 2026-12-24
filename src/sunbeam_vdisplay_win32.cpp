/**
 * @file src/sunbeam_vdisplay_win32.cpp
 * @brief Windows SudoVDA / MTT VDD virtual display backend for sunbeam_virtual_display.
 */

// local includes
#include "sunbeam_vdisplay_backend.h"

#ifdef _WIN32

  // local includes
  #include "logging.h"
  #include "platform/windows/sudovda_ioctl.h"
  #include "platform/windows/utf_utils.h"

  // standard includes
  #include <algorithm>
  #include <chrono>
  #include <cmath>
  #include <condition_variable>
  #include <cstdint>
  #include <cstring>
  #include <memory>
  #include <mutex>
  #include <optional>
  #include <string>
  #include <thread>
  #include <vector>

  // system includes
  // clang-format off
  #include <windows.h>
  #include <setupapi.h>
  // clang-format on

namespace sunbeam::virtual_display::detail {
  namespace {
    // Deterministic GUID identifying Sunbeam's virtual monitor in SudoVDA.
    constexpr GUID SUNBEAM_VIRTUAL_MONITOR_GUID = {
      0x5b8e4f10,
      0x9c2a,
      0x4d3b,
      {0x8e, 0x11, 0x55, 0x73, 0x75, 0x6e, 0x62, 0x6d},
    };

    constexpr auto DISPLAYCONFIG_GET_DPI_SCALE = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(-3);
    constexpr auto DISPLAYCONFIG_SET_DPI_SCALE = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(-4);

    struct displayconfig_dpi_scale_get_t {
      DISPLAYCONFIG_DEVICE_INFO_HEADER header;
      std::int32_t min_scale_rel;
      std::int32_t cur_scale_rel;
      std::int32_t max_scale_rel;
    };

    struct displayconfig_dpi_scale_set_t {
      DISPLAYCONFIG_DEVICE_INFO_HEADER header;
      std::int32_t scale_rel;
    };

    struct win_display_match_t {
      std::string device_name;
      LUID adapter_luid {};
      UINT source_id = 0;
    };

    HANDLE open_sudovda_device() {
      HDEVINFO dev_info = SetupDiGetClassDevsA(
        &sudovda::INTERFACE_GUID,
        nullptr,
        nullptr,
        DIGCF_PRESENT | DIGCF_DEVICEINTERFACE
      );
      if (dev_info == INVALID_HANDLE_VALUE) {
        return INVALID_HANDLE_VALUE;
      }

      HANDLE handle = INVALID_HANDLE_VALUE;
      SP_DEVICE_INTERFACE_DATA iface_data {};
      iface_data.cbSize = sizeof(iface_data);

      for (DWORD i = 0; SetupDiEnumDeviceInterfaces(dev_info, nullptr, &sudovda::INTERFACE_GUID, i, &iface_data); ++i) {
        DWORD detail_size = 0;
        SetupDiGetDeviceInterfaceDetailA(dev_info, &iface_data, nullptr, 0, &detail_size, nullptr);
        if (detail_size < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_A)) {
          continue;
        }
        std::vector<std::uint8_t> buf(detail_size, 0);
        auto *detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_A *>(buf.data());
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_A);
        if (SetupDiGetDeviceInterfaceDetailA(dev_info, &iface_data, detail, detail_size, &detail_size, nullptr)) {
          HANDLE candidate = CreateFileA(
            detail->DevicePath,
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH,
            nullptr
          );
          if (candidate != nullptr && candidate != INVALID_HANDLE_VALUE) {
            handle = candidate;
            break;
          }
        }
      }

      SetupDiDestroyDeviceInfoList(dev_info);
      return handle;
    }

    bool sudovda_check_compatible(HANDLE handle) {
      sudovda::get_protocol_version_out_t out {};
      DWORD bytes_returned = 0;
      if (!DeviceIoControl(
            handle,
            sudovda::IOCTL_GET_PROTOCOL_VERSION,
            nullptr,
            0,
            &out,
            sizeof(out),
            &bytes_returned,
            nullptr
          )) {
        return false;
      }
      return sudovda::is_protocol_compatible(out.version);
    }

    bool sudovda_ping(HANDLE handle) {
      DWORD bytes_returned = 0;
      return DeviceIoControl(
               handle,
               sudovda::IOCTL_DRIVER_PING,
               nullptr,
               0,
               nullptr,
               0,
               &bytes_returned,
               nullptr
             ) != FALSE;
    }

    UINT sudovda_get_watchdog_timeout_seconds(HANDLE handle) {
      sudovda::get_watchdog_out_t out {};
      DWORD bytes_returned = 0;
      if (!DeviceIoControl(
            handle,
            sudovda::IOCTL_GET_WATCHDOG,
            nullptr,
            0,
            &out,
            sizeof(out),
            &bytes_returned,
            nullptr
          )) {
        return 10;
      }
      return out.timeout > 0 ? out.timeout : 10;
    }

    bool find_sudovda_display_path(const sudovda::add_out_t &added, win_display_match_t &out_match) {
      UINT path_count = 0;
      UINT mode_count = 0;
      if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) != ERROR_SUCCESS) {
        return false;
      }
      std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
      std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
      if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count, modes.data(), nullptr) != ERROR_SUCCESS) {
        return false;
      }
      for (const auto &path : paths) {
        if (path.targetInfo.id != added.target_id) {
          continue;
        }
        if (path.targetInfo.adapterId.LowPart != added.adapter_luid.LowPart ||
            path.targetInfo.adapterId.HighPart != added.adapter_luid.HighPart) {
          continue;
        }
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source_name {};
        source_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        source_name.header.size = sizeof(source_name);
        source_name.header.adapterId = path.sourceInfo.adapterId;
        source_name.header.id = path.sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&source_name.header) != ERROR_SUCCESS) {
          return false;
        }
        out_match.device_name = utf_utils::to_utf8(source_name.viewGdiDeviceName);
        out_match.adapter_luid = path.sourceInfo.adapterId;
        out_match.source_id = path.sourceInfo.id;
        return !out_match.device_name.empty();
      }
      return false;
    }

    bool find_mtt_vdd_display(win_display_match_t &out_match) {
      UINT path_count = 0;
      UINT mode_count = 0;
      if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) != ERROR_SUCCESS) {
        return false;
      }
      std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
      std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
      if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count, modes.data(), nullptr) != ERROR_SUCCESS) {
        return false;
      }
      for (const auto &path : paths) {
        DISPLAYCONFIG_TARGET_DEVICE_NAME target_name {};
        target_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        target_name.header.size = sizeof(target_name);
        target_name.header.adapterId = path.targetInfo.adapterId;
        target_name.header.id = path.targetInfo.id;
        std::string friendly;
        if (DisplayConfigGetDeviceInfo(&target_name.header) == ERROR_SUCCESS) {
          friendly = utf_utils::to_utf8(target_name.monitorFriendlyDeviceName);
        }

        DISPLAYCONFIG_SOURCE_DEVICE_NAME source_name {};
        source_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        source_name.header.size = sizeof(source_name);
        source_name.header.adapterId = path.sourceInfo.adapterId;
        source_name.header.id = path.sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&source_name.header) != ERROR_SUCCESS) {
          continue;
        }

        DISPLAY_DEVICEW dd {};
        dd.cb = sizeof(dd);
        std::string dev_string;
        if (EnumDisplayDevicesW(source_name.viewGdiDeviceName, 0, &dd, 0)) {
          dev_string = utf_utils::to_utf8(dd.DeviceString);
        }
        if (is_mtt_vdd_display_name(friendly, dev_string)) {
          out_match.device_name = utf_utils::to_utf8(source_name.viewGdiDeviceName);
          out_match.adapter_luid = path.sourceInfo.adapterId;
          out_match.source_id = path.sourceInfo.id;
          return !out_match.device_name.empty();
        }
      }
      return false;
    }

    bool apply_windows_dpi_scale(const LUID &adapter_luid, UINT source_id, double scale) {
      displayconfig_dpi_scale_get_t get_req {};
      get_req.header.type = DISPLAYCONFIG_GET_DPI_SCALE;
      get_req.header.size = sizeof(get_req);
      get_req.header.adapterId = adapter_luid;
      get_req.header.id = source_id;
      if (DisplayConfigGetDeviceInfo(&get_req.header) != ERROR_SUCCESS) {
        BOOST_LOG(debug) << "Sunbeam virtual display: failed to query Windows DPI scale";
        return false;
      }

      const int target_pct = dpi_scale_percent_from_factor(scale);
      const int rel = compute_windows_dpi_relative_step(
        get_req.min_scale_rel,
        get_req.max_scale_rel,
        target_pct
      );

      displayconfig_dpi_scale_set_t set_req {};
      set_req.header.type = DISPLAYCONFIG_SET_DPI_SCALE;
      set_req.header.size = sizeof(set_req);
      set_req.header.adapterId = adapter_luid;
      set_req.header.id = source_id;
      set_req.scale_rel = rel;
      const LONG rc = DisplayConfigSetDeviceInfo(&set_req.header);
      if (rc != ERROR_SUCCESS) {
        BOOST_LOG(warning) << "Sunbeam virtual display: failed to set Windows DPI scale to " << target_pct
                           << "% (err=" << rc << ")";
        return false;
      }
      BOOST_LOG(info) << "Sunbeam virtual display: applied Windows DPI scale " << target_pct << "% (rel=" << rel << ")";
      return true;
    }

    bool apply_mtt_vdd_mode(const std::string &device_name, int width, int height, int refresh_rate) {
      const std::wstring dev_w = utf_utils::from_utf8(device_name);
      DEVMODEW best {};
      bool found_exact = false;
      bool found_dim = false;
      int best_hz_diff = 1000000;

      DEVMODEW dm {};
      dm.dmSize = sizeof(dm);
      for (DWORD i = 0; EnumDisplaySettingsExW(dev_w.c_str(), i, &dm, 0); ++i) {
        if (static_cast<int>(dm.dmPelsWidth) == width && static_cast<int>(dm.dmPelsHeight) == height) {
          const int hz_diff = std::abs(static_cast<int>(dm.dmDisplayFrequency) - refresh_rate);
          if (!found_dim || hz_diff < best_hz_diff) {
            best = dm;
            best_hz_diff = hz_diff;
            found_dim = true;
            if (hz_diff == 0) {
              found_exact = true;
              break;
            }
          }
        }
        dm = {};
        dm.dmSize = sizeof(dm);
      }

      if (!found_dim && !found_exact) {
        BOOST_LOG(warning) << "Sunbeam virtual display (MTT VDD): mode " << width << "x" << height << "@"
                           << refresh_rate << "Hz not found on [" << device_name
                           << "]; add it to C:\\VirtualDisplayDriver\\vdd_settings.xml for exact matching";
        return false;
      }

      best.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY;
      const LONG rc = ChangeDisplaySettingsExW(dev_w.c_str(), &best, nullptr, CDS_UPDATEREGISTRY, nullptr);
      if (rc != DISP_CHANGE_SUCCESSFUL) {
        BOOST_LOG(warning) << "Sunbeam virtual display (MTT VDD): ChangeDisplaySettingsExW failed (rc=" << rc << ")";
        return false;
      }
      BOOST_LOG(info) << "Sunbeam virtual display (MTT VDD): set [" << device_name << "] to "
                      << best.dmPelsWidth << "x" << best.dmPelsHeight << "@" << best.dmDisplayFrequency << "Hz";
      return true;
    }

    backend_t probe_windows_backend() {
      HANDLE h = open_sudovda_device();
      if (h != INVALID_HANDLE_VALUE) {
        const bool ok = sudovda_check_compatible(h);
        CloseHandle(h);
        if (ok) {
          return backend_t::sudovda;
        }
      }
      win_display_match_t match;
      if (find_mtt_vdd_display(match)) {
        return backend_t::mtt_vdd;
      }
      return backend_t::none;
    }

    class win32_backend_t final: public IVirtualDisplayBackend {
    public:
      ~win32_backend_t() override {
        remove_output();
      }

      backend_t detect_backend() override {
        std::lock_guard wg {win_mutex_};
        if (win_backend_ != backend_t::none) {
          return win_backend_;
        }
        win_backend_ = probe_windows_backend();
        return win_backend_;
      }

      bool requires_active_device_for_capture() const override {
        return true;
      }

      ensure_status_t ensure_output(const ensure_request_t &req, output_geometry_t &out_geometry) override {
        const backend_t backend = detect_backend();
        if (backend == backend_t::sudovda) {
          return ensure_sudovda(req, out_geometry);
        }
        if (backend == backend_t::mtt_vdd) {
          return ensure_mtt_vdd(req, out_geometry);
        }
        return ensure_status_t::failed;
      }

      void remove_output() override {
        stop_sudovda_ping_thread();
        std::lock_guard wg {win_mutex_};
        if (sudovda_handle_ != INVALID_HANDLE_VALUE) {
          if (sudovda_monitor_added_) {
            sudovda::remove_params_t params {SUNBEAM_VIRTUAL_MONITOR_GUID};
            DWORD bytes_returned = 0;
            DeviceIoControl(
              sudovda_handle_,
              sudovda::IOCTL_REMOVE_VIRTUAL_DISPLAY,
              &params,
              sizeof(params),
              nullptr,
              0,
              &bytes_returned,
              nullptr
            );
            sudovda_monitor_added_ = false;
          }
          CloseHandle(sudovda_handle_);
          sudovda_handle_ = INVALID_HANDLE_VALUE;
        }
        has_active_source_ = false;
        active_source_id_ = 0;
        active_adapter_luid_ = {};
        geometry_.reset();
      }

      bool apply_scale(const std::string & /*output_name*/, double scale) override {
        LUID luid {};
        UINT source_id = 0;
        bool has_src = false;
        {
          std::lock_guard wg {win_mutex_};
          luid = active_adapter_luid_;
          source_id = active_source_id_;
          has_src = has_active_source_;
        }
        if (!has_src) {
          return false;
        }
        const bool ok = apply_windows_dpi_scale(luid, source_id, scale);
        if (ok) {
          std::lock_guard wg {win_mutex_};
          if (geometry_.has_value()) {
            geometry_->scale = scale;
          }
        }
        return ok;
      }

      std::optional<output_geometry_t> query_output_geometry() const override {
        std::lock_guard wg {win_mutex_};
        return geometry_;
      }

    private:
      void stop_sudovda_ping_thread() {
        std::thread to_join;
        {
          std::lock_guard pg {ping_mutex_};
          ping_stop_ = true;
          ping_cv_.notify_all();
          to_join = std::move(ping_thread_);
        }
        if (to_join.joinable()) {
          to_join.join();
        }
      }

      void start_sudovda_ping_thread(UINT timeout_seconds) {
        stop_sudovda_ping_thread();
        const auto clamped_sec = (std::max)(UINT {3}, timeout_seconds);
        const auto interval = (std::max)(
          std::chrono::milliseconds(1000),
          std::chrono::milliseconds((static_cast<long long>(clamped_sec) * 1000) / 3)
        );
        std::lock_guard pg {ping_mutex_};
        ping_stop_ = false;
        ping_thread_ = std::thread([this, interval]() {
          while (true) {
            {
              std::unique_lock ul {ping_mutex_};
              if (ping_cv_.wait_for(ul, interval, [this]() {
                    return ping_stop_;
                  })) {
                return;
              }
            }
            std::lock_guard wg {win_mutex_};
            if (sudovda_handle_ != INVALID_HANDLE_VALUE && sudovda_monitor_added_) {
              sudovda_ping(sudovda_handle_);
            }
          }
        });
      }

      ensure_status_t ensure_sudovda(const ensure_request_t &req, output_geometry_t &out_geometry) {
        win_display_match_t match;
        UINT watchdog_timeout = 10;
        {
          std::lock_guard wg {win_mutex_};
          if (req.same_geometry && sudovda_monitor_added_ && sudovda_handle_ != INVALID_HANDLE_VALUE && has_active_source_) {
            BOOST_LOG(info) << "Sunbeam virtual display (SudoVDA): reusing active display for " << req.width << "x"
                            << req.height << "@" << req.refresh_rate << "Hz";
            if (geometry_.has_value()) {
              out_geometry = *geometry_;
            }
            return ensure_status_t::reused_unchanged;
          }
          if (sudovda_handle_ == INVALID_HANDLE_VALUE) {
            sudovda_handle_ = open_sudovda_device();
          }
          if (sudovda_handle_ == INVALID_HANDLE_VALUE) {
            BOOST_LOG(warning) << "Sunbeam virtual display (SudoVDA): failed to open driver handle";
            return ensure_status_t::failed;
          }
          if (!sudovda_check_compatible(sudovda_handle_)) {
            BOOST_LOG(warning) << "Sunbeam virtual display (SudoVDA): incompatible driver protocol version";
            CloseHandle(sudovda_handle_);
            sudovda_handle_ = INVALID_HANDLE_VALUE;
            return ensure_status_t::failed;
          }
          if (sudovda_monitor_added_) {
            sudovda::remove_params_t rem {SUNBEAM_VIRTUAL_MONITOR_GUID};
            DWORD br = 0;
            DeviceIoControl(
              sudovda_handle_,
              sudovda::IOCTL_REMOVE_VIRTUAL_DISPLAY,
              &rem,
              sizeof(rem),
              nullptr,
              0,
              &br,
              nullptr
            );
            sudovda_monitor_added_ = false;
          }

          sudovda::add_params_t add {};
          add.width = static_cast<UINT>(req.width);
          add.height = static_cast<UINT>(req.height);
          add.refresh_rate = static_cast<UINT>(req.refresh_rate);
          add.monitor_guid = SUNBEAM_VIRTUAL_MONITOR_GUID;
          std::strncpy(add.device_name, "Sunbeam", sizeof(add.device_name) - 1);
          std::strncpy(add.serial_number, "SUNBEAM01", sizeof(add.serial_number) - 1);

          sudovda::add_out_t add_out {};
          DWORD bytes_returned = 0;
          if (!DeviceIoControl(
                sudovda_handle_,
                sudovda::IOCTL_ADD_VIRTUAL_DISPLAY,
                &add,
                sizeof(add),
                &add_out,
                sizeof(add_out),
                &bytes_returned,
                nullptr
              )) {
            BOOST_LOG(warning) << "Sunbeam virtual display (SudoVDA): IOCTL_ADD_VIRTUAL_DISPLAY failed (err="
                               << GetLastError() << ")";
            return ensure_status_t::failed;
          }
          sudovda_monitor_added_ = true;
          watchdog_timeout = sudovda_get_watchdog_timeout_seconds(sudovda_handle_);
          sudovda_ping(sudovda_handle_);

          bool found = false;
          for (int i = 0; i < 50; ++i) {
            if (find_sudovda_display_path(add_out, match)) {
              found = true;
              break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
          }
          if (!found) {
            BOOST_LOG(warning) << "Sunbeam virtual display (SudoVDA): timed out waiting for Windows display path";
            return ensure_status_t::failed;
          }
          active_adapter_luid_ = match.adapter_luid;
          active_source_id_ = match.source_id;
          has_active_source_ = true;
        }

        start_sudovda_ping_thread(watchdog_timeout);
        apply_windows_dpi_scale(match.adapter_luid, match.source_id, req.scale);
        out_geometry = output_geometry_t {
          match.device_name,
          req.width,
          req.height,
          req.refresh_rate,
          req.scale,
        };
        {
          std::lock_guard wg {win_mutex_};
          geometry_ = out_geometry;
        }
        BOOST_LOG(info) << "Sunbeam virtual display (SudoVDA): active on [" << match.device_name << "] "
                        << req.width << "x" << req.height << "@" << req.refresh_rate << "Hz";
        return ensure_status_t::activated;
      }

      ensure_status_t ensure_mtt_vdd(const ensure_request_t &req, output_geometry_t &out_geometry) {
        win_display_match_t match;
        if (!find_mtt_vdd_display(match)) {
          BOOST_LOG(warning) << "Sunbeam virtual display (MTT VDD): virtual display not currently active";
          return ensure_status_t::failed;
        }
        apply_mtt_vdd_mode(match.device_name, req.width, req.height, req.refresh_rate);
        apply_windows_dpi_scale(match.adapter_luid, match.source_id, req.scale);
        out_geometry = output_geometry_t {
          match.device_name,
          req.width,
          req.height,
          req.refresh_rate,
          req.scale,
        };
        {
          std::lock_guard wg {win_mutex_};
          active_adapter_luid_ = match.adapter_luid;
          active_source_id_ = match.source_id;
          has_active_source_ = true;
          geometry_ = out_geometry;
        }
        BOOST_LOG(info) << "Sunbeam virtual display (MTT VDD): active on [" << match.device_name << "]";
        return ensure_status_t::activated;
      }

      mutable std::mutex win_mutex_;
      backend_t win_backend_ = backend_t::none;
      HANDLE sudovda_handle_ = INVALID_HANDLE_VALUE;
      bool sudovda_monitor_added_ = false;
      LUID active_adapter_luid_ {};
      UINT active_source_id_ = 0;
      bool has_active_source_ = false;
      std::optional<output_geometry_t> geometry_;

      std::condition_variable ping_cv_;
      std::mutex ping_mutex_;
      bool ping_stop_ = false;
      std::thread ping_thread_;
    };
  }  // namespace

  std::unique_ptr<IVirtualDisplayBackend> create_win32_backend() {
    return std::make_unique<win32_backend_t>();
  }
}  // namespace sunbeam::virtual_display::detail

#endif  // _WIN32
