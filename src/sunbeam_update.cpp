/**
 * @file src/sunbeam_update.cpp
 * @brief Host-side staged update verification, status reporting, and restart override.
 */

// standard includes
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>

// lib includes
#include <nlohmann/json.hpp>
#include <openssl/evp.h>

// platform includes
#ifdef __linux__
  #include <unistd.h>
#elif defined(_WIN32)
  #include <process.h>
  #include <windows.h>
#endif

// local includes
#include "logging.h"
#include "project_version.h"
#include "sunbeam_state_store.h"
#include "sunbeam_update.h"
#include "sunbeam_version.h"

namespace sunbeam::update {
  namespace {
    struct file_fingerprint_t {
      std::filesystem::path path;
      std::uintmax_t size = 0;
      std::filesystem::file_time_type mtime {};
      bool exists = false;

      bool operator==(const file_fingerprint_t &other) const = default;
    };

    file_fingerprint_t stat_file(const std::filesystem::path &path) {
      file_fingerprint_t fp;
      fp.path = path;
      std::error_code ec;
      if (path.empty() || !std::filesystem::is_regular_file(path, ec)) {
        return fp;
      }
      fp.size = std::filesystem::file_size(path, ec);
      if (ec) {
        return {};
      }
      fp.mtime = std::filesystem::last_write_time(path, ec);
      if (ec) {
        return {};
      }
      fp.exists = true;
      return fp;
    }

    struct status_cache_t {
      bool valid = false;
      file_fingerprint_t manifest_fp;
      file_fingerprint_t binary_fp;
      std::string running_sha;
      status_t status;
    };

    struct update_state_t {
      std::mutex mutex;
      bool initialized = false;
      std::string boot_id;
      std::string running_sha256;
      std::string restart_binary_override;
      status_cache_t cache;
#ifdef SUNSHINE_TESTS
      std::filesystem::path state_dir_override;
      std::atomic<std::uint64_t> sha256_calls {0};
#endif
    };

    update_state_t &state() {
      static update_state_t instance;
      return instance;
    }

