#include "browser_controller.hpp"

#include "bookmarks.hpp"
#include "directory_breadcrumbs.hpp"
#include "directory_loader.hpp"
#include "directory_metadata_display.hpp"
#include "directory_sort.hpp"
#include "location_path.hpp"
#include "mime_database.hpp"
#include "network_operation_error.hpp"
#include "network_operation_tracker.hpp"
#include "open_filename.hpp"
#include "portal_accept_label.hpp"
#include "portal_selection_mode.hpp"
#include "recent_files.hpp"
#include "storage_bridge.hpp"
#include "storage_locations_view.hpp"
#include "storage_operation_error.hpp"
#include "trace.hpp"

#include <plainroot/i18n/i18n.h>
#include <plainroot/image/image.h>
#include <plainroot/toolkit/file_preview.h>
#include <plainroot/toolkit/browser_navigation.hpp>
#include <plainroot/toolkit/tile_images.h>
#include <plainroot/toolkit/directory_watch.h>
#include <plainroot/toolkit/file_actions.h>
#include <plainroot/ui/style.h>

#include <glib.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fnmatch.h>
#include <limits.h>
#include <limits>
#include <memory>
#include <cstring>
#include <sys/stat.h>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace plainroot::filechooser {
namespace {

constexpr char kDomain[] = "plainroot-filechooser";
constexpr float kPagePadding = 16.0F;
constexpr float kContentSpacing = 8.0F;
constexpr float kShortWindowHeight = 480.0F;
constexpr float kCompactFilenameWidth = 400.0F;
constexpr float kExpandedMetadataRowWidth = 840.0F;
constexpr float kInlineControlsWidth = 760.0F;
constexpr float kLocationActionsInlineWidth = 1280.0F;
constexpr float kExpandedControlsWidth = 800.0F;
constexpr float kPlacesSidebarWidth = 192.0F;
constexpr float kPlacesRailWidth = 72.0F;
constexpr float kPlacesRailBreakpoint = 600.0F;
constexpr float kPlacesSidebarBreakpoint = 960.0F;
constexpr std::array<const char *, 9> kSortOptionMessages{
    "Name (ascending)",       "Name (descending)",
    "Size (smallest first)",  "Size (largest first)",
    "Type (ascending)",       "Type (descending)",
    "Modified (newest first)", "Modified (oldest first)",
    "Recently used",
};

std::string tr(const char *message) {
  const char *translated = plainroot_i18n_gettext_v1(kDomain, message);
  return translated == nullptr ? message : translated;
}

std::string display_path(const std::string &path) {
  gchar *display = g_filename_display_name(path.c_str());
  if (display == nullptr)
    return path;
  std::string result(display);
  g_free(display);
  return result;
}

std::string join_path(std::string_view directory, std::string_view name) {
  if (directory.empty() || directory == "/")
    return "/" + std::string(name);
  std::string result(directory);
  if (result.back() != '/')
    result.push_back('/');
  result.append(name);
  return result;
}

std::string parent_path(std::string_view path) {
  if (path.empty() || path == "/")
    return "/";
  size_t end = path.size();
  while (end > 1 && path[end - 1] == '/')
    --end;
  const size_t separator = path.rfind('/', end - 1);
  if (separator == std::string_view::npos)
    return ".";
  if (separator == 0)
    return "/";
  return std::string(path.substr(0, separator));
}

bool is_type_sort(detail::DirectorySortOrder order) {
  return order == detail::DirectorySortOrder::type_ascending ||
         order == detail::DirectorySortOrder::type_descending;
}

bool is_metadata_sort(detail::DirectorySortOrder order) {
  return order == detail::DirectorySortOrder::size_ascending ||
         order == detail::DirectorySortOrder::size_descending ||
         order == detail::DirectorySortOrder::modified_newest_first ||
         order == detail::DirectorySortOrder::modified_oldest_first;
}

bool needs_directory_metadata(detail::DirectorySortOrder order) {
  return is_metadata_sort(order) || is_type_sort(order);
}

} // namespace

class BrowserController::Impl {
public:
  Impl(plainroot_toolkit_application *application,
       plainroot_ui_context *context, CompletionFn completion,
       void *completion_user_data, detail::TaskPoster task_poster)
      : application_(application), context_(context), completion_(completion),
        completion_user_data_(completion_user_data),
        task_poster_(std::move(task_poster)),
        loader_(application, [this](detail::DirectoryResult result) {
          apply_directory_result(std::move(result));
        }, task_poster_) {}

  ~Impl() { shutdown(); }

  bool ready() const { return loader_.ready(); }

  bool uses_filename_field() const {
    return save_file_ || (!select_directory_ && !allow_multiple_);
  }

  void shutdown() {
    plainroot_toolkit_tile_images_destroy_v1(tile_images_);
    tile_images_ = nullptr;
    stop_directory_watch();
    if (storage_bridge_ != nullptr)
      storage_bridge_->stop();
    loader_.stop();
    if (file_actions_ != nullptr) {
      plainroot_toolkit_file_actions_destroy_v1(file_actions_);
      file_actions_ = nullptr;
    }
    auto *unused_entries = grid_view_ ? entries_list_ : entries_grid_;
    if (unused_entries != nullptr) {
      (void)plainroot_ui_widget_destroy_subtree_v1(unused_entries);
      if (grid_view_)
        entries_list_ = nullptr;
      else
        entries_grid_ = nullptr;
    }
    if (preview_sheet_open_)
      (void)plainroot_ui_context_dismiss_modal_immediately_v1(context_);
    if (preview_ != nullptr) {
      plainroot_toolkit_file_preview_destroy_v1(preview_);
      preview_ = nullptr;
    }
    if (app_bar_ != nullptr) {
      plainroot_toolkit_app_bar_destroy(app_bar_);
      app_bar_ = nullptr;
    }
  }

  struct EntryAction {
    Impl *controller = nullptr;
    std::string path;
    plainroot_core_fs_entry_kind_v1 kind = PLAINROOT_CORE_FS_ENTRY_UNKNOWN;
    plainroot_ui_widget *selection_control = nullptr;
    plainroot_ui_widget *tile = nullptr;
    plainroot_ui_widget *row = nullptr;
    plainroot_ui_widget *control() const { return selection_control ? selection_control : tile; }
  };

  struct BreadcrumbAction {
    Impl *controller = nullptr;
    std::string path;
  };

  struct ChoiceAction {
    Impl *controller = nullptr;
    size_t index = 0;
  };

  struct Place {
    std::string label;
    std::string path; // Recent has no filesystem path.
    uint32_t icon = PLAINROOT_UI_ICON_FOLDER;
  };

  bool build_window_header(const std::string &title) {
    plainroot_toolkit_app_bar_options_v2 options{};
    options.struct_size = sizeof(options);
    options.base = {sizeof(options.base), title.c_str(),
                    static_cast<uint32_t>(title.size()), nullptr, 0};
    if (plainroot_toolkit_app_bar_create_v2(context_, &options, &app_bar_) !=
        PLAINROOT_TOOLKIT_RESULT_OK)
      return false;
    const std::string close = tr("Close File Chooser");
    const plainroot_toolkit_app_bar_action_v2 action{
        sizeof(action), 1, PLAINROOT_UI_ICON_CLOSE, close.c_str(),
        static_cast<uint32_t>(close.size()), 1, &Impl::cancel_activated, this};
    return plainroot_toolkit_app_bar_set_actions_v2(app_bar_, nullptr, &action, 1) ==
           PLAINROOT_TOOLKIT_RESULT_OK;
  }

  void load_header_icon() {
    float surface[4]{};
    (void)plainroot_ui_context_theme_color_v5(context_, PLAINROOT_UI_COLOR_SURFACE_V3,
                                             surface);
    const bool dark = 0.2126F * surface[0] + 0.7152F * surface[1] +
                          0.0722F * surface[2] < 0.5F;
    const auto relative = std::filesystem::path("icons") /
        (dark ? "Plainroot-Dark" : "Plainroot-Light") /
        "48x48/apps/plainroot-filemanager.png";
    const auto load = [&](const char *directory) {
      plainroot_image *raw = nullptr;
      const auto path = std::filesystem::path(directory) / relative;
      if (plainroot_image_load_file_v1(path.c_str(), &raw, nullptr, 0) !=
          PLAINROOT_IMAGE_RESULT_OK)
        return false;
      const std::unique_ptr<plainroot_image, decltype(&plainroot_image_destroy)> image(
          raw, plainroot_image_destroy);
      plainroot_image_data_v1 pixels{};
      pixels.struct_size = sizeof(pixels);
      if (plainroot_image_get_data_v1(image.get(), &pixels) != PLAINROOT_IMAGE_RESULT_OK)
        return false;
      const plainroot_toolkit_image_data_v1 data{sizeof(data), pixels.width, pixels.height,
          pixels.row_stride, pixels.rgba, pixels.byte_count};
      plainroot_render_image_id resource{};
      if (plainroot_toolkit_window_create_image_v1(window_, &data, &resource, nullptr, 0) !=
          PLAINROOT_TOOLKIT_RESULT_OK)
        return false;
      if (plainroot_toolkit_app_bar_set_brand_image_v1(
              app_bar_, resource, pixels.width, pixels.height) != PLAINROOT_TOOLKIT_RESULT_OK) {
        (void)plainroot_toolkit_window_destroy_image_v1(window_, resource, nullptr, 0);
        return false;
      }
      return true;
    };
    if (load(g_get_user_data_dir())) return;
    for (auto directories = g_get_system_data_dirs(); *directories; ++directories)
      if (load(*directories)) return;
  }

