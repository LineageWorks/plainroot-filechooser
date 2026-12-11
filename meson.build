project(
  'plainroot-filechooser',
  ['cpp'],
  version: '0.1.0',
  license: 'LGPL-3.0-or-later',
  license_files: ['LICENSE', 'COPYING'],
  meson_version: '>= 1.3.0',
  default_options: [
    'warning_level=3',
    'cpp_std=c++23',
  ],
)

toolkit_dep = dependency('plainroot-toolkit', version: '>= 0.30.0')
ui_dep = dependency('plainroot-ui', version: '>= 0.47.0')
core_dep = dependency('plainroot-core', version: '>= 0.8.0')
i18n_dep = dependency('plainroot-i18n', version: '>= 0.1.0')
storage_dep = dependency('plainroot-storage-client', version: '>= 0.1.0')
network_storage_dep = dependency(
  'plainroot-storage-network-client',
  version: '>= 0.1.0',
)
preview_dep = dependency('plainroot-toolkit-file-preview', version: '>= 0.6.0')
image_dep = dependency('plainroot-image')
glib_dep = dependency('glib-2.0', version: '>= 2.66')
threads_dep = dependency('threads')
systemd_dep = dependency('libsystemd')

browser_sources = [
  'src/bookmarks.cpp',
  'src/browser_controller.cpp',
  'src/directory_breadcrumbs.cpp',
  'src/directory_metadata_display.cpp',
  'src/directory_sort.cpp',
  'src/directory_loader.cpp',
  'src/location_path.cpp',
  'src/mime_database.cpp',
  'src/recent_files.cpp',
  'src/open_filename.cpp',
  'src/portal_accept_label.cpp',
  'src/storage_bridge.cpp',
  'src/storage_locations_view.cpp',
  'src/ui_context_factory.cpp',
]

filechooser_common = static_library(
  'plainroot-filechooser-common',
  browser_sources,
  dependencies: [
    toolkit_dep,
    ui_dep,
    core_dep,
    i18n_dep,
    storage_dep,
    network_storage_dep,
    preview_dep,
    image_dep,
    glib_dep,
    threads_dep,
  ],
  install: false,
)

common_dependencies = [
  toolkit_dep,
  ui_dep,
  core_dep,
  i18n_dep,
  storage_dep,
  network_storage_dep,
  preview_dep,
  image_dep,
  glib_dep,
  threads_dep,
]

executable(
  'plainroot-filechooser-browser',
  'src/main.cpp',
  link_with: filechooser_common,
  dependencies: common_dependencies,
  install: true,
)

xdg_config_test = executable(
  'filechooser-xdg-config-test',
  'tests/xdg_config_test.cpp',
  include_directories: include_directories('src'),
  link_with: filechooser_common,
  dependencies: common_dependencies,
  build_by_default: get_option('build_tests'),
)
foreach config_base : ['relative', 'absolute', 'empty', 'unset']
  test('FileChooser XDG config base - ' + config_base, xdg_config_test, args: [config_base])
endforeach

portal_backend = executable(
  'plainroot-filechooser-portal',
  [
    'src/portal_main.cpp',
    'src/portal_backend.cpp',
    'src/portal_choices.cpp',
    'src/portal_response.cpp',
    'src/save_files.cpp',
  ],
  link_with: filechooser_common,
  dependencies: common_dependencies + [systemd_dep],
  install_dir: get_option('libexecdir'),
  install: true,
)

portal_service_config = configuration_data()
portal_service_config.set(
  'LIBEXECDIR',
  join_paths(get_option('prefix'), get_option('libexecdir')),
)
portal_dbus_service = configure_file(
  input: 'data/org.freedesktop.impl.portal.desktop.plainroot.service.in',
  output: 'org.freedesktop.impl.portal.desktop.plainroot.service',
  configuration: portal_service_config,
)
portal_user_service = configure_file(
  input: 'data/plainroot-filechooser-portal.service.in',
  output: 'plainroot-filechooser-portal.service',
  configuration: portal_service_config,
)
if get_option('portal_registration')
  install_data(
    'data/plainroot.portal',
    install_dir: get_option('datadir') / 'xdg-desktop-portal/portals',
  )
  install_data(
    portal_dbus_service,
    install_dir: get_option('datadir') / 'dbus-1/services',
  )
  install_data(
    portal_user_service,
    install_dir: get_option('prefix') / 'lib/systemd/user',
  )
  install_data(
    'data/plainrootde-portals.conf',
    install_dir: get_option('datadir') / 'xdg-desktop-portal',
  )
else
  # Disabling this only omits install-time registration assets. It does not
  # modify portal preferences already present on the host.
  message('PlainrootDE FileChooser portal registration is disabled')
endif

directory_sort_test = executable(
  'filechooser-directory-sort-test',
  [
    'tests/directory_sort_test.cpp',
    'src/directory_sort.cpp',
  ],
  dependencies: [core_dep, toolkit_dep, glib_dep],
  install: false,
  build_by_default: get_option('build_tests'),
)
test('FileChooser directory sorting', directory_sort_test)