    std::string to_lower_ascii(std::string s) {
      std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
      });
      return s;
    }

    std::filesystem::path current_exe_path() {
#ifdef __linux__
      std::array<char, 4096> buf {};
      const ssize_t len = readlink("/proc/self/exe", buf.data(), buf.size() - 1);
      if (len > 0) {
        return std::filesystem::path(strip_deleted_suffix(std::string_view {buf.data(), static_cast<std::size_t>(len)}));
      }
#elif defined(_WIN32)
      std::array<wchar_t, 4096> buf {};
      const DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
      if (len > 0 && len < buf.size()) {
        return std::filesystem::path(std::wstring_view {buf.data(), len});
      }
#endif
      return {};
    }

    std::string generate_boot_id() {
#ifdef _WIN32
      const auto pid = static_cast<long long>(_getpid());
#else
      const auto pid = static_cast<long long>(getpid());
#endif
      const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::system_clock::now().time_since_epoch()
      )
                        .count();
      return std::to_string(pid) + "-" + std::to_string(ms);
    }

    std::string json_string(const nlohmann::json &obj, const char *key) {
      auto it = obj.find(key);
      if (it == obj.end() || !it->is_string()) {
        return {};
      }
      return it->get<std::string>();
    }
  }  // namespace

  std::string strip_deleted_suffix(std::string_view path) {
    constexpr std::string_view suffix {" (deleted)"};
    if (path.size() >= suffix.size() && path.compare(path.size() - suffix.size(), suffix.size(), suffix) == 0) {
      return std::string {path.substr(0, path.size() - suffix.size())};
    }
    return std::string {path};
  }

  std::string sha256_file(const std::filesystem::path &path) {
#ifdef SUNSHINE_TESTS
    state().sha256_calls.fetch_add(1, std::memory_order_relaxed);
#endif
    std::error_code ec;
    if (path.empty() || !std::filesystem::is_regular_file(path, ec)) {
      return {};
    }

    std::ifstream in(path, std::ios::binary);
    if (!in) {
      return {};
    }

    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    if (!ctx) {
      return {};
    }
    if (EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) != 1) {
      EVP_MD_CTX_free(ctx);
      return {};
    }

    std::array<char, 65536> buf {};
    while (in.good()) {
      in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
      const std::streamsize got = in.gcount();
      if (got > 0 && EVP_DigestUpdate(ctx, buf.data(), static_cast<std::size_t>(got)) != 1) {
        EVP_MD_CTX_free(ctx);
        return {};
      }
    }
    if (in.bad()) {
      EVP_MD_CTX_free(ctx);
      return {};
    }

    std::array<unsigned char, EVP_MAX_MD_SIZE> digest {};
    unsigned int digest_len = 0;
    if (EVP_DigestFinal_ex(ctx, digest.data(), &digest_len) != 1) {
      EVP_MD_CTX_free(ctx);
      return {};
    }
    EVP_MD_CTX_free(ctx);

    std::ostringstream oss;
    oss << std::hex << std::setfill('0');
    for (unsigned int i = 0; i < digest_len; ++i) {
      oss << std::setw(2) << static_cast<unsigned int>(digest[i]);
    }
    return oss.str();
  }

  std::filesystem::path state_dir() {
#ifdef SUNSHINE_TESTS
    {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      if (!st.state_dir_override.empty()) {
        return st.state_dir_override;
      }
    }
#endif
    return sunbeam::state_store::state_dir(true);
  }

  std::string running_version() {
#ifdef SUNBEAM_VERSION
    return SUNBEAM_VERSION;
#elif defined(PROJECT_VERSION)
    return PROJECT_VERSION;
#else
    return "dev";
#endif
  }

  void init() {
    auto &st = state();
    std::string boot_id;
    std::string sha;
    {
      std::lock_guard lg {st.mutex};
      if (st.initialized) {
        return;
      }
    }
    boot_id = generate_boot_id();
    const auto exe = current_exe_path();
    if (!exe.empty()) {
      sha = sha256_file(exe);
    }
    std::lock_guard lg {st.mutex};
    if (!st.initialized) {
      st.boot_id = std::move(boot_id);
      if (st.running_sha256.empty()) {
        st.running_sha256 = std::move(sha);
      }
      st.initialized = true;
    }
  }

  status_t check_status() {
    init();

    status_t out;
    std::string running_sha;
    {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      out.boot_id = st.boot_id;
      running_sha = to_lower_ascii(st.running_sha256);
    }
    out.version = running_version();

    const std::filesystem::path manifest_path = state_dir() / "staged-update.json";
    const file_fingerprint_t manifest_fp = stat_file(manifest_path);

    {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      if (st.cache.valid && st.cache.running_sha == running_sha && st.cache.manifest_fp == manifest_fp) {
        if (!manifest_fp.exists) {
          return st.cache.status;
        }
        const file_fingerprint_t current_bin_fp = stat_file(st.cache.binary_fp.path);
        if (current_bin_fp == st.cache.binary_fp) {
          return st.cache.status;
        }
      }
    }

    auto store_cache = [&](const file_fingerprint_t &bin_fp, const status_t &result) {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      st.cache.valid = true;
      st.cache.manifest_fp = manifest_fp;
      st.cache.binary_fp = bin_fp;
      st.cache.running_sha = running_sha;
      st.cache.status = result;
    };

    if (!manifest_fp.exists) {
      store_cache({}, out);
      return out;
    }

    std::ifstream in(manifest_path);
    if (!in) {
      return out;
    }
    const nlohmann::json manifest = nlohmann::json::parse(in, nullptr, false);
    if (manifest.is_discarded() || !manifest.is_object()) {
      store_cache({}, out);
      return out;
    }

    const std::string binary_path = json_string(manifest, "binaryPath");
    const std::string manifest_sha = to_lower_ascii(json_string(manifest, "sha256"));
    if (binary_path.empty() || manifest_sha.size() != 64) {
      store_cache({}, out);
      return out;
    }

    const file_fingerprint_t bin_fp = stat_file(std::filesystem::path(binary_path));
    if (!bin_fp.exists) {
      store_cache(bin_fp, out);
      return out;
    }

    const std::string actual_sha = to_lower_ascii(sha256_file(bin_fp.path));
    if (actual_sha.empty() || actual_sha != manifest_sha) {
      store_cache(bin_fp, out);
      return out;
    }

    const std::string m_version = json_string(manifest, "version");
    const std::string m_commit = json_string(manifest, "commit");

    if (!running_sha.empty() && actual_sha == running_sha) {
      out.staged = false;
      if (!m_version.empty()) {
        out.version = m_version;
      }
      if (!m_commit.empty()) {
        out.commit = m_commit;
      }
      store_cache(bin_fp, out);
      return out;
    }

    out.staged = true;
    out.staged_version = m_version;
    out.staged_commit = m_commit;
    out.staged_notes = json_string(manifest, "notes");
    out.staged_sha256 = manifest_sha;
    out.staged_at = json_string(manifest, "stagedAt");
    out.staged_binary_path = binary_path;
    store_cache(bin_fp, out);
    return out;
  }

  std::string status_json() {
    const status_t st = check_status();
    nlohmann::json j = {
      {"sunbeam", true},
      {"version", st.version},
      {"commit", st.commit},
      {"bootId", st.boot_id},
      {"staged", st.staged},
      {"stagedVersion", st.staged_version},
      {"stagedCommit", st.staged_commit},
      {"stagedNotes", st.staged_notes},
      {"stagedSha256", st.staged_sha256},
      {"stagedAt", st.staged_at},
    };
    return j.dump();
  }

  bool prepare_apply_update(std::string &out_error, status_t &out_status) {
    out_status = check_status();
    if (!out_status.staged || out_status.staged_binary_path.empty()) {
      out_error = "No verified staged update available";
      return false;
    }
    auto &st = state();
    std::lock_guard lg {st.mutex};
    st.restart_binary_override = out_status.staged_binary_path;
    return true;
  }

  std::string get_restart_binary_override() {
    auto &st = state();
    std::lock_guard lg {st.mutex};
    return st.restart_binary_override;
  }

#ifdef SUNSHINE_TESTS
  namespace testing {
    void set_running_sha256(std::string sha256) {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      st.running_sha256 = std::move(sha256);
      st.cache = {};
    }

    void set_state_dir_override(std::filesystem::path dir) {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      st.state_dir_override = std::move(dir);
      st.cache = {};
    }

    std::uint64_t sha256_call_count() {
      return state().sha256_calls.load(std::memory_order_relaxed);
    }

    void reset() {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      st.initialized = false;
      st.boot_id.clear();
      st.running_sha256.clear();
      st.restart_binary_override.clear();
      st.cache = {};
      st.state_dir_override.clear();
      st.sha256_calls.store(0, std::memory_order_relaxed);
    }
  }  // namespace testing
#endif
}  // namespace sunbeam::update
