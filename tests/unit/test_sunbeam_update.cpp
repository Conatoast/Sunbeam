/**
 * @file tests/unit/test_sunbeam_update.cpp
 * @brief Test src/sunbeam_update.*
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <filesystem>
#include <fstream>
#include <string>

// lib includes
#include <nlohmann/json.hpp>

// local includes
#include <src/sunbeam_update.h>

namespace {
  struct temp_dir_t {
    std::filesystem::path path;

    temp_dir_t() {
      path = std::filesystem::temp_directory_path() / "sunbeam_update_test_dir";
      std::error_code ec;
      std::filesystem::remove_all(path, ec);
      std::filesystem::create_directories(path, ec);
    }

    ~temp_dir_t() {
      std::error_code ec;
      std::filesystem::remove_all(path, ec);
    }
  };

  void write_file_bytes(const std::filesystem::path &p, const std::string &data) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << data;
  }
}  // namespace

TEST(SunbeamUpdateTests, StripsDeletedSuffixFromProcSelfExe) {
  EXPECT_EQ(sunbeam::update::strip_deleted_suffix("/home/user/.local/bin/sunbeam (deleted)"), "/home/user/.local/bin/sunbeam");
  EXPECT_EQ(sunbeam::update::strip_deleted_suffix("/home/user/.local/bin/sunbeam"), "/home/user/.local/bin/sunbeam");
  EXPECT_EQ(sunbeam::update::strip_deleted_suffix(""), "");
}

TEST(SunbeamUpdateTests, ComputesSha256OfFile) {
  temp_dir_t dir;
  const auto file = dir.path / "sample.bin";
  write_file_bytes(file, "abc");
  EXPECT_EQ(
    sunbeam::update::sha256_file(file),
    "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
  );
  EXPECT_EQ(sunbeam::update::sha256_file(dir.path / "missing.bin"), "");
}

TEST(SunbeamUpdateTests, ReportsStagedOnlyWhenManifestValidAndHashDiffers) {
  temp_dir_t dir;
  sunbeam::update::testing::reset();
  sunbeam::update::testing::set_state_dir_override(dir.path);

  const auto bin = dir.path / "sunbeam";
  write_file_bytes(bin, "new-binary-contents");
  const std::string bin_sha = sunbeam::update::sha256_file(bin);
  ASSERT_EQ(bin_sha.size(), 64u);

  // Missing manifest -> not staged
  EXPECT_FALSE(sunbeam::update::check_status().staged);

  // Hash mismatch in manifest -> not staged
  nlohmann::json bad = {
    {"version", "0.1.0-beta.2"},
    {"commit", "deadbeef"},
    {"notes", "bad hash"},
    {"binaryPath", bin.string()},
    {"sha256", std::string(64, '0')},
    {"stagedAt", "2026-12-18T00:00:00Z"},
  };
  write_file_bytes(dir.path / "staged-update.json", bad.dump());
  EXPECT_FALSE(sunbeam::update::check_status().staged);

  // Valid manifest matching running hash -> not staged, running version/commit populated
  nlohmann::json good = bad;
  good["sha256"] = bin_sha;
  good["notes"] = "staged notes";
  write_file_bytes(dir.path / "staged-update.json", good.dump());
  sunbeam::update::testing::set_running_sha256(bin_sha);
  {
    const auto st = sunbeam::update::check_status();
    EXPECT_FALSE(st.staged);
    EXPECT_EQ(st.version, "0.1.0-beta.2");
    EXPECT_EQ(st.commit, "deadbeef");
  }

  // Different running hash -> staged == true
  sunbeam::update::testing::set_running_sha256(std::string(64, 'f'));
  {
    const auto st = sunbeam::update::check_status();
    EXPECT_TRUE(st.staged);
    EXPECT_EQ(st.staged_version, "0.1.0-beta.2");
    EXPECT_EQ(st.staged_commit, "deadbeef");
    EXPECT_EQ(st.staged_notes, "staged notes");
    EXPECT_EQ(st.staged_sha256, bin_sha);
  }

  sunbeam::update::testing::reset();
}

TEST(SunbeamUpdateTests, PrepareApplySetsRestartBinaryOverrideOnlyWhenVerified) {
  temp_dir_t dir;
  sunbeam::update::testing::reset();
  sunbeam::update::testing::set_state_dir_override(dir.path);
  sunbeam::update::testing::set_running_sha256(std::string(64, 'a'));

  std::string err;
  sunbeam::update::status_t st;
  EXPECT_FALSE(sunbeam::update::prepare_apply_update(err, st));
  EXPECT_FALSE(err.empty());
  EXPECT_EQ(sunbeam::update::get_restart_binary_override(), "");

  const auto bin = dir.path / "sunbeam-next";
  write_file_bytes(bin, "next-binary");
  const std::string bin_sha = sunbeam::update::sha256_file(bin);
  nlohmann::json good = {
    {"version", "0.2.0"},
    {"commit", "cafe1234"},
    {"notes", "Ready"},
    {"binaryPath", bin.string()},
    {"sha256", bin_sha},
    {"stagedAt", "2026-12-18T00:00:00Z"},
  };
  write_file_bytes(dir.path / "staged-update.json", good.dump());

  err.clear();
  EXPECT_TRUE(sunbeam::update::prepare_apply_update(err, st));
  EXPECT_TRUE(err.empty());
  EXPECT_EQ(sunbeam::update::get_restart_binary_override(), bin.string());

  sunbeam::update::testing::reset();
}
