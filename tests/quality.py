"""Reproducible offline evaluation. Invoke through tests/check-quality only."""
import argparse
import collections
import json
import math
import os
from pathlib import Path
import random
import re
import subprocess
import time

import dbus
from dbus.mainloop.glib import DBusGMainLoop
from gi.repository import GLib

from x11_keys import wait_for, window_tree

TESTS = Path(__file__).resolve().parent
ESC = 0xff1b


class Session:
    def __init__(self):
        if not (Path.home() / "lune-private-x11-test").is_file():
            raise SystemExit("Please run through tests/check-quality or tests/check-input --domains.")
        DBusGMainLoop(set_as_default=True)
        bus = dbus.SessionBus()
        name = "org.fcitx.Fcitx5"
        deadline = time.monotonic() + 30
        while not bus.name_has_owner(name):
            assert time.monotonic() < deadline
            time.sleep(.05)

        def iface(path, obj):
            return dbus.Interface(bus.get_object(name, path), "org.fcitx.Fcitx." + obj)

        self.controller = iface("/controller", "Controller1")
        self.im = iface("/org/freedesktop/portal/inputmethod", "InputMethod1")
        self.loop = GLib.MainContext.default()
        self.latency = []
        self.last_update = 0.
        self.ic = None
        self.interface = iface
        self.fresh()
        while not self.type("w"):
            self.key(ESC)
            assert time.monotonic() < deadline
            time.sleep(.1)
        self.latency.clear()

    def close(self):
        if self.ic is not None:
            self.key(ESC)
            self.ic.Reset()
            self.ic.FocusOut()
            self.signal.remove()
            self.ic.DestroyIC()

    def fresh(self):
        self.close()
        path, _ = self.im.CreateInputContext([("program", "lune-quality"), ("display", "x11:" + os.environ["DISPLAY"])])
        self.ic = self.interface(path, "InputContext1")
        self.seen = []
        self.last_update = 0.
        self.signal = self.ic.connect_to_signal("UpdateClientSideUI", self.update)
        self.ic.SetCapability((1 << 6) | (1 << 39))
        self.ic.FocusIn()
        self.controller.SetCurrentIM("rime")
        self.ic.SetSurroundingText("", 0, 0)

    def update(self, pre, caret, aux, down, words, active, *_):
        self.seen = [str(t).replace(" 〔", "〔") for _, t in words]
        self.last_update = time.perf_counter()

    def key(self, key):
        sym = ord(key) if isinstance(key, str) else key
        commits = []
        for release in (False, True):
            events, _ = self.ic.ProcessKeyEventBatch(sym, 0, 0, release, 0)
            commits.extend(str(v) for kind, v in events if kind == 0)
        return "".join(commits)

    def panel(self):
        self.controller.CurrentInputMethod()
        while self.loop.pending():
            self.loop.iteration(False)
        return self.seen

    def type(self, keys):
        self.panel()
        for c in keys:
            begin = time.perf_counter()
            self.key(c)
            self.panel()
            if self.last_update >= begin:
                self.latency.append((self.last_update - begin) * 1000)
        return self.seen

    def choose(self, text, keys, pages=1):
        words = self.type(keys)
        for _ in range(pages):
            if text in words:
                return self.key(str(words.index(text) + 1)) == text
            self.key(0xff56)
            later = self.panel()
            if later == words:
                break
            words = later
        return False


def pack_samples(amount):
    rng = random.Random(62845)
    for pack in ("robotics automation mechanical ai reinforcement deep computing "
                 "mathematics science humanities social").split():
        table = TESTS.parent / "rime/packs" / f"lune_pack_{pack}.dict.yaml"
        terms = [line.split("\t") for line in table.read_text().splitlines()
                 if re.fullmatch(r"[一-鿿]{4}\t[a-z]+ [a-z]+ [a-z]+ [a-z]+", line)]
        for term, code in rng.sample(terms, min(len(terms), amount)):
            yield term, code.split()