  bool create_ui() {
    initialize_places();
    auto *root = plainroot_ui_box_create_v1(
        context_, PLAINROOT_UI_AXIS_VERTICAL, 0.0F, 1.0F);
    auto *panes = plainroot_ui_box_create_v1(
        context_, PLAINROOT_UI_AXIS_HORIZONTAL, 0.0F, 1.0F);
    sidebar_ = plainroot_ui_vertical_scroll_area_create_v1(
        context_, kPlacesSidebarWidth, 0.0F, 0.0F);
    auto *sidebar_padding = plainroot_ui_padding_create_v1(
        context_, kPagePadding, kPagePadding, 0.0F, kPagePadding, 1.0F);
    auto *sidebar_content = plainroot_ui_box_create_v1(
        context_, PLAINROOT_UI_AXIS_VERTICAL, kContentSpacing, 0.0F);
    places_title_ = make_label("Places", 0.0F);
    places_drawer_ = plainroot_ui_navigation_drawer_create_v1(
        context_, 0.0F, &Impl::place_changed, this);
    set_accessible_name(places_drawer_, tr("Places"));
    if (!add(panes, sidebar_) || !add(sidebar_, sidebar_padding) ||
        !add(sidebar_padding, sidebar_content) || !add(sidebar_content, places_title_) ||
        !add(sidebar_content, places_drawer_))
      return false;
    (void)plainroot_ui_label_set_typography_v1(places_title_, PLAINROOT_UI_LABEL_TITLE_MEDIUM);
    (void)plainroot_ui_widget_set_surface_color_role_v1(
        sidebar_padding, PLAINROOT_UI_COLOR_SURFACE_CONTAINER_LOW_V3);
    (void)plainroot_ui_widget_set_visible_v1(sidebar_, 0U);
    page_scroll_ =
        plainroot_ui_vertical_scroll_area_create_v1(context_, 0, 0, 1.0F);
    auto *padding = plainroot_ui_padding_create_v1(
        context_, kPagePadding, kPagePadding, kPagePadding, kPagePadding, 1.0F);
    auto *page = plainroot_ui_box_create_v1(
        context_, PLAINROOT_UI_AXIS_VERTICAL, kContentSpacing, 1.0F);
    const char *default_title =
        !save_files_.empty()
            ? "Save files"
            : (select_directory_ ? "Choose a folder"
                                 : (save_file_ ? "Save file"
                                               : (allow_multiple_
                                                      ? "Choose files"
                                                      : "Choose a file")));
    const std::string title_text = requested_title_.empty()
                                       ? tr(default_title)
                                       : requested_title_;
    if (!build_window_header(title_text))
      return false;
    title_ = plainroot_ui_label_create_v1(
        context_, "", 0,
        PLAINROOT_UI_COLOR_ON_SURFACE_V3, 0.0F);
    if (title_ != nullptr)
      (void)plainroot_ui_label_set_typography_v1(
          title_, PLAINROOT_UI_LABEL_HEADLINE_SMALL);

    storage_view_ = std::make_unique<detail::StorageLocationsView>(
        context_,
        detail::StorageLocationActions{
            [this](std::string id, bool read_only) {
              mount_volume(id, read_only);
            },
            [this](std::string path) { navigate(std::move(path)); },
            [this](std::string id) { unmount_mount(id); },
            [this](std::string id) { disconnect_network(id); },
            [this](std::string host, std::string username, uint16_t port,
                   std::string remote_path) {
              return connect_sftp(std::move(host), std::move(username), port,
                                  std::move(remote_path));
            },
            [this] { refresh_storage(); }, [this] { request_redraw(); }});
    storage_view_widget_ = storage_view_->create();
    storage_toggle_button_ =
        make_button("Show storage locations",
                    &Impl::storage_locations_activated);
    set_text_button_style(storage_toggle_button_);
    (void)plainroot_ui_button_set_leading_icon_v1(
        storage_toggle_button_, PLAINROOT_UI_ICON_HARD_DRIVE);
    if (storage_view_widget_ != nullptr)
      (void)plainroot_ui_widget_set_visible_v1(storage_view_widget_, 0U);

    auto *location_row = plainroot_ui_adaptive_box_create_v1(
        context_, PLAINROOT_UI_AXIS_VERTICAL, PLAINROOT_UI_AXIS_HORIZONTAL,
        kInlineControlsWidth, 8.0F, 0.0F);
    auto *location_padding = plainroot_ui_padding_create_v1(
        context_, 8.0F, 4.0F, 8.0F, 4.0F, 0.0F);
    (void)plainroot_ui_widget_set_surface_color_role_v1(
        location_padding, PLAINROOT_UI_COLOR_SURFACE_CONTAINER_V3);
    (void)plainroot_ui_widget_set_corner_radius_v1(location_padding, 12.0F);
    auto *location_actions =
        plainroot_ui_wrap_create_v1(context_, 8.0F, 8.0F, 0.0F);
    auto *location_navigation_actions = plainroot_ui_wrap_create_v1(
        context_, 8.0F, 8.0F, 0.0F);
    auto *location_places_actions = plainroot_ui_box_create_v1(
        context_, PLAINROOT_UI_AXIS_HORIZONTAL, 8.0F, 0.0F);
    location_folder_actions_ = plainroot_ui_box_create_v1(
        context_, PLAINROOT_UI_AXIS_HORIZONTAL, 8.0F, 0.0F);
    location_path_row_ = plainroot_ui_box_create_v1(
        context_, PLAINROOT_UI_AXIS_HORIZONTAL, 8.0F, 1.0F);
    auto *up = make_icon_button(PLAINROOT_UI_ICON_ARROW_UP, "Up",
                                &Impl::up_activated);
    location_button_ = make_icon_button(PLAINROOT_UI_ICON_EDIT, "Location",
                                        &Impl::location_activated);
    const std::string places_hint = tr("Places");
    places_dropdown_ = plainroot_ui_dropdown_create_v1(
        context_, places_hint.c_str(),
        static_cast<uint32_t>(places_hint.size()), 0.0F, &Impl::place_changed,
        this);
    set_accessible_name(places_dropdown_, places_hint);
    more_actions_button_ = make_icon_button(
        PLAINROOT_UI_ICON_MORE, "More actions", &Impl::more_actions_activated);
    more_actions_menu_ =
        plainroot_ui_menu_create_v1(context_, more_actions_button_, 0.0F);
    const std::string bookmark_label = tr("Bookmark folder");
    bookmark_menu_item_ = plainroot_ui_menu_item_create_v1(
        context_, bookmark_label.c_str(),
        static_cast<uint32_t>(bookmark_label.size()), 0.0F,
        &Impl::bookmark_activated, this);
    const std::string new_folder_label = tr("New folder");
    new_folder_menu_item_ = plainroot_ui_menu_item_create_v1(
        context_, new_folder_label.c_str(),
        static_cast<uint32_t>(new_folder_label.size()), 0.0F,
        &Impl::new_folder_activated, this);
    const std::string file_actions_label = tr("File actions");
    file_actions_menu_item_ = plainroot_ui_menu_item_create_v1(
        context_, file_actions_label.c_str(),
        static_cast<uint32_t>(file_actions_label.size()), 0.0F,
        &Impl::background_actions_activated, this);
    bookmark_button_ =
        make_button("Bookmark folder", &Impl::bookmark_activated);
    new_folder_button_ = make_button("New folder", &Impl::new_folder_activated);
    set_text_button_style(bookmark_button_);
    set_text_button_style(new_folder_button_);
    (void)plainroot_ui_button_set_leading_icon_v1(
        bookmark_button_, PLAINROOT_UI_ICON_BOOKMARK);
    (void)plainroot_ui_button_set_leading_icon_v1(
        new_folder_button_, PLAINROOT_UI_ICON_CREATE_NEW_FOLDER);
    location_entry_row_ = plainroot_ui_adaptive_box_create_v1(
        context_, PLAINROOT_UI_AXIS_VERTICAL, PLAINROOT_UI_AXIS_HORIZONTAL,
        560.0F, 8.0F, 0.0F);
    location_entry_actions_ = plainroot_ui_box_create_v1(
        context_, PLAINROOT_UI_AXIS_HORIZONTAL, 8.0F, 0.0F);
    const std::string location_hint = tr("Location path");
    location_field_ = plainroot_ui_text_field_create_v1(
        context_, "", 0, location_hint.c_str(),
        static_cast<uint32_t>(location_hint.size()),
        static_cast<uint32_t>(PATH_MAX - 1), 1.0F, nullptr, nullptr);
    location_go_button_ = make_button("Go", &Impl::location_go_activated);
    location_cancel_button_ =
        make_button("Cancel", &Impl::location_cancel_activated);
    set_text_button_style(location_cancel_button_);
    if (location_go_button_ != nullptr)
      (void)plainroot_ui_button_set_style_v1(
          location_go_button_, PLAINROOT_UI_BUTTON_STYLE_FILLED);
    if (location_field_ != nullptr)
      (void)plainroot_ui_widget_set_text_direction_v1(
          location_field_, PLAINROOT_UI_TEXT_LTR);
    if (location_field_ != nullptr)
      set_accessible_name(location_field_, location_hint);
    if (location_entry_row_ != nullptr)
      (void)plainroot_ui_widget_set_visible_v1(location_entry_row_, 0U);
    breadcrumb_scroll_ =
        plainroot_ui_horizontal_scroll_area_create_v1(context_, 0.0F, 1.0F);
    breadcrumb_strip_ = plainroot_ui_box_create_v1(
        context_, PLAINROOT_UI_AXIS_HORIZONTAL, 4.0F, 0.0F);
    if (breadcrumb_scroll_ != nullptr)
      (void)plainroot_ui_widget_set_text_direction_v1(breadcrumb_scroll_,
                                                      PLAINROOT_UI_TEXT_LTR);
    if (breadcrumb_scroll_ != nullptr)
      (void)plainroot_ui_scroll_area_set_keyboard_navigation_v1(
          breadcrumb_scroll_, 1U);
    if (breadcrumb_strip_ != nullptr)
      (void)plainroot_ui_widget_set_text_direction_v1(breadcrumb_strip_,
                                                      PLAINROOT_UI_TEXT_LTR);

    plainroot_ui_widget *save_files_panel = nullptr;
    if (!save_files_.empty()) {
      save_files_panel = plainroot_ui_box_create_v1(
          context_, PLAINROOT_UI_AXIS_VERTICAL, 8.0F, 0.0F);
      auto *files_heading = make_label("Files to save", 0.0F);
      auto *files_note = make_label(
          "Existing or repeated names receive numbered variants.", 0.0F);
      auto *files_list = plainroot_ui_box_create_v1(
          context_, PLAINROOT_UI_AXIS_VERTICAL, 4.0F, 0.0F);
      if (save_files_panel == nullptr || files_heading == nullptr ||
          files_note == nullptr || files_list == nullptr ||
          !add(save_files_panel, files_heading) ||
          !add(save_files_panel, files_note) ||
          !add(save_files_panel, files_list))
        return false;
      for (const std::string &filename : save_files_) {
        const std::string display_name = display_path(filename);
        auto *filename_label = plainroot_ui_label_create_v1(
            context_, display_name.c_str(),
            static_cast<uint32_t>(display_name.size()),
            PLAINROOT_UI_COLOR_ON_SURFACE_V3, 0.0F);
        if (filename_label == nullptr ||
            plainroot_ui_widget_set_text_direction_v1(
                filename_label, PLAINROOT_UI_TEXT_LTR) !=
                PLAINROOT_UI_RESULT_OK ||
            !add(files_list, filename_label))
          return false;
      }
    }

    filter_controls_ = plainroot_ui_box_create_v1(
        context_, PLAINROOT_UI_AXIS_VERTICAL, 12.0F, 0.0F);
    file_options_button_ = make_button("File options", &Impl::file_options_activated);
    if (file_options_button_ == nullptr || filter_controls_ == nullptr)
      return false;
    set_text_button_style(file_options_button_);
    (void)plainroot_ui_button_set_leading_icon_v1(
        file_options_button_, PLAINROOT_UI_ICON_EXPAND_MORE);
    (void)plainroot_ui_widget_set_visible_v1(file_options_button_, 0U);
    auto *search_sort_controls = plainroot_ui_adaptive_box_create_v1(
        context_, PLAINROOT_UI_AXIS_VERTICAL, PLAINROOT_UI_AXIS_HORIZONTAL,
        kInlineControlsWidth, 12.0F, 0.0F);
    auto *toggle_filter_controls = plainroot_ui_adaptive_box_create_v1(
        context_, PLAINROOT_UI_AXIS_VERTICAL, PLAINROOT_UI_AXIS_HORIZONTAL,
        kInlineControlsWidth, 12.0F, 0.0F);
    const bool show_filename_entry = uses_filename_field();
    auto *filename_row = show_filename_entry
                             ? plainroot_ui_adaptive_box_create_v1(
                                   context_, PLAINROOT_UI_AXIS_VERTICAL,
                                   PLAINROOT_UI_AXIS_HORIZONTAL,
                                   kCompactFilenameWidth, 8.0F, 0.0F)
                             : nullptr;
    auto *filename_label =
        show_filename_entry ? make_label("File name", 0.0F) : nullptr;
    const std::string empty;
    const std::string search_hint = tr("Search files");
    search_field_ = plainroot_ui_search_field_create_v1(
        context_, empty.data(), 0, search_hint.c_str(),
        static_cast<uint32_t>(search_hint.size()), 512, 2.0F,
        &Impl::search_changed, this);
    set_accessible_name(search_field_, search_hint);
    const std::string hidden_label = tr("Show hidden files");
    hidden_switch_ = plainroot_ui_switch_create_v1(
        context_, hidden_label.c_str(),
        static_cast<uint32_t>(hidden_label.size()), 0, 0.0F,
        &Impl::hidden_changed, this);
    const std::string details_label = tr("Show file details");
    details_switch_ = plainroot_ui_switch_create_v1(
        context_, details_label.c_str(),
        static_cast<uint32_t>(details_label.size()), 0, 0.0F,
        &Impl::details_changed, this);
    if (filters_.size() > 1U) {
      const std::string filter_hint = tr("Filter files");
      filter_dropdown_ = plainroot_ui_dropdown_create_v1(
          context_, filter_hint.c_str(),
          static_cast<uint32_t>(filter_hint.size()), 1.0F,
          &Impl::filter_changed, this);
      set_accessible_name(filter_dropdown_, filter_hint);
    }
    const std::string sort_hint = tr("Sort files");
    sort_dropdown_ = plainroot_ui_dropdown_create_v1(
        context_, sort_hint.c_str(), static_cast<uint32_t>(sort_hint.size()),
        1.0F, &Impl::sort_changed, this);
    set_accessible_name(sort_dropdown_, sort_hint);
    if (show_filename_entry) {
      const std::string hint = tr("File name");
      filename_field_ = plainroot_ui_text_field_create_v1(
          context_, initial_filename_.data(),
          static_cast<uint32_t>(initial_filename_.size()), hint.c_str(),
          static_cast<uint32_t>(hint.size()), NAME_MAX, 1.0F,
          &Impl::filename_changed, this);
      set_accessible_name(filename_field_, hint);
      if (filename_field_ != nullptr)
        (void)plainroot_ui_widget_set_text_direction_v1(
            filename_field_, PLAINROOT_UI_TEXT_LTR);
    }

    auto *new_folder_actions = plainroot_ui_box_create_v1(
        context_, PLAINROOT_UI_AXIS_HORIZONTAL, 8.0F, 0.0F);
    new_folder_form_ = plainroot_ui_adaptive_box_create_v1(
        context_, PLAINROOT_UI_AXIS_VERTICAL, PLAINROOT_UI_AXIS_HORIZONTAL,
        560.0F, 8.0F, 0.0F);
    const std::string folder_name_hint = tr("Folder name");
    new_folder_field_ = plainroot_ui_text_field_create_v1(
        context_, "", 0, folder_name_hint.c_str(),
        static_cast<uint32_t>(folder_name_hint.size()), NAME_MAX, 1.0F,
        nullptr, nullptr);
    set_accessible_name(new_folder_field_, folder_name_hint);
    new_folder_create_button_ =
        make_button("Create", &Impl::create_folder_activated);
    new_folder_cancel_button_ =
        make_button("Cancel", &Impl::cancel_create_folder_activated);
    set_text_button_style(new_folder_cancel_button_);
    if (new_folder_create_button_ != nullptr)
      (void)plainroot_ui_button_set_style_v1(
          new_folder_create_button_, PLAINROOT_UI_BUTTON_STYLE_FILLED);
    if (new_folder_field_ != nullptr)
      (void)plainroot_ui_widget_set_text_direction_v1(
          new_folder_field_, PLAINROOT_UI_TEXT_LTR);
    if (new_folder_form_ != nullptr)
      (void)plainroot_ui_widget_set_visible_v1(new_folder_form_, 0U);

    browser_body_ = plainroot_ui_adaptive_box_create_v1(
        context_, PLAINROOT_UI_AXIS_VERTICAL, PLAINROOT_UI_AXIS_HORIZONTAL,
        kExpandedControlsWidth, kContentSpacing, 1.0F);
    entries_list_ = plainroot_ui_list_create_v1(context_, 1.0F);
    entries_grid_ = plainroot_ui_adaptive_grid_create_v1(
        context_, 160.0F, 8, 8.0F, 8.0F, 1.0F);
    list_button_ = make_view_toggle(PLAINROOT_UI_ICON_VIEW_LIST, "List", true,
                                    &Impl::list_activated);
    grid_button_ = make_view_toggle(PLAINROOT_UI_ICON_GRID_VIEW, "Grid", false,
                                    &Impl::grid_activated);
    auto *view_controls = plainroot_ui_wrap_create_v1(context_, 4.0F, 0.0F, 0.0F);
    preview_toggle_ = make_icon_button(PLAINROOT_UI_ICON_VISIBILITY, "Preview selected file",
                                      &Impl::preview_activated);
    const std::string preview_close_label = tr("Close preview");
    // The focused modal close button must leave Escape available to the sheet.
    preview_close_ = plainroot_ui_icon_button_create_v1(
        context_, PLAINROOT_UI_ICON_CLOSE, preview_close_label.c_str(),
        static_cast<uint32_t>(preview_close_label.size()), 0.0F,
        &Impl::close_preview_activated, this);
    (void)plainroot_ui_widget_set_enabled_v1(preview_toggle_, 0U);
    (void)plainroot_ui_widget_set_visible_v1(preview_close_, 0U);
    expanded_preview_slot_ = plainroot_ui_box_create_v1(
        context_, PLAINROOT_UI_AXIS_VERTICAL, 0.0F, 0.0F);
    preview_panel_ = plainroot_ui_card_create_v1(context_, PLAINROOT_UI_CARD_FILLED, 0.0F);
    auto *preview_content = plainroot_ui_box_create_v1(
        context_, PLAINROOT_UI_AXIS_VERTICAL, 8.0F, 1.0F);
    auto *preview_header = plainroot_ui_box_create_v1(
        context_, PLAINROOT_UI_AXIS_HORIZONTAL, 8.0F, 0.0F);
    auto *preview_viewport = plainroot_ui_vertical_scroll_area_create_v1(context_, 280, 300, 1.0F);
    auto *preview_body = plainroot_ui_box_create_v1(
        context_, PLAINROOT_UI_AXIS_VERTICAL, 8.0F, 0.0F);
    preview_info_ = plainroot_ui_box_create_v1(
        context_, PLAINROOT_UI_AXIS_VERTICAL, 4.0F, 0.0F);
    const std::string preview_heading = tr("Preview");
    preview_heading_ = plainroot_ui_label_create_v1(
        context_, preview_heading.c_str(),
        static_cast<uint32_t>(preview_heading.size()),
        PLAINROOT_UI_COLOR_ON_SURFACE_V3, 1.0F);
    if (preview_heading_ != nullptr)
      (void)plainroot_ui_label_set_typography_v1(
          preview_heading_, PLAINROOT_UI_LABEL_TITLE_MEDIUM);
    const std::string preview_accessible_name = tr("Selected file preview");
    const std::string preview_loading = tr("Loading preview…");
    const std::string preview_unavailable = tr("Preview unavailable.");
    preview_ = plainroot_toolkit_file_preview_create_v1(
        context_, preview_accessible_name.c_str(), preview_loading.c_str(),
        preview_unavailable.c_str(), tr("Preview truncated").c_str(),
        tr("Empty file").c_str());
    preview_widget_ = preview_ == nullptr ? nullptr :
        plainroot_toolkit_file_preview_widget_v1(preview_);
    const std::array<std::string, 18> action_text{
        tr("Open"), tr("Open With…"), tr("Copy"), tr("Paste"), tr("Delete"),
        tr("Properties"), tr("No applications available."),
        tr("No files selected."), tr("Type"), tr("Size"), tr("Modified"),
        tr("Location"), tr("Close"), tr("Owner"), tr("Permissions"),
        tr("Trash is unavailable here. Permanently delete this item?"), tr("Cancel"), tr("Set default application…")};
    const plainroot_toolkit_file_action_labels_v1 action_labels{
        sizeof(action_labels), action_text[0].c_str(), action_text[1].c_str(),
        action_text[2].c_str(), action_text[3].c_str(), action_text[4].c_str(),
        action_text[5].c_str(), action_text[6].c_str(), action_text[7].c_str(),
        action_text[8].c_str(), action_text[9].c_str(), action_text[10].c_str(),
        action_text[11].c_str(), action_text[12].c_str(), action_text[13].c_str(),
        action_text[14].c_str(), action_text[15].c_str(), action_text[16].c_str(), action_text[17].c_str(), nullptr, nullptr};
    file_actions_ = plainroot_toolkit_file_actions_create_v1(
        context_, application_, &action_labels, &Impl::file_action_event, this);
    if (preview_panel_ != nullptr)
      (void)plainroot_ui_widget_set_visible_v1(preview_panel_, 0U);
    status_label_ = make_label("Loading folder…", 0.0F);
    auto *footer = plainroot_ui_box_create_v1(
        context_, PLAINROOT_UI_AXIS_VERTICAL, 8.0F, 0.0F);
    auto *footer_fields = plainroot_ui_adaptive_box_create_v1(
        context_, PLAINROOT_UI_AXIS_VERTICAL, PLAINROOT_UI_AXIS_HORIZONTAL,
        kInlineControlsWidth, 8.0F, 0.0F);
    auto *footer_row = plainroot_ui_adaptive_box_create_v1(
        context_, PLAINROOT_UI_AXIS_VERTICAL, PLAINROOT_UI_AXIS_HORIZONTAL,
        320.0F, 8.0F, 0.0F);
    auto *footer_actions =
        plainroot_ui_wrap_create_v1(context_, 8.0F, 8.0F, 0.0F);
    auto *footer_end = plainroot_ui_alignment_create_v1(
        context_, PLAINROOT_UI_ALIGN_END, PLAINROOT_UI_ALIGN_CENTER, 0.0F);
    auto *footer_padding = plainroot_ui_padding_create_v1(
        context_, kPagePadding, 8.0F, kPagePadding, kPagePadding, 0.0F);
    (void)plainroot_ui_widget_set_surface_color_role_v1(
        footer_padding, PLAINROOT_UI_COLOR_SURFACE_CONTAINER_V3);
    const std::string initial_selection_summary =
        allow_multiple_ ? selection_summary()
                        : tr(!save_files_.empty()
                                 ? "The selected folder will be used to save these files."
                                 : (select_directory_
                                        ? "The current folder will be returned."
                                        : (save_file_
                                               ? "Enter a name for the file to save."
                                               : "No file selected")));
    selected_label_ = plainroot_ui_label_create_v1(
        context_, initial_selection_summary.data(),
        static_cast<uint32_t>(initial_selection_summary.size()),
        PLAINROOT_UI_COLOR_ON_SURFACE_V3, 1.0F);
    if (selected_label_ != nullptr)
      (void)plainroot_ui_widget_set_text_direction_v1(selected_label_,
          allow_multiple_ ? PLAINROOT_UI_TEXT_DIRECTION_INHERIT
                          : PLAINROOT_UI_TEXT_LTR);
    std::string accept_label = accept_label_;
    const bool default_accept_label = accept_label.empty();
    if (default_accept_label) {
      switch (detail::portal_default_accept_label(
          save_file_ || !save_files_.empty(), allow_multiple_)) {
      case detail::PortalDefaultAcceptLabel::select:
        accept_label = tr("Select");
        break;
      case detail::PortalDefaultAcceptLabel::open:
        accept_label = tr("Open");
        break;
      case detail::PortalDefaultAcceptLabel::save:
        accept_label = tr("Save");
        break;
      }
    }
    if (default_accept_label && !accept_label.empty())
      accept_label.insert(0U, "_");
    auto parsed_accept_label =
        detail::parse_portal_accept_label(accept_label);
    accept_label_display_ = std::move(parsed_accept_label.display_label);
    accept_label_mnemonic_ = std::move(parsed_accept_label.mnemonic_utf8);
    auto *select =
        make_action_button(accept_label_display_, &Impl::accept_activated);
    auto *cancel_button = make_button("Cancel", &Impl::cancel_activated);
    if (cancel_button != nullptr)
      (void)plainroot_ui_button_set_style_v1(cancel_button,
                                             PLAINROOT_UI_BUTTON_STYLE_FILLED_TONAL);
    if (select != nullptr)
      (void)plainroot_ui_button_set_style_v1(select,
                                             PLAINROOT_UI_BUTTON_STYLE_FILLED);

    if (root == nullptr || page_scroll_ == nullptr || padding == nullptr ||
        page == nullptr || footer_padding == nullptr || title_ == nullptr ||
        location_row == nullptr || location_actions == nullptr ||
        location_navigation_actions == nullptr ||
        location_places_actions == nullptr ||
        location_folder_actions_ == nullptr || up == nullptr ||
        location_button_ == nullptr ||
        location_path_row_ == nullptr || location_entry_row_ == nullptr ||
        location_entry_actions_ == nullptr || location_field_ == nullptr ||
        location_go_button_ == nullptr || location_cancel_button_ == nullptr ||
        places_dropdown_ == nullptr ||
        more_actions_button_ == nullptr || more_actions_menu_ == nullptr ||
        bookmark_menu_item_ == nullptr || new_folder_menu_item_ == nullptr ||
        bookmark_button_ == nullptr || new_folder_button_ == nullptr ||
        new_folder_form_ == nullptr || new_folder_actions == nullptr ||
        new_folder_field_ == nullptr || new_folder_create_button_ == nullptr ||
        new_folder_cancel_button_ == nullptr ||
        storage_view_widget_ == nullptr || storage_toggle_button_ == nullptr ||
        breadcrumb_scroll_ == nullptr || breadcrumb_strip_ == nullptr ||
        filter_controls_ == nullptr || search_field_ == nullptr ||
        hidden_switch_ == nullptr || details_switch_ == nullptr ||
        sort_dropdown_ == nullptr ||
        (filters_.size() > 1U && filter_dropdown_ == nullptr) ||
        search_sort_controls == nullptr || toggle_filter_controls == nullptr ||
        browser_body_ == nullptr || preview_toggle_ == nullptr || preview_close_ == nullptr ||
        expanded_preview_slot_ == nullptr ||
        entries_list_ == nullptr || entries_grid_ == nullptr ||
        list_button_ == nullptr || grid_button_ == nullptr ||
        view_controls == nullptr || preview_panel_ == nullptr ||
        preview_heading_ == nullptr || preview_widget_ == nullptr ||
        preview_info_ == nullptr || file_actions_ == nullptr ||
        file_actions_menu_item_ == nullptr ||
        status_label_ == nullptr ||
        footer == nullptr || footer_fields == nullptr ||
        footer_row == nullptr || footer_actions == nullptr ||
        selected_label_ == nullptr || select == nullptr ||
        cancel_button == nullptr ||
        (!save_files_.empty() && save_files_panel == nullptr) ||
        (show_filename_entry &&
         (filename_row == nullptr || filename_label == nullptr ||
          filename_field_ == nullptr)))
      return false;

    if (filter_dropdown_ != nullptr) {
      for (size_t index = 0; index < filters_.size(); ++index) {
        const BrowserFilter &filter = filters_[index];
        auto *option = plainroot_ui_list_box_option_create_v1(
            context_, filter.name.c_str(),
            static_cast<uint32_t>(filter.name.size()),
            static_cast<int32_t>(index), 0.0F);
        if (!add(filter_dropdown_, option))
          return false;
      }
      initializing_filter_dropdown_ = true;
      const auto result = plainroot_ui_dropdown_set_value_v1(
          filter_dropdown_, selected_filter_index_);
      initializing_filter_dropdown_ = false;
      if (result != PLAINROOT_UI_RESULT_OK)
        return false;
    }

    for (size_t index = 0; index < kSortOptionMessages.size(); ++index) {
      const std::string label = tr(kSortOptionMessages[index]);
      auto *option = plainroot_ui_list_box_option_create_v1(
          context_, label.c_str(), static_cast<uint32_t>(label.size()),
          static_cast<int32_t>(index), 0.0F);
      if (option == nullptr || !add(sort_dropdown_, option))
        return false;
      if (index == static_cast<size_t>(detail::DirectorySortOrder::recent_first))
        recent_sort_option_ = option;
    }
    if (recent_sort_option_ == nullptr)
      return false;
    (void)plainroot_ui_widget_set_visible_v1(recent_sort_option_, 0U);
    initializing_sort_dropdown_ = true;
    const auto sort_result =
        plainroot_ui_dropdown_set_value_v1(sort_dropdown_, 0);
    initializing_sort_dropdown_ = false;
    if (sort_result != PLAINROOT_UI_RESULT_OK)
      return false;

    if (!populate_place_options())
      return false;
    refresh_bookmark_button();

    plainroot_ui_widget *choices_panel = nullptr;
    choice_widgets_.assign(choices_.size(), nullptr);
    if (!choices_.empty() || allow_read_only_) {
      choices_panel = plainroot_ui_box_create_v1(
          context_, PLAINROOT_UI_AXIS_VERTICAL, 8.0F, 0.0F);
      if (choices_panel == nullptr)
        return false;
      for (size_t index = 0; index < choices_.size(); ++index) {
        const BrowserChoice &choice = choices_[index];
        auto action = std::make_unique<ChoiceAction>();
        action->controller = this;
        action->index = index;
        plainroot_ui_widget *control = nullptr;
        plainroot_ui_widget *choice_row = nullptr;
        if (choice.options.empty()) {
          control = plainroot_ui_checkbox_create_v1(
              context_, choice.label.c_str(),
              static_cast<uint32_t>(choice.label.size()),
              choice_selections_[index].value == "true" ? 1U : 0U, 0.0F,
              &Impl::choice_changed, action.get());
        } else {
          choice_row = plainroot_ui_adaptive_box_create_v1(
              context_, PLAINROOT_UI_AXIS_VERTICAL,
              PLAINROOT_UI_AXIS_HORIZONTAL, kExpandedControlsWidth, 8.0F,
              0.0F);
          auto *choice_label = plainroot_ui_label_create_v1(
              context_, choice.label.c_str(),
              static_cast<uint32_t>(choice.label.size()),
              PLAINROOT_UI_COLOR_ON_SURFACE_V3, 0.0F);
          control = plainroot_ui_dropdown_create_v1(
              context_, choice.label.c_str(),
              static_cast<uint32_t>(choice.label.size()), 1.0F,
              &Impl::choice_changed, action.get());
          if (control != nullptr)
            (void)plainroot_ui_widget_set_accessible_name_v1(
                control, choice.label.c_str(),
                static_cast<uint32_t>(choice.label.size()));
          if (choice_row == nullptr || choice_label == nullptr ||
              control == nullptr)
            return false;
          for (size_t option_index = 0;
               option_index < choice.options.size(); ++option_index) {
            const BrowserChoiceOption &option = choice.options[option_index];
            auto *widget_option = plainroot_ui_list_box_option_create_v1(
                context_, option.label.c_str(),
                static_cast<uint32_t>(option.label.size()),
                static_cast<int32_t>(option_index), 0.0F);
            if (!add(control, widget_option))
              return false;
          }
          const auto selected = std::find_if(
              choice.options.begin(), choice.options.end(),
              [this, index](const BrowserChoiceOption &option) {
                return option.id == choice_selections_[index].value;
              });
          if (selected == choice.options.end())
            return false;
          const int32_t selected_index = static_cast<int32_t>(
              std::distance(choice.options.begin(), selected));
          initializing_choice_controls_ = true;
          const auto set_result =
              plainroot_ui_dropdown_set_value_v1(control, selected_index);
          initializing_choice_controls_ = false;
          if (set_result != PLAINROOT_UI_RESULT_OK ||
              !add(choice_row, choice_label) || !add(choice_row, control))
            return false;
        }
        if (control == nullptr ||
            !add(choices_panel,
                 choice_row == nullptr ? control : choice_row))
          return false;
        choice_widgets_[index] = control;
        choice_actions_.push_back(std::move(action));
      }
      if (allow_read_only_) {
        const std::string label = tr("Open files read-only");
        read_only_checkbox_ = plainroot_ui_checkbox_create_v1(
            context_, label.c_str(), static_cast<uint32_t>(label.size()), 0U,
            0.0F, &Impl::read_only_changed, this);
        if (read_only_checkbox_ == nullptr ||
            !add(choices_panel, read_only_checkbox_))
          return false;
      }
    }

    if (show_filename_entry &&
        (!add(filename_row, filename_label) ||
         !add(filename_row, filename_field_)))
      return false;

    if (!add(root, plainroot_toolkit_app_bar_get_widget_v1(app_bar_)) ||
        !add(root, panes) || !add(panes, page_scroll_) || !add(root, footer_padding) ||
        !add(page_scroll_, padding) || !add(padding, page) ||
        !add(page, location_padding) || !add(location_padding, location_row) ||
        !add(page, title_) ||
        (save_files_panel != nullptr && !add(page, save_files_panel)) ||
        !add(location_row, location_actions) ||
        !add(location_actions, location_navigation_actions) ||
        !add(location_actions, view_controls) ||
        !add(view_controls, list_button_) || !add(view_controls, grid_button_) ||
        !add(view_controls, preview_toggle_) ||
        !add(location_navigation_actions, up) ||
        !add(location_actions, location_places_actions) ||
        !add(location_places_actions, places_dropdown_) ||
        !add(location_places_actions, more_actions_button_) ||
        !add(more_actions_menu_, bookmark_menu_item_) ||
        !add(more_actions_menu_, new_folder_menu_item_) ||
        !add(more_actions_menu_, file_actions_menu_item_) ||
        !add(location_actions, location_folder_actions_) ||
        !add(location_folder_actions_, bookmark_button_) ||
        !add(location_folder_actions_, new_folder_button_) ||
        !add(location_row, location_path_row_) ||
        !add(location_path_row_, location_button_) ||
        !add(location_path_row_, breadcrumb_scroll_) ||
        !add(breadcrumb_scroll_, breadcrumb_strip_) ||
        !add(page, location_entry_row_) ||
        !add(location_entry_row_, location_field_) ||
        !add(location_entry_row_, location_entry_actions_) ||
        !add(location_entry_actions_, location_go_button_) ||
        !add(location_entry_actions_, location_cancel_button_) ||
        !add(page, new_folder_form_) ||
        !add(new_folder_form_, new_folder_field_) ||
        !add(new_folder_form_, new_folder_actions) ||
        !add(new_folder_actions, new_folder_create_button_) ||
        !add(new_folder_actions, new_folder_cancel_button_) ||
        !add(page, file_options_button_) || !add(page, filter_controls_) ||
        !add(filter_controls_, search_sort_controls) ||
        !add(search_sort_controls, search_field_) ||
        !add(search_sort_controls, sort_dropdown_) ||
        !add(filter_controls_, toggle_filter_controls) ||
        !add(toggle_filter_controls, hidden_switch_) ||
        !add(toggle_filter_controls, details_switch_) ||
        !add(toggle_filter_controls, storage_toggle_button_) ||
        (choices_panel != nullptr && !add(filter_controls_, choices_panel)) ||
        !add(page, storage_view_widget_) ||
        !add(page, browser_body_) || !add(browser_body_, entries_list_) ||
        !add(browser_body_, expanded_preview_slot_) ||
        !add(expanded_preview_slot_, preview_panel_) ||
        !add(preview_panel_, preview_content) ||
        !add(preview_content, preview_header) ||
        !add(preview_header, preview_heading_) ||
        !add(preview_header, preview_close_) ||
        !add(preview_content, preview_viewport) ||
        plainroot_ui_scroll_area_set_keyboard_navigation_v1(preview_viewport, 1U) !=
            PLAINROOT_UI_RESULT_OK ||
        !add(preview_viewport, preview_body) ||
        !add(preview_body, preview_widget_) ||
        !add(preview_body, preview_info_) ||
        !add(footer_padding, footer) || !add(footer, status_label_) ||
        !add(footer, footer_fields) ||
        (show_filename_entry && !add(footer_fields, filename_row)) ||
        (filter_dropdown_ != nullptr && !add(footer_fields, filter_dropdown_)) ||
        !add(footer, footer_row) || !add(footer_row, selected_label_) ||
        !add(footer_row, footer_end) || !add(footer_end, footer_actions) ||
        !add(footer_actions, cancel_button) ||
        !add(footer_actions, select) ||
        plainroot_ui_context_set_root_v1(context_, root) !=
            PLAINROOT_UI_RESULT_OK)
      return false;

    (void)plainroot_ui_widget_set_visible_v1(expanded_preview_slot_, 0U);
    (void)plainroot_ui_adaptive_box_set_fit_v1(location_row, 1U);
    (void)plainroot_ui_adaptive_box_set_fit_v1(toggle_filter_controls, 1U);
    (void)plainroot_ui_adaptive_box_set_fit_v1(footer_row, 1U);
    (void)plainroot_ui_adaptive_box_set_fit_v1(footer_fields, 1U);
    (void)plainroot_ui_widget_set_visible_v1(
        footer_fields, show_filename_entry || filter_dropdown_ != nullptr);
    if (show_filename_entry) {
      (void)plainroot_ui_widget_set_flex_v1(filename_row, 1.0F);
      (void)plainroot_ui_adaptive_box_set_fit_v1(filename_row, 1U);
    }
    ui_ready_ = true;
    storage_bridge_ = std::make_unique<detail::StorageBridge>(
        application_,
        [this](detail::StorageCatalog catalog) {
          apply_storage_catalog(std::move(catalog));
        },
        [this](detail::StorageOperationUpdate update) {
          apply_storage_operation(update);
        },
        [this](detail::NetworkOperationUpdate update) {
          apply_network_operation(std::move(update));
        },
        [this](detail::StorageServiceError error) {
          apply_storage_error(error);
        });
    if (!storage_bridge_->ready())
      set_storage_status(tr("Storage locations are unavailable."));
    else
      refresh_storage();
    return true;
  }