directory_metadata_display_test = executable(
  'filechooser-directory-metadata-display-test',
  [
    'tests/directory_metadata_display_test.cpp',
    'src/directory_metadata_display.cpp',
  ],
  dependencies: [core_dep, toolkit_dep, glib_dep],
  install: false,
  build_by_default: get_option('build_tests'),
)
test('FileChooser directory metadata display', directory_metadata_display_test)

directory_breadcrumbs_test = executable(
  'filechooser-directory-breadcrumbs-test',
  [
    'tests/directory_breadcrumbs_test.cpp',
    'src/directory_breadcrumbs.cpp',
  ],
  install: false,
  build_by_default: get_option('build_tests'),
)
test('FileChooser directory breadcrumbs', directory_breadcrumbs_test)

network_operation_tracker_test = executable(
  'filechooser-network-operation-tracker-test',
  'tests/network_operation_tracker_test.cpp',
  dependencies: [storage_dep, network_storage_dep],
  install: false,
  build_by_default: get_option('build_tests'),
)
test('FileChooser correlates managed network operations',
     network_operation_tracker_test)

storage_operation_error_test = executable(
  'filechooser-storage-operation-error-test',
  'tests/storage_operation_error_test.cpp',
  dependencies: [storage_dep],
  install: false,
  build_by_default: get_option('build_tests'),
)
test('FileChooser storage operation error messages',
     storage_operation_error_test)

storage_locations_view_test = executable(
  'filechooser-storage-locations-view-test',
  'tests/storage_locations_view_test.cpp',
  link_with: filechooser_common,
  dependencies: common_dependencies,
  install: false,
  build_by_default: get_option('build_tests'),
)
test('FileChooser storage view operation feedback',
     storage_locations_view_test)

storage_operation_feedback_test = executable(
  'filechooser-storage-operation-feedback-test',
  'tests/storage_operation_feedback_test.cpp',
  link_with: filechooser_common,
  dependencies: common_dependencies,
  install: false,
  build_by_default: get_option('build_tests'),
)
foreach locale_spec : [
  ['English', 'en_US.utf8', 'en'],
  ['German', 'de_DE.utf8', 'de'],
  ['Russian', 'ru_RU.utf8', 'ru'],
  ['Arabic', 'ar_EG.utf8', 'ar'],
  ['Hebrew', 'he_IL.utf8', 'he'],
]
  storage_feedback_locale_env = environment()
  storage_feedback_locale_env.set('LC_ALL', locale_spec[1])
  storage_feedback_locale_env.set('LC_MESSAGES', locale_spec[1])
  storage_feedback_locale_env.set('LANGUAGE', locale_spec[2])
  storage_feedback_locale_env.set('PLAINROOT_I18N_LOCALE_DIR',
                                  meson.current_build_dir() / 'po')
  test('FileChooser ' + locale_spec[0] + ' storage operation feedback',
       storage_operation_feedback_test,
       args: [locale_spec[2]],
       env: storage_feedback_locale_env)
endforeach

browser_accessibility_test = executable(
  'filechooser-browser-accessibility-test',
  'tests/browser_accessibility_test.cpp',
  link_with: filechooser_common,
  dependencies: common_dependencies,
  install: false,
  build_by_default: get_option('build_tests'),
)
test('FileChooser stable accessible input names', browser_accessibility_test)
test('FileChooser pointer selection and activation', browser_accessibility_test,
     args: ['--pointer-activation'])
test('FileChooser pointer multiple selection', browser_accessibility_test,
     args: ['--pointer-multiple'])
test('FileChooser OpenFile read-only selection', browser_accessibility_test,
     args: ['--read-only-selection'])
russian_portal_test_env = environment()
russian_portal_test_env.set('LC_ALL', 'ru_RU.utf8')
russian_portal_test_env.set('LANGUAGE', 'ru')
russian_portal_test_env.set('PLAINROOT_I18N_LOCALE_DIR',
                            meson.current_build_dir() / 'po')
test('FileChooser Russian portal layout', browser_accessibility_test,
     args: ['--russian-portal-layout'], env: russian_portal_test_env)
rtl_browser_test_env = environment()
rtl_browser_test_env.set('LC_ALL', 'ar_EG.utf8')
rtl_browser_test_env.set('LC_MESSAGES', 'ar_EG.utf8')
rtl_browser_test_env.set('LANGUAGE', 'ar')
rtl_browser_test_env.set('PLAINROOT_I18N_LOCALE_DIR',
                         meson.current_build_dir() / 'po')
test('FileChooser Arabic responsive layout', browser_accessibility_test,
     args: ['--rtl-responsive'], env: rtl_browser_test_env)
rtl_browser_he_test_env = environment()
rtl_browser_he_test_env.set('LC_ALL', 'he_IL.utf8')
rtl_browser_he_test_env.set('LC_MESSAGES', 'he_IL.utf8')
rtl_browser_he_test_env.set('LANGUAGE', 'he')
rtl_browser_he_test_env.set('PLAINROOT_I18N_LOCALE_DIR',
                             meson.current_build_dir() / 'po')
