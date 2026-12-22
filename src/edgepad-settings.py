#!/usr/bin/python
"""Native calibration UI for the local edgepad integration."""
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import tomllib

BASE = Path.home() / ".local/share/touchpad-edge-controls"
CONFIG = Path(os.environ.get("XDG_CONFIG_HOME", str(Path.home() / ".config"))) / "edgepad"
MAIN = CONFIG / "edgepad.toml"
PREFS = CONFIG / "controls.toml"
CORNERS = ("top-left", "top-right", "bottom-left", "bottom-right")
DEFAULTS = dict(enabled=True, acceleration=False, acceleration_gain=2.0,
                typing_guard_ms=450, multitouch_guard=True,
                left_width=8.0, right_width=8.0, volume_sensitivity=80.0,
                brightness_sensitivity=100.0)

DEFAULTS.update({"corner_" + corner: "" for corner in CORNERS})


def load_settings():
    values = DEFAULTS.copy()
    main = tomllib.loads(MAIN.read_text())
    if PREFS.exists():
        values.update(tomllib.loads(PREFS.read_text()))
    values["left_width"] = 100 * main.get("left_edge_width", main.get("edge_width", .08))
    values["right_width"] = 100 * main.get("right_edge_width", main.get("edge_width", .08))
    for slider in main.get("sliders", []):
        key = {"left": "brightness_sensitivity", "right": "volume_sensitivity"}.get(slider["zone"])
        if key:
            values[key] = 1 / slider.get("step", .01)
    for gesture in main.get("gestures", []):
        if gesture.get("zone") in CORNERS and gesture.get("direction") == "double-tap":
            action = gesture.get("action")
            key = "corner_" + gesture["zone"]
            if isinstance(action, list) and len(action) == 5 and action[:4] == ["uwsm-app", "-t", "service", "--"]:
                values[key] = action[4]
            else:
                values[key] = "__custom__"
    return values


def render_settings(values, original):
    for key in ("left_width", "right_width"):
        if not 3 <= values[key] <= 16:
            raise ValueError("Edge widths must be between 3% and 16%.")
    for key in ("volume_sensitivity", "brightness_sensitivity"):
        if not 40 <= values[key] <= 160:
            raise ValueError("Sensitivity must be between 40 and 160.")
    if not 1 <= values["acceleration_gain"] <= 3 or not 0 <= values["typing_guard_ms"] <= 1500:
        raise ValueError("Invalid motion preferences.")
    # Preserve the device, commands, comments, and any unrelated configuration.
    sections = re.split(r"(?m)(?=^\[\[)", original)
    for side in ("left", "right"):
        key = f"{side}_edge_width"
        line = f"{key} = {values[side + '_width'] / 100:.4f}"
        if re.search(rf"(?m)^{key}\s*=", sections[0]):
            sections[0] = re.sub(rf"(?m)^{key}\s*=.*$", line, sections[0])
        else:
            sections[0] = sections[0].rstrip() + "\n" + line + "\n\n"
    for i, section in enumerate(sections[1:], 1):
        if not section.startswith("[[sliders]]"):
            continue
        match = re.search(r'(?m)^zone\s*=\s*"(left|right)"', section)
        if match:
            key = "volume_sensitivity" if match[1] == "right" else "brightness_sensitivity"
            line = f"step = {1 / values[key]:.8f}"
            if re.search(r"(?m)^step\s*=", section):
                section = re.sub(r"(?m)^step\s*=.*$", line, section)
            else:
                section = section.replace("[[sliders]]", "[[sliders]]\n" + line, 1)
            sections[i] = section
    kept = []
    for section in sections:
        if section.startswith("[[gestures]]"):
            data = tomllib.loads(section).get("gestures", [{}])[0]
            corner = data.get("zone")
            if corner in CORNERS and data.get("direction") == "double-tap" and values["corner_" + corner] != "__custom__":
                continue
        kept.append(section)
    main = "".join(kept).rstrip() + "\n"
    for corner in CORNERS:
        app_id = values["corner_" + corner]
        if app_id and app_id != "__custom__":
            if not app_id.endswith(".desktop") or "/" in app_id or "\x00" in app_id:
                raise ValueError("Select an installed application for each corner.")
            main += (f'\n[[gestures]]\nzone = "{corner}"\ndirection = "double-tap"\n'
                     + 'action = ' + json.dumps(["uwsm-app", "-t", "service", "--", app_id]) + "\n")
    tomllib.loads(main)
    prefs = "# Managed by Touchpad Edge Controls.\n"
    for key in ("enabled", "acceleration", "acceleration_gain", "typing_guard_ms", "multitouch_guard"):
        prefs += f"{key} = {json.dumps(values[key])}\n"
    tomllib.loads(prefs)
    return main, prefs


