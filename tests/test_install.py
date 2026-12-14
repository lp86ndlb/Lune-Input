"""Check first install, reinstallation and renderer upgrades in a private home."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class InstallTest(unittest.TestCase):
    def setUp(self):
        fixture = tempfile.TemporaryDirectory()
        self.addCleanup(fixture.cleanup)
        self.home = Path(fixture.name)
        self.config = self.home / "config/fcitx5"
        self.data = self.home / "data/fcitx5"
        self.rime = self.data / "rime"
        self.source = self.home / "source"
        shutil.copytree(ROOT / "scripts", self.source / "scripts")
        for name in ("fcitx5", "rime", "themes", "inputmethod", "icons"):
            (self.source / name).symlink_to(ROOT / name, target_is_directory=True)
        # Installer tests only copy these files. No compiler, display or running
        # Fcitx instance is needed, and the stubs stay in the temporary home.
        build = self.source / "build"
        build.mkdir()
        for lib in ("libclassicui-motion", "libclassicui-select", "librime-lune", "librime-select"):
            (build / (lib + ".so")).write_text(lib)

    def install(self, *flags):
        env = dict(os.environ, HOME=str(self.home), XDG_CONFIG_HOME=str(self.home / "config"),
                   XDG_DATA_HOME=str(self.home / "data"), XDG_STATE_HOME=str(self.home / "state"))
        subprocess.run([sys.executable, self.source / "scripts/install", *flags], env=env,
                       check=True, stdout=subprocess.DEVNULL)

    def test_reinstall_keeps_local_choices_and_updates_programs(self):
        self.install()
        profile = self.config / "profile"
        self.assertEqual(profile.read_bytes(), (ROOT / "fcitx5/profile").read_bytes())
        user_files = {
            profile: "[Groups/0]\nName=Custom\n",
            self.config / "config": "[Hotkey]\nTriggerKeys=Control+Space\n",
            self.config / "conf/classicui.conf": "Font=Custom 18\nCandidateResizeDuration=70\n",
            self.config / "conf/rime.conf": "LuneRawOnShift=False\n",
            self.rime / "luna_pinyin_simp.custom.yaml": "patch: {menu/page_size: 7}\n",
            self.rime / "lune_preferences.yaml": "patch: {lune/personal_learning: false}\n",
            self.rime / "local_it.dict.yaml": "# downloaded vocabulary\n",
        }
        for file, value in user_files.items():
            file.write_text(value)
        settings = self.data / "lune/settings.py"
        settings.write_text("# older settings app")
        missing = self.config / "conf/notifications.conf"
        missing.unlink()
        for flags in (("--with-renderer",), (), ("--with-integration",), ("--upgrade-integration",)):
            with self.subTest(flags=flags):
                self.install(*flags)
                for path, value in user_files.items():
                    self.assertEqual(path.read_text(), value, path)
                self.assertTrue(missing.is_file())
                self.assertEqual(settings.read_bytes(), (ROOT / "scripts/lune-settings").read_bytes())
        self.assertIn("libclassicui-select", (self.data / "addon/classicui.conf").read_text())
        self.assertIn("librime-select", (self.data / "addon/rime.conf").read_text())

    def test_personal_training_requires_opt_in_and_preserves_explicit_choices(self):
        self.install("--with-integration")
        preferences = self.rime / "lune_preferences.yaml"
        self.assertFalse(preferences.exists())
        defaults = (self.rime / "lune_integration.yaml").read_text()
        self.assertIn("lune/personal_learning: false", defaults)
        for flag in ("true", "false"):
            with self.subTest(training=flag):
                patch = f"patch:\n  lune/personal_learning: {flag}\n"
                preferences.write_text(patch)
                self.install("--upgrade-integration")
                self.assertEqual(preferences.read_text(), patch)

    def test_upgrade_installs_tray_icon_and_preserves_custom_layouts(self):
        self.install()
        entry = self.data / "inputmethod/keyboard-cn.conf"
        icons = self.data.parent / "icons/hicolor/scalable/apps"
        tray = icons / "lune-input-english.svg"
        app = icons / "io.github.lp86ndlb.LuneInput.Settings.svg"
        app_before = app.read_bytes()
        # Simulate upgrading a Lune install that predates the English tile.
        entry.unlink()
        tray.unlink()
        self.install("--upgrade-integration")
        self.assertEqual(entry.read_bytes(), (ROOT / "inputmethod" / entry.name).read_bytes())
        self.assertEqual(tray.read_bytes(), (ROOT / "icons" / tray.name).read_bytes())
        self.assertEqual(app_before, app.read_bytes())
        self.assertNotEqual(app_before, tray.read_bytes())
        self.assertFalse((entry.parent / "keyboard-us.conf").exists())
        custom = "[InputMethod]\nIcon=custom-icon\n"
        entry.write_text(custom)
        self.install("--upgrade-integration")
        self.assertEqual(entry.read_text(), custom)

    def test_renderer_preserves_an_existing_profile_without_lune_markers(self):
        self.config.mkdir(parents=True)
        profile = self.config / "profile"
        profile.symlink_to(self.home / "my-profile")
        profile.write_text("[Groups/0]\nName=Local\n")
        self.install("--with-renderer")
        self.assertTrue(profile.is_symlink())
        self.assertEqual(profile.read_text(), "[Groups/0]\nName=Local\n")
        self.assertTrue((self.rime / "luna_pinyin_simp.custom.yaml").is_file())


if __name__ == "__main__":
    unittest.main()
