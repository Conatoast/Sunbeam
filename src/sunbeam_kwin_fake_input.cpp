/**
 * @file src/sunbeam_kwin_fake_input.cpp
 * @brief Shared RAII client implementation for KWin's org_kde_kwin_fake_input Wayland protocol.
 */

// local includes
#include "sunbeam_kwin_fake_input.h"

#if defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)
  // standard includes
  #include <algorithm>
  #include <cstring>

  // system includes
  #include <wayland-client.h>

  // generated protocol header
  #include <fake-input.h>
#endif

namespace sunbeam::kwin_fake_input {
#if defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)
  namespace {
    struct bind_ctx_t {
      struct org_kde_kwin_fake_input *fake_input = nullptr;
      std::uint32_t version = 0;
    };

    void on_registry_global(void *data, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t ver) {
      auto *ctx = static_cast<bind_ctx_t *>(data);
      if (std::strcmp(iface, org_kde_kwin_fake_input_interface.name) == 0) {
        ctx->version = std::min<uint32_t>(ver, 6);
        ctx->fake_input = static_cast<struct org_kde_kwin_fake_input *>(
          wl_registry_bind(reg, name, &org_kde_kwin_fake_input_interface, ctx->version)
        );
      }
    }

    void on_registry_remove(void * /*data*/, struct wl_registry * /*reg*/, uint32_t /*name*/) {}

    constexpr struct wl_registry_listener k_registry_listener {
      on_registry_global,
      on_registry_remove,
    };
  }  // namespace

  client_t::~client_t() {
    disconnect();
  }

  bool client_t::connect(
    const char *socket_name,
    const char *app_name,
    const char *reason,
    std::uint32_t min_version
  ) {
    if (dpy_ && fake_input_ && version_ >= min_version) {
      if (wl_display_flush(dpy_) >= 0) {
        return true;
      }
    }
    disconnect();

    dpy_ = wl_display_connect(socket_name);
    if (!dpy_) {
      return false;
    }

    bind_ctx_t ctx;
    reg_ = wl_display_get_registry(dpy_);
    wl_registry_add_listener(reg_, &k_registry_listener, &ctx);
    wl_display_roundtrip(dpy_);

    fake_input_ = ctx.fake_input;
    version_ = ctx.version;
    if (!fake_input_ || version_ < min_version) {
      disconnect();
      return false;
    }

    org_kde_kwin_fake_input_authenticate(
      fake_input_,
      app_name ? app_name : "Sunbeam",
      reason ? reason : "Input injection"
    );
    wl_display_flush(dpy_);
    return true;
  }

  void client_t::disconnect() {
    if (fake_input_) {
      if (version_ >= 5) {
        org_kde_kwin_fake_input_destroy(fake_input_);
      }
      fake_input_ = nullptr;
    }
    version_ = 0;
    if (reg_) {
      wl_registry_destroy(reg_);
      reg_ = nullptr;
    }
    if (dpy_) {
      wl_display_disconnect(dpy_);
      dpy_ = nullptr;
    }
  }

  bool client_t::is_connected() const {
    return dpy_ != nullptr && fake_input_ != nullptr;
  }

  bool client_t::flush() {
    if (!dpy_) {
      return false;
    }
    return wl_display_flush(dpy_) >= 0;
  }

  std::uint32_t client_t::version() const {
    return version_;
  }

  struct org_kde_kwin_fake_input *client_t::proxy() const {
    return fake_input_;
  }

  struct wl_display *client_t::display() const {
    return dpy_;
  }
#else
  client_t::~client_t() = default;

  bool client_t::connect(
    const char * /*socket_name*/,
    const char * /*app_name*/,
    const char * /*reason*/,
    std::uint32_t /*min_version*/
  ) {
    return false;
  }

  void client_t::disconnect() {}

  bool client_t::is_connected() const {
    return false;
  }

  bool client_t::flush() {
    return false;
  }

  std::uint32_t client_t::version() const {
    return 0;
  }
#endif
}  // namespace sunbeam::kwin_fake_input
