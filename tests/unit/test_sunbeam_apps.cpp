/**
 * @file tests/unit/test_sunbeam_apps.cpp
 * @brief Test src/sunbeam_apps.*
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <utility>

// lib includes
#include <nlohmann/json.hpp>

// local includes
#include <src/process.h>
#include <src/sunbeam_apps.h>
#include <src/sunbeam_apps_icons.h>
#include <src/sunbeam_apps_store.h>

namespace fs = std::filesystem;

namespace {
  struct temp_dir_t {
    fs::path path;

    explicit temp_dir_t(const std::string &tag) {
      const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
      path = fs::temp_directory_path() / ("sunbeam_apps_test_" + tag + "_" + std::to_string(stamp));
      fs::create_directories(path);
    }

    ~temp_dir_t() {
      std::error_code ec;
      fs::remove_all(path, ec);
    }
  };

  void write_text_file(const fs::path &p, const std::string &content) {
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary);
    out << content;
  }

  void write_tiny_png(const fs::path &p) {
    // Valid 1x1 transparent PNG
    static constexpr std::array<unsigned char, 67> kPng = {
      0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A,
      0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52,
      0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
      0x08, 0x06, 0x00, 0x00, 0x00, 0x1F, 0x15, 0xC4,
      0x89, 0x00, 0x00, 0x00, 0x0A, 0x49, 0x44, 0x41,
      0x54, 0x78, 0x9C, 0x63, 0x00, 0x01, 0x00, 0x00,
      0x05, 0x00, 0x01, 0x0D, 0x0A, 0x2D, 0xB4, 0x00,
      0x00, 0x00, 0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE,
      0x42, 0x60, 0x82,
    };
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary);
    out.write(reinterpret_cast<const char *>(kPng.data()), static_cast<std::streamsize>(kPng.size()));
  }

  std::optional<std::pair<std::uint32_t, std::uint32_t>> read_png_dims_from_bytes(const char *data, std::size_t size) {
    if (size < 24) {
      return std::nullopt;
    }
    const auto *b = reinterpret_cast<const unsigned char *>(data);
    const auto read_be32 = [&](std::size_t off) -> std::uint32_t {
      return (static_cast<std::uint32_t>(b[off]) << 24) |
             (static_cast<std::uint32_t>(b[off + 1]) << 16) |
             (static_cast<std::uint32_t>(b[off + 2]) << 8) |
             static_cast<std::uint32_t>(b[off + 3]);
    };
    return std::make_pair(read_be32(16), read_be32(20));
  }

  std::optional<std::pair<std::uint32_t, std::uint32_t>> read_png_dims_for_test(const fs::path &p) {
    std::ifstream in(p, std::ios::binary);
    std::array<char, 24> buf {};
    in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
    return read_png_dims_from_bytes(buf.data(), static_cast<std::size_t>(in.gcount()));
  }

  bool has_magick_cli() {
    return std::system("command -v magick >/dev/null 2>&1") == 0;
  }
}  // namespace

TEST(SunbeamAppsTests, ListNormalizesLegacyTypesAndAddsIndexes) {
  temp_dir_t tmp("list");
  const fs::path apps_file = tmp.path / "apps.json";
  write_text_file(apps_file, R"json({
    "env": {"PATH": "$(PATH)"},
    "apps": [
      {
        "name": "LegacyApp",
        "auto-detach": "false",
        "wait-all": "true",
        "exit-timeout": "9",
        "prep-cmd": [{"do": "echo hi", "undo": "echo bye", "elevated": "true"}]
      }
    ]
  })json");

  const auto json = nlohmann::json::parse(sunbeam::apps::list_apps_json(apps_file.string()));
  EXPECT_TRUE(json.at("sunbeam").get<bool>());
  EXPECT_TRUE(json.at("canDiscover").get<bool>());
  EXPECT_TRUE(json.at("canWrite").get<bool>());
  EXPECT_TRUE(json.at("canCloseAppOnQuit").get<bool>());
  ASSERT_EQ(json.at("apps").size(), 1u);

  const auto &app = json.at("apps")[0];
  EXPECT_EQ(app.at("index").get<int>(), 0);
  EXPECT_EQ(app.at("name").get<std::string>(), "LegacyApp");
  EXPECT_FALSE(app.at("auto-detach").get<bool>());
  EXPECT_TRUE(app.at("wait-all").get<bool>());
  EXPECT_EQ(app.at("exit-timeout").get<int>(), 9);
  EXPECT_TRUE(app.at("prep-cmd")[0].at("elevated").get<bool>());
}

TEST(SunbeamAppsTests, SaveAddsSortsUpdatesAndStripsEmptyFields) {
  temp_dir_t tmp("save");
  const fs::path apps_file = tmp.path / "apps.json";
  write_text_file(apps_file, R"({"env":{"FOO":"BAR"},"apps":[{"name":"Zebra"}]})");

  std::string out_json;
  std::string err;
  ASSERT_TRUE(sunbeam::apps::save_app_json(
    R"({
      "name": "  Alpha  ",
      "index": -1,
      "cmd": "   ",
      "detached": ["setsid app", "  "],
      "prep-cmd": [{"do": "", "undo": ""}],
      "image-path": "",
      "auto-detach": false
    })",
    out_json,
    err,
    apps_file.string(),
    false
  )) << err;

  const auto parsed = nlohmann::json::parse(out_json);
  ASSERT_EQ(parsed.at("apps").size(), 2u);
  EXPECT_EQ(parsed.at("apps")[0].at("name").get<std::string>(), "Alpha");
  EXPECT_EQ(parsed.at("apps")[1].at("name").get<std::string>(), "Zebra");
  EXPECT_FALSE(parsed.at("apps")[0].contains("cmd"));
  EXPECT_FALSE(parsed.at("apps")[0].contains("prep-cmd"));
  EXPECT_FALSE(parsed.at("apps")[0].contains("image-path"));
  EXPECT_FALSE(parsed.at("apps")[0].at("auto-detach").get<bool>());
  ASSERT_EQ(parsed.at("apps")[0].at("detached").size(), 1u);

  // Update index 0 in place
  ASSERT_TRUE(sunbeam::apps::save_app_json(
    R"({"name":"Beta","index":0,"cmd":"/usr/bin/beta"})",
    out_json,
    err,
    apps_file.string(),
    false
  )) << err;

  const auto updated = nlohmann::json::parse(out_json);
  ASSERT_EQ(updated.at("apps").size(), 2u);
  EXPECT_EQ(updated.at("apps")[0].at("name").get<std::string>(), "Beta");
  EXPECT_EQ(updated.at("apps")[0].at("cmd").get<std::string>(), "/usr/bin/beta");

  // Preserve env in apps.json
  std::ifstream in(apps_file);
  nlohmann::json on_disk;
  in >> on_disk;
  EXPECT_EQ(on_disk.at("env").at("FOO").get<std::string>(), "BAR");
}

TEST(SunbeamAppsTests, SaveRejectsInvalidJsonAndMissingName) {
  temp_dir_t tmp("invalid");
  const fs::path apps_file = tmp.path / "apps.json";
  std::string out_json;
  std::string err;

  EXPECT_FALSE(sunbeam::apps::save_app_json("{bad", out_json, err, apps_file.string(), false));
  EXPECT_FALSE(err.empty());

  EXPECT_FALSE(sunbeam::apps::save_app_json(R"({"index":-1})", out_json, err, apps_file.string(), false));
  EXPECT_FALSE(sunbeam::apps::save_app_json(R"({"name":"   ","index":-1})", out_json, err, apps_file.string(), false));
  EXPECT_FALSE(sunbeam::apps::save_app_json(R"({"name":"Ok","index":5})", out_json, err, apps_file.string(), false));
}

TEST(SunbeamAppsTests, DeleteRemovesEntryAndRejectsOutOfRange) {
  temp_dir_t tmp("delete");
  const fs::path apps_file = tmp.path / "apps.json";
  write_text_file(apps_file, R"({"env":{},"apps":[{"name":"One"},{"name":"Two"}]})");

  std::string out_json;
  std::string err;
  EXPECT_EQ(
    sunbeam::apps::delete_app_by_index(9, false, out_json, err, apps_file.string(), false),
    sunbeam::apps::delete_status_t::not_found
  );
  EXPECT_EQ(
    sunbeam::apps::delete_app_by_index(0, false, out_json, err, apps_file.string(), false),
    sunbeam::apps::delete_status_t::ok
  );
  const auto parsed = nlohmann::json::parse(out_json);
  ASSERT_EQ(parsed.at("apps").size(), 1u);
  EXPECT_EQ(parsed.at("apps")[0].at("name").get<std::string>(), "Two");
}

TEST(SunbeamAppsTests, DiscoverParsesDesktopEntriesStripsExecCodesAndResolvesPngIcon) {
  sunbeam::apps::testing::clear_discover_cache();
  temp_dir_t tmp("desktop");
  const fs::path desktop_dir = tmp.path / "applications";
  const fs::path icon_dir = tmp.path / "icons";

  write_tiny_png(icon_dir / "hicolor/256x256/apps/myapp.png");
  write_text_file(desktop_dir / "myapp.desktop", R"([Desktop Entry]
Type=Application
Name=My Test App
Exec=/usr/bin/myapp %U --flag %%ok
Icon=myapp

[Desktop Action NewWindow]
Name=Ignored Action Name
Exec=/usr/bin/ignored
)");
  write_text_file(desktop_dir / "hidden.desktop", R"([Desktop Entry]
Type=Application
Name=Hidden App
Exec=/usr/bin/hidden
NoDisplay=true
)");

  sunbeam::apps::discover_options_t opts;
  opts.desktop_dirs = {desktop_dir};
  opts.icon_dirs = {icon_dir};
  opts.steam_roots = {tmp.path / "no_steam"};
  opts.include_presets = false;

  const auto json = nlohmann::json::parse(sunbeam::apps::discover_apps_json(opts));
  ASSERT_EQ(json.at("items").size(), 1u);
  const auto &item = json.at("items")[0];
  EXPECT_EQ(item.at("key").get<std::string>(), "desktop:myapp");
  EXPECT_EQ(item.at("category").get<std::string>(), "desktop");
  EXPECT_EQ(item.at("name").get<std::string>(), "My Test App");
  EXPECT_TRUE(item.at("hasIcon").get<bool>());
  EXPECT_EQ(item.at("detached")[0].get<std::string>(), "setsid /usr/bin/myapp --flag %ok");

  std::string bytes;
  std::string ct;
  ASSERT_TRUE(sunbeam::apps::read_discovered_icon_bytes("desktop:myapp", bytes, ct));
  EXPECT_EQ(ct, "image/png");
  EXPECT_EQ(bytes.size(), 67u);
}

TEST(SunbeamAppsTests, DiscoverParsesSteamLibraryAndFiltersRuntimes) {
  sunbeam::apps::testing::clear_discover_cache();
  temp_dir_t tmp("steam");
  const fs::path steam_root = tmp.path / "Steam";
  const fs::path lib2 = tmp.path / "SteamLib2";
  write_text_file(steam_root / "steamapps/libraryfolders.vdf",
    "\"libraryfolders\"\n{\n  \"0\"\n  {\n    \"path\" \"" + steam_root.generic_string() + "\"\n  }\n"
    "  \"1\"\n  {\n    \"path\" \"" + lib2.generic_string() + "\"\n  }\n}\n");

  write_text_file(steam_root / "steamapps/appmanifest_1493710.acf",
    "\"AppState\"\n{\n  \"appid\" \"1493710\"\n  \"name\" \"Proton Experimental\"\n}\n");
  write_text_file(steam_root / "steamapps/appmanifest_1070560.acf",
    "\"AppState\"\n{\n  \"appid\" \"1070560\"\n  \"name\" \"Steam Linux Runtime 1.0\"\n}\n");
  write_text_file(lib2 / "steamapps/appmanifest_2379780.acf",
    "\"AppState\"\n{\n  \"appid\" \"2379780\"\n  \"name\" \"Balatro\"\n}\n");
  write_tiny_png(steam_root / "appcache/librarycache/2379780/library_600x900.png");

  sunbeam::apps::discover_options_t opts;
  opts.desktop_dirs = {tmp.path / "no_desktop"};
  opts.icon_dirs = {tmp.path / "no_icons"};
  opts.steam_roots = {steam_root};
  opts.include_presets = false;

  const auto json = nlohmann::json::parse(sunbeam::apps::discover_apps_json(opts));
  ASSERT_EQ(json.at("items").size(), 1u);
  const auto &item = json.at("items")[0];
  EXPECT_EQ(item.at("key").get<std::string>(), "steam:2379780");
  EXPECT_EQ(item.at("category").get<std::string>(), "steam");
  EXPECT_EQ(item.at("name").get<std::string>(), "Balatro");
  EXPECT_TRUE(item.at("hasIcon").get<bool>());
  EXPECT_EQ(item.at("detached")[0].get<std::string>(), "setsid steam steam://rungameid/2379780");
}

TEST(SunbeamAppsTests, SaveMaterializesDiscoveredPngIconIntoCoversDir) {
  sunbeam::apps::testing::clear_discover_cache();
  temp_dir_t tmp("materialize");
  const fs::path apps_file = tmp.path / "apps.json";
  const fs::path desktop_dir = tmp.path / "applications";
  const fs::path icon_dir = tmp.path / "icons";

  write_tiny_png(icon_dir / "hicolor/128x128/apps/coolapp.png");
  write_text_file(desktop_dir / "coolapp.desktop", R"([Desktop Entry]
Type=Application
Name=Cool App
Exec=/usr/bin/coolapp
Icon=coolapp
)");

  sunbeam::apps::discover_options_t opts;
  opts.desktop_dirs = {desktop_dir};
  opts.icon_dirs = {icon_dir};
  opts.steam_roots = {tmp.path / "no_steam"};
  opts.include_presets = false;
  (void) sunbeam::apps::discover_apps_json(opts);

  std::string out_json;
  std::string err;
  ASSERT_TRUE(sunbeam::apps::save_app_json(
    R"({"name":"Cool App","index":-1,"detached":["setsid /usr/bin/coolapp"],"discover-key":"desktop:coolapp"})",
    out_json,
    err,
    apps_file.string(),
    false
  )) << err;

  const auto parsed = nlohmann::json::parse(out_json);
  ASSERT_EQ(parsed.at("apps").size(), 1u);
  ASSERT_TRUE(parsed.at("apps")[0].contains("image-path"));
  const fs::path saved_img(parsed.at("apps")[0].at("image-path").get<std::string>());
  EXPECT_EQ(saved_img.extension().string(), ".png");
  EXPECT_TRUE(fs::is_regular_file(saved_img));
  EXPECT_TRUE(proc::check_valid_png(saved_img));
  EXPECT_FALSE(parsed.at("apps")[0].contains("discover-key"));
}

TEST(SunbeamAppsTests, PreservesIsolatedFlagAndIncludesIsolatedPreset) {
  sunbeam::apps::testing::clear_discover_cache();
  temp_dir_t tmp("isolated");
  const fs::path apps_file = tmp.path / "apps.json";

  std::string out_json;
  std::string err;
  ASSERT_TRUE(sunbeam::apps::save_app_json(
    R"({"name":"Isolated Desktop","index":-1,"image-path":"desktop.png","sunbeam-isolated":true})",
    out_json,
    err,
    apps_file.string(),
    false
  )) << err;
  const auto parsed = nlohmann::json::parse(out_json);
  ASSERT_EQ(parsed.at("apps").size(), 1u);
  EXPECT_TRUE(parsed.at("apps")[0].at("sunbeam-isolated").get<bool>());

  sunbeam::apps::discover_options_t opts;
  opts.desktop_dirs = {tmp.path / "none_d"};
  opts.icon_dirs = {tmp.path / "none_i"};
  opts.steam_roots = {tmp.path / "none_s"};
  opts.include_presets = true;
  const auto disc = nlohmann::json::parse(sunbeam::apps::discover_apps_json(opts));
  bool found_isolated = false;
  for (const auto &item : disc.at("items")) {
    if (item.at("key").get<std::string>() == "preset:isolated-desktop") {
      found_isolated = item.value("sunbeam-isolated", false);
    }
  }
  EXPECT_TRUE(found_isolated);
}

TEST(SunbeamAppsTests, MaterializeFramesSquarePngIntoPortraitPoster) {
  temp_dir_t tmp("frame_square");
  const fs::path src = tmp.path / "square.png";
  const fs::path covers = tmp.path / "covers";
  write_tiny_png(src);

  const auto out = sunbeam::apps::materialize_icon_to_png(src, covers, "Square App");
  ASSERT_TRUE(out.has_value());
  EXPECT_TRUE(proc::check_valid_png(*out));

  if (has_magick_cli()) {
    const auto dims = read_png_dims_for_test(*out);
    ASSERT_TRUE(dims.has_value());
    EXPECT_EQ(dims->first, 600u);
    EXPECT_EQ(dims->second, 800u);
  }
}

TEST(SunbeamAppsTests, MaterializePreservesPortraitCoverAspect) {
  if (!has_magick_cli()) {
    GTEST_SKIP() << "magick CLI not available";
  }
  temp_dir_t tmp("keep_portrait");
  const fs::path src = tmp.path / "portrait.png";
  const fs::path covers = tmp.path / "covers";
  const std::string cmd = "magick -size 20x30 xc:#335577 PNG32:" + src.string();
  ASSERT_EQ(std::system(cmd.c_str()), 0);
  ASSERT_TRUE(proc::check_valid_png(src));

  const auto out = sunbeam::apps::materialize_icon_to_png(src, covers, "Portrait Game");
  ASSERT_TRUE(out.has_value());
  const auto dims = read_png_dims_for_test(*out);
  ASSERT_TRUE(dims.has_value());
  EXPECT_EQ(dims->first, 20u);
  EXPECT_EQ(dims->second, 30u);
}

TEST(SunbeamAppsTests, DiscoverSvgPreviewStaysSquareWhileMaterializeFramesPoster) {
#ifdef _WIN32
  GTEST_SKIP() << "SVG rasterization via rsvg-convert/magick is Linux-only";
#endif
  sunbeam::apps::testing::clear_discover_cache();
  temp_dir_t tmp("svg_preview");
  const fs::path desktop_dir = tmp.path / "applications";
  const fs::path icon_dir = tmp.path / "icons";
  const fs::path covers = tmp.path / "covers";
  const fs::path svg_path = icon_dir / "hicolor/scalable/apps/svgtest.svg";

  write_text_file(svg_path, R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="48" height="48" viewBox="0 0 24 24">
  <rect x="2" y="2" width="20" height="20" rx="4" fill="#ff9933"/>
</svg>
)svg");
  write_text_file(desktop_dir / "svgtest.desktop", R"([Desktop Entry]
Type=Application
Name=SVG Test
Exec=/usr/bin/svgtest
Icon=svgtest
)");

  sunbeam::apps::discover_options_t opts;
  opts.desktop_dirs = {desktop_dir};
  opts.icon_dirs = {icon_dir};
  opts.steam_roots = {tmp.path / "no_steam"};
  opts.include_presets = false;
  (void) sunbeam::apps::discover_apps_json(opts);

  std::string bytes;
  std::string ct;
  ASSERT_TRUE(sunbeam::apps::read_discovered_icon_bytes("desktop:svgtest", bytes, ct));
  EXPECT_EQ(ct, "image/png");
  const auto preview_dims = read_png_dims_from_bytes(bytes.data(), bytes.size());
  ASSERT_TRUE(preview_dims.has_value());
  EXPECT_EQ(preview_dims->first, preview_dims->second);

  const auto materialized = sunbeam::apps::materialize_icon_to_png(svg_path, covers, "SVG Test");
  ASSERT_TRUE(materialized.has_value());
  if (has_magick_cli()) {
    const auto poster_dims = read_png_dims_for_test(*materialized);
    ASSERT_TRUE(poster_dims.has_value());
    EXPECT_EQ(poster_dims->first, 600u);
    EXPECT_EQ(poster_dims->second, 800u);
  }
}

TEST(SunbeamAppsTests, BoundedIconCacheEvictsOldestPathsAndBytes) {
  sunbeam::apps::icons::bounded_icon_cache_t cache(3);
  EXPECT_EQ(cache.max_entries(), 3u);

  cache.put_path("k1", "/tmp/i1.png");
  cache.put_path("k2", "/tmp/i2.png");
  cache.put_path("k3", "/tmp/i3.png");
  EXPECT_EQ(cache.path_count(), 3u);

  // Touch k1 so k2 becomes the oldest entry.
  ASSERT_TRUE(cache.get_path("k1").has_value());
  EXPECT_EQ(*cache.get_path("k1"), fs::path("/tmp/i1.png"));

  // Inserting k4 must evict k2 and keep size capped at 3.
  cache.put_path("k4", "/tmp/i4.png");
  EXPECT_EQ(cache.path_count(), 3u);
  EXPECT_FALSE(cache.get_path("k2").has_value());
  EXPECT_TRUE(cache.get_path("k1").has_value());
  EXPECT_TRUE(cache.get_path("k3").has_value());
  EXPECT_TRUE(cache.get_path("k4").has_value());

  // Bytes cache is also bounded to 3 entries and invalidates on path change.
  cache.put_bytes("k1", "/tmp/i1.png", "png1", "image/png");
  cache.put_bytes("k3", "/tmp/i3.png", "png3", "image/png");
  cache.put_bytes("k4", "/tmp/i4.png", "png4", "image/png");
  EXPECT_EQ(cache.bytes_count(), 3u);

  // Updating k1's path invalidates its cached bytes.
  cache.put_path("k1", "/tmp/i1_v2.png");
  std::string out_bytes;
  std::string out_ct;
  EXPECT_FALSE(cache.get_bytes("k1", "/tmp/i1_v2.png", out_bytes, out_ct));
  EXPECT_EQ(cache.bytes_count(), 2u);

  cache.put_bytes("k1", "/tmp/i1_v2.png", "png1_v2", "image/png");
  cache.put_bytes("k5", "/tmp/i5.png", "png5", "image/png");
  EXPECT_EQ(cache.bytes_count(), 3u);
  // k3 was the oldest bytes entry and should have been evicted.
  EXPECT_FALSE(cache.get_bytes("k3", "/tmp/i3.png", out_bytes, out_ct));
  ASSERT_TRUE(cache.get_bytes("k1", "/tmp/i1_v2.png", out_bytes, out_ct));
  EXPECT_EQ(out_bytes, "png1_v2");
  EXPECT_EQ(out_ct, "image/png");

  // replace_paths respects capacity limit and clears stale bytes.
  cache.replace_paths({
    {"a", "/tmp/a.png"},
    {"b", "/tmp/b.png"},
    {"c", "/tmp/c.png"},
    {"d", "/tmp/d.png"},
  });
  EXPECT_EQ(cache.path_count(), 3u);
  EXPECT_EQ(cache.bytes_count(), 0u);
  EXPECT_TRUE(cache.get_path("a").has_value());
  EXPECT_FALSE(cache.get_path("d").has_value());

  cache.clear();
  EXPECT_EQ(cache.path_count(), 0u);
  EXPECT_EQ(cache.bytes_count(), 0u);
}

TEST(SunbeamAppsTests, SharedAppsFileMutexIsSingleInstance) {
  EXPECT_EQ(&sunbeam::apps::apps_file_mutex(), &sunbeam::apps::apps_file_mutex());
  std::lock_guard lg {sunbeam::apps::apps_file_mutex()};
}