  void set_window(plainroot_toolkit_window *window) {
    plainroot_toolkit_tile_images_destroy_v1(tile_images_);
    tile_images_ = plainroot_toolkit_tile_images_create_v1(window, page_scroll_);
    window_ = window;
    if (preview_ != nullptr)
      plainroot_toolkit_file_preview_set_window_v1(preview_, window_);
    if (file_actions_ != nullptr)
      plainroot_toolkit_file_actions_set_window_v1(
          file_actions_, window_,
          plainroot_i18n_get_layout_direction_v1() == PLAINROOT_I18N_LAYOUT_DIRECTION_RTL
              ? PLAINROOT_UI_TEXT_RTL : PLAINROOT_UI_TEXT_LTR);
    if (window_ != nullptr) {
      if (plainroot_toolkit_window_set_resize_callback_v1(
              window_, &Impl::window_resized, this) !=
          PLAINROOT_TOOLKIT_RESULT_OK)
        detail::trace("unable to register responsive browser layout");
      (void)plainroot_toolkit_window_set_ready_callback_v1(
          window_, &Impl::window_ready, this);
      std::array<plainroot_toolkit_shortcut_v1, 4> shortcuts{};
      shortcuts[0] = {sizeof(shortcuts[0]), "filechooser.back", nullptr,
          PLAINROOT_TOOLKIT_KEY_BACKSPACE, 0, 0,
          [](void *data, auto *, auto *, const char *) { static_cast<Impl *>(data)->go_back(); }, this};
      size_t shortcut_count = 1U;
      const std::string cancel_description = tr("Cancel");
      if (completion_ != nullptr) {
        auto &shortcut = shortcuts[shortcut_count++];
        shortcut = {sizeof(shortcut), "filechooser.cancel",
                    cancel_description.c_str(), PLAINROOT_TOOLKIT_KEY_ESCAPE,
                    0, 0, &Impl::cancel_shortcut, this};
      }
      const std::string location_description = tr("Enter a location");
      uint32_t key = 0U;
      uint32_t modifiers = 0U;
      if (plainroot_toolkit_shortcut_parse_v1("Ctrl+L", &key, &modifiers) ==
          PLAINROOT_TOOLKIT_RESULT_OK) {
        auto &shortcut = shortcuts[shortcut_count++];
        shortcut.struct_size = sizeof(shortcut);
        shortcut.action_id = "filechooser.enter-location";
        shortcut.description = location_description.c_str();
        shortcut.key = key;
        shortcut.modifiers = modifiers;
        shortcut.callback = &Impl::location_shortcut;
        shortcut.user_data = this;
      }
      if (!accept_label_mnemonic_.empty()) {
        const std::string mnemonic_chord = "Alt+" + accept_label_mnemonic_;
        if (plainroot_toolkit_shortcut_parse_v1(
                mnemonic_chord.c_str(), &key, &modifiers) ==
            PLAINROOT_TOOLKIT_RESULT_OK) {
          auto &shortcut = shortcuts[shortcut_count++];
          shortcut.struct_size = sizeof(shortcut);
          shortcut.action_id = "filechooser.accept-mnemonic";
          shortcut.description = accept_label_display_.c_str();
          shortcut.key = key;
          shortcut.modifiers = modifiers;
          shortcut.callback = &Impl::accept_shortcut;
          shortcut.user_data = this;
        }
      }
      if (shortcut_count != 0U &&
          plainroot_toolkit_window_set_shortcuts_v1(
              window_, shortcuts.data(), shortcut_count) !=
              PLAINROOT_TOOLKIT_RESULT_OK)
        detail::trace("unable to register chooser keyboard shortcuts");
    }
  }

  void set_title(std::string title) { requested_title_ = std::move(title); }

  void set_recent_application_id(std::string application_id) {
    recent_application_id_ = std::move(application_id);
  }

  void record_recent_paths(const std::vector<std::string> &paths,
                           bool allow_missing) {
    if (paths.empty())
      return;
    const char *data_directory = g_get_user_data_dir();
    loader_.record_recent(
        paths, std::string(data_directory == nullptr ? "" : data_directory) +
                   "/recently-used.xbel",
        recent_application_id_, allow_missing);
  }

  void set_select_directory(bool select_directory) {
    select_directory_ = select_directory;
  }

  void set_allow_multiple(bool allow_multiple) {
    allow_multiple_ = allow_multiple;
  }

  void set_filters(std::vector<BrowserFilter> filters,
                   int32_t selected_filter) {
    filters_ = std::move(filters);
    if (filters_.empty()) {
      selected_filter_index_ = -1;
    } else if (selected_filter >= 0 &&
               static_cast<size_t>(selected_filter) < filters_.size()) {
      selected_filter_index_ = selected_filter;
    } else {
      selected_filter_index_ = 0;
    }
  }

  void set_choices(std::vector<BrowserChoice> choices) {
    choices_ = std::move(choices);
    choice_selections_.clear();
    choice_selections_.reserve(choices_.size());
    for (const BrowserChoice &choice : choices_) {
      std::string value = choice.initial_selection;
      if (choice.options.empty()) {
        if (value.empty())
          value = "false";
      } else if (value.empty()) {
        value = choice.options.front().id;
      }
      choice_selections_.push_back({choice.id, std::move(value)});
    }
  }

  void set_allow_read_only(bool allow_read_only) {
    allow_read_only_ = allow_read_only;
  }

  void set_save_file(bool save_file) { save_file_ = save_file; }

  void set_save_files(std::vector<std::string> filenames) {
    save_files_ = std::move(filenames);
  }

  void set_initial_filename(std::string filename) {
    initial_filename_ = std::move(filename);
    if (filename_field_ != nullptr)
      set_label(filename_field_, initial_filename_);
  }

  void set_accept_label(std::string label) { accept_label_ = std::move(label); }

  void cancel() {
    if (finished_)
      return;
    finished_ = true;
    if (completion_ != nullptr)
      completion_(completion_user_data_, false, writable_, {}, nullptr, {});
    else if (application_ != nullptr)
      plainroot_toolkit_application_quit(application_);
  }

  void go_back() {
    if (current_path_.empty()) return;
    focus_listing_after_load_ = true;
    if (recent_mode_) { navigate(current_path_, false); return; }
    if (!history_.empty()) {
      auto path = std::move(history_.back());
      history_.pop_back();
      if (path.empty()) show_recent(false);
      else navigate(std::move(path), false);
    } else {
      auto path = parent_path(current_path_);
      if (path != current_path_) navigate(std::move(path), false);
      else focus_listing_after_load_ = false;
    }
  }

  void navigate(std::string path, bool record = true) {
    if (path.empty() || path.front() != '/') {
      set_status(tr("Choose an absolute directory path."));
      return;
    }
    uint8_t location_visible = 0;
    if (location_entry_row_ != nullptr)
      (void)plainroot_ui_widget_get_visible_v1(location_entry_row_,
                                               &location_visible);
    if (location_visible != 0U || location_request_pending_)
      close_location_entry(false);
    ++folder_create_request_id_;
    folder_creation_pending_ = false;
    set_folder_creation_controls_enabled(true);
    if (new_folder_field_ != nullptr)
      (void)plainroot_ui_widget_set_text_v1(new_folder_field_, "", 0U);
    if (new_folder_form_ != nullptr)
      (void)plainroot_ui_widget_set_visible_v1(new_folder_form_, 0U);
    if (record && !current_path_.empty() && (current_path_ != path || recent_mode_))
      history_.push_back(recent_mode_ ? "" : current_path_);
    current_path_ = std::move(path);
    recent_mode_ = false;
    stop_directory_watch();
    start_directory_watch();
    sync_place_selection();
    sort_order_ = detail::DirectorySortOrder::name_ascending;
    if (recent_sort_option_ != nullptr)
      (void)plainroot_ui_widget_set_visible_v1(recent_sort_option_, 0U);
    initializing_sort_dropdown_ = true;
    (void)plainroot_ui_dropdown_set_value_v1(sort_dropdown_, 0);
    initializing_sort_dropdown_ = false;
    refresh_bookmark_button();
    new_folder_created_ = false;
    render_breadcrumbs();
    if (!save_file_ && filename_field_ != nullptr) {
      initial_filename_.clear();
      set_label(filename_field_, initial_filename_);
    }
    request_directory_load(false);
  }

  void update_viewport(float width, float height) {
    update_browser_layout(width, height);
  }

private:
  void start_directory_watch() {
    watch_ = plainroot_toolkit_directory_watch_create_v1(current_path_.c_str(),
        [](void *data, int unavailable) {
          auto &self = *static_cast<Impl *>(data);
          if (unavailable) self.stop_directory_watch();
          self.refresh_listing();
        }, this);
  }

  void stop_directory_watch() {
    plainroot_toolkit_directory_watch_destroy_v1(watch_);
    watch_ = nullptr;
    refresh_again_ = false;
  }

  void refresh_listing() {
    if (recent_mode_) return;
    if (directory_loading_) { refresh_again_ = true; return; }
    request_directory_load(true, true);
  }

  void request_directory_load(bool preserve_selection, bool background = false) {
    background_listing_ = background;
    refresh_again_ = false;
    if (!preserve_selection) {
      (void)plainroot_ui_scroll_area_set_offset_v1(page_scroll_, 0.0F, 0.0F);
      selected_path_.clear();
      pending_action_menu_path_.clear();
      selected_kind_ = PLAINROOT_CORE_FS_ENTRY_UNKNOWN;
      selected_paths_.clear();
      range_anchor_.clear();
      pending_symlink_selections_.clear();
      clear_preview();
    }
    if (!background) {
      ++generation_;
      entries_.clear();
      entries_mime_classified_ = false;
      mime_database_available_ = false;
      entries_metadata_collected_ = false;
    }
    directory_loading_ = true;
    const bool classify_mime = selected_filter_has_mime() ||
                               is_type_sort(sort_order_) || details_visible_;
    if (!preserve_selection) {
      if (allow_multiple_) {
        update_selection_summary();
      } else {
        set_label(selected_label_,
                  tr(!save_files_.empty()
                         ? "The selected folder will be used to save these files."
                         : (select_directory_
                                ? "The current folder will be returned."
                                : (save_file_
                                       ? "Enter a name for the file to save."
                                       : "No file selected"))));
      }
    }
    if (recent_mode_) {
      set_status(tr("Loading recent files…"));
      const gchar *data_directory = g_get_user_data_dir();
      const std::string xbel = std::string(data_directory == nullptr ? "" : data_directory) + "/recently-used.xbel";
      loader_.request_recent(xbel, generation_, classify_mime);
    } else {
      if (!background) set_status(tr("Loading folder…"));
      loader_.request(current_path_, generation_, classify_mime,
                      details_visible_ ||
                          needs_directory_metadata(sort_order_));
    }
    if (!background) {
      schedule_render();
      request_redraw();
    }
  }

  void inspect_symlink(const std::string &path) {
    set_status(tr("Checking link…"));
    loader_.inspect_symlink(path, generation_);
    request_redraw();
  }

  void inspect_symlink_selection(const std::string &path) {
    const uint64_t request_id = ++symlink_selection_request_id_;
    pending_symlink_selections_.emplace(request_id, path);
    loader_.inspect_symlink(path, generation_, true, request_id);
    set_status(tr("Checking link…"));
    request_redraw();
  }

  void set_folder_creation_controls_enabled(bool enabled) {
    const uint32_t value = enabled ? 1U : 0U;
    if (new_folder_button_ != nullptr)
      (void)plainroot_ui_widget_set_enabled_v1(new_folder_button_, value);
    if (new_folder_menu_item_ != nullptr)
      (void)plainroot_ui_widget_set_enabled_v1(new_folder_menu_item_, value);
    if (new_folder_field_ != nullptr)
      (void)plainroot_ui_widget_set_enabled_v1(new_folder_field_, value);
    if (new_folder_create_button_ != nullptr)
      (void)plainroot_ui_widget_set_enabled_v1(new_folder_create_button_,
                                               value);
    if (new_folder_cancel_button_ != nullptr)
      (void)plainroot_ui_widget_set_enabled_v1(new_folder_cancel_button_,
                                               value);
  }

  using ButtonCallback = void (*)(void *, plainroot_ui_widget *);

  static bool add(plainroot_ui_widget *parent, plainroot_ui_widget *child) {
    return parent != nullptr && child != nullptr &&
           plainroot_ui_widget_add_child_v1(parent, child) ==
               PLAINROOT_UI_RESULT_OK;
  }

  static void set_text_button_style(plainroot_ui_widget *button) {
    if (button != nullptr)
      (void)plainroot_ui_button_set_style_v1(
          button, PLAINROOT_UI_BUTTON_STYLE_TEXT);
  }

  plainroot_ui_widget *make_label(const char *message, float flex) {
    const std::string text = tr(message);
    return plainroot_ui_label_create_v1(context_, text.c_str(),
                                        static_cast<uint32_t>(text.size()),
                                        PLAINROOT_UI_COLOR_ON_SURFACE_V3, flex);
  }

  void set_accessible_name(plainroot_ui_widget *widget,
                           const std::string &name) {
    if (widget != nullptr)
      (void)plainroot_ui_widget_set_accessible_name_v1(
          widget, name.c_str(), static_cast<uint32_t>(name.size()));
  }

  plainroot_ui_widget *make_button(const char *message,
                                   ButtonCallback callback) {
    const std::string text = tr(message);
    return plainroot_ui_button_create_v1(context_, text.c_str(),
                                         static_cast<uint32_t>(text.size()),
                                         0.0F, callback, this);
  }

  plainroot_ui_widget *make_icon_button(uint32_t icon, const char *message,
                                       ButtonCallback callback) {
    const std::string label = tr(message);
    const auto length = static_cast<uint32_t>(label.size());
    auto *button = plainroot_ui_icon_button_create_v1(
        context_, icon, label.c_str(), length, 0.0F, callback, this);
    (void)plainroot_ui_widget_set_tooltip_v1(button, label.c_str(), length);
    return button;
  }

  plainroot_ui_widget *make_view_toggle(uint32_t icon, const char *message,
                                       bool checked,
                                       plainroot_ui_value_changed_fn callback) {
    const std::string label = tr(message);
    const auto length = static_cast<uint32_t>(label.size());
    auto *button = plainroot_ui_toggle_icon_button_create_v1(
        context_, icon, label.c_str(), length, checked, 0.0F, callback, this);
    (void)plainroot_ui_widget_set_tooltip_v1(button, label.c_str(), length);
    return button;
  }

  plainroot_ui_widget *make_action_button(const std::string &label,
                                         ButtonCallback callback) {
    return plainroot_ui_button_create_v1(
        context_, label.c_str(), static_cast<uint32_t>(label.size()), 0.0F,
        callback, this);
  }

  static void up_activated(void *user_data, plainroot_ui_widget *) {
    auto &self = *static_cast<Impl *>(user_data);
    if (self.recent_mode_) {
      self.navigate(self.current_path_);
      return;
    }
    self.navigate(parent_path(self.current_path_));
  }

  static void location_activated(void *user_data, plainroot_ui_widget *) {
    static_cast<Impl *>(user_data)->toggle_location_entry();
  }

  static void location_shortcut(void *user_data,
                                plainroot_toolkit_application *,
                                plainroot_toolkit_window *, const char *) {
    static_cast<Impl *>(user_data)->toggle_location_entry();
  }

  static void cancel_shortcut(void *user_data,
                              plainroot_toolkit_application *,
                              plainroot_toolkit_window *, const char *) {
    auto &self = *static_cast<Impl *>(user_data);
    uint8_t modal_open = 0;
    if (plainroot_ui_context_has_modal_v1(self.context_, &modal_open) ==
            PLAINROOT_UI_RESULT_OK && modal_open == 0)
      self.cancel();
  }

  static void accept_shortcut(void *user_data,
                              plainroot_toolkit_application *,
                              plainroot_toolkit_window *, const char *) {
    accept_activated(user_data, nullptr);
  }

  static void location_go_activated(void *user_data, plainroot_ui_widget *) {
    static_cast<Impl *>(user_data)->submit_location_entry();
  }

  static void location_cancel_activated(void *user_data,
                                        plainroot_ui_widget *) {
    static_cast<Impl *>(user_data)->close_location_entry(true);
  }

  void toggle_location_entry() {
    uint8_t visible = 0;
    if (location_entry_row_ != nullptr)
      (void)plainroot_ui_widget_get_visible_v1(location_entry_row_, &visible);
    if (visible != 0U) {
      close_location_entry(true);
      return;
    }
    const std::string current = detail::location_path_to_utf8(current_path_);
    set_label(location_field_, current);
    (void)plainroot_ui_widget_set_visible_v1(location_entry_row_, 1U);
    if (location_field_ != nullptr)
      (void)plainroot_ui_widget_accessibility_perform_action_v1(
          location_field_, PLAINROOT_UI_ACCESSIBILITY_ACTION_FOCUS);
    request_redraw();
  }

