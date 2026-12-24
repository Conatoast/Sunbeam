/**
 * @file src/sunbeam_apps_icons.cpp
 * @brief Icon PNG materialization, poster framing, and bounded discovered-icon path/bytes cache.
 */

// standard includes
#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// local includes
#include "process.h"
#include "sunbeam_apps_icons.h"
#include "sunbeam_process_util.h"
#include "sunbeam_string_utils.h"

namespace fs = std::filesystem;

namespace sunbeam::apps::icons {
  namespace {
    std::string make_safe_slug(std::string_view raw) {
      std::string out;
      out.reserve(std::min<std::size_t>(raw.size(), 48));
      for (unsigned char c : raw) {
        if (std::isalnum(c)) {
          out.push_back(static_cast<char>(std::tolower(c)));
        } else if (!out.empty() && out.back() != '_') {
          out.push_back('_');
        }
        if (out.size() >= 48) {
          break;
        }
      }
      while (!out.empty() && out.back() == '_') {
        out.pop_back();
      }
      return out.empty() ? "app" : out;
    }

    std::string fnv1a_hex8(std::string_view data) {
      std::uint32_t h = 2166136261u;
      for (unsigned char c : data) {
        h ^= c;
        h *= 16777619u;
      }
      std::ostringstream oss;
      oss << std::hex << std::setw(8) << std::setfill('0') << h;
      return oss.str();
    }

    bool read_file_bytes(const fs::path &p, std::string &out) {
      std::ifstream in(p, std::ios::binary | std::ios::ate);
      if (!in) {
        return false;
      }
      const std::streamoff size = in.tellg();
      if (size < 0 || size > 16 * 1024 * 1024) {
        return false;
      }
      out.resize(static_cast<std::size_t>(size));
      return size == 0 || static_cast<bool>(in.seekg(0).read(out.data(), size));
    }

    std::optional<std::pair<std::uint32_t, std::uint32_t>> read_png_dimensions(const fs::path &path) {
      std::ifstream in(path, std::ios::binary);
      if (!in) {
        return std::nullopt;
      }
      std::array<unsigned char, 24> header {};
      in.read(reinterpret_cast<char *>(header.data()), static_cast<std::streamsize>(header.size()));
      if (in.gcount() != static_cast<std::streamsize>(header.size())) {
        return std::nullopt;
      }
      static constexpr std::array<unsigned char, 8> kPngMagic = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
      if (!std::equal(kPngMagic.begin(), kPngMagic.end(), header.begin())) {
        return std::nullopt;
      }
      if (header[12] != 'I' || header[13] != 'H' || header[14] != 'D' || header[15] != 'R') {
        return std::nullopt;
      }
      const auto read_be32 = [&](std::size_t off) -> std::uint32_t {
        return (static_cast<std::uint32_t>(header[off]) << 24) |
               (static_cast<std::uint32_t>(header[off + 1]) << 16) |
               (static_cast<std::uint32_t>(header[off + 2]) << 8) |
               static_cast<std::uint32_t>(header[off + 3]);
      };
      const std::uint32_t w = read_be32(16);
      const std::uint32_t h = read_be32(20);
      if (w == 0 || h == 0) {
        return std::nullopt;
      }
      return std::make_pair(w, h);
    }

    bool needs_poster_framing(std::uint32_t width, std::uint32_t height) {
      return width > 0 && height > 0 &&
             static_cast<std::uint64_t>(width) * 100u > static_cast<std::uint64_t>(height) * 85u;
    }

    bool run_exec_quiet(const std::vector<std::string> &args) {
      return sunbeam::process_util::run_exec_quiet(args);
    }

    bool rasterize_svg_to_png(const fs::path &src, const fs::path &dst, int size_px) {
      std::error_code ec;
      if (dst.has_parent_path()) {
        fs::create_directories(dst.parent_path(), ec);
        if (ec) {
          return false;
        }
      }
      const std::string sz = std::to_string(size_px);
      const fs::path tmp = dst.string() + ".tmp.png";
      bool converted = run_exec_quiet({"rsvg-convert", "-w", sz, "-h", sz, "-a", "-f", "png", "-o", tmp.string(), src.string()});
      if (!converted) {
        converted = run_exec_quiet({"rsvg-convert", "-w", sz, "-h", sz, "-f", "png", "-o", tmp.string(), src.string()});
      }
      if (!converted) {
        converted = run_exec_quiet({"magick", "-background", "none", "-density", sz, src.string(), "-resize", sz + "x" + sz, tmp.string()});
      }
      if (converted && proc::check_valid_png(tmp)) {
        fs::rename(tmp, dst, ec);
        if (!ec) {
          return true;
        }
      }
      fs::remove(tmp, ec);
      return false;
    }

