"""Exercise real GTK3 selection ranges via tests/check-input --gtk-context."""
from pathlib import Path
import sys
import time
from urllib.parse import quote, unquote

import dbus

from x11_keys import focused_client, wait_for


# GTK3's native surrounding text can expose only the active selection end.
# Keep both directions, a non-BMP prefix and ordinary unselected carets.
cases = [
    ("主任", 0, 0, "ban", "space", "班主任"),
    ("替换主任", 0, 2, "ban", "space", "班主任"),
    ("替换主任", 2, 0, "ban", "space", "班主任"),
    ("😀替换主任", 1, 3, "ban", "space", "😀班主任"),
    ("😀替换主任", 3, 1, "ban", "space", "😀班主任"),
    ("请门关上", 1, 1, "ba", "space", "请把门关上"),
    ("请替换门关上", 1, 3, "ba", "space", "请把门关上"),
    ("明天替换说", 4, 2, "zai", "space", "明天再说"),
    ("电路", 2, 2, "ban", "2", "电路板"),
]


def widget():
    import gi
    gi.require_version("Gtk", "3.0")
    gi.require_version("Gdk", "3.0")
    from gi.repository import Gdk, GLib, Gtk

    window = Gtk.Window()
    field = Gtk.Entry()
    window.add(field)
    stage = -1

    def report(*_):
        bounds = field.get_selection_bounds() or (field.get_position(), field.get_position())
        window.set_title(f"LuneGtk/{stage}/{quote(field.get_text())}/{bounds[0]}-{bounds[1]}/")

    def advance():
        nonlocal stage
        stage += 1
        text, start, end, *_ = cases[stage]
        field.grab_focus()
        field.set_text(text)
        field.select_region(start, end)
        report()
        return False

    def key(_field, event):
        if event.keyval != Gdk.KEY_F8:
            return False
        advance()
        return True

    field.connect("changed", report)
    field.connect("key-press-event", key)
    window.connect("destroy", Gtk.main_quit)
    window.show_all()
    GLib.idle_add(advance)
    Gtk.main()


def exercise():
    bus = dbus.SessionBus()
    wait_for(lambda: bus.name_has_owner("org.fcitx.Fcitx5"))
    controller = dbus.Interface(bus.get_object("org.fcitx.Fcitx5", "/controller"), "org.fcitx.Fcitx.Controller1")
    with focused_client([sys.executable, __file__, "--widget"], "LuneGtk/", controller) as (press, title):
        for index, (text, start, end, code, button, expected) in enumerate(cases):
            if index:
                press("F8")
            before = f"LuneGtk/{index}/{text}/{min(start, end)}-{max(start, end)}/"
            wait_for(lambda: before in unquote(title()))
            press(*code)
            if start != end:
                time.sleep(.35)  # Allow the asynchronous selection check to finish.
            press(button)
            try:
                wait_for(lambda: f"LuneGtk/{index}/{expected}/" in unquote(title()), 4)
            except AssertionError as exc:
                raise AssertionError((index, text, code, expected, unquote(title()))) from exc
    print("GTK3 真实按键验证通过，覆盖句中插入、正反向选区、表情和句尾。")


if __name__ == "__main__":
    assert (Path.home() / "lune-private-x11-test").is_file()
    if sys.argv[1:] == ["--widget"]:
        widget()
    else:
        exercise()
