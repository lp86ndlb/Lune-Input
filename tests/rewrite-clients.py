"""Verify feedback from real, committed characters in a browser and a native GTK entry."""
import os
from pathlib import Path
import re
import sqlite3
import subprocess
import sys
import time
from urllib.parse import quote, unquote

import dbus

from x11_keys import browser_command, focused_client, wait_for


def gtk_window():
    import gi
    gi.require_version("Gtk", "3.0")
    gi.require_version("Gdk", "3.0")
    from gi.repository import Gdk, GLib, Gtk
    window = Gtk.Window()
    box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL)
    window.add(box)
    fields = [Gtk.Entry(), Gtk.Entry()]
    stage = -1

    def report(*_):
        window.set_title(f"LuneRewrite/{stage}/{quote(fields[stage % 2].get_text())}/")

    def advance():
        nonlocal stage
        previous = fields[stage % 2].get_text()
        stage += 1
        field = fields[stage % 2]
        field.grab_focus()
        field.set_text(previous if stage == 3 else "")
        field.set_position(-1)
        report()
        return False

    def changed(field):
        report()
        value = field.get_text()
        if stage == 2 and len(value) == 3:
            def switch_field():
                if stage == 2 and fields[0].get_text() == value:
                    advance()
                return False
            GLib.timeout_add(1700, switch_field)

    def key(field, event):
        if event.keyval == Gdk.KEY_F8:
            advance()
            return True
        return False

    for field in fields:
        box.pack_start(field, False, False, 0)
        field.connect("changed", changed)
        field.connect("key-press-event", key)
    window.connect("destroy", Gtk.main_quit)
    window.show_all()
    GLib.idle_add(advance)
    Gtk.main()


def browser_form(home):
    page = home / "rewrite.html"
    page.write_text("""<!doctype html><meta charset="utf-8"><input><textarea></textarea><script>
let stage = -1, field, timer;
function report() { document.title = "LuneRewrite/" + stage + "/" + encodeURIComponent(field.value) + "/"; }
function advance() {
  const previous = field ? field.value : "";
  field = document.querySelector(++stage % 2 ? "textarea" : "input");
  field.focus();
  field.value = stage === 3 ? previous : "";
  field.setSelectionRange(field.value.length, field.value.length);
  report();
}
document.addEventListener("keydown", e => {
  if (e.key === "F8") { e.preventDefault(); advance(); }
  if (e.key === "F2") { e.preventDefault(); field.blur(); field.focus(); }
});
document.addEventListener("input", e => {
  report();
  clearTimeout(timer);
  const old = field.value;
  if (stage === 2 && !e.isComposing && old.length === 3)
    timer = setTimeout(() => { if (stage === 2 && field.value === old) advance(); }, 1700);
});
advance();
</script>""")
    return browser_command(page, home / "rewrite-browser")


def exercise(label, command, prefixes, controller, database):
    stderr = subprocess.DEVNULL if label == "Browser" else None
    with focused_client(command, "LuneRewrite/", controller, stderr) as (press, title):
        stage = 0

        def value():
            hit = re.search(f"LuneRewrite/{stage}/([^/]*)/", title())
            return unquote(hit[1]) if hit else None

        def choice(code, button="space"):
            before = value()
            press(*code)
            time.sleep(.24)
            press(button)
            wait_for(lambda: value() is not None and value() != before, 4)
            after = value()
            assert after.startswith(before), (label, before, after)
            return after[len(before):]

        def counts(word):
            if not database.exists():
                return (0, 0)
            with sqlite3.connect(database.as_uri() + "?mode=ro", uri=True) as connection:
                return connection.execute("select hits,mistakes from pairs where previous=? and word=?",
                                          (previous, word)).fetchone() or (0, 0)

        scenarios = ("correct-commit", "edit-preedit", "same-text-other-field")
        # Learning a correction changes the next ranking for the same pair.
        # Give each scenario its own predecessor to keep its baseline independent.
        for scenario, (previous, previous_code) in zip(scenarios, prefixes, strict=True):
            if stage:
                press("F8")
            wait_for(lambda: value() == "")
            assert choice(previous_code) == previous
            old = choice("zai")
            assert len(old) == 1
            time.sleep(.95)  # Let the actual idle worker persist this selection.
            hits, mistakes = counts(old)
            assert hits > 0, (label, previous, old)
            if scenario == "edit-preedit":
                press(*"jiao")
                time.sleep(.15)
                press("BackSpace", "Escape")
                wait_for(lambda: value() == previous + old)
            else:
                if scenario == "same-text-other-field":
                    # The client transfers focus on its own, without a navigation key.
                    stage += 1
                    wait_for(lambda: value() == previous + old)
                press("BackSpace")
                wait_for(lambda: value() == previous)
            new = choice("zai", "2" if scenario == "correct-commit" else "5")
            assert new != old, (label, scenario, old, new)
            time.sleep(1.15)
            assert counts(old)[1] - mistakes == int(scenario == "correct-commit"), (label, scenario, old, new)
            stage += 1
            print(label, scenario, old, new, flush=True)


if __name__ == "__main__":
    home = Path.home()
    assert (home / "lune-private-x11-test").is_file()
    if sys.argv[1:] == ["--gtk-widget"]:
        gtk_window()
    else:
        bus = dbus.SessionBus()
        wait_for(lambda: bus.name_has_owner("org.fcitx.Fcitx5"))
        controller = dbus.Interface(bus.get_object("org.fcitx.Fcitx5", "/controller"), "org.fcitx.Fcitx.Controller1")
        database = Path(os.environ["XDG_DATA_HOME"]) / "fcitx5/lune/personal/word-pairs.sqlite3"
        exercise("Browser", browser_form(home), (("明天", "mingtian"), ("昨天", "zuotian"), ("春天", "chuntian")),
                 controller, database)
        exercise("GTK", [sys.executable, __file__, "--gtk-widget"], (("今天", "jintian"), ("夏天", "xiatian"),
                                                                       ("冬天", "dongtian")), controller, database)
