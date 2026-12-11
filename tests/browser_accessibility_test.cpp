#include "../src/browser_controller.hpp"
#include "../src/ui_context_factory.hpp"

#include <plainroot/i18n/i18n.h>
#include <plainroot/ui/widgets.h>
#include <plainroot/ui/motion.h>
#include <plainroot/ui/accessibility.h>

#include <glib.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <unistd.h>

namespace {

class TemporaryConfigHome {
public:
  TemporaryConfigHome() {
    if (const char *previous = std::getenv("XDG_CONFIG_HOME")) {
      had_previous_ = true;
      previous_ = previous;
    }

    std::string pattern = "/tmp/plainroot-filechooser-accessibility-XXXXXX";
    std::vector<char> writable_pattern(pattern.begin(), pattern.end());
    writable_pattern.push_back('\0');
    char *created = ::mkdtemp(writable_pattern.data());
    if (created == nullptr)
      return;

    root_ = created;
    if (::setenv("XDG_CONFIG_HOME", root_.c_str(), 1) != 0)
      return;

    std::error_code error;
    std::filesystem::create_directories(root_ / "gtk-3.0", error);
    if (error)
      return;
    browse_directory_ = root_ / "browse";
    std::filesystem::create_directories(browse_directory_, error);
    ready_ = !error;
  }

  TemporaryConfigHome(const TemporaryConfigHome &) = delete;
  TemporaryConfigHome &operator=(const TemporaryConfigHome &) = delete;

  ~TemporaryConfigHome() {
    if (had_previous_)
      (void)::setenv("XDG_CONFIG_HOME", previous_.c_str(), 1);
    else
      (void)::unsetenv("XDG_CONFIG_HOME");

    std::error_code ignored;
    if (!root_.empty())
      std::filesystem::remove_all(root_, ignored);
  }

  bool ready() const { return ready_; }
  const std::filesystem::path &browse_directory() const {
    return browse_directory_;
  }
  std::filesystem::path bookmarks_file() const {
    return root_ / "gtk-3.0" / "bookmarks";
  }

private:
  std::filesystem::path root_;
  std::filesystem::path browse_directory_;
  std::string previous_;
  bool had_previous_ = false;
  bool ready_ = false;
};

bool require(bool condition, const char *message) {
  if (condition)
    return true;
  std::cerr << "FAIL: " << message << '\n';
  return false;
}

const plainroot_ui_widget *find_widget(const plainroot_ui_widget *parent,
                                      const std::string &name,
                                      uint32_t role) {
  if (parent == nullptr)
    return nullptr;

  plainroot_ui_accessibility_info_v1 info{};
  info.struct_size = sizeof(info);
  if (plainroot_ui_widget_accessibility_v1(parent, &info) ==
          PLAINROOT_UI_RESULT_OK &&
      info.role == role &&
      info.name_utf8 != nullptr &&
      std::string(info.name_utf8, info.name_length) == name)
    return parent;

  size_t child_count = 0;
  if (plainroot_ui_widget_accessibility_child_count_v1(parent, &child_count) !=
      PLAINROOT_UI_RESULT_OK)
    return nullptr;
  for (size_t index = 0; index < child_count; ++index) {
    const plainroot_ui_widget *child = nullptr;
    if (plainroot_ui_widget_accessibility_child_at_v1(parent, index, &child) !=
        PLAINROOT_UI_RESULT_OK)
      continue;
    if (const auto *match = find_widget(child, name, role); match != nullptr)
      return match;
  }
  return nullptr;
}

plainroot_ui_rect_v1 widget_bounds(const plainroot_ui_widget *widget) {
  plainroot_ui_rect_v1 bounds{};
  bounds.struct_size = sizeof(bounds);
  if (widget == nullptr ||
      plainroot_ui_widget_bounds_v1(
          const_cast<plainroot_ui_widget *>(widget), &bounds) !=
          PLAINROOT_UI_RESULT_OK)
    bounds.width = -1.0F;
  return bounds;
}

bool fits_width(const plainroot_ui_widget *widget, float width) {
  const auto bounds = widget_bounds(widget);
  return bounds.width > 0.0F && bounds.x >= -0.5F &&
         bounds.x + bounds.width <= width + 0.5F;
}

bool fits_viewport(const plainroot_ui_widget *widget, float width,
                   float height) {
  const auto bounds = widget_bounds(widget);
  return bounds.width > 0.0F && bounds.height > 0.0F &&
         bounds.x >= -0.5F && bounds.y >= -0.5F &&
         bounds.x + bounds.width <= width + 0.5F &&
         bounds.y + bounds.height <= height + 0.5F;
}

bool shares_row(const plainroot_ui_widget *first,
                const plainroot_ui_widget *second) {
  const auto first_bounds = widget_bounds(first);
  const auto second_bounds = widget_bounds(second);
  return first_bounds.height > 0.0F && second_bounds.height > 0.0F &&
         std::abs(first_bounds.y - second_bounds.y) <= 1.0F;
}

bool is_below(const plainroot_ui_widget *first,
              const plainroot_ui_widget *second) {
  return widget_bounds(first).y > widget_bounds(second).y;
}

bool centers_share_row(const plainroot_ui_widget *first,
                       const plainroot_ui_widget *second) {
  const auto a = widget_bounds(first);
  const auto b = widget_bounds(second);
  return a.height > 0.0F && b.height > 0.0F &&
         std::abs((a.y + a.height / 2.0F) -
                  (b.y + b.height / 2.0F)) <= 1.0F;
}

bool stable_name_after_input(const plainroot_ui_widget *field,
                             const std::string &name,
                             const std::string &value) {
  auto *mutable_field = const_cast<plainroot_ui_widget *>(field);
  if (field == nullptr ||
      plainroot_ui_widget_set_text_v1(
          mutable_field, value.c_str(), static_cast<uint32_t>(value.size())) !=
          PLAINROOT_UI_RESULT_OK)
    return false;

  plainroot_ui_accessibility_info_v1 info{};
  info.struct_size = sizeof(info);
  return plainroot_ui_widget_accessibility_v1(field, &info) ==
             PLAINROOT_UI_RESULT_OK &&
         info.name_utf8 != nullptr &&
         std::string(info.name_utf8, info.name_length) == name;
}

bool dispatch_key(plainroot_ui_context *context, uint32_t key, uint32_t modifiers = 0) {
  plainroot_ui_event_v1 event{};
  event.struct_size = sizeof(event);
  event.type = PLAINROOT_UI_EVENT_KEY_DOWN;
  event.key = key;
  event.modifiers = modifiers;
  if (plainroot_ui_context_handle_event_v1(context, &event) !=
      PLAINROOT_UI_RESULT_OK)
    return false;
  event.type = PLAINROOT_UI_EVENT_KEY_UP;
  return plainroot_ui_context_handle_event_v1(context, &event) ==
         PLAINROOT_UI_RESULT_OK;
}

bool dispatch_pointer_click(plainroot_ui_context *context,
                            const plainroot_ui_widget *widget, uint32_t modifiers = 0) {
  const auto bounds = widget_bounds(widget);
  if (bounds.width <= 0.0F || bounds.height <= 0.0F)
    return false;

  plainroot_ui_event_v1 event{};
  event.struct_size = sizeof(event);
  event.x = bounds.x + bounds.width * 0.5F;
  event.y = bounds.y + bounds.height * 0.5F;
  event.type = PLAINROOT_UI_EVENT_POINTER_DOWN;
  event.modifiers = modifiers;
  if (plainroot_ui_context_handle_event_v1(context, &event) !=
      PLAINROOT_UI_RESULT_OK)
    return false;
  event.type = PLAINROOT_UI_EVENT_POINTER_UP;
  return plainroot_ui_context_handle_event_v1(context, &event) ==
         PLAINROOT_UI_RESULT_OK;
}

class ApplicationTaskQueue {
public:
  plainroot_toolkit_result_v1 post(
      plainroot_toolkit_application_task_fn callback, void *user_data,
      plainroot_toolkit_application_task_destroy_fn destroy) {
    if (callback == nullptr)
      return PLAINROOT_TOOLKIT_RESULT_INVALID_ARGUMENT;
    {
      std::lock_guard lock(mutex_);
      tasks_.push_back({callback, user_data, destroy});
    }
    changed_.notify_one();
    return PLAINROOT_TOOLKIT_RESULT_OK;
  }

  bool dispatch_one(std::chrono::milliseconds timeout) {
    Task task{};
    {
      std::unique_lock lock(mutex_);
      if (!changed_.wait_for(lock, timeout,
                             [&] { return !tasks_.empty(); }))
        return false;
      task = tasks_.front();
      tasks_.pop_front();
    }
    if (task.callback != nullptr)
      task.callback(task.user_data);
    if (task.destroy != nullptr)
      task.destroy(task.user_data);
    return true;
  }

  void dispatch_ready() {
    while (dispatch_one(std::chrono::milliseconds(0))) {
    }
  }

  ~ApplicationTaskQueue() {
    std::deque<Task> remaining;
    {
      std::lock_guard lock(mutex_);
      remaining.swap(tasks_);
    }
    for (const Task &task : remaining) {
      if (task.destroy != nullptr)
        task.destroy(task.user_data);
    }
  }

private:
  struct Task {
    plainroot_toolkit_application_task_fn callback = nullptr;
    void *user_data = nullptr;
    plainroot_toolkit_application_task_destroy_fn destroy = nullptr;
  };

