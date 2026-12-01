import importlib.util
import json
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


spec = importlib.util.spec_from_file_location(
    "prepare_game", Path(__file__).resolve().parents[1] / "prepare-game.py"
)
prepare_game = importlib.util.module_from_spec(spec)
spec.loader.exec_module(prepare_game)


class PrepareGameTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="dswt-test-")
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name) / "project"
        self.upstream = Path(self.temp.name) / "upstream"
        self.upstream.mkdir()
        self.git("init", "--quiet")
        for name, text in {
            "src/start_menu.c": "original\n",
            "untouched.txt": "unchanged\n",
            "meson.options": "revisions 0 1\n",
            "platinum.us/rom_rev0.sha1": "0" * 40 + " *pokeplatinum.us.nds\n",
            "platinum.us/rom_rev1.sha1": "1" * 40 + " *pokeplatinum.us.nds\n",
        }.items():
            path = self.upstream / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text)
        self.git("add", ".")
        self.git("-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid", "commit", "--quiet", "-m", "Synthetic upstream")
        self.pin = {
            "repository": str(self.upstream),
            "revision": self.git("rev-parse", "HEAD").decode().strip(),
            "tree": self.git("rev-parse", "HEAD^{tree}").decode().strip(),
            "rom_sha1": {"0": "0" * 40, "1": "1" * 40, "10": "a" * 40},
        }
        client = self.root / "src/client/games"
        client.mkdir(parents=True)
        (self.root / "src/client/core/src/wonder_trade").mkdir(parents=True)
        (self.root / "src/client/core/src/wonder_trade/application.c").write_text("project addition\n")
        (client / "upstream.json").write_text(json.dumps(self.pin))
        (client / "pokeplatinum.patch").write_text(
            "diff --git a/src/start_menu.c b/src/start_menu.c\n"
            "--- a/src/start_menu.c\n+++ b/src/start_menu.c\n"
            "@@ -1 +1 @@\n-original\n+patched\n"
        )
        (client / "europe.patch").write_text(
            "diff --git a/meson.options b/meson.options\n"
            "--- a/meson.options\n+++ b/meson.options\n"
            "@@ -1 +1 @@\n-revisions 0 1\n+revisions 0 1 10\n"
        )

    def git(self, *args):
        return subprocess.check_output(["git", "-C", str(self.upstream), *args])

    def test_fresh_and_repeated_setup_without_network(self):
        workspace = prepare_game.prepare(self.root)
        self.assertEqual((workspace / "src/start_menu.c").read_text(), "patched\n")
        self.assertEqual((workspace / "src/wonder_trade/application.c").read_text(), "project addition\n")
        self.assertEqual((workspace / "meson.options").read_text(), "revisions 0 1 10\n")
        self.assertEqual((self.upstream / "src/start_menu.c").read_text(), "original\n")
        shutil.rmtree(self.upstream)
        self.assertEqual(prepare_game.prepare(self.root), workspace)

    def test_patched_file_checked_out_with_crlf_endings(self):
        (self.upstream / ".gitattributes").write_text("src/start_menu.c text eol=crlf\n")
        self.git("add", ".")
        self.git("-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid", "commit", "--quiet", "-m", "CRLF")
        self.pin.update(revision=self.git("rev-parse", "HEAD").decode().strip(),
                        tree=self.git("rev-parse", "HEAD^{tree}").decode().strip())
        (self.root / "src/client/games/upstream.json").write_text(json.dumps(self.pin))
        workspace = prepare_game.prepare(self.root)
        self.assertEqual((workspace / "src/start_menu.c").read_text(), "patched\n")
        self.assertEqual(prepare_game.prepare(self.root), workspace)
        (workspace / "src/start_menu.c").write_text("developer changes\n")
        with self.assertRaises(RuntimeError):
            prepare_game.prepare(self.root)

    def test_local_edits_are_preserved(self):
        workspace = prepare_game.prepare(self.root)
        for name in ("src/start_menu.c", "src/wonder_trade/application.c", "untouched.txt"):
            with self.subTest(name=name):
                path = workspace / name
                original = path.read_bytes()
                path.write_text("developer changes\n")
                with self.assertRaises(RuntimeError):
                    prepare_game.prepare(self.root)
                self.assertEqual(path.read_text(), "developer changes\n")
                path.write_bytes(original)

    def test_local_deletion_is_preserved(self):
        workspace = prepare_game.prepare(self.root)
        for name in ("src/start_menu.c", "src/wonder_trade/application.c"):
            with self.subTest(name=name):
                path = workspace / name
                original = path.read_bytes()
                path.unlink()
                with self.assertRaisesRegex(RuntimeError, "Local deletion"):
                    prepare_game.prepare(self.root)
                self.assertFalse(path.exists())
                path.write_bytes(original)

    def test_unmanaged_files_are_preserved(self):
        workspace = prepare_game.prepare(self.root)
        path = workspace / "local-notes.txt"
        path.write_text("developer notes\n")
        with self.assertRaisesRegex(RuntimeError, "Unmanaged local files"):
            prepare_game.prepare(self.root)
        self.assertEqual(path.read_text(), "developer notes\n")

    def test_incompatible_revision_is_rejected(self):
        workspace = prepare_game.prepare(self.root)
        subprocess.check_call([
            "git", "-C", str(workspace), "-c", "user.name=Fixture",
            "-c", "user.email=fixture@example.invalid", "commit", "--allow-empty",
            "--quiet", "-m", "Different revision",
        ])
        with self.assertRaisesRegex(RuntimeError, "incompatible upstream revision"):
            prepare_game.prepare(self.root)

    def test_failed_patch_does_not_install_a_partial_workspace(self):
        patch = self.root / "src/client/games/pokeplatinum.patch"
        patch.write_text(patch.read_text().replace("-original", "-wrong input"))
        with self.assertRaises(subprocess.CalledProcessError):
            prepare_game.prepare(self.root)
        self.assertFalse((self.root / "game/pokeplatinum").exists())

    def test_pristine_workspace_is_separate_and_unmodified(self):
        modified = prepare_game.prepare(self.root)
        pristine = prepare_game.prepare(self.root, pristine=True)
        self.assertNotEqual(modified, pristine)
        self.assertEqual((pristine / "src/start_menu.c").read_text(), "original\n")
        self.assertFalse((pristine / "src/wonder_trade/application.c").exists())
        # Revision 10 build support leaves US builds unchanged, so every workspace has it.
        self.assertEqual((pristine / "meson.options").read_text(), "revisions 0 1 10\n")
        self.assertEqual(prepare_game.prepare(self.root, pristine=True), pristine)

    def test_each_game_overlays_only_its_own_adapter_and_resources(self):
        client = self.root / "src/client/games"
        for name in ("src/wonder_trade/platinum/game_save.c", "src/wonder_trade/hgss/game_save.c",
                     "include/wonder_trade/hgss/game_save.h", "res/text/wonder_trade.json",
                     "files/msgdata/msg/msg_0829.json"):
            (client / name).parent.mkdir(parents=True, exist_ok=True)
            (client / name).write_text(name + "\n")
        upstream = Path(self.temp.name) / "hgss-upstream"
        upstream.mkdir()
        for name, text in {
            "src/start_menu.c": "original\n",
            "heartgold.us/rom.sha1": "2" * 40 + " *pokeheartgold.us.nds\n",
            "soulsilver.us/rom.sha1": "3" * 40 + " *pokesoulsilver.us.nds\n",
        }.items():
            (upstream / name).parent.mkdir(parents=True, exist_ok=True)
            (upstream / name).write_text(text)
        git = ["git", "-C", str(upstream)]
        subprocess.check_call([*git, "init", "--quiet"])
        subprocess.check_call([*git, "add", "."])
        subprocess.check_call([*git, "-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid",
                               "commit", "--quiet", "-m", "Synthetic HGSS upstream"])
        pin = {
            "repository": str(upstream),
            "revision": subprocess.check_output([*git, "rev-parse", "HEAD"]).decode().strip(),
            "tree": subprocess.check_output([*git, "rev-parse", "HEAD^{tree}"]).decode().strip(),
            "rom_sha1": {"heartgold": "2" * 40, "soulsilver": "3" * 40},
        }
        (client / "upstream-pokeheartgold.json").write_text(json.dumps(pin))
        (client / "pokeheartgold.patch").write_text((client / "pokeplatinum.patch").read_text())

        platinum = prepare_game.prepare(self.root)
        hgss = prepare_game.prepare(self.root, name="hgss")
        self.assertEqual(hgss, self.root / "game/pokeheartgold")
        for workspace, own, foreign in ((platinum, ("src/wonder_trade/platinum/game_save.c", "res/text/wonder_trade.json"),
                                         ("src/wonder_trade/hgss/game_save.c", "include/wonder_trade/hgss/game_save.h",
                                          "files/msgdata/msg/msg_0829.json")),
                                        (hgss, ("src/wonder_trade/hgss/game_save.c", "include/wonder_trade/hgss/game_save.h",
                                                "files/msgdata/msg/msg_0829.json"),
                                         ("src/wonder_trade/platinum/game_save.c", "res/text/wonder_trade.json"))):
            with self.subTest(workspace=workspace.name):
                self.assertEqual((workspace / "src/start_menu.c").read_text(), "patched\n")
                self.assertEqual((workspace / "src/wonder_trade/application.c").read_text(), "project addition\n")
                for name in own:
                    self.assertEqual((workspace / name).read_text(), name + "\n")
                for name in foreign:
                    self.assertFalse((workspace / name).exists())
        pristine = prepare_game.prepare(self.root, pristine=True, name="hgss")
        self.assertEqual(pristine, self.root / "game/pokeheartgold-pristine")
        self.assertEqual((pristine / "src/start_menu.c").read_text(), "original\n")
        pin["rom_sha1"]["soulsilver"] = "4" * 40
        (client / "upstream-pokeheartgold.json").write_text(json.dumps(pin))
        with self.assertRaisesRegex(RuntimeError, "Pristine ROM checksums"):
            prepare_game.prepare(self.root, name="hgss")

    def test_diamond_and_pearl_sources_land_in_the_arm9_tree(self):
        client = self.root / "src/client/games"
        for name in ("src/wonder_trade/dp/game_save.c", "src/wonder_trade/hgss/game_save.c",
                     "include/wonder_trade/dp/game_save.h", "files/msgdata/msg/msg_0829.json",
                     "files-dp/msgdata/msg/narc_0624.gmm"):
            (client / name).parent.mkdir(parents=True, exist_ok=True)
            (client / name).write_text(name + "\n")
        upstream = Path(self.temp.name) / "dp-upstream"
        upstream.mkdir()
        for name, text in {
            "arm9/src/main.c": "original\n",
            "pokediamond.us.sha1": "5" * 40 + "  build/diamond.us/pokediamond.us.nds\n",
            "pokepearl.us.sha1": "6" * 40 + "  build/pearl.us/pokepearl.us.nds\n",
        }.items():
            (upstream / name).parent.mkdir(parents=True, exist_ok=True)
            (upstream / name).write_text(text)
        git = ["git", "-C", str(upstream)]
        subprocess.check_call([*git, "init", "--quiet"])
        subprocess.check_call([*git, "add", "."])
        subprocess.check_call([*git, "-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid",
                               "commit", "--quiet", "-m", "Synthetic DP upstream"])
        pin = {
            "repository": str(upstream),
            "revision": subprocess.check_output([*git, "rev-parse", "HEAD"]).decode().strip(),
            "tree": subprocess.check_output([*git, "rev-parse", "HEAD^{tree}"]).decode().strip(),
            "rom_sha1": {"diamond": "5" * 40, "pearl": "6" * 40},
        }
        (client / "upstream-pokediamond.json").write_text(json.dumps(pin))
        (client / "pokediamond.patch").write_text(
            "diff --git a/arm9/src/main.c b/arm9/src/main.c\n"
            "--- a/arm9/src/main.c\n+++ b/arm9/src/main.c\n"
            "@@ -1 +1 @@\n-original\n+patched\n"
        )
        dp = prepare_game.prepare(self.root, name="dp")
        self.assertEqual(dp, self.root / "game/pokediamond")
        self.assertEqual((dp / "arm9/src/main.c").read_text(), "patched\n")
        self.assertEqual((dp / "arm9/src/wonder_trade/application.c").read_text(), "project addition\n")
        self.assertEqual((dp / "arm9/src/wonder_trade/dp/game_save.c").read_text(), "src/wonder_trade/dp/game_save.c\n")
        self.assertEqual((dp / "include/wonder_trade/dp/game_save.h").read_text(), "include/wonder_trade/dp/game_save.h\n")
        self.assertEqual((dp / "files/msgdata/msg/narc_0624.gmm").read_text(), "files-dp/msgdata/msg/narc_0624.gmm\n")
        for name in ("src", "files-dp", "arm9/src/wonder_trade/hgss", "files/msgdata/msg/msg_0829.json"):
            self.assertFalse((dp / name).exists(), name)
        self.assertEqual(prepare_game.prepare(self.root, name="dp"), dp)
        pristine = prepare_game.prepare(self.root, pristine=True, name="dp")
        self.assertEqual((pristine / "arm9/src/main.c").read_text(), "original\n")
        self.assertFalse((pristine / "arm9/src/wonder_trade").exists())

    def test_black2_and_white2_workspaces(self):
        (self.root / "src/client/games/src/wonder_trade/bw2").mkdir(parents=True)
        (self.root / "src/client/games/src/wonder_trade/bw2/game_save.c").write_text("bw2 adapter\n")
        upstream = Path(self.temp.name) / "bw2-upstream"
        upstream.mkdir()
        for name, text in {
            "src/main.c": "original\n",
            "b2_us.sha1": "7" * 40 + "  build/pokeblack2_us.nds\n",
            "w2_us.sha1": "8" * 40 + "  build/pokewhite2_us.nds\n",
            ".gitignore": "orig/*.nds\n/build/\n",
        }.items():
            (upstream / name).parent.mkdir(parents=True, exist_ok=True)
            (upstream / name).write_text(text)
        git = ["git", "-C", str(upstream)]
        subprocess.check_call([*git, "init", "--quiet"])
        subprocess.check_call([*git, "add", "."])
        subprocess.check_call([*git, "-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid",
                               "commit", "--quiet", "-m", "Synthetic BW2 upstream"])
        pin = {
            "repository": str(upstream),
            "revision": subprocess.check_output([*git, "rev-parse", "HEAD"]).decode().strip(),
            "tree": subprocess.check_output([*git, "rev-parse", "HEAD^{tree}"]).decode().strip(),
            "rom_sha1": {"b2_us": "7" * 40, "w2_us": "8" * 40},
        }
        (self.root / "src/client/games/upstream-pokebw2.json").write_text(json.dumps(pin))
        (self.root / "src/client/games/pokebw2.patch").write_text(
            "diff --git a/src/main.c b/src/main.c\n"
            "--- a/src/main.c\n+++ b/src/main.c\n"
            "@@ -1 +1 @@\n-original\n+patched\n"
        )
        modified = prepare_game.prepare(self.root, name="bw2")
        self.assertEqual(modified, self.root / "game/pokebw2")
        self.assertEqual((modified / "src/main.c").read_text(), "patched\n")
        self.assertEqual((modified / "src/wonder_trade/bw2/game_save.c").read_text(), "bw2 adapter\n")
        self.assertEqual((modified / "src/wonder_trade/application.c").read_text(), "project addition\n")
        bw2 = prepare_game.prepare(self.root, pristine=True, name="bw2")
        self.assertEqual(bw2, self.root / "game/pokebw2-pristine")
        self.assertEqual((bw2 / "src/main.c").read_text(), "original\n")
        self.assertFalse((bw2 / "src/wonder_trade").exists())
        # The player's dump and build output are ignored upstream, so a build leaves the workspace reusable.
        (bw2 / "orig").mkdir()
        (bw2 / "orig/baserom_b2_us.nds").write_bytes(b"dump")
        (bw2 / "build").mkdir()
        (bw2 / "build/pokeblack2_us.nds").write_bytes(b"rebuilt")
        self.assertEqual(prepare_game.prepare(self.root, pristine=True, name="bw2"), bw2)
        # Another game never receives the Black 2 / White 2 adapter.
        platinum = prepare_game.prepare(self.root)
        self.assertFalse((platinum / "src/wonder_trade/bw2").exists())
        pin["rom_sha1"]["w2_us"] = "9" * 40
        (self.root / "src/client/games/upstream-pokebw2.json").write_text(json.dumps(pin))
        with self.assertRaisesRegex(RuntimeError, "Pristine ROM checksums"):
            prepare_game.prepare(self.root, pristine=True, name="bw2")

    def test_black_and_white_prepare_a_pristine_aletheia_workspace(self):
        upstream = Path(self.temp.name) / "bw-upstream"
        upstream.mkdir()
        for name, text in {
            "src/game/main.c": "original\n",
            "tools/targets.py": 'TARGETS = {"black": ("a", "' + "a" * 40 + '"), "white": ("b", "' + "b" * 40 + '")}\n',
            ".gitignore": "*.nds\n/extract/\n/build/\n",
        }.items():
            (upstream / name).parent.mkdir(parents=True, exist_ok=True)
            (upstream / name).write_text(text)
        git = ["git", "-C", str(upstream)]
        subprocess.check_call([*git, "init", "--quiet"])
        subprocess.check_call([*git, "add", "."])
        subprocess.check_call([*git, "-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid",
                               "commit", "--quiet", "-m", "Synthetic aletheia"])
        pin = {
            "repository": str(upstream),
            "revision": subprocess.check_output([*git, "rev-parse", "HEAD"]).decode().strip(),
            "tree": subprocess.check_output([*git, "rev-parse", "HEAD^{tree}"]).decode().strip(),
            "rom_sha1": {"black": "a" * 40, "white": "b" * 40},
        }
        (self.root / "src/client/games/upstream-aletheia.json").write_text(json.dumps(pin))
        (self.root / "src/client/games/aletheia-build.patch").write_text(
            "diff --git a/src/game/main.c b/src/game/main.c\n"
            "--- a/src/game/main.c\n+++ b/src/game/main.c\n"
            "@@ -1 +1 @@\n-original\n+linked through wine\n"
        )
        # Wonder Trade is ported into the dump, so a modified build reads the pristine workspace.
        bw = prepare_game.prepare(self.root, name="bw")
        self.assertEqual(bw, self.root / "game/aletheia-pristine")
        self.assertEqual(prepare_game.prepare(self.root, pristine=True, name="bw"), bw)
        self.assertEqual((bw / "src/game/main.c").read_text(), "linked through wine\n")
        (bw / "black.nds").write_bytes(b"dump")
        self.assertEqual(prepare_game.prepare(self.root, pristine=True, name="bw"), bw)
        pin["rom_sha1"]["white"] = "c" * 40
        (self.root / "src/client/games/upstream-aletheia.json").write_text(json.dumps(pin))
        with self.assertRaisesRegex(RuntimeError, "Pristine ROM checksums"):
            prepare_game.prepare(self.root, pristine=True, name="bw")

    def test_workspace_symlink_does_not_write_outside_project(self):
        outside = Path(self.temp.name) / "outside"
        outside.mkdir()
        (self.root / "game").symlink_to(outside, target_is_directory=True)
        with self.assertRaisesRegex(RuntimeError, "symlink"):
            prepare_game.prepare(self.root)
        self.assertEqual(list(outside.iterdir()), [])

    def test_overlay_symlink_does_not_change_external_file(self):
        workspace = prepare_game.prepare(self.root)
        outside = Path(self.temp.name) / "outside.c"
        outside.write_text("external content\n")
        path = workspace / "src/wonder_trade/application.c"
        path.unlink()
        path.symlink_to(outside)
        with self.assertRaisesRegex(RuntimeError, "symlink"):
            prepare_game.prepare(self.root)
        self.assertEqual(outside.read_text(), "external content\n")


if __name__ == "__main__":
    unittest.main()
