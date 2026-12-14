"""Run only in the isolated home and D-Bus created by tests/check-privacy."""
import os
from pathlib import Path
import runpy
import sqlite3
import subprocess
import sys
from urllib.parse import quote

import dbus
from dbus.mainloop.glib import DBusGMainLoop
from gi.repository import GLib

from x11_keys import browser_command, focused_client, wait_for


def check():
    home = Path.home()
    assert (home / "lune-private-x11-test").exists()
    assert Path(os.environ["XDG_DATA_HOME"]) == home / "data"
    data = home / "data/fcitx5"
    database = data / "lune/personal/word-pairs.sqlite3"
    DBusGMainLoop(set_as_default=True)
    bus = dbus.SessionBus()
    name = "org.fcitx.Fcitx5"
    wait_for(lambda: bus.name_has_owner(name))

    def interface(path, suffix):
        return dbus.Interface(bus.get_object(name, path), "org.fcitx.Fcitx." + suffix)

    controller = interface("/controller", "Controller1")
    frontend = interface("/org/freedesktop/portal/inputmethod", "InputMethod1")
    path, _ = frontend.CreateInputContext([("program", "test-private"), ("display", "x11:" + os.environ["DISPLAY"])])
    ctx = interface(path, "InputContext1")
    shown = []

    def receive(preedit, caret, aux, down, words, selected, layout, prev, nxt):
        shown[:] = [str(word) for _, word in words]

    ctx.connect_to_signal("UpdateClientSideUI", receive)
    caps = (1 << 39) | (1 << 6)
    ctx.SetCapability(caps)
    ctx.FocusIn()
    controller.SetCurrentIM("rime")

    def key(sym):
        commits = []
        for release in (False, True):
            events, _ = ctx.ProcessKeyEventBatch(sym, 0, 0, release, 0)
            commits.extend(str(value) for kind, value in events if kind == 0)
        return "".join(commits)

    def panel():
        controller.CurrentInputMethod()
        loop = GLib.MainContext.default()
        while loop.pending():
            loop.iteration(False)
        return list(shown)

    def type_word(spelling):
        key(0xff1b)
        for ch in spelling:
            key(ord(ch))
        return panel()

    def pick(word):
        for _ in range(20):
            words = panel()
            if word in words:
                return key(ord(str(1 + words.index(word))))
            key(0xff56)
        raise AssertionError((word, panel()))

    def phrase(middle):
        type_word("yuetangqiao")
        assert not pick("月")
        assert not pick(middle)
        assert pick("桥") == "月" + middle + "桥"

    def pair():
        ctx.Reset()
        ctx.SetSurroundingText("", 0, 0)
        type_word("jiguang")
        assert pick("极光") == "极光"
        ctx.SetSurroundingText("极光", 2, 2)
        for letter in "boluo":
            key(ord(letter))
        assert pick("菠萝") == "菠萝"
        ctx.SetSurroundingText("极光菠萝", 4, 4)
        command(settings, "flush")
        return pairs(database, "极光")

    wait_for(lambda: type_word("a"))
    key(0xff1b)
    ui = runpy.run_path(str(data / "lune/settings.py"), run_name="lune_privacy_test")
    privacy = runpy.run_path(str(data / "lune/lune_privacy.py"))
    command, pairs = privacy["command"], privacy["pairs"]
    settings = ui["Settings"]()
    app = ui["Gtk"].Application(application_id="io.github.lp86ndlb.LuneInput.PrivacyTest")
    assert app.register(None)
    window = ui["Window"](app, settings)
    assert settings.privacy and "private_apps" in window.controls and not window.changes()
    privacy_grid = window.tabs.get_nth_page(window.tabs.get_n_pages() - 1)
    toggle = privacy_grid.get_child_at(1, 0)
    for active in (True, False):
        toggle.set_active(active)
        state = controller.GetConfig(privacy["URI"])[0]
        assert (str(state["Active"]).lower() == "true") == active
    window.destroy()
    ctx.FocusOut()
    ctx.FocusIn()
    controller.SetCurrentIM("rime")

    command(settings, "clear")
    command(settings, "forget", Previous="不存在", Word="词条")
    phrase("糖")
    assert "月糖桥" in type_word("ytq")
    assert pair() == [("极光", "菠萝", 1)]
    assert type_word("nihao")
    assert str(command(settings, "on")["Active"]).lower() == "true"
    assert not panel()
    assert "月糖桥" not in type_word("ytq")
    phrase("塘")
    assert pair() == [("极光", "菠萝", 1)]
    command(settings, "off")
    assert "月糖桥" in type_word("ytq") and "月塘桥" not in panel()
    assert pair() == [("极光", "菠萝", 2)]

    settings.save({"private_apps": "unrelated, TEST-PRIVATE"})
    assert ui["Settings"]().values["private_apps"] == "unrelated, TEST-PRIVATE"
    assert "月糖桥" not in type_word("ytq")
    assert pair() == [("极光", "菠萝", 2)]
    settings.save({"private_apps": ""})
    assert "月糖桥" in type_word("ytq")
    ctx.SetCapability(caps | (1 << 36))
    assert "月糖桥" not in type_word("ytq")
    assert pair() == [("极光", "菠萝", 2)]
    ctx.SetCapability(caps)

    with sqlite3.connect(database) as db:
        for first in ("极光\tabc", "极光源"):
            db.execute("INSERT INTO pairs(previous,word,hits,reading,strength,updated) "
                       "VALUES(?, '菠萝', 2, 'bo luo', 2, 0)", (first,))
    assert len(pairs(database)) == 2
    command(settings, "forget", Previous="极光", Word="菠萝")
    assert pairs(database) == [("极光源", "菠萝", 2)]
    with sqlite3.connect(database) as db:
        assert db.execute("SELECT count(*) FROM pairs").fetchone()[0] == 1
    command(settings, "clear")
    assert not pairs(database)

    type_word("nihao")
    try:
        command(settings, "backup-clear-rime")
        raise AssertionError("Reset during composition")
    except RuntimeError as err:
        assert "当前输入" in str(err)
    key(0xff1b)
    backup = Path(str(command(settings, "backup-clear-rime")["Backup"]))
    assert backup.is_dir() and backup.name == "luna_pinyin.userdb"
    assert backup.parent.stat().st_mode & 0o777 == 0o700
    wait_for(lambda: type_word("ytq"))
    assert "月糖桥" not in panel()
    key(0xff1b)
    export = backup.parent / "test-export.txt"
    subprocess.run(["rime_dict_manager", "--export", "luna_pinyin", str(export)], cwd=backup.parent, check=True)
    content = export.read_text()
    assert "月糖橋" in content and "月塘橋" not in content, content
    assert pair() == [("极光", "菠萝", 1)]
    command(settings, "clear")
    assert not pairs(database)
    ctx.FocusOut()
    ctx.DestroyIC()
    print("Private sessions, native dictionary, app exclusions and personal history passed.")

    if "--edge" in sys.argv:
        page = home / "test.html"
        page.write_text("""<!doctype html><meta charset="utf-8"><title>LunePrivate/</title>
<input id="field" autofocus><script>
field.oninput = () => document.title = "LunePrivate/" + encodeURIComponent(field.value) + "/";
document.onkeydown = e => { if (e.key === "F2") {field.blur();field.focus();} };
</script>""")
        cmd = browser_command(page, home / "edge")
        assert "edge" in cmd[0]
        for private in (True, False):
            args = [cmd[0], *(["--inprivate"] if private else []), "--new-window", page.as_uri(), *cmd[2:]]
            with focused_client(args, "LunePrivate/", controller) as (press, title):
                assert ("[InPrivate]" in title()) == private
                for raw, expected in (("jiqi", "机器"), ("xuexi", "机器学习")):
                    press(*raw)
                    GLib.usleep(300000)
                    press("space")
                    wait_for(lambda: quote(expected) + "/" in title())
                    GLib.usleep(300000)
                command(settings, "flush")
                assert bool(pairs(database, "机器")) != private
        print("Edge InPrivate suppressed learning. Ordinary Edge retained learning.")


if __name__ == "__main__":
    check()
