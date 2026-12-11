"""Regression checks for page-tail single characters in a real Rime session."""
from pathlib import Path
import subprocess
import sys


def check(type_word, key, panel):
    first = type_word("jsj")
    assert len(first) == 9 and all(len(word) > 1 for word in first[:6]), first
    assert "就" in first[-3:] and all(len(word) == 1 for word in first[-3:]), first
    seen = set(first)
    for _ in range(3):
        key(0xff56)  # Page Down
        page = panel()
        assert len(page) == 9 and all(len(word) == 1 for word in page[-3:]), page
        assert len(set(page)) == len(page) and not seen.intersection(page), page
        seen.update(page)
    for _ in range(3):
        key(0xff55)
    assert panel() == first

    assert key(ord(str(first.index("就") + 1))) == []
    remainder = panel()
    assert "说" in remainder[-3:], remainder
    assert key(ord(str(remainder.index("说") + 1))) == []
    remainder = panel()
    assert "就" in remainder, remainder
    assert key(ord(str(remainder.index("就") + 1))) == ["就说就"]
    assert "就说就" in type_word("jiushuojiu")
    key(0xff1b)


def verify_counts(directory):
    target = directory / "single-character-export.txt"
    subprocess.run(["rime_dict_manager", "--export", "luna_pinyin", str(target)], cwd=directory, check=True)
    entries = [row.split("\t") for row in target.read_text().splitlines() if row.startswith("就說就\t")]
    assert entries == [["就說就", "jiu shuo jiu", "1"]], entries


if __name__ == "__main__":
    verify_counts(Path(sys.argv[1]))
