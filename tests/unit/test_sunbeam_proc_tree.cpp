/**
 * @file tests/unit/test_sunbeam_proc_tree.cpp
 * @brief Test src/sunbeam_proc_tree.*
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <chrono>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef __linux__
  #include <unistd.h>
#endif

// local includes
#include <src/sunbeam_proc_tree.h>

namespace pt = sunbeam::proc_tree;
using namespace std::chrono_literals;

TEST(SunbeamProcTreeTests, ParsesStatCmdlineAndEnvironHelpers) {
  // Standard /proc/<pid>/stat
  EXPECT_EQ(pt::parse_ppid_from_stat("1234 (firefox) S 900 1234 900 0 -1"), 900);
  // Process comm containing spaces and nested parentheses
  EXPECT_EQ(pt::parse_ppid_from_stat("5555 (Web Content (1)) S 4242 5555 4242 0 -1"), 4242);
  EXPECT_EQ(pt::parse_ppid_from_stat("malformed"), 0);

  // NUL-delimited cmdline
  const std::string raw_cmd = std::string("/usr/bin/app") + '\0' + "--flag" + '\0' + "value" + '\0';
  EXPECT_EQ(pt::join_nul_cmdline(raw_cmd), "/usr/bin/app --flag value");
  EXPECT_EQ(pt::join_nul_cmdline(""), "");

  // NUL-delimited environ: SteamAppId wins over SteamGameId, "0" ignored
  const std::string env_both = std::string("FOO=bar") + '\0' + "SteamGameId=999" + '\0' + "SteamAppId=1158310" + '\0';
  EXPECT_EQ(pt::extract_steam_appid_from_environ(env_both), "1158310");

  const std::string env_fallback = std::string("SteamAppId=0") + '\0' + "SteamGameId=570" + '\0';
  EXPECT_EQ(pt::extract_steam_appid_from_environ(env_fallback), "570");

  const std::string env_none = std::string("HOME=/home/user") + '\0' + "SteamAppId=0" + '\0';
  EXPECT_EQ(pt::extract_steam_appid_from_environ(env_none), "");
}

TEST(SunbeamProcTreeTests, LazyAncestorWalkReadsOnlyTargetChainAndRespectsTtlCache) {
  std::unordered_map<int, pt::proc_entry_t> table;
  table[900] = {900, 1, "/usr/bin/steam", "", "steam", ""};
  table[1000] = {1000, 900, "/usr/bin/reaper", "", "reaper SteamLaunch AppId=1158310", "1158310"};
  table[1001] = {1001, 1000, "/usr/bin/bwrap", "", "bwrap", ""};
  table[1002] = {1002, 1001, "/opt/game/launcher", "", "launcher", ""};
  // Unrelated processes that must NEVER be read when walking 1002
  table[2000] = {2000, 1, "/usr/bin/firefox", "", "firefox", ""};
  table[2001] = {2001, 2000, "/usr/bin/firefox-tab", "", "firefox-tab", ""};

  std::unordered_map<int, int> read_counts;
  pt::proc_cache_t cache(500ms, [&](int pid) -> std::optional<pt::proc_entry_t> {
    ++read_counts[pid];
    auto it = table.find(pid);
    if (it == table.end()) {
      return std::nullopt;
    }
    return it->second;
  });

  const auto t0 = pt::clock_t::time_point {1000ms};

  // 1. Walking 1002 reads only {1002, 1001, 1000, 900}, skipping unrelated {2000, 2001}
  const auto snap1 = cache.snapshot_ancestors({1002}, t0);
  EXPECT_EQ(snap1.by_pid.size(), 4u);
  EXPECT_EQ(read_counts[1002], 1);
  EXPECT_EQ(read_counts[1001], 1);
  EXPECT_EQ(read_counts[1000], 1);
  EXPECT_EQ(read_counts[900], 1);
  EXPECT_EQ(read_counts[2000], 0);
  EXPECT_EQ(read_counts[2001], 0);

  // 2. Repeating within TTL (t0 + 250ms) serves 100% from cache with zero reader calls
  const auto snap2 = cache.snapshot_ancestors({1002}, t0 + 250ms);
  EXPECT_EQ(snap2.by_pid.size(), 4u);
  EXPECT_EQ(read_counts[1002], 1);
  EXPECT_EQ(read_counts[1001], 1);
  EXPECT_EQ(read_counts[1000], 1);
  EXPECT_EQ(read_counts[900], 1);

  // 3. Negative lookup for missing PID is also cached within TTL
  EXPECT_FALSE(cache.get(9999, t0 + 100ms).has_value());
  EXPECT_FALSE(cache.get(9999, t0 + 200ms).has_value());
  EXPECT_EQ(read_counts[9999], 1);

  // 4. After TTL expires (t0 + 600ms), entries are refreshed
  table[1002].cmdline = "launcher --updated";
  const auto snap3 = cache.snapshot_ancestors({1002}, t0 + 600ms);
  ASSERT_TRUE(snap3.by_pid.count(1002) > 0);
  EXPECT_EQ(snap3.by_pid.at(1002).cmdline, "launcher --updated");
  EXPECT_EQ(read_counts[1002], 2);

  // 5. Prune drops stale entries (like 9999 fetched at t0 + 100ms) while keeping fresh ones
  cache.prune(t0 + 700ms);
  EXPECT_EQ(cache.size(), 4u);
  cache.clear();
  EXPECT_EQ(cache.size(), 0u);
}

TEST(SunbeamProcTreeTests, LazyHasAncestorMatchingStopsEarlyAndHandlesCycles) {
  std::unordered_map<int, pt::proc_entry_t> table;
  table[10] = {10, 1, "/bin/root-parent", "", "root-parent", ""};
  table[20] = {20, 10, "/bin/reaper", "", "reaper", "1158310"};
  table[30] = {30, 20, "/bin/child", "", "child", ""};

  // Cycle: 50 -> 51 -> 50
  table[50] = {50, 51, "/bin/cycle-a", "", "cycle-a", ""};
  table[51] = {51, 50, "/bin/cycle-b", "", "cycle-b", ""};

  // Self-parent cycle: 60 -> 60
  table[60] = {60, 60, "/bin/self", "", "self", ""};

  std::unordered_map<int, int> read_counts;
  pt::proc_cache_t cache(500ms, [&](int pid) -> std::optional<pt::proc_entry_t> {
    ++read_counts[pid];
    auto it = table.find(pid);
    return it == table.end() ? std::nullopt : std::optional<pt::proc_entry_t>(it->second);
  });

  const auto now = pt::clock_t::time_point {5000ms};

  // Stops at pid 20 and never reads pid 10
  EXPECT_TRUE(cache.has_ancestor_matching(
    30,
    [](const pt::proc_entry_t &e) {
      return e.steam_app_id == "1158310";
    },
    now
  ));
  EXPECT_EQ(read_counts[30], 1);
  EXPECT_EQ(read_counts[20], 1);
  EXPECT_EQ(read_counts[10], 0);

  // Cycles terminate cleanly without infinite loop
  EXPECT_FALSE(cache.has_ancestor_matching(
    50,
    [](const pt::proc_entry_t &) {
      return false;
    },
    now
  ));
  EXPECT_EQ(read_counts[50], 1);
  EXPECT_EQ(read_counts[51], 1);

  EXPECT_FALSE(cache.has_ancestor_matching(
    60,
    [](const pt::proc_entry_t &) {
      return false;
    },
    now
  ));
  EXPECT_EQ(read_counts[60], 1);
}

#ifdef __linux__
TEST(SunbeamProcTreeTests, LiveLinuxProcReadsCurrentPidAndParentAncestry) {
  const int self_pid = static_cast<int>(getpid());
  const int parent_pid = static_cast<int>(getppid());

  const auto self_entry = pt::read_proc_entry(self_pid);
  ASSERT_TRUE(self_entry.has_value());
  EXPECT_EQ(self_entry->pid, self_pid);
  EXPECT_EQ(self_entry->ppid, parent_pid);
  EXPECT_FALSE(self_entry->exe.empty());

  pt::proc_cache_t live_cache(500ms);
  const auto snap = live_cache.snapshot_ancestors({self_pid});
  ASSERT_TRUE(snap.by_pid.count(self_pid) > 0);
  EXPECT_EQ(snap.by_pid.at(self_pid).ppid, parent_pid);

  // Self is always its own ancestor
  EXPECT_TRUE(pt::has_ancestor_matching(self_pid, snap, [self_pid](const pt::proc_entry_t &e) {
    return e.pid == self_pid;
  }));

  // If parent_pid > 1, parent_pid is also discovered in the ancestor chain
  if (parent_pid > 1) {
    EXPECT_TRUE(live_cache.has_ancestor_matching(self_pid, [parent_pid](const pt::proc_entry_t &e) {
      return e.pid == parent_pid;
    }));
  }
}
#endif
