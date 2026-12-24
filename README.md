# konsole-rex-sidebar

A Konsole plugin that docks a **Rex Sessions** sidebar in Konsole. It shows a tree of the Rex
sessions on this machine's server, with each session's tabs and the panes of split tabs. It keeps
the tree current by following `rex events`, and refreshes titles every 3 seconds.

Clicking a session, tab or pane makes `rex-attach` show it **in place**: the `rex-attach` running
in the current Konsole tab (or, failing that, any tab in the window) switches over its control
socket. A new Konsole tab opens only if no `rex-attach` is running.

- **Create and manage:** the **+** in the sidebar's title bar makes a new session, started in the
  current tab's folder. Each session ends with a **New Tab** row. Right-click a session for New Tab, Rename and Kill. Right-click a tab for New Tab, Split Right,
  Split Down, Rename and Close. Right-click a pane for Split Right/Down and Close. Kill and Close
  ask first. Whatever you create opens in your tab.
- **Rex keys in Rex tabs:** while the current Konsole tab runs `rex-attach`, Ctrl+Shift+T makes a
  Rex tab, Ctrl+Shift+N a Rex session, and Ctrl+Tab / Ctrl+Shift+Tab step through the session's
  Rex tabs. In every other tab these keys keep Konsole's meaning. Rebind them under Settings →
  Configure Keyboard Shortcuts (the actions end in "(in Rex tabs)").
- **Toggle the sidebar:** Plugins → Show Rex Sessions, or Ctrl+Shift+F3.
- **Previous / next Rex session:** Ctrl+Alt+Up / Ctrl+Alt+Down. Change these under Settings → Configure Keyboard Shortcuts.
- The highlighted row is what the current tab's `rex-attach` is showing.

## Requirements

- [Rex](https://superlogical.com) with a local server.
- [`rex-attach`](https://github.com/avarant/rex-attach) 0.3.0 or later, on your `PATH` or in
  `~/.local/bin`.
- Arch Linux: `build.sh` uses `pacman` and Arch's PKGBUILD to find and verify the Konsole source.

Tested on Arch with KDE Plasma 6 (Wayland), Konsole 26.08 and Rex 1.1 preview. This is a
personal tool shared as is, not a supported project.

## Build and install

    ./build.sh          # builds against the installed Konsole, installs to ~/.local/lib/qt6/plugins
    ./build.sh --check  # does the installed plugin match the installed Konsole?

Konsole has no public plugin SDK, so `build.sh` downloads the Konsole source for the exact
installed version, checks it against Arch's PKGBUILD checksum, links `plugin/` into its plugin
tree, and builds only this plugin. No sudo is needed: if extra-cmake-modules isn't installed, the
script uses a private copy.

**After every Konsole upgrade, run `./build.sh` again.** Konsole skips a plugin built for a
different YY.MM release, so a stale plugin simply doesn't load. It won't crash Konsole.

The first run writes `~/.config/plasma-workspace/env/konsole-rex-sidebar.sh`, which adds
`~/.local/lib/qt6/plugins` to `QT_PLUGIN_PATH`. Plasma reads it at your next login. Before then:

    QT_PLUGIN_PATH=$HOME/.local/lib/qt6/plugins konsole

## Limits

- Lists only this machine's Rex server (`rex ls`).
- Only drives a `rex-attach` connected to this machine's server, not one started with `-S`.

License: GPL-2.0-or-later, because the plugin links against Konsole.
