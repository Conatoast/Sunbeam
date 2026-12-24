/**
 * @file src/sunbeam_proc_tree.cpp
 * @brief Linux /proc/<pid> process-tree inspection with lazy per-PID ancestor walking and short-TTL cache.
 */

// standard includes
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>

// lib includes
#include <boost/algorithm/string.hpp>

// local includes
#include "sunbeam_proc_tree.h"

namespace fs = std::filesystem;

namespace sunbeam::proc_tree {
  namespace {
#ifdef __linux__
    bool is_all_digits(std::string_view s) {
      return !s.empty() && std::all_of(s.begin(), s.end(), [](unsigned char c) {
        return std::isdigit(c) != 0;
      });
    }

    std::string read_small_file(const fs::path &p) {
      std::ifstream in(p, std::ios::binary);
      if (!in) {
        return {};
      }
      std::string data;
      char buf[4096];
      while (in && data.size() < 65536) {
        in.read(buf, sizeof(buf));
        const auto got = in.gcount();
        if (got <= 0) {
          break;
        }
        data.append(buf, static_cast<std::size_t>(got));
      }
      return data;
    }

    std::string readlink_safe(const fs::path &p) {
      std::error_code ec;
      const fs::path target = fs::read_symlink(p, ec);
      return ec ? std::string {} : target.string();
    }

    std::optional<proc_entry_t> read_proc_dir(int pid, const fs::path &proc_dir) {
      if (pid <= 0) {
        return std::nullopt;
      }
      const std::string stat = read_small_file(proc_dir / "stat");
      if (stat.empty()) {
        return std::nullopt;
      }

      proc_entry_t entry;
      entry.pid = pid;
      entry.ppid = parse_ppid_from_stat(stat);
      entry.cmdline = join_nul_cmdline(read_small_file(proc_dir / "cmdline"));
      entry.steam_app_id = extract_steam_appid_from_environ(read_small_file(proc_dir / "environ"));
      entry.exe = readlink_safe(proc_dir / "exe");
      entry.cwd = readlink_safe(proc_dir / "cwd");
      return entry;
    }
#endif
  }  // namespace

  int parse_ppid_from_stat(std::string_view stat) {
    const auto rparen = stat.rfind(')');
    if (rparen == std::string_view::npos) {
      return 0;
    }
    std::string_view rest = stat.substr(rparen + 1);
    while (!rest.empty() && std::isspace(static_cast<unsigned char>(rest.front()))) {
      rest.remove_prefix(1);
    }
    // First field after ')' is state (single char), second is ppid.
    const auto sp = rest.find(' ');
    if (sp == std::string_view::npos) {
      return 0;
    }
    rest.remove_prefix(sp + 1);
    while (!rest.empty() && std::isspace(static_cast<unsigned char>(rest.front()))) {
      rest.remove_prefix(1);
    }
    int ppid = 0;
    for (char c : rest) {
      if (std::isdigit(static_cast<unsigned char>(c))) {
        ppid = ppid * 10 + (c - '0');
      } else {
        break;
      }
    }
    return ppid;
  }

  std::string join_nul_cmdline(const std::string &raw) {
    if (raw.empty()) {
      return {};
    }
    std::string out;
    out.reserve(raw.size());
    for (char c : raw) {
      out.push_back(c == '\0' ? ' ' : c);
    }
    boost::trim(out);
    return out;
  }

  std::string extract_steam_appid_from_environ(const std::string &raw) {
    if (raw.empty()) {
      return {};
    }
    std::string fallback_game_id;
    std::size_t start = 0;
    while (start < raw.size()) {
      const std::size_t end = raw.find('\0', start);
      const std::string_view entry(raw.data() + start, (end == std::string::npos ? raw.size() : end) - start);
      if (entry.rfind("SteamAppId=", 0) == 0) {
        std::string val(entry.substr(11));
        if (!val.empty() && val != "0") {
          return val;
        }
      } else if (entry.rfind("SteamGameId=", 0) == 0) {
        std::string val(entry.substr(12));
        if (!val.empty() && val != "0") {
          fallback_game_id = std::move(val);
        }
      }
      if (end == std::string::npos) {
        break;
      }
      start = end + 1;
    }
    return fallback_game_id;
  }

  std::optional<proc_entry_t> read_proc_entry(int pid) {
#ifdef __linux__
    if (pid <= 0) {
      return std::nullopt;
    }
    return read_proc_dir(pid, fs::path("/proc") / std::to_string(pid));
#else
    (void) pid;
    return std::nullopt;
#endif
  }