  void close_location_entry(bool restore_focus) {
    ++location_request_id_;
    location_request_pending_ = false;
    if (location_go_button_ != nullptr)
      (void)plainroot_ui_widget_set_enabled_v1(location_go_button_, 1U);
    if (location_entry_row_ != nullptr)
      (void)plainroot_ui_widget_set_visible_v1(location_entry_row_, 0U);
    if (restore_focus && location_button_ != nullptr)
      (void)plainroot_ui_widget_accessibility_perform_action_v1(
          location_button_, PLAINROOT_UI_ACCESSIBILITY_ACTION_FOCUS);
    request_redraw();
  }

  void submit_location_entry() {
    if (location_request_pending_ || location_field_ == nullptr)
      return;
    const char *value = nullptr;
    uint32_t length = 0;
    if (plainroot_ui_text_field_get_text_v1(location_field_, &value, &length) !=
            PLAINROOT_UI_RESULT_OK ||
        (value == nullptr && length != 0U)) {
      set_status(tr("Enter a location path."));
      request_redraw();
      return;
    }
    const auto resolution = detail::resolve_location_path(
        current_path_, std::string_view(value == nullptr ? "" : value, length),
        g_get_home_dir() == nullptr ? std::string_view{}
                                    : std::string_view(g_get_home_dir()));
    if (resolution.status != detail::LocationPathStatus::valid) {
      set_status(tr("Enter a location path."));
      request_redraw();
      return;
    }
    location_request_pending_ = true;
    ++location_request_id_;
    (void)plainroot_ui_widget_set_enabled_v1(location_go_button_, 0U);
    set_status(tr("Checking location…"));
    loader_.inspect_location(resolution.path, generation_,
                             location_request_id_);
    request_redraw();
  }

  void apply_location_result(detail::DirectoryResult result) {
    if (result.request_id != location_request_id_ ||
        result.generation != generation_)
      return;
    location_request_pending_ = false;
    if (location_go_button_ != nullptr)
      (void)plainroot_ui_widget_set_enabled_v1(location_go_button_, 1U);

    if (result.result == PLAINROOT_CORE_FS_OK &&
        result.inspected_kind == PLAINROOT_CORE_FS_ENTRY_DIRECTORY) {
      close_location_entry(false);
      navigate(std::move(result.path));
      return;
    }
    if (result.result == PLAINROOT_CORE_FS_OK &&
        result.inspected_kind == PLAINROOT_CORE_FS_ENTRY_REGULAR_FILE) {
      activate_location_file(std::move(result.path));
      return;
    }
    if (save_file_ && result.native_code == ENOENT) {
      set_save_target_from_location(result.path);
      return;
    }
    set_status(tr("Unable to open this location."));
    request_redraw();
  }

  void set_save_target_from_location(const std::string &path) {
    const size_t separator = path.find_last_of('/');
    if (separator == std::string::npos || separator + 1U >= path.size()) {
      set_status(tr("Enter a location path."));
      request_redraw();
      return;
    }
    const std::string directory =
        separator == 0U ? "/" : path.substr(0, separator);
    const std::string filename = display_path(path.substr(separator + 1U));
    close_location_entry(false);
    navigate(directory);
    initial_filename_ = filename;
    set_label(filename_field_, initial_filename_);
    set_status(tr("File name entered. Choose Save to check it."));
    request_redraw();
  }

  void activate_location_file(std::string path) {
    if (save_file_) {
      set_save_target_from_location(path);
      return;
    }
    if (select_directory_ || !save_files_.empty()) {
      set_status(tr("This item cannot be selected here."));
      request_redraw();
      return;
    }
    close_location_entry(false);
    if (allow_multiple_) {
      if (std::find(selected_paths_.begin(), selected_paths_.end(), path) ==
          selected_paths_.end())
        selected_paths_.push_back(path);
      request_preview(path);
      update_selection_summary();
      set_status(tr("File selected. Choose Open to return it."));
      request_redraw();
      return;
    }
    EntryAction action{this, std::move(path),
                       PLAINROOT_CORE_FS_ENTRY_REGULAR_FILE};
    entry_activated(&action, nullptr);
  }

  static void recent_activated(void *user_data, plainroot_ui_widget *) {
    static_cast<Impl *>(user_data)->show_recent(true);
  }

  void show_recent(bool record) {
    auto &self = *this;
    self.stop_directory_watch();
    if (record && !self.recent_mode_ && !self.current_path_.empty())
      self.history_.push_back(self.current_path_);
    self.recent_mode_ = true;
    self.sync_place_selection();
    self.sort_order_ = detail::DirectorySortOrder::recent_first;
    if (self.recent_sort_option_ != nullptr)
      (void)plainroot_ui_widget_set_visible_v1(self.recent_sort_option_, 1U);
    self.initializing_sort_dropdown_ = true;
    (void)plainroot_ui_dropdown_set_value_v1(
        self.sort_dropdown_,
        static_cast<int32_t>(detail::DirectorySortOrder::recent_first));
    self.initializing_sort_dropdown_ = false;
    self.render_breadcrumbs();
    self.request_directory_load(false);
  }

  void initialize_places() {
    bookmarks_available_ = detail::read_gtk_bookmarks(bookmarks_);
    rebuild_places_model();
  }

  void rebuild_places_model() {
    places_.clear();
    places_.push_back({tr("Home"), g_get_home_dir(), PLAINROOT_UI_ICON_HOME});
    places_.push_back({tr("Recent"), {}, PLAINROOT_UI_ICON_HISTORY});
    places_.push_back({tr("File system"), "/", PLAINROOT_UI_ICON_HARD_DRIVE});
    const struct {
      const char *label;
      GUserDirectory directory;
      uint32_t icon;
    } user_directories[] = {
        {"Desktop", G_USER_DIRECTORY_DESKTOP, PLAINROOT_UI_ICON_DESKTOP_WINDOWS},
        {"Documents", G_USER_DIRECTORY_DOCUMENTS, PLAINROOT_UI_ICON_INSERT_DRIVE_FILE},
        {"Downloads", G_USER_DIRECTORY_DOWNLOAD, PLAINROOT_UI_ICON_DOWNLOAD},
        {"Music", G_USER_DIRECTORY_MUSIC, PLAINROOT_UI_ICON_MUSIC_NOTE},
        {"Pictures", G_USER_DIRECTORY_PICTURES, PLAINROOT_UI_ICON_IMAGE},
        {"Videos", G_USER_DIRECTORY_VIDEOS, PLAINROOT_UI_ICON_MOVIE},
    };

    for (const auto &entry : user_directories) {
      const char *path = g_get_user_special_dir(entry.directory);
      if (path == nullptr || path[0] != '/' ||
          !g_file_test(path, G_FILE_TEST_IS_DIR))
        continue;
      const bool already_added = std::any_of(
          places_.begin(), places_.end(), [path](const Place &place) {
            return place.path == path;
          });
      if (!already_added)
        places_.push_back({tr(entry.label), path, entry.icon});
    }

    for (const detail::Bookmark &bookmark : bookmarks_) {
      if (bookmark.path.empty())
        continue;
      const bool already_added = std::any_of(
          places_.begin(), places_.end(), [&bookmark](const Place &place) {
            return detail::canonical_local_path(place.path) == bookmark.path;
          });
      if (!already_added)
        places_.push_back(
            {detail::bookmark_display_name(bookmark), bookmark.path,
             PLAINROOT_UI_ICON_BOOKMARK});
    }
  }

  bool populate_place_options() {
    for (const auto &[option, item] : place_widgets_) {
      (void)plainroot_ui_widget_remove_child_v1(places_dropdown_, option);
      (void)plainroot_ui_widget_remove_child_v1(places_drawer_, item);
      (void)plainroot_ui_widget_destroy_subtree_v1(option);
      (void)plainroot_ui_widget_destroy_subtree_v1(item);
    }
    place_widgets_.clear();
    const auto add_place = [this](const Place &place, int32_t index) {
      const auto length = static_cast<uint32_t>(place.label.size());
      auto *option = plainroot_ui_list_box_option_create_v1(
          context_, place.label.c_str(), length, index, 0.0F);
      auto *item = plainroot_ui_navigation_drawer_item_create_v2(
          context_, places_rail_ ? "" : place.label.c_str(),
          places_rail_ ? 0U : length, index, place.icon, 0.0F);
      if (!add(places_dropdown_, option) || !add(places_drawer_, item))
        return false;
      set_accessible_name(item, place.label);
      (void)plainroot_ui_widget_set_tooltip_v1(item, place.label.c_str(), length);
      place_widgets_.emplace_back(option, item);
      if (index == -1) {
        // Direct paths can be outside every saved place.
        (void)plainroot_ui_widget_set_visible_v1(option, 0U);
        (void)plainroot_ui_widget_set_visible_v1(item, 0U);
      }
      return true;
    };
    if (!add_place({tr("Places"), {}, 0}, -1))
      return false;
    for (size_t index = 0; index < places_.size(); ++index) {
      if (index > static_cast<size_t>(std::numeric_limits<int32_t>::max()) ||
          !add_place(places_[index], static_cast<int32_t>(index)))
        return false;
    }
    sync_place_selection();
    return true;
  }

  void sync_place_selection() {
    const std::string current = detail::canonical_local_path(current_path_);
    int32_t selected = -1;
    for (size_t index = 0; index < places_.size(); ++index) {
      const auto &path = places_[index].path;
      if (path.empty() ? recent_mode_ : (!recent_mode_ && path == current)) {
        selected = static_cast<int32_t>(index);
        break;
      }
    }
    initializing_places_dropdown_ = true;
    (void)plainroot_ui_dropdown_set_value_v1(places_dropdown_, selected);
    (void)plainroot_ui_navigation_drawer_set_value_v1(places_drawer_, selected);
    initializing_places_dropdown_ = false;
  }

  bool current_path_is_bookmarked() const {
    if (current_path_.empty())
      return false;
    const std::string current =
        detail::canonical_local_path(current_path_);
    return !current.empty() &&
           std::any_of(bookmarks_.begin(), bookmarks_.end(),
                       [&current](const detail::Bookmark &bookmark) {
                         return bookmark.path == current;
                       });
  }

  void refresh_bookmark_button() {
    const bool bookmarked = current_path_is_bookmarked();
    const std::string label =
        tr(bookmarked ? "Remove bookmark" : "Bookmark folder");
    const bool enabled = bookmarks_available_ && !current_path_.empty();
    const auto update_item = [&label, enabled](plainroot_ui_widget *item) {
      if (item == nullptr)
        return;
      set_label(item, label);
      (void)plainroot_ui_widget_set_accessible_name_v1(
          item, label.c_str(), static_cast<uint32_t>(label.size()));
      (void)plainroot_ui_widget_set_enabled_v1(item, enabled ? 1U : 0U);
    };
    update_item(bookmark_button_);
    update_item(bookmark_menu_item_);
  }

  static void more_actions_activated(void *user_data, plainroot_ui_widget *) {
    auto &self = *static_cast<Impl *>(user_data);
    uint32_t open = 0U;
    if (self.more_actions_menu_ != nullptr &&
        plainroot_ui_menu_get_open_v1(self.more_actions_menu_, &open) ==
            PLAINROOT_UI_RESULT_OK) {
      (void)plainroot_ui_menu_set_open_v1(self.more_actions_menu_,
                                          open == 0U ? 1U : 0U);
      self.request_redraw();
    }
  }

  static void background_actions_activated(void *user_data, plainroot_ui_widget *) {
    auto &self = *static_cast<Impl *>(user_data);
    if (self.file_actions_ != nullptr && self.more_actions_button_ != nullptr)
      plainroot_toolkit_file_actions_show_v1(self.file_actions_, self.more_actions_button_,
                                            nullptr, self.current_path_.c_str());
  }

  static void file_action_event(void *user_data, uint32_t event,
                                const char *path, const char *message) {
    auto &self = *static_cast<Impl *>(user_data);
    if (event == PLAINROOT_TOOLKIT_FILE_ACTION_OPEN && path != nullptr) {
      const std::string selected(path);
      auto kind = selected == self.selected_path_ ? self.selected_kind_
                                                   : PLAINROOT_CORE_FS_ENTRY_UNKNOWN;
      for (const auto &entry : self.entries_) {
        const auto entry_path = entry.path.empty() ? join_path(self.current_path_, entry.name)
                                                   : entry.path;
        if (entry_path == selected) { kind = entry.kind; break; }
      }
      self.open_entry(selected, kind);
    } else if (event == PLAINROOT_TOOLKIT_FILE_ACTION_CHANGED && path != nullptr &&
               self.current_path_ == path) {
      self.refresh_listing();
    } else if (event == PLAINROOT_TOOLKIT_FILE_ACTION_ERROR && message != nullptr) {
      self.set_status(message);
      self.request_redraw();
    } else if (event == PLAINROOT_TOOLKIT_FILE_ACTION_REDRAW) {
      self.request_redraw();
    }
  }

  static void bookmark_activated(void *user_data, plainroot_ui_widget *) {
    auto &self = *static_cast<Impl *>(user_data);
    if (!self.bookmarks_available_ || self.current_path_.empty()) {
      self.set_status(tr("Unable to save bookmarks."));
      self.request_redraw();
      return;
    }

    const std::string current =
        detail::canonical_local_path(self.current_path_);
    if (current.empty()) {
      self.set_status(tr("Unable to save bookmarks."));
      self.request_redraw();
      return;
    }

    std::vector<detail::Bookmark> updated = self.bookmarks_;
    const size_t original_size = updated.size();
    std::erase_if(updated, [&current](const detail::Bookmark &bookmark) {
      return bookmark.path == current;
    });
    const bool removing = original_size != updated.size();
    if (!removing) {
      detail::Bookmark bookmark;
      if (!detail::make_local_bookmark(current, bookmark)) {
        self.set_status(tr("Unable to save bookmarks."));
        self.request_redraw();
        return;
      }
      updated.push_back(std::move(bookmark));
    }

    if (!detail::write_gtk_bookmarks(updated)) {
      self.set_status(tr("Unable to save bookmarks."));
      self.request_redraw();
      return;
    }

    self.bookmarks_ = std::move(updated);
    self.rebuild_places_model();
    if (!self.populate_place_options()) {
      self.set_status(tr("Unable to save bookmarks."));
      self.request_redraw();
      return;
    }
    self.refresh_bookmark_button();
    self.set_status(tr(removing ? "Bookmark removed." : "Bookmark added."));
    self.request_redraw();
  }

  static void place_changed(void *user_data, plainroot_ui_widget *widget) {
    auto &self = *static_cast<Impl *>(user_data);
    if (self.initializing_places_dropdown_)
      return;
    int32_t selected = -1;
    uint32_t has_value = 0;
    const auto result = widget == self.places_drawer_
        ? plainroot_ui_navigation_drawer_get_value_v1(widget, &selected, &has_value)
        : plainroot_ui_dropdown_get_value_v1(widget, &selected, &has_value);
    if (result != PLAINROOT_UI_RESULT_OK || has_value == 0U || selected < 0 ||
        static_cast<size_t>(selected) >= self.places_.size())
      return;
    const auto &path = self.places_[static_cast<size_t>(selected)].path;
    if (path.empty())
      recent_activated(user_data, nullptr);
    else
      self.navigate(path);
  }

  static void new_folder_activated(void *user_data, plainroot_ui_widget *) {
    auto &self = *static_cast<Impl *>(user_data);
    if (self.folder_creation_pending_)
      return;
    uint8_t visible = 0;
    if (self.new_folder_form_ == nullptr ||
        plainroot_ui_widget_get_visible_v1(self.new_folder_form_, &visible) !=
            PLAINROOT_UI_RESULT_OK)
      return;
    if (plainroot_ui_widget_set_visible_v1(self.new_folder_form_,
                                           visible == 0U ? 1U : 0U) !=
        PLAINROOT_UI_RESULT_OK)
      return;
    if (visible == 0U)
      self.set_status("");
    self.request_redraw();
  }

  static void cancel_create_folder_activated(void *user_data,
                                             plainroot_ui_widget *) {
    auto &self = *static_cast<Impl *>(user_data);
    if (self.folder_creation_pending_)
      return;
    ++self.folder_create_request_id_;
    self.folder_creation_pending_ = false;
    if (self.new_folder_field_ != nullptr)
      (void)plainroot_ui_widget_set_text_v1(self.new_folder_field_, "", 0U);
    if (self.new_folder_form_ != nullptr)
      (void)plainroot_ui_widget_set_visible_v1(self.new_folder_form_, 0U);
    self.set_status("");
    self.request_redraw();
  }

  static void create_folder_activated(void *user_data, plainroot_ui_widget *) {
    auto &self = *static_cast<Impl *>(user_data);
    if (self.folder_creation_pending_)
      return;
    const char *value = nullptr;
    uint32_t length = 0;
    if (self.new_folder_field_ == nullptr ||
        plainroot_ui_text_field_get_text_v1(self.new_folder_field_, &value,
                                            &length) !=
            PLAINROOT_UI_RESULT_OK ||
        (value == nullptr && length != 0U)) {
      self.set_status(tr("Unable to create the folder."));
      self.request_redraw();
      return;
    }

    const std::string name(value == nullptr ? "" : value, length);
    if (name.empty()) {
      self.set_status(tr("Enter a folder name."));
      self.request_redraw();
      return;
    }
    if (name == "." || name == ".." || name.find('/') != std::string::npos) {
      self.set_status(
          tr("Use a folder name without slashes or dot components."));
      self.request_redraw();
      return;
    }
    if (name.size() > NAME_MAX) {
      self.set_status(tr("Folder name is too long."));
      self.request_redraw();
      return;
    }

    const std::string target = join_path(self.current_path_, name);
    self.folder_creation_pending_ = true;
    self.set_folder_creation_controls_enabled(false);
    const uint64_t request_id = ++self.folder_create_request_id_;
    self.loader_.create_directory(target, self.generation_, request_id);
    self.set_status(tr("Creating folder…"));
    self.request_redraw();
  }

  static const char *create_folder_error_message(
      plainroot_core_fs_result_v1 result) {
    if (result == PLAINROOT_CORE_FS_ALREADY_EXISTS)
      return "An item with this name already exists.";
    if (result == PLAINROOT_CORE_FS_PERMISSION_DENIED)
      return "You do not have permission to create a folder here.";
    if (result == PLAINROOT_CORE_FS_READ_ONLY)
      return "This location is read-only.";
    if (result == PLAINROOT_CORE_FS_NO_SPACE)
      return "There is not enough space to create a folder.";
    if (result == PLAINROOT_CORE_FS_NOT_FOUND ||
        result == PLAINROOT_CORE_FS_NOT_DIRECTORY)
      return "The current folder is no longer available.";
    return "Unable to create the folder.";
  }

  void apply_create_folder_result(detail::DirectoryResult result) {
    if (result.generation != generation_ ||
        result.request_id != folder_create_request_id_ ||
        !folder_creation_pending_)
      return;
    folder_creation_pending_ = false;
    set_folder_creation_controls_enabled(true);
    if (result.result != PLAINROOT_CORE_FS_OK) {
      set_status(tr(create_folder_error_message(result.result)));
      request_redraw();
      return;
    }

    (void)plainroot_ui_widget_set_text_v1(new_folder_field_, "", 0U);
    (void)plainroot_ui_widget_set_visible_v1(new_folder_form_, 0U);
    new_folder_created_ = true;
    request_directory_load(true);
    set_status(tr("Folder created."));
    request_redraw();
  }

  static void search_changed(void *user_data, plainroot_ui_widget *widget) {
    auto &self = *static_cast<Impl *>(user_data);
    const char *value = nullptr;
    uint32_t length = 0;
    if (plainroot_ui_text_field_get_text_v1(widget, &value, &length) !=
            PLAINROOT_UI_RESULT_OK ||
        (value == nullptr && length != 0U))
      return;
    self.search_query_.assign(value == nullptr ? "" : value, length);
    self.schedule_render();
  }

  static void hidden_changed(void *user_data, plainroot_ui_widget *widget) {
    auto &self = *static_cast<Impl *>(user_data);
    uint32_t checked = 0;
    if (plainroot_ui_switch_get_checked_v1(widget, &checked) !=
        PLAINROOT_UI_RESULT_OK)
      return;
    self.show_hidden_ = checked != 0;
    self.schedule_render();
  }

  static void details_changed(void *user_data, plainroot_ui_widget *widget) {
    auto &self = *static_cast<Impl *>(user_data);
    if (self.initializing_details_switch_)
      return;
    uint32_t checked = 0;
    if (plainroot_ui_switch_get_checked_v1(widget, &checked) !=
        PLAINROOT_UI_RESULT_OK)
      return;
    self.details_visible_ = checked != 0U;
    if (self.details_visible_ &&
        (!self.entries_metadata_collected_ ||
         !self.entries_mime_classified_)) {
      self.request_directory_load(true);
      return;
    }
    self.schedule_render();
  }

  static void filter_changed(void *user_data, plainroot_ui_widget *widget) {
    auto &self = *static_cast<Impl *>(user_data);
    if (self.initializing_filter_dropdown_)
      return;
    int32_t selected = -1;
    uint32_t has_value = 0;
    if (plainroot_ui_dropdown_get_value_v1(widget, &selected, &has_value) !=
            PLAINROOT_UI_RESULT_OK ||
        has_value == 0 || selected < 0 ||
        static_cast<size_t>(selected) >= self.filters_.size())
      return;
    self.selected_filter_index_ = selected;
    if (self.selected_filter_has_mime() && !self.entries_mime_classified_) {
      self.request_directory_load(true);
      return;
    }
    self.schedule_render();
    self.request_redraw();
  }

