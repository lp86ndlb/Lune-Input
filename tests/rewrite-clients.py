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
        field = fields[stage % 2]
        start, end = field.get_selection_bounds() or (field.get_position(), field.get_position())
        window.set_title(f"LuneRewrite/{stage}/{quote(field.get_text())}/{start}-{end}/")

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
        field.connect("notify::cursor-position", report)
        field.connect("notify::selection-bound", report)
        field.connect("key-press-event", key)
    window.connect("destroy", Gtk.main_quit)
    window.show_all()
    GLib.idle_add(advance)
    Gtk.main()


def browser_form(home):
    page = home / "rewrite.html"
    page.write_text("""<!doctype html><meta charset="utf-8"><input><textarea></textarea><script>
let stage = -1, field, timer;
function report() {
  document.title = "LuneRewrite/" + stage + "/" + encodeURIComponent(field.value) + "/" +
                   field.selectionStart + "-" + field.selectionEnd + "/";
}
document.addEventListener("selectionchange", report);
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

        def choice(code, button="space", prefix=None):
            before = value()
            if prefix is None:
                prefix = before
            press(*code)
            time.sleep(.24)
            press(button)

            def committed():
                text = value()
                if not text or text == before or not text.startswith(prefix):
                    return ""
                changed = text[len(prefix):]
                return changed if all(0x3400 <= ord(char) <= 0x9fff for char in changed) else ""

            return wait_for(committed, 4)

        def counts(word):
            if not database.exists():
                return (0, 0)
            with sqlite3.connect(database.as_uri() + "?mode=ro", uri=True) as connection:
                return connection.execute("select hits,mistakes from pairs where previous=? and word=?",
                                          (previous, word)).fetchone() or (0, 0)

        scenarios = ("correct-commit", "edit-preedit", "same-text-other-field", "whole-selection", "partial-selection")
        # Learning a correction changes the next ranking for the same pair.
        # Give each scenario its own predecessor to keep its baseline independent.
        for scenario, (previous, previous_code) in zip(scenarios, prefixes, strict=True):
            if stage:
                press("F8")
            wait_for(lambda: value() == "")
            prefix_text = choice(previous_code)
            assert prefix_text == previous, (label, previous_code, prefix_text)
            selecting = scenario in ("whole-selection", "partial-selection")
            code = "qizhong" if selecting else "zai"
            old = choice(code)
            assert len(old) == (2 if selecting else 1), (label, code, old)
            time.sleep(.95)  # Let the actual idle worker persist this selection.
            hits, mistakes = counts(old)
            assert hits > 0, (label, previous, old)
            prefix = None
            if selecting:
                size = 2 if scenario == "whole-selection" else 1
                prefix = (previous + old)[:-size]
                press(*(["Left"] * size), shift=True)
                wait_for(lambda: f"/{len(prefix)}-{len(previous + old)}/" in title())
                time.sleep(.18)  # Give the accessibility service time to report the selection.
            elif scenario == "edit-preedit":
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
            expect_revision = scenario in ("correct-commit", "whole-selection")
            new = choice(code, "2" if expect_revision or selecting else "5", prefix)
            assert new != old, (label, scenario, old, new)
            if expect_revision:
                wait_for(lambda: counts(old)[1] > mistakes, 5)
            else:
                time.sleep(1.15)
            assert counts(old)[1] - mistakes == int(expect_revision), (label, scenario, old, new)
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
        browser_cases = (("明天", "mingtian"), ("昨天", "zuotian"), ("春天", "chuntian"),
                         ("明年", "mingnian"), ("去年", "qunian"))
        gtk_cases = (("今天", "jintian"), ("夏天", "xiatian"), ("冬天", "dongtian"),
                     ("今年", "jinnian"), ("明白", "mingbai"))
        exercise("Browser", browser_form(home), browser_cases, controller, database)
        exercise("GTK", [sys.executable, __file__, "--gtk-widget"], gtk_cases, controller, database)