  proc_snapshot_t capture_full_snapshot() {
    proc_snapshot_t snap;
#ifdef __linux__
    std::error_code ec;
    for (const auto &dir_entry : fs::directory_iterator("/proc", fs::directory_options::skip_permission_denied, ec)) {
      const std::string name = dir_entry.path().filename().string();
      if (!is_all_digits(name)) {
        continue;
      }
      int pid = 0;
      try {
        pid = std::stoi(name);
      } catch (...) {
        continue;
      }
      if (auto entry = read_proc_dir(pid, dir_entry.path())) {
        snap.by_pid.emplace(pid, std::move(*entry));
      }
    }
#endif
    return snap;
  }

  proc_cache_t::proc_cache_t(std::chrono::milliseconds ttl, pid_reader_fn reader):
      ttl_(ttl),
      reader_(reader ? std::move(reader) : pid_reader_fn(read_proc_entry)) {
  }

  bool proc_cache_t::is_fresh_locked(const cached_entry_t &cached, clock_t::time_point now) const {
    if (ttl_.count() <= 0) {
      return false;
    }
    return now >= cached.fetched_at && (now - cached.fetched_at) < ttl_;
  }

  void proc_cache_t::prune_locked(clock_t::time_point now) {
    for (auto it = entries_.begin(); it != entries_.end();) {
      if (!is_fresh_locked(it->second, now)) {
        it = entries_.erase(it);
      } else {
        ++it;
      }
    }
  }

  std::optional<proc_entry_t> proc_cache_t::get(int pid, clock_t::time_point now) {
    if (pid <= 0) {
      return std::nullopt;
    }

    {
      std::lock_guard lg {mutex_};
      if (auto it = entries_.find(pid); it != entries_.end() && is_fresh_locked(it->second, now)) {
        return it->second.entry;
      }
    }

    std::optional<proc_entry_t> fetched = reader_(pid);

    if (ttl_.count() > 0) {
      std::lock_guard lg {mutex_};
      entries_[pid] = {fetched, now};
      if (entries_.size() > MAX_CACHE_ENTRIES) {
        prune_locked(now);
        while (entries_.size() > MAX_CACHE_ENTRIES) {
          auto oldest = entries_.begin();
          for (auto it = entries_.begin(); it != entries_.end(); ++it) {
            if (it->second.fetched_at < oldest->second.fetched_at) {
              oldest = it;
            }
          }
          entries_.erase(oldest);
        }
      }
    }
    return fetched;
  }

  void proc_cache_t::collect_ancestors(int start_pid, proc_snapshot_t &snap, clock_t::time_point now) {
    if (start_pid <= 0) {
      return;
    }
    std::unordered_set<int> visited;
    int cur = start_pid;
    for (int depth = 0; depth < MAX_ANCESTOR_DEPTH && cur > 1; ++depth) {
      if (!visited.insert(cur).second) {
        break;
      }
      if (auto existing = snap.by_pid.find(cur); existing != snap.by_pid.end()) {
        cur = existing->second.ppid;
        continue;
      }
      auto entry = get(cur, now);
      if (!entry) {
        break;
      }
      const int next_ppid = entry->ppid;
      snap.by_pid.emplace(cur, std::move(*entry));
      cur = next_ppid;
    }
  }

  proc_snapshot_t proc_cache_t::snapshot_ancestors(const std::vector<int> &pids, clock_t::time_point now) {
    proc_snapshot_t snap;
    for (int pid : pids) {
      collect_ancestors(pid, snap, now);
    }
    return snap;
  }

  bool proc_cache_t::has_ancestor_matching(
    int start_pid,
    const std::function<bool(const proc_entry_t &)> &pred,
    clock_t::time_point now
  ) {
    if (start_pid <= 0 || !pred) {
      return false;
    }
    std::unordered_set<int> visited;
    int cur = start_pid;
    for (int depth = 0; depth < MAX_ANCESTOR_DEPTH && cur > 1; ++depth) {
      if (!visited.insert(cur).second) {
        break;
      }
      auto entry = get(cur, now);
      if (!entry) {
        break;
      }
      if (pred(*entry)) {
        return true;
      }
      cur = entry->ppid;
    }
    return false;
  }

  void proc_cache_t::prune(clock_t::time_point now) {
    std::lock_guard lg {mutex_};
    prune_locked(now);
  }

  void proc_cache_t::clear() {
    std::lock_guard lg {mutex_};
    entries_.clear();
  }

  std::size_t proc_cache_t::size() const {
    std::lock_guard lg {mutex_};
    return entries_.size();
  }

  proc_cache_t &shared_cache() {
    static proc_cache_t instance;
    return instance;
  }
}  // namespace sunbeam::proc_tree
