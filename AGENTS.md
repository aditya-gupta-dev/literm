# literm — agent instructions

## Notify the user (mandatory)

Whenever you **finish a task** or **get stuck / need to ask the user a question**,
alert the user with BOTH a bell sound and a desktop notification *before* you
end your turn or ask the question:

```sh
paplay /usr/share/sounds/freedesktop/stereo/bell.oga &   # bell ring
notify-send -a literm "literm: done" "<one-line summary>"  # or "literm: question" / "<the question>"
```

Use `-u critical` with notify-send when you are blocked on the user.

## Project

- `li` — minimal CPU-rendered Wayland terminal (Hyprland target). C-style C++, no STL,
  no exceptions, links without libstdc++.
- Build: `make` → `./li`. Install: `make install` (PREFIX=/usr/local).
- Config: `~/.config/literm/config` (created on first run).
- Goals, in priority order: lowest RSS/CPU, pitch-black/soft-white look,
  60 FPS cap, solid scrollback, nothing complicated. Do not add GPU rendering,
  fontconfig, FreeType or tabs/splits.