def atomic_write(path, text):
    fd, temporary = tempfile.mkstemp(prefix=".edge-controls-", dir=path.parent)
    try:
        with os.fdopen(fd, "w") as stream:
            stream.write(text)
        os.replace(temporary, path)
    finally:
        if os.path.exists(temporary):
            os.unlink(temporary)


def apply_settings(values):
    original = MAIN.read_text()
    old_prefs = PREFS.read_text() if PREFS.exists() else None
    main, prefs = render_settings(values, original)
    with tempfile.NamedTemporaryFile(mode="w", suffix=".toml", dir=CONFIG) as candidate:
        candidate.write(main)
        candidate.flush()
        validation = subprocess.run([str(Path.home() / ".local/bin/edgepad"), "replay",
            str(BASE / "edgepad/tests/fixtures/center-touch-passthrough.ev"),
            "--config", candidate.name], capture_output=True, text=True, timeout=5)
        if validation.returncode:
            raise ValueError(validation.stderr.strip() or "Configuration validation failed.")
    backup = BASE / "backups/last-calibration"
    backup.mkdir(parents=True, exist_ok=True)
    shutil.copy2(MAIN, backup / MAIN.name)
    if PREFS.exists():
        shutil.copy2(PREFS, backup / PREFS.name)
    try:
        atomic_write(PREFS, prefs)
        atomic_write(MAIN, main)
        command = "reload" if subprocess.run(["systemctl", "--user", "is-active", "--quiet", "edgepad.service"]).returncode == 0 else "start"
        result = subprocess.run(["systemctl", "--user", command, "edgepad.service"],
                                capture_output=True, text=True, timeout=10)
        if result.returncode:
            raise RuntimeError(result.stderr.strip() or "Could not apply settings.")
    except Exception:
        atomic_write(MAIN, original)
        if old_prefs is not None:
            atomic_write(PREFS, old_prefs)
        else:
            PREFS.unlink(missing_ok=True)
        subprocess.run(["systemctl", "--user", "reload", "edgepad.service"], capture_output=True, timeout=5)
        raise