  std::mutex mutex_;
  std::condition_variable changed_;
  std::deque<Task> tasks_;
};

struct SelectionResult {
  bool called = false;
  bool accepted = false;
  bool writable = true;
  std::vector<std::string> paths;
};

void selection_completed(
    void *user_data, bool accepted, bool writable,
    const std::vector<std::string> &native_paths,
    const plainroot::filechooser::BrowserFilter *,
    const std::vector<plainroot::filechooser::BrowserChoiceSelection> &) {
  auto &result = *static_cast<SelectionResult *>(user_data);
  result.called = true;
  result.accepted = accepted;
  result.writable = writable;
  result.paths = native_paths;
}

bool is_expanded(const plainroot_ui_widget *widget) {
  plainroot_ui_accessibility_info_v1 info{};
  info.struct_size = sizeof(info);
  return widget != nullptr &&
         plainroot_ui_widget_accessibility_v1(widget, &info) ==
             PLAINROOT_UI_RESULT_OK &&
         (info.state & PLAINROOT_UI_WIDGET_STATE_EXPANDED) != 0;
}

bool initialize_localization() {
  std::array<char, 512> error{};
  plainroot_i18n_options_v1 options{};
  options.struct_size = sizeof(options);
  options.fallback_language_tag = "en";
  return plainroot_i18n_initialize_v1(&options, error.data(), error.size()) ==
             PLAINROOT_I18N_RESULT_OK &&
         plainroot_i18n_bind_domain_v1("plainroot-filechooser", nullptr,
                                      error.data(), error.size()) ==
             PLAINROOT_I18N_RESULT_OK;
}

std::string localized(const char *source) {
  const char *translated =
      plainroot_i18n_gettext_v1("plainroot-filechooser", source);
  return translated == nullptr ? source : translated;
}

int run_russian_portal_layout_test() {
  TemporaryConfigHome temporary_config;
  if (!require(temporary_config.ready(), "isolated config home") ||
      !require(initialize_localization(), "Russian localization"))
    return 1;
  const auto hidden_label = localized("Show hidden files");
  if (!require(hidden_label != "Show hidden files", "Russian catalog active"))
    return 1;

  std::unique_ptr<plainroot_ui_context, decltype(&plainroot_ui_context_destroy)>
      context(plainroot::filechooser::make_ui_context("ru"),
              &plainroot_ui_context_destroy);
  if (!require(context != nullptr, "Russian UI context"))
    return 1;
  plainroot::filechooser::BrowserController controller(nullptr, context.get());
  controller.set_allow_read_only(true);
  controller.set_filters(
      {{"Текстовые файлы", {{0U, "*.md"}}}, {"Все файлы", {{0U, "*"}}}}, 0);
  if (!require(controller.ready() && controller.create_ui(), "portal browser UI"))
    return 1;
  controller.navigate(temporary_config.browse_directory().string());

  plainroot_ui_rect_v1 bounds{};
  bounds.struct_size = sizeof(bounds);
  bounds.height = 720.0F;
  const auto layout_at = [&](float width) {
    bounds.width = width;
    controller.update_viewport(width, bounds.height);
    return plainroot_ui_context_layout_v1(context.get(), &bounds) ==
           PLAINROOT_UI_RESULT_OK;
  };
  if (!require(layout_at(1000.0F), "Russian portal default layout"))
    return 1;
  const plainroot_ui_widget *root = nullptr;
  if (!require(plainroot_ui_context_get_accessibility_root_v1(context.get(), &root) ==
                   PLAINROOT_UI_RESULT_OK,
               "Russian portal accessibility root"))
    return 1;
  const auto *hidden = find_widget(root, hidden_label, PLAINROOT_UI_WIDGET_SWITCH);
  const auto *details =
      find_widget(root, localized("Show file details"), PLAINROOT_UI_WIDGET_SWITCH);
  const auto *storage =
      find_widget(root, localized("Show storage locations"), PLAINROOT_UI_WIDGET_BUTTON);
  if (!require(fits_viewport(hidden, bounds.width, bounds.height) &&
                   fits_viewport(details, bounds.width, bounds.height) &&
                   fits_viewport(storage, bounds.width, bounds.height) &&
                   widget_bounds(hidden).y < widget_bounds(details).y &&
                   widget_bounds(details).y < widget_bounds(storage).y,
               "Russian portal controls stack at the default width"))
    return 1;
  return require(layout_at(1366.0F) && shares_row(hidden, details) &&
                     shares_row(details, storage) &&
                     fits_viewport(storage, bounds.width, bounds.height),
                 "Russian portal controls return to one row with space")
             ? 0
             : 1;
}

int run_rtl_responsive_layout_test(const char *language_tag) {
  const bool arabic = std::strcmp(language_tag, "ar") == 0;
  const char *places_label = arabic ? "الأماكن" : "מקומות";
  const char *more_actions_label = arabic ? "إجراءات أخرى" : "פעולות נוספות";
  const char *folder_name_label = arabic ? "اسم المجلد" : "שם התיקייה";
  const char *cancel_label = arabic ? "إلغاء" : "ביטול";
  const char *bookmark_label =
      arabic ? "إضافة المجلد إلى الإشارات المرجعية" : "הוספת התיקייה לסימניות";
  const char *remove_bookmark_label =
      arabic ? "إزالة الإشارة المرجعية" : "הסרת הסימנייה";
  const char *new_folder_label = arabic ? "مجلد جديد" : "תיקייה חדשה";
  const char *hidden_files_label =
      arabic ? "إظهار الملفات المخفية" : "הצגת קבצים מוסתרים";
  TemporaryConfigHome temporary_config;
  if (!require(temporary_config.ready(),
               "isolated config home for RTL responsive layout"))
    return 1;

  if (!require(initialize_localization(), "RTL FileChooser localization"))
    return 1;
  const char *translated_filter_hint = plainroot_i18n_gettext_v1(
      "plainroot-filechooser", "Filter files");
  const std::string filter_hint =
      translated_filter_hint == nullptr ? "Filter files"
                                        : translated_filter_hint;
  const char *translated_accept =
      plainroot_i18n_gettext_v1("plainroot-filechooser", "Select");
  const std::string accept_label =
      translated_accept == nullptr ? "Select" : translated_accept;
  const std::string preview_heading = localized("Preview");
  const std::string unavailable_preview =
      localized("Empty file");

  const std::filesystem::path text_file =
      temporary_config.browse_directory() / "notes.txt";
  const std::filesystem::path hidden_text_file =
      temporary_config.browse_directory() / ".draft.txt";
  const std::filesystem::path image_file =
      temporary_config.browse_directory() / "picture.png";
  {
    std::ofstream text_output(text_file);
    std::ofstream hidden_text_output(hidden_text_file);
    std::ofstream image_output(image_file, std::ios::binary);
    if (!require(text_output.good() && hidden_text_output.good() &&
                     image_output.good(),
                 "RTL directory fixture creation"))
      return 1;
    text_output << "Plainroot RTL browser fixture\n";
    hidden_text_output << "Hidden Plainroot RTL browser fixture\n";
    // An empty image exercises the shared preview fallback.
  }
  for (int index = 0; index < 24; ++index) {
    const auto path = temporary_config.browse_directory() /
                      ("row-" + std::to_string(index) + ".txt");
    if (!require(std::ofstream(path).good(), "scrolling fixture creation"))
      return 1;
  }

  std::unique_ptr<plainroot_ui_context, decltype(&plainroot_ui_context_destroy)>
      context(plainroot::filechooser::make_ui_context(language_tag),
              &plainroot_ui_context_destroy);
  if (!require(context != nullptr, "RTL UI context creation"))
    return 1;

  ApplicationTaskQueue task_queue;
  SelectionResult selection;
  plainroot::filechooser::BrowserController controller(
      nullptr, context.get(), &selection_completed, &selection,
      [&task_queue](plainroot_toolkit_application_task_fn callback,
                    void *user_data,
                    plainroot_toolkit_application_task_destroy_fn destroy) {
        return task_queue.post(callback, user_data, destroy);
      });
  controller.set_filters(
      {{"Text files", {{0U, "*.txt"}}},
       {"Image files", {{0U, "*.png"}}}},
      0);
  if (!require(controller.ready(), "directory worker startup") ||
      !require(controller.create_ui(), "RTL browser UI creation"))
    return 1;
  controller.navigate(temporary_config.browse_directory().string());

  struct Viewport {
    float width;
    float height;
    const char *name;
  };
  constexpr std::array<Viewport, 5> viewports{{
      {390.0F, 844.0F, "phone portrait"},
      {844.0F, 390.0F, "phone landscape"},
      {768.0F, 1024.0F, "tablet portrait"},
      {1024.0F, 768.0F, "tablet landscape"},
      {1366.0F, 768.0F, "laptop"},
  }};

  plainroot_ui_rect_v1 bounds{};
  bounds.struct_size = sizeof(bounds);
  for (const Viewport &viewport : viewports) {
    controller.update_viewport(viewport.width, viewport.height);
    bounds.width = viewport.width;
    bounds.height = viewport.height;
    const auto result = plainroot_ui_context_layout_v1(context.get(), &bounds);
    if (result != PLAINROOT_UI_RESULT_OK) {
      std::cerr << "RTL responsive layout failed at " << viewport.name << " ("
                << viewport.width << 'x' << viewport.height << ", UI result "
                << static_cast<unsigned>(result) << ")\n";
      return 1;
    }
  }

  const auto layout_at = [&](float width, float height) {
    controller.update_viewport(width, height);
    bounds.width = width;
    bounds.height = height;
    return plainroot_ui_context_layout_v1(context.get(), &bounds) ==
           PLAINROOT_UI_RESULT_OK;
  };
  const auto pump_until = [&](const auto &predicate, float width = 390.0F,
                              float height = 844.0F) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::seconds(5);
    while (!predicate()) {
      const auto now = std::chrono::steady_clock::now();
      if (now >= deadline)
        return false;
      const auto remaining = std::chrono::duration_cast<
          std::chrono::milliseconds>(deadline - now);
      (void)task_queue.dispatch_one(std::min(remaining, std::chrono::milliseconds(10)));
      while (g_main_context_iteration(nullptr, FALSE)) {}
      if (!layout_at(width, height))
        return false;
    }
    return true;
  };
  const auto bookmark_is_present = [&] {
    std::ifstream input(temporary_config.bookmarks_file());
    const std::string contents{std::istreambuf_iterator<char>(input),
                               std::istreambuf_iterator<char>()};
    return contents.find(temporary_config.browse_directory().string()) !=
           std::string::npos;
  };
  const plainroot_ui_widget *root = nullptr;
  const auto open_folder_form = [&](const plainroot_ui_widget *action) {
    if (action == nullptr || !dispatch_pointer_click(context.get(), action) ||
        plainroot_ui_context_layout_v1(context.get(), &bounds) !=
            PLAINROOT_UI_RESULT_OK)
      return false;
    const plainroot_ui_widget *root = nullptr;
    return plainroot_ui_context_get_accessibility_root_v1(
               context.get(), &root) == PLAINROOT_UI_RESULT_OK &&
           find_widget(root, folder_name_label,
                       PLAINROOT_UI_WIDGET_TEXT_FIELD) != nullptr;
  };
  const auto cancel_folder_form = [&] {
    const auto *cancel =
        find_widget(root, cancel_label, PLAINROOT_UI_WIDGET_BUTTON);
    return cancel != nullptr && dispatch_pointer_click(context.get(), cancel) &&
           plainroot_ui_context_layout_v1(context.get(), &bounds) ==
               PLAINROOT_UI_RESULT_OK &&
           find_widget(root, folder_name_label,
                       PLAINROOT_UI_WIDGET_TEXT_FIELD) == nullptr;
  };

