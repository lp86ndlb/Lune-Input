"""Input, navigation and selection checks. Run via tests/check-input."""
import os
from pathlib import Path
import runpy
import time

import dbus
from dbus.mainloop.glib import DBusGMainLoop
from gi.repository import GLib


def check():
    DBusGMainLoop(set_as_default=True)
    bus = dbus.SessionBus()
    name = "org.fcitx.Fcitx5"
    deadline = time.monotonic() + 20
    while not bus.name_has_owner(name):
        assert time.monotonic() < deadline, "Fcitx startup timed out"
        time.sleep(.1)

    def interface(path, suffix):
        return dbus.Interface(bus.get_object(name, path), "org.fcitx.Fcitx." + suffix)

    controller = interface("/controller", "Controller1")
    im = interface("/org/freedesktop/portal/inputmethod", "InputMethod1")
    path, _ = im.CreateInputContext([("program", "lune-test"), ("display", "x11:" + os.environ["DISPLAY"])])
    ctx = interface(path, "InputContext1")
    candidates = []
    preedit_text, caret, highlighted = "", -1, -1

    def receive(preedit, cursor, aux, down, words, selected, layout, prev, nxt):
        nonlocal preedit_text, caret, highlighted
        preedit_text = "".join(str(text) for text, _ in preedit)
        caret, highlighted = int(cursor), int(selected)
        candidates[:] = [str(word) for _, word in words]

    ctx.connect_to_signal("UpdateClientSideUI", receive)
    panel_cap = 1 << 39
    surrounding_cap = 1 << 6
    ctx.SetCapability(panel_cap | surrounding_cap)
    ctx.FocusIn()
    controller.SetCurrentIM("rime")

    def key(sym, code=0):
        commits = []
        for release in (False, True):
            shift = 1 if release and sym in (0xffe1, 0xffe2) else 0
            events, _ = ctx.ProcessKeyEventBatch(sym, code, shift, release, 0)
            commits.extend(str(value) for kind, value in events if kind == 0)
        return commits

    def panel():
        controller.CurrentInputMethod()  # round-trip after the update
        loop = GLib.MainContext.default()
        while loop.pending():
            loop.iteration(False)
        return list(candidates)

    def type_word(word):
        key(0xff1b)
        for char in word:
            key(ord(char))
        return panel()

    def apply_controls(changes):
        ctx.Reset()
        window = ui["Window"](app, ui["Settings"]())
        for name, value in changes.items():
            widget = window.controls[name]
            assert widget.get_sensitive() and widget.get_active() != value, name
            widget.set_active(value)
        window.apply_button.clicked()
        assert not window.changes(), window.status.get_text()
        window.destroy()

    def wait_for(predicate):
        deadline = time.monotonic() + 45
        while not predicate():
            assert time.monotonic() < deadline, "Rime did not apply the settings"
            time.sleep(.1)

    def test_punctuation():
        key(0xff1b)
        assert key(ord("/")) == ["/"] and key(ord("\\")) == ["、"]
        for raw, symbol, output in (("tai", "/", "/"), ("nihao", "\\", "、")):
            first = type_word(raw)[0]
            assert "".join(key(ord(symbol))) == first + output
        window = ui["Window"](app, ui["Settings"]())
        window.controls["slash"].set_active_id("menu")
        window.controls["backslash"].set_active_id("\\")
        window.apply_button.clicked()
        window.destroy()
        wait_for(lambda: key(ord("\\")) == ["\\"])
        key(ord("/"))
        assert [word.split()[0] for word in panel()[:2]] == ["、", "/"]
        key(0xff1b)
        saved = ui["Settings"]()
        assert saved.values["slash"] == "menu" and saved.values["backslash"] == "\\"
        saved.save({"slash": "\\", "backslash": "/"})
        wait_for(lambda: key(ord("/")) == ["\\"])
        assert key(ord("\\")) == ["/"]
        saved.save({"slash": "/", "backslash": "、"})
        wait_for(lambda: key(ord("\\")) == ["、"])
        assert key(ord("/")) == ["/"]

        def plain_key(ch, modifiers=0):
            events, handled = ctx.ProcessKeyEventBatch(ord(ch), 0, modifiers, False, 0)
            ctx.ProcessKeyEventBatch(ord(ch), 0, modifiers, True, 0)
            return [str(v) for k, v in events if k == 0], handled

        assert saved.values["english_slash"] == saved.values["english_backslash"] == "Original"
        key(0xffe1, 50)
        assert str(controller.CurrentInputMethod()).startswith("keyboard-")
        try:
            for sym in ("/", "\\"):
                commits, handled = plain_key(sym)
                assert not handled or commits == [sym]
            window = ui["Window"](app, ui["Settings"]())
            window.controls["english_slash"].set_active_id("Comma")
            window.controls["english_backslash"].set_active_id("Reverse")
            window.apply_button.clicked()
            assert not window.changes(), window.status.get_text()
            window.destroy()
            assert ui["Settings"]().values["english_slash"] == "Comma"
            assert plain_key("/")[0] == ["、"] and plain_key("\\")[0] == ["/"]
            for modifier in (1, 4, 8, 64):
                assert "、" not in plain_key("/", modifier)[0]
            key(0xffe2, 62)
            assert str(controller.CurrentInputMethod()) == "rime"
            assert plain_key("/")[0] == ["/"] and plain_key("\\")[0] == ["、"]
            controller.SetCurrentIM("keyboard-cn")  # explicitly selecting another IM
            commits, handled = plain_key("/")
            assert not handled or commits == ["/"]
        finally:
            controller.SetCurrentIM("rime")
            saved.save({"english_slash": "Original", "english_backslash": "Original"})

    def test_arrows():
        left, right = 0xff51, 0xff53

        def move(sym, prefix):
            key(sym)
            assert panel() and highlighted == 0
            assert preedit_text.encode()[:caret].decode() == prefix, (preedit_text, caret, prefix)

        assert type_word("shang") and caret == 5
        move(right, "shang")
        move(left, "")
        move(left, "")
        move(right, "s")
        for spelling, fa_start, ru_start in (("shurufa", "shu'ru", "shu"),
                                             ("shu'ru'fa", "shu'ru'", "shu'")):
            assert type_word(spelling)[0] == "输入法"
            move(left, fa_start)
            move(left, ru_start)
            move(right, "shu'r")
            move(left, ru_start)
            move(left, "")
            move(right, "s")

        # Literal table prefixes and native phrases can represent the same
        # simplified text. The winner should retain native syllable stops.
        for raw, expected, prefix in (("jiqirenx", "机器人学", "ji'qi'ren"),
                                      ("womenkey", "我们可以", "wo'men'ke"),
                                      ("xishujuz", "稀疏矩阵", "xi'shu'ju")):
            assert type_word(raw)[0] == expected
            move(left, prefix)
            move(left, prefix.rsplit("'", 1)[0])

        assert type_word("xi'en")
        move(0xff96, "xi'")  # KP_Left
        move(0xff98, "xi'e")  # KP_Right
        key(0xff08)  # BackSpace
        key(ord("a"))
        key(0xff57)  # End
        assert panel()[0] == "西安" and preedit_text == "xi'an"

        words = type_word("nihaoma")
        ctx.SelectCandidate(words.index("你"))
        move(left, "你hao")
        move(left, "你")
        move(left, "你")
        move(right, "你h")
        ctx.Reset()

        # The installed GTK switch must survive reopening and change real key events.
        for enabled in (True, False):
            apply_controls({"candidate_arrows": enabled})
            deadline = time.monotonic() + 30
            while time.monotonic() < deadline:
                type_word("shang")
                key(right)
                if panel() and (caret, highlighted) == (5, int(enabled)):
                    break
                time.sleep(.1)
            else:
                raise AssertionError((enabled, caret, highlighted, candidates))
            assert ui["Settings"]().values["candidate_arrows"] == enabled
            if enabled:
                key(left)
                assert panel() and (caret, highlighted) == (5, 0)
                move(left, "")
                move(right, "s")
                words = type_word("shang")
                key(right)
                assert key(32) == [words[1]]
        key(0xff1b)
        for arrow in (left, right):
            _, handled = ctx.ProcessKeyEventBatch(arrow, 0, 0, False, 0)
            ctx.ProcessKeyEventBatch(arrow, 0, 0, True, 0)
            assert not handled

    def test_edit_and_neighbors():
        left = 0xff51

        def neighbors(raw):
            return [entry.replace(" ", "") for entry in type_word(raw)]

        def edit(raw):
            type_word(raw)
            key(left)
            key(left)
            return panel()

        def click_second(expected):
            commits = []
            match = ctx.connect_to_signal("CommitString", lambda value: commits.append(str(value)))
            ctx.SelectCandidate(1)
            assert not panel()
            match.remove()
            assert commits == [expected], commits

        # The normal pronunciation and the user's raw keystrokes are preserved.
        for raw, word in (("daxian", "发现"), ("wodaxian", "我发现"), ("wogaxian", "我发现"),
                          ("wgaxian", "我发现"), ("wo'da'xian", "我发现"),
                          ("wodaxianle", "我发现了"), ("woyijingdaxian", "我已经发现"),
                          ("shuruda", "输入法"), ("shuruga", "输入法"), ("mingtiam", "明天")):
            words = neighbors(raw)
            assert words[1:2] == [word + "〔邻键〕"] and word not in words, (raw, words)
            assert preedit_text.replace("'", "") == raw.replace("'", ""), (raw, preedit_text)
            if raw == "daxian":
                assert words[0] == "大仙", words
        click_second("明天")
        assert neighbors("wogaxian")[1] == "我发现〔邻键〕"
        assert key(ord("2")) == ["我发现"] and not panel()
        for raw in ("wofaxian", "faxian", "fadian", "dangan", "fangda", "fangfa", "wofadian",
                    "nihaoshijie", "zhongguoi", "hello", "python", "linuxxitong", "wo'daxi'an"):
            assert not any("〔邻键〕" in item for item in type_word(raw)), (raw, candidates)

        words = edit("wfaxian")
        assert words[:2] == ["我", "我发现"] and caret == 1, (words, caret)
        assert key(ord("1")) == [] and panel()[0] == "发现"
        assert key(32) == ["我发现"]
        for raw, expected in (("wfaxian", "我发现"), ("wo'fa'xian", "我发现"),
                              ("shurufa", "输入法"), ("nihaoma", "你好吗")):
            words = edit(raw)
            assert words[1] == expected and words.count(expected) == 1, (raw, words)
            assert key(ord("2")) == [expected] and not panel()
        edit("wofaxian")
        key(0xff08)  # BackSpace leaves w|faxian
        assert panel()[:2] == ["我", "我发现"]
        click_second("我发现")
        edit("wfaxian")
        key(0xffff)  # Delete changes only the suffix. Discard the stale preview.
        assert "我发现" not in panel()
        key(ord("f"))
        assert panel()[1] == "我发现"
        assert key(ord("2")) == ["我发现"] and not panel()
        edit("wfaxian")
        key(ord("1"))
        key(left)
        assert panel()[1] == "发现"
        assert key(ord("2")) == ["我发现"] and not panel()
        edit("wofaxian")
        for sym in (0xff08, 0xff08, ord("n"), ord("i")):
            key(sym)
        assert panel()[1] == "你发现"
        assert key(ord("2")) == ["你发现"] and not panel()
        # The prefix may already have suggested the same text as the whole.
        type_word("wfaxian")
        key(0xff50)  # Home
        for _ in range(4):
            key(0xff53)
        assert panel()[0] == "我发现" and candidates.count("我发现") == 1
        assert key(ord("1")) == ["我发现"] and not panel()
        assert "合理咯" not in edit("hello")
        assert type_word("gangtibian")[1] == "刚体变换"
        ctx.Reset()

        apply_controls({"neighbor": False})
        wait_for(lambda: len(neighbors("wogaxian")) > 1 and "邻键" not in candidates[1])
        assert edit("wfaxian")[1] == "我发现"
        assert "〔纠错〕" in type_word("hsang")[1]
        apply_controls({"neighbor": True, "edit_phrase": False})
        wait_for(lambda: "我发现〔邻键〕" in neighbors("wogaxian"))
        assert "我发现" not in edit("wfaxian")
        apply_controls({"edit_phrase": True})
        wait_for(lambda: edit("wfaxian")[1:2] == ["我发现"])
        ctx.Reset()

    def test_suggestions():
        for raw, symbols in (("sheshidu", ["℃"]), ("she'shi'du", ["℃"]), ("du", ["°"]),
                             ("pi", ["π"]), ("omega", ["ω", "Ω"]), ("oumu", ["Ω"])):
            words = type_word(raw)
            assert words[1:1+len(symbols)] == symbols, (raw, words)
            assert len(words) == len(set(words))
        assert "π" not in type_word("pijiu")
        type_word("sheshidu")
        assert key(ord("2")) == ["℃"]
        type_word("omega")
        mouse_commits = []
        match = ctx.connect_to_signal("CommitString", lambda value: mouse_commits.append(str(value)))
        ctx.SelectCandidate(2)
        panel()
        match.remove()
        assert mouse_commits == ["Ω"], mouse_commits

        def contextual(raw, left, right):
            ctx.SetSurroundingText(left + right, len(left), len(left))
            return type_word(raw)

        ordinary_ba = contextual("ba", "", "")
        for raw, left, right, desired in (
            ("ba", "太小了", "", "吧"), ("ba", "我们走", "", "吧"),
            ("ba", "请", "门关上", "把"), ("ba", "我想", "这个", "把"),
            ("ba", "", "文件", "把"), ("ba", "一", "椅子", "把"),
            ("zai", "明天", "说", "再"), ("zai", "我住", "北京", "在"),
            ("zuo", "写", "业", "作"), ("zuo", "一起", "饭", "做"),
            ("de", "跑", "快", "得"), ("de", "我", "电脑", "的"),
        ):
            assert contextual(raw, left, right)[0] == desired, (left, raw, right, candidates)
        assert contextual("ba", "请。", "") == ordinary_ba

        # Pasted quantities and separate commits provide the same time unit.
        for previous in ("十分", "三十七分", "半分", "5分", "一秒"):
            assert contextual("zhong", previous, "")[0] == "钟", (previous, candidates)
            assert "钟" in contextual("zh", previous, "")[:2], (previous, candidates)
        assert contextual("zhongyao", "十分", "")[0] == "重要"
        assert contextual("zhongguo", "十分", "")[0] == "中国"
        assert "钟" not in contextual("zh", "充分", "")[:2]

        for raw, previous, continuation, expected in (
            ("jiqi", "机器", "xue", "学习"), ("tianqi", "天气", "qing", "晴朗"),
        ):
            ctx.SetSurroundingText("", 0, 0)
            before = type_word(raw)
            assert key(ord(str(before.index(previous) + 1))) == [previous]
            assert not panel()
            ctx.SetSurroundingText(previous, len(previous), len(previous))
            for letter in continuation:
                key(ord(letter))
            assert panel()[1] == expected, (previous, continuation, candidates)
            assert key(ord("2")) == [expected]

        def ban(text, cursor, anchor=None):
            ctx.SetSurroundingText(text, cursor, cursor if anchor is None else anchor)
            return type_word("ban")

        plain = ban("", 0)
        for text, cursor, anchor, expected in (("电路", 2, 2, "板"), ("主任", 0, 0, "班"),
                                               ("😀电路替换", 5, 3, "板"), ("替换主任", 0, 2, "班")):
            words = ban(text, cursor, anchor)
            order = [expected, plain[0]] if text.endswith("主任") else [plain[0], expected]
            assert words[:2] == order and len(set(words)) == 9, (text, words)
        for raw, left, right, expected in (
            ("jian", "", "查", "检"), ("jian", "", "康", "健"), ("jian", "", "议", "建"),
            ("shouyan", "", "标定", "手眼"), ("cheng", "矩阵", "积", "乘"),
            ("xiao", "", "率", "效"), ("wan", "", "上", "晚"),
        ):
            words = contextual(raw, left, right)
            assert words[0] == expected, (raw, right, words)
        assert contextual("ban", "", "。主任") == plain
        assert contextual("ban", "", " 主任") == plain
        assert contextual("ban", "", "A主任") == plain
        assert "太小了吧" not in contextual("taixiaol", "", "吧")[:2]
        assert contextual("taixiaoleba", "", "吧")[0] == "太小了吧"
        assert ban("电路。", 3) == plain
        assert ban("电路", 99) == plain  # invalidates a previously reported cursor
        for caps in (panel_cap, panel_cap | surrounding_cap | (1 << 36),
                     panel_cap | surrounding_cap | (1 << 3)):
            ctx.SetCapability(caps)
            words = ban("电路", 2)
            assert not words or words == plain, (caps, words)
        ctx.SetCapability(panel_cap | surrounding_cap)
        ctx.SetSurroundingText("", 0, 0)

        initial = ui["Settings"]().values
        assert initial["symbols"] and initial["context"] and not initial["personal"]
        assert {k for k in ui["FUZZY"] if initial[k]} == {"en / eng", "in / ing"}
        from fuzzy_umlaut import check as check_umlaut
        check_umlaut(ui, apply_controls, wait_for, type_word, key, contextual)
        apply_controls({"symbols": False, "c / ch": True, "en / eng": False})
        wait_for(lambda: "火车" in type_word("huoce") and "℃" not in type_word("sheshidu"))
        saved = ui["Settings"]().values
        assert {k for k in ui["FUZZY"] if saved[k]} == {"c / ch", "in / ing"}
        assert "丰收" not in type_word("fenshou") and "姓名" in type_word("xinming")
        assert "上班" not in type_word("sangban") and "知识" not in type_word("zishi")
        assert ban("电路", 2)[1] == "板"

        apply_controls({"context": False, "symbols": True, "s / sh": True, "c / ch": False,
                        "en / eng": True})
        wait_for(lambda: "上班" in type_word("sangban") and "℃" in type_word("sheshidu"))
        assert not ui["Settings"]().values["context"]
        assert contextual("ba", "请", "门关上") == ordinary_ba
        assert ban("电路", 2) == plain and "火车" not in type_word("huoce")
        assert ban("主任", 0) == plain
        assert "丰收" in type_word("fenshou")
        apply_controls({"context": True, "s / sh": False})
        wait_for(lambda: len(ban("电路", 2)) > 1 and panel()[1] == "板")
        assert ui["Settings"]().values == initial
        assert key(ord("2")) == ["板"]
        ctx.SetSurroundingText("", 0, 0)

    try:
        deadline = time.monotonic() + 30
        while not type_word("w"):
            assert time.monotonic() < deadline, "Rime did not return candidates"
            time.sleep(.12)
        assert type_word("key")[0] == "可以"
        assert len(type_word("shi")) == 9
        settings_path = Path(os.environ["XDG_DATA_HOME"]) / "fcitx5/lune/settings.py"
        ui = runpy.run_path(str(settings_path), run_name="lune_test_settings")
        app = ui["Gtk"].Application(application_id="io.github.lp86ndlb.LuneInput.KeyTest")
        assert app.register(None)
        test_punctuation()
        test_arrows()
        test_suggestions()
        test_edit_and_neighbors()
        repairs = {
            "hsang": "shang", "shnag": "shang",
            "hsangban": "shangban", "shnagban": "shangban",
            "woquhsangban": "woqushangban", "woqushnag": "woqushang",
            "wo'qu'hsang'ban": "wo'qu'shang'ban",
            "qiing": "qing", "qiiing": "qing", "qiingwen": "qingwen",
            "qiing'wen": "qing'wen", "jinnnian": "jinnian",
            "zhongguorenmiinyinhang": "zhongguorenminyinhang",
        }
        assert "请" in type_word("qing") and "请问" in type_word("qingwen")
        for typo, corrected in repairs.items():
            for mouse in (False, True):
                expected = type_word(corrected)
                words = type_word(typo)
                assert words[1].replace(" ", "") == corrected + "〔纠错〕", (typo, words)
                if mouse:
                    ctx.SelectCandidate(1)
                else:
                    assert key(ord("2")) == []
                assert panel() == expected, (typo, corrected, panel())
                assert key(32) == [expected[0]]
        for unchanged in ("shang", "qing", "jinnian", "zhongguo", "mama", "naan",
                          "hello", "bidding", "qqqun", "linuxxitong", "qiingweenn",
                          "woqushangban", "wo'qu'shang'ban", "hsangshnag", "align", "adore", "alumni",
                          "zhengzeh", "shangzhengzeh"):
            assert all("纠错" not in word for word in type_word(unchanged)), unchanged
        for shift, code in ((0xffe1, 50), (0xffe2, 62)):
            assert type_word("hello")
            assert key(shift, code) == ["hello"]
            assert controller.CurrentInputMethod() == "keyboard-cn"
            assert key(shift, code) == [] and controller.CurrentInputMethod() == "rime"
        from single_chars import check as check_single_chars
        check_single_chars(type_word, key, panel)
        from typed_words import check as check_typed_words
        check_typed_words(type_word, key, panel, lambda: preedit_text)
        print("符号候选、双侧上下文、模糊音开关、拼音光标、Shift、邻键与拼写纠错、整句编辑及点选通过。")
    finally:
        ctx.FocusOut()
        ctx.DestroyIC()


if __name__ == "__main__":
    check()
