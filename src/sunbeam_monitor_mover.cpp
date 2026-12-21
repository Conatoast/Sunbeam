/**
 * @file src/sunbeam_monitor_mover.cpp
 * @brief Cross-platform monitor-mover logic and Windows runtime (tray menu, global hotkeys, non-injecting System Menu companion).
 */

// local includes
#include "sunbeam_monitor_mover.h"

#include "logging.h"
#include "sunbeam_virtual_display.h"

// standard includes
#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cwchar>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef _WIN32
  // clang-format off
  #include <windows.h>
  #include <dwmapi.h>
  // clang-format on
  #include "platform/windows/utf_utils.h"
#endif

namespace sunbeam::monitor_mover {
  namespace {
    struct mover_config_state_t {
      std::mutex mutex;
      config_t config {};
    };

    mover_config_state_t &config_state() {
      static mover_config_state_t instance;
      return instance;
    }

    int clamp_int(int v, int lo, int hi) {
      if (lo > hi) {
        return lo;
      }
      return (std::max)(lo, (std::min)(v, hi));
    }
  }  // namespace

  void sort_monitors(std::vector<monitor_info_t> &monitors) {
    std::sort(monitors.begin(), monitors.end(), [](const monitor_info_t &a, const monitor_info_t &b) {
      return std::tie(a.bounds.left, a.bounds.top, a.device_name) <
             std::tie(b.bounds.left, b.bounds.top, b.device_name);
    });
  }

  std::string format_monitor_label(std::size_t one_based_index, const monitor_info_t &mon) {
    std::string label = "Monitor " + std::to_string(one_based_index);
    if (mon.is_virtual_stream) {
      label += " (Sunbeam Stream)";
    } else if (mon.is_primary) {
      label += " (Primary)";
    } else if (!mon.friendly_name.empty()) {
      label += " (" + mon.friendly_name + ")";
    } else if (!mon.device_name.empty()) {
      label += " (" + mon.device_name + ")";
    }
    return label;
  }

  std::string format_window_menu_label(std::string_view title, std::size_t max_chars) {
    std::string cleaned;
    cleaned.reserve(title.size());
    bool prev_space = false;
    for (const char ch : title) {
      const auto uch = static_cast<unsigned char>(ch);
      if (uch < 0x20 || uch == ' ') {
        if (!cleaned.empty() && !prev_space) {
          cleaned.push_back(' ');
          prev_space = true;
        }
      } else {
        cleaned.push_back(ch);
        prev_space = false;
      }
    }
    while (!cleaned.empty() && cleaned.back() == ' ') {
      cleaned.pop_back();
    }
    if (max_chars < 4 || cleaned.size() <= max_chars) {
      return cleaned;
    }
    // Avoid splitting a multi-byte UTF-8 sequence when truncating.
    std::size_t cut = max_chars - 3;
    while (cut > 0 && (static_cast<unsigned char>(cleaned[cut]) & 0xC0) == 0x80) {
      --cut;
    }
    cleaned.resize(cut);
    cleaned += "...";
    return cleaned;
  }

  rect_t compute_target_rect(const rect_t &window_rect, const rect_t &src_work, const rect_t &dst_work) {
    if (!dst_work.valid()) {
      return window_rect;
    }
    const int min_w = (std::min)(160, dst_work.width());
    const int min_h = (std::min)(120, dst_work.height());

    const int raw_w = window_rect.valid() ? window_rect.width() : dst_work.width();
    const int raw_h = window_rect.valid() ? window_rect.height() : dst_work.height();
    const int target_w = clamp_int(raw_w, min_w, dst_work.width());
    const int target_h = clamp_int(raw_h, min_h, dst_work.height());

    double rel_x = 0.0;
    double rel_y = 0.0;
    if (src_work.valid()) {
      rel_x = static_cast<double>(window_rect.left - src_work.left) / static_cast<double>(src_work.width());
      rel_y = static_cast<double>(window_rect.top - src_work.top) / static_cast<double>(src_work.height());
    }
    rel_x = std::clamp(rel_x, 0.0, 1.0);
    rel_y = std::clamp(rel_y, 0.0, 1.0);

    const int desired_x = dst_work.left + static_cast<int>(std::llround(rel_x * static_cast<double>(dst_work.width())));
    const int desired_y = dst_work.top + static_cast<int>(std::llround(rel_y * static_cast<double>(dst_work.height())));

    const int max_x = dst_work.right - target_w;
    const int max_y = dst_work.bottom - target_h;
    const int final_x = clamp_int(desired_x, dst_work.left, max_x);
    const int final_y = clamp_int(desired_y, dst_work.top, max_y);

    return rect_t {
      .left = final_x,
      .top = final_y,
      .right = final_x + target_w,
      .bottom = final_y + target_h,
    };
  }