  if (!require(plainroot_ui_context_get_accessibility_root_v1(
                   context.get(), &root) == PLAINROOT_UI_RESULT_OK,
               "RTL responsive accessibility root"))
    return 1;

  const bool initial_text_listing = pump_until([&] {
    return find_widget(root, "notes.txt", PLAINROOT_UI_WIDGET_BUTTON) != nullptr;
  });
  const bool initial_filter_results =
      initial_text_listing &&
      find_widget(root, "picture.png", PLAINROOT_UI_WIDGET_BUTTON) == nullptr;
  if (!require(initial_filter_results,
               "RTL text filter renders matching file rows and hides other files"))
    return 1;

  for (const auto &viewport : viewports) {
    if (!require(layout_at(viewport.width, viewport.height),
                 "long directory lays out at each reference size"))
      return 1;
    const auto *accept =
        find_widget(root, accept_label, PLAINROOT_UI_WIDGET_BUTTON);
    const auto *cancel =
        find_widget(root, cancel_label, PLAINROOT_UI_WIDGET_BUTTON);
    const auto *filename = find_widget(root, localized("File name"),
                                       PLAINROOT_UI_WIDGET_TEXT_FIELD);
    const auto *first =
        find_widget(root, "notes.txt", PLAINROOT_UI_WIDGET_BUTTON);
    const auto *last =
        find_widget(root, "row-23.txt", PLAINROOT_UI_WIDGET_BUTTON);
    const auto first_before = widget_bounds(first);
    const auto footer_before = widget_bounds(accept);
    const auto filename_before = widget_bounds(filename);
    if (!require(fits_viewport(accept, viewport.width, viewport.height) &&
                     fits_viewport(cancel, viewport.width, viewport.height) &&
                     fits_viewport(filename, viewport.width, viewport.height) &&
                     footer_before.x < widget_bounds(cancel).x,
                 "RTL filename and actions fit and follow logical order") ||
        !require(first_before.height > 0.0F && first_before.y < footer_before.y,
                 "the first file is reachable from the initial viewport"))
      return 1;
    const auto scroll = [&](float delta) {
      return plainroot_ui_context_handle_scroll_v1(
                 context.get(), viewport.width / 2.0F, first_before.y + 2.0F,
                 0.0F, delta) == PLAINROOT_UI_RESULT_OK &&
             layout_at(viewport.width, viewport.height);
    };
    const bool scrolled = scroll(4096.0F);
    if (!require(scrolled && widget_bounds(first).y < first_before.y &&
                     fits_viewport(last, viewport.width, viewport.height) &&
                     widget_bounds(last).y + widget_bounds(last).height <=
                         filename_before.y &&
                     std::abs(widget_bounds(filename).y - filename_before.y) <=
                         1.0F &&
                     std::abs(widget_bounds(accept).y - footer_before.y) <= 1.0F,
                 "one scroll reaches the last file while actions stay pinned") ||
        !require(scroll(-4096.0F) &&
                     std::abs(widget_bounds(first).y - first_before.y) <= 1.0F,
                 "returning to the top restores the first file")) {
      std::cerr << viewport.name << ": first " << first_before.y << " -> "
                << widget_bounds(first).y << ", last " << widget_bounds(last).y
                << ", footer " << footer_before.y << " -> "
                << widget_bounds(accept).y << '\n';
      return 1;
    }
  }

  if (!require(layout_at(390.0F, 844.0F), "RTL phone hidden-file layout"))
    return 1;
  const auto *phone_options =
      find_widget(root, localized("File options"), PLAINROOT_UI_WIDGET_BUTTON);
  const auto toggle_phone_options = [&] {
    return phone_options != nullptr &&
        plainroot_ui_widget_accessibility_perform_action_v1(
            const_cast<plainroot_ui_widget *>(phone_options),
            PLAINROOT_UI_ACCESSIBILITY_ACTION_DEFAULT) == PLAINROOT_UI_RESULT_OK &&
        layout_at(390.0F, 844.0F);
  };
  if (!require(toggle_phone_options(),
               "RTL phone opens the file options controls"))
    return 1;
  const auto *phone_hidden_files =
      find_widget(root, hidden_files_label, PLAINROOT_UI_WIDGET_SWITCH);
  uint32_t hidden_files_initial = 1U;
  const bool hidden_files_start_disabled =
      phone_hidden_files != nullptr &&
      plainroot_ui_switch_get_checked_v1(phone_hidden_files,
                                          &hidden_files_initial) ==
          PLAINROOT_UI_RESULT_OK &&
      hidden_files_initial == 0U &&
      find_widget(root, ".draft.txt", PLAINROOT_UI_WIDGET_BUTTON) == nullptr;
  const bool hidden_files_enabled =
      hidden_files_start_disabled &&
      plainroot_ui_switch_set_checked_v1(
          const_cast<plainroot_ui_widget *>(phone_hidden_files), 1U) ==
          PLAINROOT_UI_RESULT_OK;
  const bool hidden_file_revealed =
      hidden_files_enabled && pump_until([&] {
        return find_widget(root, ".draft.txt", PLAINROOT_UI_WIDGET_BUTTON) !=
               nullptr;
      });
  const bool hidden_files_disabled =
      hidden_file_revealed &&
      plainroot_ui_switch_set_checked_v1(
          const_cast<plainroot_ui_widget *>(phone_hidden_files), 0U) ==
          PLAINROOT_UI_RESULT_OK;
  const bool hidden_file_hidden_again =
      hidden_files_disabled && pump_until([&] {
        return find_widget(root, ".draft.txt", PLAINROOT_UI_WIDGET_BUTTON) ==
               nullptr;
      });
  if (!require(hidden_files_start_disabled,
               "RTL phone hides dotfiles when Show hidden files is off") ||
      !require(hidden_file_revealed,
               "RTL phone switch reveals a matching hidden file") ||
      !require(hidden_file_hidden_again,
               "RTL phone switch hides the matching dotfile again"))
    return 1;

  if (!require(toggle_phone_options(),
               "RTL phone collapses the file options before returning to the list"))
    return 1;
  const auto *phone_filter =
      find_widget(root, filter_hint, PLAINROOT_UI_WIDGET_DROPDOWN);
  int32_t initial_filter = -1;
  uint32_t has_initial_filter = 0;
  const bool filter_ready_on_phone =
      phone_filter != nullptr && fits_width(phone_filter, 390.0F) &&
      plainroot_ui_dropdown_get_value_v1(phone_filter, &initial_filter,
                                         &has_initial_filter) ==
          PLAINROOT_UI_RESULT_OK &&
      has_initial_filter != 0U && initial_filter == 0;
  const bool filter_menu_opened =
      filter_ready_on_phone &&
      dispatch_pointer_click(context.get(), phone_filter) &&
      plainroot_ui_context_layout_v1(context.get(), &bounds) ==
          PLAINROOT_UI_RESULT_OK &&
      is_expanded(phone_filter);
  const bool second_filter_selected =
      filter_menu_opened && dispatch_key(context.get(), PLAINROOT_UI_KEY_DOWN) &&
      dispatch_key(context.get(), PLAINROOT_UI_KEY_DOWN) &&
      dispatch_key(context.get(), PLAINROOT_UI_KEY_ENTER);
  int32_t selected_filter = -1;
  uint32_t has_selected_filter = 0;
  const auto *filter_after_selection =
      find_widget(root, filter_hint, PLAINROOT_UI_WIDGET_DROPDOWN);
  const bool filter_selection_changed =
      second_filter_selected &&
      filter_after_selection == phone_filter &&
      plainroot_ui_dropdown_get_value_v1(phone_filter, &selected_filter,
                                         &has_selected_filter) ==
          PLAINROOT_UI_RESULT_OK &&
      has_selected_filter != 0U && selected_filter == 1;
  if (!require(filter_ready_on_phone,
               "RTL phone filter control fits and exposes its initial value") ||
      !require(filter_selection_changed,
               "RTL phone filter menu selects its next option by keyboard"))
    return 1;
  task_queue.dispatch_ready();
  const bool image_filter_results =
      layout_at(390.0F, 844.0F) &&
      find_widget(root, "picture.png", PLAINROOT_UI_WIDGET_BUTTON) != nullptr &&
      find_widget(root, "notes.txt", PLAINROOT_UI_WIDGET_BUTTON) == nullptr;
  if (!require(image_filter_results,
               "RTL image filter rerenders matching file rows"))
    return 1;

