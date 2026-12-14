"""Enabled, disabled and competing imported dictionaries in a fresh X11 session."""
from pathlib import Path
import sys
import os
import time

from quality import Session

ROOT = Path(__file__).resolve().parents[1]


def install_packs():
    assert (Path.home() / "lune-private-x11-test").is_file()
    sys.path.insert(0, str(ROOT / "scripts"))
    from lune_lexicons import import_pack, read_packs, save_packs

    folder = Path(os.environ["XDG_DATA_HOME"]) / "fcitx5/rime"
    initial = read_packs(folder)
    packs = initial.copy()
    for label, contents in [
        ("first", "绿色\tlv se\n极光驳论\tji guang bo lun\n"),
        ("second", "蓝色\tlan se\n极光菠萝\tji guang bo luo\n"),
        ("disabled", "极光落日\tji guang luo ri\n"),
    ]:
        source = folder / (label + ".tsv")
        source.write_text(contents)
        key, pack = import_pack(source)
        pack.enabled = label != "disabled"
        packs[key] = pack
    save_packs(folder, initial, packs)


def check():
    client = Session()

    def continue_after(*sequence, raw):
        client.fresh()
        text = ""
        for word, keys in sequence:
            assert client.choose(word, keys, 5), (word, keys)
            text += word
            client.ic.SetSurroundingText(text, len(text), len(text))
        return client.type(raw)

    prefix = ("极光", "jiguang")
    for topic, expected in [(("蓝色", "lanse"), "菠萝"), (("绿色", "lvse"), "驳论")]:
        words = continue_after(topic, prefix, raw="bo")
        assert words[1] == expected, (topic, words)
    assert "落日" not in continue_after(prefix, raw="luo")[:2]
    assert "菠萝" not in continue_after(prefix, raw="bolun")[:2]
    assert continue_after(("矩阵", "juzhen"), raw="chengji")[0] == "乘积"
    for word, spelling, keys, target in [
        ("手眼", "shouyan", "biao", "标定"),
        ("导纳", "daona", "kong", "控制"),
        ("梯度", "tidu", "xia", "下降"),
        ("强化", "qianghua", "xue", "学习"),
    ]:
        words = continue_after((word, spelling), raw=keys)
        assert words[1] == target, (word, words)
        assert client.key("2") == target
    # Repeatedly picking the first candidate must not mask a distinct second.
    for _ in range(3):
        words = continue_after(("机器", "jiqi"), raw="xue")
        assert words[:2] == ["学", "学习"], words
        assert client.key("1") == "学"
        time.sleep(.85)
    client.close()
    print("启用和停用词库、临时领域权重、专业续词上屏和个人候选去重通过。")


if __name__ == "__main__":
    if sys.argv[1:] == ["--install-packs"]:
        install_packs()
    else:
        check()
