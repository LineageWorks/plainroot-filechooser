#include "bookmarks.hpp"

#include <plainroot/core/filesystem.hpp>
#include <plainroot/toolkit/file_bookmarks.h>

#include <glib.h>

#include <string>
#include <string_view>

namespace plainroot::filechooser::detail {
namespace {

constexpr uint64_t kMaximumBookmarkBytes = 1024U * 1024U;

std::string bookmarks_file_path() {
  const char *config_directory = g_get_user_config_dir();
  if (config_directory == nullptr || config_directory[0] != '/')
    return {};
  return std::string(config_directory) + "/gtk-3.0/bookmarks";
}

bool valid_utf8(std::string_view value) {
  if (value.size() > static_cast<size_t>(G_MAXSSIZE))
    return false;
  return g_utf8_validate(value.data(), static_cast<gssize>(value.size()),
                         nullptr);
}

} // namespace

std::string canonical_local_path(std::string_view path) {
  if (path.empty() || path.front() != '/' ||
      path.find('\0') != std::string_view::npos)
    return {};
  const std::string value(path);
  gchar *canonical = g_canonicalize_filename(value.c_str(), nullptr);
  if (canonical == nullptr)
    return {};
  std::string result(canonical);
  g_free(canonical);
  return result;
}

bool read_gtk_bookmarks(std::vector<Bookmark> &bookmarks) {
  bookmarks.clear();
  const bool read = plainroot_toolkit_visit_gtk_bookmarks_v1(
      [](void *data, const char *uri, const char *label, const char *native_path) {
        auto &entries = *static_cast<std::vector<Bookmark> *>(data);
        entries.push_back({uri, label, native_path ? native_path : ""});
      }, &bookmarks);
  if (!read) bookmarks.clear();
  return read;
}

bool write_gtk_bookmarks(const std::vector<Bookmark> &bookmarks) {
  const std::string path = bookmarks_file_path();
  if (path.empty())
    return false;

  std::string contents;
  for (const Bookmark &bookmark : bookmarks) {
    if (bookmark.uri.empty() || bookmark.uri.find_first_of("\r\n ") !=
                                    std::string::npos)
      continue;
    contents += bookmark.uri;
    if (!bookmark.label.empty() && valid_utf8(bookmark.label) &&
        bookmark.label.find_first_of("\r\n") == std::string::npos) {
      contents.push_back(' ');
      contents += bookmark.label;
    }
    contents.push_back('\n');
    if (contents.size() > kMaximumBookmarkBytes)
      return false;
  }

  const size_t separator = path.find_last_of('/');
  if (separator == std::string::npos || separator == 0U)
    return false;
  const std::string directory = path.substr(0, separator);
  if (plainroot::core::filesystem::create_directories(directory) !=
      PLAINROOT_CORE_FS_OK)
    return false;

  plainroot::core::filesystem::WriteOptions options;
  options.file_mode = 0600U;
  return plainroot::core::filesystem::write_utf8(path, contents, options) ==
         PLAINROOT_CORE_FS_OK;
}

bool make_local_bookmark(std::string_view path, Bookmark &bookmark) {
  const std::string canonical_path = canonical_local_path(path);
  if (canonical_path.empty())
    return false;
  gchar *uri = g_filename_to_uri(canonical_path.c_str(), nullptr, nullptr);
  if (uri == nullptr)
    return false;
  bookmark = {uri, {}, canonical_path};
  g_free(uri);
  return true;
}

std::string bookmark_display_name(const Bookmark &bookmark) {
  if (!bookmark.label.empty())
    return bookmark.label;
  if (bookmark.path.empty())
    return bookmark.uri;
  gchar *basename = g_filename_display_basename(bookmark.path.c_str());
  if (basename == nullptr)
    return bookmark.path;
  std::string result(basename);
  g_free(basename);
  return result;
}

} // namespace plainroot::filechooser::detail