    bool frame_png_to_poster(const fs::path &src_png, const fs::path &dst_png, std::uint32_t src_w, std::uint32_t src_h) {
      const bool wide = static_cast<std::uint64_t>(src_w) * 100u > static_cast<std::uint64_t>(src_h) * 125u;
      const std::string box_geom = wide ? "512x380" : "352x352";
      const fs::path tmp = dst_png.string() + ".poster.tmp.png";
      const bool ok = run_exec_quiet({
        "magick",
        "-size",
        "600x800",
        "gradient:#222A37-#11151C",
        "(",
        "-size",
        "600x800",
        "-define",
        "gradient:center=432,224",
        "-define",
        "gradient:radii=460,460",
        "radial-gradient:rgba(224,139,82,0.18)-rgba(224,139,82,0.0)",
        ")",
        "-compose",
        "Over",
        "-composite",
        "(",
        src_png.string(),
        "-resize",
        box_geom,
        ")",
        "-gravity",
        "Center",
        "-geometry",
        "+0-56",
        "-compose",
        "Over",
        "-composite",
        "-define",
        "png:color-type=6",
        "PNG32:" + tmp.string(),
      });
      std::error_code ec;
      if (ok && proc::check_valid_png(tmp)) {
        const auto dims = read_png_dimensions(tmp);
        if (dims && dims->first == 600u && dims->second == 800u) {
          fs::rename(tmp, dst_png, ec);
          if (!ec) {
            return true;
          }
        }
      }
      fs::remove(tmp, ec);
      return false;
    }
  }  // namespace

  bounded_icon_cache_t::bounded_icon_cache_t(std::size_t max_entries):
      max_entries_(max_entries == 0 ? 1 : max_entries) {}

  std::size_t bounded_icon_cache_t::max_entries() const {
    return max_entries_;
  }

  std::size_t bounded_icon_cache_t::path_count() const {
    std::lock_guard lg {mutex_};
    return path_index_.size();
  }

  std::size_t bounded_icon_cache_t::bytes_count() const {
    std::lock_guard lg {mutex_};
    return bytes_index_.size();
  }

  void bounded_icon_cache_t::put_path(const std::string &key, const fs::path &path) {
    std::lock_guard lg {mutex_};
    if (auto it = path_index_.find(key); it != path_index_.end()) {
      const bool changed = (it->second->second != path);
      it->second->second = path;
      path_lru_.splice(path_lru_.end(), path_lru_, it->second);
      if (changed) {
        if (auto bit = bytes_index_.find(key); bit != bytes_index_.end()) {
          bytes_lru_.erase(bit->second);
          bytes_index_.erase(bit);
        }
      }
      return;
    }
    while (path_index_.size() >= max_entries_ && !path_lru_.empty()) {
      const std::string evicted_key = path_lru_.front().first;
      path_index_.erase(evicted_key);
      path_lru_.pop_front();
      if (auto bit = bytes_index_.find(evicted_key); bit != bytes_index_.end()) {
        bytes_lru_.erase(bit->second);
        bytes_index_.erase(bit);
      }
    }
    path_lru_.emplace_back(key, path);
    auto last = std::prev(path_lru_.end());
    path_index_.emplace(key, last);
  }

  void bounded_icon_cache_t::replace_paths(const std::vector<std::pair<std::string, fs::path>> &entries) {
    std::lock_guard lg {mutex_};
    path_lru_.clear();
    path_index_.clear();
    bytes_lru_.clear();
    bytes_index_.clear();
    for (const auto &[key, path] : entries) {
      if (path_index_.size() >= max_entries_) {
        break;
      }
      if (path_index_.contains(key)) {
        continue;
      }
      path_lru_.emplace_back(key, path);
      path_index_.emplace(key, std::prev(path_lru_.end()));
    }
  }

  std::optional<fs::path> bounded_icon_cache_t::get_path(std::string_view key) {
    std::lock_guard lg {mutex_};
    auto it = path_index_.find(std::string(key));
    if (it == path_index_.end()) {
      return std::nullopt;
    }
    path_lru_.splice(path_lru_.end(), path_lru_, it->second);
    return it->second->second;
  }

  void bounded_icon_cache_t::put_bytes(
    const std::string &key,
    const fs::path &source_path,
    std::string bytes,
    std::string content_type
  ) {
    std::lock_guard lg {mutex_};
    cached_icon_bytes_t val {
      .source_path = source_path,
      .bytes = std::move(bytes),
      .content_type = std::move(content_type),
    };
    if (auto it = bytes_index_.find(key); it != bytes_index_.end()) {
      it->second->second = std::move(val);
      bytes_lru_.splice(bytes_lru_.end(), bytes_lru_, it->second);
      return;
    }
    while (bytes_index_.size() >= max_entries_ && !bytes_lru_.empty()) {
      bytes_index_.erase(bytes_lru_.front().first);
      bytes_lru_.pop_front();
    }
    bytes_lru_.emplace_back(key, std::move(val));
    bytes_index_.emplace(key, std::prev(bytes_lru_.end()));
  }

  bool bounded_icon_cache_t::get_bytes(
    std::string_view key,
    const fs::path &expected_source_path,
    std::string &out_bytes,
    std::string &out_content_type
  ) {
    std::lock_guard lg {mutex_};
    auto it = bytes_index_.find(std::string(key));
    if (it == bytes_index_.end()) {
      return false;
    }
    if (it->second->second.source_path != expected_source_path) {
      bytes_lru_.erase(it->second);
      bytes_index_.erase(it);
      return false;
    }
    bytes_lru_.splice(bytes_lru_.end(), bytes_lru_, it->second);
    out_bytes = it->second->second.bytes;
    out_content_type = it->second->second.content_type;
    return true;
  }