  static void sort_changed(void *user_data, plainroot_ui_widget *widget) {
    auto &self = *static_cast<Impl *>(user_data);
    if (self.initializing_sort_dropdown_)
      return;
    int32_t selected = -1;
    uint32_t has_value = 0;
    if (plainroot_ui_dropdown_get_value_v1(widget, &selected, &has_value) !=
            PLAINROOT_UI_RESULT_OK ||
        has_value == 0 || selected < 0 ||
        selected > static_cast<int32_t>(detail::DirectorySortOrder::recent_first) ||
        (selected == static_cast<int32_t>(
                         detail::DirectorySortOrder::recent_first) &&
         !self.recent_mode_))
      return;
    self.sort_order_ = static_cast<detail::DirectorySortOrder>(selected);
    if (needs_directory_metadata(self.sort_order_)) {
      self.details_visible_ = true;
      self.initializing_details_switch_ = true;
      const auto details_result = plainroot_ui_switch_set_checked_v1(
          self.details_switch_, 1U);
      self.initializing_details_switch_ = false;
      if (details_result != PLAINROOT_UI_RESULT_OK)
        return;
    }
    if ((self.details_visible_ && !self.entries_mime_classified_) ||
        (needs_directory_metadata(self.sort_order_) &&
         !self.entries_metadata_collected_)) {
      self.request_directory_load(true);
      return;
    }
    self.schedule_render();
  }

  static void choice_changed(void *user_data, plainroot_ui_widget *) {
    auto &action = *static_cast<ChoiceAction *>(user_data);
    Impl &self = *action.controller;
    if (self.initializing_choice_controls_ ||
        action.index >= self.choice_selections_.size())
      return;
    std::string value;
    if (self.read_choice_value(action.index, value))
      self.choice_selections_[action.index].value = std::move(value);
  }

  static void read_only_changed(void *user_data, plainroot_ui_widget *widget) {
    auto &self = *static_cast<Impl *>(user_data);
    uint32_t checked = 0U;
    if (plainroot_ui_checkbox_get_checked_v1(widget, &checked) ==
        PLAINROOT_UI_RESULT_OK)
      self.writable_ = checked == 0U;
  }

  static void filename_changed(void *user_data, plainroot_ui_widget *widget) {
    auto &self = *static_cast<Impl *>(user_data);
    const char *value = nullptr;
    uint32_t length = 0;
    if (plainroot_ui_text_field_get_text_v1(widget, &value, &length) !=
            PLAINROOT_UI_RESULT_OK ||
        (value == nullptr && length != 0U))
      return;
    self.initial_filename_.assign(value == nullptr ? "" : value, length);
    if (!self.save_file_ && self.uses_filename_field()) {
      self.selected_path_.clear();
      self.selected_kind_ = PLAINROOT_CORE_FS_ENTRY_UNKNOWN;
      self.update_tile_selection();
      self.clear_preview();
      if (self.initial_filename_.empty()) {
        set_label(self.selected_label_, tr("No file selected"));
        self.set_status("");
      } else {
        set_label(self.selected_label_,
                  join_path(display_path(self.current_path_),
                            self.initial_filename_));
        self.set_status(tr("File name entered. Choose Open to check it."));
      }
      self.request_redraw();
    }
  }

  void select_entry(const EntryAction &action) {
    if (location_request_pending_) close_location_entry(false);
    pending_action_menu_path_.clear();
    selected_path_ = action.path;
    selected_kind_ = action.kind;
    update_tile_selection();
    if (allow_multiple_)
      update_selection_summary();
    else
      set_label(selected_label_, display_path(action.path));
    if (action.kind == PLAINROOT_CORE_FS_ENTRY_DIRECTORY) {
      set_status(tr("Folder selected. Choose Open to enter it."));
      request_preview(action.path, false);
    } else {
      if (filename_field_ != nullptr) {
        const std::string filename = action.path.substr(action.path.find_last_of('/') + 1U);
        initial_filename_ = save_file_ ? filename : display_path(filename);
        set_label(filename_field_, display_path(filename));
      }
      set_status(tr(save_file_ ? "File name copied from the selection."
                               : select_directory_ ? "This item cannot be selected here."
                                                   : "File selected. Choose Open to return it."));
      request_preview(action.path);
    }
    request_redraw();
  }

  static void entry_activated(void *user_data, plainroot_ui_widget *) {
    auto &action = *static_cast<EntryAction *>(user_data);
    action.controller->range_anchor_ = action.path;
    action.controller->select_entry(action);
  }

  static void entry_context_menu(void *user_data, plainroot_ui_widget *) {
    auto &action = *static_cast<EntryAction *>(user_data);
    auto &self = *action.controller;
    if (!self.file_actions_) return;
    self.range_anchor_ = action.path;
    self.select_entry(action);
    auto *anchor = action.control();
    if (action.selection_control) {
      uint32_t checked = 0;
      if (plainroot_ui_checkbox_get_checked_v1(anchor, &checked) != PLAINROOT_UI_RESULT_OK)
        return;
      if (!checked) {
        plainroot_ui_checkbox_set_checked_v1(anchor, 1);
        if (action.kind == PLAINROOT_CORE_FS_ENTRY_SYMLINK) {
          self.pending_action_menu_path_ = action.path;
          return;
        }
      }
    }
    plainroot_toolkit_file_actions_show_v1(self.file_actions_, anchor,
        action.path.c_str(), self.current_path_.c_str());
  }

  static void entry_double_clicked(void *user_data, plainroot_ui_widget *) {
    auto &action = *static_cast<EntryAction *>(user_data);
    action.controller->open_entry(action.path, action.kind);
  }

  void open_entry(const std::string &path, plainroot_core_fs_entry_kind_v1 kind) {
    if (file_actions_ != nullptr) plainroot_toolkit_file_actions_close_v1(file_actions_);
    if (kind == PLAINROOT_CORE_FS_ENTRY_DIRECTORY) {
      focus_listing_after_load_ = true;
      navigate(path);
      return;
    }
    if (kind == PLAINROOT_CORE_FS_ENTRY_SYMLINK || kind == PLAINROOT_CORE_FS_ENTRY_UNKNOWN) {
      inspect_symlink(path);
      return;
    }
    if (select_directory_ || !save_files_.empty()) {
      set_status(tr("This item cannot be selected here."));
      request_redraw();
      return;
    }
    if (allow_multiple_) {
      if (std::find(selected_paths_.begin(), selected_paths_.end(), path) == selected_paths_.end())
        selected_paths_.push_back(path);
      complete_selection(selected_paths_);
      return;
    }
    EntryAction action{this, path, kind};
    select_entry(action);
    if (save_file_) accept_save_file();
    else accept_open_file();
  }

  void update_tile_selection() {
    for (const auto &entry : actions_)
      if (entry->tile != nullptr)
        (void)plainroot_ui_selection_tile_set_selected_v1(
            entry->tile, entry->path == selected_path_);
  }

  template<class Matches>
  EntryAction *select_multiple_entries(Matches matches, bool additive) {
    const std::unordered_set<std::string> previously_selected(selected_paths_.begin(), selected_paths_.end());
    if (!additive) pending_symlink_selections_.clear();
    if (!additive) selected_paths_.clear();
    EntryAction *last_hit = nullptr;
    range_selecting_ = true;
    for (const auto &item : actions_) {
      auto &entry = *item;
      if (!entry.selection_control) continue;
      const bool hit = matches(entry, &item - actions_.data());
      const bool already_selected = previously_selected.contains(entry.path);
      const bool inspect = hit && entry.kind == PLAINROOT_CORE_FS_ENTRY_SYMLINK && !already_selected;
      if (inspect) {
        // Preserve an in-flight link check when extending the selection.
        const auto pending = std::find_if(pending_symlink_selections_.begin(), pending_symlink_selections_.end(),
            [&](const auto &item) { return item.second == entry.path; });
        if (pending == pending_symlink_selections_.end()) inspect_symlink_selection(entry.path);
      }
      const bool check = (hit && !inspect) || (additive && already_selected);
      if (check && (!additive || !already_selected)) selected_paths_.push_back(entry.path);
      plainroot_ui_checkbox_set_checked_v1(entry.selection_control, check);
      if (hit) last_hit = &entry;
    }
    range_selecting_ = false;
    return last_hit;
  }

  static void band_selected(void *data, plainroot_ui_widget *, uint32_t phase,
                            const plainroot_ui_rect_v1 *bounds, uint32_t mods) {
    auto &self = *static_cast<Impl *>(data);
    const bool additive = mods & PLAINROOT_UI_MODIFIER_CONTROL;
    if (phase != PLAINROOT_UI_RUBBER_BAND_COMMIT) {
      std::unordered_set<std::string_view> selected;
      if (!bounds || additive)
        selected.insert(self.selected_paths_.begin(), self.selected_paths_.end());
      size_t count = 0;
      self.range_selecting_ = true;
      for (const auto &entry : self.actions_) {
        if (!entry->selection_control) continue;
        const bool checked = selected.contains(entry->path) ||
            (bounds && plainroot::toolkit::browser_band_hits(*bounds, entry->row));
        plainroot_ui_checkbox_set_checked_v1(entry->selection_control, checked);
        count += checked;
      }
      self.range_selecting_ = false;
      set_label(self.selected_label_, self.selection_summary(count));
      self.request_redraw();
      return;
    }
    auto *last = self.select_multiple_entries([&](const EntryAction &entry, size_t) {
      return plainroot::toolkit::browser_band_hits(*bounds, entry.row);
    }, additive);
    self.update_selection_summary();
    if (last) {
      self.range_anchor_ = last->path;
      plainroot_ui_widget_accessibility_perform_action_v1(last->control(), PLAINROOT_UI_ACCESSIBILITY_ACTION_FOCUS);
      self.select_entry(*last);
    } else if (self.selected_paths_.empty()) {
      self.range_anchor_.clear();
      self.selected_path_.clear();
      self.selected_kind_ = PLAINROOT_CORE_FS_ENTRY_UNKNOWN;
      self.clear_preview();
      self.update_tile_selection();
      self.update_selection_summary();
      self.request_redraw();
    }
  }

  void select_with_modifiers(EntryAction &action, uint32_t mods, bool toggle) {
    const bool control = mods & PLAINROOT_UI_MODIFIER_CONTROL;
    if (allow_multiple_ && (mods & PLAINROOT_UI_MODIFIER_SHIFT) && !control) {
      const auto position = [&](const auto &path) {
        return std::find_if(actions_.begin(), actions_.end(),
            [&](const auto &entry) { return entry->path == path; });
      };
      const auto target = position(action.path);
      auto anchor = position(range_anchor_);
      if (anchor == actions_.end()) {
        anchor = target;
        range_anchor_ = action.path;
      }
      auto first = std::min(anchor, target), last = std::max(anchor, target);
      select_multiple_entries([&](const EntryAction &, size_t index) {
        const auto item = actions_.begin() + index;
        return item >= first && item <= last;
      }, false);
      select_entry(action);
      return;
    }
    range_anchor_ = action.path;
    if (action.selection_control) {
      uint32_t checked = 0;
      plainroot_ui_checkbox_get_checked_v1(action.selection_control, &checked);
      plainroot_ui_checkbox_set_checked_v1(action.selection_control, toggle || control ? !checked : 1);
      if (checked && !toggle && !control) select_entry(action);
    } else select_entry(action);
  }

  static void entry_pointer(void *data, plainroot_ui_widget *, uint32_t mods, uint32_t count) {
    auto &action = *static_cast<EntryAction *>(data);
    if (count == 2) action.controller->open_entry(action.path, action.kind);
    else action.controller->select_with_modifiers(action, mods, true);
  }

  static void grid_icon_activated(void *data, plainroot_ui_widget *) {
    auto &action = *static_cast<EntryAction *>(data);
    action.controller->select_with_modifiers(action, 0, true);
  }

  static plainroot_ui_result_v1 entry_key(void *data, plainroot_ui_widget *,
                                         const plainroot_ui_event_v1 *event, uint8_t *handled) {
    auto &action = *static_cast<EntryAction *>(data);
    auto &self = *action.controller;
    if (event->type != PLAINROOT_UI_EVENT_KEY_DOWN ||
        event->modifiers & (PLAINROOT_UI_MODIFIER_ALT | PLAINROOT_UI_MODIFIER_SUPER))
      return PLAINROOT_UI_RESULT_OK;
    if (event->key == PLAINROOT_UI_KEY_ENTER && !event->modifiers) {
      self.focus_listing_after_load_ = action.kind == PLAINROOT_CORE_FS_ENTRY_DIRECTORY;
      self.open_entry(action.path, action.kind);
    } else if (event->key == PLAINROOT_UI_KEY_BACKSPACE && !event->modifiers) {
      self.go_back();
    } else if (event->key == PLAINROOT_UI_KEY_SPACE) {
      self.select_with_modifiers(action, event->modifiers, true);
    } else if (plainroot::toolkit::browser_navigation_key(event->key)) {
      const auto from = std::find_if(self.actions_.begin(), self.actions_.end(),
          [&](const auto &entry) { return entry.get() == &action; });
      const auto target = plainroot::toolkit::browser_neighbor(
          self.actions_.size(), from - self.actions_.begin(), event->key,
          [&](size_t i) { return self.actions_[i]->control(); });
      if (target >= self.actions_.size()) return PLAINROOT_UI_RESULT_OK;
      auto &next = *self.actions_[target];
      plainroot_ui_widget_accessibility_perform_action_v1(next.control(), PLAINROOT_UI_ACCESSIBILITY_ACTION_FOCUS);
      if (!(event->modifiers & PLAINROOT_UI_MODIFIER_CONTROL)) {
        if (self.range_anchor_.empty()) self.range_anchor_ = action.path;
        if (self.allow_multiple_ && !(event->modifiers & PLAINROOT_UI_MODIFIER_SHIFT))
          self.select_entry(next);
        else self.select_with_modifiers(next, event->modifiers, false);
      }
    } else return PLAINROOT_UI_RESULT_OK;
    *handled = PLAINROOT_UI_EVENT_HANDLED_NO_DEFAULT;
    return PLAINROOT_UI_RESULT_OK;
  }

  static void breadcrumb_activated(void *user_data, plainroot_ui_widget *) {
    const auto &action = *static_cast<BreadcrumbAction *>(user_data);
    auto *controller = action.controller;
    std::string path = action.path;
    controller->navigate(std::move(path));
  }

  static void selection_changed(void *user_data, plainroot_ui_widget *widget) {
    auto &action = *static_cast<EntryAction *>(user_data);
    if (action.controller == nullptr || widget == nullptr)
      return;
    if (action.controller->setting_symlink_selection_ || action.controller->range_selecting_)
      return;
    if (action.controller->location_request_pending_)
      action.controller->close_location_entry(false);
    uint32_t checked = 0;
    if (plainroot_ui_checkbox_get_checked_v1(widget, &checked) !=
        PLAINROOT_UI_RESULT_OK)
      return;
    if (action.kind == PLAINROOT_CORE_FS_ENTRY_SYMLINK && checked != 0U) {
      action.controller->setting_symlink_selection_ = true;
      (void)plainroot_ui_checkbox_set_checked_v1(widget, 0U);
      action.controller->setting_symlink_selection_ = false;
      const auto &pending = action.controller->pending_symlink_selections_;
      if (std::none_of(pending.begin(), pending.end(),
          [&](const auto &item) { return item.second == action.path; }))
        action.controller->inspect_symlink_selection(action.path);
      return;
    }
    action.controller->pending_action_menu_path_.clear();
    auto &selected = action.controller->selected_paths_;
    const auto found = std::find(selected.begin(), selected.end(), action.path);
    if (checked != 0U) {
      if (found == selected.end())
        selected.push_back(action.path);
    } else if (found != selected.end()) {
      selected.erase(found);
    }
    action.controller->range_anchor_ = action.path;
    if (checked != 0U) {
      action.controller->selected_path_ = action.path;
      action.controller->selected_kind_ = action.kind;
      action.controller->request_preview(
          action.path, action.kind != PLAINROOT_CORE_FS_ENTRY_DIRECTORY);
    } else if (action.controller->preview_path_ == action.path) {
      if (selected.empty()) {
        action.controller->selected_path_.clear();
        action.controller->selected_kind_ = PLAINROOT_CORE_FS_ENTRY_UNKNOWN;
        action.controller->clear_preview();
      } else {
        action.controller->selected_path_ = selected.back();
        auto kind = PLAINROOT_CORE_FS_ENTRY_UNKNOWN;
        for (const auto &entry : action.controller->entries_) {
          const auto path = entry.path.empty()
              ? join_path(action.controller->current_path_, entry.name) : entry.path;
          if (path == selected.back()) { kind = entry.kind; break; }
        }
        action.controller->selected_kind_ = kind;
        action.controller->request_preview(selected.back(), kind != PLAINROOT_CORE_FS_ENTRY_DIRECTORY);
      }
    }
    action.controller->update_selection_summary();
    action.controller->request_redraw();
  }

  static void cancel_activated(void *user_data, plainroot_ui_widget *) {
    static_cast<Impl *>(user_data)->cancel();
  }

  static void accept_activated(void *user_data, plainroot_ui_widget *) {
    auto &self = *static_cast<Impl *>(user_data);
    detail::trace(
        "accept-activated save=%u save-files=%u multiple=%u directory=%u",
        self.save_file_ ? 1U : 0U, self.save_files_.empty() ? 0U : 1U,
        self.allow_multiple_ ? 1U : 0U,
        self.select_directory_ ? 1U : 0U);
    if (self.save_file_) {
      self.accept_save_file();
      return;
    }
    if (self.allow_multiple_) {
      if (self.selected_paths_.empty()) {
        self.set_status(self.select_directory_
                            ? tr("Select at least one folder.")
                            : tr("Select at least one file."));
        self.request_redraw();
        return;
      }
      self.complete_selection(self.selected_paths_);
      return;
    }
    if (!self.select_directory_) {
      self.accept_open_file();
      return;
    }
    self.complete_selection({self.selected_kind_ == PLAINROOT_CORE_FS_ENTRY_DIRECTORY &&
                                 !self.selected_path_.empty()
                             ? self.selected_path_ : self.current_path_});
  }

  static void overwrite_primary(void *user_data,
                                plainroot_toolkit_window *) {
    static_cast<Impl *>(user_data)->overwrite_confirmed_ = true;
  }

  static void overwrite_secondary(void *, plainroot_toolkit_window *) {}

  static void overwrite_dismissed(
      void *user_data, plainroot_toolkit_window *,
      plainroot_toolkit_dialog_dismiss_reason_v1) {
    auto &self = *static_cast<Impl *>(user_data);
    self.overwrite_dialog_open_ = false;
    const bool confirmed = self.overwrite_confirmed_;
    self.overwrite_confirmed_ = false;
    const std::string path = std::move(self.pending_save_path_);
    self.pending_save_path_.clear();
    if (confirmed)
      self.complete_selection({path});
  }

  void accept_save_file() {
    if (initial_filename_.empty()) {
      set_status(tr("Enter a file name."));
      request_redraw();
      return;
    }
    if (initial_filename_ == "." || initial_filename_ == ".." ||
        initial_filename_.find('/') != std::string::npos) {
      set_status(tr("Enter a file name without a folder path."));
      request_redraw();
      return;
    }
    if (initial_filename_.size() > NAME_MAX) {
      set_status(tr("The file name is too long."));
      request_redraw();
      return;
    }

    const std::string path = join_path(current_path_, initial_filename_);
    struct stat info {};
    if (lstat(path.c_str(), &info) != 0) {
      if (errno == ENOENT) {
        complete_selection({path});
        return;
      }
      gchar *detail = g_strdup_printf(
          tr("Unable to check the target file: %s").c_str(),
          g_strerror(errno));
      set_status(detail == nullptr ? tr("Unable to check the target file.")
                                   : detail);
      g_free(detail);
      request_redraw();
      return;
    }
    if (S_ISDIR(info.st_mode)) {
      set_status(tr("A folder with this name already exists."));
      request_redraw();
      return;
    }
    show_overwrite_confirmation(path);
  }

  void accept_open_file() {
    if (!selected_path_.empty()) {
      if (selected_kind_ == PLAINROOT_CORE_FS_ENTRY_DIRECTORY) {
        navigate(selected_path_);
        return;
      }
      complete_selection({selected_path_});
      return;
    }

    const auto resolution =
        detail::resolve_open_filename(current_path_, initial_filename_);
    switch (resolution.status) {
    case detail::OpenFilenameStatus::valid:
      complete_selection({resolution.path});
      return;
    case detail::OpenFilenameStatus::directory:
      navigate(resolution.path);
      return;
    case detail::OpenFilenameStatus::empty:
      set_status(tr("Enter a file name or select a file."));
      break;
    case detail::OpenFilenameStatus::invalid_component:
      set_status(tr("Enter a file name without a folder path."));
      break;
    case detail::OpenFilenameStatus::too_long:
      set_status(tr("The file name is too long."));
      break;
    case detail::OpenFilenameStatus::invalid_encoding:
      set_status(tr("This file name cannot be represented on this system."));
      break;
    case detail::OpenFilenameStatus::not_found:
      set_status(tr("No file with that name exists in this folder."));
      break;
    case detail::OpenFilenameStatus::io_error:
      set_status(tr("Unable to check the selected file."));
      break;
    }
    request_redraw();
  }

