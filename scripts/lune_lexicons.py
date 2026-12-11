"""Manage Rime vocabulary tables without altering the shared Luna user database."""
from contextlib import contextmanager
from dataclasses import dataclass
import fcntl
from hashlib import sha256
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unicodedata

import yaml


BUILTIN = "lune_pack_"
IMPORTED = "lune_import_"
INDEX = "lune_lexicon.dict.yaml"
WEIGHT = re.compile(r"[0-9]+(?:\.[0-9]+)?%?")
CODE = re.compile(r"[a-z]+(?: [a-z]+)*")


@dataclass
class Pack:
    title: str
    count: int
    enabled: bool
    imported: bool
    pending: str = ""


def header(stream):
    lines = []
    for line in stream:
        if line.strip() == "...":
            data = yaml.safe_load("".join(lines))
            if isinstance(data, dict):
                return data
            break
        lines.append(line)
    raise ValueError("Rime 词库需要以单独一行 ... 结束 YAML 文件头。")


def document(metadata):
    return "---\n" + yaml.safe_dump(metadata, allow_unicode=True, sort_keys=False) + "...\n"


@contextmanager
def catalog_lock(folder):
    folder.mkdir(parents=True, exist_ok=True)
    with (folder / ".lune-lexicons.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        yield


def upgraded_index(distribution, index):
    """Enable packs introduced after the last install, keeping the user's previous choices."""
    shipped_index = distribution / INDEX
    if not index.is_file():
        return shipped_index.read_bytes()
    with shipped_index.open(encoding="utf-8") as f:
        shipped = header(f)
    with index.open(encoding="utf-8") as f:
        user = header(f)
        body = f.read()
    installed = int(user.get("lune_catalog_revision", 1))
    revision = int(shipped["lune_catalog_revision"])
    if installed >= revision:
        return index.read_bytes()
    for name in shipped["import_tables"]:
        if not name.startswith(BUILTIN) or name in user["import_tables"]:
            continue
        with (distribution / "packs" / (name + ".dict.yaml")).open(encoding="utf-8") as f:
            introduced = int(header(f).get("lune_added_in", 1))
        if installed < introduced <= revision:
            user["import_tables"].append(name)
    user["lune_catalog_revision"] = revision
    return (document(user) + body).encode("utf-8")


def read_packs(folder):
    with (folder / INDEX).open(encoding="utf-8") as f:
        tables = header(f)["import_tables"]
    packs = {}
    for prefix in (BUILTIN, IMPORTED):
        for file in sorted(folder.glob(prefix + "*.dict.yaml")):
            with file.open(encoding="utf-8") as f:
                info = header(f)
            key = file.name.removesuffix(".dict.yaml")
            packs[key] = Pack(str(info["lune_title"]), int(info["lune_count"]), key in tables,
                              prefix == IMPORTED)
    return packs


def word_readings(words):
    """Give bare Han words explicit codes, including simplified or uncommon forms."""
    if not words:
        return {}
    needed = set("".join(words))
    choices = {ch: {} for ch in needed}
    # Luna includes weighted pronunciations as well as uncommon readings.
    with Path("/usr/share/rime-data/luna_pinyin.dict.yaml").open(encoding="utf-8") as f:
        for line in f:
            if line[:1] not in needed or line[1:2] != "\t":
                continue
            char, code, *weight = line.rstrip().split("\t")
            choices[char][code] = float(weight[0].rstrip("%")) if weight else 100
    converter = shutil.which("uconv")
    readings = {}
    if converter:
        # ICU supplies a likely pronunciation for the whole phrase; some
        # transliterations concatenate syllables, so align them to Luna codes.
        output = subprocess.run([converter, "-x", "Han-Latin"], input="\n".join(words) + "\n",
                                capture_output=True, text=True, check=False)
        if output.returncode == 0:
            for word, latin in zip(words, output.stdout.splitlines()):
                nfd = unicodedata.normalize("NFD", latin.lower()).replace("u\u0308", "v")
                roman = "".join(c for c in nfd if "a" <= c <= "z")
                syllables = ["".join(c for c in part if "a" <= c <= "z") for part in nfd.split()]
                if len(syllables) == len(word) and all(CODE.fullmatch(s) for s in syllables):
                    readings[word] = " ".join(syllables)
                    continue
                # Collect possible prefixes iteratively to avoid recursion on long entries.
                paths = {0: ()}
                for ch in word:
                    paths = {pos + len(code): path + (code,) for pos, path in paths.items()
                             for code in choices[ch] if roman.startswith(code, pos)}
                    if not paths:
                        break
                if len(roman) in paths:
                    readings[word] = " ".join(paths[len(roman)])
    for word in words:
        if word not in readings:
            if any(not choices[ch] for ch in word):
                raise ValueError(f"无法自动注音「{word}」，请在第二列指定拼音。")
            readings[word] = " ".join(max(choices[ch], key=choices[ch].get) for ch in word)
    return readings


def import_pack(file):
    """Accept explicit Rime tables and UTF-8 word lists; copy vocabulary data only."""
    is_dict = file.name.endswith(".dict.yaml")
    title = file.name.removesuffix(".dict.yaml") if is_dict else file.stem
    words = {}
    with file.open(encoding="utf-8-sig") as stream:
        columns = ["text", "code", "weight"]
        if is_dict:
            data = header(stream)
            if data.get("import_tables"):
                raise ValueError("这是一个词库索引。请分别导入 import_tables 引用的词表。")
            columns = data.get("columns", columns)
            if not isinstance(columns, list) or not all(isinstance(c, str) for c in columns) or "text" not in columns:
                raise ValueError("Rime 的 columns 需要包含 text 列。")
        for number, line in enumerate(stream, 1):
            line = line.rstrip("\r\n")
            if not line.strip() or line.startswith("#"):
                continue
            fields = line.split("\t")
            if len(fields) > len(columns):
                raise ValueError(f"词条第 {number} 行列数过多，请用 Tab 分隔词语、拼音和可选词频。")
            row = dict(zip(columns, fields))
            word = row.get("text", "").strip()
            code = " ".join(row.get("code", "").strip().lower().replace("ü", "v").replace("'", " ").split())
            weight = row.get("weight", "").strip()
            if not word or any(ord(char) < 32 for char in word) or word.startswith("#") or word.strip() == "...":
                raise ValueError(f"词条第 {number} 行的词语无效。")
            if code and not CODE.fullmatch(code):
                raise ValueError(f"词条第 {number} 行的拼音需要使用无声调小写字母，音节间用空格。")
            if not code and not all("\u3400" <= c <= "\u9fff" or "\U00020000" <= c <= "\U000323af" for c in word):
                raise ValueError(f"词条第 {number} 行含有字母或符号，请在第二列指定全拼。")
            if weight and not WEIGHT.fullmatch(weight):
                raise ValueError(f"词条第 {number} 行的词频无效。")
            words[word, code] = weight
    if not words:
        raise ValueError("没有可导入的词条。")
    guessed = word_readings([word for word, code in words if not code])
    body = "".join("\t".join((word, code or guessed[word], weight)).rstrip("\t") + "\n"
                   for (word, code), weight in words.items())
    key = IMPORTED + sha256(body.encode()).hexdigest()[:24]
    meta = {"name": key, "version": "1", "sort": "by_weight", "lune_title": title, "lune_count": len(words)}
    return key, Pack(title, len(words), True, True, document(meta) + body)


def atomic_text(file, value):
    with tempfile.NamedTemporaryFile("w", encoding="utf-8", dir=file.parent, delete=False) as f:
        tmp = Path(f.name)
        try:
            f.write(value)
            f.flush()
            previous = int(file.stat().st_mtime) if file.exists() else 0
            stamp = max(int(tmp.stat().st_mtime), previous + 1) + .5
            os.utime(tmp, (stamp, stamp))
            os.fsync(f.fileno())
            tmp.replace(file)
        finally:
            tmp.unlink(missing_ok=True)


def save_packs(folder, initial, packs):
    """Publish new tables before the single atomic change to their import list."""
    with catalog_lock(folder):
        current = read_packs(folder)
        if current != initial:
            raise ValueError("词库已在其他窗口修改，请重新打开词库管理。")
        index = folder / INDEX
        with index.open(encoding="utf-8") as f:
            meta = header(f)
            body = f.read()
        # Preserve any external tables the user has added to this wrapper by hand.
        tables = [name for name in meta["import_tables"]
                  if name not in current or (name in packs and packs[name].enabled)]
        for key, pack in packs.items():
            if pack.pending:
                atomic_text(folder / (key + ".dict.yaml"), pack.pending)
            if pack.enabled and key not in tables:
                tables.append(key)
        if tables != meta["import_tables"]:
            meta["import_tables"] = tables
            atomic_text(index, document(meta) + body)
        for key in initial.keys() - packs.keys():
            if initial[key].imported:
                (folder / (key + ".dict.yaml")).unlink(missing_ok=True)


def manage(parent, folder, deploy):
    from dataclasses import replace
    import gi
    gi.require_version("Gtk", "3.0")
    from gi.repository import Gtk

    initial = read_packs(folder)
    packs = {key: replace(pack) for key, pack in initial.items()}
    dialog = Gtk.Dialog(title="管理词库", transient_for=parent, modal=True)
    dialog.set_default_size(500, 480)
    dialog.add_button("取消", Gtk.ResponseType.CANCEL)
    apply = dialog.add_button("应用", Gtk.ResponseType.APPLY)
    body = dialog.get_content_area()
    body.set_spacing(10)
    body.set_border_width(12)
    scroll = Gtk.ScrolledWindow(vexpand=True)
    listing = Gtk.ListBox(selection_mode=Gtk.SelectionMode.SINGLE)
    scroll.add(listing)
    body.pack_start(scroll, True, True, 0)
    buttons = Gtk.Box(spacing=8)
    add = Gtk.Button(label="导入词库…")
    remove = Gtk.Button(label="移除选中词库")
    buttons.pack_start(add, False, False, 0)
    buttons.pack_start(remove, False, False, 0)
    body.pack_start(buttons, False, False, 0)
    status = Gtk.Label(label="支持 UTF-8 词表（每行一词或用 Tab 分隔词语、拼音、词频）和 Rime .dict.yaml。", xalign=0, wrap=True)
    body.pack_start(status, False, False, 0)

    def changed():
        apply.set_sensitive(packs != initial)
        row = listing.get_selected_row()
        remove.set_sensitive(row is not None and row.key in packs and packs[row.key].imported)

    def redraw(select=None):
        for row in listing.get_children():
            listing.remove(row)
        for key, pack in sorted(packs.items(), key=lambda item: (item[1].imported, item[1].title)):
            row = Gtk.ListBoxRow()
            row.key = key
            line = Gtk.Box(spacing=10, margin=5)
            checkbox = Gtk.CheckButton(label=pack.title, active=pack.enabled)
            def toggle(widget, item=pack):
                item.enabled = widget.get_active()
                changed()
            checkbox.connect("toggled", toggle)
            line.pack_start(checkbox, True, True, 0)
            source = "导入" if pack.imported else "内置"
            label = Gtk.Label(label=f"{source} · {pack.count} 词")
            label.get_style_context().add_class("dim-label")
            line.pack_end(label, False, False, 0)
            row.add(line)
            listing.add(row)
            if key == select:
                listing.select_row(row)
        listing.show_all()
        changed()

    def choose(_):
        chooser = Gtk.FileChooserDialog(title="选择词库文件", transient_for=dialog, action=Gtk.FileChooserAction.OPEN)
        chooser.add_buttons("取消", Gtk.ResponseType.CANCEL, "导入", Gtk.ResponseType.OK)
        file_filter = Gtk.FileFilter()
        file_filter.set_name("词库文件")
        for pattern in ("*.txt", "*.tsv", "*.dict.yaml"):
            file_filter.add_pattern(pattern)
        chooser.add_filter(file_filter)
        try:
            if chooser.run() == Gtk.ResponseType.OK:
                key, pack = import_pack(Path(chooser.get_filename()))
                if key in packs:
                    status.set_text("相同词条已导入。")
                else:
                    packs[key] = pack
                    status.set_text(f"已读取 {pack.count} 条，点击「应用」启用。")
                redraw(key)
        except (OSError, ValueError, yaml.YAMLError) as error:
            status.set_text(f"导入失败。{error}")
        finally:
            chooser.destroy()

    def discard(_):
        row = listing.get_selected_row()
        if row and packs[row.key].imported:
            pack = packs.pop(row.key)
            status.set_text(f"「{pack.title}」将于应用时移除，源文件保留。")
            redraw()

    add.connect("clicked", choose)
    remove.connect("clicked", discard)
    listing.connect("row-selected", lambda *_: changed())
    redraw()
    dialog.show_all()
    try:
        if dialog.run() != Gtk.ResponseType.APPLY:
            return False
        save_packs(folder, initial, packs)
        deploy()
        return True
    finally:
        dialog.destroy()
