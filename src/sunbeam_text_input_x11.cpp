/**
 * @file src/sunbeam_text_input_x11.cpp
 * @brief Linux X11 persistent-Display pointer probe backend for sunbeam_text_input.
 */

// local includes
#include "sunbeam_text_input_internal.h"

#ifdef __linux__
  #ifdef SUNSHINE_BUILD_X11
    // standard includes
    #include <mutex>

    // system includes
    #include <poll.h>
    #include <X11/Xlib.h>
  #endif

namespace sunbeam::text_input::detail {
  #ifdef SUNSHINE_BUILD_X11
  namespace {
    struct x11_display_state_t {
      std::mutex mutex;
      Display *display = nullptr;

      bool is_connection_broken_locked() const {
        if (!display) {
          return true;
        }
        const int fd = ConnectionNumber(display);
        if (fd < 0) {
          return true;
        }
        pollfd pfd {};
        pfd.fd = fd;
        pfd.events = POLLERR | POLLHUP | POLLNVAL;
        const int rc = poll(&pfd, 1, 0);
        return rc > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0;
      }

      void close_locked() {
        if (display) {
          XCloseDisplay(display);
          display = nullptr;
        }
      }

      Display *ensure_open_locked() {
        if (display && is_connection_broken_locked()) {
          close_locked();
        }
        if (!display) {
          display = XOpenDisplay(nullptr);
        }
        return display;
      }

      bool query_once_locked(int &out_x, int &out_y) {
        Display *dpy = ensure_open_locked();
        if (!dpy) {
          return false;
        }
        const Window root = DefaultRootWindow(dpy);
        Window root_ret {};
        Window child_ret {};
        int rx = 0;
        int ry = 0;
        int wx = 0;
        int wy = 0;
        unsigned int mask = 0;
        if (XQueryPointer(dpy, root, &root_ret, &child_ret, &rx, &ry, &wx, &wy, &mask)) {
          out_x = rx;
          out_y = ry;
          return true;
        }
        return false;
      }
    };

    x11_display_state_t &x11_state() {
      static x11_display_state_t instance;
      return instance;
    }
  }  // namespace

  bool x11_query_pointer(int &out_x, int &out_y) {
    auto &st = x11_state();
    std::lock_guard lg {st.mutex};
    const bool was_open = (st.display != nullptr);
    if (st.query_once_locked(out_x, out_y)) {
      return true;
    }
    if (was_open) {
      // Reconnect once in case the cached X11 connection went stale.
      st.close_locked();
      return st.query_once_locked(out_x, out_y);
    }
    return false;
  }

  void x11_cleanup() {
    auto &st = x11_state();
    std::lock_guard lg {st.mutex};
    st.close_locked();
  }
  #else
  bool x11_query_pointer(int & /*out_x*/, int & /*out_y*/) {
    return false;
  }

  void x11_cleanup() {
  }
  #endif  // SUNSHINE_BUILD_X11
}  // namespace sunbeam::text_input::detail
#endif  // __linux__
