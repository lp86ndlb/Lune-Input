"""Independent, one-way ü matching via the installed GTK settings and Fcitx."""


def check(ui, apply_controls, wait_for, type_word, key, contextual):
    lu, nu = "lu / lü", "nu / nü"
    update, state = ui["update_fuzzy"], ui["fuzzy_values"]
    old = ["derive/^([nl])u$/$1v/", "derive/^([nl])v$/$1u/", "derive/([ei])n$/$1ng/"]
    assert state(old)[lu] and state(old)[nu]
    assert update(old, {"s / sh": True})[-3:] == old
    split = update(old, {lu: False})
    assert not state(split)[lu] and state(split)[nu]
    assert split == ["derive/^nu$/nv/", "derive/^nv$/nu/", old[-1]]

    baseline = {raw: type_word(raw) for raw in ("lv", "guolv", "guo'lv", "lvyou", "lue",
                                               "nue", "nv", "nver", "nu", "nusheng")}
    assert type_word("guolu")[:2] == ["锅炉", "过路"]
    assert "女生" not in baseline["nusheng"]
    apply_controls({lu: True})
    wait_for(lambda: "过滤" in type_word("guolu"))
    settings = ui["Settings"]().values
    assert settings[lu] and not settings[nu]
    for raw in ("guolu", "guo'lu"):
        words = type_word(raw)
        assert words[:2] == ["锅炉", "过滤"] and "过路" in words, (raw, words)
        assert len(set(words)) == len(words) == 9
    for left, keys, right, expected in (
        ("", "guolu", "器", "过滤"), ("", "guolu", "房", "锅炉"), ("", "guolu", "费", "过路"),
        ("点云", "lu", "波", "滤"), ("", "lu", "波器", "滤"),
    ):
        words = contextual(keys, left, right)
        assert words[0] == expected, (left, keys, right, words)
    contextual("lu", "", "")
    for raw, expected in (("guoluqi", "过滤器"), ("guo'lu'qi", "过滤器"), ("guolufei", "过路费"),
                          ("lu", "路"), ("luyou", "路由"), ("ludeng", "路灯"), ("denglu", "登录"),
                          ("pinglu", "平陆"), ("ping'lu", "平陆"), ("zhenglu", "正路"), ("xinglu", "行路"),
                          ("tielu", "铁路"), ("wangluo", "网络"), ("luse", "绿色")):
        words = type_word(raw)
        assert words[0] == expected, (raw, words)
    for raw, words in baseline.items():
        assert type_word(raw) == words, raw
    for raw in ("guolu", "guo'lu"):
        assert type_word(raw)[:2] == ["锅炉", "过滤"]
        assert key(ord("2")) == ["过滤"]

    apply_controls({lu: False, nu: True})
    wait_for(lambda: "女生" in type_word("nusheng"))
    settings = ui["Settings"]().values
    assert not settings[lu] and settings[nu]
    assert "过滤" not in type_word("guolu") and type_word("guolv")[0] == "过滤"
    assert "过滤" not in contextual("guolu", "", "器")
    assert "滤" not in contextual("lu", "点云", "波")
    contextual("lu", "", "")
    assert type_word("nu")[:2] == ["怒", "女"]
    assert type_word("nuli")[0] == "努力"
    assert type_word("nver") == baseline["nver"]
    apply_controls({nu: False})
    wait_for(lambda: type_word("nusheng") == baseline["nusheng"])
