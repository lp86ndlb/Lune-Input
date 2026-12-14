"""End-to-end personal bigram checks. Run through tests/check-personal."""
import os
from pathlib import Path
import runpy
import sqlite3
import sys
import time

import dbus
from dbus.mainloop.glib import DBusGMainLoop
from gi.repository import GLib
import yaml


def wait(predicate, limit=20):
    until = time.monotonic() + limit
    while time.monotonic() < until:
        result = predicate()
        if result:
            return result
        time.sleep(.05)
    raise AssertionError(f"Timed out waiting for {predicate}")


def main(phase):
    DBusGMainLoop(set_as_default=True)
    data = Path(os.environ["XDG_DATA_HOME"]) / "fcitx5"
    database = data / "lune/personal/word-pairs.sqlite3"
    bus = dbus.SessionBus()
    name = "org.fcitx.Fcitx5"
    wait(lambda: bus.name_has_owner(name))

    def interface(path, suffix):
        return dbus.Interface(bus.get_object(name, path), "org.fcitx.Fcitx." + suffix)
    controller = interface("/controller", "Controller1")
    im = interface("/org/freedesktop/portal/inputmethod", "InputMethod1")
    path, _ = im.CreateInputContext([("program", "lune-pairs-test"), ("display", "x11:" + os.environ["DISPLAY"])])
    ctx = interface(path, "InputContext1")
    visible = []

    def display(preedit, cursor, aux, down, candidates, selected, layout, prev, nxt):
        visible[:] = [str(word) for _, word in candidates]
    ctx.connect_to_signal("UpdateClientSideUI", display)
    cap = (1 << 39) | (1 << 6)
    ctx.SetCapability(cap)
    ctx.FocusIn()
    controller.SetCurrentIM("rime")
    def key(sym):
        if isinstance(sym, str):
            sym = ord(sym)
        commits = []
        for release in (False, True):
            events, _ = ctx.ProcessKeyEventBatch(sym, 0, 0, release, 0)
            commits.extend(str(v) for kind, v in events if kind == 0)
        return "".join(commits)

    def panel():
        controller.CurrentInputMethod()
        loop = GLib.MainContext.default()
        while loop.pending():
            loop.iteration(False)
        return list(visible)

    def enter(raw):
        for ch in raw:
            key(ch)
        return panel()

    def pick(raw, word):
        words = enter(raw)
        for _ in range(10):
            if word in words:
                assert key(str(1 + words.index(word))) == word, (raw, word, words)
                return
            key(0xff56)
            words = panel()
        raise AssertionError((raw, word, words))

    def previous(token="极光", raw="jiguang"):
        key(0xff1b)
        ctx.Reset()
        ctx.SetSurroundingText("", 0, 0)
        pick(raw, token)
        assert not panel()
        ctx.SetSurroundingText(token, len(token), len(token))

    def after_previous():
        previous()
        return enter("bo")

    def rows():
        if not database.exists():
            return []
        with sqlite3.connect(f"file:{database}?mode=ro", uri=True) as db:
            return list(db.execute("SELECT previous,word,reading,hits FROM pairs WHERE previous='极光' ORDER BY previous,word"))

    def stat(prev, word):
        with sqlite3.connect(f"file:{database}?mode=ro", uri=True) as db:
            return db.execute("SELECT hits,strength,mistakes,aversion,replacements,avoid_reading FROM pairs "
                              "WHERE previous=? AND word=?", (prev, word)).fetchone()

    def edit(previous_word, prior_code, wrong, old_code, desired, new_code, mode="confirmed"):
        previous(previous_word, prior_code)
        pick(old_code, wrong)
        current = previous_word + wrong
        ctx.SetSurroundingText(current, len(current), len(current))
        if mode == "focus":
            ctx.FocusOut()
            ctx.FocusIn()
        if mode == "preedit":
            enter("abc")
            key(0xff08)
            key(0xff1b)
            return
        for _ in wrong:
            key(0xff08)  # an external text editor deletes the previous Unicode character
            current = current[:-1]
            ctx.SetSurroundingText(current, len(current), len(current))
        if mode == "move":
            key(0xff51)
            ctx.SetSurroundingText(current, len(current)-1, len(current)-1)
            key(0xff53)
            ctx.SetSurroundingText(current, len(current), len(current))
        if mode != "abandon":
            pick(new_code, desired)

    def replace_selection(span, method):
        prev, old = "项目", "其中"
        previous(prev, "xiangmu")
        pick("qizhong", old)
        full = prev + old
        start, end = {"whole": (2,4), "part": (3,4), "over": (1,4)}[span]
        ctx.SetSurroundingText(full, end, start)
        if method == "delete":
            key(0xffff)
            ctx.SetSurroundingText(full[:start], start, start)
        pick("qizhong", "期中")

    def set_training(on):
        settings = runpy.run_path(str(data / "lune/settings.py"), run_name="lune_pair_test_settings")
        config = settings["Settings"]()
        assert config.values["personal"] != on
        config.save({"personal": on})
        file = data / "rime/build/luna_pinyin_simp.schema.yaml"
        wait(lambda: yaml.safe_load(file.read_bytes())["lune"]["personal_learning"] == on, 40)
        assert settings["Settings"]().values["personal"] == on
        time.sleep(.2)

    wait(lambda: (key(0xff1b), enter("a"))[1])
    if phase in ("default", "learn"):
        settings = runpy.run_path(str(data / "lune/settings.py"), run_name="lune_default_settings")
        config = settings["Settings"]()
        assert not config.values["personal"] and config.values["context"]
        assert not (data / "rime/lune_preferences.yaml").exists()
        # Ordinary contextual candidates work without recording these choices.
        previous("机器", "jiqi")
        assert enter("xue")[:2] == ["学", "学习"]
        assert key("2") == "学习"
        previous()
        pick("boluo", "菠萝")
        time.sleep(.9)
    if phase == "default":
        assert not database.exists()
    elif phase == "learn":
        # Even a pre-existing model is left untouched until explicit opt-in.
        with sqlite3.connect(f"file:{database}?mode=ro", uri=True) as db:
            assert db.execute("SELECT count(*) FROM pairs").fetchone() == (1,)
            assert "mistakes" not in {row[1] for row in db.execute("PRAGMA table_info(pairs)")}
        set_training(True)
        starting = after_previous()
        assert "菠萝" not in starting[:2], starting
        key(0xff1b)
        for count in (1, 2):
            previous()
            pick("boluo", "菠萝")
            wait(lambda: rows() == [("极光", "菠萝", "bo'luo", count)])
            if count == 1:
                assert "菠萝" not in after_previous()[:2]
                key(0xff1b)
        for _ in range(3):  # viewing or dismissing suggestions must not earn feedback
            assert after_previous()[1] == "菠萝"
            key(0xff1b)
        previous()
        ctx.SetSurroundingText("其他", 2, 2)
        pick("boluo", "菠萝")
        previous()
        ctx.SetCapability(cap | (1 << 36))
        secret_words = enter("bo")
        assert not secret_words or "菠萝" not in secret_words[:2]
        if secret_words:
            key(32)
        key(0xff1b)
        ctx.SetCapability(cap)
        set_training(False)
        assert "菠萝" not in after_previous()[:2]
        key(0xff1b)
        previous()
        pick("boluo", "菠萝")
        time.sleep(.9)
        assert rows() == [("极光", "菠萝", "bo'luo", 2)], rows()
    elif phase == "restart":
        assert "菠萝" not in after_previous()[:2]
        key(0xff1b)
        set_training(True)
        wait(lambda: after_previous()[1] == "菠萝")
        # A shorter spelling and a different input method for choosing the
        # actual word still add to the same full-reading transition.
        ctx.SelectCandidate(1)
        wait(lambda: rows() == [("极光", "菠萝", "bo'luo", 3)])
        assert database.stat().st_mode & 0o077 == 0
        for _ in range(4):
            previous()
            pick("bolun", "驳论")
        wait(lambda: ("极光", "驳论", "bo'lun", 4) in rows())
        wait(lambda: after_previous()[1] == "驳论")
        assert ("极光", "菠萝", "bo'luo", 3) in rows()
        key(0xff1b)
        # Changing the continuation spelling selects the compatible learned word.
        previous()
        assert enter("boluo")[1] == "菠萝" or panel()[0] == "菠萝"
    elif phase == "feedback":
        # Strength is weighted, but hits remain actual commit counts.
        before = stat("极光", "驳论")
        wait(lambda: after_previous()[1] == "驳论")
        key("2")
        wait(lambda: stat("极光", "驳论")[0] == before[0]+1)
        assert stat("极光", "驳论")[1] > before[1] + 1.39, (before, stat("极光", "驳论"))
        before = stat("极光", "驳论")
        previous()
        pick("bolun", "驳论")
        wait(lambda: stat("极光", "驳论")[0] == before[0]+1)
        assert 1.19 < stat("极光", "驳论")[1] - before[1] <= 1.201
        assert stat("旧库", "保留")[0] == 5
        edit("明天", "mingtian", "在", "zai", "再", "zai")
        wait(lambda: stat("明天", "再") and stat("明天", "再")[4] == 1)
        old = stat("明天", "在")
        assert old[0] == 1 and old[2] == 1 and old[3] > 0 and old[5] == "zai", old
        assert stat("明天", "再")[0] == 1 and stat("明天", "再")[1] >= 1.99
        for mode in ("abandon", "preedit", "move", "focus"):
            edit("明天", "mingtian", "在", "zai", "再", "zai", mode)
        edit("明天", "mingtian", "在", "zai", "在", "zai")
        edit("明天", "mingtian", "在", "zai", "极光", "jiguang")
        # A targeted first/second choice can reflect a previous rejection; a
        # later explicit reacceptance restores its standing.
        time.sleep(1)
        assert stat("明天", "在")[2:4] == (1, 0), stat("明天", "在")
        assert stat("明天", "再")[4] == 1, stat("明天", "再")
        edit("机器人", "jiqiren", "机械臂", "jixiebi", "机械手", "jixieshou")
        wait(lambda: stat("机器人", "机械手") and stat("机器人", "机械手")[4] == 1)
        assert stat("机器人", "机械臂")[2] == 1
        replace_selection("whole", "delete")
        wait(lambda: stat("项目", "其中") and stat("项目", "其中")[2] == 1)
        replace_selection("whole", "type")
        wait(lambda: stat("项目", "其中")[2] == 2)
        replace_selection("part", "delete")
        replace_selection("over", "type")
        # Matching just the initial s is insufficient to equate shi and san.
        edit("前面", "qianmian", "是", "s", "三", "s")
        time.sleep(.85)
        assert stat("项目", "其中")[2] == 2
        assert stat("前面", "是")[2] == 0
    elif phase == "history":
        # A word always erased and corrected has no net positive support,
        # even when its short-lived avoidance has completely decayed.
        for count in range(1, 5):
            edit("雪花", "xuehua", "苹果", "pingguo", "英国", "yingguo")
            wait(lambda: stat("雪花", "苹果") and stat("雪花", "苹果")[2] == count)
            old = stat("雪花", "苹果")
            assert old[0] == count and old[1] == 0 and old[3] >= min(3, count) - .01, old
        # Filling an existing gap must not turn the missing character into a
        # standalone continuation for an entirely different sentence.
        for _ in range(2):
            key(0xff1b)
            ctx.Reset()
            ctx.SetSurroundingText("习", 0, 0)
            pick("jiqi", "机器")
            ctx.SetSurroundingText("机器习", 2, 2)
            pick("xue", "学")
            ctx.SetSurroundingText("机器学习", 3, 3)
        time.sleep(.9)
        assert stat("机器", "学") is None

        def chain(first, following, last=None):
            previous(*first)
            text = first[0]
            for word, code in following:
                pick(code, word)
                text += word
                ctx.SetSurroundingText(text, len(text), len(text))
            if last:
                pick(*last)
            else:
                return enter("bo")

        # The same two most recent words have different continuations after
        # two different first words. Choose an unambiguous synthetic pairing.
        common = [("今天", "jintian"), ("彩虹", "caihong")]
        blue = ("蓝色", "lanse")
        green = ("绿色", "lvse")
        for _ in range(3):
            chain(blue, common, ("boluo", "菠萝"))
        for _ in range(2):
            chain(green, common, ("bolun", "驳论"))
        wait(lambda: stat("彩虹", "驳论") and stat("彩虹", "驳论")[0] == 2)
        for prefix, expected in ((blue, "菠萝"), (green, "驳论")):
            words = chain(prefix, common)
            assert expected in words[:2], (prefix, words)
        # Two-word back-off for an unseen initial choice.
        assert "菠萝" in chain(("红色", "hongse"), common)[:2]
        with sqlite3.connect(database) as db:
            entries = db.execute("select previous,word,hits from pairs where previous like '彩虹%'").fetchall()
            assert len(entries) == 6, entries
            assert all("今天" not in key and "绿色" not in key and "蓝色" not in key for key, _, _ in entries)
            db.execute("UPDATE pairs SET updated=updated-86400*90 WHERE previous='雪花' AND word='苹果'")
    elif phase == "aged":
        previous("雪花", "xuehua")
        assert "苹果" not in enter("ping")[:2]
        assert stat("雪花", "苹果")[:3] == (4, 0, 4)
    else:
        assert "菠萝" not in after_previous()[:2]
        key(0xff1b)
        previous()
        pick("boluo", "菠萝")
        time.sleep(.9)
        assert sorted(rows()) == sorted([("极光", "菠萝", "bo'luo", 3), ("极光", "驳论", "bo'lun", 6)]), rows()
    print("个人相邻选词测试通过", phase)
    ctx.Reset()
    ctx.FocusOut()
    ctx.DestroyIC()


if __name__ == "__main__":
    main(sys.argv[1])
