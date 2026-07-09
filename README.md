# Gnome4ThemeSelector

A GTK4 + libadwaita app for browsing, previewing, and applying GTK themes on GNOME — including themes installed under Flatpak sandboxes, which normally can't see your system GTK theme at all.

<!--
  Screenshot placeholders — replace with real captures once available.
  Suggested shots: main window with a theme selected, the preset grid,
  and the accent-color / dark-style / high-contrast controls.
  Save images under docs/screenshots/ and update the paths below.
-->
![Main window](docs/screenshots/main-window.png)

## Features

- **Theme discovery** — scans `~/.local/share/themes`, `~/.themes`, and `/usr/share/themes` for any theme that ships a GTK4 stylesheet (`gtk-4.0/gtk.css`).
- **Variant grouping** — themes named like `Foo-dark` and `Foo-light` are grouped together under `Foo`, with a variant picker instead of duplicate grid entries.
- **Live preview** — selecting a theme in the preset grid immediately swaps in a preview, using each theme's own `thumbnail.png` / `preview.png` / `screenshot.png` when the theme provides one.
- **Appearance controls** — per-theme accent color, dark/light style, and high-contrast toggle, backed directly by `org.gnome.desktop.interface` and `org.gnome.desktop.a11y.interface`.
- **Flatpak-aware apply** — applying a theme also copies its GTK4 stylesheet into every installed Flatpak app's sandboxed config directory (`~/.var/app/<app-id>/config/gtk-4.0`), so sandboxed apps pick up the same theme as the rest of the desktop.

## Requirements

- GTK 4 and libadwaita 1.x
- Meson >= 1.0.0 and Ninja
- GLib / GIO (schema compilation via `glib-compile-schemas`)

## Building

```sh
meson setup _build
meson compile -C _build
```

Install system-wide:

```sh
meson install -C _build
```

### Flatpak

A Flatpak manifest is included at `org.aitonc.gnome4themeselector.json`:

```sh
flatpak-builder --user --install --force-clean build-dir org.aitonc.gnome4themeselector.json
flatpak run org.aitonc.gnome4themeselector
```

## License

GPL-3.0-or-later — see [COPYING](COPYING).
