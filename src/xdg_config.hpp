#pragma once

#include <glib.h>

namespace plainroot::filechooser::detail {

inline void ignore_relative_xdg_config_home() {
  // GLib caches its configuration directory on first use.
  if (const char *config = g_getenv("XDG_CONFIG_HOME");
      config && *config && !g_path_is_absolute(config))
    g_unsetenv("XDG_CONFIG_HOME");
}

} // namespace plainroot::filechooser::detail
