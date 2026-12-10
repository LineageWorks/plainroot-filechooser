#include "portal_backend.hpp"
#include "xdg_config.hpp"

int main() {
  plainroot::filechooser::detail::ignore_relative_xdg_config_home();
  return plainroot::filechooser::run_portal_backend();
}
