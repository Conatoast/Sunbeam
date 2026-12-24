/**
 * @file src/sunbeam_kwin_fake_input.h
 * @brief Shared RAII client for KWin's org_kde_kwin_fake_input Wayland protocol.
 */
#pragma once

// standard includes
#include <cstdint>

struct org_kde_kwin_fake_input;
struct wl_display;
struct wl_registry;

namespace sunbeam::kwin_fake_input {
  /**
   * @brief RAII wrapper around a Wayland connection bound to org_kde_kwin_fake_input.
   *
   * Not internally synchronized; callers must guard concurrent access with a mutex.
   */
  class client_t {
  public:
    client_t() = default;
    ~client_t();

    client_t(const client_t &) = delete;
    client_t &operator=(const client_t &) = delete;
    client_t(client_t &&) = delete;
    client_t &operator=(client_t &&) = delete;

    /**
     * @brief Connect to socket_name, bind org_kde_kwin_fake_input (min_version..6), and authenticate.
     *
     * If already connected with at least min_version and flush succeeds, keeps the existing connection.
     * On failure, disconnects any partial state and returns false.
     */
    bool connect(
      const char *socket_name,
      const char *app_name,
      const char *reason,
      std::uint32_t min_version = 1
    );

    void disconnect();
    bool is_connected() const;
    bool flush();
    std::uint32_t version() const;

#if defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)
    struct org_kde_kwin_fake_input *proxy() const;
    struct wl_display *display() const;
#endif

  private:
#if defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)
    struct wl_display *dpy_ = nullptr;
    struct wl_registry *reg_ = nullptr;
    struct org_kde_kwin_fake_input *fake_input_ = nullptr;
    std::uint32_t version_ = 0;
#endif
  };
}  // namespace sunbeam::kwin_fake_input
