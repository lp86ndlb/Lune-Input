"""Real input checks with an empty private Rime user dictionary."""
from pathlib import Path
import subprocess
import sys


def check(type_word, key, panel, preedit):
    for raw, first, continuation, spelling in (
        ("taixiaol", "太小了", "太小了吧", "tai'xiao'l"),
        ("taixiaole", "太小了", "太小了吧", "tai'xiao'le"),
        ("caozuox", "操作性", "操作系统", "cao'zuo'x"),
        ("xunhuanl", "循环论", "循环利用", "xun'huan'l"),
    ):
        words = type_word(raw)
        assert words[:2] == [first, continuation] and preedit() == spelling, (raw, words, preedit())
    assert type_word("taixiaoleba")[0] == "太小了吧"
    assert type_word("caozuoxitong")[0] == "操作系统"
    assert "docker" in [word.lower() for word in type_word("docker")]

    def pick(word):
        for _ in range(20):
            words = panel()
            if word in words:
                return key(ord(str(words.index(word) + 1)))
            key(0xff56)  # Page Down
        raise AssertionError(("Missing candidate", word))

    # These abbreviated spellings also occur in the literal long-word table.
    # Both forms must increment one native dictionary entry.
    for short, full, target in (("jiqirenx", "jiqirenxue", "机器人学"),
                                ("womenkey", "womenkeyi", "我们可以"),
                                ("jiqixuex", "jiqixuexi", "机器学习")):
        for raw in (short, full):
            assert type_word(raw)[0] == target
            assert key(32) == [target]

    # These two phrases are created from separate candidates, never imported.
    for middle in ("糖", "塘"):
        type_word("yuetangqiao")
        assert pick("月") == []
        assert pick(middle) == []
        assert pick("桥") == ["月" + middle + "桥"]
    for code in ("yuetangqiao", "ytq", "yuetq", "yuetanq", "yue'tan'q"):
        words = type_word(code)
        assert "月糖桥" in words and "月塘桥" in words, (code, words)
        assert pick("月糖桥") == ["月糖桥"]
    # The final n is both a legal end of xian and the initial of nai.
    # Both letters of the learned word need to consume some of the input.
    type_word("xiannai")
    assert pick("仙") == []
    assert pick("奶") == ["仙奶"]
    for code in ("xian", "xia'n"):
        assert "仙奶" in type_word(code), code
        assert pick("仙奶") == ["仙奶"]
    # One more commit from a partially spelled lookup credits the other word.
    type_word("yuetanq")
    assert pick("月塘桥") == ["月塘桥"]


def verify_counts(directory):
    destination = directory / "test-export.txt"
    subprocess.run(["rime_dict_manager", "--export", "luna_pinyin", str(destination)], cwd=directory, check=True)
    rows = [line.split("\t") for line in destination.read_text().splitlines() if not line.startswith("#")]
    for word, code, expected in (("月糖橋", "yue tang qiao", 6), ("月塘橋", "yue tang qiao", 2),
                                 ("仙奶", "xian nai", 3), ("機器人學", "ji qi ren xue", 2),
                                 ("我們可以", "wo men ke yi", 2), ("機器學習", "ji qi xue xi", 2)):
        entries = [row[1:] for row in rows if row[0] == word]
        assert entries == [[code, str(expected)]], (word, entries)


if __name__ == "__main__":
    verify_counts(Path(sys.argv[1]))