def gui():
    import gi
    gi.require_version("Gtk", "4.0")
    gi.require_version("Adw", "1")
    from gi.repository import Adw, Gtk, Gio, GLib

    class Window(Adw.ApplicationWindow):
        def __init__(self, application):
            super().__init__(application=application, title="Touchpad Edge Controls",
                             default_width=570, default_height=820)
            self.set_icon_name("input-touchpad")
            toolbar = Adw.ToolbarView()
            header = Adw.HeaderBar()
            header.set_title_widget(Adw.WindowTitle(title="Touchpad Edge Controls"))
            self.apply_button = Gtk.Button(label="Apply")
            self.apply_button.add_css_class("suggested-action")
            self.apply_button.connect("clicked", self.apply)
            header.pack_end(self.apply_button)
            toolbar.add_top_bar(header)
            self.set_content(toolbar)
            self.controls = {}
            values = load_settings()
            page = Adw.PreferencesPage()
            toolbar.set_content(page)
            intro = Adw.PreferencesGroup(title="Make the edges yours",
                description="Slide one finger up or down. Left adjusts brightness; right adjusts volume.")
            page.add(intro)
            self.preview = Gtk.DrawingArea(content_width=440, content_height=116)
            self.preview.set_draw_func(self.draw_preview)
            intro.add(self.preview)
            self.switch(intro, "enabled", "Enable touchpad controls", "Edge sliders and corner shortcuts.", values["enabled"])
            corners = Adw.PreferencesGroup(title="Corner shortcuts",
                description="Double tap a corner lightly to open its app. Each corner covers a 10% square. Physical clicks keep working normally.")
            page.add(corners)
            apps = sorted((app for app in Gio.AppInfo.get_all() if app.should_show() and app.get_id()),
                          key=lambda app: (app.get_display_name().casefold(), app.get_id()))
            self.app_ids = [""] + [app.get_id() for app in apps]
            names = ["Disabled"] + [app.get_display_name() for app in apps]
            # Disambiguate apps with identical display names.
            for index in range(1, len(names)):
                if sum(app.get_display_name() == names[index] for app in apps) > 1:
                    names[index] += " (" + self.app_ids[index] + ")"
            for corner in CORNERS:
                key = "corner_" + corner
                selected_id = values[key]
                if selected_id and selected_id not in self.app_ids:
                    self.app_ids.append(selected_id)
                    names.append("Custom binding (keep)" if selected_id == "__custom__" else selected_id + " (unavailable)")
            for corner in CORNERS:
                key = "corner_" + corner
                row = Adw.ComboRow(title=corner.replace("-", " ").title(),
                                   model=Gtk.StringList.new(names), enable_search=True)
                row.set_selected(self.app_ids.index(values[key]))
                corners.add(row)
                self.controls[key] = row
                row.connect("notify::selected", lambda *_: self.preview.queue_draw())
            calibration = Adw.PreferencesGroup(title="Edge calibration",
                description="Wider strips are easier to hit. Higher sensitivity changes more with the same slide.")
            page.add(calibration)
            for key, label, low, high in [
                ("left_width", "Left strip width (%)", 3, 16),
                ("right_width", "Right strip width (%)", 3, 16),
                ("volume_sensitivity", "Volume sensitivity", 40, 160),
                ("brightness_sensitivity", "Brightness sensitivity", 40, 160),
            ]:
                scale = Gtk.Scale.new_with_range(Gtk.Orientation.HORIZONTAL, low, high, 1)
                scale.set_size_request(190, -1)
                scale.set_digits(0)
                scale.set_draw_value(True)
                scale.set_value_pos(Gtk.PositionType.RIGHT)
                scale.set_value(values[key])
                scale.set_valign(Gtk.Align.CENTER)
                row = Adw.ActionRow(title=label)
                row.add_suffix(scale)
                calibration.add(row)
                self.controls[key] = scale
                scale.connect("value-changed", lambda *_: self.preview.queue_draw())
            motion = Adw.PreferencesGroup(title="Motion")
            page.add(motion)
            self.switch(motion, "acceleration", "Accelerate quick slides",
                "Slow slides stay precise. Reversing direction starts gently.", values["acceleration"])
            self.spin(motion, "acceleration_gain", "Maximum acceleration", 1, 3, .25, values["acceleration_gain"], 2)
            guards = Adw.PreferencesGroup(title="Accidental touches",
                description="Clicks and drags take priority. Palm rejection stays enabled.")
            page.add(guards)
            self.switch(guards, "multitouch_guard", "Keep multi-finger gestures separate",
                        "Two or more fingers use normal scrolling and gestures.", values["multitouch_guard"])
            self.spin(guards, "typing_guard_ms", "Pause after typing (ms)", 0, 1500, 50,
                      values["typing_guard_ms"], 0, "Set to 0 to turn off. No typed text is stored.")
            footer = Adw.PreferencesGroup()
            page.add(footer)
            self.status = Gtk.Label(label="Changes apply when you press Apply.", wrap=True, xalign=0)
            self.status.add_css_class("dim-label")
            footer.add(self.status)
            buttons = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=10,
                              margin_top=12, halign=Gtk.Align.END)
            reset = Gtk.Button(label="Reset values")
            reset.connect("clicked", self.reset_values)
            buttons.append(reset)
            footer.add(buttons)

        def switch(self, group, key, title, subtitle, active):
            row = Adw.ActionRow(title=title, subtitle=subtitle)
            control = Gtk.Switch(active=active, valign=Gtk.Align.CENTER)
            row.add_suffix(control)
            row.set_activatable_widget(control)
            group.add(row)
            self.controls[key] = control

        def spin(self, group, key, title, low, high, step, value, digits, subtitle=""):
            row = Adw.ActionRow(title=title, subtitle=subtitle)
            control = Gtk.SpinButton.new_with_range(low, high, step)
            control.set_digits(digits)
            control.set_value(value)
            control.set_valign(Gtk.Align.CENTER)
            row.add_suffix(control)
            group.add(row)
            self.controls[key] = control

        def values(self):
            values = {}
            for key, control in self.controls.items():
                if isinstance(control, Adw.ComboRow): values[key] = self.app_ids[control.get_selected()]
                elif isinstance(control, Gtk.Switch): values[key] = control.get_active()
                else: values[key] = control.get_value()
            values["typing_guard_ms"] = int(values["typing_guard_ms"])
            return values

        def reset_values(self, *_):
            for key, control in self.controls.items():
                if isinstance(control, Adw.ComboRow): control.set_selected(0)
                elif isinstance(control, Gtk.Switch): control.set_active(DEFAULTS[key])
                else: control.set_value(DEFAULTS[key])
            self.status.set_text("Default values selected. Press Apply to use them.")

        def apply(self, *_):
            values = self.values()
            self.apply_button.set_sensitive(False)
            self.status.set_text("Applying…")
            def finish(message):
                self.status.set_text(message)
                self.apply_button.set_sensitive(True)
            def worker():
                try:
                    apply_settings(values)
                    message = "Applied. Lift your finger, then try a slide or corner double tap."
                except Exception as error:
                    message = str(error)
                GLib.idle_add(finish, message)
            threading.Thread(target=worker, daemon=True).start()

        def draw_preview(self, area, ctx, width, height):
            pad, top, h = 34, 6, 82
            w = width - pad * 2
            left = self.controls["left_width"].get_value() / 100 if "left_width" in self.controls else .08
            right = self.controls["right_width"].get_value() / 100 if "right_width" in self.controls else .08
            color = area.get_color()
            ctx.set_source_rgba(color.red, color.green, color.blue, .075)
            ctx.rectangle(pad, top, w, h)
            ctx.fill()
            for x, size, rgb in [(pad, left*w, (.4,.7,1)), (pad+w-right*w, right*w, (.35,.8,.6))]:
                ctx.set_source_rgba(*rgb, .7)
                ctx.rectangle(x, top, size, h)
                ctx.fill()
            for corner, x, y in [("top-left", pad, top), ("top-right", pad+w-w*.1, top),
                                  ("bottom-left", pad, top+h-h*.1), ("bottom-right", pad+w-w*.1, top+h-h*.1)]:
                control = self.controls.get("corner_" + corner)
                if control and control.get_selected() != 0:
                    ctx.set_source_rgba(.95, .65, .25, .95)
                    ctx.rectangle(x, y, w*.1, h*.1)
                    ctx.fill()
            ctx.set_source_rgba(color.red, color.green, color.blue, .85)
            ctx.select_font_face("sans")
            ctx.set_font_size(12)
            for label, x in [("Brightness",pad), ("Volume",pad+w-45)]:
                ctx.move_to(x, 108)
                ctx.show_text(label)
            ctx.set_font_size(13)
            text = "Normal touchpad area"
            extents = ctx.text_extents(text)
            ctx.move_to(pad+(w-extents.width)/2, top+h/2+5)
            ctx.show_text(text)

    class Application(Adw.Application):
        def __init__(self):
            super().__init__(application_id="local.edgepad.Settings", flags=Gio.ApplicationFlags.DEFAULT_FLAGS)
        def do_activate(self):
            window = self.get_active_window() or Window(self)
            window.present()
    return Application().run([])


if __name__ == "__main__":
    if "--check" in sys.argv:
        values = load_settings()
        render_settings(values, MAIN.read_text())
        print(json.dumps(values, indent=2))
    else:
        raise SystemExit(gui())