  std::string choose_quick_toggle_monitor(
    const std::vector<monitor_info_t> &monitors,
    std::string_view current_device_name
  ) {
    if (monitors.size() < 2) {
      return {};
    }
    // Prefer the Sunbeam Stream virtual display if present and window isn't already on it.
    for (const auto &mon : monitors) {
      if (mon.is_virtual_stream && mon.device_name != current_device_name) {
        return mon.device_name;
      }
    }
    // Otherwise cycle to the next monitor wrapping around.
    for (std::size_t i = 0; i < monitors.size(); ++i) {
      if (monitors[i].device_name == current_device_name) {
        return monitors[(i + 1) % monitors.size()].device_name;
      }
    }
    return monitors[0].device_name;
  }

  bool is_eligible_window_class(std::string_view class_name) {
    if (class_name.empty()) {
      return false;
    }
    static constexpr std::string_view k_excluded[] = {
      "Progman",
      "WorkerW",
      "Shell_TrayWnd",
      "Shell_SecondaryTrayWnd",
      "Windows.UI.Core.CoreWindow",
      "ApplicationFrameInputSinkWindow",
      "#32768",
      "SunbeamMonitorMoverCompanion",
      "SunbeamMonitorMoverOwner",
    };
    for (const auto ex : k_excluded) {
      if (class_name == ex) {
        return false;
      }
    }
    return true;
  }

  void set_config(const config_t &cfg) {
    std::lock_guard lg {config_state().mutex};
    config_state().config = cfg;
  }

  config_t get_config() {
    std::lock_guard lg {config_state().mutex};
    return config_state().config;
  }

#ifdef _WIN32
  namespace {
    constexpr int HOTKEY_ID_PICKER = 0x5B01;
    constexpr int HOTKEY_ID_QUICK_SEND = 0x5B02;
    constexpr UINT WM_SUNBEAM_OPEN_PICKER = WM_APP + 0x41;
    constexpr UINT WM_SUNBEAM_HIDE_PILL = WM_APP + 0x42;
    constexpr UINT_PTR MENU_CMD_MONITOR_BASE = 1000;
    constexpr UINT_PTR MENU_CMD_STREAM = 999;
    constexpr UINT_PTR MENU_CMD_OTHER_BASE = 2000;
    constexpr wchar_t OWNER_CLASS_NAME[] = L"SunbeamMonitorMoverOwner";
    constexpr wchar_t PILL_CLASS_NAME[] = L"SunbeamMonitorMoverCompanion";

    struct runtime_state_t {
      std::mutex mutex;
      bool running = false;
      std::thread msg_thread;
      DWORD thread_id = 0;
      HWND owner_hwnd = nullptr;
      HWND pill_hwnd = nullptr;
      HWND last_target_hwnd = nullptr;
      HWND active_menu_hwnd = nullptr;
      HWINEVENTHOOK event_hook = nullptr;
      std::condition_variable ready_cv;
      bool ready = false;
      std::atomic<bool> stop_flag {false};
    };

    runtime_state_t &rt() {
      static runtime_state_t instance;
      return instance;
    }

