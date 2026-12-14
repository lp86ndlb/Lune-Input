"""Local privacy controls. Only the running input method mutates learning data."""
from contextlib import closing
import secrets
import sqlite3

import dbus
import gi

gi.require_version("Gtk", "3.0")
from gi.repository import Gtk

ADDON = "rime/lune-privacy"
URI = "fcitx://config/addon/" + ADDON
PAGE = 100


def command(settings, action, **parameters):
    token = secrets.token_hex(16)
    settings.set_config(ADDON, {"Request": token, "Action": action, **parameters})
    state = settings.controller.GetConfig(URI)[0]
    if state.get("Request") != token:
        raise RuntimeError("未能确认操作结果，请刷新后查看。")
    if state.get("Result") == "busy":
        raise RuntimeError("请等部署结束，并完成当前输入后再试。")
    if state.get("Result") != "ok":
        if action == "backup-clear-rime":
            raise RuntimeError("未找到适用的朙月拼音用户词库，或词库正被占用、无法备份。")
        raise RuntimeError("无法处理本地联想记录，请稍后重试。")
    return state


def pairs(database, query="", offset=0):
    if not database.exists():
        return []
    if database.is_symlink() or database.parent.is_symlink():
        raise ValueError("无法打开符号链接指向的联想记录。")
    with closing(sqlite3.connect(database.as_uri() + "?mode=ro", timeout=.5, uri=True)) as db:
        db.execute("PRAGMA trusted_schema=OFF")
        # Longer histories have additional context keys after a tab. The
        # worker forgets those variants together with the visible base pair.
        return db.execute(
            "SELECT previous, word, hits FROM pairs WHERE instr(previous, char(9)) = 0 "
            "AND (instr(previous, ?1) OR instr(word, ?1)) "
            "ORDER BY updated DESC, previous, word LIMIT ?2 OFFSET ?3",
            (query, PAGE + 1, offset)).fetchall()


def confirm(parent, title, text, action):
    dialog = Gtk.MessageDialog(transient_for=parent, modal=True, message_type=Gtk.MessageType.WARNING,
                               text=title, secondary_text=text)
    dialog.add_button("取消", Gtk.ResponseType.CANCEL)
    button = dialog.add_button(action, Gtk.ResponseType.OK)
    button.get_style_context().add_class("destructive-action")
    dialog.set_default_response(Gtk.ResponseType.CANCEL)
    try:
        return dialog.run() == Gtk.ResponseType.OK
    finally:
        dialog.destroy()


ERRORS = (dbus.DBusException, sqlite3.Error, RuntimeError, OSError, ValueError)


def manage(window, database):
    dialog = Gtk.Dialog(title="Lune 本地联想记录", transient_for=window, modal=True)
    dialog.set_default_size(540, 460)
    dialog.add_button("关闭", Gtk.ResponseType.CLOSE)
    body = dialog.get_content_area()
    body.set_border_width(14)
    body.set_spacing(10)
    search = Gtk.SearchEntry(placeholder_text="查找前词或后词")
    if hasattr(Gtk.InputHints, "PRIVATE"):
        search.set_input_hints(Gtk.InputHints.PRIVATE)
    body.pack_start(search, False, False, 0)
    store = Gtk.ListStore(str, str, int)
    view = Gtk.TreeView(model=store, enable_search=False)
    for idx, label in enumerate(("前词", "后词", "选中次数")):
        column = Gtk.TreeViewColumn(label, Gtk.CellRendererText(), text=idx)
        column.set_expand(idx != 2)
        view.append_column(column)
    scroll = Gtk.ScrolledWindow()
    scroll.add(view)
    body.pack_start(scroll, True, True, 0)
    actions = Gtk.Box(spacing=6)
    body.pack_start(actions, False, False, 0)
    back, more = Gtk.Button(label="上一页"), Gtk.Button(label="下一页")
    forget, clear = Gtk.Button(label="删除选中"), Gtk.Button(label="清空全部…")
    refresh = Gtk.Button(label="刷新")
    for item in (back, more, refresh):
        actions.pack_start(item, False, False, 0)
    for item in (clear, forget):
        actions.pack_end(item, False, False, 0)
    status = Gtk.Label(xalign=0, wrap=True)
    body.pack_start(status, False, False, 0)
    selection = view.get_selection()
    selection.connect("changed", lambda s: forget.set_sensitive(s.count_selected_rows() == 1))
    offset = 0

    def load(start=0, flush=False):
        nonlocal offset
        store.clear()
        for item in (back, more, forget, clear):
            item.set_sensitive(False)
        try:
            if flush:
                command(window.settings, "flush")
            offset = start
            rows = pairs(database, search.get_text(), offset)
            if not rows and offset > 0:
                return load()
            for row in rows[:PAGE]:
                store.append(row)
            more.set_sensitive(len(rows) > PAGE)
            back.set_sensitive(offset > 0)
            clear.set_sensitive(bool(rows))
            status.set_text(f"第 {offset // PAGE + 1} 页 · 仅显示本机学习的连续选词。" if rows else "暂无匹配记录。")
        except ERRORS as err:
            status.set_text(str(err))

    def remove(_, all_pairs):
        _, it = selection.get_selected()
        if not all_pairs and it is None:
            return
        if all_pairs:
            title = "清空全部联想记录？"
            detail = "包括未显示的记录和多词上下文权重。此操作无法撤销。保留 Rime 用户词库。"
            params = {}
        else:
            previous, word = store.get(it, 0, 1)
            title = f"删除「{previous} → {word}」？"
            detail = "同时删除这组词在不同上下文中的学习权重。此操作无法撤销。"
            params = {"Previous": previous, "Word": word}
        if confirm(dialog, title, detail, "清空全部" if all_pairs else "删除"):
            try:
                command(window.settings, "clear" if all_pairs else "forget", **params)
                load(offset)
            except ERRORS as err:
                status.set_text(str(err))

    search.connect("search-changed", lambda _: load())
    refresh.connect("clicked", lambda _: load(0, True))
    back.connect("clicked", lambda _: load(max(0, offset - PAGE)))
    more.connect("clicked", lambda _: load(offset + PAGE))
    clear.connect("clicked", remove, True)
    forget.connect("clicked", remove, False)
    try:
        load(flush=True)
        dialog.show_all()
        dialog.run()
    finally:
        dialog.destroy()


