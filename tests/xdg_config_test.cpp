#include "bookmarks.hpp"
#include "xdg_config.hpp"

#include <cassert>
#include <filesystem>
#include <fstream>

int main(int argc, char **argv) {
  namespace fs = std::filesystem;
  using namespace plainroot::filechooser::detail;
  assert(argc == 2);
  const std::string_view mode(argv[1]);
  g_autofree char *temporary = g_dir_make_tmp("plainroot-chooser-config-XXXXXX", nullptr);
  assert(temporary);
  const fs::path root(temporary);
  const auto home = root / "home";
  const auto custom = root / "custom-config";
  const auto decoy = root / "relative-config";
  const auto default_config = home / ".config";
  const auto bookmarks_path = "gtk-3.0/bookmarks";
  const std::string remote = "sftp://example.invalid/team";
  for (const auto &dir : {default_config, custom, decoy}) {
    fs::create_directories(dir / "gtk-3.0");
    std::ofstream(dir / "user-dirs.dirs")
        << "XDG_DOCUMENTS_DIR=\"" << (home / dir.filename()).string() << "\"\n";
    std::ofstream(dir / bookmarks_path) << remote << " " << dir.filename().string() << "\n";
  }

  const auto original = fs::current_path();
  fs::current_path(root);
  assert(g_setenv("HOME", home.c_str(), TRUE));
  if (mode == "unset") {
    g_unsetenv("XDG_CONFIG_HOME");
  } else {
    const auto value = mode == "absolute" ? custom :
                       mode == "relative" ? decoy.filename() : fs::path{};
    assert(g_setenv("XDG_CONFIG_HOME", value.c_str(), TRUE));
  }
  ignore_relative_xdg_config_home();

  const auto expected = mode == "absolute" ? custom : default_config;
  const char *documents = g_get_user_special_dir(G_USER_DIRECTORY_DOCUMENTS);
  assert(documents && (home / expected.filename()) == fs::path(documents));
  std::vector<Bookmark> entries;
  assert(read_gtk_bookmarks(entries) && entries.size() == 1);
  assert(entries[0].uri == remote && entries[0].label == expected.filename().string());
  Bookmark local;
  assert(make_local_bookmark(home.string(), local));
  entries.push_back(local);
  assert(write_gtk_bookmarks(entries));
  assert(read_gtk_bookmarks(entries) && entries.size() == 2);
  assert(entries[0].uri == remote && entries[0].label == expected.filename().string());
  assert(entries[1].path == home.string());
  std::ifstream decoy_bookmarks(decoy / bookmarks_path);
  std::string decoy_line;
  assert(std::getline(decoy_bookmarks, decoy_line));
  assert(decoy_line == remote + " relative-config" && !std::getline(decoy_bookmarks, decoy_line));
  fs::current_path(original);
  fs::remove_all(root);
}
