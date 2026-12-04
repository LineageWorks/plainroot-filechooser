#!/usr/bin/env bash

# The private bus starts its own broker with verbose routing diagnostics.
find_portal_broker() {
  local broker
  for broker in /usr/libexec/xdg-desktop-portal /usr/lib/xdg-desktop-portal; do
    if [[ -f "$broker" && -x "$broker" ]]; then
      printf '%s\n' "$broker"
      return 0
    fi
  done
  return 1
}