test('FileChooser Hebrew responsive layout', browser_accessibility_test,
     args: ['--rtl-responsive-he'], env: rtl_browser_he_test_env)

mime_database_test = executable(
  'filechooser-mime-database-test',
  [
    'tests/mime_database_test.cpp',
    'src/mime_database.cpp',
  ],
  dependencies: [glib_dep],
  install: false,
  build_by_default: get_option('build_tests'),
)
test('FileChooser MIME database', mime_database_test)

recent_files_test = executable(
  'filechooser-recent-files-test',
  [
    'tests/recent_files_test.cpp',
    'src/recent_files.cpp',
    'src/bookmarks.cpp',
  ],
  dependencies: [core_dep, glib_dep, preview_dep],
  install: false,
  build_by_default: get_option('build_tests'),
)
test('FileChooser XBEL recent files', recent_files_test)

open_filename_test = executable(
  'filechooser-open-filename-test',
  [
    'tests/open_filename_test.cpp',
    'src/open_filename.cpp',
  ],
  dependencies: [glib_dep],
  install: false,
  build_by_default: get_option('build_tests'),
)
test('FileChooser typed open filename', open_filename_test)

location_path_test = executable(
  'filechooser-location-path-test',
  ['tests/location_path_test.cpp', 'src/location_path.cpp'],
  dependencies: [glib_dep],
  install: false,
  build_by_default: get_option('build_tests'),
)
test('FileChooser typed location path normalization', location_path_test)

portal_choices_test = executable(
  'filechooser-portal-choices-test',
  [
    'tests/portal_choices_test.cpp',
    'src/portal_choices.cpp',
  ],
  dependencies: [systemd_dep],
  install: false,
  build_by_default: get_option('build_tests'),
)
dbus_run_session = find_program('dbus-run-session')
test(
  'FileChooser portal choices contract',
  dbus_run_session,
  args: ['--', portal_choices_test],
)

portal_save_files_test = executable(
  'filechooser-portal-save-files-test',
  [
    'tests/portal_save_files_test.cpp',
    'src/save_files.cpp',
  ],
  dependencies: [systemd_dep],
  install: false,
  build_by_default: get_option('build_tests'),
)
test(
  'FileChooser portal SaveFiles contract',
  dbus_run_session,
  args: ['--', portal_save_files_test],
)

portal_response_test = executable(
  'filechooser-portal-response-test',
  [
    'tests/portal_response_test.cpp',
    'src/portal_choices.cpp',
    'src/portal_response.cpp',
  ],
  dependencies: [systemd_dep],
  install: false,
  build_by_default: get_option('build_tests'),
)
test(
  'FileChooser delayed portal response',
  dbus_run_session,
  args: ['--', portal_response_test],
)

portal_limits_test = executable(
  'filechooser-portal-limits-test',
  'tests/portal_limits_test.cpp',
  install: false,
  build_by_default: get_option('build_tests'),
)
test('FileChooser portal request size limits', portal_limits_test)

portal_selection_mode_test = executable(
  'filechooser-portal-selection-mode-test',
  'tests/portal_selection_mode_test.cpp',
  dependencies: [core_dep],
  install: false,
  build_by_default: get_option('build_tests'),
)
test('FileChooser portal selection modes', portal_selection_mode_test)

portal_accept_label_test = executable(
  'filechooser-portal-accept-label-test',
  [
    'tests/portal_accept_label_test.cpp',
    'src/portal_accept_label.cpp',
  ],
  dependencies: [toolkit_dep, glib_dep],
  install: false,
  build_by_default: get_option('build_tests'),
)
test('FileChooser portal accept-label mnemonics', portal_accept_label_test)

directory_loader_symlink_test = executable(
  'filechooser-directory-loader-symlink-test',
  [
    'tests/directory_loader_symlink_test.cpp',
    'src/bookmarks.cpp',
    'src/directory_loader.cpp',
    'src/mime_database.cpp',
    'src/recent_files.cpp',
  ],
  dependencies: [
    core_dep,
    toolkit_dep,
    glib_dep,
    preview_dep,
    threads_dep,
  ],
  install: false,
  build_by_default: get_option('build_tests'),
)
test('FileChooser asynchronous path inspection',
     directory_loader_symlink_test, timeout: 10)

portal_request_limits_test = executable(
  'filechooser-portal-request-limits-test',
  'tests/portal_request_limits_test.cpp',
  dependencies: [systemd_dep],
  install: false,
  build_by_default: get_option('build_tests'),
)
test(
  'FileChooser backend rejects oversized portal requests',
  dbus_run_session,
  args: ['--', portal_request_limits_test,
         portal_backend],
  timeout: 20,
)

# The portal target is deliberately not registered by default. Its request
# lifecycle and FileChooser parity must be validated before a portals.conf
# preference can route applications to it.

subdir('po')