  const auto *grid_switch = find_widget(root, localized("Grid"),
                                        PLAINROOT_UI_WIDGET_BUTTON);
  if (!require(grid_switch != nullptr, "RTL grid control is accessible")) return 1;
  if (!require(plainroot_ui_widget_accessibility_perform_action_v1(
                   const_cast<plainroot_ui_widget *>(grid_switch),
                   PLAINROOT_UI_ACCESSIBILITY_ACTION_DEFAULT) == PLAINROOT_UI_RESULT_OK,
               "RTL grid control activates")) return 1;
  if (!require(layout_at(390.0F, 844.0F), "RTL grid layout")) return 1;
  if (!require(find_widget(root, "picture.png", PLAINROOT_UI_WIDGET_BUTTON) != nullptr &&
                   find_widget(root, "notes.txt", PLAINROOT_UI_WIDGET_BUTTON) == nullptr,
               "RTL grid keeps the active filter and accessible file controls")) return 1;

  const auto *image_row =
      find_widget(root, "picture.png", PLAINROOT_UI_WIDGET_BUTTON);
  const bool image_selected =
      image_row != nullptr &&
      plainroot_ui_widget_accessibility_perform_action_v1(
          const_cast<plainroot_ui_widget *>(image_row),
          PLAINROOT_UI_ACCESSIBILITY_ACTION_DEFAULT) == PLAINROOT_UI_RESULT_OK;
  const auto *preview = find_widget(root, localized("Preview selected file"),
                                    PLAINROOT_UI_WIDGET_BUTTON);
  if (!require(image_selected && preview != nullptr,
               "selection makes the preview action available")) return 1;
  for (const Viewport &viewport : viewports) {
    const bool expanded = viewport.width >= 1024.0F;
    const plainroot_ui_widget *surface = root;
    if (!layout_at(viewport.width, viewport.height)) return 1;
    if (!expanded) {
      if (!require(find_widget(root, preview_heading, PLAINROOT_UI_WIDGET_LABEL) == nullptr,
                   "compact preview stays hidden before activation") ||
          !require(plainroot_ui_widget_accessibility_perform_action_v1(
                       const_cast<plainroot_ui_widget *>(preview),
                       PLAINROOT_UI_ACCESSIBILITY_ACTION_DEFAULT) == PLAINROOT_UI_RESULT_OK,
                   "compact preview action activates") ||
          !require(layout_at(viewport.width, viewport.height),
                   "compact preview sheet fits") ||
          !require(plainroot_ui_context_accessible_surface_v1(context.get(), 0, &surface) ==
                       PLAINROOT_UI_RESULT_OK && surface != root,
                   "compact preview opens in its own accessible sheet")) return 1;
    }
    std::uint32_t redraw = 0;
    std::uint32_t animations = 0;
    if (!expanded &&
        (!require(plainroot_ui_context_advance_animations_v1(
                       context.get(), 0.45F, &redraw, &animations) == PLAINROOT_UI_RESULT_OK &&
                       layout_at(viewport.width, viewport.height),
                   "compact preview entry motion completes"))) return 1;
    const auto status_shown = [&] {
      return find_widget(surface, unavailable_preview, PLAINROOT_UI_WIDGET_LABEL) != nullptr;
    };
    if (!require(pump_until(status_shown, viewport.width, viewport.height),
                 "selection reaches preview status at each reference size") ||
        !require(fits_viewport(find_widget(surface, preview_heading, PLAINROOT_UI_WIDGET_LABEL),
                              viewport.width, viewport.height),
                 "preview heading stays in the window")) return 1;
    const auto *close_preview =
        find_widget(surface, localized("Close preview"), PLAINROOT_UI_WIDGET_BUTTON);
    const auto close_bounds = widget_bounds(close_preview);
    if (!require(expanded ? close_preview == nullptr
                         : fits_viewport(close_preview, viewport.width, viewport.height) &&
                               close_bounds.width <= close_bounds.height + 0.5F,
                 "the compact close action keeps its localized name and leaves room for the heading"))
      return 1;
    if (!expanded &&
        (!require(dispatch_key(context.get(), PLAINROOT_UI_KEY_ESCAPE) &&
              plainroot_ui_context_advance_animations_v1(
                  context.get(), 0.45F, &redraw, &animations) == PLAINROOT_UI_RESULT_OK &&
              layout_at(viewport.width, viewport.height) &&
              plainroot_ui_context_accessible_surface_v1(context.get(), 0, &surface) ==
                  PLAINROOT_UI_RESULT_OK && surface == root,
              "Escape closes preview independently of the chooser"))) return 1;
  }
  if (!require(layout_at(390.0F, 844.0F),
               "RTL phone layout after preview viewport checks"))
    return 1;

  const auto *list_control = find_widget(root, localized("List"), PLAINROOT_UI_WIDGET_BUTTON);
  if (!require(list_control != nullptr &&
                   plainroot_ui_widget_accessibility_perform_action_v1(
                       const_cast<plainroot_ui_widget *>(list_control),
                       PLAINROOT_UI_ACCESSIBILITY_ACTION_DEFAULT) == PLAINROOT_UI_RESULT_OK &&
                   layout_at(390.0F, 844.0F),
               "RTL list view restores after grid")) return 1;
  const auto *selected_file = find_widget(root, "picture.png", PLAINROOT_UI_WIDGET_BUTTON);
  plainroot_ui_accessibility_info_v1 selected_info{};
  selected_info.struct_size = sizeof(selected_info);
  if (!require(selected_file != nullptr &&
                   plainroot_ui_widget_accessibility_v1(selected_file, &selected_info) == PLAINROOT_UI_RESULT_OK &&
                   (selected_info.state & PLAINROOT_UI_WIDGET_STATE_SELECTED) != 0U,
               "switching to list preserves the selected file")) return 1;

  const auto *phone_places =
      find_widget(root, places_label, PLAINROOT_UI_WIDGET_DROPDOWN);
  const auto *phone_more_actions =
      find_widget(root, more_actions_label, PLAINROOT_UI_WIDGET_BUTTON);
  uint8_t phone_more_visible = 0;
  const auto phone_places_bounds = widget_bounds(phone_places);
  const auto phone_more_bounds = widget_bounds(phone_more_actions);
  const bool phone_menu_in_rtl_order =
      phone_places != nullptr && phone_more_actions != nullptr &&
      plainroot_ui_widget_get_visible_v1(phone_more_actions,
                                         &phone_more_visible) ==
          PLAINROOT_UI_RESULT_OK &&
      phone_more_visible != 0 &&
      centers_share_row(phone_places, phone_more_actions) &&
      phone_more_bounds.x + phone_more_bounds.width < phone_places_bounds.x;
  if (!require(phone_menu_in_rtl_order,
               "RTL phone keeps More beside Places in RTL order") ||
      !require(dispatch_pointer_click(context.get(), phone_more_actions) &&
                   plainroot_ui_context_layout_v1(context.get(), &bounds) ==
                       PLAINROOT_UI_RESULT_OK &&
                   is_expanded(phone_more_actions),
               "RTL phone More menu opens by pointer"))
    return 1;

  const auto ensure_phone_menu_open = [&] {
    if (!is_expanded(phone_more_actions) &&
        (!dispatch_pointer_click(context.get(), phone_more_actions) ||
         plainroot_ui_context_layout_v1(context.get(), &bounds) !=
             PLAINROOT_UI_RESULT_OK))
      return false;
    return is_expanded(phone_more_actions);
  };
  const auto ensure_phone_menu_closed = [&] {
    if (is_expanded(phone_more_actions) &&
        (!dispatch_pointer_click(context.get(), phone_more_actions) ||
         plainroot_ui_context_layout_v1(context.get(), &bounds) !=
             PLAINROOT_UI_RESULT_OK))
      return false;
    return !is_expanded(phone_more_actions);
  };
  const bool phone_bookmark_saved =
      ensure_phone_menu_open() &&
      dispatch_key(context.get(), PLAINROOT_UI_KEY_ENTER) &&
      bookmark_is_present();
  if (!require(phone_bookmark_saved,
               "RTL phone menu adds the current folder bookmark"))
    return 1;

  const bool phone_bookmark_removed =
      ensure_phone_menu_closed() && ensure_phone_menu_open() &&
      dispatch_key(context.get(), PLAINROOT_UI_KEY_ENTER) &&
      !bookmark_is_present();
  if (!require(phone_bookmark_removed,
               "RTL phone menu removes the current folder bookmark"))
    return 1;

  const bool phone_new_folder_opened =
      ensure_phone_menu_closed() && ensure_phone_menu_open() &&
      dispatch_key(context.get(), PLAINROOT_UI_KEY_DOWN) &&
      dispatch_key(context.get(), PLAINROOT_UI_KEY_ENTER) &&
      plainroot_ui_context_layout_v1(context.get(), &bounds) ==
          PLAINROOT_UI_RESULT_OK &&
      find_widget(root, folder_name_label,
                  PLAINROOT_UI_WIDGET_TEXT_FIELD) != nullptr;
  if (!require(phone_new_folder_opened,
               "RTL phone menu opens the New folder form") ||
      !require(cancel_folder_form(),
               "RTL phone cancels the New folder form by pointer"))
    return 1;

  if (!require(layout_at(900.0F, 768.0F) &&
                   find_widget(root, places_label, PLAINROOT_UI_WIDGET_LIST_BOX) != nullptr &&
                   find_widget(root, places_label, PLAINROOT_UI_WIDGET_DROPDOWN) == nullptr &&
                   layout_at(844.0F, 390.0F),
               "RTL medium rail and short landscape Places layouts"))
    return 1;
  const auto *places =
      find_widget(root, places_label, PLAINROOT_UI_WIDGET_DROPDOWN);
  const auto *more_actions =
      find_widget(root, more_actions_label, PLAINROOT_UI_WIDGET_BUTTON);
  uint8_t more_visible = 0;
  const auto places_bounds = widget_bounds(places);
  const auto more_bounds = widget_bounds(more_actions);
  const bool tablet_menu_in_rtl_order =
      places != nullptr && more_actions != nullptr &&
      plainroot_ui_widget_get_visible_v1(more_actions, &more_visible) ==
          PLAINROOT_UI_RESULT_OK &&
      more_visible != 0 && centers_share_row(places, more_actions) &&
      more_bounds.x + more_bounds.width < places_bounds.x;
  if (!tablet_menu_in_rtl_order) {
    std::cerr << "RTL tablet menu geometry: places=" << (places != nullptr)
              << " more=" << (more_actions != nullptr)
              << " visible=" << static_cast<unsigned>(more_visible)
              << " places_bounds=" << places_bounds.x << ',' << places_bounds.y
              << ' ' << places_bounds.width << 'x' << places_bounds.height
              << " more_bounds=" << more_bounds.x << ',' << more_bounds.y << ' '
              << more_bounds.width << 'x' << more_bounds.height << '\n';
  }
  if (!require(tablet_menu_in_rtl_order,
               "RTL tablet keeps More beside Places in RTL order") ||
      !require(dispatch_pointer_click(context.get(), more_actions) &&
                   plainroot_ui_context_layout_v1(context.get(), &bounds) ==
                       PLAINROOT_UI_RESULT_OK &&
                   is_expanded(more_actions),
               "RTL tablet More menu opens by pointer"))
    return 1;

