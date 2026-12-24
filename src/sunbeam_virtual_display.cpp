/**
 * @file src/sunbeam_virtual_display.cpp
 * @brief Built-in virtual display coordinator, policy helpers, and serialized scale worker.
 */

// local includes
#include "sunbeam_virtual_display.h"

#include "logging.h"
#include "sunbeam_grace_timer.h"
#include "sunbeam_kscreen.h"
#include "sunbeam_vdisplay_backend.h"

// standard includes
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace sunbeam::virtual_display {
  // --- Serialized coalescing scale worker ---

  scale_worker_t::scale_worker_t(apply_fn_t apply_fn):
      apply_fn_(std::move(apply_fn)) {}

  scale_worker_t::~scale_worker_t() {
    stop();
  }

  void scale_worker_t::set_apply_fn(apply_fn_t apply_fn) {
    std::lock_guard lg {mutex_};
    apply_fn_ = std::move(apply_fn);
  }

  void scale_worker_t::enqueue(scale_request_t req) {
    std::lock_guard lg {mutex_};
    stop_requested_ = false;
    pending_ = std::move(req);
    if (!worker_.joinable()) {
      worker_ = std::thread(&scale_worker_t::worker_loop, this);
    }
    cv_.notify_one();
  }

  void scale_worker_t::clear_pending() {
    std::lock_guard lg {mutex_};
    pending_.reset();
  }

  void scale_worker_t::flush() {
    std::unique_lock ul {mutex_};
    idle_cv_.wait(ul, [this]() {
      return !busy_ && !pending_.has_value();
    });
  }

  void scale_worker_t::stop() {
    std::thread to_join;
    {
      std::lock_guard lg {mutex_};
      pending_.reset();
      stop_requested_ = true;
      cv_.notify_all();
      to_join = std::move(worker_);
    }
    if (to_join.joinable()) {
      to_join.join();
    }
    {
      std::lock_guard lg {mutex_};
      stop_requested_ = false;
      busy_ = false;
      idle_cv_.notify_all();
    }
  }

  void scale_worker_t::worker_loop() {
    while (true) {
      scale_request_t req;
      apply_fn_t fn;
      {
        std::unique_lock ul {mutex_};
        cv_.wait(ul, [this]() {
          return stop_requested_ || pending_.has_value();
        });
        if (stop_requested_) {
          busy_ = false;
          idle_cv_.notify_all();
          return;
        }
        req = std::move(*pending_);
        pending_.reset();
        fn = apply_fn_;
        busy_ = true;
      }

      if (fn) {
        fn(req);
      }

      {
        std::lock_guard lg {mutex_};
        busy_ = false;
        if (!pending_.has_value()) {
          idle_cv_.notify_all();
        }
      }
    }
  }

  namespace {
    class null_backend_t final: public IVirtualDisplayBackend {
    public:
      backend_t detect_backend() override {
        return backend_t::none;
      }

      ensure_status_t ensure_output(const ensure_request_t & /*req*/, output_geometry_t & /*out_geometry*/) override {
        return ensure_status_t::failed;
      }

      void remove_output() override {}

      bool apply_scale(const std::string & /*output_name*/, double /*scale*/) override {
        return false;
      }

      std::optional<output_geometry_t> query_output_geometry() const override {
        return std::nullopt;
      }
    };

    struct runtime_state_t {
      std::mutex mutex;
      config_t config {};
      bool started = false;
      bool active = false;
      bool session_active = false;
      int last_width = 0;
      int last_height = 0;
      int last_refresh_rate = 60;
      double effective_scale = 1.0;
      std::string active_device_name;
      std::function<void()> on_state_change;

      // Destruction order: grace_timer stops first, then scale_worker joins, then backend tears down.
      std::unique_ptr<IVirtualDisplayBackend> backend;
      scale_worker_t scale_worker;
      sunbeam::grace_timer_t grace_timer;

#ifdef SUNSHINE_TESTS
      std::optional<bool> supported_override;
      std::optional<bool> active_override;
#endif

      runtime_state_t():
          backend(create_platform_backend()) {
        scale_worker.set_apply_fn([this](const scale_request_t &req) {
          if (backend) {
            backend->apply_scale(req.output_name, req.scale);
          }
        });
      }
    };

    runtime_state_t &state() {
      static runtime_state_t instance;
      return instance;
    }

    void notify_state_changed() {
      std::function<void()> cb;
      {
        std::lock_guard lg {state().mutex};
        cb = state().on_state_change;
      }
      if (cb) {
        cb();
      }
    }

    void on_backend_unexpected_close() {
      bool was_active = false;
      {
        std::lock_guard lg {state().mutex};
        if (state().active) {
          state().active = false;
          was_active = true;
        }
      }
      if (was_active) {
        notify_state_changed();
      }
    }

    void teardown_virtual_output_now() {
      auto &st = state();
      st.scale_worker.stop();
      if (st.backend) {
        st.backend->remove_output();
      }
      bool changed = false;
      {
        std::lock_guard lg {st.mutex};
        if (st.active || !st.active_device_name.empty()) {
          st.active = false;
          st.active_device_name.clear();
          changed = true;
        }
      }
      if (changed) {
        BOOST_LOG(info) << "Sunbeam virtual display: virtual output removed";
        notify_state_changed();
      }
    }
  }  // namespace

  std::unique_ptr<IVirtualDisplayBackend> create_platform_backend() {
#if defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)
    return detail::create_kwin_backend();
#elif defined(_WIN32)
    return detail::create_win32_backend();
#else
    return std::make_unique<null_backend_t>();
#endif
  }

  // --- Pure testable helpers ---

  std::string_view backend_to_string(backend_t backend) {
    switch (backend) {
      case backend_t::none:
        return "none";
      case backend_t::kwin:
        return "kwin";
      case backend_t::sudovda:
        return "sudovda";
      case backend_t::mtt_vdd:
        return "mtt_vdd";
    }
    return "none";
  }

  std::string_view scale_mode_to_string(scale_mode_t mode) {
    switch (mode) {
      case scale_mode_t::auto_scale:
        return "auto";
      case scale_mode_t::s100:
        return "100";
      case scale_mode_t::s125:
        return "125";
      case scale_mode_t::s150:
        return "150";
      case scale_mode_t::s175:
        return "175";
      case scale_mode_t::s200:
        return "200";
    }
    return "auto";
  }

  bool parse_scale_mode(std::string_view raw, scale_mode_t &out) {
    if (raw == "auto") {
      out = scale_mode_t::auto_scale;
      return true;
    }
    if (raw == "100") {
      out = scale_mode_t::s100;
      return true;
    }
    if (raw == "125") {
      out = scale_mode_t::s125;
      return true;
    }
    if (raw == "150") {
      out = scale_mode_t::s150;
      return true;
    }
    if (raw == "175") {
      out = scale_mode_t::s175;
      return true;
    }
    if (raw == "200") {
      out = scale_mode_t::s200;
      return true;
    }
    return false;
  }

  double resolve_scale_factor(scale_mode_t mode, int width, int height) {
    switch (mode) {
      case scale_mode_t::auto_scale: {
        const int short_side = std::min(width, height);
        return short_side >= 1400 ? 1.5 : 1.0;
      }
      case scale_mode_t::s100:
        return 1.0;
      case scale_mode_t::s125:
        return 1.25;
      case scale_mode_t::s150:
        return 1.5;
      case scale_mode_t::s175:
        return 1.75;
      case scale_mode_t::s200:
        return 2.0;
    }
    return 1.0;
  }

  std::string format_scale_arg(double scale) {
    return sunbeam::kscreen::format_scale_arg(scale);
  }

  int dpi_scale_percent_from_factor(double scale) {
    if (scale >= 1.875) {
      return 200;
    }
    if (scale >= 1.625) {
      return 175;
    }
    if (scale >= 1.375) {
      return 150;
    }
    if (scale >= 1.125) {
      return 125;
    }
    return 100;
  }

  int compute_windows_dpi_relative_step(int min_relative, int max_relative, int target_percent) {
    static constexpr std::array<int, 12> k_steps = {100, 125, 150, 175, 200, 225, 250, 300, 350, 400, 450, 500};
    if (min_relative > max_relative) {
      return 0;
    }
    const int recommended_idx = std::clamp(-min_relative, 0, static_cast<int>(k_steps.size()) - 1);
    int target_idx = 0;
    int best_diff = std::abs(k_steps[0] - target_percent);
    for (int i = 1; i < static_cast<int>(k_steps.size()); ++i) {
      const int diff = std::abs(k_steps[i] - target_percent);
      if (diff < best_diff) {
        best_diff = diff;
        target_idx = i;
      }
    }
    return std::clamp(target_idx - recommended_idx, min_relative, max_relative);
  }

  bool is_mtt_vdd_display_name(std::string_view friendly_name, std::string_view device_string) {
    return detail::equals_case_insensitive_contains(friendly_name, "VDD by MTT") ||
           detail::equals_case_insensitive_contains(friendly_name, "Virtual Display Driver") ||
           detail::equals_case_insensitive_contains(friendly_name, "MttVDD") ||
           detail::equals_case_insensitive_contains(friendly_name, "IddSampleDriver") ||
           detail::equals_case_insensitive_contains(device_string, "VDD by MTT") ||
           detail::equals_case_insensitive_contains(device_string, "Virtual Display Driver") ||
           detail::equals_case_insensitive_contains(device_string, "MttVDD") ||
           detail::equals_case_insensitive_contains(device_string, "IddSampleDriver");
  }

  int clamp_grace_seconds(int seconds) {
    if (seconds < 0) {
      return GRACE_KEEP_FOREVER;
    }
    return std::clamp(seconds, MIN_GRACE_SECONDS, MAX_GRACE_SECONDS);
  }

  std::string virtual_output_name(std::string_view name) {
    if (name.empty()) {
      return "Virtual-Stream";
    }
    if (name.starts_with("Virtual-")) {
      return std::string(name);
    }
    return std::string("Virtual-") + std::string(name);
  }

  std::string effective_output_name(const std::string &configured_output_name) {
#ifdef SUNSHINE_TESTS
    {
      std::lock_guard lg {state().mutex};
      if (state().supported_override.has_value()) {
        if (!*state().supported_override) {
          return configured_output_name;
        }
        const std::string vname = virtual_output_name(state().config.name);
        if (state().config.enabled) {
          return vname;
        }
        if (configured_output_name == vname) {
          return {};
        }
        return configured_output_name;
      }
    }
#endif
    if (!is_supported()) {
      return configured_output_name;
    }
    config_t cfg;
    std::string active_dev;
    bool is_active = false;
    {
      std::lock_guard lg {state().mutex};
      cfg = state().config;
      is_active = state().active;
      active_dev = state().active_device_name;
    }
    if (state().backend && state().backend->requires_active_device_for_capture()) {
      if (cfg.enabled && is_active && !active_dev.empty()) {
        return active_dev;
      }
      return configured_output_name;
    }
    const std::string vname = virtual_output_name(cfg.name);
    if (cfg.enabled) {
      return vname;
    }
    if (configured_output_name == vname) {
      return {};
    }
    return configured_output_name;
  }

  bool is_legacy_stream_screen_cmd(std::string_view cmd) {
    return cmd.find("stream-start.sh") != std::string_view::npos ||
           cmd.find("stream-stop.sh") != std::string_view::npos;
  }

  std::string strip_ansi_escapes(std::string_view input) {
    return sunbeam::kscreen::strip_ansi_escapes(input);
  }

  bool output_exists_in_kscreen(std::string_view kscreen_output, std::string_view output_name) {
    return sunbeam::kscreen::output_exists(kscreen_output, output_name);
  }

  std::string parse_kscreen_mode_id(std::string_view kscreen_output, std::string_view output_name, int width, int height) {
    return sunbeam::kscreen::parse_mode_id(kscreen_output, output_name, width, height);
  }

  // --- Runtime lifecycle & control ---

  backend_t active_backend() {
    auto &st = state();
    return st.backend ? st.backend->detect_backend() : backend_t::none;
  }

  std::string active_device_name() {
    std::lock_guard lg {state().mutex};
    if (!state().active) {
      return {};
    }
    if (!state().active_device_name.empty()) {
      return state().active_device_name;
    }
    return virtual_output_name(state().config.name);
  }

  bool is_supported() {
#ifdef SUNSHINE_TESTS
    {
      std::lock_guard lg {state().mutex};
      if (state().supported_override.has_value()) {
        return *state().supported_override;
      }
    }
#endif
    auto &st = state();
    return st.backend ? st.backend->is_supported() : false;
  }

  config_t get_config() {
    std::lock_guard lg {state().mutex};
    return state().config;
  }

  void set_config(const config_t &cfg) {
    config_t normalized = cfg;
    normalized.grace_seconds = clamp_grace_seconds(normalized.grace_seconds);
    if (normalized.name.empty()) {
      normalized.name = "Stream";
    }

    bool should_apply_scale = false;
    std::string scale_output_name;
    double scale_to_apply = 1.0;
    bool should_teardown_idle = false;

    {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      const bool scale_changed = st.config.scale_mode != normalized.scale_mode;
      const bool became_disabled = st.config.enabled && !normalized.enabled;
      st.config = normalized;

      if (st.last_width > 0 && st.last_height > 0) {
        st.effective_scale = resolve_scale_factor(st.config.scale_mode, st.last_width, st.last_height);
      } else {
        st.effective_scale = resolve_scale_factor(st.config.scale_mode, 1920, 1080);
      }

      if (scale_changed && st.active && st.last_width > 0 && st.last_height > 0) {
        should_apply_scale = true;
        scale_output_name = virtual_output_name(st.config.name);
        scale_to_apply = st.effective_scale;
      }

      if (became_disabled && st.active && !st.session_active) {
        st.grace_timer.cancel();
        should_teardown_idle = true;
      }
    }

    if (should_teardown_idle) {
      teardown_virtual_output_now();
    } else if (should_apply_scale && is_supported()) {
      state().scale_worker.enqueue(scale_request_t {scale_output_name, scale_to_apply});
    }

    notify_state_changed();
  }

  status_t get_status() {
    auto &st = state();
    status_t out;
    out.supported = is_supported();
    out.backend = active_backend();
    std::lock_guard lg {st.mutex};
    out.enabled = st.config.enabled;
    out.active = st.active;
#ifdef SUNSHINE_TESTS
    if (st.active_override.has_value()) {
      out.active = *st.active_override;
    }
#endif
    if (!st.active_device_name.empty()) {
      out.output_name = st.active_device_name;
    } else {
      out.output_name = virtual_output_name(st.config.name);
    }
    out.scale_mode = st.config.scale_mode;
    out.effective_scale = st.effective_scale;
    out.grace_seconds = st.config.grace_seconds;
    return out;
  }

  void set_state_change_callback(std::function<void()> cb) {
    std::lock_guard lg {state().mutex};
    state().on_state_change = std::move(cb);
  }

  void start() {
    {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      if (st.started) {
        return;
      }
      st.started = true;
    }
    BOOST_LOG(info) << "Sunbeam virtual display: initialized (supported=" << (is_supported() ? "yes" : "no")
                    << " backend=" << backend_to_string(active_backend()) << ")";
  }

  void stop() {
    {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      if (!st.started) {
        return;
      }
      st.started = false;
      st.session_active = false;
    }
    state().grace_timer.stop();
    teardown_virtual_output_now();
  }

  void on_session_start(int width, int height, int refresh_rate) {
    if (!is_supported()) {
      return;
    }
    const int eff_w = width > 0 ? width : 1920;
    const int eff_h = height > 0 ? height : 1080;
    const int eff_hz = refresh_rate > 0 ? refresh_rate : 60;
    config_t cfg;
    bool teardown_disabled = false;
    bool same_geometry = false;
    double eff_scale = 1.0;

    {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      cfg = st.config;
      st.grace_timer.cancel();

      if (!cfg.enabled) {
        st.session_active = false;
        teardown_disabled = st.active;
      } else {
        same_geometry = st.active && st.last_width == eff_w && st.last_height == eff_h && st.last_refresh_rate == eff_hz;
        st.session_active = true;
        st.last_width = eff_w;
        st.last_height = eff_h;
        st.last_refresh_rate = eff_hz;
        eff_scale = resolve_scale_factor(cfg.scale_mode, eff_w, eff_h);
        st.effective_scale = eff_scale;
      }
    }

    if (!cfg.enabled) {
      if (teardown_disabled) {
        teardown_virtual_output_now();
      }
      return;
    }

    auto &st = state();
    if (!st.backend) {
      return;
    }

    ensure_request_t req;
    req.name = cfg.name;
    req.width = eff_w;
    req.height = eff_h;
    req.refresh_rate = eff_hz;
    req.scale = eff_scale;
    req.same_geometry = same_geometry;
    req.on_unexpected_close = on_backend_unexpected_close;

    output_geometry_t geom;
    const ensure_status_t status = st.backend->ensure_output(req, geom);
    if (status != ensure_status_t::activated) {
      return;
    }

    {
      std::lock_guard lg {st.mutex};
      st.active = true;
      st.active_device_name = geom.device_name;
      st.effective_scale = geom.scale;
    }
    notify_state_changed();
  }

  void on_session_stop() {
    bool teardown_now = false;
    int grace = DEFAULT_GRACE_SECONDS;
    {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      st.session_active = false;
      if (!st.active) {
        return;
      }
      grace = st.config.grace_seconds;
      if (grace < 0) {
        BOOST_LOG(info) << "Sunbeam virtual display: keeping virtual output alive (grace=keep)";
        return;
      }
      if (grace == 0) {
        st.grace_timer.cancel();
        teardown_now = true;
      } else {
        st.grace_timer.schedule(std::chrono::seconds(grace), []() {
          {
            std::lock_guard lg {state().mutex};
            if (state().session_active) {
              return;
            }
          }
          BOOST_LOG(info) << "Sunbeam virtual display: grace period expired; removing virtual output";
          teardown_virtual_output_now();
        });
        BOOST_LOG(info) << "Sunbeam virtual display: session stopped; removing virtual output in " << grace
                        << "s unless a stream starts";
      }
    }
    if (teardown_now) {
      teardown_virtual_output_now();
    }
  }

#ifdef SUNSHINE_TESTS
  namespace testing {
    void set_supported_override(std::optional<bool> supported) {
      std::lock_guard lg {state().mutex};
      state().supported_override = supported;
    }

    void set_active_override(std::optional<bool> active) {
      std::lock_guard lg {state().mutex};
      state().active_override = active;
    }

    void reset() {
      state().scale_worker.stop();
      std::lock_guard lg {state().mutex};
      state().config = config_t {};
      state().active = false;
      state().session_active = false;
      state().last_width = 0;
      state().last_height = 0;
      state().last_refresh_rate = 60;
      state().effective_scale = 1.0;
      state().active_device_name.clear();
      state().grace_timer.cancel();
      state().supported_override.reset();
      state().active_override.reset();
      state().on_state_change = nullptr;
    }
  }  // namespace testing
#endif
}  // namespace sunbeam::virtual_display
