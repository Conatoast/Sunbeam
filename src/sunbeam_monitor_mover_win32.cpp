/**
 * @file src/sunbeam_monitor_mover_win32.cpp
 * @brief Windows runtime for sunbeam_monitor_mover (global hotkeys, cached monitor topology,
 *        non-injecting System Menu companion pill, and popup picker).
 */

// local includes
#include "sunbeam_monitor_mover.h"

#ifdef _WIN32

  // local includes
  #include "logging.h"
  #include "platform/windows/utf_utils.h"
  #include "sunbeam_virtual_display.h"

  // standard includes
  #include <algorithm>
  #include <atomic>
  #include <chrono>
  #include <condition_variable>
  #include <cwchar>
  #include <mutex>
  #include <string>
  #include <string_view>
  #include <thread>
  #include <unordered_map>
  #include <utility>
  #include <vector>

  // system includes
  // clang-format off
  #include <windows.h>
  #include <dwmapi.h>
  // clang-format on

namespace sunbeam::monitor_mover {
  namespace {
    constexpr int HOTKEY_ID_PICKER = 0x5B01;
    constexpr int HOTKEY_ID_QUICK_SEND = 0x5B02;
    constexpr UINT WM_SUNBEAM_OPEN_PICKER = WM_APP + 0x41;
    constexpr UINT WM_SUNBEAM_HIDE_PILL = WM_APP + 0x42;
    constexpr UINT WM_SUNBEAM_STOP = WM_APP + 0x43;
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
      bool exited = false;
      std::atomic<bool> stop_flag {false};

      std::mutex monitor_cache_mutex;
      std::vector<monitor_info_t> cached_monitors;
      bool monitor_cache_valid = false;
    };

    runtime_state_t &rt() {
      static runtime_state_t instance;
      return instance;
    }

    int clamp_int(int v, int lo, int hi) {
      if (lo > hi) {
        return lo;
      }
      return (std::max)(lo, (std::min)(v, hi));
    }

    void invalidate_monitor_cache() {
      auto &st = rt();
      std::lock_guard lg {st.monitor_cache_mutex};
      st.monitor_cache_valid = false;
      st.cached_monitors.clear();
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

    std::vector<monitor_info_t> query_monitors_uncached() {
      std::vector<monitor_info_t> monitors;
      EnumDisplayMonitors(nullptr, nullptr, enum_monitors_cb, reinterpret_cast<LPARAM>(&monitors));
      const auto friendly = query_friendly_monitor_names();
      for (auto &mon : monitors) {
        if (auto it = friendly.find(mon.device_name); it != friendly.end()) {
          mon.friendly_name = it->second;
        }
      }
      sort_monitors(monitors);
      return monitors;
    }

    void tag_virtual_stream_monitor(std::vector<monitor_info_t> &monitors) {
      const std::string active_vd = sunbeam::virtual_display::active_device_name();
      for (auto &mon : monitors) {
        mon.is_virtual_stream = (!active_vd.empty() && mon.device_name == active_vd);
      }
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
        case WM_DISPLAYCHANGE:
          invalidate_monitor_cache();
          return 0;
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
        case WM_SUNBEAM_STOP:
        case WM_DESTROY:
          PostQuitMessage(0);
          return 0;
        default:
          return DefWindowProcW(hwnd, msg, wparam, lparam);
      }
    }

