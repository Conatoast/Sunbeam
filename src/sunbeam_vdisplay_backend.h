/**
 * @file src/sunbeam_vdisplay_backend.h
 * @brief Platform backend interface and serialized scale worker for Sunbeam virtual displays.
 */
#pragma once

// standard includes
#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

// local includes
#include "sunbeam_virtual_display.h"

namespace sunbeam::virtual_display {
  struct output_geometry_t {
    std::string device_name;
    int width = 0;
    int height = 0;
    int refresh_rate = 60;
    double scale = 1.0;
  };

  struct ensure_request_t {
    std::string name;
    int width = 1920;
    int height = 1080;
    int refresh_rate = 60;
    double scale = 1.0;
    bool same_geometry = false;
    std::function<void()> on_unexpected_close;
  };

  enum class ensure_status_t {
    failed,
    activated,
    reused_unchanged,
  };

  /**
   * @brief Abstract platform backend for creating, scaling, querying, and tearing down virtual displays.
   */
  class IVirtualDisplayBackend {
  public:
    virtual ~IVirtualDisplayBackend() = default;

    virtual backend_t detect_backend() = 0;

    virtual bool is_supported() {
      return detect_backend() != backend_t::none;
    }

    /**
     * @brief Return true if capture diversion must wait until the backend enumerates an active device name.
     */
    virtual bool requires_active_device_for_capture() const {
      return false;
    }

    virtual ensure_status_t ensure_output(const ensure_request_t &req, output_geometry_t &out_geometry) = 0;
    virtual void remove_output() = 0;
    virtual bool apply_scale(const std::string &output_name, double scale) = 0;
    virtual std::optional<output_geometry_t> query_output_geometry() const = 0;
  };

  struct scale_request_t {
    std::string output_name;
    double scale = 1.0;
  };

  /**
   * @brief Single-threaded, coalescing worker that serializes asynchronous display scale updates.
   *
   * Replaces detached scale threads: rapid scale changes overwrite any not-yet-started pending
   * request so only the latest scale is applied, strictly in-order, with clean join on stop().
   */
  class scale_worker_t {
  public:
    using apply_fn_t = std::function<void(const scale_request_t &)>;

    explicit scale_worker_t(apply_fn_t apply_fn = {});
    ~scale_worker_t();

    scale_worker_t(const scale_worker_t &) = delete;
    scale_worker_t &operator=(const scale_worker_t &) = delete;
    scale_worker_t(scale_worker_t &&) = delete;
    scale_worker_t &operator=(scale_worker_t &&) = delete;

    void set_apply_fn(apply_fn_t apply_fn);
    void enqueue(scale_request_t req);
    void clear_pending();
    void flush();
    void stop();

  private:
    void worker_loop();

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::condition_variable idle_cv_;
    apply_fn_t apply_fn_;
    std::optional<scale_request_t> pending_;
    bool busy_ = false;
    bool stop_requested_ = false;
    std::thread worker_;
  };

  /**
   * @brief Create the active platform's virtual display backend (or a no-op backend if unsupported).
   */
  std::unique_ptr<IVirtualDisplayBackend> create_platform_backend();

  namespace detail {
    inline bool equals_case_insensitive_contains(std::string_view haystack, std::string_view needle) {
      if (needle.empty() || haystack.size() < needle.size()) {
        return false;
      }
      auto it = std::search(
        haystack.begin(),
        haystack.end(),
        needle.begin(),
        needle.end(),
        [](char a, char b) {
          return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
        }
      );
      return it != haystack.end();
    }

#if defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)
    std::unique_ptr<IVirtualDisplayBackend> create_kwin_backend();
#elif defined(_WIN32)
    std::unique_ptr<IVirtualDisplayBackend> create_win32_backend();
#endif
  }  // namespace detail
}  // namespace sunbeam::virtual_display