  void render_breadcrumbs() {
    if (breadcrumb_strip_ == nullptr)
      return;
    if (recent_mode_) {
      for (plainroot_ui_widget *widget : breadcrumb_widgets_) {
        (void)plainroot_ui_widget_remove_child_v1(breadcrumb_strip_, widget);
        (void)plainroot_ui_widget_destroy_subtree_v1(widget);
      }
      breadcrumb_widgets_.clear();
      breadcrumb_actions_.clear();
      auto *label = make_label("Recent", 0.0F);
      if (label != nullptr && add(breadcrumb_strip_, label))
        breadcrumb_widgets_.push_back(label);
      set_label(title_, tr("Recent"));
      return;
    }

    for (plainroot_ui_widget *child : breadcrumb_widgets_) {
      (void)plainroot_ui_widget_remove_child_v1(breadcrumb_strip_, child);
      (void)plainroot_ui_widget_destroy_subtree_v1(child);
    }
    breadcrumb_widgets_.clear();
    breadcrumb_actions_.clear();

    const auto breadcrumbs = detail::directory_breadcrumbs(current_path_);
    if (breadcrumbs.empty())
      return;
    set_label(title_, display_path(breadcrumbs.back().name));
    breadcrumb_widgets_.reserve(breadcrumbs.size() * 2U - 1U);
    breadcrumb_actions_.reserve(breadcrumbs.size() - 1U);

    const auto add_widget = [this](plainroot_ui_widget *widget) {
      if (widget == nullptr ||
          plainroot_ui_widget_add_child_v1(breadcrumb_strip_, widget) !=
              PLAINROOT_UI_RESULT_OK) {
        if (widget != nullptr)
          (void)plainroot_ui_widget_destroy_subtree_v1(widget);
        return false;
      }
      breadcrumb_widgets_.push_back(widget);
      return true;
    };
    const auto add_separator = [this, &add_widget]() {
      constexpr std::string_view separator = "›";
      auto *widget = plainroot_ui_label_create_v1(
          context_, separator.data(), static_cast<uint32_t>(separator.size()),
          PLAINROOT_UI_COLOR_ON_SURFACE_VARIANT_V3, 0.0F);
      if (widget != nullptr)
        (void)plainroot_ui_widget_set_text_direction_v1(widget,
                                                        PLAINROOT_UI_TEXT_LTR);
      return add_widget(widget);
    };
    const auto add_ancestor = [this, &add_widget](const std::string &label,
                                                  const std::string &path) {
      auto action = std::make_unique<BreadcrumbAction>();
      action->controller = this;
      action->path = path;
      auto *button = plainroot_ui_button_create_v1(
          context_, label.c_str(), static_cast<uint32_t>(label.size()), 0.0F,
          &Impl::breadcrumb_activated, action.get());
      if (button == nullptr || plainroot_ui_button_set_style_v1(
                                   button, PLAINROOT_UI_BUTTON_STYLE_TEXT) !=
                                   PLAINROOT_UI_RESULT_OK) {
        if (button != nullptr)
          (void)plainroot_ui_widget_destroy_subtree_v1(button);
        return false;
      }
      (void)plainroot_ui_widget_set_text_direction_v1(button,
                                                      PLAINROOT_UI_TEXT_LTR);
      if (!add_widget(button))
        return false;
      breadcrumb_actions_.push_back(std::move(action));
      return true;
    };
    const auto add_current = [this, &add_widget](const std::string &label) {
      auto *widget = plainroot_ui_label_create_v1(
          context_, label.c_str(), static_cast<uint32_t>(label.size()),
          PLAINROOT_UI_COLOR_ON_SURFACE_V3, 0.0F);
      if (widget != nullptr)
        (void)plainroot_ui_widget_set_text_direction_v1(widget,
                                                        PLAINROOT_UI_TEXT_LTR);
      return add_widget(widget);
    };

    for (size_t index = 0; index < breadcrumbs.size(); ++index) {
      if (index != 0U && !add_separator())
        break;
      const detail::DirectoryBreadcrumb &breadcrumb = breadcrumbs[index];
      const std::string label = display_path(breadcrumb.name);
      const bool added = breadcrumb.current
                             ? add_current(label)
                             : add_ancestor(label, breadcrumb.path);
      if (!added)
        break;
    }
    (void)plainroot_ui_scroll_area_set_offset_v1(
        breadcrumb_scroll_, std::numeric_limits<float>::max(), 0.0F);

    // The active folder stays visible when a deep path overflows the viewport.
    // Layout clamps this pending offset to the new content extent.
    (void)plainroot_ui_scroll_area_set_offset_v1(
        breadcrumb_scroll_, std::numeric_limits<float>::max(), 0.0F);
    request_redraw();
  }

  void show_overwrite_confirmation(const std::string &path) {
    if (window_ == nullptr || overwrite_dialog_open_)
      return;
    pending_save_path_ = path;
    overwrite_confirmed_ = false;
    overwrite_dialog_open_ = true;

    gchar *message = g_strdup_printf(
        tr("A file named “%s” already exists. Replace it?").c_str(),
        display_path(initial_filename_).c_str());
    if (message == nullptr) {
      overwrite_dialog_open_ = false;
      set_status(tr("Unable to show the overwrite confirmation."));
      request_redraw();
      return;
    }
    const std::string title = tr("Replace existing file?");
    const std::string replace = tr("Replace");
    const std::string cancel = tr("Cancel");
    plainroot_toolkit_dialog_options_v1 options{};
    options.struct_size = sizeof(options);
    options.title_utf8 = title.c_str();
    options.title_length = static_cast<uint32_t>(title.size());
    options.message_utf8 = message;
    options.message_length = static_cast<uint32_t>(std::strlen(message));
    options.primary_action_utf8 = replace.c_str();
    options.primary_action_length = static_cast<uint32_t>(replace.size());
    options.secondary_action_utf8 = cancel.c_str();
    options.secondary_action_length = static_cast<uint32_t>(cancel.size());
    options.text_direction =
        plainroot_i18n_get_layout_direction_v1() ==
                PLAINROOT_I18N_LAYOUT_DIRECTION_RTL
            ? PLAINROOT_UI_TEXT_RTL
            : PLAINROOT_UI_TEXT_LTR;
    options.dismiss_on_escape = 1;
    options.dismiss_on_backdrop = 1;
    options.width = 440.0F;
    options.primary_action = overwrite_primary;
    options.secondary_action = overwrite_secondary;
    options.dismissed = overwrite_dismissed;
    options.user_data = this;
    const auto result =
        plainroot_toolkit_window_show_confirmation_dialog_v1(window_, &options);
    g_free(message);
    if (result != PLAINROOT_TOOLKIT_RESULT_OK) {
      overwrite_dialog_open_ = false;
      pending_save_path_.clear();
      set_status(tr("Unable to show the overwrite confirmation."));
      request_redraw();
    }
  }

  std::string selection_summary() const { return selection_summary(selected_paths_.size()); }

  std::string selection_summary(size_t selected_count) const {
    char formatted_count[64]{};
    size_t formatted_length = 0;
    const char *language_tag = plainroot_i18n_language_tag_v1();
    if (language_tag == nullptr)
      language_tag = "en";
    const auto number_result = plainroot_i18n_format_number_for_tag_v1(
        language_tag, static_cast<double>(selected_count), 1, 0, 0, 0,
        formatted_count, sizeof(formatted_count), &formatted_length);
    (void)formatted_length;
    const std::string count = number_result == PLAINROOT_I18N_RESULT_OK
                                  ? formatted_count
                                  : std::to_string(selected_count);
    const std::string format = select_directory_
                                   ? tr("Selected folders: %s")
                                   : tr("Selected files: %s");
    gchar *summary = g_strdup_printf(format.c_str(), count.c_str());
    if (summary == nullptr)
      return select_directory_ ? tr("Selected folders")
                               : tr("Selected files");
    std::string result(summary);
    g_free(summary);
    return result;
  }

  void update_selection_summary() {
    if (allow_multiple_ && selected_label_ != nullptr)
      set_label(selected_label_, selection_summary());
  }

  void complete_selection(const std::vector<std::string> &paths) {
    if (finished_)
      return;
    if (paths.empty())
      return;
    detail::trace("selection-complete paths=%zu", paths.size());
    finished_ = true;
    if (completion_ != nullptr) {
      const BrowserFilter *current_filter =
          selected_filter_index_ >= 0 &&
                  static_cast<size_t>(selected_filter_index_) < filters_.size()
              ? &filters_[static_cast<size_t>(selected_filter_index_)]
              : nullptr;
      std::vector<BrowserChoiceSelection> selected_choices;
      if (!collect_choice_selections(selected_choices)) {
        set_status(tr("Unable to read the selected options."));
        request_redraw();
        finished_ = false;
        return;
      }
      completion_(completion_user_data_, true, writable_, paths, current_filter,
                  selected_choices);
      return;
    }
    record_recent_paths(paths, save_file_);
    for (const std::string &path : paths) {
      (void)std::fwrite(path.data(), 1, path.size(), stdout);
      (void)std::fputc('\n', stdout);
    }
    (void)std::fflush(stdout);
    plainroot_toolkit_application_quit(application_);
  }

  static void render_task(void *user_data) {
    static_cast<Impl *>(user_data)->render_entries();
  }

  void schedule_render() {
    if (!ui_ready_)
      return;
    if (detail::post_application_task(application_, task_poster_,
                                      &Impl::render_task, this, nullptr) !=
        PLAINROOT_TOOLKIT_RESULT_OK)
      return;
  }

  void apply_directory_result(detail::DirectoryResult result) {
    if (result.operation == detail::DirectoryResult::Operation::InspectMetadata) {
      apply_preview_metadata(result);
      return;
    }
    if (result.operation ==
        detail::DirectoryResult::Operation::InspectLocation) {
      apply_location_result(std::move(result));
      return;
    }
    if (result.operation ==
        detail::DirectoryResult::Operation::CreateDirectory) {
      apply_create_folder_result(std::move(result));
      return;
    }
    if (result.operation ==
        detail::DirectoryResult::Operation::InspectSymlink) {
      if (result.selection_probe) {
        const auto pending =
            pending_symlink_selections_.find(result.request_id);
        if (pending == pending_symlink_selections_.end())
          return;
        const std::string selected_path = std::move(pending->second);
        pending_symlink_selections_.erase(pending);
        if (result.generation != generation_)
          return;
        const bool correct_target_kind =
            detail::symlink_target_matches_selection(select_directory_,
                                                     result.inspected_kind);
        if (result.result == PLAINROOT_CORE_FS_OK && correct_target_kind) {
          const auto found = std::find(selected_paths_.begin(),
                                       selected_paths_.end(), selected_path);
          if (found == selected_paths_.end())
            selected_paths_.push_back(selected_path);
          const auto entry = std::find_if(actions_.begin(), actions_.end(),
              [&](const auto &action) { return action->path == selected_path; });
          if (entry != actions_.end() && (*entry)->selection_control) {
            setting_symlink_selection_ = true;
            plainroot_ui_checkbox_set_checked_v1((*entry)->selection_control, 1);
            setting_symlink_selection_ = false;
            if (pending_action_menu_path_ == selected_path) {
              pending_action_menu_path_.clear();
              plainroot_toolkit_file_actions_show_v1(file_actions_, (*entry)->selection_control,
                                                     selected_path.c_str(), current_path_.c_str());
            }
          }
          if (detail::selection_mode_allows_image_preview(select_directory_))
            request_preview(selected_path);
          else
            clear_preview();
          update_selection_summary();
          status_error_.clear();
          set_status("");
        } else if (result.result != PLAINROOT_CORE_FS_OK) {
          if (pending_action_menu_path_ == selected_path) pending_action_menu_path_.clear();
          set_status(tr("This item is no longer available."));
        } else {
          if (pending_action_menu_path_ == selected_path) pending_action_menu_path_.clear();
          set_status(tr("This item cannot be selected here."));
        }
        request_redraw();
        return;
      }
      if (result.generation != generation_)
        return;
      if (result.result == PLAINROOT_CORE_FS_OK &&
          (result.inspected_kind == PLAINROOT_CORE_FS_ENTRY_DIRECTORY ||
           result.inspected_kind == PLAINROOT_CORE_FS_ENTRY_REGULAR_FILE)) {
        EntryAction action{this, std::move(result.path),
                           result.inspected_kind};
        open_entry(action.path, action.kind);
      } else {
        set_status(tr("This item is no longer available."));
      }
      request_redraw();
      return;
    }
    if (result.generation != generation_)
      return;
    directory_loading_ = false;
    const bool unchanged = background_listing_ && result.result == PLAINROOT_CORE_FS_OK &&
        result.entries == entries_ && result.mime_classified == entries_mime_classified_ &&
        result.metadata_collected == entries_metadata_collected_ &&
        result.mime_database_available == mime_database_available_;
    if (result.result == PLAINROOT_CORE_FS_OK) {
      if (!watch_ && !recent_mode_) {
        start_directory_watch();
        if (watch_) refresh_again_ = true;
      }
      entries_ = std::move(result.entries);
      entries_mime_classified_ = result.mime_classified;
      mime_database_available_ = result.mime_database_available;
      entries_metadata_collected_ = result.metadata_collected;
      status_error_.clear();
      if (new_folder_created_) {
        set_status(tr("Folder created."));
        new_folder_created_ = false;
      } else {
        set_status(entries_.empty()
                       ? tr(result.operation ==
                                    detail::DirectoryResult::Operation::RecentListing
                                ? "No recent files."
                                : "This folder is empty.")
                       : "");
      }
    } else {
      new_folder_created_ = false;
      entries_.clear();
      if (result.native_code == 0) {
        const bool recent = result.operation ==
                            detail::DirectoryResult::Operation::RecentListing;
        status_error_ = tr(recent ? "Unable to read recent files."
                                  : "Unable to read this folder.");
      } else {
        gchar *detail =
            g_strdup_printf(tr(result.operation ==
                                        detail::DirectoryResult::Operation::RecentListing
                                    ? "Unable to read recent files: %s"
                                    : "Unable to read this folder: %s").c_str(),
                            g_strerror(result.native_code));
        status_error_ =
            detail == nullptr
                ? tr(result.operation ==
                             detail::DirectoryResult::Operation::RecentListing
                         ? "Unable to read recent files."
                         : "Unable to read this folder.")
                : detail;
        g_free(detail);
      }
      set_status(status_error_);
    }
    if (background_listing_) {
      std::unordered_map<std::string, plainroot_core_fs_entry_kind_v1> present;
      for (const auto &entry : entries_)
        present.emplace(join_path(current_path_, entry.name), entry.kind);
      std::erase_if(selected_paths_, [&](const auto &path) { return !present.contains(path); });
      if (!selected_path_.empty() && !present.contains(selected_path_)) {
        if (!save_file_ && filename_field_) {
          initial_filename_.clear();
          set_label(filename_field_, "");
        }
        selected_path_ = selected_paths_.empty() ? "" : selected_paths_.back();
        set_label(selected_label_, selected_path_.empty() ? tr("No file selected") : display_path(selected_path_));
      }
      if (!selected_path_.empty()) {
        selected_kind_ = present.at(selected_path_);
        request_preview(selected_path_, selected_kind_ != PLAINROOT_CORE_FS_ENTRY_DIRECTORY);
      } else {
        selected_kind_ = PLAINROOT_CORE_FS_ENTRY_UNKNOWN;
        clear_preview();
      }
      if (allow_multiple_) update_selection_summary();
      background_listing_ = false;
    }
    if (refresh_again_) refresh_listing();
    if (unchanged) plainroot_toolkit_tile_images_invalidate_v1(tile_images_);
    else schedule_render();
    request_redraw();
  }

  void apply_storage_catalog(detail::StorageCatalog catalog) {
    const bool complete = catalog.complete;
    detail::trace("storage-catalog complete=%u removable=%zu network=%zu",
                  complete ? 1U : 0U, catalog.removable_volumes.size(),
                  catalog.network_mounts.size());
    const bool empty =
        catalog.removable_volumes.empty() && catalog.network_mounts.empty();
    storage_catalog_complete_ = complete;
    storage_view_->set_catalog(std::move(catalog));
    if (!complete) {
      set_storage_status(tr(
          "Storage information is incomplete; removable-volume actions are unavailable."));
    } else if (empty) {
      set_storage_status(
          tr("No removable volumes or mounted network locations."));
    } else {
      set_storage_status(tr("Storage locations are up to date."));
    }
    request_redraw();
  }

  void apply_storage_error(detail::StorageServiceError error) {
    const char *message = "Unable to read storage locations.";
    if (error.result == PLAINROOT_STORAGE_NOT_READY)
      message = "Storage service is unavailable.";
    else if (error.result == PLAINROOT_STORAGE_PERMISSION_DENIED)
      message = "Storage access was denied.";
    else if (error.result == PLAINROOT_STORAGE_BUSY)
      message = "Storage service is busy.";
    set_storage_status(tr(message));
    request_redraw();
  }

  void refresh_storage() {
    const auto result = storage_bridge_ == nullptr
                            ? PLAINROOT_STORAGE_NOT_READY
                            : storage_bridge_->request_snapshot();
    if (result == PLAINROOT_STORAGE_OK)
      set_storage_status(tr("Checking storage locations…"));
    else
      apply_storage_error({result, 0});
    request_redraw();
  }

  void apply_storage_operation(detail::StorageOperationUpdate update) {
    if (update.type == PLAINROOT_STORAGE_CLIENT_OPERATION_REQUEST_COMPLETED) {
      if (update.result != PLAINROOT_STORAGE_OK) {
        storage_operation_pending_ = false;
        set_storage_status(tr("Unable to start the storage operation."));
      } else {
        set_storage_status(tr("Storage operation accepted."));
      }
      request_redraw();
      return;
    }

    if (update.state == PLAINROOT_STORAGE_OPERATION_SUCCEEDED) {
      storage_operation_pending_ = false;
      set_storage_status(tr("Storage operation completed."));
      if (storage_bridge_ != nullptr)
        (void)storage_bridge_->request_snapshot();
    } else if (update.state == PLAINROOT_STORAGE_OPERATION_FAILED) {
      storage_operation_pending_ = false;
      set_storage_status(
          tr(detail::storage_operation_error_message(update.error)));
      if (storage_bridge_ != nullptr)
        (void)storage_bridge_->request_snapshot();
    } else if (update.state == PLAINROOT_STORAGE_OPERATION_CANCELLED) {
      storage_operation_pending_ = false;
      set_storage_status(tr("Storage operation was cancelled."));
    } else if (update.state == PLAINROOT_STORAGE_OPERATION_INDETERMINATE) {
      storage_operation_pending_ = false;
      set_storage_status(tr("Storage operation outcome is uncertain."));
      if (storage_bridge_ != nullptr)
        (void)storage_bridge_->request_snapshot();
    } else {
      const bool unmount =
          update.operation_kind == PLAINROOT_STORAGE_OPERATION_UNMOUNT;
      set_storage_status(
          tr(unmount ? "Unmounting location…" : "Mounting volume…"));
    }
    request_redraw();
  }

  void apply_network_operation(detail::NetworkOperationUpdate update) {
    detail::trace(
        "network-update type=%u request=%llu operation=%s kind=%u state=%u "
        "result=%u error=%u",
        static_cast<unsigned>(update.type),
        static_cast<unsigned long long>(update.request_id),
        update.operation_id.c_str(),
        static_cast<unsigned>(update.operation_kind),
        static_cast<unsigned>(update.state),
        static_cast<unsigned>(update.result), static_cast<unsigned>(update.error));
    if (update.type == PLAINROOT_STORAGE_NETWORK_EVENT_ERROR) {
      storage_operation_pending_ = false;
      network_operation_tracker_.reset();
      set_storage_status(tr(update.result == PLAINROOT_STORAGE_NOT_READY
                                ? "Network service is unavailable."
                                : "Unable to start the network operation."));
      request_redraw();
      return;
    }

    if (update.type == PLAINROOT_STORAGE_NETWORK_EVENT_REQUEST_COMPLETED) {
      if (update.request_kind != PLAINROOT_STORAGE_NETWORK_REQUEST_CONNECT &&
          update.request_kind !=
              PLAINROOT_STORAGE_NETWORK_REQUEST_DISCONNECT)
        return;
      if (!network_operation_tracker_.complete_request(
              update.request_id, update.request_kind, update.result,
              update.operation_id))
        return;
      if (update.result != PLAINROOT_STORAGE_OK) {
        storage_operation_pending_ = false;
        if (update.result == PLAINROOT_STORAGE_NOT_SUPPORTED &&
            update.native_code == ENODEV) {
          set_storage_status(tr(
              "This session cannot mount FUSE locations. Check /dev/fuse access and the system's fusermount3 setup."));
        } else {
          set_storage_status(tr(update.result == PLAINROOT_STORAGE_NOT_READY
                                    ? "Network service is unavailable."
                                    : "Unable to start the network operation."));
        }
      } else {
        const bool disconnect =
            update.request_kind == PLAINROOT_STORAGE_NETWORK_REQUEST_DISCONNECT;
        set_storage_status(tr(disconnect ? "Disconnecting network location…"
                                         : "Connecting to SFTP location…"));
        for (const detail::EarlyNetworkOperation &early :
             network_operation_tracker_.take_matching_early_operations()) {
          detail::NetworkOperationUpdate replay{};
          replay.type = PLAINROOT_STORAGE_NETWORK_EVENT_OPERATION_CHANGED;
          replay.operation_kind = early.operation_kind;
          replay.state = early.state;
          replay.error = early.error;
          replay.operation_id = early.operation_id;
          apply_network_operation(std::move(replay));
        }
      }
      request_redraw();
      return;
    }

    if (update.type != PLAINROOT_STORAGE_NETWORK_EVENT_OPERATION_CHANGED)
      return;
    if (!network_operation_tracker_.matches_operation(update.operation_id)) {
      network_operation_tracker_.observe_early_operation(
          update.operation_id, update.operation_kind, update.state,
          update.error);
      return;
    }
    if (update.state == PLAINROOT_STORAGE_NETWORK_OPERATION_SUCCEEDED) {
      storage_operation_pending_ = false;
      network_operation_tracker_.reset();
      const bool disconnect =
          update.operation_kind == PLAINROOT_STORAGE_NETWORK_OPERATION_DISCONNECT;
      if (!disconnect && storage_view_ != nullptr)
        storage_view_->set_sftp_form_visible(false);
      set_storage_status(tr(disconnect ? "Network location disconnected."
                                       : "Network location connected."));
      if (storage_bridge_ != nullptr)
        (void)storage_bridge_->request_snapshot();
    } else if (update.state == PLAINROOT_STORAGE_NETWORK_OPERATION_FAILED) {
      storage_operation_pending_ = false;
      network_operation_tracker_.reset();
      set_storage_status(
          tr(detail::network_operation_error_message(update.error)));
      if (storage_bridge_ != nullptr)
        (void)storage_bridge_->request_snapshot();
    } else if (update.state ==
               PLAINROOT_STORAGE_NETWORK_OPERATION_CANCELLED) {
      storage_operation_pending_ = false;
      network_operation_tracker_.reset();
      set_storage_status(tr("Network connection was cancelled."));
    } else if (update.state ==
               PLAINROOT_STORAGE_NETWORK_OPERATION_INDETERMINATE) {
      storage_operation_pending_ = false;
      network_operation_tracker_.reset();
      set_storage_status(tr("Network operation outcome is uncertain."));
      if (storage_bridge_ != nullptr)
        (void)storage_bridge_->request_snapshot();
    } else if (update.operation_kind ==
               PLAINROOT_STORAGE_NETWORK_OPERATION_DISCONNECT) {
      set_storage_status(tr("Disconnecting network location…"));
    } else {
      set_storage_status(tr("Connecting to SFTP location…"));
    }
    request_redraw();
  }

