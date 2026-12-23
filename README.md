# literm — `li`

**A pitch-black, ~3 MB, CPU-rendered Wayland terminal inspired by st.**

<p align="center">
  <img src="assets/screenshots/fastfetch.png" alt="li running fastfetch" width="820">
</p>
<p align="center">
  <img src="assets/screenshots/prompt.png" alt="li prompt: directory name, ▶ on the next line, inline autosuggestion" width="820">
  <br><sub>The prompt shows only the directory name, with <code>▶</code> on the next line. Inline suggestions can be turned on or off in the config.</sub>
</p>

Pitch-black background, soft white text, nothing you don't need.

## Footprint

Measured on Hyprland at a 900×400 window, with fish idle at the prompt:

| | RSS | threads |
|---|---|---|
| **li** | **~3 MB** (plus the window's pixel buffer, 1.4 MB, while it is drawing) | 1 |
| st 0.9 (XWayland, Xft) | ~33.7 MB | 1 |

How it stays small:
- native Wayland + `wl_shm`; no X11, no GPU, no toolkit
- fonts via the single-header `stb_truetype` (no FreeType, no fontconfig); glyphs are
  rasterized on first use and cached as tiny cell-sized alpha maps
- built-in Unicode width table, so `setlocale()` and its 2 MB locale archive are never loaded
- written in C-style C++ and linked without libstdc++ and without libm
  (deps: libwayland-client, libxkbcommon, libc)
- only redraws changed rows, capped at 60 FPS, synced to compositor frame callbacks;
  zero wakeups while idle (no cursor blink, no timers)
- 3 seconds after the last change the pixel buffer is freed, and rebuilt on the next one
- scrollback is packed to about a byte per character; the alternate screen exists only while in use

<img src="assets/li.svg" width="96" alt="li icon">

## Build & install

```sh
make                         # -> ./li  (needs wayland, wayland-protocols, libxkbcommon)
make test                    # emulator tests + fuzzing under ASan/UBSan
make install                 # li + launcher entry + icon into ~/.local (no sudo)
sudo make install PREFIX=/usr/local   # system-wide instead
make uninstall
```

## Config — `~/.config/literm/config`

Created with defaults on first run. Plain `key = value`:

| key | default | |
|---|---|---|
| `font` | JetBrains Mono Nerd Font Mono (first found) | any .ttf/.otf |
| `font_bold` | *(synthetic bold)* | |
| `font_fallback` | Noto Sans Mono, … | comma-separated, for missing glyphs (CJK etc.) |
| `font_size` | `15` | pixels |
| `background` / `foreground` | `000000` / `d8d8d8` | |
| `cursor` / `selection` | `d8d8d8` / `333333` | |
| `color0` … `color15` | muted palette | |
| `cursor_style` | `block` | `block` · `bar` · `underline` |
| `prompt` | `on` | li's prompt: directory name, then `▶` on the next line |
| `prompt_symbol` | `▶` | |
| `autocomplete` | `on` | inline suggestions (fish autosuggestions) |
| `restore_dir` | `on` | open new windows in the directory last worked in |
| `scrollback` | `3000` | lines |
| `padding` | `6` | |
| `fps` | `60` | max frames per second |
| `shell` | login shell | |

The prompt and autocomplete are applied to the shell li starts: fully for **fish**;
for **bash**, the prompt plus `show-all-if-ambiguous` (on) or `disable-completion` (off).
Other shells start unchanged.

With `restore_dir`, a new window opens where you last worked, even after every window was
closed (kept in `~/.local/state/literm/last_dir`). It works with any shell. Starting `li`
from a directory other than your home keeps that directory.

## Keys

| | |
|---|---|
| `Ctrl+Shift+C` / `Ctrl+Shift+V` | copy / paste |
| `Shift+PgUp` / `Shift+PgDn` | scroll a page |
| `Shift+Home` / `Shift+End` | top / bottom of scrollback |
| mouse wheel / touchpad | scroll (in full-screen apps: arrow keys or mouse reports) |
| drag · double-click · triple-click | select · word · line (`Shift` overrides app mouse mode) |
| `Ctrl+Shift+=` / `-` / `0` | zoom in / out / reset |

Typing snaps the view back to the bottom.

## Deliberately not included

Tabs, splits, ligatures, color emoji, italics (shown upright), text reflow on resize,
combining marks, hyperlinks, sixel/images, GPU rendering.
