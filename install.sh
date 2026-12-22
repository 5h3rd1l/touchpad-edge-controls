#!/bin/sh
# Builds edgepad + the controller and installs into your home directory.
# Your configs are kept; binaries and systemd units are replaced. Nothing runs as root.
set -eu

repo=$(cd "$(dirname "$0")" && pwd)
upstream=https://github.com/assembledev/edgepad.git
commit=1240f56
base=$HOME/.local/share/touchpad-edge-controls   # path the settings app expects
config=${XDG_CONFIG_HOME:-$HOME/.config}
bin=$HOME/.local/bin

for tool in git cargo cc pkg-config; do
    command -v "$tool" >/dev/null || { echo "missing: $tool" >&2; exit 1; }
done

keep() { # copy only if the destination does not exist
    if [ -e "$2" ]; then echo "kept existing $2"; else cp -r "$1" "$2"; fi
}

mkdir -p "$base" "$bin" "$config/edgepad" "$config/systemd/user" \
    "$config/hypr" "$config/omarchy/plugins" "$HOME/.local/share/applications"

if [ ! -d "$base/edgepad" ]; then
    git clone "$upstream" "$base/edgepad"
    git -C "$base/edgepad" checkout -q -b local/direct-controls "$commit"
    git -C "$base/edgepad" apply "$repo/patches/edgepad-v0.3.0.patch"
elif ! git -C "$base/edgepad" apply --reverse --check "$repo/patches/edgepad-v0.3.0.patch"; then
    echo "$base/edgepad does not match this patch; move it aside and rerun" >&2
    exit 1
fi

(cd "$base/edgepad" && cargo build --release --locked --target-dir target)
install -m 755 "$base/edgepad/target/release/edgepad" "$bin/edgepad"
# shellcheck disable=SC2046
cc -O2 -Wall -Wextra -Werror "$repo/src/edgepad-control.c" -o "$bin/edgepad-control" \
    $(pkg-config --cflags --libs libpulse libsystemd) -lm

cp "$repo/src/edgepad-settings.py" "$base/"
printf '#!/bin/sh\nexec /usr/bin/python "$HOME/.local/share/touchpad-edge-controls/edgepad-settings.py" "$@"\n' > "$bin/edgepad-settings"
chmod 755 "$bin/edgepad-settings"
sed "s|@BIN@|$bin|" "$repo/config/edgepad-settings.desktop" > "$HOME/.local/share/applications/edgepad-settings.desktop"

cp "$repo/systemd/edgepad.service" "$repo/systemd/edgepad-control.service" "$config/systemd/user/"
keep "$repo/config/edgepad.toml" "$config/edgepad/edgepad.toml"
keep "$repo/config/controls.toml" "$config/edgepad/controls.toml"
keep "$repo/hypr/edge-controls.lua" "$config/hypr/edge-controls.lua"
keep "$repo/plugin/sh3rd1l.osd" "$config/omarchy/plugins/sh3rd1l.osd"

cat <<NEXT

Built and copied. Finish with:

  sudo install -m 644 "$repo/udev/70-edgepad.rules" /etc/udev/rules.d/
  sudo install -m 644 "$repo/udev/edgepad.conf" /etc/modules-load.d/
  sudo modprobe uinput && sudo udevadm control --reload && sudo udevadm trigger
  echo 'require("hypr.edge-controls")' >> "$config/hypr/input.lua"   # once
  omarchy plugin enable sh3rd1l.osd && omarchy restart shell
  systemctl --user daemon-reload && systemctl --user enable --now edgepad.service
  "$bin/edgepad" doctor
NEXT
