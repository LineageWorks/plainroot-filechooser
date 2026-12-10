# Changelog

## Unreleased

- Use `$HOME/.config` for Places and GTK bookmark reads and writes when
  `XDG_CONFIG_HOME` is relative.
- Keep the portal responsive to screen readers after the last chooser window closes.
- Keep the compact preview heading visible beside the Close preview icon.
- Press Escape to cancel a portal request and return focus to the requesting
  window. Open menus and preview sheets handle Escape first.
- Read GTK Places bookmarks through the shared Toolkit reader.
