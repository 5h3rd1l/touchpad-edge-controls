# Touchpad Edge Controls

Slide one finger along the edge of your touchpad to change volume (right) or
brightness (left). Built for [Omarchy](https://omarchy.org) on Hyprland, on top
of [edgepad](https://github.com/assembledev/edgepad) v0.3.0.

## What it adds to edgepad

- Direct socket dispatch to a small C controller, so steps do not queue behind
  process startup. Audio and backlight update in 0.25% increments.
- Typing guard and multi-finger guard, so palms and gestures do not move sliders.
- Optional acceleration.
- Double-tap a corner to launch an app.
- A GTK settings window (**Touchpad Edge Controls**) for widths, sensitivity,
  guards and corner apps.
- An Omarchy on-screen display that follows the slider.
- Recovery for touchpads that keep a stale palm label.

## Requirements

- Omarchy (Hyprland with Lua config, omarchy-shell, `uwsm`, PipeWire)
- `git`, `cargo`, a C compiler, `pkg-config`, `libpulse`, `libsystemd`
- `python`, `python-gobject`, `gtk4`, `libadwaita` for the settings window
- **Intel backlight.** The controller uses `/sys/class/backlight/intel_backlight`.
  For other hardware, change that name in `src/edgepad-control.c`.

## Install

    git clone https://github.com/5h3rd1l/touchpad-edge-controls.git
    cd touchpad-edge-controls
    ./install.sh

The script builds everything, copies it into your home directory and prints the
remaining steps (udev rule, Hyprland `require`, OSD plugin, service).

Note that `hypr/edge-controls.lua` **replaces the `Super+W` binding** with the
same close-window action plus a typing-guard reset. It also asks the
`ecylmz.spaceview` overview to handle the key first, and closes the window
normally when that plugin is not installed. It records only that a key was
pressed, never which one.

## Configure

Use the settings window, or edit `~/.config/edgepad/edgepad.toml` and run
`systemctl --user reload edgepad.service`.

## Troubleshoot

    edgepad doctor
    journalctl --user -u edgepad.service -u edgepad-control.service -b

If input misbehaves, `systemctl --user stop edgepad.service` hands the touchpad
straight back to Hyprland.

## Uninstall

    systemctl --user disable --now edgepad.service
    systemctl --user stop edgepad-control.service
    omarchy plugin remove sh3rd1l.osd
    omarchy plugin enable omarchy.osd
    rm ~/.local/bin/edgepad ~/.local/bin/edgepad-control ~/.local/bin/edgepad-settings
    rm ~/.config/systemd/user/edgepad.service ~/.config/systemd/user/edgepad-control.service
    rm ~/.local/share/applications/edgepad-settings.desktop ~/.config/hypr/edge-controls.lua
    rm -r ~/.local/share/touchpad-edge-controls ~/.config/edgepad
    sudo rm /etc/udev/rules.d/70-edgepad.rules /etc/modules-load.d/edgepad.conf

Also remove the `require("hypr.edge-controls")` line from `~/.config/hypr/input.lua`.

## Tested on

One laptop with a Synaptics I2C touchpad and Intel graphics. Other hardware is
untested; reports are welcome.

## Credits and licenses

- [edgepad](https://github.com/assembledev/edgepad) by assembledev, MIT or
  Apache-2.0. `patches/` modifies it; see `licenses/`.
- `plugin/sh3rd1l.osd` is a modified copy of Omarchy's `omarchy.osd`, MIT,
  Copyright (c) David Heinemeier Hansson.
- Everything else: MIT, see `LICENSE`.
