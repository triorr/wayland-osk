# wayland-osk

A small on-screen keyboard for Wayland, written in C. It floats above your
windows without taking focus, follows your keyboard layout (French, Arabic,
anything xkb knows), and lives in the system tray.

![wayland-osk on KDE Plasma](docs/wayland-osk.png)
![wayland-osk on KDE Plasma (arabic)](docs/wayland-osk-ar.png)

- Full keyboard: function row, numbers, modifiers, navigation keys, arrows
- Floating window you can drag by its title bar (mouse or touch)
- Shows the characters of the **active layout**, including Shift, AltGr and
  Caps Lock levels, and updates when you switch layouts in Plasma
- Layout button to switch layouts from the keyboard itself
- System tray icon (StatusNotifierItem) to show or hide it

Written and tested against KDE Plasma on Wayland. It should also run on
wlroots compositors (Sway, Hyprland, labwc), where the layout detection
described below is not available and the labels stay on US.

> **AI-generated code notice:** most of this project was written by an AI
> assistant (Claude, by Anthropic) in conversation with the maintainer, who
> then made further changes by hand. It has had limited testing, mostly in a
> headless Sway session and with simulated input (see
> [Known limitations](#known-limitations)). It creates a virtual keyboard
> that can type into any application, so read the code before you run it.

## How it works

| Job | Mechanism |
| --- | --- |
| Floating window without focus | `wlr-layer-shell` |
| Typing | a virtual keyboard created through Linux `uinput` |
| Key labels | looked up in the xkb layout data (`libxkbcommon`), drawn with Pango |
| Layout switching | Plasma's keyboard daemon on D-Bus (`org.kde.keyboard`) |
| Tray icon | `org.kde.StatusNotifierItem` on D-Bus |
| Mouse dragging | `relative-pointer` |
| Normal arrow cursor | `cursor-shape` (optional) |

`uinput` is used instead of the `virtual-keyboard` protocol because KWin does
not implement that protocol. The consequence is that typing works at the
kernel level, so the program needs permission to open `/dev/uinput`.

## Requirements

A compositor that supports `wlr-layer-shell` and `relative-pointer`
(KWin, Sway, Hyprland, labwc, ...), and `wayland-protocols` 1.32 or newer for
the cursor-shape protocol at build time.

Build dependencies on Debian or Ubuntu:

```sh
sudo apt install build-essential pkg-config libwayland-dev libwayland-bin \
    wayland-protocols libcairo2-dev libpango1.0-dev libxkbcommon-dev \
    libsystemd-dev
```

Other distributions need the equivalent development packages for Wayland,
wayland-protocols, cairo, pango, libxkbcommon and libsystemd. For Arabic you
also need a font that has Arabic letters, for example Noto Sans Arabic
(`fonts-noto-core` on Debian and Ubuntu).

## Build and run

```sh
make
sudo modprobe uinput
sudo setfacl -m u:$USER:rw /dev/uinput   # lets your user create input devices
./osk
```

`make install` copies the binary to `/usr/local/bin` (set `PREFIX` to change
that).

**Security note:** the `setfacl` line lets *any program running as your user*
inject keystrokes. Undo it when you are done testing:

```sh
sudo setfacl -x u:$USER /dev/uinput
```

The permission does not survive a reboot. For a permanent setup, write a udev
rule that grants access to your seat user, and be aware of the same trade-off.

## Using it

- **Drag bar:** hold the "Drag to move" bar and move it anywhere on the screen.
- **Modifiers** (Ctrl, Shift, Alt, AltGr, Super) cycle with each tap:
  1. **Latched** (grey): applies to the next key only, then releases. For
     Ctrl+C, tap Ctrl, then C.
  2. **Locked** (blue): stays down until you tap it again, for repeated
     shortcuts or Ctrl+Shift+arrows.
  3. Released.

  If the pointer left the keyboard while a modifier was latched (you used it
  in another window), the next tap releases it straight away instead of
  locking it. Touch input cannot detect this.

  A held modifier is really held down, so it also applies to mouse clicks
  and drags in other windows (Ctrl+click, column selection in an editor).
  Locked modifiers are released when the keyboard is hidden or quits. To tap
  Super on its own, for example to open the launcher, tap it three times.
- **Key repeat:** hold an arrow or Backspace and the focused application
  repeats it.
- **Layout button** (left of the bar): asks Plasma to switch to the next
  layout. The labels follow when Plasma announces the change, so switching
  with your normal shortcut works too.
- **X button:** hides the keyboard to the tray. If no tray is found, it quits.
- **Tray icon:** left-click shows or hides the keyboard. Right-click opens a
  menu with **About** (a small window; close it with its button or the title
  bar) and **Quit**, which closes the program completely. Middle-click also quits.

## Layouts

The layout list, with variants and options, is read from
`~/.config/kxkbrc` (Plasma's keyboard settings). The active layout and switch
notifications come from Plasma's keyboard daemon. Without that daemon the
keyboard stays on the US layout.

Key labels are rebuilt from the real xkb data, so no layout tables are
maintained here. Dead keys are shown as plain marks (`^`, `¨`) and combining
characters sit on a dotted circle.

## Size and appearance

Edit the constants at the top of `osk.c` (`WIDTH`, `KEYS_H`, `BAR`) and
rebuild.

## Known limitations

- Stays on the screen where it started; it cannot be dragged to a second
  monitor, and it forgets its position when closed.
- No HiDPI scaling.
- The Caps highlight can drift out of step if you also use a physical Caps
  Lock key.
- Tested in a headless Sway session with simulated input and with stand-ins
  for the Plasma D-Bus services. It has had little testing on real Plasma, so
  the layout calls (`getLayout`, `setLayout`, `layoutChanged`) are the most
  likely thing to need adjustment. If something fails, run `./osk` in a
  terminal and look for lines starting with `note:`.

## License

Public domain, under [The Unlicense](LICENSE). The one exception is the
bundled `protocols/wlr-layer-shell-unstable-v1.xml`, which keeps its own
license (see the header of that file).

## Credits

`protocols/wlr-layer-shell-unstable-v1.xml` comes from the
[wlr-protocols](https://gitlab.freedesktop.org/wlroots/wlr-protocols)
project and keeps its own copyright notice. The other protocol descriptions
are read from your installed `wayland-protocols` package at build time.