  const auto ensure_menu_open = [&] {
    if (!is_expanded(more_actions) &&
        (!dispatch_pointer_click(context.get(), more_actions) ||
         plainroot_ui_context_layout_v1(context.get(), &bounds) !=
             PLAINROOT_UI_RESULT_OK))
      return false;
    return is_expanded(more_actions);
  };
  const auto ensure_menu_closed = [&] {
    if (is_expanded(more_actions) &&
        (!dispatch_pointer_click(context.get(), more_actions) ||
         plainroot_ui_context_layout_v1(context.get(), &bounds) !=
             PLAINROOT_UI_RESULT_OK))
      return false;
    return !is_expanded(more_actions);
  };
  const bool tablet_bookmark_saved =
      ensure_menu_open() &&
      dispatch_key(context.get(), PLAINROOT_UI_KEY_ENTER) &&
      bookmark_is_present();
  if (!require(tablet_bookmark_saved,
               "RTL tablet menu adds the current folder bookmark"))
    return 1;

  const bool tablet_bookmark_removed =
      ensure_menu_closed() && ensure_menu_open() &&
      dispatch_key(context.get(), PLAINROOT_UI_KEY_ENTER) &&
      !bookmark_is_present();
  if (!require(tablet_bookmark_removed,
               "RTL tablet menu removes the current folder bookmark"))
    return 1;

  const bool tablet_new_folder_opened =
      ensure_menu_closed() && ensure_menu_open() &&
      dispatch_key(context.get(), PLAINROOT_UI_KEY_DOWN) &&
      dispatch_key(context.get(), PLAINROOT_UI_KEY_ENTER) &&
      plainroot_ui_context_layout_v1(context.get(), &bounds) ==
          PLAINROOT_UI_RESULT_OK &&
      find_widget(root, folder_name_label, PLAINROOT_UI_WIDGET_TEXT_FIELD) !=
          nullptr;
  if (!require(tablet_new_folder_opened,
               "RTL tablet menu opens the New folder form") ||
      !require(cancel_folder_form(),
               "RTL tablet cancels the New folder form by pointer"))
    return 1;

  if (!require(layout_at(1366.0F, 768.0F), "RTL laptop interaction layout"))
    return 1;
  const auto *wide_filter =
      find_widget(root, filter_hint, PLAINROOT_UI_WIDGET_DROPDOWN);
  const auto *wide_hidden = find_widget(
      root, hidden_files_label, PLAINROOT_UI_WIDGET_SWITCH);
  const auto wide_filter_bounds = widget_bounds(wide_filter);
  const auto wide_hidden_bounds = widget_bounds(wide_hidden);
  if (!require(wide_filter != nullptr && wide_hidden != nullptr &&
                   fits_viewport(wide_filter, 1366.0F, 768.0F) &&
                   wide_filter_bounds.y > wide_hidden_bounds.y,
               "RTL laptop keeps the filter in the confirmation footer"))
    return 1;

  const auto *wide_bookmark =
      find_widget(root, bookmark_label, PLAINROOT_UI_WIDGET_BUTTON);
  if (!require(wide_bookmark != nullptr &&
                   dispatch_pointer_click(context.get(), wide_bookmark) &&
                   bookmark_is_present(),
               "RTL laptop inline action adds the current folder bookmark"))
    return 1;
  if (!require(layout_at(1366.0F, 768.0F),
               "RTL laptop layout after adding bookmark"))
    return 1;
  const auto *drawer = find_widget(root, places_label, PLAINROOT_UI_WIDGET_LIST_BOX);
  const auto bookmark_name = temporary_config.browse_directory().filename().string();
  const auto *pinned = find_widget(drawer, bookmark_name, PLAINROOT_UI_WIDGET_NAVIGATION_DRAWER_ITEM);
  if (!require(fits_viewport(pinned, 1366.0F, 768.0F) &&
                   widget_bounds(pinned).x > widget_bounds(wide_filter).x &&
                   find_widget(root, places_label, PLAINROOT_UI_WIDGET_DROPDOWN) == nullptr,
               "RTL sidebar shows the new bookmark at the leading edge"))
    return 1;
  const auto *filesystem = find_widget(drawer, localized("File system"),
                                       PLAINROOT_UI_WIDGET_NAVIGATION_DRAWER_ITEM);
  if (!require(dispatch_pointer_click(context.get(), filesystem) &&
                   pump_until([&] {
                     return find_widget(root, "etc/", PLAINROOT_UI_WIDGET_BUTTON) != nullptr;
                   }, 1366.0F, 768.0F) &&
                   dispatch_pointer_click(context.get(), pinned) &&
                   pump_until([&] {
                     return find_widget(root, "picture.png", PLAINROOT_UI_WIDGET_BUTTON) != nullptr;
                   }, 1366.0F, 768.0F),
               "sidebar destinations navigate to the filesystem and back to the bookmark"))
    return 1;
  const auto *wide_remove_bookmark =
      find_widget(root, remove_bookmark_label, PLAINROOT_UI_WIDGET_BUTTON);
  if (!require(
          wide_remove_bookmark != nullptr &&
              dispatch_pointer_click(context.get(), wide_remove_bookmark) &&
              !bookmark_is_present(),
          "RTL laptop inline action removes the current bookmark"))
    return 1;
  if (!require(layout_at(1366.0F, 768.0F),
               "RTL laptop layout before New folder"))
    return 1;
  const auto *wide_new_folder =
      find_widget(root, new_folder_label, PLAINROOT_UI_WIDGET_BUTTON);
  if (!require(open_folder_form(wide_new_folder),
               "RTL laptop inline action opens the New folder form") ||
      !require(cancel_folder_form(),
               "RTL laptop cancels the New folder form by pointer"))
    return 1;

  const bool text_filter_restored =
      layout_at(390.0F, 844.0F) &&
      plainroot_ui_dropdown_set_value_v1(
          const_cast<plainroot_ui_widget *>(phone_filter), 0) ==
          PLAINROOT_UI_RESULT_OK;
  task_queue.dispatch_ready();
  const bool can_select_filtered_file =
      text_filter_restored && layout_at(390.0F, 844.0F) &&
      find_widget(root, "notes.txt", PLAINROOT_UI_WIDGET_BUTTON) != nullptr &&
      find_widget(root, "picture.png", PLAINROOT_UI_WIDGET_BUTTON) == nullptr;
  const auto *text_row =
      find_widget(root, "notes.txt", PLAINROOT_UI_WIDGET_BUTTON);
  const bool file_selected = can_select_filtered_file &&
                             text_row != nullptr &&
                             plainroot_ui_widget_accessibility_perform_action_v1(
                                 const_cast<plainroot_ui_widget *>(text_row),
                                 PLAINROOT_UI_ACCESSIBILITY_ACTION_DEFAULT) ==
                                 PLAINROOT_UI_RESULT_OK;
  const auto *open_button =
      find_widget(root, accept_label, PLAINROOT_UI_WIDGET_BUTTON);
  const bool file_returned =
      file_selected && open_button != nullptr &&
      plainroot_ui_widget_accessibility_perform_action_v1(
          const_cast<plainroot_ui_widget *>(open_button),
          PLAINROOT_UI_ACCESSIBILITY_ACTION_DEFAULT) == PLAINROOT_UI_RESULT_OK &&
      selection.called &&
      selection.accepted && selection.paths.size() == 1U &&
      selection.paths.front() == text_file.string();
  if (!file_returned) {
    std::cerr << "RTL selection diagnostic: restored=" << text_filter_restored
              << " rows=" << can_select_filtered_file
              << " row=" << (text_row != nullptr)
              << " selected=" << file_selected << " accept-label=["
              << accept_label << "] button=" << (open_button != nullptr);
    if (open_button != nullptr) {
      const auto b = widget_bounds(open_button);
      uint8_t visible = 0;
      (void)plainroot_ui_widget_get_visible_v1(open_button, &visible);
      std::cerr << " visible=" << static_cast<unsigned>(visible)
                << " bounds=" << b.x << ',' << b.y << ' ' << b.width << 'x'
                << b.height;
    }
    std::cerr << " callback=" << selection.called
              << " accepted=" << selection.accepted
              << " paths=" << selection.paths.size() << '\n';
  }
  if (!require(file_returned,
               "RTL selection returns the selected filtered file path"))
    return 1;

  controller.shutdown();
  task_queue.dispatch_ready();
  return 0;
}

