/**
 * @file src/sunbeam_proc_tree.h
 * @brief Linux /proc/<pid> process-tree inspection with lazy per-PID ancestor walking and short-TTL cache.
 */
#pragma once

// standard includes
#include <chrono>
#include <cstddef>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// local includes
#include "sunbeam_window_placement.h"

namespace sunbeam::proc_tree {
  using proc_entry_t = sunbeam::window_placement::proc_entry_t;
  using proc_snapshot_t = sunbeam::window_placement::proc_snapshot_t;
  using clock_t = std::chrono::steady_clock;
  using pid_reader_fn = std::function<std::optional<proc_entry_t>(int pid)>;

  inline constexpr std::chrono::milliseconds DEFAULT_CACHE_TTL {500};
  inline constexpr int MAX_ANCESTOR_DEPTH = 32;
  inline constexpr std::size_t MAX_CACHE_ENTRIES = 512;

  /**
   * @brief Parse the parent PID (field 4) from a Linux /proc/<pid>/stat string.
   */
  int parse_ppid_from_stat(std::string_view stat);

  /**
   * @brief Join a NUL-delimited /proc/<pid>/cmdline buffer into a space-delimited trimmed string.
   */
  std::string join_nul_cmdline(const std::string &raw);

  /**
   * @brief Extract SteamAppId (or SteamGameId fallback) from a NUL-delimited /proc/<pid>/environ buffer.
   */
  std::string extract_steam_appid_from_environ(const std::string &raw);

  /**
   * @brief Walk start_pid and its ancestors in procs (cycle-safe, up to MAX_ANCESTOR_DEPTH) and return true if pred matches any.
   */
  template <typename Pred>
  bool has_ancestor_matching(int start_pid, const proc_snapshot_t &procs, Pred &&pred) {
    if (start_pid <= 0) {
      return false;
    }
    std::unordered_set<int> visited;
    int cur = start_pid;
    for (int depth = 0; depth < MAX_ANCESTOR_DEPTH && cur > 1; ++depth) {
      if (!visited.insert(cur).second) {
        break;
      }
      auto it = procs.by_pid.find(cur);
      if (it == procs.by_pid.end()) {
        break;
      }
      if (pred(it->second)) {
        return true;
      }
      cur = it->second.ppid;
    }
    return false;
  }

  /**
   * @brief Read metadata for a single PID from Linux /proc/<pid> (returns std::nullopt on non-Linux or missing PID).
   */
  std::optional<proc_entry_t> read_proc_entry(int pid);

  /**
   * @brief Capture a full snapshot of all readable processes under /proc (used when discovering headless/windowless processes).
   */
  proc_snapshot_t capture_full_snapshot();

  /**
   * @brief Thread-safe lazy per-PID /proc reader and ancestor walker with short-TTL caching.
   */
  class proc_cache_t {
  public:
    explicit proc_cache_t(
      std::chrono::milliseconds ttl = DEFAULT_CACHE_TTL,
      pid_reader_fn reader = nullptr
    );

    /**
     * @brief Return cached or freshly read metadata for pid. Negative results are cached within TTL.
     */
    std::optional<proc_entry_t> get(int pid, clock_t::time_point now = clock_t::now());

    /**
     * @brief Lazily walk start_pid's ancestor chain and insert discovered entries into snap.
     */
    void collect_ancestors(int start_pid, proc_snapshot_t &snap, clock_t::time_point now = clock_t::now());

    /**
     * @brief Build a proc_snapshot_t containing only the ancestor chains of the requested PIDs.
     */
    proc_snapshot_t snapshot_ancestors(const std::vector<int> &pids, clock_t::time_point now = clock_t::now());

    /**
     * @brief Lazily walk start_pid's ancestor chain and stop immediately once pred returns true.
     */
    bool has_ancestor_matching(
      int start_pid,
      const std::function<bool(const proc_entry_t &)> &pred,
      clock_t::time_point now = clock_t::now()
    );

    /**
     * @brief Remove entries whose age is >= TTL relative to now.
     */
    void prune(clock_t::time_point now = clock_t::now());

    /**
     * @brief Remove all cached entries.
     */
    void clear();

    /**
     * @brief Return the number of entries currently stored in the cache.
     */
    std::size_t size() const;

  private:
    struct cached_entry_t {
      std::optional<proc_entry_t> entry;
      clock_t::time_point fetched_at {};
    };

    bool is_fresh_locked(const cached_entry_t &cached, clock_t::time_point now) const;
    void prune_locked(clock_t::time_point now);

    std::chrono::milliseconds ttl_;
    pid_reader_fn reader_;
    mutable std::mutex mutex_;
    std::unordered_map<int, cached_entry_t> entries_;
  };

  /**
   * @brief Process-wide shared lazy /proc ancestor cache for window placement and closing.
   */
  proc_cache_t &shared_cache();
}  // namespace sunbeam::proc_tree