def motion(session):
    # Force the X11 panel itself to render instead of measuring client text alone.
    session.fresh()
    session.ic.SetCapability(1 << 6)
    session.ic.SetCursorRect(1050, 200, 2, 28)
    session.controller.SetConfig("fcitx://config/addon/classicui", dbus.Dictionary(
        {"Font": dbus.String("Noto Sans CJK SC Medium 11")}, signature="sv", variant_level=1))
    steps = []
    for interval in (.075, .125, .225):
        session.key(ESC)
        time.sleep(.65)
        last = None
        for char in "shenduxuexi":
            session.key(char)
            time.sleep(interval)
            tree = wait_for(window_tree, 2)
            wid = re.search(r'(0x[0-9a-f]+) "Fcitx5 Input Window"', tree)[1]
            attr = subprocess.check_output(["xwininfo", "-id", wid, "-shape"], text=True)
            assert "Map State: IsViewable" in attr and "Window shape extents" in attr
            pos = int(re.search(r"Absolute upper-left X:\s+(-?\d+)", attr)[1])
            if last is not None:
                steps.append(abs(pos - last))
            last = pos
    return dict(steps=len(steps), jumps=sum(x > 0 for x in steps), max_px=max(steps))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--per-pack", type=int, choices=range(1, 21), default=20)
    parser.add_argument("--details", action="store_true")
    parser.add_argument("--check", action="store_true", help="enforce regression floors")
    args = parser.parse_args()
    s = Session()
    results = collections.defaultdict(list)
    skipped = []
    detail = []

    def score(group, target, words, context=""):
        assert words
        rank = words.index(target) + 1 if target in words else 0
        results[group].append(rank)
        if args.details:
            detail.append([group, context, target, rank, words[:3]])

    for row in (TESTS / "quality.tsv").read_text().splitlines():
        if row.startswith("#"):
            continue
        group, left, code, raw, right, target = row.split("\t")
        right = "" if right == "-" else right
        s.fresh()
        s.ic.SetSurroundingText(right, 0, 0)
        if group == "right":
            assert left == code == "-" and right
            score("right", target, s.type(raw), "|" + raw + "|" + right)
            continue
        if not s.choose(left, code, 10):
            skipped.append(left)
            continue
        s.ic.SetSurroundingText(left + right, len(left), len(left))
        kind = "everyday" if group == "everyday" else "context"
        score(kind, target, s.type(raw), left + "|" + raw + "|" + right)

    # Count actual keys including selection. Simulate a separate, aggressive
    # first-choice policy to estimate post-commit repairs on this fixed workload.
    keys = chars = failed = repairs = committed = 0
    for term, syllables in pack_samples(args.per_pack):
        s.fresh()
        full = "".join(syllables)
        words = s.type(full)
        score("full", term, words)
        selected = s.key("1")
        if selected:
            committed += 1
            if selected != term:
                repairs += 1
                for _ in selected:
                    s.key(0xff08)
        s.fresh()
        score("initials", term, s.type("".join(x[0] for x in syllables)))
        s.key(ESC)
        score("partial", term, s.type("".join(syllables[:-1])))
        s.key(ESC)
        for n, c in enumerate(full, 1):
            words = s.type(c)
            if term in words[:2] or n == len(full):
                if term in words and s.key(str(words.index(term) + 1)) == term:
                    keys += n + 1
                    chars += len(term)
                else:
                    failed += 1
                break
        s.fresh()
        if not s.choose(term[:2], "".join(syllables[:2])):
            skipped.append(term)
            continue
        s.ic.SetSurroundingText(term[:2], 2, 2)
        score("split", term[2:], s.type(syllables[2]), term[:2])
        score("suffix", term[2:], s.type(syllables[3]), term[:2])

    def summary(ranks):
        n = len(ranks)
        first, second = ranks.count(1), ranks.count(2)
        return dict(n=n, top1=first, top2=first+second, rescue=second, first_misses=n-first,
                    rescue_pct=round(100*second/(n-first), 2) if n != first else None,
                    first_page=n-ranks.count(0))

    timings = sorted(s.latency)
    report = dict(groups={group: summary(values) for group, values in results.items()},
                  skipped=skipped, keys_per_han=round(keys/chars, 3), failed=failed,
                  simulated_repairs=dict(incorrect=repairs, committed=committed,
                                          pct=round(100*repairs/committed, 3)),
                  client_ms={str(p): round(timings[math.ceil(p*len(timings)/100)-1], 3) for p in (50, 95, 99)},
                  measured_keys=len(timings), left_edge=motion(s))
    s.close()
    if args.details:
        report["details"] = detail
    print(json.dumps(report, indent=2, ensure_ascii=False))
    if args.check:
        groups = report["groups"]
        assert groups["full"]["top2"] >= .98*groups["full"]["n"] and not failed
        assert groups["split"]["n"] >= .8*groups["full"]["n"]
        assert groups["split"]["top2"] >= .8*groups["split"]["n"]
        for name in ("initials", "partial", "suffix"):
            assert groups[name]["top2"] >= .8*groups[name]["n"], name
        assert groups["suffix"]["top1"] >= .85*groups["suffix"]["n"]
        assert groups["context"]["top2"] >= 60
        assert groups["right"]["top1"] >= .85 * groups["right"]["n"]
        assert groups["everyday"]["top1"] >= 22 and groups["everyday"]["top2"] >= 24
        assert report["keys_per_han"] <= 3 and committed == groups["full"]["n"]
        assert repairs <= max(1, .03*committed)
        assert len(timings) > 100
        assert report["left_edge"]["jumps"] == 0


if __name__ == "__main__":
    main()