    void message_thread_main() {
      auto &st = rt();
      const DWORD self_tid = GetCurrentThreadId();

      // Force creation of this thread's Win32 message queue before publishing ready/thread_id
      // so PostThreadMessageW(WM_QUIT) from stop() is never lost.
      MSG init_msg {};
      PeekMessageW(&init_msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);

      {
        std::lock_guard lg {st.mutex};
        st.thread_id = self_tid;
        if (st.stop_flag.load(std::memory_order_acquire)) {
          st.ready = true;
          st.exited = true;
          st.thread_id = 0;
          st.ready_cv.notify_all();
          return;
        }
      }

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

      // Use a hidden top-level tool window (not HWND_MESSAGE) so Windows delivers
      // WM_DISPLAYCHANGE broadcasts to invalidate the cached monitor list.
      HWND owner = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        OWNER_CLASS_NAME,
        L"SunbeamMonitorMoverOwner",
        WS_OVERLAPPED,
        0,
        0,
        0,
        0,
        nullptr,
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

      bool already_stopping = false;
      {
        std::lock_guard lg {st.mutex};
        st.owner_hwnd = owner;
        st.pill_hwnd = pill;
        st.event_hook = hook;
        st.ready = true;
        already_stopping = st.stop_flag.load(std::memory_order_acquire);
      }
      st.ready_cv.notify_all();

      if (!already_stopping) {
        MSG msg {};
        while (!st.stop_flag.load(std::memory_order_acquire)) {
          const BOOL gm = GetMessageW(&msg, nullptr, 0, 0);
          if (gm <= 0) {
            break;
          }
          TranslateMessage(&msg);
          DispatchMessageW(&msg);
        }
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
      invalidate_monitor_cache();
      {
        std::lock_guard lg {st.mutex};
        st.event_hook = nullptr;
        st.pill_hwnd = nullptr;
        st.owner_hwnd = nullptr;
        st.active_menu_hwnd = nullptr;
        st.thread_id = 0;
        st.ready = false;
        st.exited = true;
      }
      st.ready_cv.notify_all();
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
    invalidate_monitor_cache();
    st.running = true;
    st.ready = false;
    st.exited = false;
    st.stop_flag.store(false, std::memory_order_release);
    st.msg_thread = std::thread(message_thread_main);
    st.ready_cv.wait_for(ul, std::chrono::seconds(2), [&st]() {
      return st.ready || st.exited;
    });
    BOOST_LOG(info) << "Sunbeam monitor mover: started (hotkeys Win+Alt+M picker, Win+Alt+S quick send)";
  }

  void stop() {
    auto &st = rt();
    // Signal stop atomically BEFORE waiting for startup so message_thread_main
    // never enters GetMessageW if stop() races with a slow startup.
    st.stop_flag.store(true, std::memory_order_release);

    std::thread to_join;
    DWORD tid = 0;
    HWND owner = nullptr;
    HWND active_menu = nullptr;
    {
      std::unique_lock ul {st.mutex};
      if (!st.running) {
        return;
      }
      st.running = false;
      if (!st.ready && !st.exited) {
        st.ready_cv.wait_for(ul, std::chrono::seconds(2), [&st]() {
          return st.ready || st.exited;
        });
      }
      tid = st.thread_id;
      owner = st.owner_hwnd;
      active_menu = st.active_menu_hwnd;
      to_join = std::move(st.msg_thread);
    }

    if (active_menu && IsWindow(active_menu)) {
      PostMessageW(active_menu, WM_CANCELMODE, 0, 0);
    }
    if (owner && IsWindow(owner)) {
      PostMessageW(owner, WM_CANCELMODE, 0, 0);
      PostMessageW(owner, WM_SUNBEAM_STOP, 0, 0);
    }
    if (tid != 0) {
      PostThreadMessageW(tid, WM_QUIT, 0, 0);
    }
    if (to_join.joinable()) {
      if (to_join.get_id() == std::this_thread::get_id()) {
        to_join.detach();
      } else {
        to_join.join();
      }
    }
    invalidate_monitor_cache();
  }

  std::vector<monitor_info_t> enumerate_monitors() {
    auto &st = rt();
    bool use_cache = false;
    {
      std::lock_guard lg {st.mutex};
      use_cache = st.running && st.owner_hwnd != nullptr;
    }

    std::vector<monitor_info_t> monitors;
    if (use_cache) {
      std::lock_guard cache_lg {st.monitor_cache_mutex};
      if (!st.monitor_cache_valid) {
        st.cached_monitors = query_monitors_uncached();
        st.monitor_cache_valid = true;
      }
      monitors = st.cached_monitors;
    } else {
      monitors = query_monitors_uncached();
    }

    tag_virtual_stream_monitor(monitors);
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
}  // namespace sunbeam::monitor_mover

#endif