  void bounded_icon_cache_t::clear() {
    std::lock_guard lg {mutex_};
    path_lru_.clear();
    path_index_.clear();
    bytes_lru_.clear();
    bytes_index_.clear();
  }

  bounded_icon_cache_t &global_icon_cache() {
    static bounded_icon_cache_t instance(k_default_max_cache_entries);
    return instance;
  }

  std::optional<fs::path> materialize_icon_to_png(
    const fs::path &src,
    const fs::path &covers_dir,
    std::string_view slug
  ) {
    std::error_code ec;
    if (!fs::is_regular_file(src, ec)) {
      return std::nullopt;
    }
    fs::create_directories(covers_dir, ec);
    if (ec) {
      return std::nullopt;
    }

    const fs::path dst = covers_dir / (make_safe_slug(slug) + "_" + fnv1a_hex8(src.string()) + ".png");
    fs::path working_png;
    fs::path raw_tmp;

    if (proc::check_valid_png(src)) {
      working_png = src;
    } else {
      const std::string ext = sunbeam::string_utils::to_lower_ascii(src.extension().string());
      raw_tmp = dst.string() + ".raw.tmp.png";
      bool converted = false;
      if (ext == ".jpg" || ext == ".jpeg" || ext == ".webp") {
        converted = run_exec_quiet({"magick", src.string(), "-resize", "600x900>", raw_tmp.string()});
        if (!converted) {
          converted = run_exec_quiet({"ffmpeg", "-y", "-loglevel", "error", "-i", src.string(), raw_tmp.string()});
        }
      } else if (ext == ".svg" || ext == ".svgz") {
        converted = rasterize_svg_to_png(src, raw_tmp, 384);
      } else {
        return std::nullopt;
      }

      if (!converted || !proc::check_valid_png(raw_tmp)) {
        fs::remove(raw_tmp, ec);
        return std::nullopt;
      }
      working_png = raw_tmp;
    }

    if (const auto dims = read_png_dimensions(working_png); dims && needs_poster_framing(dims->first, dims->second)) {
      if (frame_png_to_poster(working_png, dst, dims->first, dims->second)) {
        if (!raw_tmp.empty()) {
          fs::remove(raw_tmp, ec);
        }
        return dst;
      }
    }

    if (!raw_tmp.empty()) {
      fs::rename(raw_tmp, dst, ec);
      if (ec) {
        ec.clear();
        fs::copy_file(raw_tmp, dst, fs::copy_options::overwrite_existing, ec);
        fs::remove(raw_tmp);
      }
    } else if (src != dst) {
      const fs::path copy_tmp = dst.string() + ".copy.tmp.png";
      fs::copy_file(src, copy_tmp, fs::copy_options::overwrite_existing, ec);
      if (!ec && proc::check_valid_png(copy_tmp)) {
        fs::rename(copy_tmp, dst, ec);
      } else {
        fs::remove(copy_tmp, ec);
        return std::nullopt;
      }
    }

    if (!ec && proc::check_valid_png(dst)) {
      return dst;
    }
    fs::remove(dst, ec);
    return std::nullopt;
  }

  bool read_icon_bytes_for_path(
    std::string_view key,
    const fs::path &src,
    std::string &out_bytes,
    std::string &out_content_type,
    bounded_icon_cache_t *cache
  ) {
    out_bytes.clear();
    out_content_type.clear();
    if (cache && cache->get_bytes(key, src, out_bytes, out_content_type)) {
      return true;
    }

    const std::string ext = sunbeam::string_utils::to_lower_ascii(src.extension().string());
    bool ok = false;

    if (ext == ".png") {
      out_content_type = "image/png";
      ok = read_file_bytes(src, out_bytes);
    } else if (ext == ".jpg" || ext == ".jpeg") {
      out_content_type = "image/jpeg";
      ok = read_file_bytes(src, out_bytes);
    } else if (ext == ".webp") {
      out_content_type = "image/webp";
      ok = read_file_bytes(src, out_bytes);
    } else if (ext == ".svg" || ext == ".svgz") {
      std::error_code ec;
      const fs::path cache_dir = fs::temp_directory_path(ec) / "sunbeam_icon_preview_cache";
      fs::create_directories(cache_dir, ec);
      const fs::path expected = cache_dir / (make_safe_slug(key) + "_" + fnv1a_hex8(src.string()) + ".png");
      if (proc::check_valid_png(expected) || rasterize_svg_to_png(src, expected, 256)) {
        out_content_type = "image/png";
        ok = read_file_bytes(expected, out_bytes);
      }
    }

    if (ok && cache) {
      cache->put_bytes(std::string(key), src, out_bytes, out_content_type);
    }
    return ok;
  }
}  // namespace sunbeam::apps::icons