int run_pointer_activation_test(bool multiple) {
  TemporaryConfigHome temporary_config;
  if (!require(temporary_config.ready(), "activation fixture directory")) return 1;
  const auto folder = temporary_config.browse_directory() / "Folder";
  const auto file = folder / "document.txt";
  std::error_code error;
  std::filesystem::create_directory(folder, error);
  std::ofstream(file) << "Pointer activation fixture\n";
  if (!require(!error, "activation fixture creation")) return 1;
  std::unique_ptr<plainroot_ui_context, decltype(&plainroot_ui_context_destroy)>
      context(plainroot::filechooser::make_ui_context("en"), &plainroot_ui_context_destroy);
  if (!require(context != nullptr, "activation context")) return 1;
  ApplicationTaskQueue task_queue;
  SelectionResult selection;
  plainroot::filechooser::BrowserController controller(
      nullptr, context.get(), &selection_completed, &selection,
      [&task_queue](plainroot_toolkit_application_task_fn callback, void *data,
                    plainroot_toolkit_application_task_destroy_fn destroy) {
        return task_queue.post(callback, data, destroy);
      });
  controller.set_allow_multiple(multiple);
  if (!require(controller.ready() && controller.create_ui(), "activation chooser creation")) return 1;
  controller.navigate(temporary_config.browse_directory().string());
  const float width = multiple ? 1000.0F : 390.0F;
  const float height = multiple ? 720.0F : 844.0F;
  controller.update_viewport(width, height);
  plainroot_ui_rect_v1 bounds{};
  bounds.struct_size = sizeof(bounds);
  bounds.width = width;
  bounds.height = height;
  const auto layout = [&] { return plainroot_ui_context_layout_v1(context.get(), &bounds) == PLAINROOT_UI_RESULT_OK; };
  const plainroot_ui_widget *root = nullptr;
  if (!require(layout() && plainroot_ui_context_get_accessibility_root_v1(context.get(), &root) == PLAINROOT_UI_RESULT_OK,
               "activation initial layout")) return 1;
  const auto wait_for = [&](const auto &predicate) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!predicate() && std::chrono::steady_clock::now() < deadline) {
      (void)task_queue.dispatch_one(std::chrono::milliseconds(10));
      while (g_main_context_iteration(nullptr, FALSE)) {}
      if (!layout()) return false;
    }
    return predicate();
  };
  if (!require(wait_for([&] { return find_widget(root, "Folder/", PLAINROOT_UI_WIDGET_BUTTON) != nullptr; }),
               "activation folder loaded")) return 1;
  auto *folder_control = find_widget(root, "Folder/", PLAINROOT_UI_WIDGET_BUTTON);
  if (!require(dispatch_pointer_click(context.get(), folder_control), "single folder click")) return 1;
  g_usleep(450000);
  uint32_t redraw = 0, active = 0;
  const plainroot_ui_widget *menu = nullptr;
  const auto menu_open = [&] {
    return plainroot_ui_context_accessible_surface_v1(context.get(), 1, &menu) ==
               PLAINROOT_UI_RESULT_OK &&
           find_widget(menu, "Open", PLAINROOT_UI_WIDGET_MENU_ITEM) != nullptr;
  };
  const auto right_click = [&](const plainroot_ui_widget *widget) {
    const auto rect = widget_bounds(widget);
    return plainroot_ui_context_request_context_menu_v1(
        context.get(), 0, rect.x + rect.width * 0.5F, rect.y + rect.height * 0.5F) != 0;
  };
  if (!require(plainroot_ui_context_advance_animations_v1(context.get(), 0.45F, &redraw, &active) == PLAINROOT_UI_RESULT_OK &&
                   layout() && !selection.called && !menu_open(),
               "single click selects the folder without opening actions")) return 1;
  const auto folder_preview = [&] {
    const auto *action = find_widget(root, "Preview selected file", PLAINROOT_UI_WIDGET_BUTTON);
    const plainroot_ui_widget *sheet = nullptr;
    return action != nullptr && plainroot_ui_widget_accessibility_perform_action_v1(
               const_cast<plainroot_ui_widget *>(action), PLAINROOT_UI_ACCESSIBILITY_ACTION_DEFAULT) ==
               PLAINROOT_UI_RESULT_OK && layout() &&
        plainroot_ui_context_accessible_surface_v1(context.get(), 0, &sheet) ==
               PLAINROOT_UI_RESULT_OK &&
        wait_for([&] { return find_widget(sheet, "Type: Folder", PLAINROOT_UI_WIDGET_LABEL) != nullptr; }) &&
        plainroot_ui_context_dismiss_modal_immediately_v1(context.get()) == PLAINROOT_UI_RESULT_OK &&
        layout() && !selection.called;
  };
  if (!require(folder_preview(), "selection loads folder metadata")) return 1;
  if (!require(right_click(folder_control) && layout() && menu_open(),
               "right click opens folder actions")) return 1;
  if (!require(dispatch_key(context.get(), PLAINROOT_UI_KEY_ESCAPE) && layout(), "dismiss folder actions")) return 1;
  const auto incoming = temporary_config.browse_directory() / "download.part";
  const auto renamed = temporary_config.browse_directory() / "download.txt";
  const auto file_role = multiple ? PLAINROOT_UI_WIDGET_CHECKBOX : PLAINROOT_UI_WIDGET_BUTTON;
  std::ofstream(incoming) << "download";
  if (!require(wait_for([&] { return find_widget(root, "download.part", file_role) != nullptr; }),
               "external creation appears without Refresh")) return 1;
  if (!require(folder_preview(), "external creation preserves folder selection and preview")) return 1;
  std::filesystem::rename(incoming, renamed);
  if (!require(wait_for([&] { return find_widget(root, "download.txt", file_role) &&
      !find_widget(root, "download.part", file_role); }), "external rename updates the listing")) return 1;
  std::filesystem::remove(renamed);
  if (!require(wait_for([&] { return !find_widget(root, "download.txt", file_role); }),
               "external deletion removes the row")) return 1;
  folder_control = find_widget(root, "Folder/", PLAINROOT_UI_WIDGET_BUTTON);
  if (!require(dispatch_pointer_click(context.get(), folder_control) &&
                   dispatch_pointer_click(context.get(), folder_control) &&
                   wait_for([&] { return find_widget(root, "document.txt", multiple ? PLAINROOT_UI_WIDGET_CHECKBOX : PLAINROOT_UI_WIDGET_BUTTON) != nullptr; }) &&
                   !selection.called,
               "double click enters folder without completing request")) return 1;
  if (!require(dispatch_key(context.get(), PLAINROOT_UI_KEY_BACKSPACE) &&
                   wait_for([&] { return find_widget(root, "Folder/", PLAINROOT_UI_WIDGET_BUTTON) != nullptr; }),
               "Backspace returns to the previous folder")) return 1;
  folder_control = find_widget(root, "Folder/", PLAINROOT_UI_WIDGET_BUTTON);
  if (!require(plainroot_ui_widget_accessibility_perform_action_v1(
                   const_cast<plainroot_ui_widget *>(folder_control), PLAINROOT_UI_ACCESSIBILITY_ACTION_FOCUS) ==
                   PLAINROOT_UI_RESULT_OK &&
                   dispatch_key(context.get(), PLAINROOT_UI_KEY_ENTER) &&
                   wait_for([&] { return find_widget(root, "document.txt", file_role) != nullptr; }),
               "Enter opens the focused folder")) return 1;
  const auto checked = [&](const char *filename) {
    plainroot_ui_accessibility_info_v1 info{};
    info.struct_size = sizeof(info);
    return plainroot_ui_widget_accessibility_v1(find_widget(root, filename, file_role), &info) ==
        PLAINROOT_UI_RESULT_OK && (info.state & PLAINROOT_UI_WIDGET_STATE_CHECKED) != 0;
  };
  if (multiple) {
    std::ofstream(folder / "example.txt") << "Second fixture";
    std::ofstream(folder / "final.txt") << "Third fixture";
    if (!require(wait_for([&] { return find_widget(root, "final.txt", file_role) != nullptr; }) &&
                    dispatch_pointer_click(context.get(), find_widget(root, "document.txt", file_role)) &&
                    layout() &&
                    dispatch_pointer_click(context.get(), find_widget(root, "final.txt", file_role),
                                           PLAINROOT_UI_MODIFIER_SHIFT) &&
                    checked("document.txt") && checked("example.txt") && checked("final.txt") &&
                    layout() &&
                    dispatch_pointer_click(context.get(), find_widget(root, "example.txt", file_role),
                                           PLAINROOT_UI_MODIFIER_CONTROL | PLAINROOT_UI_MODIFIER_SHIFT) &&
                    checked("document.txt") && !checked("example.txt") && checked("final.txt"),
                 "pointer selects a range and can toggle an individual checkbox")) return 1;
    if (!require(layout() && dispatch_key(context.get(), PLAINROOT_UI_KEY_SPACE) && checked("example.txt"),
                 "Space toggles the focused file")) return 1;
    const auto drag = [&](const char *from, const char *to, uint32_t modifiers) {
      if (!layout()) return false;
      const auto send = [&](const char *name, uint32_t type) {
        const auto *widget = find_widget(root, name, file_role);
        if (!widget) return false;
        plainroot_ui_rect_v1 rect{sizeof(rect), 0, 0, 0, 0};
        if (plainroot_ui_widget_visual_bounds_v1(widget, &rect) != PLAINROOT_UI_RESULT_OK) return false;
        plainroot_ui_event_v1 event{};
        event.struct_size = sizeof(event);
        event.type = type;
        event.modifiers = modifiers;
        event.x = rect.x + rect.width / 2;
        event.y = rect.y + rect.height / 2;
        return plainroot_ui_context_handle_event_v1(context.get(), &event) == PLAINROOT_UI_RESULT_OK;
      };
      return send(from, PLAINROOT_UI_EVENT_POINTER_DOWN) &&
          send(to, PLAINROOT_UI_EVENT_POINTER_MOVE) && checked(from) && checked(to) &&
          !selection.called && send(to, PLAINROOT_UI_EVENT_POINTER_UP);
    };
    for (const char *view : {"List", "Grid"}) {
      const auto *mode = find_widget(root, view, PLAINROOT_UI_WIDGET_BUTTON);
      if (!require(dispatch_pointer_click(context.get(), mode) &&
                   drag("final.txt", "example.txt", 0) &&
                   !checked("document.txt") && checked("example.txt") && checked("final.txt") &&
                   drag("document.txt", "example.txt", PLAINROOT_UI_MODIFIER_CONTROL) &&
                   checked("document.txt") && checked("example.txt") && checked("final.txt") &&
                   !selection.called,
                   "rubber band selects rows and Ctrl-drag extends the selection")) return 1;
    }
    const auto *list = find_widget(root, "List", PLAINROOT_UI_WIDGET_BUTTON);
    if (!require(layout() && dispatch_pointer_click(context.get(), list), "return to list"))
      return 1;
    std::filesystem::remove(folder / "example.txt");
    std::filesystem::remove(folder / "final.txt");
    if (!require(wait_for([&] { return !find_widget(root, "final.txt", file_role); }), "remove range fixtures"))
      return 1;
    const auto *grid = find_widget(root, "Grid", PLAINROOT_UI_WIDGET_BUTTON);
    uint32_t grid_checked = 0, list_checked = 1;
    if (!require(dispatch_pointer_click(context.get(), grid) && layout() &&
                     plainroot_ui_icon_button_get_checked_v1(grid, &grid_checked) == PLAINROOT_UI_RESULT_OK &&
                     plainroot_ui_icon_button_get_checked_v1(list, &list_checked) == PLAINROOT_UI_RESULT_OK &&
                     grid_checked && !list_checked,
                 "grid and list expose mutually exclusive checked states"))
      return 1;
  }
  const auto *file_control = find_widget(root, "document.txt", file_role);
  if (!require(file_control && right_click(file_control) && layout() && menu_open() &&
                   !selection.called,
               "right click opens actions on a previously unselected file")) return 1;
  plainroot_ui_accessibility_info_v1 selected{};
  selected.struct_size = sizeof(selected);
  if (!require(plainroot_ui_widget_accessibility_v1(file_control, &selected) == PLAINROOT_UI_RESULT_OK &&
                   (selected.state & PLAINROOT_UI_WIDGET_STATE_CHECKED) != 0,
               "right click selects the file")) return 1;
  if (!require(dispatch_key(context.get(), PLAINROOT_UI_KEY_ESCAPE) && layout(), "dismiss file actions")) return 1;
  const bool opened = multiple
      ? dispatch_pointer_click(context.get(), file_control) && dispatch_pointer_click(context.get(), file_control)
      : plainroot_ui_widget_accessibility_perform_action_v1(
            const_cast<plainroot_ui_widget *>(file_control), PLAINROOT_UI_ACCESSIBILITY_ACTION_FOCUS) ==
            PLAINROOT_UI_RESULT_OK && dispatch_key(context.get(), PLAINROOT_UI_KEY_ENTER);
  if (!require(opened && selection.called && selection.accepted && selection.paths.size() == 1U &&
                   selection.paths.front() == file.string(),
               "double click returns the file")) return 1;
  controller.shutdown();
  task_queue.dispatch_ready();
  return 0;
}