  void mount_volume(const std::string &id, bool read_only) {
    if (!storage_catalog_complete_) {
      set_storage_status(tr(
          "Storage information is incomplete; removable-volume actions are unavailable."));
      request_redraw();
      return;
    }
    if (storage_operation_pending_) {
      set_storage_status(tr("A storage operation is already in progress."));
      request_redraw();
      return;
    }
    const auto result = storage_bridge_ == nullptr
                            ? PLAINROOT_STORAGE_NOT_READY
                            : storage_bridge_->mount_volume(id, read_only);
    if (result == PLAINROOT_STORAGE_OK) {
      storage_operation_pending_ = true;
      set_storage_status(tr("Mounting volume…"));
    } else {
      apply_storage_error({result, 0});
    }
    request_redraw();
  }

  void unmount_mount(const std::string &id) {
    if (!storage_catalog_complete_) {
      set_storage_status(tr(
          "Storage information is incomplete; removable-volume actions are unavailable."));
      request_redraw();
      return;
    }
    if (storage_operation_pending_) {
      set_storage_status(tr("A storage operation is already in progress."));
      return;
    }
    const auto result = storage_bridge_ == nullptr
                            ? PLAINROOT_STORAGE_NOT_READY
                            : storage_bridge_->unmount_mount(id);
    if (result == PLAINROOT_STORAGE_OK) {
      storage_operation_pending_ = true;
      set_storage_status(tr("Unmounting location…"));
    } else {
      apply_storage_error({result, 0});
    }
    request_redraw();
  }

  plainroot_storage_result_v1 connect_sftp(std::string host,
                                           std::string username, uint16_t port,
                                           std::string remote_path) {
    if (storage_operation_pending_) {
      set_storage_status(tr("A storage operation is already in progress."));
      request_redraw();
      return PLAINROOT_STORAGE_BUSY;
    }
    uint64_t request_id = 0;
    const auto result = storage_bridge_ == nullptr
                            ? PLAINROOT_STORAGE_NOT_READY
                            : storage_bridge_->connect_sftp(
                                  host, username, port, remote_path,
                                  &request_id);
    detail::trace("sftp-connect-request result=%u request=%llu",
                  static_cast<unsigned>(result),
                  static_cast<unsigned long long>(request_id));
    if (result == PLAINROOT_STORAGE_OK) {
      storage_operation_pending_ = true;
      network_operation_tracker_.begin(
          request_id, PLAINROOT_STORAGE_NETWORK_REQUEST_CONNECT);
      set_storage_status(tr("Connecting to SFTP location…"));
    } else {
      set_storage_status(tr(result == PLAINROOT_STORAGE_NOT_READY
                                ? "Network service is unavailable."
                                : "Unable to start the network operation."));
    }
    request_redraw();
    return result;
  }

  void disconnect_network(const std::string &id) {
    if (storage_operation_pending_) {
      set_storage_status(tr("A storage operation is already in progress."));
      request_redraw();
      return;
    }
    uint64_t request_id = 0;
    const auto result = storage_bridge_ == nullptr
                            ? PLAINROOT_STORAGE_NOT_READY
                            : storage_bridge_->disconnect_network(
                                  id, &request_id);
    detail::trace("sftp-disconnect-request result=%u request=%llu",
                  static_cast<unsigned>(result),
                  static_cast<unsigned long long>(request_id));
    if (result == PLAINROOT_STORAGE_OK) {
      storage_operation_pending_ = true;
      network_operation_tracker_.begin(
          request_id, PLAINROOT_STORAGE_NETWORK_REQUEST_DISCONNECT);
      set_storage_status(tr("Disconnecting network location…"));
    } else {
      set_storage_status(tr(result == PLAINROOT_STORAGE_NOT_READY
                                ? "Network service is unavailable."
                                : "Unable to start the network operation."));
    }
    request_redraw();
  }

  void render_entries() {
    plainroot_ui_widget_set_rubber_band_handler_v2(grid_view_ ? entries_grid_ : entries_list_,
        allow_multiple_ ? &Impl::band_selected : nullptr, this);
    plainroot_toolkit_tile_images_clear_v1(tile_images_);
    if (file_actions_ != nullptr)
      plainroot_toolkit_file_actions_close_v1(file_actions_);
    for (plainroot_ui_widget *row : rows_) {
      (void)plainroot_ui_widget_remove_child_v1(
          grid_view_ ? entries_grid_ : entries_list_, row);
      (void)plainroot_ui_widget_destroy_subtree_v1(row);
    }
    rows_.clear();
    actions_.clear();

    std::string folded_query;
    if (!search_query_.empty()) {
      gchar *folded = g_utf8_casefold(search_query_.c_str(), -1);
      if (folded != nullptr) {
        folded_query.assign(folded);
        g_free(folded);
      }
    }

    std::vector<const detail::DirectoryEntry *> visible;
    visible.reserve(entries_.size());
    for (const detail::DirectoryEntry &entry : entries_) {
      if (!show_hidden_ && !entry.name.empty() && entry.name.front() == '.')
        continue;
      if (!matches_selected_filter(entry))
        continue;
      if (!folded_query.empty()) {
        const std::string shown = display_path(
            entry.path.empty() ? entry.name : entry.name + " " + entry.path);
        gchar *folded = g_utf8_casefold(shown.c_str(), -1);
        const bool matches =
            folded != nullptr && std::string_view(folded).find(folded_query) !=
                                     std::string_view::npos;
        g_free(folded);
        if (!matches)
          continue;
      }
      visible.push_back(&entry);
    }
    visible = detail::sort_directory_entries(visible, sort_order_);

    for (const detail::DirectoryEntry *entry : visible) {
      std::string label = display_path(entry->name);
      if (entry->kind == PLAINROOT_CORE_FS_ENTRY_DIRECTORY)
        label += "/";
      const std::vector<detail::DirectoryMetadataDisplay> metadata_displays =
          details_visible_
              ? detail::format_directory_metadata_displays(
                    *entry, tr("Folder"), tr("Unknown type"))
              : std::vector<detail::DirectoryMetadataDisplay>{};
      auto action = std::make_unique<EntryAction>();
      action->controller = this;
      action->path = entry->path.empty() ? join_path(current_path_, entry->name)
                                         : entry->path;
      action->kind = entry->kind;
      auto *row = grid_view_
                      ? plainroot_ui_box_create_v1(context_, PLAINROOT_UI_AXIS_VERTICAL, 0.0F, 0.0F)
                      : plainroot_ui_list_item_create_v1(context_, 0.0F);
      const bool has_recent_path = !entry->path.empty();
      plainroot_ui_widget *control = nullptr;
      plainroot_ui_widget *entry_content = nullptr;
      plainroot_ui_widget *image_control = nullptr;
      const bool is_symlink =
          entry->kind == PLAINROOT_CORE_FS_ENTRY_SYMLINK;
      const bool selectable = detail::entry_is_multi_selectable(
          allow_multiple_, select_directory_, entry->kind);
      if (selectable) {
        const bool selected =
            std::find(selected_paths_.begin(), selected_paths_.end(),
                      action->path) != selected_paths_.end();
        control = plainroot_ui_checkbox_create_v1(
            context_, label.c_str(), static_cast<uint32_t>(label.size()),
            selected ? 1U : 0U, 1.0F, &Impl::selection_changed, action.get());
        entry_content = control;
        if (control != nullptr &&
            (select_directory_ || (allow_multiple_ && is_symlink))) {
          const std::string open_label = tr("Open");
          auto *open_button = plainroot_ui_button_create_v1(
              context_, open_label.c_str(),
              static_cast<uint32_t>(open_label.size()), 1.0F,
              &Impl::entry_double_clicked, action.get());
          auto *selection_row = plainroot_ui_box_create_v1(
              context_, PLAINROOT_UI_AXIS_HORIZONTAL, 2.0F, 1.0F);
          if (open_button == nullptr || selection_row == nullptr ||
              plainroot_ui_button_set_style_v1(
                  open_button, PLAINROOT_UI_BUTTON_STYLE_TEXT) !=
                  PLAINROOT_UI_RESULT_OK ||
              !add(selection_row, control) || !add(selection_row, open_button)) {
            entry_content = nullptr;
          } else {
            entry_content = selection_row;
          }
        }
      } else {
        const uint32_t icon_id = entry->kind == PLAINROOT_CORE_FS_ENTRY_DIRECTORY
                                     ? PLAINROOT_UI_ICON_FOLDER
                                     : PLAINROOT_UI_ICON_INSERT_DRIVE_FILE;
        control = plainroot_ui_selection_tile_create_v1(
            context_, icon_id, label.c_str(), static_cast<uint32_t>(label.size()),
            grid_view_, action->path == selected_path_, 1.0F,
            &Impl::entry_activated, action.get());
        action->tile = control;
        image_control = control;
        entry_content = control;
      }
      if (control != nullptr &&
          plainroot_ui_widget_set_click_handler_v2(control, &Impl::entry_pointer, action.get()) != PLAINROOT_UI_RESULT_OK)
        control = nullptr;
      if (selectable) action->selection_control = control;
      if (control)
        plainroot_ui_widget_set_input_callbacks_v1(control, &Impl::entry_key, nullptr, nullptr, action.get());
      if (action->tile == nullptr) {
        auto *name_row = plainroot_ui_box_create_v1(
            context_, grid_view_ ? PLAINROOT_UI_AXIS_VERTICAL
                                 : PLAINROOT_UI_AXIS_HORIZONTAL,
            kContentSpacing, 1.0F);
        const uint32_t icon_id = entry->kind == PLAINROOT_CORE_FS_ENTRY_DIRECTORY
                                     ? PLAINROOT_UI_ICON_FOLDER
                                     : PLAINROOT_UI_ICON_INSERT_DRIVE_FILE;
        auto *icon = grid_view_
            ? plainroot_ui_icon_button_create_v1(
                  context_, icon_id, label.c_str(),
                  static_cast<uint32_t>(label.size()), 0.0F,
                  &Impl::grid_icon_activated, action.get())
            : plainroot_ui_icon_create_v2(
                  context_, icon_id, 20.0F, PLAINROOT_UI_COLOR_ON_SURFACE_VARIANT_V3,
                  nullptr, 0, 1U, 0.0F);
        if (grid_view_) image_control = icon;
        if (grid_view_ && icon != nullptr) {
          plainroot_ui_widget_set_click_handler_v2(icon, &Impl::entry_pointer, action.get());
          plainroot_ui_widget_set_input_callbacks_v1(icon, &Impl::entry_key, nullptr, nullptr, action.get());
        }
        entry_content = add(name_row, icon) && add(name_row, entry_content)
                            ? name_row : nullptr;
      }
      const bool has_metadata = !metadata_displays.empty();
      const bool needs_entry_column = has_recent_path || has_metadata;
      auto *row_layout = needs_entry_column
                             ? plainroot_ui_adaptive_box_create_v1(
                                   context_, PLAINROOT_UI_AXIS_VERTICAL,
                                   PLAINROOT_UI_AXIS_HORIZONTAL,
                                   kExpandedMetadataRowWidth, 8.0F, 1.0F)
                             : nullptr;
      auto *entry_column = needs_entry_column
                               ? plainroot_ui_box_create_v1(
                                     context_, PLAINROOT_UI_AXIS_VERTICAL,
                                     2.0F, 1.0F)
                               : nullptr;
      auto *metadata_column = has_metadata
                                  ? plainroot_ui_box_create_v1(
                                        context_, PLAINROOT_UI_AXIS_VERTICAL,
                                        4.0F, 1.0F)
                                  : nullptr;
      bool row_ready = entry_content != nullptr && row != nullptr &&
                       (!needs_entry_column ||
                        (row_layout != nullptr && entry_column != nullptr)) &&
                       (!has_metadata || metadata_column != nullptr);
      if (row_ready && needs_entry_column) {
        row_ready = add(entry_column, entry_content);
        if (row_ready && has_recent_path) {
          auto *location = plainroot_ui_label_create_v1(
              context_, entry->path.c_str(),
              static_cast<uint32_t>(entry->path.size()),
              PLAINROOT_UI_COLOR_ON_SURFACE_VARIANT_V3, 0.0F);
          if (location != nullptr)
            (void)plainroot_ui_widget_set_text_direction_v1(
                location, PLAINROOT_UI_TEXT_LTR);
          row_ready = location != nullptr && add(entry_column, location);
        }
        if (row_ready && has_metadata) {
          for (const detail::DirectoryMetadataDisplay &metadata :
               metadata_displays) {
            const std::string label = tr(metadata.label_message.c_str());
            const std::string value_text = display_path(metadata.value);
            auto *field = plainroot_ui_box_create_v1(
                context_, PLAINROOT_UI_AXIS_HORIZONTAL, 8.0F, 0.0F);
            auto *field_label = plainroot_ui_label_create_v1(
                context_, label.c_str(), static_cast<uint32_t>(label.size()),
                PLAINROOT_UI_COLOR_ON_SURFACE_VARIANT_V3, 0.0F);
            auto *value = plainroot_ui_label_create_v1(
                context_, value_text.c_str(),
                static_cast<uint32_t>(value_text.size()),
                PLAINROOT_UI_COLOR_ON_SURFACE_V3, 1.0F);
            if (value != nullptr && metadata.value_is_ltr)
              (void)plainroot_ui_widget_set_text_direction_v1(
                  value, PLAINROOT_UI_TEXT_LTR);
            if (field_label != nullptr)
              (void)plainroot_ui_label_set_typography_v1(
                  field_label, PLAINROOT_UI_LABEL_BODY_SMALL);
            if (value != nullptr)
              (void)plainroot_ui_label_set_typography_v1(
                  value, PLAINROOT_UI_LABEL_BODY_SMALL);
            row_ready = field != nullptr && field_label != nullptr &&
                        value != nullptr && add(field, field_label) &&
                        add(field, value) && add(metadata_column, field);
            if (!row_ready)
              break;
          }
        }
        row_ready = row_ready && add(row_layout, entry_column) &&
                    (!has_metadata || add(row_layout, metadata_column)) &&
                    add(row, row_layout);
      } else if (row_ready) {
        row_ready = add(row, entry_content);
      }
      if (!row_ready || !add(grid_view_ ? entries_grid_ : entries_list_, row))
        continue;
      const char *type = entry->kind == PLAINROOT_CORE_FS_ENTRY_DIRECTORY ? "inode/directory" :
          entry->mime_types.empty() ? nullptr : entry->mime_types.front().c_str();
      plainroot_toolkit_tile_images_add_v1(tile_images_, image_control, action->path.c_str(), type, grid_view_);
      (void)plainroot_ui_widget_set_context_menu_handler_v1(
          row, &Impl::entry_context_menu, action.get());
      action->row = row;
      rows_.push_back(row);
      actions_.push_back(std::move(action));
    }

    if (focus_listing_after_load_ && !directory_loading_) {
      focus_listing_after_load_ = false;
      if (!actions_.empty())
        plainroot_ui_widget_accessibility_perform_action_v1(actions_.front()->control(),
                                                           PLAINROOT_UI_ACCESSIBILITY_ACTION_FOCUS);
    }
    if (status_error_.empty() && !directory_loading_) {
      if (selected_filter_has_mime() && entries_mime_classified_ &&
          !mime_database_available_) {
        set_status(tr("MIME type filtering is unavailable on this system."));
      } else if (visible.empty()) {
        set_status(search_query_.empty()
                       ? tr(recent_mode_ ? "No recent files."
                                         : "This folder is empty.")
                       : tr("No matching files."));
      } else {
        set_status("");
      }
    }
    request_redraw();
  }

  bool matches_selected_filter(
      const detail::DirectoryEntry &entry) const {
    if (entry.kind == PLAINROOT_CORE_FS_ENTRY_DIRECTORY ||
        selected_filter_index_ < 0 ||
        static_cast<size_t>(selected_filter_index_) >= filters_.size())
      return true;

    const BrowserFilter &filter =
        filters_[static_cast<size_t>(selected_filter_index_)];
    if (filter.patterns.empty())
      return true;
    for (const BrowserFilterPattern &pattern : filter.patterns) {
      if (pattern.type == 0U) {
        if (fnmatch(pattern.pattern.c_str(), entry.name.c_str(), 0) == 0)
          return true;
      } else if (pattern.type == 1U) {
        if (mime_database_available_ &&
            detail::mime_type_pattern_matches(entry.mime_types,
                                              pattern.pattern))
          return true;
      }
    }
    return false;
  }

  bool selected_filter_has_mime() const {
    if (selected_filter_index_ < 0 ||
        static_cast<size_t>(selected_filter_index_) >= filters_.size())
      return false;
    const BrowserFilter &filter =
        filters_[static_cast<size_t>(selected_filter_index_)];
    return std::any_of(filter.patterns.begin(), filter.patterns.end(),
                       [](const BrowserFilterPattern &pattern) {
                         return pattern.type == 1U;
                       });
  }

  static void set_label(plainroot_ui_widget *widget, const std::string &value) {
    if (widget == nullptr)
      return;
    (void)plainroot_ui_widget_set_text_v1(widget, value.c_str(),
                                          static_cast<uint32_t>(value.size()));
  }

  bool read_choice_value(size_t index, std::string &value) const {
    if (index >= choices_.size() || index >= choice_widgets_.size() ||
        index >= choice_selections_.size() ||
        choice_widgets_[index] == nullptr)
      return false;
    const BrowserChoice &choice = choices_[index];
    if (choice.options.empty()) {
      uint32_t checked = 0;
      if (plainroot_ui_checkbox_get_checked_v1(choice_widgets_[index],
                                                &checked) !=
          PLAINROOT_UI_RESULT_OK)
        return false;
      value = checked != 0U ? "true" : "false";
      return true;
    }

    int32_t selected = -1;
    uint32_t has_value = 0;
    if (plainroot_ui_dropdown_get_value_v1(choice_widgets_[index], &selected,
                                           &has_value) !=
            PLAINROOT_UI_RESULT_OK ||
        has_value == 0U || selected < 0 ||
        static_cast<size_t>(selected) >= choice.options.size())
      return false;
    value = choice.options[static_cast<size_t>(selected)].id;
    return true;
  }

  bool collect_choice_selections(
      std::vector<BrowserChoiceSelection> &selections) const {
    selections = choice_selections_;
    for (size_t index = 0; index < selections.size(); ++index)
      if (!read_choice_value(index, selections[index].value))
        return false;
    return true;
  }

  void set_status(const std::string &text) {
    set_label(status_label_, text);
    if (status_label_ != nullptr)
      (void)plainroot_ui_widget_set_visible_v1(status_label_, !text.empty());
  }

  static void window_ready(void *user_data, plainroot_toolkit_window *) {
    auto &self = *static_cast<Impl *>(user_data);
    if (self.preview_ != nullptr)
      plainroot_toolkit_file_preview_set_window_v1(self.preview_, self.window_);
    self.load_header_icon();
  }

  static void window_resized(
      void *user_data, plainroot_toolkit_window *,
      const plainroot_toolkit_window_state_v1 *state,
      const plainroot_ui_rect_v1 *content_bounds) {
    if (state == nullptr || content_bounds == nullptr ||
        (state->flags & PLAINROOT_TOOLKIT_WINDOW_CONFIGURED) == 0U)
      return;
    auto &self = *static_cast<Impl *>(user_data);
    self.update_viewport(content_bounds->width,
                         static_cast<float>(state->height));
  }

  static void storage_locations_activated(void *user_data,
                                          plainroot_ui_widget *) {
    auto &self = *static_cast<Impl *>(user_data);
    self.storage_expanded_ = !self.storage_expanded_;
    (void)plainroot_ui_widget_set_visible_v1(self.storage_view_widget_,
                                            self.storage_expanded_);
    set_label(self.storage_toggle_button_,
              tr(self.storage_expanded_ ? "Hide storage locations"
                                        : "Show storage locations"));
    self.request_redraw();
  }

