# Quick Paint

A very light paint program for GNOME: it opens in a blink on a blank sheet, with the basic tools of a classic paint
program and nothing more. One C file on GTK 4, a ~90 KB binary, no dependencies besides GTK.

## Features
- **Tools**: rectangle select, pencil (1 px), brush, eraser, fill, color picker, text, line, rectangle, ellipse.
  Left click draws with **color 1**, right click with **color 2**; the eraser paints with color 2.
- **Shapes**: outline, outline + fill (outline in color 1, inside in color 2) or fill only. Hold Shift for 45° lines,
  squares and circles. One size setting for brush, eraser, lines and shapes.
- **Colors**: a 20-color palette (left click → color 1, right click → color 2); click the two large swatches to open
  the GNOME color chooser.
- **Selection**: drag inside it to move it (the hole is filled with color 2), drag the handles on its corners and
  edges to stretch it (Shift on a corner keeps the proportions), `Ctrl+C/X/V` with the system clipboard
  (images to and from other apps), `Delete` clears it, `Esc` drops it, `Ctrl+A` selects all. Pasting an image larger
  than the sheet grows the sheet.
- **Image**: resize by dragging the handles on the right, bottom and corner; crop to selection, rotate by 90°, flip
  (☰ menu).
- **Zoom**: `Ctrl+wheel` (centered on the pointer), `Ctrl++`, `Ctrl+-`, `Ctrl+0`; from 12.5% to 3200%, crisp pixels.
- **Files**: opens PNG, JPEG, WebP, GIF, BMP, TIFF… (also by dropping them on the window, or `quickpaint file.png`);
  saves PNG, JPEG (quality 95), BMP or TIFF depending on the extension. Transparency becomes white.
  Asks to save before closing or opening another file.
- **Undo/Redo** (`Ctrl+Z`, `Ctrl+Y`) with no step limit up to 384 MB.
- English and Italian interface, picked from the system language.

Drawing is not antialiased (so fill leaves no halos); text is.

## Shortcuts
| Keys | Action |
|---|---|
| `Ctrl+N` / `Ctrl+O` / `Ctrl+S` / `Ctrl+Shift+S` | New, Open, Save, Save As |
| `Ctrl+Z` / `Ctrl+Y` (or `Ctrl+Shift+Z`) | Undo, Redo |
| `Ctrl+A` / `Ctrl+C` / `Ctrl+X` / `Ctrl+V` / `Delete` / `Esc` | Selection and clipboard |
| `Ctrl+Shift+X` | Crop to selection |
| `Ctrl+R` / `Ctrl+Shift+R` | Rotate right / left |
| `Ctrl++` / `Ctrl+-` / `Ctrl+0` / `Ctrl+wheel` | Zoom |

## Why it starts fast
- **GTK's software renderer** (`GSK_RENDERER=cairo`, set by the app unless you set it yourself): starting Vulkan or GL
  can cost ~200 ms before the first frame (measured on NVIDIA), and a 2D canvas doesn't need it. First frame in
  ~80 ms with the software renderer, ~280 ms with the GPU one. To try the GPU anyway: `GSK_RENDERER=vulkan quickpaint`.
- **One texture for the canvas**, scaled by the renderer (nearest neighbour) and updated only in the rectangles that
  changed: zooming costs no memory, even at 3200%.
- **Undo stores crops**: each step keeps only the rectangle it touched, not the whole image.
- No libadwaita, no resource files: tool icons are drawn in code, the look comes from your GTK theme.
- Every launch is its own process (`G_APPLICATION_NON_UNIQUE`): no waiting on an instance already open.

## Install

Needs `gtk4`; to build, also `base-devel`, `pkgconf` and `gettext` (on Arch). An AUR package is on the way.
```sh
git clone https://github.com/TheTasteOfBeacon/quickpaint && cd quickpaint
make && sudo make install                               # /usr/local
make PREFIX=$HOME/.local && make PREFIX=$HOME/.local install  # or per user, no sudo
```
`make uninstall` (with the same `PREFIX`) removes it.

## Translations
Strings live in `po/`. After changing strings in the code, `make pot` refreshes `po/quickpaint.pot` and merges it into
the translations. To add a language, copy the template to `po/<lang>.po` and translate it: the Makefile picks it up.

## License
MIT, see [LICENSE](LICENSE).