int run_read_only_selection_test() {
  TemporaryConfigHome temporary_config;
  if (!require(temporary_config.ready(),
               "isolated config home for read-only selection"))
    return 1;
  const auto text_file = temporary_config.browse_directory() / "notes.txt";
  {
    std::ofstream output(text_file);
    if (!require(output.good(), "read-only selection fixture creation"))
      return 1;
    output << "Read-only portal selection fixture\n";
  }

  std::unique_ptr<plainroot_ui_context, decltype(&plainroot_ui_context_destroy)>
      context(plainroot::filechooser::make_ui_context("en"),
              &plainroot_ui_context_destroy);
  if (!require(context != nullptr, "read-only selection UI context"))
    return 1;

  ApplicationTaskQueue task_queue;
  SelectionResult selection;
  plainroot::filechooser::BrowserController controller(
      nullptr, context.get(), &selection_completed, &selection,
      [&task_queue](plainroot_toolkit_application_task_fn callback,
                    void *user_data,
                    plainroot_toolkit_application_task_destroy_fn destroy) {
        return task_queue.post(callback, user_data, destroy);
      });
  controller.set_allow_read_only(true);
  if (!require(controller.ready(), "read-only directory worker startup") ||
      !require(controller.create_ui(), "read-only chooser UI creation"))
    return 1;
  controller.navigate(temporary_config.browse_directory().string());
  controller.update_viewport(1000.0F, 720.0F);

  plainroot_ui_rect_v1 bounds{};
  bounds.struct_size = sizeof(bounds);
  bounds.width = 1000.0F;
  bounds.height = 720.0F;
  const auto layout = [&] {
    return plainroot_ui_context_layout_v1(context.get(), &bounds) ==
           PLAINROOT_UI_RESULT_OK;
  };
  const auto pump_until = [&](const auto &predicate) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::seconds(5);
    while (!predicate()) {
      const auto now = std::chrono::steady_clock::now();
      if (now >= deadline) return false;
      const auto remaining = std::chrono::duration_cast<
          std::chrono::milliseconds>(deadline - now);
      (void)task_queue.dispatch_one(remaining);
      if (!layout()) return false;
    }
    return true;
  };
  const plainroot_ui_widget *root = nullptr;
  if (!require(layout(), "read-only chooser initial layout") ||
      !require(plainroot_ui_context_get_accessibility_root_v1(
                   context.get(), &root) == PLAINROOT_UI_RESULT_OK,
               "read-only chooser accessibility root"))
    return 1;
  if (!require(pump_until([&] {
                 return find_widget(root, "notes.txt",
                                    PLAINROOT_UI_WIDGET_BUTTON) != nullptr;
               }),
               "read-only chooser loads its file"))
    return 1;
  auto *read_only = const_cast<plainroot_ui_widget *>(find_widget(
      root, "Open files read-only", PLAINROOT_UI_WIDGET_CHECKBOX));
  auto *text_row = const_cast<plainroot_ui_widget *>(find_widget(
      root, "notes.txt", PLAINROOT_UI_WIDGET_BUTTON));
  uint32_t initially_checked = 1U;
  const bool default_is_writable =
      read_only != nullptr &&
      plainroot_ui_checkbox_get_checked_v1(read_only, &initially_checked) ==
          PLAINROOT_UI_RESULT_OK &&
      initially_checked == 0U;
  const bool read_only_selected =
      default_is_writable && dispatch_pointer_click(context.get(), read_only);
  uint32_t selected_checked = 0U;
  const bool checkbox_updated =
      read_only_selected &&
      plainroot_ui_checkbox_get_checked_v1(read_only, &selected_checked) ==
          PLAINROOT_UI_RESULT_OK &&
      selected_checked == 1U;

  const char *accept_translation =
      plainroot_i18n_gettext_v1("plainroot-filechooser", "Select");
  const std::string accept_label = accept_translation == nullptr
                                       ? "Select"
                                       : accept_translation;
  auto *accept = const_cast<plainroot_ui_widget *>(find_widget(
      root, accept_label, PLAINROOT_UI_WIDGET_BUTTON));
  const bool file_returned =
      checkbox_updated && text_row != nullptr && accept != nullptr &&
      plainroot_ui_widget_accessibility_perform_action_v1(
          text_row, PLAINROOT_UI_ACCESSIBILITY_ACTION_DEFAULT) ==
          PLAINROOT_UI_RESULT_OK &&
      plainroot_ui_widget_accessibility_perform_action_v1(
          accept, PLAINROOT_UI_ACCESSIBILITY_ACTION_DEFAULT) ==
          PLAINROOT_UI_RESULT_OK &&
      selection.called && selection.accepted && !selection.writable &&
      selection.paths.size() == 1U &&
      selection.paths.front() == text_file.string();
  controller.shutdown();
  task_queue.dispatch_ready();
  return require(default_is_writable,
                 "OpenFile read-only option defaults to writable") &&
                 require(checkbox_updated,
                         "read-only checkbox changes state from a pointer event") &&
                 require(file_returned,
                         "read-only selection returns writable=false with the file URI")
             ? 0
             : 1;
}

} // namespace

