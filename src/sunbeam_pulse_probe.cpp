/**
 * @file src/sunbeam_pulse_probe.cpp
 * @brief Shared event-driven Linux PulseAudio/PipeWire server, source, and sink enumeration.
 */

// standard includes
#include <algorithm>
#include <chrono>

#ifdef __linux__
  #include <pulse/pulseaudio.h>
#endif

// local includes
#include "sunbeam_pulse_probe.h"

namespace sunbeam::pulse_probe {
#ifdef __linux__
  namespace {
    template<typename State, typename StartQueriesFn, typename IsDoneFn>
    void run_pulse_query(
      const char *client_name,
      const int timeout_ms,
      State &st,
      StartQueriesFn &&start_queries,
      IsDoneFn &&is_done
    ) {
      pa_mainloop *ml = pa_mainloop_new();
      if (!ml) {
        return;
      }
      pa_mainloop_api *api = pa_mainloop_get_api(ml);
      pa_context *ctx = pa_context_new(api, client_name ? client_name : "Sunbeam Pulse Probe");
      if (!ctx) {
        pa_mainloop_free(ml);
        return;
      }

      bool failed = (pa_context_connect(ctx, nullptr, PA_CONTEXT_NOFLAGS, nullptr) < 0);
      bool queries_started = false;
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(1, timeout_ms));

      while (!failed && !is_done(st)) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
          break;
        }
        const auto rem_us = std::chrono::duration_cast<std::chrono::microseconds>(deadline - now).count();
        const int wait_us = static_cast<int>(std::clamp<long long>(rem_us, 1000, 100000));

        int ret = 0;
        if (pa_mainloop_prepare(ml, wait_us) < 0) {
          break;
        }
        if (pa_mainloop_poll(ml) < 0) {
          break;
        }
        if (pa_mainloop_dispatch(ml) < 0) {
          break;
        }
        (void) ret;

        const pa_context_state_t cstate = pa_context_get_state(ctx);
        if (cstate == PA_CONTEXT_FAILED || cstate == PA_CONTEXT_TERMINATED) {
          break;
        }
        if (cstate == PA_CONTEXT_READY && !queries_started) {
          queries_started = true;
          start_queries(ctx, st);
        }
      }

      pa_context_disconnect(ctx);
      pa_context_unref(ctx);
      pa_mainloop_free(ml);
    }

    struct source_query_state_t {
      sources_snapshot_t snapshot;
      bool server_done = false;
      bool list_done = false;
    };

    void on_source_server_info(pa_context *, const pa_server_info *info, void *userdata) {
      auto *st = static_cast<source_query_state_t *>(userdata);
      if (info && info->default_source_name) {
        st->snapshot.default_source = info->default_source_name;
      }
      st->server_done = true;
    }

    void on_source_info(pa_context *, const pa_source_info *info, const int eol, void *userdata) {
      auto *st = static_cast<source_query_state_t *>(userdata);
      if (eol > 0) {
        st->list_done = true;
        return;
      }
      if (!info || !info->name) {
        return;
      }
      source_entry_t entry;
      entry.name = info->name;
      entry.description = (info->description && info->description[0] != '\0') ? info->description : info->name;
      entry.is_monitor = (info->monitor_of_sink != PA_INVALID_INDEX);
      st->snapshot.sources.push_back(std::move(entry));
    }

    struct sink_query_state_t {
      sinks_snapshot_t snapshot;
      bool server_done = false;
      bool list_done = false;
    };

    void on_sink_server_info(pa_context *, const pa_server_info *info, void *userdata) {
      auto *st = static_cast<sink_query_state_t *>(userdata);
      if (info && info->default_sink_name) {
        st->snapshot.default_sink = info->default_sink_name;
      }
      st->server_done = true;
    }

    void on_sink_info(pa_context *, const pa_sink_info *info, const int eol, void *userdata) {
      auto *st = static_cast<sink_query_state_t *>(userdata);
      if (eol > 0) {
        st->list_done = true;
        return;
      }
      if (info && info->name) {
        st->snapshot.sinks.emplace_back(info->name);
      }
    }
  }  // namespace

  sources_snapshot_t query_sources(const char *client_name, const int timeout_ms) {
    source_query_state_t st;
    run_pulse_query(
      client_name,
      timeout_ms,
      st,
      [](pa_context *ctx, source_query_state_t &s) {
        if (pa_operation *op = pa_context_get_server_info(ctx, on_source_server_info, &s)) {
          pa_operation_unref(op);
        } else {
          s.server_done = true;
        }
        if (pa_operation *op = pa_context_get_source_info_list(ctx, on_source_info, &s)) {
          pa_operation_unref(op);
        } else {
          s.list_done = true;
        }
      },
      [](const source_query_state_t &s) {
        return s.server_done && s.list_done;
      }
    );
    return std::move(st.snapshot);
  }

  sinks_snapshot_t query_sinks(const char *client_name, const int timeout_ms) {
    sink_query_state_t st;
    run_pulse_query(
      client_name,
      timeout_ms,
      st,
      [](pa_context *ctx, sink_query_state_t &s) {
        if (pa_operation *op = pa_context_get_server_info(ctx, on_sink_server_info, &s)) {
          pa_operation_unref(op);
        } else {
          s.server_done = true;
        }
        if (pa_operation *op = pa_context_get_sink_info_list(ctx, on_sink_info, &s)) {
          pa_operation_unref(op);
        } else {
          s.list_done = true;
        }
      },
      [](const sink_query_state_t &s) {
        return s.server_done && s.list_done;
      }
    );
    return std::move(st.snapshot);
  }
#else
  sources_snapshot_t query_sources(const char * /*client_name*/, const int /*timeout_ms*/) {
    return {};
  }

  sinks_snapshot_t query_sinks(const char * /*client_name*/, const int /*timeout_ms*/) {
    return {};
  }
#endif
}  // namespace sunbeam::pulse_probe