def page(window, data):
    window.page("隐私")
    settings = window.settings
    if not settings.privacy:
        window.row("隐私管理", "需要启用新版 Lune 输入集成。", Gtk.Label())
        return
    toggle = Gtk.Switch()

    def update_state(*_):
        try:
            state = settings.controller.GetConfig(URI)[0]
            with toggle.handler_block(handler):
                toggle.set_active(str(state["Active"]).lower() == "true")
            toggle.set_sensitive(True)
        except dbus.DBusException as err:
            toggle.set_sensitive(False)
            window.status.set_text(str(err))

    def switch(_, enabled):
        try:
            command(settings, "on" if enabled else "off")
        except ERRORS as err:
            window.status.set_text(str(err))
            return True
        return False

    handler = toggle.connect("state-set", switch)
    update_state()
    window.connect("focus-in-event", update_state)
    window.row("临时无痕 · 立即生效", "关闭前后文联想，停用 Lune 记录与 Rime 用户词频的读写。切换时取消未完成的拼音，重启输入法后恢复。", toggle)
    apps = Gtk.Entry(text=settings.values["private_apps"], placeholder_text="msedge, firefox", width_chars=21)
    window.control("private_apps", "始终无痕的应用",
                   "填写进程名，用逗号分隔。浏览器隐私窗口仅能部分识别，敏感场景建议指定整个应用。",
                   apps, lambda: apps.get_text().strip().replace("，", ","), "changed")
    history = Gtk.Button(label="管理记录…")
    history.connect("clicked", lambda _: manage(window, data.parent / "lune/personal/word-pairs.sqlite3"))
    window.row("Lune 联想记录", "查看、删除或清空学习过的相邻选词。记录只保存在本机。", history)
    reset = Gtk.Button(label="备份并清空…")

    def backup(_):
        if not confirm(window, "备份并清空朙月拼音用户词库？",
                       "将本机 luna_pinyin.userdb 移到私有备份目录，重置自造词和词频。共用此词库的方案也会受影响。"
                       "保留联想记录、导入词库与同步副本，后续同步可能恢复词频。", "备份并清空"):
            return
        try:
            result = command(settings, "backup-clear-rime")
            backup_path = str(result["Backup"])
            message = Gtk.MessageDialog(transient_for=window, modal=True, message_type=Gtk.MessageType.INFO,
                                        buttons=Gtk.ButtonsType.CLOSE, text="已重置用户词库",
                                        secondary_text="原词库已移至以下目录，可复制路径保存。\n" + backup_path)
            for item in message.get_message_area().get_children():
                if isinstance(item, Gtk.Label):
                    item.set_selectable(True)
            message.run()
            message.destroy()
        except ERRORS as err:
            window.status.set_text(str(err))
    reset.connect("clicked", backup)
    window.row("Rime 用户词库", "重置本机朙月拼音的自造词和词频。原词库保留在备份目录中。", reset)