    std::unordered_map<std::string, std::string> query_friendly_monitor_names() {
      std::unordered_map<std::string, std::string> out;
      UINT path_count = 0;
      UINT mode_count = 0;
      if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) != ERROR_SUCCESS) {
        return out;
      }
      std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
      std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
      if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count, modes.data(), nullptr) != ERROR_SUCCESS) {
        return out;
      }
      for (const auto &path : paths) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME src {};
        src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        src.header.size = sizeof(src);
        src.header.adapterId = path.sourceInfo.adapterId;
        src.header.id = path.sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&src.header) != ERROR_SUCCESS) {
          continue;
        }
        DISPLAYCONFIG_TARGET_DEVICE_NAME tgt {};
        tgt.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        tgt.header.size = sizeof(tgt);
        tgt.header.adapterId = path.targetInfo.adapterId;
        tgt.header.id = path.targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&tgt.header) == ERROR_SUCCESS && tgt.monitorFriendlyDeviceName[0] != L'\0') {
          out[utf_utils::to_utf8(src.viewGdiDeviceName)] = utf_utils::to_utf8(tgt.monitorFriendlyDeviceName);
        }
      }
      return out;
    }

    rect_t to_rect_t(const RECT &r) {
      return rect_t {
        .left = static_cast<int>(r.left),
        .top = static_cast<int>(r.top),
        .right = static_cast<int>(r.right),
        .bottom = static_cast<int>(r.bottom),
      };
    }

    BOOL CALLBACK enum_monitors_cb(HMONITOR hmon, HDC /*hdc*/, LPRECT /*rect*/, LPARAM data) {
      auto *monitors = reinterpret_cast<std::vector<monitor_info_t> *>(data);
      MONITORINFOEXW mi {};
      mi.cbSize = sizeof(mi);
      if (!GetMonitorInfoW(hmon, &mi)) {
        return TRUE;
      }
      monitor_info_t info;
      info.device_name = utf_utils::to_utf8(mi.szDevice);
      info.bounds = to_rect_t(mi.rcMonitor);
      info.work_area = to_rect_t(mi.rcWork);
      info.is_primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
      monitors->push_back(std::move(info));
      return TRUE;
    }

    bool is_window_cloaked(HWND hwnd) {
      DWORD cloaked = 0;
      const HRESULT hr = DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
      return SUCCEEDED(hr) && cloaked != 0;
    }

    bool is_eligible_hwnd(HWND hwnd) {
      if (!hwnd || !IsWindow(hwnd) || !IsWindowVisible(hwnd)) {
        return false;
      }
      if (GetWindow(hwnd, GW_OWNER) != nullptr) {
        return false;
      }
      const LONG_PTR ex_style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
      if ((ex_style & WS_EX_TOOLWINDOW) != 0 && (ex_style & WS_EX_APPWINDOW) == 0) {
        return false;
      }
      if (is_window_cloaked(hwnd)) {
        return false;
      }
      wchar_t class_buf[128] {};
      if (GetClassNameW(hwnd, class_buf, static_cast<int>(sizeof(class_buf) / sizeof(class_buf[0]))) <= 0) {
        return false;
      }
      if (!is_eligible_window_class(utf_utils::to_utf8(class_buf))) {
        return false;
      }
      if (GetWindowTextLengthW(hwnd) <= 0) {
        return false;
      }
      return true;
    }

    std::string monitor_device_for_hwnd(HWND hwnd) {
      HMONITOR hmon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
      if (!hmon) {
        return {};
      }
      MONITORINFOEXW mi {};
      mi.cbSize = sizeof(mi);
      if (!GetMonitorInfoW(hmon, &mi)) {
        return {};
      }
      return utf_utils::to_utf8(mi.szDevice);
    }

    struct enum_windows_ctx_t {
      std::vector<window_entry_t> *out = nullptr;
      std::size_t max_count = 15;
      DWORD self_pid = 0;
    };

    BOOL CALLBACK enum_windows_cb(HWND hwnd, LPARAM lparam) {
      auto *ctx = reinterpret_cast<enum_windows_ctx_t *>(lparam);
      if (ctx->out->size() >= ctx->max_count) {
        return FALSE;
      }
      if (!is_eligible_hwnd(hwnd)) {
        return TRUE;
      }
      DWORD pid = 0;
      GetWindowThreadProcessId(hwnd, &pid);
      if (pid == ctx->self_pid) {
        return TRUE;
      }
      const int len = GetWindowTextLengthW(hwnd);
      if (len <= 0) {
        return TRUE;
      }
      std::wstring title_w(static_cast<std::size_t>(len) + 1, L'\0');
      const int got = GetWindowTextW(hwnd, title_w.data(), len + 1);
      if (got <= 0) {
        return TRUE;
      }
      title_w.resize(static_cast<std::size_t>(got));

      window_entry_t entry;
      entry.handle = reinterpret_cast<std::uintptr_t>(hwnd);
      entry.title = utf_utils::to_utf8(title_w);
      entry.monitor_device_name = monitor_device_for_hwnd(hwnd);
      entry.maximized = IsZoomed(hwnd) != FALSE;
      entry.minimized = IsIconic(hwnd) != FALSE;
      ctx->out->push_back(std::move(entry));
      return TRUE;
    }

    HWND resolve_target_hwnd(std::uintptr_t requested) {
      if (requested != 0) {
        HWND hwnd = reinterpret_cast<HWND>(requested);
        if (IsWindow(hwnd)) {
          return hwnd;
        }
      }
      HWND fg = GetForegroundWindow();
      if (fg && is_eligible_hwnd(fg)) {
        return fg;
      }
      std::lock_guard lg {rt().mutex};
      if (rt().last_target_hwnd && is_eligible_hwnd(rt().last_target_hwnd)) {
        return rt().last_target_hwnd;
      }
      return nullptr;
    }

    void show_popup_menu_for_hwnd(HWND owner_hwnd, HWND target_hwnd, POINT anchor) {
      const auto monitors = enumerate_monitors();
      if (monitors.size() < 2) {
        return;
      }
      if (!target_hwnd || !IsWindow(target_hwnd)) {
        target_hwnd = resolve_target_hwnd(0);
      }
      if (!target_hwnd || !IsWindow(target_hwnd)) {
        return;
      }

      const std::string cur_dev = monitor_device_for_hwnd(target_hwnd);
      HMENU menu = CreatePopupMenu();
      if (!menu) {
        return;
      }

      std::string stream_dev;
      for (const auto &mon : monitors) {
        if (mon.is_virtual_stream && mon.device_name != cur_dev) {
          stream_dev = mon.device_name;
          break;
        }
      }
      if (!stream_dev.empty()) {
        AppendMenuW(menu, MF_STRING, MENU_CMD_STREAM, L"Move to Sunbeam Stream Display");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
      }

      for (std::size_t i = 0; i < monitors.size(); ++i) {
        const auto &mon = monitors[i];
        const std::wstring label = utf_utils::from_utf8(format_monitor_label(i + 1, mon));
        UINT flags = MF_STRING;
        if (mon.device_name == cur_dev) {
          flags |= MF_CHECKED;
        }
        AppendMenuW(menu, flags, MENU_CMD_MONITOR_BASE + i, label.c_str());
      }

      const auto other_windows = enumerate_windows(12);
      if (!other_windows.empty()) {
        HMENU other_sub = CreatePopupMenu();
        if (other_sub) {
          for (std::size_t w = 0; w < other_windows.size(); ++w) {
            const std::wstring wlabel = utf_utils::from_utf8(format_window_menu_label(other_windows[w].title, 40));
            AppendMenuW(other_sub, MF_STRING, MENU_CMD_OTHER_BASE + w, wlabel.c_str());
          }
          AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
          AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(other_sub), L"Pick Another Window...");
        }
      }

      SetForegroundWindow(owner_hwnd);
      const UINT cmd = TrackPopupMenuEx(
        menu,
        TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY,
        anchor.x,
        anchor.y,
        owner_hwnd,
        nullptr
      );
      PostMessageW(owner_hwnd, WM_NULL, 0, 0);
      DestroyMenu(menu);

      if (cmd == MENU_CMD_STREAM && !stream_dev.empty()) {
        move_window_to_monitor(reinterpret_cast<std::uintptr_t>(target_hwnd), stream_dev);
      } else if (cmd >= MENU_CMD_MONITOR_BASE && cmd < MENU_CMD_MONITOR_BASE + monitors.size()) {
        move_window_to_monitor(
          reinterpret_cast<std::uintptr_t>(target_hwnd),
          monitors[cmd - MENU_CMD_MONITOR_BASE].device_name
        );
      } else if (cmd >= MENU_CMD_OTHER_BASE && cmd < MENU_CMD_OTHER_BASE + other_windows.size()) {
        show_popup_menu_for_hwnd(
          owner_hwnd,
          reinterpret_cast<HWND>(other_windows[cmd - MENU_CMD_OTHER_BASE].handle),
          anchor
        );
      }
    }

    void hide_pill_window() {
      HWND pill = nullptr;
      {
        std::lock_guard lg {rt().mutex};
        pill = rt().pill_hwnd;
        rt().active_menu_hwnd = nullptr;
      }
      if (pill && IsWindow(pill)) {
        ShowWindow(pill, SW_HIDE);
      }
    }

    void CALLBACK win_event_proc(
      HWINEVENTHOOK /*hook*/,
      DWORD event,
      HWND hwnd,
      LONG id_object,
      LONG /*id_child*/,
      DWORD /*event_thread*/,
      DWORD /*event_time*/
    ) {
      if (id_object != OBJID_WINDOW && id_object != OBJID_SYSMENU) {
        return;
      }
      if (event == EVENT_SYSTEM_MENUPOPUPEND) {
        hide_pill_window();
        return;
      }
      if (event != EVENT_SYSTEM_MENUPOPUPSTART) {
        return;
      }
      const config_t cfg = get_config();
      if (!cfg.enabled || !cfg.system_menu_companion) {
        return;
      }
      if (enumerate_monitors().size() < 2) {
        return;
      }

      HWND pill = nullptr;
      HWND owner = nullptr;
      {
        std::lock_guard lg {rt().mutex};
        pill = rt().pill_hwnd;
        owner = rt().owner_hwnd;
      }
      if (!pill || !owner || !hwnd || hwnd == pill || hwnd == owner) {
        return;
      }

      // Only attach next to Win32 popup menus (#32768) opened via titlebar / Alt+Space / Shift+Right-Click.
      wchar_t class_buf[64] {};
      if (GetClassNameW(hwnd, class_buf, 64) <= 0 || std::wcscmp(class_buf, L"#32768") != 0) {
        return;
      }
      HWND fg = GetForegroundWindow();
      if (!fg || !is_eligible_hwnd(fg)) {
        return;
      }
      RECT menu_rect {};
      if (!GetWindowRect(hwnd, &menu_rect) || (menu_rect.right - menu_rect.left) < 80) {
        return;
      }

      {
        std::lock_guard lg {rt().mutex};
        rt().last_target_hwnd = fg;
        rt().active_menu_hwnd = hwnd;
      }

      constexpr int pill_w = 148;
      constexpr int pill_h = 28;
      int x = menu_rect.right + 4;
      int y = menu_rect.top;
      HMONITOR hmon = MonitorFromPoint(POINT {menu_rect.left, menu_rect.top}, MONITOR_DEFAULTTONEAREST);
      MONITORINFO mi {};
      mi.cbSize = sizeof(mi);
      if (hmon && GetMonitorInfoW(hmon, &mi)) {
        if (x + pill_w > mi.rcWork.right) {
          x = menu_rect.left - pill_w - 4;
        }
        x = clamp_int(x, mi.rcWork.left, mi.rcWork.right - pill_w);
        y = clamp_int(y, mi.rcWork.top, mi.rcWork.bottom - pill_h);
      }

      SetWindowPos(pill, HWND_TOPMOST, x, y, pill_w, pill_h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }

    LRESULT CALLBACK pill_wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
      switch (msg) {
        case WM_PAINT: {
          PAINTSTRUCT ps {};
          HDC hdc = BeginPaint(hwnd, &ps);
          RECT rc {};
          GetClientRect(hwnd, &rc);
          HBRUSH bg = CreateSolidBrush(RGB(32, 34, 42));
          FillRect(hdc, &rc, bg);
          DeleteObject(bg);
          HPEN border = CreatePen(PS_SOLID, 1, RGB(120, 130, 160));
          auto old_pen = SelectObject(hdc, border);
          auto old_brush = SelectObject(hdc, GetStockObject(NULL_BRUSH));
          Rectangle(hdc, rc.left, rc.top, rc.right, rc.bottom);
          SelectObject(hdc, old_brush);
          SelectObject(hdc, old_pen);
          DeleteObject(border);
          SetBkMode(hdc, TRANSPARENT);
          SetTextColor(hdc, RGB(240, 242, 248));
          HFONT font = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
          auto old_font = SelectObject(hdc, font);
          DrawTextW(hdc, L"Move to Monitor \x25B8", -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
          SelectObject(hdc, old_font);
          EndPaint(hwnd, &ps);
          return 0;
        }
        case WM_LBUTTONUP: {
          HWND owner = nullptr;
          HWND target = nullptr;
          HWND menu_hwnd = nullptr;
          {
            std::lock_guard lg {rt().mutex};
            owner = rt().owner_hwnd;
            target = rt().last_target_hwnd;
            menu_hwnd = rt().active_menu_hwnd;
          }
          if (menu_hwnd && IsWindow(menu_hwnd)) {
            PostMessageW(menu_hwnd, WM_CANCELMODE, 0, 0);
          }
          ShowWindow(hwnd, SW_HIDE);
          if (owner) {
            PostMessageW(owner, WM_SUNBEAM_OPEN_PICKER, reinterpret_cast<WPARAM>(target), 0);
          }
          return 0;
        }
        case WM_MOUSEACTIVATE:
          return MA_NOACTIVATE;
        default:
          return DefWindowProcW(hwnd, msg, wparam, lparam);
      }
    }

    LRESULT CALLBACK owner_wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
      switch (msg) {
        case WM_HOTKEY:
          if (!get_config().enabled) {
            return 0;
          }
          if (wparam == HOTKEY_ID_QUICK_SEND) {
            move_active_window_to_stream_or_next();
          } else if (wparam == HOTKEY_ID_PICKER) {
            POINT pt {};
            GetCursorPos(&pt);
            show_popup_menu_for_hwnd(hwnd, resolve_target_hwnd(0), pt);
          }
          return 0;
        case WM_SUNBEAM_OPEN_PICKER: {
          POINT pt {};
          GetCursorPos(&pt);
          show_popup_menu_for_hwnd(hwnd, reinterpret_cast<HWND>(wparam), pt);
          return 0;
        }
        case WM_SUNBEAM_HIDE_PILL:
          hide_pill_window();
          return 0;
        case WM_DESTROY:
          PostQuitMessage(0);
          return 0;
        default:
          return DefWindowProcW(hwnd, msg, wparam, lparam);
      }
    }

    void message_thread_main() {
      HINSTANCE hinst = GetModuleHandleW(nullptr);

      WNDCLASSEXW owner_cls {};
      owner_cls.cbSize = sizeof(owner_cls);
      owner_cls.lpfnWndProc = owner_wnd_proc;
      owner_cls.hInstance = hinst;
      owner_cls.lpszClassName = OWNER_CLASS_NAME;
      RegisterClassExW(&owner_cls);

      WNDCLASSEXW pill_cls {};
      pill_cls.cbSize = sizeof(pill_cls);
      pill_cls.lpfnWndProc = pill_wnd_proc;
      pill_cls.hInstance = hinst;
      pill_cls.hCursor = LoadCursor(nullptr, IDC_HAND);
      pill_cls.lpszClassName = PILL_CLASS_NAME;
      RegisterClassExW(&pill_cls);

      HWND owner = CreateWindowExW(
        0,
        OWNER_CLASS_NAME,
        L"SunbeamMonitorMoverOwner",
        WS_OVERLAPPED,
        0,
        0,
        0,
        0,
        HWND_MESSAGE,
        nullptr,
        hinst,
        nullptr
      );
      HWND pill = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        PILL_CLASS_NAME,
        L"Move to Monitor",
        WS_POPUP,
        0,
        0,
        148,
        28,
        owner,
        nullptr,
        hinst,
        nullptr
      );

      if (owner) {
        if (!RegisterHotKey(owner, HOTKEY_ID_PICKER, MOD_WIN | MOD_ALT | MOD_NOREPEAT, 'M')) {
          BOOST_LOG(warning) << "Sunbeam monitor mover: Win+Alt+M hotkey already in use";
        }
        if (!RegisterHotKey(owner, HOTKEY_ID_QUICK_SEND, MOD_WIN | MOD_ALT | MOD_NOREPEAT, 'S')) {
          BOOST_LOG(warning) << "Sunbeam monitor mover: Win+Alt+S hotkey already in use";
        }
      }

      HWINEVENTHOOK hook = SetWinEventHook(
        EVENT_SYSTEM_MENUPOPUPSTART,
        EVENT_SYSTEM_MENUPOPUPEND,
        nullptr,
        win_event_proc,
        0,
        0,
        WINEVENT_OUTOFCONTEXT
      );

      {
        std::lock_guard lg {rt().mutex};
        rt().thread_id = GetCurrentThreadId();
        rt().owner_hwnd = owner;
        rt().pill_hwnd = pill;
        rt().event_hook = hook;
        rt().ready = true;
      }
      rt().ready_cv.notify_all();

      MSG msg {};
      while (!rt().stop_flag.load(std::memory_order_acquire) && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
      }

      if (hook) {
        UnhookWinEvent(hook);
      }
      if (owner) {
        UnregisterHotKey(owner, HOTKEY_ID_PICKER);
        UnregisterHotKey(owner, HOTKEY_ID_QUICK_SEND);
      }
      if (pill && IsWindow(pill)) {
        DestroyWindow(pill);
      }
      if (owner && IsWindow(owner)) {
        DestroyWindow(owner);
      }
      {
        std::lock_guard lg {rt().mutex};
        rt().event_hook = nullptr;
        rt().pill_hwnd = nullptr;
        rt().owner_hwnd = nullptr;
        rt().thread_id = 0;
        rt().ready = false;
      }
    }
  }  // namespace

  bool is_supported() {
    return true;
  }

  void start() {
    auto &st = rt();
    std::unique_lock ul {st.mutex};
    if (st.running) {
      return;
    }
    st.running = true;
    st.ready = false;
    st.stop_flag.store(false, std::memory_order_release);
    st.msg_thread = std::thread(message_thread_main);
    st.ready_cv.wait_for(ul, std::chrono::seconds(2), [&st]() {
      return st.ready;
    });
    BOOST_LOG(info) << "Sunbeam monitor mover: started (hotkeys Win+Alt+M picker, Win+Alt+S quick send)";
  }

  void stop() {
    std::thread to_join;
    DWORD tid = 0;
    {
      auto &st = rt();
      std::lock_guard lg {st.mutex};
      if (!st.running) {
        return;
      }
      st.running = false;
      st.stop_flag.store(true, std::memory_order_release);
      tid = st.thread_id;
      to_join = std::move(st.msg_thread);
    }
    if (tid != 0) {
      PostThreadMessageW(tid, WM_QUIT, 0, 0);
    }
    if (to_join.joinable()) {
      to_join.join();
    }
  }

  std::vector<monitor_info_t> enumerate_monitors() {
    std::vector<monitor_info_t> monitors;
    EnumDisplayMonitors(nullptr, nullptr, enum_monitors_cb, reinterpret_cast<LPARAM>(&monitors));
    const auto friendly = query_friendly_monitor_names();
    const std::string active_vd = sunbeam::virtual_display::active_device_name();
    for (auto &mon : monitors) {
      if (auto it = friendly.find(mon.device_name); it != friendly.end()) {
        mon.friendly_name = it->second;
      }
      if (!active_vd.empty() && mon.device_name == active_vd) {
        mon.is_virtual_stream = true;
      }
    }
    sort_monitors(monitors);
    return monitors;
  }

  std::vector<window_entry_t> enumerate_windows(std::size_t max_count) {
    std::vector<window_entry_t> windows;
    enum_windows_ctx_t ctx {
      .out = &windows,
      .max_count = max_count,
      .self_pid = GetCurrentProcessId(),
    };
    EnumWindows(enum_windows_cb, reinterpret_cast<LPARAM>(&ctx));
    return windows;
  }

  bool move_window_to_monitor(std::uintptr_t handle, std::string_view target_device_name) {
    HWND hwnd = reinterpret_cast<HWND>(handle);
    if (!hwnd || !IsWindow(hwnd) || target_device_name.empty()) {
      return false;
    }

    const auto monitors = enumerate_monitors();
    const monitor_info_t *dst = nullptr;
    for (const auto &mon : monitors) {
      if (mon.device_name == target_device_name) {
        dst = &mon;
        break;
      }
    }
    if (!dst) {
      return false;
    }

    const std::string cur_dev = monitor_device_for_hwnd(hwnd);
    rect_t src_work = dst->work_area;
    for (const auto &mon : monitors) {
      if (mon.device_name == cur_dev) {
        src_work = mon.work_area;
        break;
      }
    }

    const bool was_minimized = IsIconic(hwnd) != FALSE;
    const bool was_maximized = IsZoomed(hwnd) != FALSE;

    if (was_minimized) {
      WINDOWPLACEMENT wp {};
      wp.length = sizeof(wp);
      if (!GetWindowPlacement(hwnd, &wp)) {
        return false;
      }
      const rect_t next = compute_target_rect(to_rect_t(wp.rcNormalPosition), src_work, dst->work_area);
      wp.rcNormalPosition = RECT {next.left, next.top, next.right, next.bottom};
      return SetWindowPlacement(hwnd, &wp) != FALSE;
    }

    RECT cur_rc {};
    if (!GetWindowRect(hwnd, &cur_rc)) {
      return false;
    }
    const bool was_foreground = (GetForegroundWindow() == hwnd);

    if (was_maximized) {
      ShowWindow(hwnd, SW_RESTORE);
    }
    const rect_t next = compute_target_rect(to_rect_t(cur_rc), src_work, dst->work_area);
    const BOOL ok = SetWindowPos(
      hwnd,
      nullptr,
      next.left,
      next.top,
      next.width(),
      next.height(),
      SWP_NOZORDER | (was_foreground ? 0 : SWP_NOACTIVATE)
    );
    if (was_maximized) {
      ShowWindow(hwnd, SW_SHOWMAXIMIZED);
    }
    if (was_foreground) {
      SetForegroundWindow(hwnd);
    }
    return ok != FALSE;
  }

  bool move_active_window_to_stream_or_next() {
    HWND target = resolve_target_hwnd(0);
    if (!target) {
      return false;
    }
    const auto monitors = enumerate_monitors();
    const std::string cur_dev = monitor_device_for_hwnd(target);
    const std::string dst_dev = choose_quick_toggle_monitor(monitors, cur_dev);
    if (dst_dev.empty()) {
      return false;
    }
    return move_window_to_monitor(reinterpret_cast<std::uintptr_t>(target), dst_dev);
  }

  void show_quick_picker_popup(std::uintptr_t target_hwnd) {
    HWND owner = nullptr;
    {
      std::lock_guard lg {rt().mutex};
      owner = rt().owner_hwnd;
    }
    if (!owner || !IsWindow(owner)) {
      return;
    }
    PostMessageW(owner, WM_SUNBEAM_OPEN_PICKER, static_cast<WPARAM>(target_hwnd), 0);
  }
#else
  bool is_supported() {
    return false;
  }

  void start() {}

  void stop() {}

  std::vector<monitor_info_t> enumerate_monitors() {
    return {};
  }

  std::vector<window_entry_t> enumerate_windows(std::size_t /*max_count*/) {
    return {};
  }

  bool move_window_to_monitor(std::uintptr_t /*handle*/, std::string_view /*target_device_name*/) {
    return false;
  }

  bool move_active_window_to_stream_or_next() {
    return false;
  }

  void show_quick_picker_popup(std::uintptr_t /*target_hwnd*/) {}
#endif
}  // namespace sunbeam::monitor_mover
