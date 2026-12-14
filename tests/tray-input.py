"""Exercise Shift and the real D-Bus tray on the display from tests/check-input --tray."""
import os
from pathlib import Path
import time

import dbus
import dbus.service
from dbus.mainloop.glib import DBusGMainLoop
import gi

gi.require_version("Gtk", "3.0")
from gi.repository import GLib, Gtk


class Watcher(dbus.service.Object):
    """Stand in for GNOME Shell on Xvfb. Fcitx still renders the actual status item."""
    def __init__(self, bus):
        self.item = None
        name = dbus.service.BusName("org.kde.StatusNotifierWatcher", bus=bus)
        super().__init__(name, "/StatusNotifierWatcher")

    @dbus.service.method("org.kde.StatusNotifierWatcher", in_signature="s", out_signature="")
    def RegisterStatusNotifierItem(self, name):
        self.item = str(name)


def wait(check):
    loop = GLib.MainContext.default()
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        while loop.pending():
            loop.iteration(False)
        if check():
            return
        time.sleep(.025)
    raise AssertionError("Timed out waiting for Fcitx tray")


def check():
    assert (Path.home() / "lune-private-x11-test").is_file()
    DBusGMainLoop(set_as_default=True)
    bus = dbus.SessionBus()
    tray = Watcher(bus)
    name = "org.fcitx.Fcitx5"
    wait(lambda: bus.name_has_owner(name) and tray.item)
    item = bus.get_object(tray.item, "/StatusNotifierItem")
    properties = dbus.Interface(item, "org.freedesktop.DBus.Properties")

    def interface(path, suffix):
        return dbus.Interface(bus.get_object(name, path), "org.fcitx.Fcitx." + suffix)

    ctl = interface("/controller", "Controller1")
    im = interface("/org/freedesktop/portal/inputmethod", "InputMethod1")
    methods = {row[0]: tuple(row[3:6]) for row in ctl.AvailableInputMethods()}
    assert methods["keyboard-cn"] == ("lune-input-english", "英", "zh")
    assert methods["keyboard-us"] == ("input-keyboard", "en", "en")
    path, _ = im.CreateInputContext([("program", "lune-tray-test"), ("display", "x11:" + os.environ["DISPLAY"])])
    ctx = interface(path, "InputContext1")
    ctx.SetCapability((1 << 39) | (1 << 6))
    ctx.FocusIn()
    ctl.SetCurrentIM("rime")

    def expect(method, icon):
        wait(lambda: ctl.CurrentInputMethod() == method)
        wait(lambda: properties.Get("org.kde.StatusNotifierItem", "IconName") == icon)
        assert not properties.Get("org.kde.StatusNotifierItem", "IconPixmap")

    expect("rime", "fcitx-rime")
    for sym, code in [(0xffe1, 50), (0xffe2, 62)]:
        for method, icon in (("keyboard-cn", "lune-input-english"), ("rime", "fcitx-rime")):
            ctx.ProcessKeyEventBatch(sym, code, 0, False, 0)
            ctx.ProcessKeyEventBatch(sym, code, 1, True, 0)
            expect(method, icon)
    theme = Gtk.IconTheme.get_default()
    for size in (16, 22, 24, 32, 48):
        tile = theme.load_icon("lune-input-english", size, Gtk.IconLookupFlags.FORCE_SIZE)
        assert tile.get_width() == size == tile.get_height() and tile.get_has_alpha()
    print("Left and right Shift select the English tray icon, then restore the Rime icon.")


if __name__ == "__main__":
    check()