int main(int argc, char **argv) {
  if (argc == 2 && std::strcmp(argv[1], "--russian-portal-layout") == 0)
    return run_russian_portal_layout_test();
  if (argc == 2 && std::strcmp(argv[1], "--rtl-responsive") == 0)
    return run_rtl_responsive_layout_test("ar");
  if (argc == 2 && std::strcmp(argv[1], "--rtl-responsive-he") == 0)
    return run_rtl_responsive_layout_test("he");
  if (argc == 2 && std::strcmp(argv[1], "--pointer-activation") == 0)
    return run_pointer_activation_test(false);
  if (argc == 2 && std::strcmp(argv[1], "--pointer-multiple") == 0)
    return run_pointer_activation_test(true);
  if (argc == 2 && std::strcmp(argv[1], "--read-only-selection") == 0)
    return run_read_only_selection_test();

  TemporaryConfigHome temporary_config;
  if (!require(temporary_config.ready(),
               "isolated config home for bookmark actions"))
    return 1;

  std::unique_ptr<plainroot_ui_context, decltype(&plainroot_ui_context_destroy)>
      context(plainroot::filechooser::make_ui_context("en"),
              &plainroot_ui_context_destroy);
  if (!require(context != nullptr, "UI context creation"))
    return 1;

  plainroot::filechooser::BrowserController controller(nullptr, context.get());
  controller.set_save_file(true);
  controller.set_initial_filename("draft.txt");
  if (!require(controller.ready(), "directory worker startup") ||
      !require(controller.create_ui(), "browser UI creation"))
    return 1;
  controller.navigate(temporary_config.browse_directory().string());

  plainroot_ui_rect_v1 bounds{};
  bounds.struct_size = sizeof(bounds);
  bounds.width = 1000.0F;
  bounds.height = 720.0F;
  if (!require(plainroot_ui_context_layout_v1(context.get(), &bounds) ==
                   PLAINROOT_UI_RESULT_OK,
               "browser accessibility layout"))
    return 1;

  const plainroot_ui_widget *root = nullptr;
  if (!require(plainroot_ui_context_get_accessibility_root_v1(
                   context.get(), &root) == PLAINROOT_UI_RESULT_OK,
               "accessibility root"))
    return 1;

  const auto *search = find_widget(root, "Search files",
                                   PLAINROOT_UI_WIDGET_TEXT_FIELD);
  const auto *filename = find_widget(root, "File name",
                                     PLAINROOT_UI_WIDGET_TEXT_FIELD);
  const auto *sort = find_widget(
      root, "Sort files", PLAINROOT_UI_WIDGET_DROPDOWN);
  const auto *hidden = find_widget(root, "Show hidden files",
                                   PLAINROOT_UI_WIDGET_SWITCH);
  const auto *details = find_widget(root, "Show file details",
                                    PLAINROOT_UI_WIDGET_SWITCH);
  plainroot_ui_accessibility_info_v1 sort_info{};
  sort_info.struct_size = sizeof(sort_info);
  const bool stable_sort_accessible_name =
      sort != nullptr &&
      plainroot_ui_dropdown_set_value_v1(
          const_cast<plainroot_ui_widget *>(sort), 1) ==
          PLAINROOT_UI_RESULT_OK &&
      plainroot_ui_widget_accessibility_v1(sort, &sort_info) ==
          PLAINROOT_UI_RESULT_OK &&
      sort_info.name_utf8 != nullptr &&
      std::string(sort_info.name_utf8, sort_info.name_length) == "Sort files";
  const bool compact_controls_found =
      search != nullptr && sort != nullptr && hidden != nullptr &&
      details != nullptr;
  struct Viewport {
    float width;
    float height;
    bool controls_horizontal;
    const char *name;
  };
  constexpr std::array<Viewport, 5> viewports{{
      {390.0F, 844.0F, false, "phone portrait"},
      {844.0F, 390.0F, true, "phone landscape"},
      {768.0F, 1024.0F, false, "tablet portrait"},
      {1024.0F, 768.0F, true, "tablet landscape"},
      {1366.0F, 768.0F, true, "laptop"},
  }};
  bool responsive_controls_passed = compact_controls_found;
  for (const Viewport &viewport : viewports) {
    controller.update_viewport(viewport.width, viewport.height);
    bounds.width = viewport.width;
    bounds.height = viewport.height;
    bool laid_out = plainroot_ui_context_layout_v1(context.get(), &bounds) ==
                    PLAINROOT_UI_RESULT_OK;
    if (viewport.width < 600.0F || viewport.height == 390.0F) {
      const auto *options =
          find_widget(root, "File options", PLAINROOT_UI_WIDGET_BUTTON);
      laid_out = laid_out &&
          find_widget(root, "Search files", PLAINROOT_UI_WIDGET_TEXT_FIELD) == nullptr &&
          fits_viewport(options, viewport.width, viewport.height) &&
          dispatch_pointer_click(context.get(), options) &&
          plainroot_ui_context_layout_v1(context.get(), &bounds) == PLAINROOT_UI_RESULT_OK;
    }
    const bool fits = fits_width(search, viewport.width) &&
                      fits_width(sort, viewport.width) &&
                      fits_width(hidden, viewport.width) &&
                      fits_width(details, viewport.width);
    const bool sort_has_room = viewport.width < 1366.0F ||
                               widget_bounds(sort).width >= 240.0F;
    const bool arrangement =
        (shares_row(search, sort) == viewport.controls_horizontal) &&
        (shares_row(hidden, details) == viewport.controls_horizontal) &&
        (viewport.controls_horizontal ||
         (is_below(sort, search) && is_below(details, hidden)));
    if (!laid_out || !fits || !arrangement || !sort_has_room) {
      std::cerr << "Responsive browser controls failed at " << viewport.name
                << " (" << viewport.width << 'x' << viewport.height << ")\n";
      responsive_controls_passed = false;
    }
    if (viewport.width < 600.0F || viewport.height == 390.0F)
      responsive_controls_passed = dispatch_pointer_click(context.get(),
          find_widget(root, "File options", PLAINROOT_UI_WIDGET_BUTTON)) &&
          responsive_controls_passed;
  }
  const auto *bookmark_button = find_widget(
      root, "Bookmark folder", PLAINROOT_UI_WIDGET_BUTTON);
  const auto *new_folder_button = find_widget(
      root, "New folder", PLAINROOT_UI_WIDGET_BUTTON);
  const bool wide_actions_present = bookmark_button != nullptr &&
                                    new_folder_button != nullptr;
  controller.update_viewport(390.0F, 844.0F);
  bounds.width = 390.0F;
  bounds.height = 844.0F;
  const bool phone_layout = wide_actions_present &&
      plainroot_ui_context_layout_v1(context.get(), &bounds) ==
          PLAINROOT_UI_RESULT_OK;
  const auto *places = find_widget(root, "Places", PLAINROOT_UI_WIDGET_DROPDOWN);
  const auto *more_actions = find_widget(
      root, "More actions", PLAINROOT_UI_WIDGET_BUTTON);
  uint8_t more_actions_visible = 0;
  const bool overflow_button_visible =
      phone_layout && more_actions != nullptr &&
      plainroot_ui_widget_get_visible_v1(more_actions,
                                         &more_actions_visible) ==
          PLAINROOT_UI_RESULT_OK &&
      more_actions_visible != 0;
  const bool overflow_beside_places =
      overflow_button_visible && places != nullptr &&
      centers_share_row(places, more_actions);
  const bool wide_actions_hidden =
      find_widget(root, "Bookmark folder", PLAINROOT_UI_WIDGET_BUTTON) ==
          nullptr &&
      find_widget(root, "New folder", PLAINROOT_UI_WIDGET_BUTTON) == nullptr;
  const bool overflow_pointer_opened =
      overflow_button_visible &&
      dispatch_pointer_click(context.get(), more_actions);
  const bool overflow_pointer_expanded =
      overflow_pointer_opened && is_expanded(more_actions);
  const bool overflow_pointer_closed =
      overflow_pointer_expanded &&
      dispatch_pointer_click(context.get(), more_actions) &&
      !is_expanded(more_actions);
  const bool overflow_opened =
      overflow_pointer_closed &&
      plainroot_ui_widget_accessibility_perform_action_v1(
          const_cast<plainroot_ui_widget *>(more_actions),
          PLAINROOT_UI_ACCESSIBILITY_ACTION_DEFAULT) == PLAINROOT_UI_RESULT_OK;
  const bool overflow_expanded =
      overflow_opened && is_expanded(more_actions);

  const bool bookmark_activated =
      overflow_expanded && dispatch_key(context.get(), PLAINROOT_UI_KEY_ENTER);
  std::ifstream bookmarks_input(temporary_config.bookmarks_file());
  const std::string bookmark_contents{
      std::istreambuf_iterator<char>(bookmarks_input),
      std::istreambuf_iterator<char>()};
  const bool bookmark_saved =
      bookmark_activated &&
      bookmark_contents.find(temporary_config.browse_directory().string()) !=
          std::string::npos;
  const bool remove_bookmark_activated =
      bookmark_activated &&
      plainroot_ui_widget_accessibility_perform_action_v1(
          const_cast<plainroot_ui_widget *>(more_actions),
          PLAINROOT_UI_ACCESSIBILITY_ACTION_DEFAULT) == PLAINROOT_UI_RESULT_OK &&
      dispatch_key(context.get(), PLAINROOT_UI_KEY_ENTER);
  std::ifstream removed_bookmarks_input(temporary_config.bookmarks_file());
  const std::string removed_bookmark_contents{
      std::istreambuf_iterator<char>(removed_bookmarks_input),
      std::istreambuf_iterator<char>()};
  const bool bookmark_removed =
      remove_bookmark_activated &&
      removed_bookmark_contents.find(
          temporary_config.browse_directory().string()) == std::string::npos;
  const bool overflow_reopened_for_folder =
      remove_bookmark_activated &&
      plainroot_ui_widget_accessibility_perform_action_v1(
          const_cast<plainroot_ui_widget *>(more_actions),
          PLAINROOT_UI_ACCESSIBILITY_ACTION_DEFAULT) == PLAINROOT_UI_RESULT_OK;
  const bool new_folder_menu_action =
      overflow_reopened_for_folder &&
      dispatch_key(context.get(), PLAINROOT_UI_KEY_DOWN) &&
      dispatch_key(context.get(), PLAINROOT_UI_KEY_ENTER);
  const auto *folder_name = new_folder_menu_action
                                ? find_widget(root, "Folder name",
                                              PLAINROOT_UI_WIDGET_TEXT_FIELD)
                                : nullptr;
  const bool passed =
      require(search != nullptr, "search field has a stable accessible name") &&
      require(filename != nullptr,
              "filename field has a stable accessible name") &&
      require(overflow_button_visible,
              "phone layout exposes the More actions button") &&
      require(overflow_beside_places,
              "More actions remains beside Places on phone") &&
      require(wide_actions_hidden,
              "phone layout moves folder actions out of the wide action row") &&
      require(overflow_pointer_expanded,
              "pointer click opens More actions on phone") &&
      require(overflow_pointer_closed,
              "pointer click closes the open More actions menu") &&
      require(overflow_expanded,
              "More actions opens from its accessibility action") &&
      require(bookmark_saved,
              "Bookmark menu action persists the current directory") &&
      require(bookmark_removed,
              "Bookmark menu action removes the current directory") &&
      require(new_folder_menu_action,
              "New folder menu action opens the folder form") &&
      require(folder_name != nullptr,
              "visible new-folder field has a stable accessible name") &&
      require(stable_sort_accessible_name,
              "sort dropdown keeps its accessible name when its value changes") &&
      require(responsive_controls_passed,
              "search, sort, and switches adapt across phone, tablet, and "
              "laptop layouts") &&
      require(stable_name_after_input(search, "Search files", "notes"),
              "search query does not replace the accessible name") &&
      require(stable_name_after_input(filename, "File name", "report.txt"),
              "filename value does not replace the accessible name") &&
      require(stable_name_after_input(folder_name, "Folder name", "archive"),
              "folder value does not replace the accessible name");
  controller.shutdown();
  return passed ? 0 : 1;
}
