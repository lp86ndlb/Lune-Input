"""Run with python3 -m unittest discover -s tests."""
from dataclasses import replace
from pathlib import Path
import shutil
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from lune_lexicons import INDEX, document, header, import_pack, read_packs, save_packs, upgraded_index


class LexiconTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.data = self.root / "rime"
        self.data.mkdir()
        shutil.copy(ROOT / "rime" / INDEX, self.data)
        for file in (ROOT / "rime/packs").glob("*.dict.yaml"):
            shutil.copy(file, self.data)

    def test_bundled_tables_match_catalog(self):
        packs = read_packs(self.data)
        with (self.data / INDEX).open(encoding="utf-8") as f:
            tables = header(f)["import_tables"]
        self.assertEqual(set(tables), {"luna_pinyin", *packs})
        for name, pack in packs.items():
            with self.subTest(name=name), (self.data / (name + ".dict.yaml")).open(encoding="utf-8") as f:
                self.assertEqual(header(f)["name"], name)
                rows = [line.rstrip("\n").split("\t") for line in f if line.strip() and not line.startswith("#")]
                self.assertEqual(len(rows), pack.count)
                self.assertEqual(len({tuple(row[:2]) for row in rows}), pack.count)
                self.assertTrue(all(len(row) >= 2 and row[0] and row[1] for row in rows))

    def test_import_disable_remove_and_concurrent_save(self):
        before = read_packs(self.data)
        with (self.data / INDEX).open() as f:
            order = header(f)["import_tables"]
        source = self.root / "名字.tsv"
        source.write_text("火星月饼\thuo xing yue bing\t260\n星云水母\n")
        key, pack = import_pack(source)
        self.assertIn("星云水母\txing yun shui mu", pack.pending)
        save_packs(self.data, before, {**before, key: pack})
        loaded = read_packs(self.data)
        self.assertTrue(loaded[key].enabled)
        self.assertEqual(loaded[key].count, 2)
        with (self.data / INDEX).open() as f:
            self.assertEqual(header(f)["import_tables"], [*order, key])
        with self.assertRaises(ValueError):
            save_packs(self.data, before, before)
        save_packs(self.data, loaded, {**loaded, key: replace(loaded[key], enabled=False)})
        disabled = read_packs(self.data)
        self.assertFalse(disabled[key].enabled)
        with (self.data / INDEX).open() as f:
            self.assertEqual(header(f)["import_tables"], order)
        save_packs(self.data, disabled, before)
        self.assertEqual(read_packs(self.data), before)
        self.assertTrue(source.exists())

    def test_technical_pronunciations(self):
        for pack, term, code in (
                ("robotics", "重投影误差", "chong tou ying wu cha"),
                ("reinforcement", "近端策略优化", "jin duan ce lve you hua"),
                ("mathematics", "概率测度", "gai lv ce du"),
                ("mathematics", "泊松分布", "bo song fen bu"),
                ("mechanical", "形位公差", "xing wei gong cha"),
                ("mechanical", "弹塑性", "tan su xing")):
            with self.subTest(term=term):
                records = (self.data / f"lune_pack_{pack}.dict.yaml").read_text(encoding="utf-8").splitlines()
                self.assertIn(f"{term}\t{code}", records)

    def test_rime_columns_and_index(self):
        file = self.root / "custom.dict.yaml"
        file.write_text("---\nname: custom\ncolumns: [code, text, weight]\n...\ntai kong\t太空\t32%\n")
        self.assertIn("太空\ttai kong\t32%", import_pack(file)[1].pending)
        with self.assertRaisesRegex(ValueError, "import_tables"):
            import_pack(self.data / INDEX)

    def test_upgrade_enables_new_packs_once_and_keeps_existing_choices(self):
        index = self.data / INDEX
        custom_row = "人机触觉研究\tren ji chu jue yan jiu\n"
        previous = {"name": "lune_lexicon", "version": "my-version",
                    "import_tables": ["luna_pinyin", "lune_pack_places", "lune_import_personal"]}
        index.write_text(document(previous) + custom_row, encoding="utf-8")
        index.write_bytes(upgraded_index(ROOT / "rime", index))
        with index.open(encoding="utf-8") as f:
            updated = header(f)
            self.assertEqual(f.read(), custom_row)
        self.assertEqual(updated["version"], "my-version")
        self.assertEqual(updated["import_tables"][:3], previous["import_tables"])
        self.assertIn("lune_pack_robotics", updated["import_tables"])
        self.assertNotIn("lune_pack_steam", updated["import_tables"])
        loaded = read_packs(self.data)
        disabled = replace(loaded["lune_pack_robotics"], enabled=False)
        save_packs(self.data, loaded, {**loaded, "lune_pack_robotics": disabled})
        self.assertTrue(index.read_text(encoding="utf-8").endswith(custom_row))
        self.assertEqual(upgraded_index(ROOT / "rime", index), index.read_bytes())


if __name__ == "__main__":
    unittest.main()
