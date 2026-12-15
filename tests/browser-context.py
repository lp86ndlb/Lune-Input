"""Type through the real Chromium X11 input client. Run with tests/check-input --browser."""
import json
import os
from pathlib import Path
import runpy
import time
from urllib.parse import quote

import dbus
import yaml

from x11_keys import browser_command, focused_client, wait_for


def check():
    home = Path.home()
    assert (home / "lune-private-x11-test").is_file()
    steps = [("single", "", 0, 0), ("multi", "", 0, 0), ("multi", "主任", 0, 0),
             ("single", "电路", 2, 2), ("rich", "主任", 0, 0), ("multi", "😀替换主任", 2, 4),
             ("multi", "主任", 0, 0), ("multi", "电路", 2, 2),
             ("multi", "", 0, 0), ("password", "主任", 0, 0),
             ("multi", "请门关上", 1, 1), ("multi", "太小了", 3, 3),
             ("single", "", 0, 0), ("multi", "", 0, 0), ("multi", "", 0, 0)]
    steps.extend([("multi", "", 0, 0), ("single", "", 0, 0), ("multi", "37分", 3, 3)])
    steps.extend([("multi", "标定", 0, 0), ("single", "矩阵积", 2, 2),
                  ("rich", "康", 0, 0), ("multi", "😀替换查", 2, 4)])
    steps.extend([("multi", "器", 0, 0), ("single", "房", 0, 0), ("multi", "费", 0, 0)])
    for markup in ("<p>你好，主任</p>", "<span>你好，</span><strong>主任</strong>",
                   "<p>你好，</p><p>主任</p>"):
        steps.append(("rich", "你好，主任", 3, 3, markup))
    steps.extend([("multi", "", 0, 0), ("single", "", 0, 0), ("rich", "", 0, 0),
                  ("multi", "", 0, 0), ("single", "", 0, 0)])
    page = home / "form.html"
    page.write_text("""<!doctype html><meta charset="utf-8"><meta name="google" content="notranslate">
<input id="single"><textarea id="multi"></textarea><div contenteditable="true" id="rich"></div>
<input type="password" id="password"><script>
const steps = """ + json.dumps(steps, ensure_ascii=False) + """;
let index = -1, field;
function report() {
  const text = field.isContentEditable ? field.textContent : field.value;
  document.title = "LuneInputTest/" + index + "/" + encodeURIComponent(text) + "/";
}
function advance() {
  const [id, value, start, end, markup] = steps[++index];
  field = document.getElementById(id);
  field.focus();
  if (field.isContentEditable) {
    if (markup) field.innerHTML = markup;
    else field.textContent = value;
    const node = markup ? field.firstChild.firstChild : (field.firstChild || field);
    const range = document.createRange();
    range.setStart(node, start);
    range.setEnd(node, end);
    getSelection().removeAllRanges();
    getSelection().addRange(range);
  } else {
    field.value = value;
    field.setSelectionRange(start, end);
  }
  report();
}
document.addEventListener("keydown", e => {
  if (e.key === "F8") { e.preventDefault(); advance(); }
  if (e.key === "F2") { e.preventDefault(); field.blur(); field.focus(); }
});
document.addEventListener("input", report);
advance();
</script>""")

    bus = dbus.SessionBus()
    wait_for(lambda: bus.name_has_owner("org.fcitx.Fcitx5"))
    controller = dbus.Interface(bus.get_object("org.fcitx.Fcitx5", "/controller"), "org.fcitx.Fcitx.Controller1")
    controller.CurrentInputMethod()
    command = browser_command(page, home / "browser")
    with focused_client(command, "LuneInputTest/", controller) as (press, title):
        data = Path(os.environ["XDG_DATA_HOME"]) / "fcitx5"
        settings = runpy.run_path(str(data / "lune/settings.py"), run_name="lune_browser_test")
        profile = data / "rime/build/luna_pinyin_simp.schema.yaml"

        def toggle(enabled):
            settings["Settings"]().save({"context": enabled})
            wait_for(lambda: yaml.safe_load(profile.read_bytes())["lune"]["context_candidates"] == enabled, 35)
            time.sleep(.15)

        def verify(index, code, expected, key="2"):
            if index:
                press("F8")
            wait_for(lambda: f"LuneInputTest/{index}/{quote(steps[index][1])}/" in title())
            press(*code)  # type the complete pinyin, then pause without another key
            time.sleep(.42)
            press(key)
            forms = expected if isinstance(expected, tuple) else (expected,)
            try:
                wait_for(lambda: any(f"LuneInputTest/{index}/{quote(value)}/" in title() for value in forms), 4)
            except AssertionError as exc:
                raise AssertionError((index, code, forms, title(), controller.CurrentInputMethod(),
                                      str(controller.DebugInfo()))) from exc

        verify(0, "sheshidu", "℃")
        verify(1, "ban", "版")
        verify(2, "ban", "班主任", "space")
        verify(3, "ban", "电路板")
        verify(4, "ban", "班主任", "space")
        verify(5, "ban", "😀班主任", "space")
        toggle(False)
        verify(6, "ban", "版主任")
        verify(7, "ban", "电路版")
        toggle(True)
        verify(8, "ban", "版")
        verify(9, "ban", ("ban2主任", "版主任"))
        verify(10, "ba", "请把门关上", "space")
        verify(11, "ba", "太小了吧", "space")
        verify(12, "taixiaol", "太小了", "space")
        verify(13, "taixiaol", "太小了吧", "2")
        verify(14, "taixiaoleba", "太小了吧", "space")
        def continuation(index, initial, word, next_keys, expected, select="2"):
            verify(index, initial, word, "space")
            press(*next_keys)
            time.sleep(.25)
            press(select)
            wait_for(lambda: f"LuneInputTest/{index}/{quote(word + expected)}/" in title())

        continuation(15, "shifen", "十分", "zhong", "钟", "space")
        continuation(16, "jiqi", "机器", "xue", "学习")
        verify(17, "zhong", "37分钟", "space")
        verify(18, "shouyan", "手眼标定", "space")
        verify(19, "cheng", "矩阵乘积", "space")
        verify(20, "jian", "健康", "space")
        verify(21, "jian", "😀检查", "space")
        settings["Settings"]().save({"lu / lü": True})
        wait_for(lambda: "fuzz/^lv$/lu/" in yaml.safe_load(profile.read_bytes())["speller"]["algebra"], 35)
        time.sleep(.15)
        verify(22, "guolu", "过滤器", "space")
        verify(23, "guolu", "锅炉房", "space")
        verify(24, "guolu", "过路费", "space")
        verify(25, "ban", "你好，班主任", "space")
        verify(26, "ban", "你好，班主任", "space")
        verify(27, "ban", "你好，办主任", "space")  # the next paragraph is unrelated
        verify(28, "wodaxian", "我发现")
        verify(29, "wogaxian", "我发现")
        verify(30, [*"wfaxian", "Left", "Left"], "我发现")
        verify(31, [*"wofaxian", "Left", "Left", "BackSpace", "BackSpace", "n", "i"], "你发现")
        verify(32, [*"wodaxian", "Left", "Left", "Delete", "f"], "我发现")
        print("浏览器真实按键验证通过，覆盖前后文、长词补全、快速连续输入、选区、密码框、联想开关、邻键和整句编辑。")


if __name__ == "__main__":
    check()