  static void file_options_activated(void *user_data,
                                     plainroot_ui_widget *) {
    auto &self = *static_cast<Impl *>(user_data);
    self.file_options_expanded_ = !self.file_options_expanded_;
    (void)plainroot_ui_button_set_leading_icon_v1(self.file_options_button_,
        self.file_options_expanded_ ? PLAINROOT_UI_ICON_ARROW_UP : PLAINROOT_UI_ICON_EXPAND_MORE);
    (void)plainroot_ui_widget_set_visible_v1(self.filter_controls_,
                                            self.file_options_expanded_);
    self.request_redraw();
  }

  void update_browser_layout(float width, float height) {
    if (expanded_preview_slot_ == nullptr)
      return;
    const bool short_window = height < kShortWindowHeight;
    const bool show_sidebar = width >= kPlacesRailBreakpoint && !short_window;
    const bool use_options_button = !show_sidebar;
    (void)plainroot_ui_widget_set_visible_v1(file_options_button_, use_options_button);
    (void)plainroot_ui_widget_set_visible_v1(filter_controls_,
                                            !use_options_button || file_options_expanded_);
    const bool rail = width < kPlacesSidebarBreakpoint;
    const float sidebar_width = rail ? kPlacesRailWidth : kPlacesSidebarWidth;
    (void)plainroot_ui_widget_set_visible_v1(sidebar_, show_sidebar);
    (void)plainroot_ui_widget_set_visible_v1(places_title_, !rail);
    if (places_rail_ != rail) {
      places_rail_ = rail;
      (void)plainroot_ui_navigation_drawer_set_compact_v1(places_drawer_, rail);
      // Keep full names available to assistive technology and as tooltips.
      for (size_t index = 1; index < place_widgets_.size(); ++index) {
        const auto &name = places_[index - 1].label;
        (void)plainroot_ui_widget_set_text_v1(place_widgets_[index].second,
            rail ? "" : name.c_str(), rail ? 0U : static_cast<uint32_t>(name.size()));
      }
    }
    (void)plainroot_ui_scroll_area_set_viewport_width_v1(sidebar_, sidebar_width);
    (void)plainroot_ui_widget_set_visible_v1(places_dropdown_, !show_sidebar);
    const float content_width = width - (show_sidebar ? sidebar_width : 0.0F);
    const bool expanded_preview =
        content_width >= kExpandedControlsWidth + 2.0F * kPagePadding &&
        height >= kShortWindowHeight;
    if (expanded_preview != expanded_preview_) {
      expanded_preview_ = expanded_preview;
      update_preview();
    }
    /* Keep folder management behind overflow until all three location-action
     * groups fit inline, without shrinking their touch targets.
     */
    const bool compact_actions =
        width < kLocationActionsInlineWidth || height < kShortWindowHeight;
    if (title_ != nullptr)
      (void)plainroot_ui_widget_set_visible_v1(
          title_, height < kShortWindowHeight ? 0U : 1U);
    if (location_folder_actions_ != nullptr)
      (void)plainroot_ui_widget_set_visible_v1(location_folder_actions_,
                                               compact_actions ? 0U : 1U);
    if (bookmark_menu_item_ != nullptr)
      (void)plainroot_ui_widget_set_visible_v1(bookmark_menu_item_, compact_actions);
    if (new_folder_menu_item_ != nullptr)
      (void)plainroot_ui_widget_set_visible_v1(new_folder_menu_item_, compact_actions);
    request_redraw();
  }

  static void preview_activated(void *user_data, plainroot_ui_widget *) {
    auto &self = *static_cast<Impl *>(user_data);
    if (self.preview_path_.empty() || self.preview_sheet_open_) return;
    if (self.expanded_preview_) {
      self.show_expanded_preview_ = !self.show_expanded_preview_;
      self.update_preview();
    } else {
      self.open_preview_sheet();
    }
    self.request_redraw();
  }

  static void close_preview_activated(void *user_data, plainroot_ui_widget *) {
    auto &self = *static_cast<Impl *>(user_data);
    (void)plainroot_ui_context_dismiss_modal_v1(self.context_);
    self.request_redraw();
  }

  void open_preview_sheet() {
    if (plainroot_ui_widget_remove_child_v1(expanded_preview_slot_, preview_panel_) !=
        PLAINROOT_UI_RESULT_OK) return;
    // The opener's tooltip must not consume Escape once the sheet has focus.
    (void)plainroot_ui_widget_set_tooltip_v1(preview_toggle_, nullptr, 0);
    preview_sheet_open_ = true;
    update_preview();
    const plainroot_ui_modal_options_v1 options{sizeof(options), 1, 1, 0, 420};
    const auto result = plainroot_ui_context_show_sheet_v1(context_, preview_panel_,
        PLAINROOT_UI_SHEET_BOTTOM, &options,
        [](void *data, uint32_t) { static_cast<Impl *>(data)->restore_preview(); }, this);
    if (result != PLAINROOT_UI_RESULT_OK) {
      detail::trace("unable to open file preview sheet: result=%u", static_cast<unsigned>(result));
      restore_preview();
    }
  }

  void restore_preview() {
    preview_sheet_open_ = false;
    const std::string label = tr("Preview selected file");
    (void)plainroot_ui_widget_set_tooltip_v1(
        preview_toggle_, label.c_str(), static_cast<uint32_t>(label.size()));
    (void)add(expanded_preview_slot_, preview_panel_);
    update_preview();
    request_redraw();
  }

  void update_preview() {
    const bool selected = !preview_path_.empty();
    const bool show_side = selected && expanded_preview_ &&
                           show_expanded_preview_ && !preview_sheet_open_;
    const bool visible = selected && (show_side || preview_sheet_open_);
    (void)plainroot_ui_widget_set_enabled_v1(preview_toggle_, selected);
    (void)plainroot_ui_widget_set_visible_v1(preview_close_, preview_sheet_open_);
    (void)plainroot_ui_widget_set_visible_v1(
        expanded_preview_slot_, show_side);
    (void)plainroot_ui_widget_set_visible_v1(preview_panel_, visible);
    (void)plainroot_ui_widget_set_visible_v1(
        preview_widget_, preview_content_allowed_ && visible);
    if (preview_ != nullptr)
      plainroot_toolkit_file_preview_select_v1(
          preview_, visible && preview_content_allowed_ ? preview_path_.c_str() : nullptr);
    if (visible)
      loader_.inspect_metadata(preview_path_, generation_, ++preview_metadata_request_id_);
    else
      ++preview_metadata_request_id_;
  }

  void request_preview(const std::string &path, bool show_content = true) {
    preview_path_ = path;
    preview_content_allowed_ = show_content;
    clear_preview_info();
    update_preview();
  }

  void clear_preview() {
    preview_path_.clear();
    clear_preview_info();
    if (preview_sheet_open_)
      (void)plainroot_ui_context_dismiss_modal_immediately_v1(context_);
    else
      update_preview();
  }

  void clear_preview_info() {
    for (auto *row : preview_info_rows_) {
      (void)plainroot_ui_widget_remove_child_v1(preview_info_, row);
      (void)plainroot_ui_widget_destroy_subtree_v1(row);
    }
    preview_info_rows_.clear();
  }

  void apply_preview_metadata(const detail::DirectoryResult &result) {
    if (result.generation != generation_ || result.request_id != preview_metadata_request_id_ ||
        result.path != preview_path_ || result.result != PLAINROOT_CORE_FS_OK)
      return;
    detail::DirectoryEntry entry{};
    entry.name = result.path.substr(result.path.find_last_of('/') + 1U);
    entry.kind = result.metadata.kind;
    entry.size_bytes = result.metadata.size_bytes;
    entry.modified_unix_seconds = result.metadata.modified_unix_seconds;
    entry.modified_nanoseconds = result.metadata.modified_nanoseconds;
    entry.metadata_available = true;
    for (const auto &candidate : entries_) {
      const std::string path = candidate.path.empty()
          ? join_path(current_path_, candidate.name) : candidate.path;
      if (path == result.path) { entry.mime_types = candidate.mime_types; break; }
    }
    clear_preview_info();
    auto fields = detail::format_directory_metadata_displays(
        entry, tr("Folder"), tr("Unknown type"));
    fields.push_back({"Location", display_path(parent_path(result.path)), true});
    for (const auto &field : fields) {
      const std::string text = tr(field.label_message.c_str()) + ": " +
                               display_path(field.value);
      auto *label = plainroot_ui_label_create_v1(context_, text.c_str(),
          static_cast<uint32_t>(text.size()), PLAINROOT_UI_COLOR_ON_SURFACE_VARIANT_V3, 0.0F);
      if (label == nullptr) continue;
      (void)plainroot_ui_label_set_typography_v1(label, PLAINROOT_UI_LABEL_BODY_SMALL);
      if (add(preview_info_, label)) preview_info_rows_.push_back(label);
      else (void)plainroot_ui_widget_destroy_subtree_v1(label);
    }
    request_redraw();
  }

  static void list_activated(void *user_data, plainroot_ui_widget *) {
    static_cast<Impl *>(user_data)->set_grid(false);
  }

  static void grid_activated(void *user_data, plainroot_ui_widget *) {
    static_cast<Impl *>(user_data)->set_grid(true);
  }

  void set_grid(bool enabled) {
    auto &self = *this;
    if (updating_view_controls_) return;
    updating_view_controls_ = true;
    (void)plainroot_ui_icon_button_set_checked_v1(list_button_, !enabled);
    (void)plainroot_ui_icon_button_set_checked_v1(grid_button_, enabled);
    updating_view_controls_ = false;
    if (grid_view_ == enabled) return;
    if (file_actions_ != nullptr)
      plainroot_toolkit_file_actions_close_v1(file_actions_);
    plainroot_toolkit_tile_images_clear_v1(tile_images_);
    auto *old_container = self.grid_view_ ? self.entries_grid_ : self.entries_list_;
    auto *new_container = enabled ? self.entries_grid_ : self.entries_list_;
    for (auto *row : self.rows_) {
      (void)plainroot_ui_widget_remove_child_v1(old_container, row);
      (void)plainroot_ui_widget_destroy_subtree_v1(row);
    }
    self.rows_.clear();
    if (plainroot_ui_widget_remove_child_v1(self.browser_body_, old_container) != PLAINROOT_UI_RESULT_OK) return;
    if (!self.add(self.browser_body_, new_container)) { (void)self.add(self.browser_body_, old_container); return; }
    // Reattach the preview slot after the entries to preserve reading order.
    (void)plainroot_ui_widget_remove_child_v1(self.browser_body_, self.expanded_preview_slot_);
    (void)self.add(self.browser_body_, self.expanded_preview_slot_);
    self.grid_view_ = enabled;
    self.render_entries();
  }

  void set_storage_status(const std::string &text) {
    if (storage_view_ != nullptr)
      storage_view_->set_status(text);
  }

  void request_redraw() {
    if (window_ != nullptr)
      (void)plainroot_toolkit_window_request_redraw(window_);
  }

  plainroot_toolkit_application *application_ = nullptr;
  plainroot_ui_context *context_ = nullptr;
  plainroot_toolkit_window *window_ = nullptr;
  CompletionFn completion_ = nullptr;
  void *completion_user_data_ = nullptr;
  detail::TaskPoster task_poster_;
  std::string requested_title_;
  std::string recent_application_id_ = "Plainroot FileChooser";
  std::string accept_label_;
  std::string accept_label_display_;
  std::string accept_label_mnemonic_;
  detail::DirectoryLoader loader_;
  std::unique_ptr<detail::StorageLocationsView> storage_view_;
  bool storage_catalog_complete_ = false;
  bool storage_operation_pending_ = false;
  detail::NetworkOperationTracker network_operation_tracker_;
  std::unique_ptr<detail::StorageBridge> storage_bridge_;
  bool ui_ready_ = false;
  bool select_directory_ = false;
  bool allow_multiple_ = false;
  bool save_file_ = false;
  bool allow_read_only_ = false;
  bool writable_ = true;
  bool finished_ = false;
  bool show_hidden_ = false;
  bool details_visible_ = false;
  bool initializing_filter_dropdown_ = false;
  bool initializing_sort_dropdown_ = false;
  bool initializing_details_switch_ = false;
  bool initializing_places_dropdown_ = false;
  bool initializing_choice_controls_ = false;
  bool overwrite_dialog_open_ = false;
  bool overwrite_confirmed_ = false;
  bool new_folder_created_ = false;
  bool folder_creation_pending_ = false;
  plainroot_toolkit_directory_watch *watch_ = nullptr;
  bool refresh_again_ = false;
  bool background_listing_ = false;
  bool directory_loading_ = false;
  bool location_request_pending_ = false;
  bool setting_symlink_selection_ = false;
  bool recent_mode_ = false;
  bool entries_mime_classified_ = false;
  bool mime_database_available_ = false;
  bool entries_metadata_collected_ = false;
  bool bookmarks_available_ = true;
  int32_t selected_filter_index_ = -1;
  detail::DirectorySortOrder sort_order_ =
      detail::DirectorySortOrder::name_ascending;
  uint64_t generation_ = 0;
  uint64_t location_request_id_ = 0;
  uint64_t folder_create_request_id_ = 0;
  uint64_t symlink_selection_request_id_ = 0;
  std::string current_path_;
  std::string search_query_;
  std::string initial_filename_;
  std::vector<std::string> save_files_;
  std::string pending_save_path_;
  std::string selected_path_;
  std::string pending_action_menu_path_;
  std::string range_anchor_;
  std::vector<std::string> history_;
  bool range_selecting_ = false;
  bool focus_listing_after_load_ = false;
  plainroot_core_fs_entry_kind_v1 selected_kind_ = PLAINROOT_CORE_FS_ENTRY_UNKNOWN;
  std::vector<std::string> selected_paths_;
  std::unordered_map<uint64_t, std::string> pending_symlink_selections_;
  std::vector<BrowserFilter> filters_;
  std::vector<BrowserChoice> choices_;
  std::vector<BrowserChoiceSelection> choice_selections_;
  std::vector<detail::Bookmark> bookmarks_;
  std::vector<Place> places_;
  std::vector<std::pair<plainroot_ui_widget *, plainroot_ui_widget *>> place_widgets_;
  std::string status_error_;
  std::vector<detail::DirectoryEntry> entries_;
  std::vector<plainroot_ui_widget *> rows_;
  std::vector<std::unique_ptr<EntryAction>> actions_;
  std::vector<plainroot_ui_widget *> breadcrumb_widgets_;
  std::vector<std::unique_ptr<BreadcrumbAction>> breadcrumb_actions_;
  std::vector<std::unique_ptr<ChoiceAction>> choice_actions_;
  std::vector<plainroot_ui_widget *> choice_widgets_;
  plainroot_ui_widget *breadcrumb_scroll_ = nullptr;
  plainroot_ui_widget *breadcrumb_strip_ = nullptr;
  plainroot_ui_widget *location_button_ = nullptr;
  plainroot_ui_widget *location_path_row_ = nullptr;
  plainroot_ui_widget *location_entry_row_ = nullptr;
  plainroot_ui_widget *location_entry_actions_ = nullptr;
  plainroot_ui_widget *location_folder_actions_ = nullptr;
  plainroot_ui_widget *location_field_ = nullptr;
  plainroot_ui_widget *location_go_button_ = nullptr;
  plainroot_ui_widget *location_cancel_button_ = nullptr;
  plainroot_ui_widget *filter_controls_ = nullptr;
  plainroot_ui_widget *file_options_button_ = nullptr;
  bool file_options_expanded_ = false;
  plainroot_ui_widget *new_folder_button_ = nullptr;
  plainroot_ui_widget *new_folder_form_ = nullptr;
  plainroot_ui_widget *new_folder_field_ = nullptr;
  plainroot_ui_widget *new_folder_create_button_ = nullptr;
  plainroot_ui_widget *new_folder_cancel_button_ = nullptr;
  plainroot_ui_widget *filename_field_ = nullptr;
  plainroot_ui_widget *search_field_ = nullptr;
  plainroot_ui_widget *hidden_switch_ = nullptr;
  plainroot_ui_widget *details_switch_ = nullptr;
  plainroot_ui_widget *sidebar_ = nullptr;
  plainroot_ui_widget *places_title_ = nullptr;
  plainroot_toolkit_app_bar *app_bar_ = nullptr;
  plainroot_ui_widget *places_drawer_ = nullptr;
  bool places_rail_ = false;
  plainroot_ui_widget *places_dropdown_ = nullptr;
  plainroot_ui_widget *bookmark_button_ = nullptr;
  plainroot_ui_widget *more_actions_button_ = nullptr;
  plainroot_ui_widget *more_actions_menu_ = nullptr;
  plainroot_ui_widget *bookmark_menu_item_ = nullptr;
  plainroot_ui_widget *new_folder_menu_item_ = nullptr;
  plainroot_ui_widget *storage_toggle_button_ = nullptr;
  plainroot_ui_widget *storage_view_widget_ = nullptr;
  plainroot_ui_widget *filter_dropdown_ = nullptr;
  plainroot_ui_widget *sort_dropdown_ = nullptr;
  plainroot_ui_widget *recent_sort_option_ = nullptr;
  plainroot_ui_widget *page_scroll_ = nullptr;
  plainroot_ui_widget *browser_body_ = nullptr;
  plainroot_ui_widget *entries_list_ = nullptr;
  plainroot_ui_widget *entries_grid_ = nullptr;
  plainroot_ui_widget *list_button_ = nullptr;
  plainroot_ui_widget *grid_button_ = nullptr;
  bool grid_view_ = false;
  bool updating_view_controls_ = false;
  plainroot_toolkit_tile_images *tile_images_ = nullptr;
  plainroot_toolkit_file_preview *preview_ = nullptr;
  plainroot_toolkit_file_actions *file_actions_ = nullptr;
  plainroot_ui_widget *file_actions_menu_item_ = nullptr;
  plainroot_ui_widget *preview_widget_ = nullptr;
  plainroot_ui_widget *preview_info_ = nullptr;
  std::vector<plainroot_ui_widget *> preview_info_rows_;
  uint64_t preview_metadata_request_id_ = 0;
  plainroot_ui_widget *preview_toggle_ = nullptr;
  plainroot_ui_widget *preview_close_ = nullptr;
  plainroot_ui_widget *expanded_preview_slot_ = nullptr;
  plainroot_ui_widget *preview_panel_ = nullptr;
  plainroot_ui_widget *preview_heading_ = nullptr;
  plainroot_ui_widget *status_label_ = nullptr;
  plainroot_ui_widget *selected_label_ = nullptr;
  plainroot_ui_widget *read_only_checkbox_ = nullptr;
  bool storage_expanded_ = false;
  bool expanded_preview_ = false;
  bool show_expanded_preview_ = true;
  bool preview_sheet_open_ = false;
  bool preview_content_allowed_ = false;
  plainroot_ui_widget *title_ = nullptr;
  std::string preview_path_;
};

BrowserController::BrowserController(plainroot_toolkit_application *application,
                                     plainroot_ui_context *context,
                                     CompletionFn completion,
                                     void *completion_user_data,
                                     detail::TaskPoster task_poster)
    : impl_(std::make_unique<Impl>(application, context, completion,
                                  completion_user_data,
                                  std::move(task_poster))) {}

BrowserController::~BrowserController() = default;

bool BrowserController::ready() const { return impl_ && impl_->ready(); }

void BrowserController::shutdown() {
  if (impl_)
    impl_->shutdown();
}

bool BrowserController::create_ui() { return impl_ && impl_->create_ui(); }

void BrowserController::update_viewport(float width, float height) {
  if (impl_)
    impl_->update_viewport(width, height);
}

void BrowserController::set_window(plainroot_toolkit_window *window) {
  if (impl_)
    impl_->set_window(window);
}

void BrowserController::set_title(std::string title) {
  if (impl_)
    impl_->set_title(std::move(title));
}

void BrowserController::set_recent_application_id(std::string application_id) {
  if (impl_)
    impl_->set_recent_application_id(std::move(application_id));
}

void BrowserController::record_recent_paths(
    const std::vector<std::string> &paths, bool allow_missing) {
  if (impl_)
    impl_->record_recent_paths(paths, allow_missing);
}

void BrowserController::set_select_directory(bool select_directory) {
  if (impl_)
    impl_->set_select_directory(select_directory);
}

void BrowserController::set_allow_multiple(bool allow_multiple) {
  if (impl_)
    impl_->set_allow_multiple(allow_multiple);
}

void BrowserController::set_filters(std::vector<BrowserFilter> filters,
                                    int32_t selected_filter) {
  if (impl_)
    impl_->set_filters(std::move(filters), selected_filter);
}

void BrowserController::set_choices(std::vector<BrowserChoice> choices) {
  if (impl_)
    impl_->set_choices(std::move(choices));
}

void BrowserController::set_allow_read_only(bool allow_read_only) {
  if (impl_)
    impl_->set_allow_read_only(allow_read_only);
}

void BrowserController::set_save_file(bool save_file) {
  if (impl_)
    impl_->set_save_file(save_file);
}

void BrowserController::set_save_files(std::vector<std::string> filenames) {
  if (impl_)
    impl_->set_save_files(std::move(filenames));
}

void BrowserController::set_initial_filename(std::string filename) {
  if (impl_)
    impl_->set_initial_filename(std::move(filename));
}

void BrowserController::set_accept_label(std::string label) {
  if (impl_)
    impl_->set_accept_label(std::move(label));
}

void BrowserController::navigate(std::string path) {
  if (impl_)
    impl_->navigate(std::move(path));
}

void BrowserController::cancel() {
  if (impl_)
    impl_->cancel();
}

} // namespace plainroot::filechooser
